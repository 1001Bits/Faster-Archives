#pragma once

// Test harness only (bIoProbe=1): how the game opens and reads its archives.
// Patches the game's imports of CreateFileA/W, ReadFile, ReadFileEx and
// CloseHandle; for every .bsa it records the open flags, and for every read of
// one: its size, its time inside the call (a ReadFileEx: until its completion
// routine runs), and how much of it was read before in this run (64 KiB blocks).

#include <unordered_map>
#include <unordered_set>

namespace IoProbe
{
namespace detail
{
    struct Bucket
    {
        std::uint64_t calls = 0, bytes = 0, ns = 0;
    };
    struct Pending
    {
        std::int64_t start;
        LPOVERLAPPED_COMPLETION_ROUTINE routine;
        int file;
        std::uint64_t offset;
        DWORD size;
    };

    inline decltype(&CreateFileA) g_createA = nullptr;
    inline decltype(&CreateFileW) g_createW = nullptr;
    inline decltype(&ReadFile) g_readFile = nullptr;
    inline decltype(&ReadFileEx) g_readFileEx = nullptr;
    inline decltype(&CloseHandle) g_closeHandle = nullptr;

    inline std::mutex g_lock;
    inline std::atomic<std::size_t> g_handleCount{ 0 };
    inline std::unordered_map<HANDLE, int> g_handles;  // open archive handles -> file index
    inline std::vector<std::pair<std::string, DWORD>> g_files;  // name, flags
    inline std::map<DWORD, int> g_flagCounts;
    inline std::unordered_set<std::uint64_t> g_seen;  // (file << 40) | 64 KiB block
    inline std::unordered_map<LPOVERLAPPED, Pending> g_pending;
    // [0] sync, [1] async; size buckets: <=4K <=16K <=64K <=256K <=1M >1M
    inline Bucket g_total[2], g_sizes[2][6];
    inline std::uint64_t g_repeatBytes = 0, g_slow1 = 0, g_slow10 = 0, g_maxNs = 0;
    inline double g_qpcNs = 0;

    inline std::int64_t Qpc()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }

    inline bool IsArchive(std::string_view a_name)
    {
        if (a_name.size() < 4) return false;
        auto tail = std::string(a_name.substr(a_name.size() - 4));
        for (auto& c : tail) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return tail == ".bsa";
    }

    inline std::string WideToUtf8(LPCWSTR a_s) noexcept
    {
        if (!a_s || !*a_s) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, a_s, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) return {};
        std::string u(static_cast<std::size_t>(n - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, a_s, -1, u.data(), n - 1, nullptr, nullptr);
        return u;
    }

    inline void Track(HANDLE a_h, std::string a_name, DWORD a_flags)
    {
        std::string toLog;
        {
            std::scoped_lock l(g_lock);
            g_handles[a_h] = static_cast<int>(g_files.size());
            g_handleCount.store(g_handles.size(), std::memory_order_release);
            ++g_flagCounts[a_flags];
            if (g_files.size() < 400)
                toLog = a_name;
            g_files.emplace_back(std::move(a_name), a_flags);
        }
        if (!toLog.empty())
            logger::info("IO open {} flags=0x{:08x}", toLog, a_flags);
    }

    inline int Lookup(HANDLE a_h)
    {
        if (g_handleCount.load(std::memory_order_acquire) == 0)
            return -1;
        std::scoped_lock l(g_lock);
        const auto it = g_handles.find(a_h);
        return it == g_handles.end() ? -1 : it->second;
    }

    inline int SizeBucket(DWORD a_n)
    {
        return a_n <= 4096 ? 0 : a_n <= 16384 ? 1 : a_n <= 65536 ? 2 : a_n <= 262144 ? 3 : a_n <= 1048576 ? 4 : 5;
    }

