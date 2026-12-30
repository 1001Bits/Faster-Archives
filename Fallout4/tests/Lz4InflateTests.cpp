#include "BuffoutArchives.h"
#include "Lz4FrameLimit.h"
#include "Lz4Inflate.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

namespace
{
bool g_failed = false;

void Check(bool a_condition, const char* a_expression, int a_line)
{
    if (a_condition) return;
    g_failed = true;
    std::fprintf(stderr, "CHECK failed at line %d: %s\n", a_line, a_expression);
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

// Same field layout as the game's embedded zlib on x64 Windows (uLong = 32 bit).
struct GameZStream
{
    std::uint8_t* next_in;
    std::uint32_t avail_in;
    std::uint32_t total_in;
    std::uint8_t* next_out;
    std::uint32_t avail_out;
    std::uint32_t total_out;
};

// The repacker's settings: one frame per entry, 64 KiB independent blocks.
std::vector<std::uint8_t> Compress(const std::vector<std::uint8_t>& a_raw)
{
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = LZ4F_max64KB;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.compressionLevel = 9;
    std::vector<std::uint8_t> out(LZ4F_compressFrameBound(a_raw.size(), &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), a_raw.data(), a_raw.size(), &prefs);
    CHECK(!LZ4F_isError(n));
    out.resize(LZ4F_isError(n) ? 0 : n);
    return out;
}

std::vector<std::uint8_t> Payload(std::size_t a_size, unsigned a_seed, bool a_compressible)
{
    std::mt19937 rng(a_seed);
    std::vector<std::uint8_t> v(a_size);
    for (std::size_t i = 0; i < a_size; ++i) {
        if (a_compressible)
            v[i] = static_cast<std::uint8_t>((i / 7) % 23 + ((rng() & 0x1F) == 0 ? rng() : 0));
        else
            v[i] = static_cast<std::uint8_t>(rng());
    }
    return v;
}

// Drive one frame the way a game caller does. a_inSlice/a_outSlice bound how
// much input is visible and how much output space is offered per call; 0 means
// "everything". Returns false on any contract violation.
bool Drive(const std::vector<std::uint8_t>& a_packed, const std::vector<std::uint8_t>& a_raw,
    std::size_t a_inSlice, std::size_t a_outSlice, std::uint32_t a_seed = 0)
{
    std::vector<std::uint8_t> packed = a_packed;  // mutable input, as the game's buffer
    std::vector<std::uint8_t> out(a_raw.size() + 16, 0xCD);
    std::mt19937 rng(a_seed);
    auto pick = [&](std::size_t a_limit, std::size_t a_remaining) -> std::size_t {
        if (a_limit == 0) return a_remaining;
        if (a_seed) return (std::min)(a_remaining, std::size_t{ 1 } + rng() % a_limit);
        return (std::min)(a_remaining, a_limit);
    };

    GameZStream s{};
    s.next_in = packed.data();
    s.next_out = out.data();
    std::size_t fedIn = 0, offeredOut = 0;
    Lz4Inflate::Stream stream;
    for (int calls = 0; calls < 50'000'000; ++calls) {
        // Top up like the game: more input once the current slice is consumed,
        // more output space once the current slice is filled.
        if (s.avail_in == 0 && fedIn < packed.size()) {
            const auto n = pick(a_inSlice, packed.size() - fedIn);
            s.avail_in = static_cast<std::uint32_t>(n);
            fedIn += n;
        }
        if (s.avail_out == 0 && offeredOut < a_raw.size()) {
            const auto n = pick(a_outSlice, a_raw.size() - offeredOut);
            s.avail_out = static_cast<std::uint32_t>(n);
            offeredOut += n;
        }
        const auto inBefore = s.avail_in;
        const auto outBefore = s.avail_out;
        const int rc = stream.Step(s);
        const bool progressed = s.avail_in != inBefore || s.avail_out != outBefore;
        if (rc == Lz4Inflate::kStreamEnd) {
            CHECK(s.total_in == packed.size());
            CHECK(s.total_out == a_raw.size());
            CHECK(std::equal(a_raw.begin(), a_raw.end(), out.begin()));
            CHECK(out[a_raw.size()] == 0xCD);  // nothing written past the entry
            // Calling again after the end behaves like zlib: Z_STREAM_END, no progress.
            const auto in2 = s.avail_in, out2 = s.avail_out;
            CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd);
            CHECK(s.avail_in == in2 && s.avail_out == out2);
            return !g_failed;
        }
        if (rc == Lz4Inflate::kOk) {
            CHECK(progressed);  // Z_OK without progress stalls the reader loop
            if (!progressed) return false;
        } else if (rc == Lz4Inflate::kBufError) {
            // Legitimate only when the caller offered nothing to work with.
            CHECK(inBefore == 0 || outBefore == 0);
            if (!(inBefore == 0 || outBefore == 0)) return false;
            if (fedIn >= packed.size() && offeredOut >= a_raw.size()) {
                CHECK(!"stalled with all input and output offered");
                return false;
            }
        } else {
            CHECK(!"unexpected error code");
            return false;
        }
    }
    CHECK(!"no stream end");
    return false;
}

// BSResource::Archive2::ReaderStream::StandardRead (OG 1.10.163, decompiled):
// input slices of the packed size (512 B .. 64 KiB), one output buffer of the
// unpacked size (1 KiB .. 128 KiB) refilled from its start, inflate() called
// only once all decoded bytes are taken and only while input is left, and a
// call that yields no output ends the read. Read through small requests like
// the game's parsers: any short read before the end is a corrupted file for
// them (the hang in AnimationClipDataSingleton).
bool ReaderStreamReplay(const std::vector<std::uint8_t>& a_packed, const std::vector<std::uint8_t>& a_raw, std::uint32_t a_seed)
{
    const auto packedSize = static_cast<std::uint32_t>(a_packed.size());
    const auto rawSize = static_cast<std::uint32_t>(a_raw.size());
    std::vector<std::uint8_t> in((std::min)((std::max)(0x200u, packedSize), 0x10000u));
    std::vector<std::uint8_t> out((std::min)((std::max)(0x400u, rawSize), 0x20000u));
    std::uint32_t fileLeft = packedSize, decoded = 0;
    std::size_t fileAt = 0;
    const std::uint8_t* cursor = out.data();
    GameZStream s{};
    Lz4Inflate::Stream stream;
    std::mt19937 rng(a_seed);
    std::vector<std::uint8_t> got;
    while (got.size() < rawSize) {
        std::size_t want = (rng() % 8 == 0) ? 1 + rng() % 8192 : 1 + rng() % 8;
        want = (std::min)(want, rawSize - got.size());
        std::size_t n = 0;
        for (;;) {
            if (decoded == 0) {
                if (s.avail_in == 0 && fileLeft != 0) {  // StandardContext::UpdateInput
                    const auto chunk = (std::min)(fileLeft, static_cast<std::uint32_t>(in.size()));
                    std::memcpy(in.data(), a_packed.data() + fileAt, chunk);
                    fileAt += chunk;
                    fileLeft -= chunk;
                    s.next_in = in.data();
                    s.avail_in = chunk;
                }
                if (s.avail_in != 0) {
                    const auto before = s.total_out;
                    s.next_out = out.data();
                    s.avail_out = static_cast<std::uint32_t>(out.size());
                    cursor = out.data();
                    const int rc = stream.Step(s);
                    if (rc != Lz4Inflate::kOk && rc != Lz4Inflate::kStreamEnd) return false;
                    decoded = s.total_out - before;
                }
            }
            if (decoded == 0) break;
            const auto take = (std::min)(static_cast<std::size_t>(decoded), want - n);
            got.insert(got.end(), cursor, cursor + take);
            cursor += take;
            decoded -= static_cast<std::uint32_t>(take);
            n += take;
            if (n == want) break;
        }
        if (n < want) return false;  // short read before the end of the file
    }
    return got == a_raw;
}

// Sizes of the frame's blocks (uncompressed blocks negative).
std::vector<long> BlockSizes(const std::vector<std::uint8_t>& a_frame)
{
    std::vector<long> sizes;
    std::size_t at = 7;  // the repacker's header: no content size, no dictionary
    for (;;) {
        std::uint32_t word = 0;
        std::memcpy(&word, a_frame.data() + at, 4);
        if (word == 0) return sizes;
        const long size = static_cast<long>(word & 0x7FFFFFFFu);
        sizes.push_back((word & 0x80000000u) ? -size : size);
        at += 4 + static_cast<std::size_t>(size);
    }
}

// A first block that compresses to 65526..65535 bytes: random data with a run
// of zeros just long enough that LZ4 keeps it compressed.
std::vector<std::uint8_t> StarvingPayload()
{
    for (std::size_t run = 200; run < 4000; ++run) {
        std::mt19937 rng(77);
        std::vector<std::uint8_t> raw(3 * 65536);
        for (auto& b : raw) b = static_cast<std::uint8_t>(rng());
        std::memset(raw.data(), 0, run);
        const auto frame = Compress(raw);
        const auto sizes = BlockSizes(frame);
        if (!sizes.empty() && sizes[0] >= 65526 && sizes[0] <= 65535)
            return raw;
    }
    return {};
}
}  // namespace

