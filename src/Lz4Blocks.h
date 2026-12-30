#pragma once

// LZ4 frame header and block table, and per-block decoding.
//
// The plugin decodes the blocks of an independent-block frame in parallel with
// exactly these functions, and the repacker runs the same code over every frame
// it writes or keeps, so the tests and the repack verification exercise what
// the game will run. Game-independent and header-only.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <lz4.h>

namespace Lz4Blocks
{
inline constexpr std::uint32_t kMagic = 0x184D2204;
// The largest block a frame may use to count as decodable in parallel, and
// the size up to which entries are left as they are: smaller ones decode
// fast enough on one core. The repacker writes 64 KiB blocks (the Python
// prototype wrote 256 KiB, which still counts).
inline constexpr std::uint32_t kParallelBlockMax = 256u << 10;

struct Header
{
    std::size_t size{ 0 };       // header bytes, including the header checksum
    std::uint32_t blockMax{ 0 };  // decoded bytes per block (the last may be shorter)
    bool independent{ false };
    bool blockChecksum{ false };
    bool contentSize{ false };
    bool contentChecksum{ false };
    bool dictionary{ false };

    // Blocks that can be decoded on any core, each on its own.
    [[nodiscard]] bool Parallel() const noexcept
    {
        return independent && !dictionary && blockMax <= kParallelBlockMax;
    }
};

[[nodiscard]] inline bool IsFrameStart(const std::uint8_t* a_p, std::size_t a_n) noexcept
{
    return a_n >= 4 && a_p[0] == 0x04 && a_p[1] == 0x22 && a_p[2] == 0x4D && a_p[3] == 0x18;
}

// False when a_p does not start with a complete, supported LZ4 frame header.
[[nodiscard]] inline bool ParseHeader(const std::uint8_t* a_p, std::size_t a_n, Header& a_h) noexcept
{
    if (a_n < 7 || !IsFrameStart(a_p, a_n))
        return false;
    const std::uint8_t flg = a_p[4];
    const std::uint8_t bd = a_p[5];
    if ((flg >> 6) != 1 || (flg & 0x02) || (bd & 0x8F))  // version 01, reserved bits clear
        return false;
    const unsigned id = (bd >> 4) & 0x07;
    if (id < 4)
        return false;
    a_h = {};
    a_h.blockMax = 1u << (2 * id + 8);  // 4: 64 KiB, 5: 256 KiB, 6: 1 MiB, 7: 4 MiB
    a_h.independent = (flg & 0x20) != 0;
    a_h.blockChecksum = (flg & 0x10) != 0;
    a_h.contentSize = (flg & 0x08) != 0;
    a_h.contentChecksum = (flg & 0x04) != 0;
    a_h.dictionary = (flg & 0x01) != 0;
    a_h.size = 4 + 2 + (a_h.contentSize ? 8 : 0) + (a_h.dictionary ? 4 : 0) + 1;
    return a_n >= a_h.size;
}

struct Block
{
    std::uint32_t srcOffset{ 0 };  // within the frame
    std::uint32_t srcSize{ 0 };
    std::uint32_t dstOffset{ 0 };
    std::uint32_t dstSize{ 0 };    // exact decoded size
    bool compressed{ false };
};

// Splits a parallel frame (Header::Parallel) that decodes to a_total bytes into
// its blocks. Every block but the last decodes to exactly blockMax bytes, as
// LZ4F_compressFrame writes them, the last to the remainder. False for any
// other frame, or one that is truncated or does not add up to a_total: the
// caller then lets a sequential decoder handle it. a_frameEnd receives the
// frame's length including its end mark and content checksum.
[[nodiscard]] inline bool Parse(const std::uint8_t* a_frame, std::size_t a_size, std::uint64_t a_total,
    std::vector<Block>& a_out, std::size_t* a_frameEnd = nullptr)
{
    a_out.clear();
    Header h;
    if (!ParseHeader(a_frame, a_size, h) || !h.Parallel() || a_total > 0xFFFFFFFFull)
        return false;
    if (h.contentSize) {
        std::uint64_t headerSize = 0;
        std::memcpy(&headerSize, a_frame + 6, 8);
        if (headerSize != a_total)
            return false;
    }
    if (a_total > 0)
        a_out.reserve(static_cast<std::size_t>((a_total + h.blockMax - 1) / h.blockMax));
    std::size_t at = h.size;
    std::uint64_t out = 0;
    for (;;) {
        if (at + 4 > a_size)
            return false;
        std::uint32_t word = 0;
        std::memcpy(&word, a_frame + at, 4);
        at += 4;
        if (word == 0) {  // end mark
            if (out != a_total)
                return false;
            if (h.contentChecksum)
                at += 4;
            if (at > a_size)
                return false;
            if (a_frameEnd)
                *a_frameEnd = at;
            return true;
        }
        const bool compressed = (word & 0x80000000u) == 0;
        const std::uint32_t size = word & 0x7FFFFFFFu;
        if (out >= a_total || size == 0 || size > h.blockMax || at + size > a_size)
            return false;
        const auto left = a_total - out;
        const auto dst = static_cast<std::uint32_t>(left < h.blockMax ? left : h.blockMax);
        if (!compressed && size != dst)
            return false;
        a_out.push_back({ static_cast<std::uint32_t>(at), size, static_cast<std::uint32_t>(out), dst, compressed });
        at += size + (h.blockChecksum ? 4 : 0);
        out += dst;
    }
}

// Decodes one block into a_dst, the frame's whole output. True when it
// produced exactly the block's size.
[[nodiscard]] inline bool DecodeBlock(const std::uint8_t* a_frame, const Block& a_b, std::uint8_t* a_dst) noexcept
{
    if (!a_b.compressed) {
        if (a_b.srcSize != a_b.dstSize)
            return false;
        std::memcpy(a_dst + a_b.dstOffset, a_frame + a_b.srcOffset, a_b.srcSize);
        return true;
    }
    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(a_frame + a_b.srcOffset),
        reinterpret_cast<char*>(a_dst + a_b.dstOffset), static_cast<int>(a_b.srcSize), static_cast<int>(a_b.dstSize));
    return n == static_cast<int>(a_b.dstSize);
}

// Every block on the calling thread: what the plugin's workers produce together.
[[nodiscard]] inline bool DecodeAll(const std::uint8_t* a_frame, std::size_t a_size, std::uint8_t* a_dst,
    std::uint64_t a_total)
{
    std::vector<Block> blocks;
    if (!Parse(a_frame, a_size, a_total, blocks))
        return false;
    for (const auto& b : blocks)
        if (!DecodeBlock(a_frame, b, a_dst))
            return false;
    return true;
}
}  // namespace Lz4Blocks
