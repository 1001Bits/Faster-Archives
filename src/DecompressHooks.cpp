#include "PCH.h"
#include "DecompressHooks.h"

#include "ArchiveIndex.h"
#include "BlockPool.h"
#include "Game.h"
#include "Lz4Blocks.h"
#include "RuntimePolicy.h"
#include "ServedStreams.h"
#include "Settings.h"

#include <lz4frame.h>
#include <immintrin.h>

#include <atomic>
#include <format>
#include <memory>
#include <thread>

namespace FasterArchives
{
    namespace fs = std::filesystem;

    // ========================================================================
    // Configuration
    // ========================================================================

    static uint32_t s_numWorkers = 0;
    // Entries of 256 KiB or less are left as Bethesda packed them (the repacker
    // keeps them) and go straight to the engine, unread.
    static constexpr uint32_t kParallelThreshold = Lz4Blocks::kParallelBlockMax + 1;

    // CompressedArchiveStream member offsets, from RuntimePolicy in Supported().
    // totalSize lives in StreamBase (same on all versions); startOffset shifts on AE.
    static std::size_t s_offTotalSize   = 0x08;
    static std::size_t s_offStartOffset = 0x18;   // SE/VR/1.6.640 0x18, later AE 0x20
    // Decoded bytes the stream has handed out so far (DoRead adds each read):
    // SE/VR/1.6.640 0x30, later AE 0x38.
    static std::size_t s_offServed      = 0x30;
    // StreamBase flags: SE/VR/1.6.640 0x0C, later AE 0x10. Vanilla DoRead and
    // DoSeek return 8 (unsupported) unless kDecoding is set.
    static std::size_t s_offFlags       = 0x0C;
    static constexpr uint32_t kDecoding = 0x10;
    // BSResource::Stream slots: 0 destructor, 2 DoClose, 5 DoClone,
    // 6 DoRead, 8 DoSeek.
    static constexpr std::size_t kHookedSlots[] = { 0, 2, 5, 6, 8 };

    // ========================================================================
    // QPC timing
    // ========================================================================

    static int64_t s_qpcFreq = 0;

    static int64_t QpcNow() {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }

    static double TicksToMs(int64_t ticks) {
        return s_qpcFreq > 0 ? (ticks * 1000.0 / s_qpcFreq) : 0.0;
    }

    // ========================================================================
    // Stats
    // ========================================================================

    static std::atomic<uint64_t> s_parallel{ 0 }, s_blocks{ 0 }, s_bytesIn{ 0 }, s_bytesOut{ 0 }, s_ticks{ 0 },
        s_sequential{ 0 }, s_engine{ 0 }, s_notRepacked{ 0 }, s_passthrough{ 0 }, s_small{ 0 }, s_smallPieces{ 0 },
        s_smallBytes{ 0 };

    // How the game reads compressed entries: the first read of each stream,
    // whole or in pieces, by entry size; follow-up reads; and which threads.
    static std::atomic<uint64_t> s_firstWhole[2]{}, s_firstPartial[2]{}, s_firstBytes[2][2]{}, s_continued{ 0 },
        s_firstPartialSize[ReadPatterns::kSizeBuckets]{};

#ifdef _MSC_VER
#    pragma warning(push)
#    pragma warning(disable : 4324)  // structure was padded due to alignas(64)
#endif
    struct alignas(64) ThreadSlot {
        std::atomic<uint32_t> id{ 0 };
        std::atomic<uint64_t> streams{ 0 }, bytes{ 0 };
    };
#ifdef _MSC_VER
#    pragma warning(pop)
#endif
    static ThreadSlot s_threads[ReadPatterns::kThreads];

    static ThreadSlot* MyThreadSlot() noexcept
    {
        thread_local ThreadSlot* cached = []() -> ThreadSlot* {
            const uint32_t tid = GetCurrentThreadId();
            for (uint32_t i = 0, slot = (tid * 2654435761u) >> 27; i < ReadPatterns::kThreads;
                 ++i, slot = (slot + 1) % ReadPatterns::kThreads) {
                uint32_t cur = s_threads[slot].id.load(std::memory_order_acquire);
                if (cur == 0 && s_threads[slot].id.compare_exchange_strong(cur, tid, std::memory_order_acq_rel))
                    cur = tid;
                if (cur == tid) return &s_threads[slot];
            }
            return nullptr;
        }();
        return cached;
    }

