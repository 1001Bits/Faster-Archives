#include "RepackEngine.h"

#include "Ba2Format.h"
#include "Lz4FrameLimit.h"
#include "Lz4Inflate.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include <lz4frame.h>
#include <zlib.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

namespace Repack
{
namespace
{
namespace fs = std::filesystem;

constexpr std::uint64_t kBatchRawBytes = 256ull << 20;  // unpacked bytes held per batch
constexpr int kZlibLevel = 6;

struct Job
{
    std::size_t index;  // into Table::entries
    std::vector<std::uint8_t> out;
    bool compressed{ false };  // out is a compressed payload (packedSize != 0)
};

std::vector<std::uint8_t> EncodeLz4(const std::vector<std::uint8_t>& a_raw)
{
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = LZ4F_max64KB;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.compressionLevel = 9;
    std::vector<std::uint8_t> out(LZ4F_compressFrameBound(a_raw.size(), &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), a_raw.data(), a_raw.size(), &prefs);
    if (LZ4F_isError(n))
        return {};
    out.resize(n);
    // No compressed block may span more than one 64 KiB reader slice (Lz4FrameLimit.h).
    return Lz4FrameLimit::Apply(out, a_raw.data(), a_raw.size());
}

// Decode exactly the way the game's archive reader drives inflate
// (BSResource::Archive2::ReaderStream::StandardRead, OG 1.10.163): input slices
// of the packed size bounded to 512 B .. 64 KiB on a fixed grid, an output
// buffer of the unpacked size bounded to 1 KiB .. 128 KiB refilled from its
// start, inflate only once the decoded bytes are taken and only while input is
// left, and a call that yields nothing ends the read (a short read the game's
// parsers do not survive). The texture streamer's pattern is more forgiving.
bool VerifyLz4(const std::vector<std::uint8_t>& a_frame, const std::vector<std::uint8_t>& a_raw)
{
    struct
    {
        std::uint8_t* next_in;
        std::uint32_t avail_in;
        std::uint32_t total_in;
        std::uint8_t* next_out;
        std::uint32_t avail_out;
        std::uint32_t total_out;
    } s{};
    const auto packed = static_cast<std::uint32_t>(a_frame.size());
    const auto unpacked = static_cast<std::uint32_t>(a_raw.size());
    std::vector<std::uint8_t> in((std::min)((std::max)(0x200u, packed), 0x10000u));
    std::vector<std::uint8_t> buffer((std::min)((std::max)(0x400u, unpacked), 0x20000u));
    std::size_t fileAt = 0, got = 0;
    Lz4Inflate::Stream stream;
    bool ended = false;
    while (got < a_raw.size()) {
        if (s.avail_in == 0 && fileAt < a_frame.size()) {
            const auto n = (std::min)(a_frame.size() - fileAt, in.size());
            std::memcpy(in.data(), a_frame.data() + fileAt, n);
            fileAt += n;
            s.next_in = in.data();
            s.avail_in = static_cast<std::uint32_t>(n);
        }
        if (s.avail_in == 0)
            return false;  // input exhausted before the output was complete
        const auto before = s.total_out;
        s.next_out = buffer.data();
        s.avail_out = static_cast<std::uint32_t>(buffer.size());
        const int rc = stream.Step(s);
        if (rc != Lz4Inflate::kOk && rc != Lz4Inflate::kStreamEnd)
            return false;
        const std::size_t produced = s.total_out - before;
        if (produced == 0 || got + produced > a_raw.size() ||
            std::memcmp(buffer.data(), a_raw.data() + got, produced) != 0)
            return false;  // a short read, overlong output or wrong bytes
        got += produced;
        ended = rc == Lz4Inflate::kStreamEnd;
    }
    // The frame must end exactly here: its end mark may still be unread input.
    while (!ended) {
        if (s.avail_in == 0 && fileAt < a_frame.size()) {
            const auto n = (std::min)(a_frame.size() - fileAt, in.size());
            std::memcpy(in.data(), a_frame.data() + fileAt, n);
            fileAt += n;
            s.next_in = in.data();
            s.avail_in = static_cast<std::uint32_t>(n);
        }
        if (s.avail_in == 0)
            return false;
        s.next_out = buffer.data();
        s.avail_out = static_cast<std::uint32_t>(buffer.size());
        const int rc = stream.Step(s);
        if (rc == Lz4Inflate::kStreamEnd) ended = true;
        else if (rc != Lz4Inflate::kOk || s.avail_out != buffer.size()) return false;
    }
    if (s.total_in != a_frame.size())
        return false;
    if (a_raw.size() <= Ba2::kCsgPageRawBytes) {
        // BSStaticTriShapeDB::CsgStream::DoReadAt: one inflate() call per page into a 64 KiB page slot.
        std::vector<std::uint8_t> page(Ba2::kCsgPageRawBytes);
        decltype(s) one{ const_cast<std::uint8_t*>(a_frame.data()), packed, 0, page.data(), Ba2::kCsgPageRawBytes, 0 };
        Lz4Inflate::Stream csgStream;
        if (csgStream.Step(one) != Lz4Inflate::kStreamEnd || one.total_in != a_frame.size() ||
            one.total_out != a_raw.size() || std::memcmp(page.data(), a_raw.data(), a_raw.size()) != 0)
            return false;
    }
    return true;
}

bool DecodeZlib(const std::vector<std::uint8_t>& a_packed, std::vector<std::uint8_t>& a_raw, bool a_upTo = false)
{
    uLongf rawLen = static_cast<uLongf>(a_raw.size());
    uLong srcLen = static_cast<uLong>(a_packed.size());
    if (uncompress2(a_raw.data(), &rawLen, a_packed.data(), &srcLen) != Z_OK)  // its checksum proves the stream; bytes after it do not matter
        return false;
    if (a_upTo) {
        if (rawLen == 0 || rawLen > a_raw.size())
            return false;
        a_raw.resize(rawLen);
        return true;
    }
    return rawLen == a_raw.size();
}

bool DecodeLz4(const std::vector<std::uint8_t>& a_packed, std::vector<std::uint8_t>& a_raw, bool a_upTo = false)
{
    LZ4F_dctx* ctx = nullptr;
    if (LZ4F_isError(LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION)))
        return false;
    std::size_t outTotal = 0, inPos = 0;
    std::size_t rc = 1;
    while (rc != 0 && inPos < a_packed.size()) {
        std::size_t outRem = a_raw.size() - outTotal;
        std::size_t inRem = a_packed.size() - inPos;
        rc = LZ4F_decompress(ctx, a_raw.data() + outTotal, &outRem, a_packed.data() + inPos, &inRem, nullptr);
        if (LZ4F_isError(rc) || (inRem == 0 && outRem == 0))
            break;
        outTotal += outRem;
        inPos += inRem;
    }
    LZ4F_freeDecompressionContext(ctx);
    if (rc != 0 || inPos != a_packed.size())
        return false;
    if (a_upTo) {
        if (outTotal == 0 || outTotal > a_raw.size())
            return false;
        a_raw.resize(outTotal);
        return true;
    }
    return outTotal == a_raw.size();
}

std::vector<std::uint8_t> EncodeZlib(const std::vector<std::uint8_t>& a_raw)
{
    uLongf n = compressBound(static_cast<uLong>(a_raw.size()));
    std::vector<std::uint8_t> out(n);
    if (compress2(out.data(), &n, a_raw.data(), static_cast<uLong>(a_raw.size()), kZlibLevel) != Z_OK)
        return {};
    out.resize(n);
    std::vector<std::uint8_t> check(a_raw.size());
    if (!DecodeZlib(out, check) || check != a_raw)
        return {};
    return out;
}

// Produces the payload for one entry. Returns an error message, empty on success.
// a_mustCompress: a chunk of a compressed DX10 archive or a .csg page, which
// must stay compressed even when that does not shrink it (see
// Ba2::Info::HasStoredTextureChunks and BSStaticTriShapeDB::CsgStream).
// a_upTo: the last page of a .csg archive, whose unpacked size is 1..64 KiB.
std::string ConvertEntry(std::ifstream& a_in, const Ba2::Entry& a_e, Target a_target, bool a_mustCompress,
    bool a_upTo, Job& a_job, Stats& a_local)
{
    const std::uint32_t stored = a_e.packedSize ? a_e.packedSize : a_e.unpackedSize;
    std::vector<std::uint8_t> payload(stored);
    a_in.seekg(static_cast<std::streamoff>(a_e.offset));
    a_in.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    if (static_cast<std::size_t>(a_in.gcount()) != payload.size())
        return "truncated entry data";

    std::vector<std::uint8_t> raw;
    if (a_e.packedSize == 0) {
        if (!a_mustCompress) {  // never compressed: copy as-is
            a_job.out = std::move(payload);
            a_job.compressed = false;
            ++a_local.copied;
            return {};
        }
        raw = std::move(payload);
    } else {
        const bool isLz4 = Ba2::IsLz4Frame(payload.data(), payload.size());
        if ((a_target == Target::kLz4) == isLz4) {  // already in the target form
            a_job.out = std::move(payload);
            a_job.compressed = true;
            ++a_local.copied;
            return {};
        }
        raw.resize(a_e.unpackedSize);
        if (!(isLz4 ? DecodeLz4(payload, raw, a_upTo) : DecodeZlib(payload, raw, a_upTo)))
            return isLz4 ? "LZ4 entry failed to decode to its recorded size"
                         : "zlib entry failed to decode to its recorded size";
    }

    auto encoded = a_target == Target::kLz4 ? EncodeLz4(raw) : EncodeZlib(raw);
    if (encoded.empty())
        return a_target == Target::kLz4 ? "LZ4 encode failed" : "zlib encode failed";
    if (encoded.size() >= raw.size() && !a_mustCompress) {  // no gain: store uncompressed, read natively by the game
        a_job.out = std::move(raw);
        a_job.compressed = false;
        ++a_local.storedRaw;
        return {};
    }
    if (a_target == Target::kLz4 && !VerifyLz4(encoded, raw))
        return "LZ4 verification failed";
    a_job.out = std::move(encoded);
    a_job.compressed = true;
    ++a_local.converted;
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
}  // namespace

std::string Convert(const fs::path& a_src, const fs::path& a_dst, Target a_target, unsigned a_threads,
    const Progress& a_progress, const std::atomic<bool>* a_cancel, Stats* a_stats)
{
    if (a_stats) *a_stats = {};
    // An error in the archive itself: trying again fails the same way.
    auto inArchive = [&](std::string a_err) {
        if (a_stats) a_stats->permanent = true;
        return a_err;
    };
    std::error_code ec;
    std::ifstream in(a_src, std::ios::binary);
    if (!in)
        return "cannot open";
    Ba2::Table table;
    if (auto err = Ba2::ReadTable(in, table); !err.empty())
        return inArchive(err);

    const auto srcSize = fs::file_size(a_src, ec);
    std::vector<std::uint8_t> names;
    if (!table.csg && table.header.nameTableOffset && table.header.nameTableOffset <= srcSize) {
        names.resize(static_cast<std::size_t>(srcSize - table.header.nameTableOffset));
        in.seekg(static_cast<std::streamoff>(table.header.nameTableOffset));
        in.read(reinterpret_cast<char*>(names.data()), static_cast<std::streamsize>(names.size()));
        if (static_cast<std::size_t>(in.gcount()) != names.size())
            return inArchive("truncated name table");
    }

    // Keep the original data order so the new archive has the same locality.
    std::vector<std::size_t> order(table.entries.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return table.entries[a].offset < table.entries[b].offset;
    });
    std::uint64_t totalRaw = 0;
    for (const auto& e : table.entries) totalRaw += e.unpackedSize;