    inline void Record(int a_async, int a_file, std::uint64_t a_offset, DWORD a_size, std::int64_t a_ticks)
    {
        const auto ns = static_cast<std::uint64_t>(a_ticks * g_qpcNs);
        std::scoped_lock l(g_lock);
        auto& t = g_total[a_async];
        ++t.calls, t.bytes += a_size, t.ns += ns;
        auto& b = g_sizes[a_async][SizeBucket(a_size)];
        ++b.calls, b.bytes += a_size, b.ns += ns;
        g_slow1 += ns > 1'000'000;
        g_slow10 += ns > 10'000'000;
        g_maxNs = (std::max)(g_maxNs, ns);
        if (a_size == 0) return;
        for (std::uint64_t block = a_offset >> 16; block <= (a_offset + a_size - 1) >> 16; ++block) {
            const std::uint64_t lo = (std::max)(a_offset, block << 16), hi = (std::min)(a_offset + a_size, (block + 1) << 16);
            if (!g_seen.insert((static_cast<std::uint64_t>(a_file) << 40) | block).second) g_repeatBytes += hi - lo;
        }
    }

    inline HANDLE WINAPI CreateA(LPCSTR a_name, DWORD a_access, DWORD a_share, LPSECURITY_ATTRIBUTES a_sa, DWORD a_disp,
        DWORD a_flags, HANDLE a_template)
    {
        const HANDLE h = g_createA(a_name, a_access, a_share, a_sa, a_disp, a_flags, a_template);
        const DWORD lastErr = GetLastError();
        if (h != INVALID_HANDLE_VALUE && a_name && IsArchive(a_name)) Track(h, a_name, a_flags);
        SetLastError(lastErr);
        return h;
    }

    inline HANDLE WINAPI CreateW(LPCWSTR a_name, DWORD a_access, DWORD a_share, LPSECURITY_ATTRIBUTES a_sa, DWORD a_disp,
        DWORD a_flags, HANDLE a_template)
    {
        const HANDLE h = g_createW(a_name, a_access, a_share, a_sa, a_disp, a_flags, a_template);
        const DWORD lastErr = GetLastError();
        if (h != INVALID_HANDLE_VALUE && a_name) {
            const auto name = WideToUtf8(a_name);
            if (IsArchive(name)) Track(h, name, a_flags);
        }
        SetLastError(lastErr);
        return h;
    }

    inline BOOL WINAPI Read(HANDLE a_h, LPVOID a_buf, DWORD a_n, LPDWORD a_got, LPOVERLAPPED a_ov)
    {
        const int file = Lookup(a_h);
        if (file < 0) return g_readFile(a_h, a_buf, a_n, a_got, a_ov);
        std::uint64_t offset = 0;
        if (a_ov) {
            offset = a_ov->Offset | (static_cast<std::uint64_t>(a_ov->OffsetHigh) << 32);
        } else {
            LARGE_INTEGER zero{}, now{};
            if (SetFilePointerEx(a_h, zero, &now, FILE_CURRENT)) offset = static_cast<std::uint64_t>(now.QuadPart);
        }
        const auto t0 = Qpc();
        const BOOL ok = g_readFile(a_h, a_buf, a_n, a_got, a_ov);
        const DWORD lastErr = GetLastError();
        if (ok) {
            const DWORD bytes = a_got ? *a_got : a_n;
            Record(0, file, offset, bytes, Qpc() - t0);
        }
        SetLastError(lastErr);
        return ok;
    }

    inline void WINAPI Completed(DWORD a_error, DWORD a_bytes, LPOVERLAPPED a_ov)
    {
        Pending p{};
        bool found = false;
        {
            std::scoped_lock l(g_lock);
            if (const auto it = g_pending.find(a_ov); it != g_pending.end()) {
                p = it->second;
                g_pending.erase(it);
                found = true;
            }
        }
        if (!found) return;  // never ours
        if (a_error == 0)
            Record(1, p.file, p.offset, a_bytes, Qpc() - p.start);
        if (p.routine) p.routine(a_error, a_bytes, a_ov);
    }

    inline BOOL WINAPI ReadEx(HANDLE a_h, LPVOID a_buf, DWORD a_n, LPOVERLAPPED a_ov, LPOVERLAPPED_COMPLETION_ROUTINE a_routine)
    {
        const int file = Lookup(a_h);
        if (file < 0 || !a_ov) return g_readFileEx(a_h, a_buf, a_n, a_ov, a_routine);
        const std::uint64_t offset = a_ov->Offset | (static_cast<std::uint64_t>(a_ov->OffsetHigh) << 32);
        {
            std::scoped_lock l(g_lock);
            g_pending[a_ov] = { Qpc(), a_routine, file, offset, a_n };
        }
        const BOOL ok = g_readFileEx(a_h, a_buf, a_n, a_ov, &Completed);
        const DWORD lastErr = GetLastError();
        if (!ok) {
            std::scoped_lock l(g_lock);
            g_pending.erase(a_ov);
        }
        SetLastError(lastErr);
        return ok;
    }

