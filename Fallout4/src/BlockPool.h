#pragma once

// Decodes the independent LZ4 blocks of one inflate call, on the calling thread or
// with a worker pool.
//
// Each call is one task; workers and the calling thread claim its blocks through
// an atomic counter, so a block costs no lock. Workers are woken only while a task
// still has unclaimed blocks, and stay awake for ~100 us after their last block
// (yielding the core), so the calls of a loading burst find them running instead
// of paying a wake-up each. The workers touch nothing but the task's input and
// output buffers, never the game's state. Game-independent and header-only: the
// plugin, the tests and the benchmark run the same code.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <immintrin.h>
#include <lz4.h>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace BlockPool
{
struct Block
{
    std::uint32_t srcOffset{ 0 };
    std::uint32_t srcSize{ 0 };
    std::uint32_t dstOffset{ 0 };
    std::uint32_t dstSize{ 0 };   // exact decoded size, or with !exact the room for it
    std::uint32_t produced{ 0 };  // what came out
    bool compressed{ false };
    bool exact{ true };
};

// False when the block is damaged, did not fit, or an exact one came out another size.
[[nodiscard]] inline bool DecodeBlock(const std::uint8_t* a_src, Block& a_b, std::uint8_t* a_dst) noexcept
{
    if (!a_b.compressed) {
        if (a_b.exact ? a_b.srcSize != a_b.dstSize : a_b.srcSize > a_b.dstSize) return false;
        std::memcpy(a_dst + a_b.dstOffset, a_src + a_b.srcOffset, a_b.srcSize);
        a_b.produced = a_b.srcSize;
        return true;
    }
    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(a_src + a_b.srcOffset),
        reinterpret_cast<char*>(a_dst + a_b.dstOffset), static_cast<int>(a_b.srcSize), static_cast<int>(a_b.dstSize));
    if (n < 0 || (a_b.exact && n != static_cast<int>(a_b.dstSize))) return false;
    a_b.produced = static_cast<std::uint32_t>(n);
    return true;
}

namespace detail
{
struct Task
{
    const std::uint8_t* src{ nullptr };
    Block* blocks{ nullptr };
    std::size_t count{ 0 };
    std::uint8_t* out{ nullptr };
    std::atomic<std::size_t> next{ 0 };
    std::atomic<std::size_t> done{ 0 };
    std::atomic<int> users{ 0 };  // workers holding this task
    std::atomic<bool> err{ false };
};

struct State
{
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<Task*> tasks;
    std::atomic<int> claimable{ 0 };  // tasks with blocks nobody has claimed yet
    std::atomic<unsigned> workers{ 0 };
};

// Never destroyed: detached workers wait on it until the process ends.
inline State& Get()
{
    static State* state = [] {
        auto* s = new State;
        s->tasks.reserve(256);  // one per thread inside inflate: no allocation while decoding
        return s;
    }();
    return *state;
}

inline void Work(State& a_s, Task& a_t) noexcept
{
    for (std::size_t i; (i = a_t.next.fetch_add(1, std::memory_order_relaxed)) < a_t.count;) {
        if (i + 1 == a_t.count)  // the last block is taken: nothing left to wake anyone for
            a_s.claimable.fetch_sub(1, std::memory_order_release);
        if (!DecodeBlock(a_t.src, a_t.blocks[i], a_t.out))
            a_t.err.store(true, std::memory_order_relaxed);
        // Release publishes this block's bytes to the caller's acquire of done.
        a_t.done.fetch_add(1, std::memory_order_acq_rel);
    }
}

inline Task* Grab(State& a_s)
{
    std::lock_guard lk(a_s.mtx);
    for (auto* t : a_s.tasks) {
        if (t->next.load(std::memory_order_relaxed) < t->count) {
            t->users.fetch_add(1, std::memory_order_relaxed);
            return t;
        }
    }
    return nullptr;
}

inline void Worker(State& a_s)
{
    for (;;) {
        if (Task* t = a_s.claimable.load(std::memory_order_acquire) ? Grab(a_s) : nullptr) {
            Work(a_s, *t);
            t->users.fetch_sub(1, std::memory_order_release);
            continue;
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
        while (!a_s.claimable.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
            SwitchToThread();
        std::unique_lock lk(a_s.mtx);
        a_s.cv.wait(lk, [&] { return a_s.claimable.load(std::memory_order_acquire) != 0; });
    }
}
}  // namespace detail

// Starts a_workers decode threads, once per process; later calls do nothing. They
// are detached and live as long as the process. Safe during plugin load, which may
// hold the loader lock: it never waits for them.
inline void Start(unsigned a_workers)
{
    auto& s = detail::Get();
    unsigned none = 0;
    if (!a_workers || !s.workers.compare_exchange_strong(none, a_workers))
        return;
    try {
        for (unsigned i = 0; i < a_workers; ++i)
            std::thread([&s] { detail::Worker(s); }).detach();
    } catch (...) {
        // Fewer workers than asked for, even none: the calling thread decodes whatever nobody claims.
    }
}

[[nodiscard]] inline unsigned Workers() { return detail::Get().workers.load(std::memory_order_relaxed); }

// Decodes a_count blocks of a_src into a_out; with a_parallel the workers take blocks
// too. Returns once all of them are written: false if any of them failed.
[[nodiscard]] inline bool Decode(const std::uint8_t* a_src, Block* a_blocks, std::size_t a_count, std::uint8_t* a_out, bool a_parallel)
{
    if (a_count == 0)
        return true;
    auto& s = detail::Get();
    const auto workers = s.workers.load(std::memory_order_relaxed);
    if (!a_parallel || workers == 0 || a_count == 1) {
        for (std::size_t i = 0; i < a_count; ++i)
            if (!DecodeBlock(a_src, a_blocks[i], a_out)) return false;
        return true;
    }
    detail::Task t;
    t.src = a_src;
    t.blocks = a_blocks;
    t.count = a_count;
    t.out = a_out;
    {
        std::lock_guard lk(s.mtx);  // published under the lock: a worker cannot miss it
        s.tasks.push_back(&t);
        s.claimable.fetch_add(1, std::memory_order_release);
    }
    const auto helpers = (std::min)(a_count - 1, std::size_t{ workers });
    for (std::size_t i = 0; i < helpers; ++i)
        s.cv.notify_one();

    detail::Work(s, t);
    // Only blocks already being decoded by workers remain: a short wait.
    for (unsigned spins = 0; t.done.load(std::memory_order_acquire) < a_count; ++spins) {
        if (spins < 2048) _mm_pause();
        else SwitchToThread();
    }
    {
        std::lock_guard lk(s.mtx);
        s.tasks.erase(std::find(s.tasks.begin(), s.tasks.end(), &t));
    }
    // A worker may still hold the task after finding nothing left in it.
    while (t.users.load(std::memory_order_acquire))
        _mm_pause();
    return !t.err.load(std::memory_order_relaxed);
}
}  // namespace BlockPool
