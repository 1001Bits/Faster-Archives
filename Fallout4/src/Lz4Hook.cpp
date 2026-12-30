#include "Lz4Hook.h"

#include "Lz4Inflate.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <algorithm>
#include <mutex>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <intrin.h>

namespace Lz4Hook
{
namespace
{
// The game's z_stream on x64 Windows (zlib 1.2.x, uLong = 32 bits).
struct ZStream
{
    std::uint8_t* next_in;
    std::uint32_t avail_in;
    std::uint32_t total_in;
    std::uint8_t* next_out;
    std::uint32_t avail_out;
    std::uint32_t total_out;
    const char* msg;
    void* state;
    void* zalloc;
    void* zfree;
    void* opaque;
    std::int32_t data_type;
    std::uint32_t adler;
    std::uint32_t reserved;  // "reserved for future use": zlib never reads or writes it
};
static_assert(offsetof(ZStream, reserved) == 80);

// Marks a z_stream whose current stream is an LZ4 frame we own, so calls
// after the first need no table lookup for ordinary zlib streams.
constexpr std::uint32_t kTag = 0x46345A4C;  // "LZ4F"

using InflateFn = int (*)(void*, int);

struct Entry
{
    Lz4Inflate::Stream stream;
    bool done{ false };
    std::uint64_t lastUse{ 0 };  // GetTickCount64 of the last call
};

// A stream the game stopped calling for this long was abandoned (its z_stream
// ended mid-frame); its decoder is freed once the table is full.
constexpr std::uint64_t kAbandonedMs = 60'000;

std::mutex g_streamsMtx;
std::unordered_map<void*, std::unique_ptr<Entry>> g_streams;
constexpr std::size_t kMaxStreams = 4096;

std::atomic<std::uint64_t> g_streamsStarted{ 0 }, g_completed{ 0 }, g_errors{ 0 }, g_bytesIn{ 0 }, g_bytesOut{ 0 },
    g_decodeTicks{ 0 }, g_bufErrors{ 0 }, g_emptyCalls{ 0 }, g_zlibFailures{ 0 }, g_zlibNoInput{ 0 },
    g_zlibBytesOut{ 0 }, g_zlibCalls{ 0 };
std::int64_t g_qpcFreq = 1;

enum class Kind { kLz4Error, kBufError, kEmptyCall, kZlibFailure, kZlibNoInput, kCount };
constexpr const char* kKindText[] = { "LZ4 frame error", "Z_BUF_ERROR on an LZ4 stream",
    "Z_OK without output on an LZ4 stream", "zlib rejected a stream", "zlib called without input" };
constexpr int kReportsPerKind = 16;
std::atomic<ReportFn> g_reporter{ nullptr };
std::atomic<int> g_reported[static_cast<int>(Kind::kCount)]{};

// module+offset, so an address can be looked up in the disassembly.
std::string Describe(const void* a_address)
{
    char module[MAX_PATH] = "?";
    HMODULE mod = nullptr;
    std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(a_address);
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCSTR>(a_address), &mod) &&
        GetModuleFileNameA(mod, module, sizeof(module))) {
        offset -= reinterpret_cast<std::uintptr_t>(mod);
    }
    const char* base = std::strrchr(module, '\\');
    char text[MAX_PATH + 24];
    std::snprintf(text, sizeof(text), "%s+%llX", base ? base + 1 : module, static_cast<unsigned long long>(offset));
    return text;
}

