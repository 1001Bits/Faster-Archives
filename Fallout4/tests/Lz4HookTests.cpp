#include "Lz4Hook.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include <lz4frame.h>
#include <zlib.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

namespace
{
bool g_failed = false;
void Check(bool a_ok, const char* a_expr, int a_line)
{
    if (a_ok) return;
    g_failed = true;
    std::fprintf(stderr, "CHECK failed at line %d: %s\n", a_line, a_expr);
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

using Bytes = std::vector<std::uint8_t>;
using InflateFn = int (*)(z_streamp, int);

int g_foreignCalls = 0;
int CountingInflate(z_streamp a_strm, int a_flush)
{
    ++g_foreignCalls;
    return inflate(a_strm, a_flush);
}

// A stand-in for the game's inflate: zlib 1.2.x's exact 24-byte prologue,
// then undo it and continue in real zlib inflate.
std::uint8_t* MakeFakeInflate(std::uintptr_t a_continue)
{
    static const std::uint8_t body[] = {
        0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x41, 0x54, 0x41, 0x55,
        0x48, 0x8B, 0xEC, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,  // the real prologue
        0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00,                    // add rsp, 80h
        0x41, 0x5D, 0x41, 0x5C, 0x5D,                                // pop r13 / r12 / rbp
        0x48, 0x8B, 0x4C, 0x24, 0x08,                                // mov rcx, [rsp+8]
        0x8B, 0x54, 0x24, 0x10,                                      // mov edx, [rsp+10h]
        0x48, 0xB8,                                                  // mov rax, imm64
    };
    auto* p = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    std::memcpy(p, body, sizeof(body));
    std::memcpy(p + sizeof(body), &a_continue, sizeof(a_continue));
    p[sizeof(body) + 8] = 0xFF;  // jmp rax
    p[sizeof(body) + 9] = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), p, 4096);
    return p;
}

// What an earlier hook (Faster Decompression via Detours) leaves at the entry.
void PlantE9Hook(std::uint8_t* a_entry, std::uintptr_t a_to)
{
    auto* stub = a_entry + 2048;  // same allocation: always within rel32 range
    stub[0] = 0x48;
    stub[1] = 0xB8;
    std::memcpy(stub + 2, &a_to, sizeof(a_to));
    stub[10] = 0xFF;
    stub[11] = 0xE0;
    const auto rel = static_cast<std::int32_t>(stub - (a_entry + 5));
    a_entry[0] = 0xE9;
    std::memcpy(a_entry + 1, &rel, sizeof(rel));
    FlushInstructionCache(GetCurrentProcess(), a_entry, 4096);
}

void PlantMovRaxHook(std::uint8_t* a_entry, std::uintptr_t a_to)
{
    a_entry[0] = 0x48;
    a_entry[1] = 0xB8;
    std::memcpy(a_entry + 2, &a_to, sizeof(a_to));
    a_entry[10] = 0xFF;
    a_entry[11] = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), a_entry, 64);
}

void PlantFF25Hook(std::uint8_t* a_entry, std::uintptr_t a_to)
{
    a_entry[0] = 0xFF;
    a_entry[1] = 0x25;
    std::memset(a_entry + 2, 0, 4);
    std::memcpy(a_entry + 6, &a_to, sizeof(a_to));
    FlushInstructionCache(GetCurrentProcess(), a_entry, 64);
}

Bytes Payload(std::size_t a_n, unsigned a_seed)
{
    std::mt19937 rng(a_seed);
    Bytes v(a_n);
    for (std::size_t i = 0; i < a_n; ++i)
        v[i] = static_cast<std::uint8_t>((i / 9) % 37 + ((rng() & 0x1F) == 0 ? rng() : 0));
    return v;
}

Bytes Zlib(const Bytes& a_raw)
{
    uLongf n = compressBound(static_cast<uLong>(a_raw.size()));
    Bytes out(n);
    compress2(out.data(), &n, a_raw.data(), static_cast<uLong>(a_raw.size()), 6);
    out.resize(n);
    return out;
}

Bytes Lz4(const Bytes& a_raw)
{
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = LZ4F_max64KB;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.compressionLevel = 9;
    Bytes out(LZ4F_compressFrameBound(a_raw.size(), &prefs));
    out.resize(LZ4F_compressFrame(out.data(), out.size(), a_raw.data(), a_raw.size(), &prefs));
    return out;
}

