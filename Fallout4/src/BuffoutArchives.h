#pragma once

// Buffout 4 1.28.6 with ArchiveLimit = true (off by default) reads the game's
// general archives itself, with Ryan's bsa library and its own statically
// linked zlib 1.2.13, so those reads never reach the game's inflate and
// Faster Archives' decoder: a repacked archive made bsa throw a
// compression_error and the game crashed at startup. Its single call to zlib's
// uncompress, in bsa's chunk::decompress_into_zlib, is pointed at Faster
// Archives, which decodes LZ4 frames and passes everything else on unchanged.
// Offsets from Ghidra (Combined/Fallout4/Buffout4_1_28_6.dll); every byte is
// checked before anything is written, so another build is left alone.

#include <cstddef>
#include <cstdint>

#include <lz4frame.h>

namespace BuffoutArchives
{
// Patches a loaded Buffout4.dll 1.28.6, once. a_repacked: repacked archives in
// the load order, for the notice when another Buffout build with ArchiveLimit
// on cannot be patched.
void Install(std::size_t a_repacked);

// LZ4 files decoded for Buffout, and frames that failed.
[[nodiscard]] std::size_t Decoded() noexcept;
[[nodiscard]] std::size_t Failed() noexcept;

// The stored data of a repacked file: an LZ4 frame (zlib data never starts so).
[[nodiscard]] inline bool IsFrame(const unsigned char* a_source, unsigned long a_sourceLen) noexcept
{
    return a_sourceLen >= 4 && a_source[0] == 0x04 && a_source[1] == 0x22 && a_source[2] == 0x4D && a_source[3] == 0x18;
}

// Decodes one whole LZ4 frame the way zlib's uncompress fills its buffer: 0
// (Z_OK) with *a_destLen set to the bytes written, -3 (Z_DATA_ERROR) for a
// damaged or truncated frame, -5 (Z_BUF_ERROR) when a_dest is too small,
// -4 (Z_MEM_ERROR) without memory for the decoder.
[[nodiscard]] inline int DecodeFrame(unsigned char* a_dest, unsigned long* a_destLen, const unsigned char* a_source,
    unsigned long a_sourceLen) noexcept
{
    LZ4F_dctx* dctx = nullptr;
    if (LZ4F_isError(LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION)))
        return -4;
    const std::size_t capacity = *a_destLen;
    std::size_t produced = 0, consumed = 0;
    int result = -3;
    for (;;) {
        std::size_t out = capacity - produced, in = a_sourceLen - consumed;
        const std::size_t hint = LZ4F_decompress(dctx, a_dest + produced, &out, a_source + consumed, &in, nullptr);
        produced += out;
        consumed += in;
        if (LZ4F_isError(hint))
            break;  // damaged
        if (hint == 0) {
            result = 0;  // the whole frame
            break;
        }
        if (out == 0 && in == 0) {  // no progress: the buffer is full, or the frame ends early
            result = produced == capacity ? -5 : -3;
            break;
        }
    }
    LZ4F_freeDecompressionContext(dctx);
    *a_destLen = static_cast<unsigned long>(produced);
    return result;
}
}  // namespace BuffoutArchives