// One line naming the caller as module+offset. Only on rare paths: never for ordinary calls.
void Report(Kind a_kind, const void* a_caller, const ZStream& a_z, int a_rc, const std::uint8_t* a_firstIn)
{
    const ReportFn fn = g_reporter.load(std::memory_order_acquire);
    if (!fn) return;
    const int n = g_reported[static_cast<int>(a_kind)].fetch_add(1, std::memory_order_relaxed);
    if (n >= kReportsPerKind) return;
    const auto site = Describe(a_caller);
    char bytes[16] = "-";
    if (a_firstIn)
        std::snprintf(bytes, sizeof(bytes), "%02X %02X %02X %02X", a_firstIn[0], a_firstIn[1], a_firstIn[2], a_firstIn[3]);
    char line[384];
    std::snprintf(line, sizeof(line),
        "%s (rc %d) from %s: avail_in %u, avail_out %u, total_in %u, total_out %u, input starts %s%s",
        kKindText[static_cast<int>(a_kind)], a_rc, site.c_str(),
        a_z.avail_in, a_z.avail_out, a_z.total_in, a_z.total_out, bytes,
        n + 1 == kReportsPerKind ? " (no more reports of this kind)" : "");
    fn(line);
}

// zlib output by call site, lock-free: every call passed on is counted.
struct CallerSlot
{
    std::atomic<std::uintptr_t> site{ 0 };
    std::atomic<std::uint64_t> bytes{ 0 }, calls{ 0 };
};
constexpr std::size_t kCallerSlots = 64;  // the game has a few dozen inflate call sites
CallerSlot g_callers[kCallerSlots];