int main()
{
    struct Case { std::size_t size; bool compressible; };
    const Case cases[] = {
        { 1, true }, { 100, false }, { 65'536, true }, { 65'537, false },
        { 1'000'000, true }, { 3'000'000, false }, { 7'340'032, true },
    };
    unsigned seed = 1;
    for (const auto& c : cases) {
        const auto raw = Payload(c.size, seed++, c.compressible);
        const auto packed = Compress(raw);
        CHECK(Lz4Inflate::IsFrameStart(packed.data(), packed.size()));
        CHECK(Drive(packed, raw, 0, 512 * 1024));      // texture streamer: whole chunk in, 512 KiB out
        CHECK(Drive(packed, raw, 64 * 1024, 0));       // archive reader: 64 KiB in, whole entry out
        CHECK(Drive(packed, raw, 64 * 1024, 512 * 1024));
        CHECK(Drive(packed, raw, 0, 0));               // single call
        CHECK(Drive(packed, raw, 97 * 1024, 4096, seed * 7919));  // random slicing
        if (c.size <= 70'000)
            CHECK(Drive(packed, raw, 1, 1));           // adversarial: one byte each way
        CHECK(ReaderStreamReplay(packed, raw, seed * 31));  // archive reader: no short reads
    }

    // A compressed block larger than one reader slice can leave a whole 64 KiB
    // slice without a block end: the archive reader then sees a call with no
    // output and ends the read. The repacker stores such blocks uncompressed.
    {
        const auto raw = StarvingPayload();
        CHECK(!raw.empty());
        if (!raw.empty()) {
            const auto plain = Compress(raw);
            CHECK(!ReaderStreamReplay(plain, raw, 5));  // the residual starvation, reproduced
            const auto limited = Lz4FrameLimit::Apply(plain, raw.data(), raw.size());
            CHECK(!limited.empty() && limited.size() <= plain.size() + 10);
            for (const long size : BlockSizes(limited))
                CHECK(size < 0 || size <= static_cast<long>(Lz4FrameLimit::kMaxCompressedBlock));
            CHECK(ReaderStreamReplay(limited, raw, 5));
            CHECK(Drive(limited, raw, 0, 512 * 1024));  // texture streamer pattern still fine
            CHECK(Drive(limited, raw, 64 * 1024, 4096, 11));
        }
        // Frames without such blocks are returned unchanged.
        const auto ordinary = Payload(300'000, 9, true);
        const auto frame = Compress(ordinary);
        CHECK(Lz4FrameLimit::Apply(frame, ordinary.data(), ordinary.size()) == frame);
    }

    // A zlib stream is not mistaken for an LZ4 frame.
    const std::uint8_t zlibHeader[] = { 0x78, 0x9C, 0x00, 0x00 };
    CHECK(!Lz4Inflate::IsFrameStart(zlibHeader, sizeof(zlibHeader)));
    CHECK(!Lz4Inflate::IsFrameStart(zlibHeader, 3));

    // A damaged frame descriptor is a data error, never a silent success.
    {
        const auto raw = Payload(200'000, 99, true);
        auto packed = Compress(raw);
        packed[4] ^= 0xFF;  // FLG byte
        std::vector<std::uint8_t> out(raw.size());
        GameZStream s{ packed.data(), static_cast<std::uint32_t>(packed.size()), 0,
                       out.data(), static_cast<std::uint32_t>(out.size()), 0 };
        Lz4Inflate::Stream stream;
        CHECK(stream.Step(s) == Lz4Inflate::kDataError);
    }

    // Truncated input never reports completion; once everything offered is
    // consumed the decoder reports no progress instead of spinning on Z_OK.
    {
        const auto raw = Payload(300'000, 7, true);
        auto packed = Compress(raw);
        packed.resize(packed.size() / 2);
        std::vector<std::uint8_t> out(raw.size());
        GameZStream s{ packed.data(), static_cast<std::uint32_t>(packed.size()), 0,
                       out.data(), static_cast<std::uint32_t>(out.size()), 0 };
        Lz4Inflate::Stream stream;
        int rc = Lz4Inflate::kOk;
        for (int i = 0; i < 10 && rc == Lz4Inflate::kOk; ++i) rc = stream.Step(s);
        CHECK(rc == Lz4Inflate::kBufError);
        CHECK(!stream.Done());
    }

    // Reset allows the same object to decode a second frame (stream reuse).
    {
        const auto a = Payload(150'000, 11, true), b = Payload(90'000, 12, false);
        const auto pa = Compress(a), pb = Compress(b);
        Lz4Inflate::Stream stream;
        std::vector<std::uint8_t> out(a.size());
        GameZStream s{ const_cast<std::uint8_t*>(pa.data()), static_cast<std::uint32_t>(pa.size()), 0,
                       out.data(), static_cast<std::uint32_t>(out.size()), 0 };
        CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd && out == a);
        stream.Reset();
        std::vector<std::uint8_t> out2(b.size());
        GameZStream t{ const_cast<std::uint8_t*>(pb.data()), static_cast<std::uint32_t>(pb.size()), 0,
                       out2.data(), static_cast<std::uint32_t>(out2.size()), 0 };
        CHECK(stream.Step(t) == Lz4Inflate::kStreamEnd && out2 == b);
    }

    // Buffout 4 1.28.6's archive reader: one uncompress call per file, into a
    // buffer of exactly the file's size, as bsa's decompress_into_zlib does.
    for (const auto& c : cases) {
        const auto raw = Payload(c.size, seed++, c.compressible);
        const auto packed = Compress(raw);
        const auto in = static_cast<unsigned long>(packed.size());
        CHECK(BuffoutArchives::IsFrame(packed.data(), in));
        std::vector<std::uint8_t> out(raw.size());
        unsigned long outLen = static_cast<unsigned long>(out.size());
        CHECK(BuffoutArchives::DecodeFrame(out.data(), &outLen, packed.data(), in) == 0);
        CHECK(outLen == raw.size() && out == raw);
        if (raw.size() > 1) {  // a buffer too small for the file: Z_BUF_ERROR
            std::vector<std::uint8_t> small(raw.size() - 1);
            unsigned long smallLen = static_cast<unsigned long>(small.size());
            CHECK(BuffoutArchives::DecodeFrame(small.data(), &smallLen, packed.data(), in) == -5);
        }
        unsigned long cutLen = static_cast<unsigned long>(out.size());  // a frame cut short: Z_DATA_ERROR
        CHECK(BuffoutArchives::DecodeFrame(out.data(), &cutLen, packed.data(), in - 5) == -3);
        auto damaged = packed;  // a damaged block: Z_DATA_ERROR, never a crash
        damaged[damaged.size() / 2] ^= 0x5A;
        damaged[7] ^= 0xFF;
        unsigned long badLen = static_cast<unsigned long>(out.size());
        CHECK(BuffoutArchives::DecodeFrame(out.data(), &badLen, damaged.data(), in) != 0);
    }
    const std::uint8_t zlibHead[] = { 0x78, 0xDA, 0x01, 0x02 };  // zlib data is passed on, never taken for LZ4
    CHECK(!BuffoutArchives::IsFrame(zlibHead, sizeof(zlibHead)) && !BuffoutArchives::IsFrame(zlibHead, 3));

    // ── Whole blocks decoded directly, on one and on several CPU threads ──
    {
        // Every caller's pattern gives the same bytes through LZ4F alone, and directly.
        Lz4Inflate::g_direct.store(false);
        const auto lz4fBefore = Lz4Inflate::g_lz4fCalls.load();
        {
            const auto raw = Payload(65'536 * 3 + 5, seed++, true);
            CHECK(Drive(Compress(raw), raw, 0, 512 * 1024));
            CHECK(Lz4Inflate::g_lz4fCalls.load() > lz4fBefore);
        }
        Lz4Inflate::g_direct.store(true);
        const auto multi = [&] {
            for (const auto& c : cases) {
                const auto raw = Payload(c.size, seed++, c.compressible);
                const auto packed = Lz4FrameLimit::Apply(Compress(raw), raw.data(), raw.size());
                CHECK(Drive(packed, raw, 0, 512 * 1024));      // texture streamer
                CHECK(Drive(packed, raw, 0, 512 * 1024 + 17));  // output slices that end inside a block
                CHECK(Drive(packed, raw, 0, 64 * 1024));        // one block of output at a time
                CHECK(Drive(packed, raw, 64 * 1024, 0));        // archive reader
                CHECK(Drive(packed, raw, 300 * 1024, 200 * 1024));
                CHECK(Drive(packed, raw, 0, 0));                // single call
                CHECK(Drive(packed, raw, 97 * 1024, 4096, seed * 7919));
                CHECK(Drive(packed, raw, 700 * 1024, 300 * 1024, seed * 104729));
                CHECK(ReaderStreamReplay(packed, raw, seed * 31));
            }
        };
        multi();
        Lz4Inflate::g_direct.store(false);
        multi();
        Lz4Inflate::g_direct.store(true);

        // Whole input and room for all of it: no LZ4F at all, whatever the frame's length.
        for (const std::size_t size : { std::size_t{ 1 }, std::size_t{ 300 }, std::size_t{ 65'535 }, std::size_t{ 65'536 }, std::size_t{ 65'537 }, std::size_t{ 65'536 * 2 }, std::size_t{ 65'536 * 8 }, std::size_t{ 65'536 * 8 + 1 }, std::size_t{ 65'536 * 70 + 9 }, std::size_t{ 65'536 * 128 } }) {
            for (const bool compressible : { true, false }) {
                const auto raw = Payload(size, seed++, compressible);
                const auto packed = Lz4FrameLimit::Apply(Compress(raw), raw.data(), raw.size());
                std::vector<std::uint8_t> out(raw.size() + 16, 0xCD);
                GameZStream s{ const_cast<std::uint8_t*>(packed.data()), static_cast<std::uint32_t>(packed.size()), 0,
                               out.data(), static_cast<std::uint32_t>(raw.size()), 0 };
                const auto before = Lz4Inflate::g_lz4fCalls.load();
                Lz4Inflate::Stream stream;
                int rc = stream.Step(s);
                CHECK(rc == Lz4Inflate::kStreamEnd);
                CHECK(Lz4Inflate::g_lz4fCalls.load() == before);
                CHECK(s.total_in == packed.size() && s.total_out == raw.size() && s.avail_in == 0 && s.avail_out == 0);
                CHECK(std::equal(raw.begin(), raw.end(), out.begin()) && out[raw.size()] == 0xCD);
            }
        }

        // A geometry page: one call into a 64 KiB slot, the frame must end in that call, a short last page too.
        for (const std::size_t size : { std::size_t{ 65'536 }, std::size_t{ 46'894 }, std::size_t{ 5 } }) {
            const auto raw = Payload(size, seed++, true);
            const auto packed = Compress(raw);
            std::vector<std::uint8_t> page(65'536);
            GameZStream s{ const_cast<std::uint8_t*>(packed.data()), static_cast<std::uint32_t>(packed.size()), 0, page.data(), 65'536, 0 };
            Lz4Inflate::Stream stream;
            CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd);
            CHECK(s.total_out == raw.size() && s.total_in == packed.size() && std::equal(raw.begin(), raw.end(), page.begin()));
        }

        // Output full exactly at the end of the data: the end mark is read in that same call, as zlib does.
        {
            const auto raw = Payload(65'536 * 8, seed++, true);
            const auto packed = Compress(raw);
            std::vector<std::uint8_t> out(raw.size());
            GameZStream s{ const_cast<std::uint8_t*>(packed.data()), static_cast<std::uint32_t>(packed.size()), 0, out.data(), 512 * 1024, 0 };
            Lz4Inflate::Stream stream;
            CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd && s.avail_in == 0 && s.avail_out == 0 && out == raw);
        }

        // Output full with only part of the next block in the input: the input must drain in that call,
        // or the next one has nothing to give and the archive reader takes that as the end of the data.
        for (const bool compressible : { true, false }) {
            const auto raw = Payload(65'536 * 5, seed++, compressible);
            auto packed = Compress(raw);
            std::vector<std::uint8_t> out(raw.size());
            std::size_t at = 7;
            for (int block = 0; block < 2; ++block) {
                std::uint32_t word = 0;
                std::memcpy(&word, packed.data() + at, 4);
                at += 4 + (word & 0x7FFFFFFFu);
            }
            GameZStream s{ packed.data(), static_cast<std::uint32_t>(at + 100), 0, out.data(), 65'536 * 2, 0 };
            Lz4Inflate::Stream stream;
            CHECK(stream.Step(s) == Lz4Inflate::kOk);
            CHECK(s.total_out == 65'536 * 2);
            // A compressed block is stored away; a stored one is copied out as room appears: either way the next call moves on.
            if (compressible) CHECK(s.avail_in == 0);
            s.avail_out = 65'536;
            const auto before = s.total_out;
            const auto inBefore = s.avail_in;
            if (inBefore == 0) {
                s.avail_in = static_cast<std::uint32_t>(packed.size() - s.total_in);
                CHECK(stream.Step(s) == Lz4Inflate::kOk);
            } else {
                CHECK(stream.Step(s) == Lz4Inflate::kOk);
            }
            CHECK(s.total_out > before);
        }

        // Bytes after the frame stay unread, and the frame still ends.
        {
            const auto raw = Payload(200'000, seed++, true);
            auto packed = Compress(raw);
            const auto frame = packed.size();
            packed.resize(frame + 11, 0x5A);
            std::vector<std::uint8_t> out(raw.size());
            GameZStream s{ packed.data(), static_cast<std::uint32_t>(packed.size()), 0, out.data(), static_cast<std::uint32_t>(out.size()), 0 };
            Lz4Inflate::Stream stream;
            CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd && s.total_in == frame && s.avail_in == 11 && out == raw);
        }

        // A frame with short blocks in the middle (a flushing writer's): another program's, but valid. LZ4F takes it over.
        {
            const auto raw = Payload(300'000, seed++, true);
            LZ4F_preferences_t prefs{};
            prefs.frameInfo.blockSizeID = LZ4F_max64KB;
            prefs.frameInfo.blockMode = LZ4F_blockIndependent;
            LZ4F_cctx* cctx = nullptr;
            CHECK(!LZ4F_isError(LZ4F_createCompressionContext(&cctx, LZ4F_VERSION)));
            std::vector<std::uint8_t> packed(LZ4F_compressBound(raw.size(), &prefs) + 4096);
            std::size_t n = LZ4F_compressBegin(cctx, packed.data(), packed.size(), &prefs);
            for (std::size_t at = 0; at < raw.size(); at += 30'000) {
                n += LZ4F_compressUpdate(cctx, packed.data() + n, packed.size() - n, raw.data() + at, (std::min)(std::size_t{ 30'000 }, raw.size() - at), nullptr);
                n += LZ4F_flush(cctx, packed.data() + n, packed.size() - n, nullptr);
            }
            n += LZ4F_compressEnd(cctx, packed.data() + n, packed.size() - n, nullptr);
            LZ4F_freeCompressionContext(cctx);
            packed.resize(n);
            CHECK(Drive(packed, raw, 0, 512 * 1024));
            CHECK(Drive(packed, raw, 0, 0));
            CHECK(Drive(packed, raw, 64 * 1024, 0));
        }

        Lz4Inflate::g_minBatch.store(2);
        const auto noWorkers = Lz4Inflate::g_batches.load();
        multi();
        CHECK(Lz4Inflate::g_batches.load() == noWorkers);  // nobody to share with yet
        Lz4Inflate::EnableMultiCore(3, 2);
        CHECK(BlockPool::Workers() == 3);
        const auto workersBefore = Lz4Inflate::g_batches.load();
        multi();
        CHECK(Lz4Inflate::g_batches.load() > workersBefore);

        // A frame of many blocks taken in one go, the shorter last one included.
        {
            const auto raw = Payload(65'536 * 40 + 123, 501, true);
            const auto packed = Compress(raw);
            std::vector<std::uint8_t> out(raw.size() + 16, 0xCD);
            GameZStream s{ const_cast<std::uint8_t*>(packed.data()), static_cast<std::uint32_t>(packed.size()), 0,
                           out.data(), static_cast<std::uint32_t>(raw.size()), 0 };
            const auto bytesBefore = Lz4Inflate::g_batchBytes.load();
            Lz4Inflate::Stream stream;
            CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd);
            CHECK(std::equal(raw.begin(), raw.end(), out.begin()) && out[raw.size()] == 0xCD);
            CHECK(s.total_out == raw.size() && s.total_in == packed.size() && s.avail_in == 0);
            CHECK(Lz4Inflate::g_batchBytes.load() - bytesBefore == 65'536 * 40 + 123);
        }

        // A size that ends exactly on a block.
        {
            const auto raw = Payload(65'536 * 8, 502, true);
            CHECK(Drive(Compress(raw), raw, 0, 512 * 1024));
        }

        // Frames the repacker does not write stay with LZ4F, and decode as ever.
        const auto other = [&](LZ4F_blockSizeID_t a_size, LZ4F_blockMode_t a_mode, LZ4F_contentChecksum_t a_content,
                               LZ4F_blockChecksum_t a_block, bool a_contentSize) {
            const auto raw = Payload(2'000'000, 503, true);
            LZ4F_preferences_t prefs{};
            prefs.frameInfo.blockSizeID = a_size;
            prefs.frameInfo.blockMode = a_mode;
            prefs.frameInfo.contentChecksumFlag = a_content;
            prefs.frameInfo.blockChecksumFlag = a_block;
            prefs.frameInfo.contentSize = a_contentSize ? raw.size() : 0;
            std::vector<std::uint8_t> packed(LZ4F_compressFrameBound(raw.size(), &prefs));
            const auto n = LZ4F_compressFrame(packed.data(), packed.size(), raw.data(), raw.size(), &prefs);
            CHECK(!LZ4F_isError(n));
            packed.resize(n);
            const auto before = Lz4Inflate::g_batches.load();
            CHECK(Drive(packed, raw, 0, 512 * 1024));
            CHECK(Drive(packed, raw, 0, 0));
            CHECK(Lz4Inflate::g_batches.load() == before);
        };
        other(LZ4F_max256KB, LZ4F_blockIndependent, LZ4F_noContentChecksum, LZ4F_noBlockChecksum, false);
        other(LZ4F_max64KB, LZ4F_blockLinked, LZ4F_noContentChecksum, LZ4F_noBlockChecksum, false);
        other(LZ4F_max64KB, LZ4F_blockIndependent, LZ4F_contentChecksumEnabled, LZ4F_noBlockChecksum, false);
        other(LZ4F_max64KB, LZ4F_blockIndependent, LZ4F_noContentChecksum, LZ4F_blockChecksumEnabled, false);
        other(LZ4F_max64KB, LZ4F_blockIndependent, LZ4F_noContentChecksum, LZ4F_noBlockChecksum, true);

        // A damaged block is still a data error, never a crash or a silent success. Every byte position in the
        // first blocks' headers and a sample of their data, so the batch path sees bad sizes and bad data alike.
        {
            const auto raw = Payload(65'536 * 12 + 77, 504, true);
            const auto packed = Compress(raw);
            std::mt19937 rng(505);
            for (std::size_t round = 0; round < 400; ++round) {
                auto damaged = packed;
                const std::size_t at = round < 40 ? 7 + round : 7 + rng() % (packed.size() - 7);
                damaged[at] ^= static_cast<std::uint8_t>(1 + rng() % 255);
                std::vector<std::uint8_t> out(raw.size() + 16, 0xCD);
                GameZStream s{ damaged.data(), static_cast<std::uint32_t>(damaged.size()), 0,
                               out.data(), static_cast<std::uint32_t>(raw.size()), 0 };
                Lz4Inflate::Stream stream;
                int rc = Lz4Inflate::kOk;
                for (int i = 0; i < 100 && rc == Lz4Inflate::kOk; ++i) rc = stream.Step(s);
                CHECK(out[raw.size()] == 0xCD);  // nothing written past the room it was given
                if (rc == Lz4Inflate::kStreamEnd && s.total_out == raw.size())
                    continue;  // a change that still decodes: frames carry no checksum
                CHECK(rc == Lz4Inflate::kDataError || rc == Lz4Inflate::kBufError || rc == Lz4Inflate::kStreamEnd);
            }
        }

        // A truncated frame reports no progress once everything is consumed, batch path or not.
        {
            const auto raw = Payload(65'536 * 12, 506, true);
            auto packed = Compress(raw);
            packed.resize(packed.size() * 2 / 3);
            std::vector<std::uint8_t> out(raw.size());
            GameZStream s{ packed.data(), static_cast<std::uint32_t>(packed.size()), 0,
                           out.data(), static_cast<std::uint32_t>(out.size()), 0 };
            Lz4Inflate::Stream stream;
            int rc = Lz4Inflate::kOk;
            for (int i = 0; i < 10 && rc == Lz4Inflate::kOk; ++i) rc = stream.Step(s);
            CHECK(rc == Lz4Inflate::kBufError);
            CHECK(!stream.Done());
        }

        // A damaged frame descriptor with the repacker's flags: LZ4F reports it, as on one core.
        {
            const auto raw = Payload(200'000, 507, true);
            auto packed = Compress(raw);
            packed[6] ^= 0xFF;  // header checksum
            std::vector<std::uint8_t> out(raw.size());
            GameZStream s{ packed.data(), static_cast<std::uint32_t>(packed.size()), 0,
                           out.data(), static_cast<std::uint32_t>(out.size()), 0 };
            Lz4Inflate::Stream stream;
            CHECK(stream.Step(s) == Lz4Inflate::kDataError);
        }

        // Reset between frames: the same object decodes a second one through the batch path.
        {
            const auto a = Payload(900'000, 508, true), b = Payload(700'000, 509, false);
            const auto pa = Compress(a), pb = Compress(b);
            Lz4Inflate::Stream stream;
            std::vector<std::uint8_t> out(a.size()), out2(b.size());
            GameZStream s{ const_cast<std::uint8_t*>(pa.data()), static_cast<std::uint32_t>(pa.size()), 0,
                           out.data(), static_cast<std::uint32_t>(out.size()), 0 };
            CHECK(stream.Step(s) == Lz4Inflate::kStreamEnd && out == a);
            stream.Reset();
            GameZStream t{ const_cast<std::uint8_t*>(pb.data()), static_cast<std::uint32_t>(pb.size()), 0,
                           out2.data(), static_cast<std::uint32_t>(out2.size()), 0 };
            CHECK(stream.Step(t) == Lz4Inflate::kStreamEnd && out2 == b);
        }

        // Several of the game's threads at once, each with its own frames, sharing the workers.
        {
            std::vector<std::thread> threads;
            std::atomic<int> bad{ 0 };
            for (unsigned id = 0; id < 8; ++id) {
                threads.emplace_back([&, id] {
                    for (unsigned round = 0; round < 30; ++round) {
                        const auto raw = Payload(65'536 * (2 + (id + round) % 30) + round * 11, 600 + id * 100 + round, round % 3 != 0);
                        const auto packed = Compress(raw);
                        std::vector<std::uint8_t> out(raw.size() + 16, 0xCD);
                        GameZStream s{ const_cast<std::uint8_t*>(packed.data()), static_cast<std::uint32_t>(packed.size()), 0,
                                       out.data(), 0, 0 };
                        std::size_t offered = 0;
                        Lz4Inflate::Stream stream;
                        for (int calls = 0; calls < 100'000; ++calls) {
                            if (s.avail_out == 0 && offered < raw.size()) {
                                const auto n = (std::min)(raw.size() - offered, std::size_t{ 512 * 1024 });
                                s.avail_out = static_cast<std::uint32_t>(n);
                                offered += n;
                            }
                            const int rc = stream.Step(s);
                            if (rc == Lz4Inflate::kStreamEnd) break;
                            if (rc != Lz4Inflate::kOk) { ++bad; break; }
                        }
                        if (!stream.Done() || !std::equal(raw.begin(), raw.end(), out.begin()) || out[raw.size()] != 0xCD) ++bad;
                    }
                });
            }
            for (auto& t : threads) t.join();
            CHECK(bad.load() == 0);
        }
        Lz4Inflate::g_minBatch.store(0);
    }

    if (!g_failed) std::printf("Lz4Inflate: all checks passed\n");
    return g_failed ? 1 : 0;
}