    static void NoteRead(uint32_t totalSize, std::uint64_t requested, uint32_t served) noexcept
    {
        if (served != 0) {
            s_continued.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const int large = totalSize >= kParallelThreshold ? 1 : 0;
        const bool whole = requested >= totalSize;
        (whole ? s_firstWhole : s_firstPartial)[large].fetch_add(1, std::memory_order_relaxed);
        s_firstBytes[large][whole ? 0 : 1].fetch_add(totalSize, std::memory_order_relaxed);
        if (!whole && large) {
            int bucket = 0;
            for (std::uint64_t limit = 16; bucket + 1 < ReadPatterns::kSizeBuckets && requested > limit; limit *= 16)
                ++bucket;
            s_firstPartialSize[bucket].fetch_add(1, std::memory_order_relaxed);
        }
        if (auto* slot = MyThreadSlot()) {
            slot->streams.fetch_add(1, std::memory_order_relaxed);
            slot->bytes.fetch_add(totalSize, std::memory_order_relaxed);
        }
    }

    // ========================================================================
    // Repacked archives: built once in the background, then published and
    // never changed or freed — the handles live as long as the game.
    // ========================================================================

    static std::atomic<const ArchiveIndex::Index*> s_index{ nullptr };

    static void BuildIndex(const fs::path& dataDir)
    {
        try {
            const auto t0 = QpcNow();
            auto index = ArchiveIndex::Build(dataDir);
            logger::info("indexed {} archives, {} of them repacked ({} compressed entries) in {:.1f} ms",
                index->archives.size(), index->repacked, index->entries.size(), TicksToMs(QpcNow() - t0));
            for (const auto& a : index->archives)
                if (a.repacked) logger::info("  [REPACKED] {}", a.name);
            s_index.store(index.release(), std::memory_order_release);
        } catch (const std::exception& e) {
            logger::error("archive indexing failed: {}", e.what());
        } catch (...) {
            logger::error("archive indexing failed: unknown error");
        }
    }

    static bool DecompressSequentialLZ4F(const uint8_t* src, uint32_t srcLen,
                                          uint8_t* dst, uint32_t dstLen) noexcept
    {
        struct ThreadDctx
        {
            LZ4F_dctx* ctx{ nullptr };
            ThreadDctx() { (void)LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION); }
            ~ThreadDctx()
            {
                if (ctx) LZ4F_freeDecompressionContext(ctx);
            }
        };
        thread_local ThreadDctx dctx;
        if (!dctx.ctx)
            return false;
        LZ4F_decompressOptions_t opts{};
        opts.stableDst = 1;
        size_t srcSz = srcLen;
        size_t dstSz = dstLen;
        const size_t ret = LZ4F_decompress(dctx.ctx, dst, &dstSz, src, &srcSz, &opts);
        if (ret != 0 || dstSz != dstLen) {
            LZ4F_resetDecompressionContext(dctx.ctx);
            return false;
        }
        return true;
    }

    static constexpr std::size_t kScratchKeepMax = 32ull << 20;  // keep up to 32 MiB per thread without pinning outliers

    static void TrimScratch(ServedStreams::Bytes& a_buf) noexcept
    {
        if (a_buf.capacity() > kScratchKeepMax) {
            ServedStreams::Bytes().swap(a_buf);
        }
    }

    // ========================================================================
    // DoRead vtable hook
    // ========================================================================

    // BSResource::ErrorCode: the hooks pass the engine's value on, or answer kNone.
    enum class ErrorCode : std::uint32_t
    {
        kNone = 0,
    };
    // BSTSmartPointer<BSResource::Stream>: DoClone's result, one pointer.
    struct StreamPointer
    {
        void* stream;
    };

    using DoRead_fn = ErrorCode (__thiscall*)(
        const void* self,
        void* a_buffer, std::uint64_t a_bytes, std::uint64_t& a_read);
    using DoSeek_fn = ErrorCode (__fastcall*)(
        const void* self, std::int64_t a_offset, std::uint32_t a_mode, std::uint64_t& a_pos);
    using DoClone_fn = void (__fastcall*)(const void* self, StreamPointer& a_out);
    using DoClose_fn = void (__fastcall*)(void* self);
    using Dtor_fn = void* (__fastcall*)(void* self, std::uint32_t a_flags);

    static DoRead_fn s_origDoRead = nullptr;
    static DoSeek_fn s_origDoSeek = nullptr;
    static DoClone_fn s_origDoClone = nullptr;
    static DoClose_fn s_origDoClose = nullptr;
    static Dtor_fn s_origDtor = nullptr;

    // The slots hooked, what they held before and what they hold now.
    struct Slot
    {
        std::size_t index;
        const char* name;
        std::uintptr_t original;
        std::uintptr_t hook;
    };
    static std::uintptr_t* s_vtable = nullptr;
    static std::vector<Slot> s_slots;

    // The archive stream vtables as they were when this plugin loaded, before
    // plugins that load after it could change them (see UndoHooksOf).
    static constexpr std::size_t kVtableSlots = 13;
    static std::uintptr_t s_compressedBefore[kVtableSlots]{};
    static std::uintptr_t* s_archiveVtable = nullptr;
    static std::uintptr_t s_archiveReadBefore = 0;  // ArchiveStream::DoRead, slot 6
    static std::atomic<int> s_totalCalls{0};

    // Decoded entries of streams that read them in pieces. 256 MiB holds a
    // handful of large textures in flight; a stream beyond it stays with the
    // engine. Never destroyed: streams may still close during process exit.
    static ServedStreams::Table& s_served = *new ServedStreams::Table(256ull << 20);
    static std::atomic<uint64_t> s_pieceStreams{ 0 }, s_pieceReads{ 0 };