void CountZlib(const void* a_caller, std::uint64_t a_bytes) noexcept
{
    g_zlibCalls.fetch_add(1, std::memory_order_relaxed);
    g_zlibBytesOut.fetch_add(a_bytes, std::memory_order_relaxed);
    const auto site = reinterpret_cast<std::uintptr_t>(a_caller);
    std::size_t i = static_cast<std::size_t>((site >> 2) * 0x9E3779B97F4A7C15ull >> 58);  // 6 bits: 64 slots
    for (std::size_t n = 0; n < kCallerSlots; ++n, i = (i + 1) % kCallerSlots) {
        auto& slot = g_callers[i];
        std::uintptr_t current = slot.site.load(std::memory_order_acquire);
        if (current == 0 && slot.site.compare_exchange_strong(current, site, std::memory_order_acq_rel))
            current = site;
        if (current == site) {
            slot.bytes.fetch_add(a_bytes, std::memory_order_relaxed);
            slot.calls.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

std::mutex g_installMtx;
std::uintptr_t g_gateways[kMaxHooks]{};  // where each patched entry must keep jumping
std::uintptr_t g_targets[kMaxHooks]{};
InflateFn g_previous[kMaxHooks]{};
std::atomic<int> g_count{ 0 };

Entry* Begin(void* a_strm)
{
    std::lock_guard lk(g_streamsMtx);
    auto& slot = g_streams[a_strm];
    const auto now = GetTickCount64();
    if (!slot) {
        if (g_streams.size() > kMaxStreams) {  // drop finished or abandoned streams whose z_stream was not reused
            for (auto it = g_streams.begin(); it != g_streams.end();) {
                const auto& e = it->second;
                const bool stale = e && (e->done || now - e->lastUse > kAbandonedMs);
                it = (stale && it->first != a_strm) ? g_streams.erase(it) : std::next(it);
            }
        }
        slot = std::make_unique<Entry>();
    } else {
        slot->stream.Reset();
        slot->done = false;
    }
    slot->lastUse = now;
    return slot.get();
}

Entry* Find(void* a_strm)
{
    std::lock_guard lk(g_streamsMtx);
    const auto it = g_streams.find(a_strm);
    return it == g_streams.end() ? nullptr : it->second.get();
}

void Forget(void* a_strm)
{
    std::lock_guard lk(g_streamsMtx);
    g_streams.erase(a_strm);
}

bool IsMagicPrefix(const std::uint8_t* a_p, std::size_t a_n) noexcept
{
    static constexpr std::uint8_t magic[4] = { 0x04, 0x22, 0x4D, 0x18 };
    return a_n < 4 && std::memcmp(a_p, magic, a_n) == 0;
}

// zlib's call, watched for errors: they are rare for real zlib streams, so one
// usually means LZ4 data reached zlib or a caller misuses the stream.
// Calls passed on can come back into another of our slots (Reclaim put a
// second hook in front of a later one): only the outermost call counts them.
thread_local int t_passOnDepth = 0;
thread_local int t_nested = 0;

InflateFn FirstPrevious() noexcept;

int PassOn(InflateFn a_previous, void* a_strm, int a_flush, const void* a_caller)
{
    auto* z = static_cast<ZStream*>(a_strm);
    if (t_passOnDepth > 0) {
        // A plugin that hooked inflate after us and passes calls back to the
        // entry would send them round for ever: past a few rounds, go straight
        // to what the entry led to before any of us.
        const InflateFn next = t_nested >= kMaxHooks + 2 ? FirstPrevious() : a_previous;
        ++t_nested;
        const int rc = next(a_strm, a_flush);
        --t_nested;
        return rc;
    }
    std::uint8_t first[4]{};
    const bool haveFirst = z->next_in && z->avail_in >= 4;
    if (haveFirst) std::memcpy(first, z->next_in, 4);
    const ZStream before = *z;
    ++t_passOnDepth;
    const int rc = a_previous(a_strm, a_flush);
    --t_passOnDepth;
    CountZlib(a_caller, before.avail_out - z->avail_out);
    if (rc < 0 && !(rc == Lz4Inflate::kBufError && (before.avail_in == 0 || before.avail_out == 0))) {
        g_zlibFailures.fetch_add(1, std::memory_order_relaxed);
        Report(Kind::kZlibFailure, a_caller, before, rc, haveFirst ? first : nullptr);
    } else if (rc == Lz4Inflate::kBufError && before.avail_in == 0 && before.avail_out != 0 && before.total_in == 0) {
        // A fresh stream given no input: harmless for most callers, but the
        // texture streamer fails the read (seen with stored DX10 chunks).
        g_zlibNoInput.fetch_add(1, std::memory_order_relaxed);
        Report(Kind::kZlibNoInput, a_caller, before, rc, nullptr);
    }
    return rc;
}

int Dispatch(int a_slot, void* a_strm, int a_flush, const void* a_caller)
{
    auto* z = static_cast<ZStream*>(a_strm);
    const InflateFn previous = g_previous[a_slot];
    if (!z)
        return previous(a_strm, a_flush);

    Entry* entry = nullptr;
    if (z->total_in == 0 && z->total_out == 0) {
        // A fresh stream, or one reset by inflateReset: decide what it is.
        const bool lz4 = z->next_in && Lz4Inflate::IsFrameStart(z->next_in, z->avail_in);
        if (!lz4) {
            if (z->reserved == kTag) {
                Forget(a_strm);
                z->reserved = 0;
            }
            if (z->next_in && z->avail_in && IsMagicPrefix(z->next_in, z->avail_in)) {
                g_bufErrors.fetch_add(1, std::memory_order_relaxed);
                Report(Kind::kBufError, a_caller, *z, Lz4Inflate::kBufError, nullptr);
                return Lz4Inflate::kBufError;  // too little input to tell; no progress
            }
            return PassOn(previous, a_strm, a_flush, a_caller);
        }
        entry = Begin(a_strm);
        z->reserved = kTag;
        g_streamsStarted.fetch_add(1, std::memory_order_relaxed);
    } else if (z->reserved != kTag) {
        return PassOn(previous, a_strm, a_flush, a_caller);
    } else if (!(entry = Find(a_strm))) {
        g_errors.fetch_add(1, std::memory_order_relaxed);
        Report(Kind::kLz4Error, a_caller, *z, Lz4Inflate::kDataError, nullptr);
        return Lz4Inflate::kDataError;
    }

    if (entry->done)
        return Lz4Inflate::kStreamEnd;
    entry->lastUse = GetTickCount64();
    const ZStream before = *z;
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const int rc = entry->stream.Step(*z);
    QueryPerformanceCounter(&t1);
    g_decodeTicks.fetch_add(static_cast<std::uint64_t>(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
    g_bytesIn.fetch_add(before.avail_in - z->avail_in, std::memory_order_relaxed);
    g_bytesOut.fetch_add(before.avail_out - z->avail_out, std::memory_order_relaxed);
    if (rc == Lz4Inflate::kStreamEnd) {
        entry->stream.Reset();  // free the decoder now; the entry only remembers "done"
        entry->done = true;
        g_completed.fetch_add(1, std::memory_order_relaxed);
    } else if (rc == Lz4Inflate::kDataError || rc == Lz4Inflate::kMemError) {
        g_errors.fetch_add(1, std::memory_order_relaxed);
        Report(Kind::kLz4Error, a_caller, before, rc, nullptr);
    } else if (rc == Lz4Inflate::kBufError) {
        g_bufErrors.fetch_add(1, std::memory_order_relaxed);
        Report(Kind::kBufError, a_caller, before, rc, nullptr);
    } else if (z->avail_out == before.avail_out && z->avail_in != before.avail_in) {
        g_emptyCalls.fetch_add(1, std::memory_order_relaxed);
        Report(Kind::kEmptyCall, a_caller, before, rc, nullptr);
    }
    return rc;
}

// Reached through the gateway's jmp, so the return address is the game's call site.
template <int Slot>
int Hooked(void* a_strm, int a_flush)
{
    return Dispatch(Slot, a_strm, a_flush, _ReturnAddress());
}

constexpr InflateFn kHooked[kMaxHooks] = { &Hooked<0>, &Hooked<1>, &Hooked<2>, &Hooked<3>, &Hooked<4>, &Hooked<5>,
    &Hooked<6>, &Hooked<7> };

// Executable memory reachable from a_near with a rel32 jump.
std::uint8_t* AllocNear(std::uintptr_t a_near, std::size_t a_size)
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity;
    constexpr std::uintptr_t kRange = 0x7FF00000;  // stay inside +-2 GiB
    const std::uintptr_t lo = a_near > kRange ? a_near - kRange : gran;
    const std::uintptr_t hi = a_near + kRange;
    for (int dir = 0; dir < 2; ++dir) {
        // Search outwards from the target, first downwards, then upwards.
        for (std::uintptr_t addr = (a_near / gran) * gran; dir == 0 ? addr > lo : addr < hi;
             addr = dir == 0 ? addr - gran : addr + gran) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)))
                continue;
            if (mbi.State != MEM_FREE)
                continue;
            if (auto* p = static_cast<std::uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(addr), a_size,
                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
                return p;
        }
    }
    return nullptr;
}

void EmitAbsJump(std::uint8_t* a_at, std::uintptr_t a_to)
{
    a_at[0] = 0xFF;  // jmp qword ptr [rip+0]
    a_at[1] = 0x25;
    std::memset(a_at + 2, 0, 4);
    std::memcpy(a_at + 6, &a_to, sizeof(a_to));
}
}  // namespace

