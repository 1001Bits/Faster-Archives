#pragma once

// The worker pool that decodes the blocks of one LZ4 frame in parallel.
//
// Each frame is one task; workers and the calling loader thread claim its
// blocks through an atomic counter, so a block costs no lock. Workers are
// woken only while a task still has unclaimed blocks, and stay awake for
// ~100 µs after their last block (yielding the core) so the entries of a
// loading burst find them running instead of paying a wake-up each.
// Game-independent and header-only: the plugin, the tests and the benchmark
// run the same code.

#include "Lz4Blocks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include <immintrin.h>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace BlockPool
{
namespace detail
{
#ifdef _MSC_VER
#    pragma warning(push)
#    pragma warning(disable : 4324)  // structure was padded due to alignas(64)
#endif
struct Task
{
    const std::uint8_t* frame;
    const std::vector<Lz4Blocks::Block>* blocks;
    std::uint8_t* out;
    alignas(64) std::atomic<std::size_t> next{ 0 };
    alignas(64) std::atomic<std::size_t> done{ 0 };
    alignas(64) std::atomic<int> users{ 0 };  // workers holding this task
    std::atomic<bool> err{ false };
};

struct State
{
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<Task*> tasks;
    alignas(64) std::atomic<int> claimable{ 0 };  // tasks with blocks nobody has claimed yet
    std::atomic<unsigned> workers{ 0 };
};
#ifdef _MSC_VER
#    pragma warning(pop)
#endif

// Never destroyed: detached workers wait on it until the process ends.
inline State& Get()
{
    static State* state = new State;
    return *state;
}

inline void Work(State& a_s, Task& a_t)
{
    const auto count = a_t.blocks->size();
    for (std::size_t i; (i = a_t.next.fetch_add(1, std::memory_order_relaxed)) < count;) {
        if (i + 1 == count)  // the last block is taken: nothing left to wake anyone for
            a_s.claimable.fetch_sub(1, std::memory_order_release);
        if (!Lz4Blocks::DecodeBlock(a_t.frame, (*a_t.blocks)[i], a_t.out))
            a_t.err.store(true, std::memory_order_relaxed);
        // Release publishes this block's bytes to the caller's acquire of done.
        a_t.done.fetch_add(1, std::memory_order_acq_rel);
    }
}

inline Task* GrabLocked(State& a_s)
{
    for (auto* t : a_s.tasks) {
        if (t->next.load(std::memory_order_relaxed) < t->blocks->size()) {
            t->users.fetch_add(1, std::memory_order_relaxed);
            return t;
        }
    }
    return nullptr;
}

inline Task* Grab(State& a_s)
{
    std::lock_guard lk(a_s.mtx);
    return GrabLocked(a_s);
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
        if (a_s.claimable.load(std::memory_order_acquire))
            continue;
        Task* t = nullptr;
        {
            std::unique_lock lk(a_s.mtx);
            a_s.cv.wait(lk, [&] { return a_s.claimable.load(std::memory_order_acquire) != 0; });
            t = GrabLocked(a_s);
        }
        if (t) {
            Work(a_s, *t);
            t->users.fetch_sub(1, std::memory_order_release);
        }
    }
}
}  // namespace detail

// Starts a_workers decode threads, once per process; later calls do nothing.
// They are detached and live as long as the process. Without workers,
// Decode() runs every block on the calling thread.
inline void Start(unsigned a_workers)
{
    auto& s = detail::Get();
    unsigned none = 0;
    if (!s.workers.compare_exchange_strong(none, a_workers))
        return;
    for (unsigned i = 0; i < a_workers; ++i)
        std::thread([&s] { detail::Worker(s); }).detach();
}

// Decodes every block of one frame into a_out (the frame's whole output),
// the calling thread taking blocks too. Returns once all blocks are written:
// false if any of them did not decode to its exact size.
[[nodiscard]] inline bool Decode(const std::uint8_t* a_frame, const std::vector<Lz4Blocks::Block>& a_blocks,
    std::uint8_t* a_out)
{
    if (a_blocks.empty())
        return true;
    auto& s = detail::Get();
    detail::Task t;
    t.frame = a_frame;
    t.blocks = &a_blocks;
    t.out = a_out;
    {
        std::lock_guard lk(s.mtx);  // published under the lock: a worker cannot miss it
        s.tasks.push_back(&t);
        s.claimable.fetch_add(1, std::memory_order_release);
    }
    const auto helpers = (std::min)(a_blocks.size() - 1, std::size_t{ s.workers.load(std::memory_order_relaxed) });
    for (std::size_t i = 0; i < helpers; ++i)
        s.cv.notify_one();

    detail::Work(s, t);
    // Only blocks already being decoded by workers remain: a short wait.
    for (unsigned spins = 0; t.done.load(std::memory_order_acquire) < a_blocks.size(); ++spins) {
        if (spins < 2048) _mm_pause();
        else SwitchToThread();
    }
    {
        std::lock_guard lk(s.mtx);
        s.tasks.erase(std::find(s.tasks.begin(), s.tasks.end(), &t));
    }
    // A worker may still hold the task after finding nothing left in it.
    for (unsigned spins = 0; t.users.load(std::memory_order_acquire) != 0; ++spins) {
        if (spins < 2048) _mm_pause();
        else SwitchToThread();
    }
    return !t.err.load(std::memory_order_relaxed);
}
}  // namespace BlockPool