    // The stream's own count of decoded bytes handed out, as the engine keeps it.
    static uint32_t& ServedOf(const void* self)
    {
        return *reinterpret_cast<uint32_t*>(reinterpret_cast<std::uintptr_t>(self) + s_offServed);
    }

    // Whether the stream's entry can be served by us at all: large entries,
    // and with bServeSmallEntries every entry.
    static bool Tracked(uint32_t a_totalSize)
    {
        return a_totalSize >= kParallelThreshold || Settings::bServeSmallEntries;
    }

    static bool Tracked(const void* self)
    {
        return Tracked(*reinterpret_cast<const uint32_t*>(reinterpret_cast<std::uintptr_t>(self) + s_offTotalSize));
    }

    // The entry a stream reads: where it starts and its decoded size.
    static std::uint64_t EntryTag(const void* self)
    {
        const auto* bytes = reinterpret_cast<const uint8_t*>(self);
        return (std::uint64_t{ *reinterpret_cast<const uint32_t*>(bytes + s_offStartOffset) } << 32) |
               *reinterpret_cast<const uint32_t*>(bytes + s_offTotalSize);
    }

    static ErrorCode Passthrough(std::atomic<uint64_t>& counter, const void* self,
        void* a_buffer, std::uint64_t a_bytes, std::uint64_t& a_read)
    {
        counter.fetch_add(1, std::memory_order_relaxed);
        return s_origDoRead(self, a_buffer, a_bytes, a_read);
    }

    static std::atomic<uint64_t> s_verifyEntries{ 0 }, s_verifyReads{ 0 }, s_verifyBytes{ 0 }, s_verifyMismatches{ 0 },
        s_verifyUnfollowed{ 0 };