namespace
{
constexpr std::uint8_t kPrologue[] = {
    0x89, 0x54, 0x24, 0x10,              // mov [rsp+10h], edx
    0x48, 0x89, 0x4C, 0x24, 0x08,        // mov [rsp+8], rcx      <- 9 relocatable bytes end here
    0x55, 0x41, 0x54, 0x41, 0x55,        // push rbp / r12 / r13
    0x48, 0x8B, 0xEC,                    // mov rbp, rsp
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,  // sub rsp, 80h
};

struct EntryForm
{
    std::size_t stolen{ 0 };            // bytes replaced by our jump (0 = unrecognised)
    std::uintptr_t previousTarget{ 0 };  // where an earlier hook's jump led
};

EntryForm Classify(std::uintptr_t a_inflate)
{
    EntryForm f;
    const auto* entry = reinterpret_cast<const std::uint8_t*>(a_inflate);
    if (std::memcmp(entry, kPrologue, sizeof(kPrologue)) == 0) {
        f.stolen = 9;
    } else if (entry[0] == 0xE9) {
        std::int32_t rel = 0;
        std::memcpy(&rel, entry + 1, sizeof(rel));
        f.previousTarget = a_inflate + 5 + static_cast<std::intptr_t>(rel);
        f.stolen = 5;
    } else if (entry[0] == 0xFF && entry[1] == 0x25 && entry[2] == 0 && entry[3] == 0 && entry[4] == 0 && entry[5] == 0) {
        std::memcpy(&f.previousTarget, entry + 6, sizeof(f.previousTarget));
        f.stolen = 14;
    } else if (entry[0] == 0xFF && entry[1] == 0x25) {
        // jmp qword ptr [rip+disp32] with its target stored elsewhere (a trampoline pool).
        std::int32_t disp = 0;
        std::memcpy(&disp, entry + 2, sizeof(disp));
        const auto slotAddress = a_inflate + 6 + static_cast<std::intptr_t>(disp);
        MEMORY_BASIC_INFORMATION mbi{};
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                    PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (VirtualQuery(reinterpret_cast<const void*>(slotAddress), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
            (mbi.Protect & kReadable) && !(mbi.Protect & PAGE_GUARD) &&
            slotAddress + 8 <= reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
            std::memcpy(&f.previousTarget, reinterpret_cast<const void*>(slotAddress), sizeof(f.previousTarget));
            f.stolen = f.previousTarget ? 6 : 0;
        }
    } else if (entry[0] == 0x48 && entry[1] == 0xB8 && entry[10] == 0xFF && entry[11] == 0xE0) {
        std::memcpy(&f.previousTarget, entry + 2, sizeof(f.previousTarget));  // mov rax, imm64 ; jmp rax
        f.stolen = 12;
    }
    return f;
}

constexpr const char* kUnrecognised =
    "unrecognised inflate entry bytes (a different zlib build, or another mod hooks it in an unknown way)";
}  // namespace

std::string CheckEntry(std::uintptr_t a_inflate)
{
    if (!a_inflate)
        return "no inflate entry";
    return Classify(a_inflate).stolen ? std::string{} : std::string(kUnrecognised);
}

namespace
{
// a_again: a_inflate was redirected by us before and has since been taken
// over by another hook (Reclaim).
std::string InstallImpl(std::uintptr_t a_inflate, bool a_again);

std::string InstallOver(std::uintptr_t a_inflate) { return InstallImpl(a_inflate, true); }
}  // namespace

std::string Install(std::uintptr_t a_inflate) { return InstallImpl(a_inflate, false); }

namespace
{
std::string InstallImpl(std::uintptr_t a_inflate, bool a_again)
{
    std::lock_guard lk(g_installMtx);
    if (!a_inflate)
        return "no inflate entry";
    const int slot = g_count.load();
    for (int i = 0; i < slot && !a_again; ++i)
        if (g_targets[i] == a_inflate)
            return "this inflate entry is already redirected";
    if (slot >= kMaxHooks)
        return "too many inflate entries";
    if (g_qpcFreq == 1) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        g_qpcFreq = f.QuadPart ? f.QuadPart : 1;
    }

