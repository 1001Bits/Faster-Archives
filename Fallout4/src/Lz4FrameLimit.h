#pragma once

// The game's archive reader (ReaderStream::StandardRead) feeds inflate input
// in 64 KiB slices on a fixed grid and ends a read when a call yields no
// output. A compressed LZ4 block whose header and data span more than one
// slice can leave a whole slice without a block end: LZ4 then buffers it and
// produces nothing, and the read ends early. With a 7-byte frame header and a
// 4-byte block header that needs a compressed block of 65526 bytes or more.
// Such blocks are stored uncompressed instead (at most 10 bytes larger):
// uncompressed blocks are copied out as their input arrives.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Lz4FrameLimit
{
inline constexpr std::size_t kMaxCompressedBlock = 65525;  // 7 + 4 + 65525 = 64 KiB
inline constexpr std::size_t kBlockSize = 64 * 1024;       // the repacker's LZ4F_max64KB
inline constexpr std::uint32_t kUncompressedFlag = 0x80000000u;

// Rewrites every compressed block of a_frame larger than kMaxCompressedBlock
// as an uncompressed block of the matching a_raw bytes. Frames with block or
// content checksums are returned unchanged (the repacker writes neither);
// an unparsable frame returns empty.
[[nodiscard]] inline std::vector<std::uint8_t> Apply(const std::vector<std::uint8_t>& a_frame,
    const std::uint8_t* a_raw, std::size_t a_rawSize)
{
    if (a_frame.size() < 7 || a_frame[0] != 0x04 || a_frame[1] != 0x22 || a_frame[2] != 0x4D || a_frame[3] != 0x18)
        return {};
    const std::uint8_t flg = a_frame[4];
    if (flg & 0x14u)  // block checksum (bit 4) or content checksum (bit 2)
        return a_frame;
    const std::size_t header = 4 + 2 + ((flg & 0x08u) ? 8 : 0) + ((flg & 0x01u) ? 4 : 0) + 1;
    if (a_frame.size() < header)
        return {};

    std::vector<std::uint8_t> out(a_frame.begin(), a_frame.begin() + static_cast<std::ptrdiff_t>(header));
    std::size_t at = header, block = 0;
    for (;;) {
        if (at + 4 > a_frame.size())
            return {};
        std::uint32_t word = 0;
        std::memcpy(&word, a_frame.data() + at, 4);
        if (word == 0) {  // EndMark
            out.insert(out.end(), a_frame.begin() + static_cast<std::ptrdiff_t>(at), a_frame.begin() + static_cast<std::ptrdiff_t>(at + 4));
            return out;
        }
        const std::size_t size = word & ~kUncompressedFlag;
        if (at + 4 + size > a_frame.size())
            return {};
        const std::size_t rawAt = block * kBlockSize;
        if (rawAt >= a_rawSize)
            return {};
        const std::size_t rawLen = (a_rawSize - rawAt) < kBlockSize ? (a_rawSize - rawAt) : kBlockSize;
        if (!(word & kUncompressedFlag) && size > kMaxCompressedBlock) {
            const std::uint32_t stored = static_cast<std::uint32_t>(rawLen) | kUncompressedFlag;
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(&stored);
            out.insert(out.end(), bytes, bytes + 4);
            out.insert(out.end(), a_raw + rawAt, a_raw + rawAt + rawLen);
        } else {
            out.insert(out.end(), a_frame.begin() + static_cast<std::ptrdiff_t>(at),
                a_frame.begin() + static_cast<std::ptrdiff_t>(at + 4 + size));
        }
        at += 4 + size;
        ++block;
    }
}
}  // namespace Lz4FrameLimit
