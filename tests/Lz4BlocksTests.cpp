#include "TestBsa.h"

#include "Lz4Blocks.h"
#include "RepackEngine.h"

#include <cstdio>
#include <vector>

#include <lz4frame.h>

using namespace TestBsa;

namespace
{
Bytes FrameWith(const Bytes& a_raw, LZ4F_blockSizeID_t a_block, LZ4F_blockMode_t a_mode, bool a_blockChecksum,
    bool a_contentSize)
{
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = a_block;
    prefs.frameInfo.blockMode = a_mode;
    prefs.frameInfo.blockChecksumFlag = a_blockChecksum ? LZ4F_blockChecksumEnabled : LZ4F_noBlockChecksum;
    prefs.frameInfo.contentSize = a_contentSize ? a_raw.size() : 0;
    Bytes out(LZ4F_compressFrameBound(a_raw.size(), &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), a_raw.data(), a_raw.size(), &prefs);
    CHECK(!LZ4F_isError(n));
    out.resize(LZ4F_isError(n) ? 0 : n);
    return out;
}

// What the plugin serves for a frame said to decode to a_total bytes: every
// block decoded on its own, in any order. False when it would refuse.
bool Serves(const Bytes& a_frame, std::size_t a_total, Bytes& a_out)
{
    std::vector<Lz4Blocks::Block> blocks;
    std::size_t end = 0;
    if (!Lz4Blocks::Parse(a_frame.data(), a_frame.size(), a_total, blocks, &end) || end != a_frame.size())
        return false;
    a_out.assign(a_total, 0xCD);
    for (auto it = blocks.rbegin(); it != blocks.rend(); ++it)  // order must not matter
        if (!Lz4Blocks::DecodeBlock(a_frame.data(), *it, a_out.data()))
            return false;
    return true;
}

bool DecodesLikeThePlugin(const Bytes& a_frame, const Bytes& a_raw)
{
    Bytes out;
    return Serves(a_frame, a_raw.size(), out) && out == a_raw;
}
}  // namespace

int main()
{
    // The repacker's frame at 64 KiB and 256 KiB block boundaries, compressible and not.
    for (const std::size_t n : { 0u, 1u, 1000u, 65535u, 65536u, 65537u, 131072u, 262143u, 262144u, 262145u, 524288u, 1'000'000u }) {
        for (const bool noise : { false, true }) {
            const auto raw = noise ? Noise(n, static_cast<unsigned>(n)) : Payload(n, static_cast<unsigned>(n));
            const auto frame = Repack::EncodeFrame(raw.data(), raw.size());
            CHECK(!frame.empty() && frame[4] == 0x64 && frame[5] == 0x40);
            CHECK(DecodesLikeThePlugin(frame, raw));
            std::vector<Lz4Blocks::Block> blocks;
            CHECK(Lz4Blocks::Parse(frame.data(), frame.size(), raw.size(), blocks) && blocks.size() == (n + 65535) / 65536);
            // The wrong total is refused, never served short or long.
            Bytes out;
            CHECK(!Serves(frame, raw.size() + 1, out));
            if (n > 0) CHECK(!Serves(frame, raw.size() - 1, out));
            // A truncated frame is refused.
            if (frame.size() > 8) CHECK(!Lz4Blocks::Parse(frame.data(), frame.size() - 5, raw.size(), blocks));
        }
    }

    // Other independent layouts within 256 KiB blocks decode too (the Python prototype's 256 KiB frames).
    {
        const auto raw = Payload(700'000, 5);
        CHECK(DecodesLikeThePlugin(FrameWith(raw, LZ4F_max64KB, LZ4F_blockIndependent, false, false), raw));
        CHECK(DecodesLikeThePlugin(FrameWith(raw, LZ4F_max64KB, LZ4F_blockIndependent, true, true), raw));
        CHECK(DecodesLikeThePlugin(FrameWith(raw, LZ4F_max256KB, LZ4F_blockIndependent, true, false), raw));
    }

    // Linked blocks and blocks over 256 KiB are left to a sequential decoder.
    {
        const auto raw = Payload(700'000, 6);
        std::vector<Lz4Blocks::Block> blocks;
        const auto linked = FrameWith(raw, LZ4F_max64KB, LZ4F_blockLinked, false, false);
        const auto big = FrameWith(raw, LZ4F_max4MB, LZ4F_blockIndependent, false, false);
        CHECK(!Lz4Blocks::Parse(linked.data(), linked.size(), raw.size(), blocks));
        CHECK(!Lz4Blocks::Parse(big.data(), big.size(), raw.size(), blocks));
        Lz4Blocks::Header h;
        CHECK(Lz4Blocks::ParseHeader(linked.data(), linked.size(), h) && !h.Parallel() && h.blockMax == 65536);
        CHECK(Lz4Blocks::ParseHeader(big.data(), big.size(), h) && !h.Parallel() && h.blockMax == (1u << 20));  // 4 MiB asked, 1 MiB holds it
    }

    // Damaged block data is reported, not served.
    {
        const auto raw = Payload(600'000, 7);
        auto frame = Repack::EncodeFrame(raw.data(), raw.size());
        std::vector<Lz4Blocks::Block> blocks;
        CHECK(Lz4Blocks::Parse(frame.data(), frame.size(), raw.size(), blocks) && blocks.size() == 10);
        if (blocks.size() == 10 && blocks[1].compressed) {
            frame[blocks[1].srcOffset + blocks[1].srcSize / 2] ^= 0x5A;
            frame[blocks[1].srcOffset + 1] ^= 0xFF;
            Bytes out(raw.size());
            const bool ok = Lz4Blocks::DecodeBlock(frame.data(), blocks[1], out.data());
            CHECK(!ok || !std::equal(out.begin() + blocks[1].dstOffset,
                              out.begin() + blocks[1].dstOffset + blocks[1].dstSize, raw.begin() + blocks[1].dstOffset));
        }
    }

    // Mismatched contentSize in header and uncompressed block size mismatch are refused.
    {
        const auto raw = Payload(200'000, 11);
        auto withCs = FrameWith(raw, LZ4F_max64KB, LZ4F_blockIndependent, false, true);
        std::vector<Lz4Blocks::Block> blocks;
        CHECK(Lz4Blocks::Parse(withCs.data(), withCs.size(), raw.size(), blocks));
        // Tamper header contentSize by +1
        withCs[6] ^= 1;
        CHECK(!Lz4Blocks::Parse(withCs.data(), withCs.size(), raw.size(), blocks));

        // Uncompressed block with srcSize != dstSize is refused by DecodeBlock.
        Lz4Blocks::Block badRaw{ 0, 10, 0, 20, false };
        Bytes buf(32, 0);
        CHECK(!Lz4Blocks::DecodeBlock(buf.data(), badRaw, buf.data()));
    }

    // Not a frame.
    {
        const Bytes junk(64, 0x78);
        Lz4Blocks::Header h;
        std::vector<Lz4Blocks::Block> blocks;
        CHECK(!Lz4Blocks::ParseHeader(junk.data(), junk.size(), h));
        CHECK(!Lz4Blocks::Parse(junk.data(), junk.size(), 100, blocks));
    }

    if (!g_failed) std::printf("Lz4Blocks: all checks passed\n");
    return g_failed ? 1 : 0;
}