    auto* entry = reinterpret_cast<std::uint8_t*>(a_inflate);
    const auto form = Classify(a_inflate);
    if (!form.stolen)
        return kUnrecognised;
    const std::size_t stolen = form.stolen;
    const std::uintptr_t previousTarget = form.previousTarget;

    auto* code = AllocNear(a_inflate, 64);
    if (!code)
        return "no executable memory near the game's inflate";
    // [0]  gateway:    jmp [rip] -> Hooked<slot>
    // [16] trampoline: the original prologue + jmp back behind it, or jmp to the earlier hook
    EmitAbsJump(code, reinterpret_cast<std::uintptr_t>(kHooked[slot]));
    auto* trampoline = code + 16;
    if (previousTarget) {
        EmitAbsJump(trampoline, previousTarget);
    } else {
        // All 24 prologue bytes (verified above, position-independent) run here
        // and the jump returns behind them: a plugin that later writes a longer
        // jump over ours (up to 24 bytes) never lands in the middle of its bytes.
        std::memcpy(trampoline, kPrologue, sizeof(kPrologue));
        EmitAbsJump(trampoline + sizeof(kPrologue), a_inflate + sizeof(kPrologue));
    }
    DWORD ignored = 0;
    if (!VirtualProtect(code, 64, PAGE_EXECUTE_READ, &ignored)) {
        VirtualFree(code, 0, MEM_RELEASE);
        return "could not make the redirect stub executable";
    }
    FlushInstructionCache(GetCurrentProcess(), code, 64);