// Drives one stream through the hooked entry like a game caller.
bool Decode(InflateFn a_fn, z_stream& a_zs, Bytes a_packed, const Bytes& a_raw, std::size_t a_inSlice, std::size_t a_outSlice)
{
    Bytes out(a_raw.size());
    a_zs.next_in = a_packed.data();
    a_zs.avail_in = 0;
    a_zs.next_out = out.data();
    a_zs.avail_out = 0;
    std::size_t fed = 0, offered = 0;
    for (int calls = 0; calls < 1'000'000; ++calls) {
        if (a_zs.avail_in == 0 && fed < a_packed.size()) {
            const auto n = a_inSlice ? (std::min)(a_inSlice, a_packed.size() - fed) : a_packed.size() - fed;
            a_zs.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        if (a_zs.avail_out == 0 && offered < out.size()) {
            const auto n = a_outSlice ? (std::min)(a_outSlice, out.size() - offered) : out.size() - offered;
            a_zs.avail_out = static_cast<uInt>(n);
            offered += n;
        }
        const int rc = a_fn(&a_zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) return out == a_raw && a_zs.total_out == a_raw.size();
        if (rc != Z_OK && rc != Z_BUF_ERROR) return false;
        if (rc == Z_BUF_ERROR && fed >= a_packed.size() && offered >= out.size()) return false;
    }
    return false;
}

void RunStreams(InflateFn a_fn, bool a_expectForeign)
{
    const auto raw = Payload(3'000'000, 7), raw2 = Payload(900'000, 8);
    const auto zl = Zlib(raw), lz = Lz4(raw), zl2 = Zlib(raw2), lz2 = Lz4(raw2);
    const auto before = Lz4Hook::GetStats();
    z_stream zs{};
    CHECK(inflateInit(&zs) == Z_OK);

    g_foreignCalls = 0;
    CHECK(Decode(a_fn, zs, zl, raw, 64 * 1024, 0));  // archive reader: zlib passes through
    CHECK(a_expectForeign == (g_foreignCalls > 0));
    CHECK(inflateReset(&zs) == Z_OK);

    g_foreignCalls = 0;
    CHECK(Decode(a_fn, zs, lz, raw, 64 * 1024, 0));  // archive reader: LZ4, 64 KiB input slices
    CHECK(g_foreignCalls == 0);                       // never reaches zlib or the earlier hook
    CHECK(a_fn(&zs, Z_NO_FLUSH) == Z_STREAM_END);     // repeated call after the end, like zlib
    CHECK(inflateReset(&zs) == Z_OK);

    CHECK(Decode(a_fn, zs, lz2, raw2, 0, 512 * 1024));  // texture streamer: whole chunk, 512 KiB out
    CHECK(inflateReset(&zs) == Z_OK);
    CHECK(Decode(a_fn, zs, zl2, raw2, 0, 512 * 1024));  // same z_stream back to zlib
    CHECK(inflateReset(&zs) == Z_OK);
    CHECK(Decode(a_fn, zs, lz, raw, 4096, 4096));       // small slices both ways
    CHECK(inflateEnd(&zs) == Z_OK);                     // zlib state untouched by LZ4 streams

    const auto after = Lz4Hook::GetStats();
    CHECK(after.streams - before.streams == 3);
    CHECK(after.completed - before.completed == 3);
    CHECK(after.errors == before.errors);
    CHECK(after.bytesOut - before.bytesOut == raw.size() * 2 + raw2.size());

    // A damaged frame is reported as a zlib data error, never as success.
    auto bad = lz;
    bad[bad.size() / 2] ^= 0x5A;
    bad[bad.size() / 2 + 1] ^= 0xA5;
    CHECK(inflateInit(&zs) == Z_OK);
    Bytes out(raw.size());
    zs.next_in = bad.data();
    zs.avail_in = static_cast<uInt>(bad.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = Z_OK;
    for (int i = 0; i < 1000 && rc == Z_OK; ++i) rc = a_fn(&zs, Z_NO_FLUSH);
    CHECK(rc == Z_DATA_ERROR || (rc == Z_STREAM_END && out != raw) || rc == Z_BUF_ERROR);
    CHECK(rc != Z_STREAM_END || out != raw);
    inflateEnd(&zs);
}
}  // namespace

std::vector<std::string> g_reports;
void Collect(const char* a_line) { g_reports.emplace_back(a_line); }

int main()
{
    const auto zlibInflate = reinterpret_cast<std::uintptr_t>(&inflate);
    Lz4Hook::SetReporter(&Collect);

    // 1. The game's own entry: original prologue relocated into the trampoline.
    auto* plain = MakeFakeInflate(zlibInflate);
    CHECK(Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(plain)).empty());
    CHECK(plain[0] == 0xE9);
    RunStreams(reinterpret_cast<InflateFn>(plain), false);
    // Ordinary streams never make zlib fail. (Input slices smaller than an LZ4
    // block do produce calls without output, which are reported for diagnosis.)
    for (const auto& r : g_reports) {
        const bool expected = r.find("zlib rejected") == std::string::npos;
        if (!expected) std::printf("unexpected report: %s\n", r.c_str());
        CHECK(expected);
    }
    // The entry still leads to us, and zlib work passed on is counted by caller.
    CHECK(Lz4Hook::VerifyEntries().empty());
    {
        const auto st = Lz4Hook::GetStats();
        CHECK(st.zlibCalls > 0 && st.zlibBytesOut > 0);
        const auto top = Lz4Hook::TopZlibCallers(4);
        CHECK(!top.empty() && top[0].bytes > 0 && top[0].calls > 0);
        CHECK(!top.empty() && top[0].site.find("FasterArchivesLz4HookTests.exe+") == 0);
    }

    // Data zlib rejects is counted and reported with the caller (this test, as module+offset).
    {
        const auto before = Lz4Hook::GetStats();
        g_reports.clear();
        z_stream zs{};
        CHECK(inflateInit(&zs) == Z_OK);
        Bytes junk(256, 0xEE), out(1024);
        zs.next_in = junk.data();
        zs.avail_in = static_cast<uInt>(junk.size());
        zs.next_out = out.data();
        zs.avail_out = static_cast<uInt>(out.size());
        CHECK(reinterpret_cast<InflateFn>(plain)(&zs, Z_NO_FLUSH) == Z_DATA_ERROR);
        inflateEnd(&zs);
        CHECK(Lz4Hook::GetStats().zlibFailures == before.zlibFailures + 1);
        CHECK(g_reports.size() == 1);
        CHECK(!g_reports.empty() && g_reports[0].find("zlib rejected a stream (rc -3) from FasterArchivesLz4HookTests.exe+") == 0);
        CHECK(!g_reports.empty() && g_reports[0].find("input starts EE EE EE EE") != std::string::npos);
    }

    // 2. Hooked first by another mod with a rel32 jump: chain over it.
    auto* viaE9 = MakeFakeInflate(zlibInflate);
    PlantE9Hook(viaE9, reinterpret_cast<std::uintptr_t>(&CountingInflate));
    CHECK(Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(viaE9)).empty());
    RunStreams(reinterpret_cast<InflateFn>(viaE9), true);

    // 3. ... or with an absolute jmp [rip].
    auto* viaFF25 = MakeFakeInflate(zlibInflate);
    PlantFF25Hook(viaFF25, reinterpret_cast<std::uintptr_t>(&CountingInflate));
    CHECK(Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(viaFF25)).empty());
    RunStreams(reinterpret_cast<InflateFn>(viaFF25), true);

    // 4. ... or with mov rax, imm64 ; jmp rax.
    auto* viaMovRax = MakeFakeInflate(zlibInflate);
    PlantMovRaxHook(viaMovRax, reinterpret_cast<std::uintptr_t>(&CountingInflate));
    CHECK(Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(viaMovRax)).empty());
    RunStreams(reinterpret_cast<InflateFn>(viaMovRax), true);
    CHECK(Lz4Hook::InstalledCount() == 4);

    // 4b. ... or with F4SE's 6-byte jmp [rip+disp32], its target kept elsewhere.
    auto* viaFF25Pool = MakeFakeInflate(zlibInflate);
    {
        const auto target = reinterpret_cast<std::uintptr_t>(&CountingInflate);
        std::memcpy(viaFF25Pool + 3000, &target, sizeof(target));  // the "branch pool" slot
        const std::int32_t disp = 3000 - 6;
        viaFF25Pool[0] = 0xFF;
        viaFF25Pool[1] = 0x25;
        std::memcpy(viaFF25Pool + 2, &disp, sizeof(disp));
        FlushInstructionCache(GetCurrentProcess(), viaFF25Pool, 4096);
    }
    CHECK(Lz4Hook::CheckEntry(reinterpret_cast<std::uintptr_t>(viaFF25Pool)).empty());
    CHECK(Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(viaFF25Pool)).empty());
    RunStreams(reinterpret_cast<InflateFn>(viaFF25Pool), true);
    CHECK(Lz4Hook::InstalledCount() == 5);

    // 5. Refusals leave the code untouched.
    CHECK(!Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(plain)).empty());  // twice
    auto* unknown = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    for (int i = 0; i < 64; ++i) unknown[i] = static_cast<std::uint8_t>(0x40 + i);
    Bytes snapshot(unknown, unknown + 64);
    CHECK(!Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(unknown)).empty());
    CHECK(Bytes(unknown, unknown + 64) == snapshot);
    CHECK(Lz4Hook::InstalledCount() == 5);

    // 6. A plugin that redirects an entry after us (without passing calls on)
    //    is reported, naming where the entry leads now.
    CHECK(Lz4Hook::VerifyEntries().empty());
    PlantE9Hook(plain, reinterpret_cast<std::uintptr_t>(&CountingInflate));
    {
        const auto problem = Lz4Hook::VerifyEntries();
        CHECK(problem.find("no longer leads to Faster Archives") != std::string::npos);
        CHECK(problem.find("it now jumps to FasterArchivesLz4HookTests.exe+") != std::string::npos);
    }

    // 7. Reclaim puts our hook in front of that plugin's jump again: LZ4 frames
    //    are decoded by us, zlib streams still reach the other plugin, and its
    //    calls are counted once.
    {
        const auto notes = Lz4Hook::Reclaim();
        CHECK(notes.find("put Faster Archives in front of it again") != std::string::npos);
        CHECK(Lz4Hook::VerifyEntries().empty());
        CHECK(Lz4Hook::InstalledCount() == 6);
        CHECK(Lz4Hook::Reclaim().empty());  // nothing changed since
        RunStreams(reinterpret_cast<InflateFn>(plain), true);
    }
    // 8. A plugin writes a 14-byte jump over ours and passes calls on to where
    //    our jump led: zlib streams still run the original prologue (from our
    //    trampoline, not the overwritten bytes) and LZ4 is still decoded; after
    //    Reclaim, calls go round through both of our hooks and still end in zlib.
    {
        auto* longJump = MakeFakeInflate(zlibInflate);
        CHECK(Lz4Hook::Install(reinterpret_cast<std::uintptr_t>(longJump)).empty());
        std::int32_t rel = 0;
        std::memcpy(&rel, longJump + 1, sizeof(rel));
        const auto gateway = reinterpret_cast<std::uintptr_t>(longJump) + 5 + rel;
        auto* stub = longJump + 2048;  // mov rax, gateway ; jmp rax
        stub[0] = 0x48;
        stub[1] = 0xB8;
        std::memcpy(stub + 2, &gateway, sizeof(gateway));
        stub[10] = 0xFF;
        stub[11] = 0xE0;
        PlantFF25Hook(longJump, reinterpret_cast<std::uintptr_t>(stub));
        RunStreams(reinterpret_cast<InflateFn>(longJump), false);
        CHECK(Lz4Hook::Reclaim().find("put Faster Archives in front of it again") != std::string::npos);
        CHECK(Lz4Hook::InstalledCount() == 8);
        RunStreams(reinterpret_cast<InflateFn>(longJump), false);
        CHECK(Lz4Hook::VerifyEntries().empty());
    }

    // An entry overwritten with something that is not a jump cannot be followed.
    {
        auto* entry = viaMovRax;
        DWORD old = 0;
        VirtualProtect(entry, 16, PAGE_EXECUTE_READWRITE, &old);
        std::memset(entry, 0xCC, 16);
        FlushInstructionCache(GetCurrentProcess(), entry, 16);
        const auto notes = Lz4Hook::Reclaim();
        CHECK(notes.find("cannot follow") != std::string::npos);
        CHECK(Lz4Hook::VerifyEntries().find("its first bytes were rewritten") != std::string::npos);
    }

    if (!g_failed) std::printf("Lz4Hook: all checks passed\n");
    return g_failed ? 1 : 0;
}