    const bool write = !a_dst.empty();
    std::ofstream out;
    if (write) {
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
    const std::size_t headerSize = table.csg ? sizeof(Ba2::CsgHeader) : sizeof(Ba2::Header);
    if (write) {
        out.write(table.csg ? reinterpret_cast<const char*>(&table.csgHeader)
                            : reinterpret_cast<const char*>(&table.header),
            static_cast<std::streamsize>(headerSize));
        out.write(reinterpret_cast<const char*>(table.records.data()), static_cast<std::streamsize>(table.records.size()));
    }
    std::uint64_t cursor = headerSize + table.records.size();

    Stats stats;
    stats.entries = table.entries.size();
    stats.rawBytes = totalRaw;
    stats.inFileBytes = srcSize;
    const unsigned threads = (std::max)(1u, a_threads);
    const bool mustCompress = table.dx10 || table.csg;
    std::uint64_t done = 0;
    for (std::size_t first = 0; first < order.size();) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed))
            return fail("cancelled");
        std::size_t last = first;
        std::uint64_t batch = 0;
        while (last < order.size() &&
               (last == first || batch + table.entries[order[last]].unpackedSize <= kBatchRawBytes))
            batch += table.entries[order[last++]].unpackedSize;

        std::vector<Job> jobs(last - first);
        for (std::size_t i = first; i < last; ++i) jobs[i - first].index = order[i];
        std::atomic<std::size_t> next{ 0 };
        std::mutex failMtx;
        std::string failure;
        bool failureInArchive = false;  // a bad entry, not a file that cannot be opened
        std::vector<Stats> local(threads);
        std::vector<std::thread> workers;
        for (unsigned w = 0; w < threads; ++w) {
            workers.emplace_back([&, w] {
                std::ifstream src(a_src, std::ios::binary);
                if (!src) {
                    std::lock_guard lk(failMtx);
                    if (failure.empty()) failure = "cannot open for reading";
                    return;
                }
                for (std::size_t i; (i = next.fetch_add(1)) < jobs.size();) {
                    const auto idx = jobs[i].index;
                    const bool upTo = table.csg && idx + 1 == table.entries.size();
                    auto err = ConvertEntry(src, table.entries[idx], a_target, mustCompress, upTo, jobs[i], local[w]);
                    if (!err.empty()) {
                        std::lock_guard lk(failMtx);
                        if (failure.empty()) {
                            failure = std::move(err);
                            failureInArchive = true;
                        }
                        next.store(jobs.size());
                        return;
                    }
                }
            });
        }
        for (auto& t : workers) t.join();
        if (!failure.empty())
            return fail(failureInArchive ? inArchive(failure) : failure);
        for (const auto& l : local) {
            stats.converted += l.converted;
            stats.storedRaw += l.storedRaw;
            stats.copied += l.copied;
        }

        for (auto& job : jobs) {
            const auto field = table.offsetFields[job.index];
            const std::uint32_t packed = job.compressed ? static_cast<std::uint32_t>(job.out.size()) : 0u;
            if (table.csg) {
                if (cursor + job.out.size() > UINT32_MAX)
                    return fail("CSG archive exceeds 4 GB");
                const Ba2::CsgPage page{ packed, static_cast<std::uint32_t>(cursor) };
                std::memcpy(table.records.data() + field, &page, sizeof(page));
            } else {
                std::memcpy(table.records.data() + field, &cursor, sizeof(cursor));
                std::memcpy(table.records.data() + field + sizeof(std::uint64_t), &packed, sizeof(packed));
            }
            if (write)
                out.write(reinterpret_cast<const char*>(job.out.data()), static_cast<std::streamsize>(job.out.size()));
            cursor += job.out.size();
            done += table.entries[job.index].unpackedSize;
            std::vector<std::uint8_t>().swap(job.out);
        }
        if (write && !out)
            return fail("write failed (disk full?)");
        if (a_progress) a_progress(done, totalRaw);
        first = last;
    }

    if (!write) {
        stats.outFileBytes = cursor + names.size();
        if (a_stats) *a_stats = stats;
        return {};
    }
    if (!table.csg)
        out.write(reinterpret_cast<const char*>(names.data()), static_cast<std::streamsize>(names.size()));
    out.seekp(0);
    if (table.csg) {
        out.write(reinterpret_cast<const char*>(&table.csgHeader), sizeof(Ba2::CsgHeader));
    } else {
        Ba2::Header header = table.header;
        header.nameTableOffset = names.empty() ? 0 : cursor;
        out.write(reinterpret_cast<const char*>(&header), sizeof(Ba2::Header));
    }
    out.write(reinterpret_cast<const char*>(table.records.data()), static_cast<std::streamsize>(table.records.size()));
    out.close();
    if (!out)
        return fail("write failed (disk full?)");
    if (!FlushToDisk(a_dst))
        return fail("could not flush output to disk");
    stats.outFileBytes = fs::file_size(a_dst, ec);
    if (a_stats) *a_stats = stats;
    return {};
}
}  // namespace Repack
