// The parallel decode pool under load: several loader threads decoding at
// once, frames of one to many blocks, and damaged frames that must be
// reported, never served as complete.

#include "TestBsa.h"

#include "BlockPool.h"
#include "Lz4Blocks.h"
#include "RepackEngine.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

using namespace TestBsa;

namespace
{
struct Sample
{
    Bytes raw, frame;
    std::vector<Lz4Blocks::Block> blocks;
};

Sample MakeSample(std::size_t a_size, unsigned a_seed)
{
    Sample f;
    f.raw = (a_seed % 3) ? Payload(a_size, a_seed) : Noise(a_size, a_seed);  // stored blocks too
    f.frame = Repack::EncodeFrame(f.raw.data(), f.raw.size());
    if (!Lz4Blocks::Parse(f.frame.data(), f.frame.size(), f.raw.size(), f.blocks)) f.blocks.clear();
    return f;
}
}  // namespace

int main()
{
    // Before the workers start, the calling thread decodes everything itself.
    {
        const auto f = MakeSample(500'000, 1);
        Bytes out(f.raw.size());
        CHECK(!f.blocks.empty() && BlockPool::Decode(f.frame.data(), f.blocks, out.data()) && out == f.raw);
    }
    BlockPool::Start(5);
    BlockPool::Start(50);  // only the first call starts workers

    std::vector<Sample> frames;
    for (unsigned i = 0; i < 24; ++i) frames.push_back(MakeSample(65'536 * (1 + i * 7 % 40) + i * 977, 10 + i));
    for (const auto& f : frames) CHECK(!f.blocks.empty());

    // Eight loaders at once, more than the workers, for many rounds.
    std::atomic<int> wrong{ 0 }, decoded{ 0 };
    std::vector<std::thread> loaders;
    for (unsigned l = 0; l < 8; ++l)
        loaders.emplace_back([&, l] {
            Bytes out;
            for (unsigned round = 0; round < 60; ++round) {
                const auto& f = frames[(l * 5 + round) % frames.size()];
                out.assign(f.raw.size(), 0xCD);
                if (!BlockPool::Decode(f.frame.data(), f.blocks, out.data()) || out != f.raw) ++wrong;
                ++decoded;
            }
        });
    for (auto& t : loaders) t.join();
    CHECK(wrong == 0 && decoded == 8 * 60);

    // A damaged block is reported, while other loaders keep decoding correctly.
    {
        auto bad = frames[5];
        CHECK(bad.blocks.size() > 2);
        const auto& b = bad.blocks[1];
        if (b.compressed) {
            // A match offset pointing before the block start can never decode.
            bad.frame[b.srcOffset] = 0x0F;
            bad.frame[b.srcOffset + 1] = 0xFF;
            bad.frame[b.srcOffset + 2] = 0xFF;
        } else {
            bad.blocks[1].srcSize = 0;  // no input for the slot
        }
        std::atomic<int> misses{ 0 };
        std::thread other([&] {
            Bytes out;
            for (int i = 0; i < 40; ++i) {
                const auto& f = frames[i % frames.size()];
                out.assign(f.raw.size(), 0);
                if (!BlockPool::Decode(f.frame.data(), f.blocks, out.data()) || out != f.raw) ++misses;
            }
        });
        Bytes out(bad.raw.size());
        bool served = false;
        for (int i = 0; i < 40; ++i) served |= BlockPool::Decode(bad.frame.data(), bad.blocks, out.data());
        other.join();
        CHECK(!served && misses == 0);
    }

    if (!g_failed) std::printf("BlockPool: all checks passed\n");
    return g_failed ? 1 : 0;
}
