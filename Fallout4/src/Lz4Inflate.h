#pragma once

// LZ4 frame decoding behind zlib's inflate() contract.
//
// Repacked archives store each compressed entry as one LZ4 frame (64 KiB
// independent blocks) where the original held a zlib stream. The game's
// callers keep driving inflate() exactly as before — the texture streamer with
// the whole packed chunk as input and 512 KiB output slices, the archive reader
// with ~64 KiB input slices — so the decoder has to honour the same contract:
// advance next_in/avail_in/total_in and next_out/avail_out/total_out, return
// Z_STREAM_END once the frame is complete, and never return Z_OK without
// progress (the reader loop treats that as a stall and gives up).
//
// Whole blocks with room for their output decode straight into the caller's buffer,
// without LZ4F and its context per frame; a call holding enough of them can use
// several CPU threads (BlockPool). Only frames as the repacker writes them qualify, and
// only while the stream stands exactly between two blocks. Everything else, and anything
// that does not decode cleanly, goes through LZ4F: the blocks are independent and these
// frames carry no checksums or size, so LZ4F can continue from any later block once it
// has been given the frame's header.
//
// Header-only and game-independent so the unit tests and the repacker's verify
// pass exercise exactly the code the plugin runs.

#include "BlockPool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <lz4frame.h>

namespace Lz4Inflate
{
// false: every frame through LZ4F (the tests and the benchmark compare the two).
inline std::atomic<bool> g_direct{ true };
// The blocks a call needs to go to several CPU threads; 0: one thread.
inline std::atomic<std::uint32_t> g_minBatch{ 0 };
inline std::atomic<std::uint64_t> g_batches{ 0 };     // calls that used several CPU threads
inline std::atomic<std::uint64_t> g_batchBytes{ 0 };  // ... and their output
inline std::atomic<std::uint64_t> g_lz4fCalls{ 0 };   // calls that needed LZ4F

// a_workers helpers beside the calling thread; none: one core.
inline void EnableMultiCore(unsigned a_workers, std::uint32_t a_minBatch) noexcept
{
    BlockPool::Start(a_workers);
    g_minBatch.store(BlockPool::Workers() ? a_minBatch : 0, std::memory_order_relaxed);
}

// zlib return codes understood by the game's callers.
inline constexpr int kOk = 0;
inline constexpr int kStreamEnd = 1;
inline constexpr int kDataError = -3;
inline constexpr int kMemError = -4;
inline constexpr int kBufError = -5;

// LZ4 frame magic 0x184D2204, little-endian on disk: 04 22 4D 18.
[[nodiscard]] inline bool IsFrameStart(const std::uint8_t* a_data, std::size_t a_size) noexcept
{
    return a_size >= 4 && a_data[0] == 0x04 && a_data[1] == 0x22 &&
           a_data[2] == 0x4D && a_data[3] == 0x18;
}

class Stream
{
public:
    Stream() = default;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    ~Stream() { Reset(); }

    // Release the decoder. The next Step() starts a fresh frame.
    void Reset() noexcept
    {
        if (m_ctx) {
            LZ4F_freeDecompressionContext(m_ctx);
            m_ctx = nullptr;
        }
        m_done = false;
        m_started = false;
        m_betweenBlocks = false;
        m_headerSkipped = false;
    }

    [[nodiscard]] bool Done() const noexcept { return m_done; }

