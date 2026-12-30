#include "RepackEngine.h"

#include "BsaFormat.h"
#include "Lz4Blocks.h"
#include "ServedStreams.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include <lz4frame.h>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace Repack
{
namespace
{
namespace fs = std::filesystem;

constexpr std::uint64_t kBatchBytes = 256ull << 20;  // stored bytes held per batch
constexpr int kLevel = 9;                            // LZ4 HC: packing is slower, decoding is not
// Skyrim reads archives up to 2 GiB reliably; the repack never pushes an
// archive past that (or past its own size, if it is larger already).
constexpr std::uint64_t kSafeArchiveSize = 0x80000000ull;
std::uint64_t g_sizeLimit = kSafeArchiveSize;

using Bytes = std::vector<std::uint8_t>;
using RawBuf = ServedStreams::Bytes;

struct Job
{
    std::size_t blob;  // into the unique blobs
    RawBuf out;
    bool reencoded{ false };
};

// One stored payload; records that share data point at the same blob.
struct Blob
{
    std::uint32_t offset;
    std::uint32_t size;
    bool compressed;
    std::uint64_t newOffset{ 0 };  // 64-bit until FitWithin/Compact brings it under 4 GiB
    std::uint32_t newSize{ 0 };
    bool reencoded{ false };  // newSize bytes are our frame, not Bethesda's bytes
    bool useNew{ true };      // false: Bethesda's bytes are kept to stay within the size limit
};

constexpr std::uint32_t kMaxEntry = 1u << 30;  // no game asset comes close; a larger size prefix is corrupt
constexpr std::size_t kScratchCap = 32ull << 20;

LZ4F_preferences_t FramePrefs() noexcept
{
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = LZ4F_max64KB;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
    prefs.compressionLevel = kLevel;
    return prefs;
}

struct WorkerCtx
{
    LZ4F_cctx* cctx{ nullptr };
    LZ4F_dctx* dctx{ nullptr };
    RawBuf blob;
    RawBuf raw;
    RawBuf check;
    std::vector<Lz4Blocks::Block> blocks;

    WorkerCtx()
    {
        (void)LZ4F_createCompressionContext(&cctx, LZ4F_VERSION);
        (void)LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
    }
    ~WorkerCtx()
    {
        if (cctx) LZ4F_freeCompressionContext(cctx);
        if (dctx) LZ4F_freeDecompressionContext(dctx);
    }
    WorkerCtx(const WorkerCtx&) = delete;
    WorkerCtx& operator=(const WorkerCtx&) = delete;

    void TrimScratch() noexcept
    {
        if (blob.capacity() > kScratchCap) RawBuf().swap(blob);
        if (raw.capacity() > kScratchCap) RawBuf().swap(raw);
        if (check.capacity() > kScratchCap) RawBuf().swap(check);
    }
};

// The standard frame decoder, as the game runs it: exactly a_raw.size() bytes
// and a complete frame. a_consumed receives the frame bytes it read.
bool DecodeFrame(LZ4F_dctx* a_ctx, const std::uint8_t* a_frame, std::size_t a_size, RawBuf& a_raw,
    std::size_t* a_consumed = nullptr) noexcept
{
    if (!a_ctx) return false;
    LZ4F_decompressOptions_t opts{};
    opts.stableDst = 1;
    std::size_t outSize = a_raw.size();
    std::size_t inSize = a_size;
    const auto rc = LZ4F_decompress(a_ctx, a_raw.data(), &outSize, a_frame, &inSize, &opts);
    if (a_consumed) *a_consumed = inSize;
    if (rc != 0 || outSize != a_raw.size()) {
        LZ4F_resetDecompressionContext(a_ctx);
        return false;
    }
    return true;
}

// The frame decodes to a_raw through both decoders and is consumed exactly.
bool Verify(WorkerCtx& a_w, const std::uint8_t* a_frame, std::size_t a_frameSize, const RawBuf& a_raw)
{
    a_w.check.resize(a_raw.size());
    std::size_t consumed = 0;
    if (!DecodeFrame(a_w.dctx, a_frame, a_frameSize, a_w.check, &consumed) || consumed != a_frameSize ||
        std::memcmp(a_w.check.data(), a_raw.data(), a_raw.size()) != 0)
        return false;
    std::memset(a_w.check.data(), 0, a_raw.size());
    if (!Lz4Blocks::Parse(a_frame, a_frameSize, a_raw.size(), a_w.blocks))
        return false;
    for (const auto& b : a_w.blocks)
        if (!Lz4Blocks::DecodeBlock(a_frame, b, a_w.check.data()))
            return false;
    return std::memcmp(a_w.check.data(), a_raw.data(), a_raw.size()) == 0;
}

struct EntryResult
{
    std::string error;
    bool permanent{ false };
};

// Produces the blob for one entry.
EntryResult ConvertEntry(std::ifstream& a_in, WorkerCtx& a_w, const Blob& a_b, bool a_embedNames, Job& a_job, Stats& a_local)
{
    if (a_b.size == 0) {
        a_job.out.clear();
        ++a_local.copied;
        return {};
    }
    a_w.blob.resize(a_b.size);
    a_in.clear();
    a_in.seekg(static_cast<std::streamoff>(a_b.offset));
    a_in.read(reinterpret_cast<char*>(a_w.blob.data()), static_cast<std::streamsize>(a_b.size));
    if (static_cast<std::size_t>(a_in.gcount()) != a_b.size)
        return { "read error on source archive", false };  // table already bounds-checked fileSize: transient I/O
    if (!a_b.compressed) {  // never compressed: copy as-is
        a_job.out.resize(a_b.size);
        std::memcpy(a_job.out.data(), a_w.blob.data(), a_b.size);
        ++a_local.copied;
        return {};
    }

    Bsa::Compressed parts;
    Lz4Blocks::Header header;
    if (!Bsa::SplitCompressed(a_w.blob.data(), a_b.size, a_embedNames, parts) ||
        !Lz4Blocks::ParseHeader(a_w.blob.data() + parts.frame, a_b.size - parts.frame, header))
        return { "a compressed entry is not an LZ4 frame", true };
    const auto* frame = a_w.blob.data() + parts.frame;
    const auto frameSize = a_b.size - parts.frame;

    const auto form = Bsa::FormOf(parts.original, header);
    if (form == Bsa::Form::kSmall) {  // one block either way: keep Bethesda's bytes
        a_job.out.resize(a_b.size);
        std::memcpy(a_job.out.data(), a_w.blob.data(), a_b.size);
        ++a_local.copied;
        return {};
    }
    if (parts.original > kMaxEntry)
        return { "an entry's recorded size is not plausible", true };
    a_w.raw.resize(parts.original);
    // Already independent: keep it if the plugin's decoder takes it as it is.
    if (form == Bsa::Form::kParallel && Lz4Blocks::Parse(frame, frameSize, parts.original, a_w.blocks)) {
        bool ok = true;
        for (const auto& b : a_w.blocks) {
            if (!Lz4Blocks::DecodeBlock(frame, b, a_w.raw.data())) {
                ok = false;
                break;
            }
        }
        if (ok) {
            a_job.out.resize(a_b.size);
            std::memcpy(a_job.out.data(), a_w.blob.data(), a_b.size);
            ++a_local.copied;
            return {};
        }
    }
    if (!DecodeFrame(a_w.dctx, frame, frameSize, a_w.raw))
        return { "an LZ4 entry failed to decode to its recorded size", true };
    if (!a_w.cctx)
        return { "LZ4 encode failed", false };
    const auto prefs = FramePrefs();
    const std::size_t bound = LZ4F_compressFrameBound(parts.original, &prefs);
    a_job.out.resize(parts.frame + bound);
    std::memcpy(a_job.out.data(), a_w.blob.data(), parts.frame);  // embedded name + original size
    const auto n = LZ4F_compressFrame_usingCDict(a_w.cctx, a_job.out.data() + parts.frame, bound,
        a_w.raw.data(), parts.original, nullptr, &prefs);
    if (LZ4F_isError(n)) {
        a_job.out.clear();
        return { "LZ4 encode failed", false };
    }
    const auto total = parts.frame + n;
    a_job.out.resize(total);
    if (!Verify(a_w, a_job.out.data() + parts.frame, n, a_w.raw)) {
        a_job.out.clear();
        return { "LZ4 verification failed", false };
    }
    if (total > Bsa::kSizeMask) {
        a_job.out.clear();
        return { "an entry is too large for the archive format", true };
    }
    a_job.reencoded = true;
    ++a_local.converted;
    return {};
}

// Re-encoded blobs that keep Bethesda's bytes instead, so the archive stays
// within a_limit: every blob Bsa::Inspect samples in the result must be in
// the parallel form (or it would read as not repacked and be offered again),
// then the largest go first. Sets Blob::useNew. Returns the resulting
// archive size, or 0 when even the sampled blobs do not fit.
std::uint64_t FitWithin(std::vector<Blob>& a_blobs, const std::vector<std::size_t>& a_blobOf,
    const std::vector<Bsa::Entry>& a_entries, std::uint64_t a_meta, std::uint64_t a_limit)
{
    std::uint64_t size = a_meta;
    std::vector<std::size_t> optional;
    for (std::size_t i = 0; i < a_blobs.size(); ++i) {
        auto& b = a_blobs[i];
        b.useNew = !b.reencoded || b.newSize <= b.size;  // no growth: always the parallel form
        size += b.useNew ? b.newSize : b.size;
        if (!b.useNew) optional.push_back(i);
    }
    auto use = [&](Blob& a_b) {
        a_b.useNew = true;
        size += a_b.newSize - a_b.size;
    };
    // The sample depends on the stored sizes, which the choice changes: repeat
    // until every sampled blob is in the parallel form.
    auto useSampled = [&] {
        for (;;) {
            std::vector<std::uint32_t> sizes;
            std::vector<std::size_t> blobAt;
            for (std::size_t i = 0; i < a_entries.size(); ++i) {
                if (!a_entries[i].compressed) continue;
                const auto& b = a_blobs[a_blobOf[i]];
                sizes.push_back(b.useNew ? b.newSize : b.size);
                blobAt.push_back(a_blobOf[i]);
            }
            bool changed = false;
            for (const auto pick : Bsa::SampleOf(sizes)) {
                auto& b = a_blobs[blobAt[pick]];
                if (b.useNew) continue;
                use(b);
                changed = true;
            }
            if (!changed) return;
        }
    };
    useSampled();
    if (size > a_limit)
        return 0;
    std::sort(optional.begin(), optional.end(), [&](std::size_t a, std::size_t b) { return a_blobs[a].size > a_blobs[b].size; });
    for (const auto i : optional) {
        auto& b = a_blobs[i];
        if (!b.useNew && size + (b.newSize - b.size) <= a_limit) use(b);
    }
    useSampled();  // a no-op: re-encoded blobs only grow, so a kept one never enters the sample
    return size <= a_limit ? size : 0;
}

bool ReadExact(HANDLE a_h, std::uint64_t a_off, void* a_buf, DWORD a_len) noexcept
{
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(a_off);
    if (!SetFilePointerEx(a_h, pos, nullptr, FILE_BEGIN)) return false;
    DWORD done = 0;
    while (done < a_len) {
        DWORD got = 0;
        if (!ReadFile(a_h, static_cast<char*>(a_buf) + done, a_len - done, &got, nullptr) || got == 0)
            return false;
        done += got;
    }
    return true;
}

bool WriteExact(HANDLE a_h, std::uint64_t a_off, const void* a_buf, DWORD a_len) noexcept
{
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(a_off);
    if (!SetFilePointerEx(a_h, pos, nullptr, FILE_BEGIN)) return false;
    DWORD done = 0;
    while (done < a_len) {
        DWORD put = 0;
        if (!WriteFile(a_h, static_cast<const char*>(a_buf) + done, a_len - done, &put, nullptr) || put == 0)
            return false;
        done += put;
    }
    return true;
}

// Moves the blobs of the fully converted a_dst into the final layout in
// place: re-encoded bytes where useNew, else Bethesda's bytes from a_src.
// Every blob only moves towards the start (a kept blob is smaller than its
// re-encoding), and blobs are moved in file order, so nothing is overwritten
// before it is read. Uses separate Win32 read/write handles to avoid stdio
// direction-switch flushes. Updates newOffset/newSize. Returns the new end.
std::string Compact(const fs::path& a_src, const fs::path& a_dst, std::vector<Blob>& a_blobs,
    const std::vector<std::size_t>& a_order, std::uint64_t a_start, std::uint64_t& a_end, const std::atomic<bool>* a_cancel)
{
    struct HandleGuard
    {
        HANDLE h{ INVALID_HANDLE_VALUE };
        ~HandleGuard()
        {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    };
    HandleGuard src{ CreateFileW(a_src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr) };
    HandleGuard dstRead{ CreateFileW(a_dst.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr) };
    HandleGuard dstWrite{ CreateFileW(a_dst.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr) };
    if (src.h == INVALID_HANDLE_VALUE || dstRead.h == INVALID_HANDLE_VALUE || dstWrite.h == INVALID_HANDLE_VALUE)
        return "cannot reopen the archive to fit it within the size limit";

    RawBuf buf(std::size_t{ 4 } << 20);
    std::uint64_t at = a_start;
    for (const auto index : a_order) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed))
            return "cancelled";
        auto& b = a_blobs[index];
        const bool original = !b.useNew;
        const std::uint64_t from = original ? b.offset : b.newOffset;
        const std::uint32_t size = original ? b.size : b.newSize;
        if (size && (original || from != at)) {
            const HANDLE in = original ? src.h : dstRead.h;
            for (std::uint64_t done = 0; done < size;) {
                const auto n = static_cast<DWORD>((std::min)(std::uint64_t{ buf.size() }, size - done));
                if (!ReadExact(in, from + done, buf.data(), n))
                    return "could not read back the repacked archive";
                if (!WriteExact(dstWrite.h, at + done, buf.data(), n))
                    return "write failed (disk full?)";
                done += n;
            }
        }
        b.newOffset = at;
        b.newSize = size;
        at += size;
    }
    LARGE_INTEGER endPos{};
    endPos.QuadPart = static_cast<LONGLONG>(at);
    if (!SetFilePointerEx(dstWrite.h, endPos, nullptr, FILE_BEGIN) || !SetEndOfFile(dstWrite.h))
        return "could not shorten the repacked archive";
    a_end = at;
    return {};
}