    // bVerify: the engine answers the read as if the plugin were not there.
    // For a large repacked entry the same bytes are then cut from the
    // plugin's parallel decode of the entry, at the stream's own position
    // before the read, and compared. The decode is kept for the stream's later
    // reads, so the entry is followed through every piece and seek. With
    // bServeSmallEntries, small entries of every archive are decoded (on this
    // thread, as ServeSmall does) and compared the same way.
    static ErrorCode VerifyRead(const void* self, uint32_t a_total, uint32_t a_start,
        void* a_buffer, std::uint64_t a_bytes, std::uint64_t& a_read)
    {
        const uint32_t before = ServedOf(self);
        const auto rc = s_origDoRead(self, a_buffer, a_bytes, a_read);
        const auto* index = s_index.load(std::memory_order_acquire);
        if (rc != ErrorCode::kNone || a_read == 0 || !Tracked(a_total) || !index)
            return rc;
        const bool isSmall = a_total < kParallelThreshold;
        const auto tag = EntryTag(self);
        auto decoded = s_served.Find(self, tag);
        if (!decoded) {
            if (before != 0)
                return rc;  // the entry was not followed from its start
            std::vector<uint8_t> raw;
            std::vector<Lz4Blocks::Block> blocks;
            if (!ArchiveIndex::ReadEntry(*index, a_start, a_total, raw, isSmall) ||
                (!isSmall && (!Lz4Blocks::Parse(raw.data() + 4, static_cast<uint32_t>(raw.size() - 4), a_total, blocks) ||
                               blocks.size() < 2)))
                return rc;  // not a repacked entry
            auto entry = std::make_shared<ServedStreams::Bytes>(a_total);
            const bool decodedOk = isSmall ? DecompressSequentialLZ4F(raw.data() + 4, static_cast<uint32_t>(raw.size() - 4),
                                                entry->data(), a_total)
                                          : BlockPool::Decode(raw.data() + 4, blocks, entry->data());
            if (!decodedOk) {
                if (s_verifyMismatches.fetch_add(1, std::memory_order_relaxed) < 20)
                    logger::error("VERIFY: entry at {:x} ({} bytes) failed to decode", a_start, a_total);
                return rc;
            }
            s_verifyEntries.fetch_add(1, std::memory_order_relaxed);
            decoded = entry;
            if (a_read < a_total) {
                if (s_served.Reserve(a_total))
                    s_served.Adopt(self, decoded, tag);
                else
                    s_verifyUnfollowed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        s_verifyReads.fetch_add(1, std::memory_order_relaxed);
        s_verifyBytes.fetch_add(a_read, std::memory_order_relaxed);
        if (std::uint64_t{ before } + a_read > decoded->size() ||
            std::memcmp(a_buffer, decoded->data() + before, static_cast<std::size_t>(a_read)) != 0) {
            if (s_verifyMismatches.fetch_add(1, std::memory_order_relaxed) < 20)
                logger::error("VERIFY: entry at {:x} ({} bytes): {} bytes read at {} differ", a_start, a_total, a_read, before);
        }
        if (std::uint64_t{ before } + a_read >= a_total)
            s_served.Release(self);
        return rc;
    }

    // bServeSmallEntries: a small entry (one block, or a few linked ones) is
    // read with one positioned read and decoded on this thread, straight into
    // the caller's buffer for a whole read; a read in pieces keeps the entry
    // for the stream's later reads, which then skip the engine's chunked decode.
    static ErrorCode ServeSmall(const ArchiveIndex::Index& a_index, const void* self, uint32_t totalSize,
        uint32_t startOffset, void* a_buffer, std::uint64_t a_bytes, std::uint64_t& a_read)
    {
        thread_local ServedStreams::Bytes raw;  // NoInit + keeps capacity: no zero-fill or alloc per entry
        std::size_t prefix = 0;
        if (!ArchiveIndex::ReadEntry(a_index, startOffset, totalSize, raw, true, nullptr, &prefix) ||
            raw.size() < prefix + 4)
            return Passthrough(s_notRepacked, self, a_buffer, a_bytes, a_read);
        const bool whole = a_bytes >= totalSize;
        std::shared_ptr<ServedStreams::Bytes> piece;
        auto* dst = static_cast<uint8_t*>(a_buffer);
        bool reserved = false;
        if (!whole) {
            if (!s_served.Reserve(totalSize))
                return Passthrough(s_passthrough, self, a_buffer, a_bytes, a_read);
            reserved = true;
            try {
                piece = std::make_shared<ServedStreams::Bytes>(totalSize);
            } catch (...) {
                s_served.Unreserve(totalSize);
                return Passthrough(s_passthrough, self, a_buffer, a_bytes, a_read);
            }
            dst = piece->data();
        }
        const uint8_t* compData = raw.data() + prefix + 4;
        const auto compDataLen = static_cast<uint32_t>(raw.size() - prefix - 4);
        if (!DecompressSequentialLZ4F(compData, compDataLen, dst, totalSize)) {
            if (reserved)
                s_served.Unreserve(totalSize);
            return Passthrough(s_engine, self, a_buffer, a_bytes, a_read);
        }
        s_small.fetch_add(1, std::memory_order_relaxed);
        s_smallBytes.fetch_add(totalSize, std::memory_order_relaxed);
        auto& served = ServedOf(self);
        if (piece) {
            s_smallPieces.fetch_add(1, std::memory_order_relaxed);
            s_served.Adopt(self, piece, EntryTag(self));
            a_read = ServedStreams::Serve(*piece, served, a_buffer, a_bytes);
            return ErrorCode::kNone;
        }
        served = totalSize;
        a_read = totalSize;
        return ErrorCode::kNone;
    }

    static ErrorCode __fastcall Hook_DoRead(
        const void* self,
        void* a_buffer, std::uint64_t a_bytes, std::uint64_t& a_read)
    {
        const auto* bytes = reinterpret_cast<const uint8_t*>(self);
        const auto totalSize   = *reinterpret_cast<const uint32_t*>(bytes + s_offTotalSize);
        const auto startOffset = *reinterpret_cast<const uint32_t*>(bytes + s_offStartOffset);
        const auto flags       = *reinterpret_cast<const uint32_t*>(bytes + s_offFlags);
        auto& served           = ServedOf(self);
        NoteRead(totalSize, a_bytes, served);
        try {
            if (Settings::bVerify)
                return VerifyRead(self, totalSize, startOffset, a_buffer, a_bytes, a_read);

            // A stream we serve in pieces: every read comes from its decoded entry
            // while the stream is open (kDecoding). Only large entries are served
            // unless bServeSmallEntries; small reads skip the table entirely.
            if ((flags & kDecoding) && Tracked(totalSize)) {
                if (auto buffer = s_served.Find(self, EntryTag(self))) {
                    a_read = ServedStreams::Serve(*buffer, served, a_buffer, a_bytes);
                    s_pieceReads.fetch_add(1, std::memory_order_relaxed);
                    if (served >= buffer->size())
                        s_served.Release(self);
                    return ErrorCode::kNone;
                }
            }

            // Only a stream's first read is taken over: once the engine has decoded
            // part of an entry, the rest must come from the engine too. A first
            // read of the whole entry is decoded straight into the caller's
            // buffer; a smaller one decodes the whole entry for this stream and
            // serves its later reads from that (in overwrite mode only whole reads).
            const auto* index = s_index.load(std::memory_order_acquire);
            const bool whole = a_bytes >= totalSize;
            if (!Settings::bEnableParallel || !index || served != 0 || !(flags & kDecoding) ||
                (!whole && !Settings::bFullReplace))
                return Passthrough(s_passthrough, self, a_buffer, a_bytes, a_read);
            if (totalSize < kParallelThreshold) {
                if (!Settings::bServeSmallEntries || !Settings::bFullReplace)
                    return Passthrough(s_passthrough, self, a_buffer, a_bytes, a_read);
                return ServeSmall(*index, self, totalSize, startOffset, a_buffer, a_bytes, a_read);
            }

            thread_local ServedStreams::Bytes raw;
            const ArchiveIndex::Archive* archive = nullptr;
            std::size_t prefix = 0;
            if (!ArchiveIndex::ReadEntry(*index, startOffset, totalSize, raw, false, &archive, &prefix) ||
                raw.size() < prefix + 4) {
                TrimScratch(raw);
                return Passthrough(s_notRepacked, self, a_buffer, a_bytes, a_read);
            }

            // Skip optional embedded name + 4-byte original-size prefix; the rest is the LZ4 frame.
            const uint8_t* compData = raw.data() + prefix + 4;
            const auto compDataLen = static_cast<uint32_t>(raw.size() - prefix - 4);

            thread_local std::vector<Lz4Blocks::Block> blocks;
            if (!Lz4Blocks::Parse(compData, compDataLen, totalSize, blocks) || blocks.size() < 2) {
                // Single-block or block-linked frame: no parallelism to gain.
                TrimScratch(raw);
                return Passthrough(s_notRepacked, self, a_buffer, a_bytes, a_read);
            }

            // ── Parallel decompression ──
            const int cnt = s_totalCalls.fetch_add(1, std::memory_order_relaxed);
            auto t0 = QpcNow();

            // Full-replace path (bFullReplace=1): decode straight into the engine's
            // output buffer (or, for a read in pieces, into this stream's entry)
            // and return WITHOUT calling the original — the engine never
            // decompresses this entry. That bypass is the whole point.
            // Safe-overwrite path (bFullReplace=0) keeps the engine call as a
            // compatibility fallback.
            uint8_t* dst = static_cast<uint8_t*>(a_buffer);
            ServedStreams::Bytes temp;
            std::shared_ptr<ServedStreams::Bytes> piece;
            bool reserved = false;
            if (!whole) {
                if (!s_served.Reserve(totalSize)) {  // too much held already: the engine reads it
                    TrimScratch(raw);
                    return Passthrough(s_passthrough, self, a_buffer, a_bytes, a_read);
                }
                reserved = true;
                try {
                    piece = std::make_shared<ServedStreams::Bytes>(totalSize);
                } catch (...) {
                    s_served.Unreserve(totalSize);
                    TrimScratch(raw);
                    return Passthrough(s_passthrough, self, a_buffer, a_bytes, a_read);
                }
                dst = piece->data();
            } else if (!Settings::bFullReplace) {
                temp.resize(totalSize);
                dst = temp.data();
            }

            bool ok = BlockPool::Decode(compData, blocks, dst);
            if (!ok) {
                ok = DecompressSequentialLZ4F(compData, compDataLen, dst, totalSize);
                if (ok) s_sequential.fetch_add(1, std::memory_order_relaxed);
            }
            TrimScratch(raw);

            if (!ok) {
                // Corrupt frame → safe engine path.
                if (reserved)
                    s_served.Unreserve(totalSize);
                // Only the first ones: a damaged archive would fill the log. The
                // summaries count them all ("handed to the engine").
                static std::atomic<int> s_failuresLogged{ 0 };
                if (const int n = s_failuresLogged.fetch_add(1, std::memory_order_relaxed); n < 20)
                    logger::error("{}: the entry at offset {:x} ({} -> {} bytes) did not decode; handed to the game's own "
                                  "decoder{}", archive ? archive->name : "?", startOffset, compDataLen, totalSize,
                        n == 19 ? " (further failures are only counted)" : "");
                return Passthrough(s_engine, self, a_buffer, a_bytes, a_read);
            }

            auto dt = QpcNow() - t0;
            s_ticks.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
            s_parallel.fetch_add(1, std::memory_order_relaxed);
            s_blocks.fetch_add(blocks.size(), std::memory_order_relaxed);
            s_bytesIn.fetch_add(compDataLen, std::memory_order_relaxed);
            s_bytesOut.fetch_add(totalSize, std::memory_order_relaxed);
            if (Settings::bEnableLogging && cnt < 200)
                logger::info("PARALLEL #{}: off={:x} {} -> {} ({:.3f}ms) [{}blk]{}",
                    cnt, startOffset, compDataLen, totalSize, TicksToMs(dt),
                    blocks.size(), Settings::bFullReplace ? "" : " (overwrite)");

            if (piece) {
                s_pieceStreams.fetch_add(1, std::memory_order_relaxed);
                s_served.Adopt(self, piece, EntryTag(self));
                a_read = ServedStreams::Serve(*piece, served, a_buffer, a_bytes);
                return ErrorCode::kNone;
            }

            if (Settings::bFullReplace) {
                // Keep the stream's own count in step, as the engine would: a
                // caller reading on until 0 bytes come back gets end-of-entry.
                served = totalSize;
                a_read = totalSize;
                return ErrorCode::kNone;
            }

            // Overwrite mode: run the engine to set up its state, then replace output.
            auto engineResult = s_origDoRead(self, a_buffer, a_bytes, a_read);
            if (engineResult == ErrorCode::kNone && a_read == totalSize)
                std::memcpy(a_buffer, temp.data(), totalSize);
            return engineResult;
        } catch (...) {
            return Passthrough(s_engine, self, a_buffer, a_bytes, a_read);
        }
    }

    // The engine only seeks forward from the current position (mode 1), by
    // decoding and discarding; a stream we serve skips within its entry.
    static ErrorCode __fastcall Hook_DoSeek(
        const void* self, std::int64_t a_offset, std::uint32_t a_mode, std::uint64_t& a_pos)
    {
        const auto flags = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(self) + s_offFlags);
        if (a_mode == 1 && a_offset >= 0 && !Settings::bVerify && (flags & kDecoding) && Tracked(self)) {
            if (auto buffer = s_served.Find(self, EntryTag(self))) {
                auto& served = ServedOf(self);
                (void)ServedStreams::Serve(*buffer, served, nullptr, static_cast<std::uint64_t>(a_offset));
                a_pos = served;
                if (served >= buffer->size())
                    s_served.Release(self);
                return ErrorCode::kNone;
            }
        }
        return s_origDoSeek(self, a_offset, a_mode, a_pos);
    }

    // A clone of a stream we serve continues from the same decoded entry.
    static void __fastcall Hook_DoClone(const void* self, StreamPointer& a_out)
    {
        s_origDoClone(self, a_out);
        if (a_out.stream && Tracked(self))
            s_served.Share(self, a_out.stream);
    }

    // DoClose sets totalSize to the compressed size, so a served stream is
    // released before the engine closes it; a stream destroyed without a
    // close still has its decoded size.
    static void __fastcall Hook_DoClose(void* self)
    {
        if (Tracked(self))
            s_served.Release(self);
        s_origDoClose(self);
    }

    static void* __fastcall Hook_Dtor(void* self, std::uint32_t a_flags)
    {
        if (Tracked(self))
            s_served.Release(self);
        return s_origDtor(self, a_flags);
    }

    // Replaces one vtable slot; assigns a_orig BEFORE writing the slot so no
    // concurrent thread can enter the hook while s_orig* is null.
    template <class Fn>
    static bool PatchSlot(std::uintptr_t* a_vtable, std::size_t a_slot, const char* a_name, Fn a_hook, Fn& a_orig)
    {
        const auto original = a_vtable[a_slot];
        const auto hook = reinterpret_cast<std::uintptr_t>(a_hook);
        a_orig = reinterpret_cast<Fn>(original);
        DWORD oldProtect = 0;
        if (!VirtualProtect(&a_vtable[a_slot], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
            logger::error("VirtualProtect failed for {} slot {} (Windows error {})", a_name, a_slot, GetLastError());
            return false;
        }
        a_vtable[a_slot] = hook;
        DWORD ignored = 0;
        VirtualProtect(&a_vtable[a_slot], sizeof(void*), oldProtect, &ignored);
        s_slots.push_back({ a_slot, a_name, original, hook });
        return true;
    }

    // module+offset, so an address can be looked up in the disassembly.
    static std::string Describe(std::uintptr_t address)
    {
        char module[MAX_PATH] = "?";
        HMODULE mod = nullptr;
        std::uintptr_t offset = address;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(address), &mod) &&
            GetModuleFileNameA(mod, module, sizeof(module))) {
            offset -= reinterpret_cast<std::uintptr_t>(mod);
        }
        const char* base = std::strrchr(module, '\\');
        return std::format("{}+{:X}", base ? base + 1 : module, offset);
    }