    // One inflate() call. ZStream needs next_in, avail_in, total_in,
    // next_out, avail_out and total_out with zlib's meaning; the counters may
    // be 32-bit (Windows uLong) and wrap exactly as zlib's would.
    template <class ZStream>
    int Step(ZStream& a_strm) noexcept
    {
        if (m_done)
            return kStreamEnd;
        if (!m_started) {
            m_started = true;
            BeginBlocks(a_strm);
        }
        bool direct = false;
        while (m_betweenBlocks) {
            const auto got = DecodeWholeBlocks(a_strm);
            if (got == Blocks::kFrameEnd) {
                m_done = true;
                return kStreamEnd;
            }
            if (got == Blocks::kProgress || got == Blocks::kFullBatch) {
                direct = true;
                // Input used up, as zlib stops: still between two blocks for the next call. With
                // the output full too, but only if that call will yield output: otherwise LZ4F
                // stores the partial block below and the input is drained, so the reader refills
                // (it takes a call without output as the end of the data).
                if (a_strm.avail_in == 0 || (a_strm.avail_out == 0 && NextBlockIsWhole(a_strm)))
                    return kOk;
                if (got == Blocks::kFullBatch && a_strm.avail_out != 0)
                    continue;
            }
            m_betweenBlocks = false;  // LZ4F takes it from here, wherever it stops
        }

        if (!m_ctx && LZ4F_isError(LZ4F_createDecompressionContext(&m_ctx, LZ4F_VERSION))) {
            m_ctx = nullptr;
            return direct ? kOk : kMemError;
        }
        g_lz4fCalls.fetch_add(1, std::memory_order_relaxed);
        if (m_headerSkipped) {
            std::size_t headerSize = kHeader;
            std::size_t noOutput = 0;
            if (LZ4F_isError(LZ4F_decompress(m_ctx, a_strm.next_out, &noOutput, kRepackedHeader, &headerSize, nullptr)))
                return kDataError;
            m_headerSkipped = false;
        }

        std::size_t inSize = a_strm.avail_in;
        std::size_t outSize = a_strm.avail_out;
        std::size_t hint = LZ4F_decompress(m_ctx,
            a_strm.next_out, &outSize, a_strm.next_in, &inSize, nullptr);
        if (LZ4F_isError(hint))
            return kDataError;

        // LZ4F stops as soon as the output is full, possibly right after a
        // block header, leaving only part of that block unread. The next call
        // would then buffer it and produce nothing — and the archive reader
        // (ReaderStream::StandardRead) takes a call that yields no output as
        // the end of the data: a short read that shifts everything parsed
        // after it. zlib never stops like that. One more pass without output
        // space stores the partial block (input drained, so the reader refills)
        // or stages the next whole block (so the next call yields output).
        if (hint != 0 && outSize == a_strm.avail_out && inSize < a_strm.avail_in) {
            std::size_t moreIn = a_strm.avail_in - inSize;
            std::size_t noOut = 0;
            hint = LZ4F_decompress(m_ctx, a_strm.next_out + outSize, &noOut, a_strm.next_in + inSize, &moreIn, nullptr);
            if (LZ4F_isError(hint))
                return kDataError;
            inSize += moreIn;
        }

        a_strm.next_in += inSize;
        a_strm.avail_in -= static_cast<decltype(a_strm.avail_in)>(inSize);
        a_strm.total_in += static_cast<decltype(a_strm.total_in)>(inSize);
        a_strm.next_out += outSize;
        a_strm.avail_out -= static_cast<decltype(a_strm.avail_out)>(outSize);
        a_strm.total_out += static_cast<decltype(a_strm.total_out)>(outSize);

        if (hint == 0) {
            m_done = true;
            return kStreamEnd;
        }
        // zlib's own code for "no progress was possible": keeps the reader's
        // stall detection behaving exactly as it does for real zlib streams.
        return (inSize == 0 && outSize == 0 && !direct) ? kBufError : kOk;
    }

private:
    static constexpr std::uint32_t kBlock = 64 * 1024;
    static constexpr std::size_t kMaxBatch = 64;
    static constexpr std::size_t kHeader = 7;
    // Magic, FLG (independent blocks, nothing else), BD (64 KiB), header checksum: what the repacker writes.
    static constexpr std::uint8_t kRepackedHeader[kHeader] = { 0x04, 0x22, 0x4D, 0x18, 0x60, 0x40, 0x82 };

    enum class Blocks { kNone, kProgress, kFullBatch, kFrameEnd };

    template <class ZStream>
    static void Advance(ZStream& a_strm, std::size_t a_in, std::size_t a_out) noexcept
    {
        a_strm.next_in += a_in;
        a_strm.avail_in -= static_cast<decltype(a_strm.avail_in)>(a_in);
        a_strm.total_in += static_cast<decltype(a_strm.total_in)>(a_in);
        a_strm.next_out += a_out;
        a_strm.avail_out -= static_cast<decltype(a_strm.avail_out)>(a_out);
        a_strm.total_out += static_cast<decltype(a_strm.total_out)>(a_out);
    }

