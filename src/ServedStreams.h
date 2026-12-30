#pragma once

// Entries the plugin decoded for streams that read them in pieces.
//
// The game reads many files in several calls: a header, then the rest; or a
// buffered stream's fixed-size chunks. For a repacked entry the plugin decodes
// the whole entry in parallel on the stream's first read, keeps it here keyed
// by the stream, and answers that stream's later reads and forward seeks from
// it, advancing the stream's own "bytes served" counter exactly as the engine
// does. A stream is served entirely by the engine or entirely from here, never
// mixed: the engine would decode again from the start of the frame and hand
// out the wrong bytes. Game-independent, so the tests run the real bookkeeping.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ServedStreams
{
// Leaves new bytes uninitialised: decoding writes every one, and zeroing a
// large entry first would cost a single-threaded pass over it.
template <class T>
struct NoInit : std::allocator<T>
{
    template <class U>
    struct rebind
    {
        using other = NoInit<U>;
    };
    NoInit() = default;
    template <class U>
    NoInit(const NoInit<U>&) noexcept {}
    template <class U>
    void construct(U* a_p) noexcept
    {
        ::new (static_cast<void*>(a_p)) U;
    }
    template <class U, class... Args>
    void construct(U* a_p, Args&&... a_args)
    {
        ::new (static_cast<void*>(a_p)) U(std::forward<Args>(a_args)...);
    }
};

using Bytes = std::vector<std::uint8_t, NoInit<std::uint8_t>>;
using Buffer = std::shared_ptr<const Bytes>;

// Copies the next a_bytes of a_buffer for a stream that has handed out
// a_served bytes so far into a_dst (null: a skip), and advances a_served.
// Returns the bytes handed out: fewer at the end of the entry, 0 past it.
inline std::uint64_t Serve(const Bytes& a_buffer, std::uint32_t& a_served, void* a_dst, std::uint64_t a_bytes) noexcept
{
    const std::uint64_t left = a_served < a_buffer.size() ? a_buffer.size() - a_served : 0;
    const std::uint64_t n = (std::min)(left, a_bytes);
    if (n && a_dst)
        std::memcpy(a_dst, a_buffer.data() + a_served, static_cast<std::size_t>(n));
    a_served += static_cast<std::uint32_t>(n);
    return n;
}

class Table
{
public:
    // a_budget: decoded bytes held at most; streams beyond it stay with the engine.
    explicit Table(std::uint64_t a_budget) : _budget(a_budget) {}
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;

    // Room for an entry of a_bytes about to be decoded; false over budget.
    [[nodiscard]] bool Reserve(std::uint64_t a_bytes)
    {
        std::lock_guard lk(_m);
        if (a_bytes > _budget || _held > _budget - a_bytes)
            return false;
        _held += a_bytes;
        return true;
    }

    // Gives back a reservation whose entry was not adopted (decoding failed).
    void Unreserve(std::uint64_t a_bytes)
    {
        std::lock_guard lk(_m);
        _held -= (std::min)(_held, a_bytes);
    }

    // Serves a_stream from a_buffer from now on (its size was reserved).
    // a_tag names the entry, so a stream address reused for another entry
    // never gets this one.
    void Adopt(const void* a_stream, Buffer a_buffer, std::uint64_t a_tag)
    {
        Buffer dropped;
        {
            std::lock_guard lk(_m);
            ++_owners[a_buffer.get()];
            if (auto old = _streams.find(a_stream); old != _streams.end()) {
                Drop(old->second.buffer);
                dropped = std::move(old->second.buffer);
                old->second = { std::move(a_buffer), a_tag };
            } else {
                _streams.emplace(a_stream, Served{ std::move(a_buffer), a_tag });
                _count.store(_streams.size(), std::memory_order_release);
            }
        }
    }

    // The entry a_stream is served from, if it is the entry a_tag names.
    [[nodiscard]] Buffer Find(const void* a_stream, std::uint64_t a_tag)
    {
        if (_count.load(std::memory_order_acquire) == 0)
            return {};
        Buffer dropped;
        {
            std::lock_guard lk(_m);
            const auto it = _streams.find(a_stream);
            if (it == _streams.end())
                return {};
            if (it->second.tag != a_tag) {
                Drop(it->second.buffer);
                dropped = std::move(it->second.buffer);
                _streams.erase(it);
                _count.store(_streams.size(), std::memory_order_release);
                return {};
            }
            return it->second.buffer;
        }
    }

    // A clone continues where its source is, from the same decoded entry.
    void Share(const void* a_from, const void* a_to)
    {
        if (a_from == a_to || _count.load(std::memory_order_acquire) == 0)
            return;
        Buffer dropped;
        {
            std::lock_guard lk(_m);
            const auto it = _streams.find(a_from);
            if (it == _streams.end())
                return;
            auto served = it->second;
            ++_owners[served.buffer.get()];
            if (auto old = _streams.find(a_to); old != _streams.end()) {
                Drop(old->second.buffer);
                dropped = std::move(old->second.buffer);
                old->second = std::move(served);
            } else {
                _streams.emplace(a_to, std::move(served));
                _count.store(_streams.size(), std::memory_order_release);
            }
        }
    }

    // The stream is done with its entry (end reached, closed or destroyed).
    void Release(const void* a_stream)
    {
        if (_count.load(std::memory_order_acquire) == 0)
            return;
        Buffer dropped;
        {
            std::lock_guard lk(_m);
            const auto it = _streams.find(a_stream);
            if (it == _streams.end())
                return;
            Drop(it->second.buffer);
            dropped = std::move(it->second.buffer);
            _streams.erase(it);
            _count.store(_streams.size(), std::memory_order_release);
        }
    }

    [[nodiscard]] std::uint64_t Held() const
    {
        std::lock_guard lk(_m);
        return _held;
    }

    [[nodiscard]] std::size_t Streams() const
    {
        return _count.load(std::memory_order_acquire);
    }

private:
    // The budget counts each decoded entry once, however many streams share it.
    void Drop(const Buffer& a_buffer)
    {
        const auto it = _owners.find(a_buffer.get());
        if (it == _owners.end() || --it->second > 0)
            return;
        _held -= (std::min)(_held, std::uint64_t{ a_buffer->size() });
        _owners.erase(it);
    }

    struct Served
    {
        Buffer buffer;
        std::uint64_t tag{ 0 };
    };

    mutable std::mutex _m;
    std::unordered_map<const void*, Served> _streams;
    std::unordered_map<const Bytes*, int> _owners;
    std::atomic<std::size_t> _count{ 0 };
    std::uint64_t _held{ 0 };
    std::uint64_t _budget;
};
}  // namespace ServedStreams