bool FlushToDisk(const fs::path& a_path)
{
    HANDLE h = CreateFileW(a_path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const BOOL ok = FlushFileBuffers(h);
    CloseHandle(h);
    return ok != FALSE;
}

// Persistent worker pool for one archive's Convert() call so threads, file
// handles and LZ4F contexts are created once per archive rather than per batch.
struct ArchivePool
{
    const fs::path& srcPath;
    const std::vector<Blob>& blobs;
    bool embedNames;
    const std::atomic<bool>* cancel;

    std::mutex mtx;
    std::condition_variable cvStart;
    std::condition_variable cvDone;
    std::vector<Job>* jobs{ nullptr };
    const std::vector<std::size_t>* dispatchOrder{ nullptr };
    std::atomic<std::size_t> next{ 0 };
    std::size_t generation{ 0 };
    unsigned active{ 0 };
    bool stop{ false };

    std::mutex failMtx;
    std::string failure;
    bool failurePermanent{ false };

    std::vector<Stats> local;
    std::vector<std::thread> workers;

    ArchivePool(const fs::path& a_src, const std::vector<Blob>& a_blobs, bool a_embedNames,
        const std::atomic<bool>* a_cancel, unsigned a_threads) :
        srcPath(a_src), blobs(a_blobs), embedNames(a_embedNames), cancel(a_cancel), local(a_threads)
    {
        workers.reserve(a_threads);
        for (unsigned w = 0; w < a_threads; ++w) {
            try {
                workers.emplace_back([this, w] { RunWorker(w); });
            } catch (...) {
                Shutdown();
                throw;
            }
        }
    }

    ~ArchivePool() { Shutdown(); }

    void Shutdown() noexcept
    {
        {
            std::lock_guard lk(mtx);
            stop = true;
            ++generation;
        }
        cvStart.notify_all();
        for (auto& t : workers)
            if (t.joinable()) t.join();
        workers.clear();
    }

    void RunBatch(std::vector<Job>& a_jobs, const std::vector<std::size_t>& a_dispatchOrder)
    {
        {
            std::lock_guard lk(mtx);
            jobs = &a_jobs;
            dispatchOrder = &a_dispatchOrder;
            next.store(0, std::memory_order_relaxed);
            active = static_cast<unsigned>(workers.size());
            ++generation;
        }
        cvStart.notify_all();
        std::unique_lock lk(mtx);
        cvDone.wait(lk, [&] { return active == 0; });
    }

    void RunWorker(unsigned a_w) noexcept
    {
        std::size_t seen = 0;
        std::ifstream src;
        WorkerCtx ctx;
        bool openTried = false;
        for (;;) {
            {
                std::unique_lock lk(mtx);
                cvStart.wait(lk, [&] { return generation != seen; });
                seen = generation;
                if (stop) return;
            }
            try {
                if (!openTried) {
                    openTried = true;
                    src.open(srcPath, std::ios::binary);
                }
                if (!src) {
                    std::lock_guard lk(failMtx);
                    if (failure.empty()) {
                        failure = "cannot open for reading";
                        failurePermanent = false;
                    }
                    next.store(dispatchOrder->size(), std::memory_order_relaxed);
                } else {
                    const auto count = dispatchOrder->size();
                    for (std::size_t idx; (idx = next.fetch_add(1, std::memory_order_relaxed)) < count;) {
                        if (cancel && cancel->load(std::memory_order_relaxed))
                            break;
                        auto& job = (*jobs)[(*dispatchOrder)[idx]];
                        auto res = ConvertEntry(src, ctx, blobs[job.blob], embedNames, job, local[a_w]);
                        if (!res.error.empty()) {
                            std::lock_guard lk(failMtx);
                            if (failure.empty()) {
                                failure = std::move(res.error);
                                failurePermanent = res.permanent;
                            }
                            next.store(count, std::memory_order_relaxed);
                            break;
                        }
                    }
                    ctx.TrimScratch();
                }
            } catch (const std::bad_alloc&) {
                std::lock_guard lk(failMtx);
                if (failure.empty()) {
                    failure = "out of memory";
                    failurePermanent = false;
                }
                next.store(dispatchOrder ? dispatchOrder->size() : 0, std::memory_order_relaxed);
            } catch (const std::exception& e) {
                std::lock_guard lk(failMtx);
                if (failure.empty()) {
                    failure = e.what();
                    failurePermanent = false;
                }
                next.store(dispatchOrder ? dispatchOrder->size() : 0, std::memory_order_relaxed);
            } catch (...) {
                std::lock_guard lk(failMtx);
                if (failure.empty()) {
                    failure = "unexpected error";
                    failurePermanent = false;
                }
                next.store(dispatchOrder ? dispatchOrder->size() : 0, std::memory_order_relaxed);
            }
            {
                std::lock_guard lk(mtx);
                if (--active == 0) cvDone.notify_one();
            }
        }
    }
};
}  // namespace