    inline BOOL WINAPI Close(HANDLE a_h)
    {
        if (g_handleCount.load(std::memory_order_acquire) != 0) {
            std::scoped_lock l(g_lock);
            if (g_handles.erase(a_h))
                g_handleCount.store(g_handles.size(), std::memory_order_release);
        }
        return g_closeHandle(a_h);
    }

    template <class F>
    bool Patch(F a_hook, F& a_original, const char* a_name)
    {
        // Populate a_original BEFORE patching IAT so concurrent threads cannot jump through nullptr.
        if (const auto k32 = GetModuleHandleW(L"kernel32.dll"))
            a_original = reinterpret_cast<F>(GetProcAddress(k32, a_name));
        const auto old = SKSE::PatchIAT(a_hook, "kernel32.dll", a_name);
        if (!old) {
            logger::warn("IO probe: {} is not imported from kernel32.dll; not watched", a_name);
            return false;
        }
        a_original = reinterpret_cast<F>(old);
        return true;
    }
}  // namespace detail

inline void Install()
{
    using namespace detail;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcNs = 1e9 / static_cast<double>(f.QuadPart);
    // ReadFile and CloseHandle first: a handle must never be tracked without them.
    const bool reads = Patch(&Read, g_readFile, "ReadFile") && Patch(&Close, g_closeHandle, "CloseHandle");
    if (!reads) {
        logger::error("IO probe: ReadFile or CloseHandle could not be patched; probe off");
        return;
    }
    Patch(&ReadEx, g_readFileEx, "ReadFileEx");
    const bool a = Patch(&CreateA, g_createA, "CreateFileA");
    const bool w = Patch(&CreateW, g_createW, "CreateFileW");
    logger::info("IO probe installed (CreateFileA {}, CreateFileW {})", a ? "watched" : "not imported", w ? "watched" : "not imported");
}

// One line of totals so far, and per read size.
inline void Log(std::string_view a_when)
{
    using namespace detail;
    std::string flags;
    std::size_t opens = 0, pending = 0;
    Bucket total[2]{}, sizes[2][6]{};
    std::uint64_t repeatBytes = 0, slow1 = 0, slow10 = 0, maxNs = 0;
    {
        std::scoped_lock l(g_lock);
        opens = g_files.size();
        pending = g_pending.size();
        for (const auto& [f, n] : g_flagCounts) flags += std::format("{}0x{:08x}:{}", flags.empty() ? "" : ",", f, n);
        std::memcpy(total, g_total, sizeof(total));
        std::memcpy(sizes, g_sizes, sizeof(sizes));
        repeatBytes = g_repeatBytes;
        slow1 = g_slow1;
        slow10 = g_slow10;
        maxNs = g_maxNs;
    }
    const auto mb = [](std::uint64_t b) { return b / 1048576.0; };
    const auto ms = [](std::uint64_t ns) { return ns / 1e6; };
    logger::info("IO {} opens={} flags={} sync_reads={} sync_MB={:.1f} sync_ms={:.0f} async_reads={} async_MB={:.1f} "
                 "async_ms={:.0f} repeat_MB={:.1f} slow_over_1ms={} slow_over_10ms={} max_ms={:.1f} pending={}",
        a_when, opens, flags, total[0].calls, mb(total[0].bytes), ms(total[0].ns), total[1].calls,
        mb(total[1].bytes), ms(total[1].ns), mb(repeatBytes), slow1, slow10, ms(maxNs), pending);
    static constexpr const char* kName[] = { "<=4K", "<=16K", "<=64K", "<=256K", "<=1M", ">1M" };
    for (int a = 0; a < 2; ++a) {
        std::string line;
        for (int i = 0; i < 6; ++i) {
            const auto& b = sizes[a][i];
            if (b.calls) line += std::format(" {}:{}/{:.1f}MB/{:.0f}ms", kName[i], b.calls, mb(b.bytes), ms(b.ns));
        }
        if (!line.empty()) logger::info("IO {} {} sizes:{}", a_when, a ? "async" : "sync", line);
    }
}
}  // namespace IoProbe