    g_previous[slot] = reinterpret_cast<InflateFn>(trampoline);
    g_targets[slot] = a_inflate;
    g_gateways[slot] = reinterpret_cast<std::uintptr_t>(code);

    std::uint8_t patch[14];
    std::memset(patch, 0x90, sizeof(patch));  // NOP the tail of the replaced instructions
    patch[0] = 0xE9;
    const auto rel = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(code)) -
                     static_cast<std::int64_t>(a_inflate + 5);
    const auto rel32 = static_cast<std::int32_t>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old = 0;
    if (!VirtualProtect(entry, stolen, PAGE_EXECUTE_READWRITE, &old)) {
        g_previous[slot] = nullptr;
        g_targets[slot] = 0;
        return "could not unprotect the inflate entry";
    }
    if (a_again && (a_inflate & 7) == 0) {
        // The game may be running inflate right now: only the first 8 bytes
        // change, in one atomic write (our 5-byte jump; the rest of the other
        // plugin's jump stays and is never reached).
        auto* qword = reinterpret_cast<volatile LONG64*>(entry);
        LONG64 current = *qword, wanted = 0;
        do {
            std::uint8_t bytes[8];
            std::memcpy(bytes, const_cast<const LONG64*>(&current), 8);
            std::memcpy(bytes, patch, 5);
            std::memcpy(&wanted, bytes, 8);
        } while (InterlockedCompareExchange64(qword, wanted, current) != current && ((current = *qword), true));
    } else {
        std::memcpy(entry, patch, stolen);
    }
    VirtualProtect(entry, stolen, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, stolen);
    g_count.store(slot + 1);
    return {};
}
}  // namespace

int InstalledCount() noexcept { return g_count.load(); }

namespace
{
InflateFn FirstPrevious() noexcept { return g_previous[0]; }
}  // namespace

namespace
{
// Whether the entry patched into slot a_slot still jumps to that slot's gateway.
bool LeadsToUs(int a_slot) noexcept
{
    const auto* entry = reinterpret_cast<const std::uint8_t*>(g_targets[a_slot]);
    std::int32_t rel = 0;
    std::memcpy(&rel, entry + 1, sizeof(rel));
    return entry[0] == 0xE9 && g_targets[a_slot] + 5 + static_cast<std::intptr_t>(rel) == g_gateways[a_slot];
}

// The most recent slot installed on a_target: the one the entry must lead to.
int NewestSlotFor(std::uintptr_t a_target) noexcept
{
    int newest = -1;
    for (int i = 0; i < g_count.load(); ++i)
        if (g_targets[i] == a_target) newest = i;
    return newest;
}
}  // namespace