    template <class ZStream>
    [[nodiscard]] static bool NextBlockIsWhole(const ZStream& a_strm) noexcept
    {
        if (a_strm.avail_in < 4)
            return false;
        std::uint32_t header = 0;
        std::memcpy(&header, a_strm.next_in, 4);
        const std::uint64_t size = header & 0x7FFFFFFFu;
        return size <= kBlock && 4 + size <= a_strm.avail_in;
    }

    // A fresh frame exactly as the repacker writes it: its header is skipped, and given
    // to LZ4F only should LZ4F ever be needed.
    template <class ZStream>
    void BeginBlocks(ZStream& a_strm) noexcept
    {
        if (!g_direct.load(std::memory_order_relaxed) || a_strm.total_in != 0 || a_strm.total_out != 0 ||
            a_strm.avail_in < kHeader || std::memcmp(a_strm.next_in, kRepackedHeader, kHeader) != 0)
            return;
        Advance(a_strm, kHeader, 0);
        m_betweenBlocks = true;
        m_headerSkipped = true;
    }

    // Decodes the whole blocks of this call that fit the output. A block with another
    // block after it holds exactly 64 KiB; the one before the end of the frame or of the
    // input may be shorter, and is the last of a batch. Nothing changes unless all of
    // them decode: LZ4F then takes over from the first one, and reports what is wrong.
    template <class ZStream>
    [[nodiscard]] Blocks DecodeWholeBlocks(ZStream& a_strm) noexcept
    {
        const auto word = [&](std::size_t a_at) {
            std::uint32_t w = 0;
            std::memcpy(&w, a_strm.next_in + a_at, 4);
            return w;
        };
        std::array<BlockPool::Block, kMaxBatch> blocks;
        std::size_t count = 0, at = 0;
        std::uint32_t out = 0;
        bool frameEnd = false;
        const std::size_t avail = a_strm.avail_in;
        const std::uint32_t room = a_strm.avail_out;
        while (at + 4 <= avail) {
            const auto header = word(at);
            if (header == 0) {
                frameEnd = true;
                at += 4;
                break;
            }
            const auto size = header & 0x7FFFFFFFu;
            const auto next = at + 4 + size;
            if (count == kMaxBatch || size > kBlock || next > avail)
                break;
            const bool compressed = (header & 0x80000000u) == 0;
            const bool more = next + 4 <= avail && word(next) != 0;
            const std::uint32_t left = room - out;
            if (more ? left < kBlock : (left == 0 || (!compressed && size > left)))
                break;
            auto& block = blocks[count++];
            block.srcOffset = static_cast<std::uint32_t>(at + 4);
            block.srcSize = size;
            block.dstOffset = out;
            block.dstSize = (std::min)(left, kBlock);
            block.compressed = compressed;
            block.exact = more;
            at = next;
            if (!more) {
                if (next + 4 <= avail) {  // the end of the frame: the word after this block is 0
                    frameEnd = true;
                    at += 4;
                }
                break;
            }
            out += kBlock;
        }
        if (count == 0) {
            if (!frameEnd)
                return Blocks::kNone;
            Advance(a_strm, at, 0);
            return Blocks::kFrameEnd;
        }
        const auto minBatch = g_minBatch.load(std::memory_order_relaxed);
        const bool parallel = minBatch && count >= minBatch && BlockPool::Workers();
        if (!BlockPool::Decode(a_strm.next_in, blocks.data(), count, a_strm.next_out, parallel))
            return Blocks::kNone;
        const auto& last = blocks[count - 1];
        const std::uint32_t total = last.exact ? out : out + last.produced;
        const bool full = count == kMaxBatch;
        Advance(a_strm, at, total);
        if (parallel) {
            g_batches.fetch_add(1, std::memory_order_relaxed);
            g_batchBytes.fetch_add(total, std::memory_order_relaxed);
        }
        return frameEnd ? Blocks::kFrameEnd : (full ? Blocks::kFullBatch : Blocks::kProgress);
    }

    LZ4F_dctx* m_ctx{ nullptr };
    bool m_done{ false };
    bool m_started{ false };
    bool m_betweenBlocks{ false };
    bool m_headerSkipped{ false };
};
}  // namespace Lz4Inflate