std::vector<std::uint8_t> EncodeFrame(const std::uint8_t* a_raw, std::size_t a_size)
{
    const auto prefs = FramePrefs();
    std::vector<std::uint8_t> out(LZ4F_compressFrameBound(a_size, &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), a_raw, a_size, &prefs);
    if (LZ4F_isError(n))
        return {};
    out.resize(n);
    return out;
}

std::string Convert(const fs::path& a_src, const fs::path& a_dst, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel, Stats* a_stats)
{
    if (a_stats) *a_stats = {};
    // An error in the archive itself: trying again fails the same way.
    auto inArchive = [&](std::string a_err) {
        if (a_stats) a_stats->permanent = true;
        return a_err;
    };
    std::ifstream in(a_src, std::ios::binary);
    if (!in)
        return "cannot open";
    Bsa::Table table;
    if (auto err = Bsa::ReadTable(in, table); !err.empty())
        return inArchive(err);
    in.close();

    // Sort entry indices by (offset, size > 0) so 0-byte entries sharing an
    // offset with the next non-empty entry are handled cleanly without false
    // "different sizes" errors, while keeping original archive locality.
    std::vector<std::size_t> entryOrder(table.entries.size());
    for (std::size_t i = 0; i < entryOrder.size(); ++i) entryOrder[i] = i;
    std::stable_sort(entryOrder.begin(), entryOrder.end(), [&](std::size_t a, std::size_t b) {
        const auto& ea = table.entries[a];
        const auto& eb = table.entries[b];
        if (ea.offset != eb.offset) return ea.offset < eb.offset;
        return (ea.size != 0) < (eb.size != 0);
    });

    std::vector<Blob> blobs;
    blobs.reserve(table.entries.size());
    std::vector<std::size_t> blobOf(table.entries.size());
    std::vector<std::size_t> order;
    order.reserve(table.entries.size());
    std::uint64_t totalBytes = 0, previousEnd = 0;
    bool hasPrevNonEmpty = false;
    std::size_t prevNonEmptyBlob = 0;

    for (const auto idx : entryOrder) {
        const auto& e = table.entries[idx];
        if (e.size == 0) {
            const auto bIdx = blobs.size();
            blobs.push_back({ e.offset, 0, e.compressed });
            blobOf[idx] = bIdx;
            order.push_back(bIdx);
            continue;
        }
        if (hasPrevNonEmpty && blobs[prevNonEmptyBlob].offset == e.offset) {
            if (blobs[prevNonEmptyBlob].size != e.size || blobs[prevNonEmptyBlob].compressed != e.compressed)
                return inArchive("two entries share data with different sizes");
            blobOf[idx] = prevNonEmptyBlob;
            continue;
        }
        if (e.offset < previousEnd)
            return inArchive("entries overlap");
        const auto bIdx = blobs.size();
        blobs.push_back({ e.offset, e.size, e.compressed });
        blobOf[idx] = bIdx;
        order.push_back(bIdx);
        previousEnd = std::uint64_t{ e.offset } + e.size;
        totalBytes += e.size;
        hasPrevNonEmpty = true;
        prevNonEmptyBlob = bIdx;
    }

    const bool write = !a_dst.empty();
    std::vector<char> outBuf;
    std::ofstream out;
    if (write) {
        outBuf.resize(std::size_t{ 2 } << 20);  // 2 MiB output buffer avoids 4 KiB write syscalls
        out.rdbuf()->pubsetbuf(outBuf.data(), static_cast<std::streamsize>(outBuf.size()));
        out.open(a_dst, std::ios::binary | std::ios::trunc);
        if (!out)
            return "cannot create output";
    }
    auto fail = [&](std::string a_err) {
        if (write) {
            out.close();
            std::error_code rmEc;
            fs::remove(a_dst, rmEc);
        }
        return a_err;
    };
    auto failInArchive = [&](std::string a_err) { return fail(inArchive(std::move(a_err))); };
    if (write)
        out.write(reinterpret_cast<const char*>(table.meta.data()), static_cast<std::streamsize>(table.meta.size()));
    std::uint64_t cursor = table.meta.size();

    Stats stats;
    stats.entries = blobs.size();
    stats.inFileBytes = table.fileSize;
    const unsigned threads = (std::max)(1u, a_threads);
    const bool embedNames = table.EmbedNames();
    std::uint64_t done = 0;

    try {
        ArchivePool pool(a_src, blobs, embedNames, a_cancel, threads);
        for (std::size_t first = 0; first < order.size();) {
            if (a_cancel && a_cancel->load(std::memory_order_relaxed))
                return fail("cancelled");
            std::size_t last = first;
            std::uint64_t batch = 0;
            while (last < order.size() && (last == first || batch + blobs[order[last]].size <= kBatchBytes))
                batch += blobs[order[last++]].size;

            std::vector<Job> jobs(last - first);
            std::vector<std::size_t> dispatchOrder(jobs.size());
            for (std::size_t i = first; i < last; ++i) {
                jobs[i - first].blob = order[i];
                dispatchOrder[i - first] = i - first;
            }
            // Dispatch largest entries first so no giant texture stalls the batch tail.
            std::sort(dispatchOrder.begin(), dispatchOrder.end(), [&](std::size_t a, std::size_t b) {
                return blobs[jobs[a].blob].size > blobs[jobs[b].blob].size;
            });

            pool.RunBatch(jobs, dispatchOrder);
            if (a_cancel && a_cancel->load(std::memory_order_relaxed))
                return fail("cancelled");
            if (!pool.failure.empty())
                return pool.failurePermanent ? failInArchive(pool.failure) : fail(pool.failure);

            for (auto& job : jobs) {
                auto& b = blobs[job.blob];
                b.newOffset = cursor;
                b.newSize = static_cast<std::uint32_t>(job.out.size());
                b.reencoded = job.reencoded;
                if (write && !job.out.empty())
                    out.write(reinterpret_cast<const char*>(job.out.data()), static_cast<std::streamsize>(job.out.size()));
                cursor += job.out.size();
                done += b.size;
                RawBuf().swap(job.out);
            }
            if (write && !out)
                return fail("write failed (disk full?)");
            if (a_progress) a_progress(done, totalBytes);
            first = last;
        }
        for (const auto& l : pool.local) {
            stats.converted += l.converted;
            stats.copied += l.copied;
        }
    } catch (const std::bad_alloc&) {
        return fail("out of memory");
    } catch (const std::exception& e) {
        return fail(e.what());
    } catch (...) {
        return fail("unexpected error");
    }

    // Too large for Skyrim (or >4 GiB BSA offset limit): keep Bethesda's bytes for some entries.
    const std::uint64_t limit = (std::min)(std::uint64_t{ 0xFFFFFFFFull }, (std::max)(g_sizeLimit, table.fileSize));
    std::uint64_t finalSize = cursor;
    if (cursor > limit) {
        const auto fitted = FitWithin(blobs, blobOf, table.entries, table.meta.size(), limit);
        if (!fitted || fitted > 0xFFFFFFFFull)
            return failInArchive(cursor > 0xFFFFFFFFull
                    ? "the repacked archive would exceed 4 GB"
                    : "too close to 2 GB: repacking would take it past the size Skyrim reads reliably");
        for (const auto& b : blobs) stats.kept += b.reencoded && !b.useNew;
        stats.converted -= stats.kept;
        finalSize = fitted;
        if (!write) {
            stats.outFileBytes = fitted;
            if (a_stats) *a_stats = stats;
            return {};
        }
        out.close();
        if (!out)
            return fail("write failed (disk full?)");
        std::uint64_t end = 0;
        if (auto err = Compact(a_src, a_dst, blobs, order, table.meta.size(), end, a_cancel); !err.empty())
            return fail(err);
        finalSize = end;
        out.open(a_dst, std::ios::binary | std::ios::in | std::ios::out);  // only the header is written below
        if (!out)
            return fail("cannot reopen the repacked archive");
    }

    for (std::size_t i = 0; i < table.entries.size(); ++i) {
        const auto& b = blobs[blobOf[i]];
        if (b.newOffset > 0xFFFFFFFFull)
            return failInArchive("the repacked archive would exceed 4 GB");
        auto* field = table.meta.data() + table.entries[i].record;
        std::uint32_t size = 0;
        std::memcpy(&size, field, sizeof(size));
        size = (size & ~Bsa::kSizeMask) | b.newSize;  // keeps the compression toggle
        std::memcpy(field, &size, sizeof(size));
        const auto off32 = static_cast<std::uint32_t>(b.newOffset);
        std::memcpy(field + sizeof(size), &off32, sizeof(off32));
    }
    if (!write) {
        stats.outFileBytes = finalSize;
        if (a_stats) *a_stats = stats;
        return {};
    }
    out.seekp(0);
    out.write(reinterpret_cast<const char*>(table.meta.data()), static_cast<std::streamsize>(table.meta.size()));
    out.close();
    if (!out)
        return fail("write failed (disk full?)");
    if (!FlushToDisk(a_dst))
        return fail("could not flush output to disk");
    // A partial repack must still read as repacked, or it would be offered again.
    if (stats.kept) {
        const auto check = Bsa::Inspect(a_dst);
        if (!check || check->codec != Bsa::Codec::kParallel)
            return failInArchive("too close to 2 GB: too few of its files could be repacked within the size Skyrim reads reliably");
    }
    std::error_code ec;
    const auto onDisk = fs::file_size(a_dst, ec);
    stats.outFileBytes = ec ? finalSize : onDisk;
    if (a_stats) *a_stats = stats;
    return {};
}

void SetSizeLimitForTests(std::uint64_t a_bytes) { g_sizeLimit = a_bytes ? a_bytes : kSafeArchiveSize; }
}  // namespace Repack