std::string Reclaim()
{
    std::string notes;
    std::uintptr_t done[kMaxHooks]{};
    int doneCount = 0;
    const int count = g_count.load();
    for (int i = 0; i < count; ++i) {
        const auto target = g_targets[i];
        if (std::find(done, done + doneCount, target) != done + doneCount)
            continue;
        done[doneCount++] = target;
        const int newest = NewestSlotFor(target);
        if (newest < 0 || LeadsToUs(newest))
            continue;
        if (!notes.empty()) notes += "; ";
        const auto form = Classify(target);
        if (!form.previousTarget) {
            notes += "inflate at " + Describe(reinterpret_cast<const void*>(target)) +
                     " was rewritten in a way Faster Archives cannot follow";
            continue;
        }
        // Another plugin redirected inflate after us. Put our hook in front of
        // its jump again: its own code keeps receiving every zlib stream, and
        // LZ4 frames never reach it.
        const auto where = Describe(reinterpret_cast<const void*>(form.previousTarget));
        auto err = InstallOver(target);
        notes += err.empty() ? "inflate was redirected to " + where + " after Faster Archives; put Faster Archives in front of it again"
                             : "inflate was redirected to " + where + " after Faster Archives, which could not get in front again: " + err;
    }
    return notes;
}

std::string VerifyEntries()
{
    std::string problems;
    const int count = g_count.load();
    for (int i = 0; i < count; ++i) {
        if (NewestSlotFor(g_targets[i]) != i || LeadsToUs(i))
            continue;
        const auto* entry = reinterpret_cast<const std::uint8_t*>(g_targets[i]);
        if (!problems.empty()) problems += "; ";
        problems += "inflate at " + Describe(entry) + " no longer leads to Faster Archives";
        // Follow the new jump through stubs (Detours and similar) to the module behind it.
        std::uintptr_t destination = Classify(g_targets[i]).previousTarget;
        for (int hop = 0; hop < 3 && destination; ++hop) {
            const auto next = Classify(destination).previousTarget;
            if (!next) break;
            destination = next;
        }
        problems += destination ? ": it now jumps to " + Describe(reinterpret_cast<const void*>(destination))
                                : ": its first bytes were rewritten";
    }
    return problems;
}

std::vector<CallerStat> TopZlibCallers(std::size_t a_max)
{
    std::vector<CallerStat> all;
    for (const auto& slot : g_callers) {
        const auto site = slot.site.load(std::memory_order_acquire);
        if (!site) continue;
        all.push_back({ Describe(reinterpret_cast<const void*>(site)), slot.bytes.load(std::memory_order_relaxed),
            slot.calls.load(std::memory_order_relaxed) });
    }
    std::sort(all.begin(), all.end(), [](const CallerStat& a, const CallerStat& b) { return a.bytes > b.bytes; });
    if (all.size() > a_max) all.resize(a_max);
    return all;
}

Stats GetStats() noexcept
{
    Stats s;
    s.streams = g_streamsStarted.load(std::memory_order_relaxed);
    s.completed = g_completed.load(std::memory_order_relaxed);
    s.errors = g_errors.load(std::memory_order_relaxed);
    s.bytesIn = g_bytesIn.load(std::memory_order_relaxed);
    s.bytesOut = g_bytesOut.load(std::memory_order_relaxed);
    s.decodeNs = static_cast<std::uint64_t>(
        static_cast<double>(g_decodeTicks.load(std::memory_order_relaxed)) * 1e9 / static_cast<double>(g_qpcFreq));
    s.bufErrors = g_bufErrors.load(std::memory_order_relaxed);
    s.emptyCalls = g_emptyCalls.load(std::memory_order_relaxed);
    s.zlibFailures = g_zlibFailures.load(std::memory_order_relaxed);
    s.zlibNoInput = g_zlibNoInput.load(std::memory_order_relaxed);
    s.zlibBytesOut = g_zlibBytesOut.load(std::memory_order_relaxed);
    s.zlibCalls = g_zlibCalls.load(std::memory_order_relaxed);
    s.batches = Lz4Inflate::g_batches.load(std::memory_order_relaxed);
    s.batchBytes = Lz4Inflate::g_batchBytes.load(std::memory_order_relaxed);
    s.lz4fCalls = Lz4Inflate::g_lz4fCalls.load(std::memory_order_relaxed);
    return s;
}

void SetReporter(ReportFn a_fn) noexcept { g_reporter.store(a_fn, std::memory_order_release); }
}  // namespace Lz4Hook
