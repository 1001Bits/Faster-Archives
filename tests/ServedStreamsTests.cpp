// Streams served in pieces from a decoded entry: the read patterns the game
// uses (the UI's DDS loader reads 4 + 4 + 120 bytes and then the rest; mesh
// streams read fixed-size chunks), forward seeks, end of entry, clones, the
// memory budget and concurrent streams.

#include "TestBsa.h"

#include "ServedStreams.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

using namespace TestBsa;

namespace
{
// What the plugin reads and writes on the engine's stream object.
struct FakeStream
{
    std::uint32_t served{ 0 };
};

ServedStreams::Buffer Entry(std::size_t a_size, unsigned a_seed)
{
    const auto p = Payload(a_size, a_seed);
    return std::make_shared<const ServedStreams::Bytes>(p.begin(), p.end());
}

bool Same(const Bytes& a_got, const ServedStreams::Bytes& a_entry)
{
    return std::equal(a_got.begin(), a_got.end(), a_entry.begin(), a_entry.end());
}

constexpr std::uint64_t kTag = 0x1234'0000'0000ull | 1'000'000;

// Reads the whole entry the way a caller does: pieces of a_sizes, then a_chunk until 0 comes back.
Bytes ReadAll(const ServedStreams::Bytes& a_entry, FakeStream& a_s, const std::vector<std::size_t>& a_sizes, std::size_t a_chunk)
{
    Bytes out;
    Bytes piece;
    for (std::size_t i = 0;; ++i) {
        const auto want = i < a_sizes.size() ? a_sizes[i] : a_chunk;
        piece.assign(want, 0);
        const auto got = ServedStreams::Serve(a_entry, a_s.served, piece.data(), want);
        if (got == 0) break;
        out.insert(out.end(), piece.begin(), piece.begin() + static_cast<std::ptrdiff_t>(got));
    }
    return out;
}
}  // namespace

int main()
{
    const auto entry = Entry(1'000'000, 1);

    // The UI's DDS loader: magic, header size, header, then the rest in one read.
    {
        FakeStream s;
        CHECK(Same(ReadAll(*entry, s, { 4, 4, 0x78, entry->size() - 0x80 }, 4096), *entry));
        CHECK(s.served == entry->size());
        Bytes more(16);
        CHECK(ServedStreams::Serve(*entry, s.served, more.data(), more.size()) == 0);  // end of entry
    }
    // A buffered mesh stream: fixed 64 KiB chunks, the last one short.
    {
        FakeStream s;
        CHECK(Same(ReadAll(*entry, s, {}, 65536), *entry));
    }
    // Forward seeks skip without copying; reads continue after them.
    {
        FakeStream s;
        Bytes head(100);
        CHECK(ServedStreams::Serve(*entry, s.served, head.data(), 100) == 100);
        CHECK(ServedStreams::Serve(*entry, s.served, nullptr, 900) == 900 && s.served == 1000);
        Bytes next(10);
        CHECK(ServedStreams::Serve(*entry, s.served, next.data(), 10) == 10);
        CHECK(std::equal(next.begin(), next.end(), entry->begin() + 1000));
        CHECK(ServedStreams::Serve(*entry, s.served, nullptr, 10'000'000) == entry->size() - 1010);
        CHECK(s.served == entry->size());
    }

    // The table: budget, adoption, clones sharing one entry, release.
    {
        ServedStreams::Table t(2'500'000);
        FakeStream a, b, clone;
        CHECK(t.Reserve(1'000'000) && t.Held() == 1'000'000);
        t.Adopt(&a, entry, kTag);
        CHECK(t.Find(&a, kTag) == entry && !t.Find(&b, kTag));
        CHECK(t.Reserve(1'000'000));
        t.Adopt(&b, Entry(1'000'000, 2), kTag + 1);
        CHECK(!t.Reserve(1'000'000) && t.Held() == 2'000'000);  // over budget: the engine keeps that stream
        t.Share(&a, &clone);
        CHECK(t.Find(&clone, kTag) == entry && t.Held() == 2'000'000 && t.Streams() == 3);  // shared entries count once
        t.Release(&a);
        CHECK(t.Find(&clone, kTag) == entry && t.Held() == 2'000'000);  // still used by the clone
        t.Release(&clone);
        CHECK(t.Held() == 1'000'000 && !t.Find(&clone, kTag));
        t.Release(&clone);  // releasing twice is harmless
        t.Release(&b);
        CHECK(t.Held() == 0 && t.Streams() == 0);
        // A failed decode gives its reservation back.
        CHECK(t.Reserve(2'500'000));
        t.Unreserve(2'500'000);
        CHECK(t.Held() == 0);
        // A stream adopting again (reopened) replaces its entry.
        CHECK(t.Reserve(1'000'000));
        t.Adopt(&a, entry, kTag);
        CHECK(t.Reserve(500'000));
        t.Adopt(&a, Entry(500'000, 3), kTag + 2);
        CHECK(t.Held() == 500'000 && t.Find(&a, kTag + 2)->size() == 500'000);
        t.Release(&a);
        CHECK(t.Held() == 0);
        // A stream address reused for another entry (a missed release) is
        // never served the old entry, and the old entry is let go.
        CHECK(t.Reserve(1'000'000));
        t.Adopt(&a, entry, kTag);
        CHECK(!t.Find(&a, kTag + 3) && t.Held() == 0 && t.Streams() == 0);
        // Overflow-safe Reserve and self-Share no-op.
        CHECK(!t.Reserve(~std::uint64_t{ 0 }));
        CHECK(t.Reserve(100));
        CHECK(!t.Reserve(~std::uint64_t{ 0 } - 50));
        t.Unreserve(100);
        CHECK(t.Held() == 0);
        t.Share(&a, &a);
        CHECK(t.Streams() == 0);
    }

    // Loader threads serving their own streams at once.
    {
        ServedStreams::Table t(64ull << 20);
        std::atomic<int> wrong{ 0 };
        std::vector<std::thread> threads;
        for (unsigned th = 0; th < 8; ++th)
            threads.emplace_back([&, th] {
                for (unsigned round = 0; round < 50; ++round) {
                    FakeStream s;
                    const auto e = Entry(100'000 + th * 1000 + round, th * 100 + round);
                    while (!t.Reserve(e->size())) std::this_thread::yield();
                    t.Adopt(&s, e, th);
                    Bytes got;
                    Bytes piece(4096);
                    for (;;) {
                        const auto buffer = t.Find(&s, th);
                        if (!buffer) break;
                        const auto n = ServedStreams::Serve(*buffer, s.served, piece.data(), piece.size());
                        got.insert(got.end(), piece.begin(), piece.begin() + static_cast<std::ptrdiff_t>(n));
                        if (s.served >= buffer->size()) t.Release(&s);
                    }
                    if (!Same(got, *e)) ++wrong;
                }
            });
        for (auto& th : threads) th.join();
        CHECK(wrong == 0 && t.Held() == 0 && t.Streams() == 0);
    }

    if (!g_failed) std::printf("ServedStreams: all checks passed\n");
    return g_failed ? 1 : 0;
}