    // Committed executable memory: the engine's code, or a plugin that hooked
    // the slot before us and gets the calls we pass on.
    static bool IsCode(std::uintptr_t a_address)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!a_address || !VirtualQuery(reinterpret_cast<const void*>(a_address), &mbi, sizeof(mbi)))
            return false;
        constexpr DWORD kExecute = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        return mbi.State == MEM_COMMIT && (mbi.Protect & kExecute) && !(mbi.Protect & PAGE_GUARD);
    }

    // The decorated class name in a vtable's RTTI: the pointer before the vtable
    // leads to its complete object locator, whose type descriptor (an RVA at
    // +0x0C) holds the name at +0x10. Empty when anything lies outside the image.
    static std::string_view RttiName(std::uintptr_t a_image, std::uintptr_t a_imageEnd, std::uintptr_t a_vtable)
    {
        constexpr std::size_t kNameMax = 128;
        if (a_vtable < a_image + sizeof(std::uintptr_t) || a_vtable >= a_imageEnd)
            return {};
        const auto locator = *reinterpret_cast<const std::uintptr_t*>(a_vtable - sizeof(std::uintptr_t));
        if (locator < a_image || locator >= a_imageEnd || a_imageEnd - locator < 0x18)
            return {};
        const auto rva = *reinterpret_cast<const std::uint32_t*>(locator + 0x0C);
        if (rva > a_imageEnd - a_image || a_imageEnd - (a_image + rva) < 0x10 + kNameMax)
            return {};
        const auto name = a_image + rva + 0x10;
        const auto* text = reinterpret_cast<const char*>(name);
        return { text, strnlen(text, kNameMax) };
    }

    // ========================================================================
    // Install
    // ========================================================================

    bool Supported()
    {
        const auto version = Game::ExeVersion();
        const bool vr = Game::IsVR();
        const auto layout = RuntimePolicy::Verified(vr, version.major, version.minor, version.patch, version.build);
        const auto vtables = RuntimePolicy::VtablesOf(vr, version.major, version.minor, version.patch, version.build);
        if (!layout || !vtables) {
            logger::critical("Skyrim{} {} is not a runtime Faster Archives was checked against, so it stays off. "
                             "Repacked archives still load there, decoded by the game on one core.",
                vr ? " VR" : "", version.String());
            return false;
        }
        s_offStartOffset = layout->startOffset;
        s_offServed = layout->served;
        s_offFlags = layout->flags;

        // The vtable must lie in the game executable, carry the RTTI name of
        // CompressedArchiveStream (a modified executable with the same version
        // number does not), and every slot to hook must lead to code before
        // anything is written.
        const auto image = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
        const auto imageEnd = image + nt->OptionalHeader.SizeOfImage;
        const auto vtableAddr = image + vtables->compressed;
        constexpr std::size_t kSlots = kVtableSlots;
        if (vtableAddr > imageEnd - kSlots * sizeof(std::uintptr_t)) {
            logger::critical("CompressedArchiveStream vtable {:x} is outside the game executable; Faster Archives stays off",
                vtableAddr);
            return false;
        }
        if (const auto name = RttiName(image, imageEnd, vtableAddr); name != ".?AVCompressedArchiveStream@BSResource@@") {
            const auto exeU8 = Game::ExePath().filename().u8string();
            logger::critical("the vtable at {}+{:X} is not CompressedArchiveStream's (RTTI name \"{}\"): this "
                             "executable differs from the checked {}; Faster Archives stays off",
                std::string(exeU8.begin(), exeU8.end()), vtables->compressed, name, version.String());
            return false;
        }
        auto* vtable = reinterpret_cast<std::uintptr_t*>(vtableAddr);
        for (const auto slot : kHookedSlots) {
            if (!IsCode(vtable[slot])) {
                logger::critical("CompressedArchiveStream slot {} leads to {:x}, which is not code; Faster Archives stays off",
                    slot, vtable[slot]);
                return false;
            }
        }
        s_vtable = vtable;
        std::copy_n(vtable, kSlots, s_compressedBefore);
        if (const auto archive = image + vtables->archive; archive <= imageEnd - kSlots * sizeof(std::uintptr_t) &&
                                                           RttiName(image, imageEnd, archive) == ".?AVArchiveStream@BSResource@@") {
            s_archiveVtable = reinterpret_cast<std::uintptr_t*>(archive);
            s_archiveReadBefore = s_archiveVtable[6];
        }
        logger::info("Skyrim{} {}: CompressedArchiveStream vtable at {:x}, flags +{:X}, start +{:X}, served +{:X}",
            vr ? " VR" : "", version.String(), vtableAddr, s_offFlags, s_offStartOffset, s_offServed);
        return true;
    }

    void Install(const fs::path& dataDir)
    {
        if (!s_vtable)
            return;
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        s_qpcFreq = freq.QuadPart;

        s_numWorkers = static_cast<uint32_t>(Settings::iThreadCount);
        if (s_numWorkers == 0) {
            unsigned hc = std::thread::hardware_concurrency();
            s_numWorkers = (std::max)(2u, hc > 2 ? hc - 2 : 2u);
        }
        BlockPool::Start(s_numWorkers);

        // Hook DoRead via CompressedArchiveStream vtable. Installed even when
        // nothing is repacked yet: passthrough is free, and the index is built
        // in the background so loading never waits for it.
        auto* vtable = s_vtable;

        // The other slots need nothing: writes, async streams and
        // end-of-stream are unsupported for compressed entries.
        PatchSlot(vtable, 0, "destructor", &Hook_Dtor, s_origDtor);
        PatchSlot(vtable, 2, "DoClose", &Hook_DoClose, s_origDoClose);
        PatchSlot(vtable, 5, "DoClone", &Hook_DoClone, s_origDoClone);
        PatchSlot(vtable, 6, "DoRead", &Hook_DoRead, s_origDoRead);
        PatchSlot(vtable, 8, "DoSeek", &Hook_DoSeek, s_origDoSeek);
        for (const auto& slot : s_slots)
            logger::info("  original {} at {}", slot.name, Describe(slot.original));

        logger::info("CompressedArchiveStream hooks installed: {} workers, parallel {}, full replace {}{}",
            s_numWorkers, Settings::bEnableParallel, Settings::bFullReplace,
            Settings::bServeSmallEntries ? ", small entries served too (experiment)" : "");

        std::thread([dataDir] { BuildIndex(dataDir); }).detach();
    }

    ReadPatterns GetReadPatterns() noexcept
    {
        ReadPatterns p;
        for (int large = 0; large < 2; ++large) {
            p.firstWhole[large] = s_firstWhole[large].load(std::memory_order_relaxed);
            p.firstPartial[large] = s_firstPartial[large].load(std::memory_order_relaxed);
            p.wholeBytes[large] = s_firstBytes[large][0].load(std::memory_order_relaxed);
            p.partialBytes[large] = s_firstBytes[large][1].load(std::memory_order_relaxed);
        }
        p.continued = s_continued.load(std::memory_order_relaxed);
        for (int i = 0; i < ReadPatterns::kSizeBuckets; ++i)
            p.firstPartialSize[i] = s_firstPartialSize[i].load(std::memory_order_relaxed);
        for (int i = 0; i < ReadPatterns::kThreads; ++i) {
            p.threadId[i] = s_threads[i].id.load(std::memory_order_acquire);
            p.threadStreams[i] = s_threads[i].streams.load(std::memory_order_relaxed);
            p.threadBytes[i] = s_threads[i].bytes.load(std::memory_order_relaxed);
        }
        return p;
    }

    Stats GetStats() noexcept
    {
        Stats s;
        s.parallel = s_parallel.load(std::memory_order_relaxed);
        s.blocks = s_blocks.load(std::memory_order_relaxed);
        s.bytesIn = s_bytesIn.load(std::memory_order_relaxed);
        s.bytesOut = s_bytesOut.load(std::memory_order_relaxed);
        s.decodeNs = s_qpcFreq > 0
            ? static_cast<uint64_t>(static_cast<double>(s_ticks.load(std::memory_order_relaxed)) * 1e9 / s_qpcFreq)
            : 0;
        s.sequential = s_sequential.load(std::memory_order_relaxed);
        s.engine = s_engine.load(std::memory_order_relaxed);
        s.notRepacked = s_notRepacked.load(std::memory_order_relaxed);
        s.passthrough = s_passthrough.load(std::memory_order_relaxed);
        s.pieceStreams = s_pieceStreams.load(std::memory_order_relaxed);
        s.pieceReads = s_pieceReads.load(std::memory_order_relaxed);
        s.smallEntries = s_small.load(std::memory_order_relaxed);
        s.smallPieces = s_smallPieces.load(std::memory_order_relaxed);
        s.smallBytes = s_smallBytes.load(std::memory_order_relaxed);
        s.heldBytes = s_served.Held();
        s.heldStreams = s_served.Streams();
        if (const auto* index = s_index.load(std::memory_order_acquire))
            s.archives = index->repacked;
        return s;
    }

    VerifyStats GetVerifyStats() noexcept
    {
        VerifyStats v;
        v.entries = s_verifyEntries.load(std::memory_order_relaxed);
        v.reads = s_verifyReads.load(std::memory_order_relaxed);
        v.bytes = s_verifyBytes.load(std::memory_order_relaxed);
        v.mismatches = s_verifyMismatches.load(std::memory_order_relaxed);
        v.unfollowed = s_verifyUnfollowed.load(std::memory_order_relaxed);
        return v;
    }

    std::string VerifyHook()
    {
        std::string problem;
        for (const auto& slot : s_slots) {
            const auto current = s_vtable[slot.index];
            if (current == slot.hook)
                continue;
            problem += std::format("{}CompressedArchiveStream::{} no longer leads to Faster Archives: it now points to {}",
                problem.empty() ? "" : "; ", slot.name, Describe(current));
        }
        return problem;
    }

    std::size_t UndoHooksOf(const void* a_module) noexcept
    {
        const auto owned = [a_module](std::uintptr_t a_address) {
            HMODULE owner = nullptr;
            return a_address &&
                   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(a_address), &owner) &&
                   owner == a_module;
        };
        const auto put = [](std::uintptr_t* a_slot, std::uintptr_t a_value) {
            DWORD oldProtect = 0;
            if (!VirtualProtect(a_slot, sizeof(*a_slot), PAGE_READWRITE, &oldProtect))
                return false;
            *a_slot = a_value;
            DWORD ignored = 0;
            VirtualProtect(a_slot, sizeof(*a_slot), oldProtect, &ignored);
            return true;
        };
        std::size_t undone = 0;
        if (s_vtable) {
            for (std::size_t i = 0; i < kVtableSlots; ++i) {
                if (!owned(s_vtable[i]))
                    continue;
                const auto ours = std::find_if(s_slots.begin(), s_slots.end(), [i](const Slot& s) { return s.index == i; });
                if (put(&s_vtable[i], ours != s_slots.end() ? ours->hook : s_compressedBefore[i]))
                    ++undone;
            }
        }
        if (s_archiveVtable && owned(s_archiveVtable[6])) {
            if (put(&s_archiveVtable[6], s_archiveReadBefore))
                ++undone;
        }
        return undone;
    }
}
