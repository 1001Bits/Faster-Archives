#include "PCH.h"

#include "Decoder.h"

#include "ArchiveReads.h"
#include "GameInflate.h"
#include "Lz4Hook.h"
#include "Lz4Inflate.h"
#include "Mo2Env.h"
#include "Settings.h"

#include <atomic>
#include <cstring>
#include <format>
#include <thread>

namespace Decoder
{
namespace
{
std::uintptr_t s_inflate = 0;
std::size_t s_repacked = 0;  // repacked archives in the load order (Install)

// module+offset, so an address can be looked up in the disassembly.
std::string Where(std::uintptr_t a_address)
{
    char module[MAX_PATH] = "?";
    HMODULE mod = nullptr;
    std::uintptr_t offset = a_address;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(a_address), &mod) &&
        GetModuleFileNameA(mod, module, sizeof(module))) {
        offset -= reinterpret_cast<std::uintptr_t>(mod);
    }
    const char* base = std::strrchr(module, '\\');
    return std::format("{}+{:X}", base ? base + 1 : module, offset);
}

std::wstring Wide(const std::string& a_s) { return { a_s.begin(), a_s.end() }; }

// Decoder time is summed over the game's threads that call inflate, so MB/s is per such thread.
std::string Describe(const Lz4Hook::Stats& a_s)
{
    const double mbOut = a_s.bytesOut / 1048576.0;
    const double seconds = a_s.decodeNs / 1e9;
    const double zlibMb = a_s.zlibBytesOut / 1048576.0;
    return std::format("{} LZ4 entries decoded ({} complete, {} errors), {:.1f} MB -> {:.1f} MB in {:.2f}s ({:.0f} MB/s; "
                       "{:.1f} MB of it on several CPU threads, in {} calls; {} calls through LZ4F); zlib (not repacked) {:.1f} MB in {} calls; "
                       "LZ4 share {:.1f}%; flagged: {} Z_BUF_ERROR, "
                       "{} calls without output, {} zlib errors, {} zlib calls without input",
        a_s.streams, a_s.completed, a_s.errors, a_s.bytesIn / 1048576.0, mbOut, seconds,
        seconds > 0 ? mbOut / seconds : 0.0, a_s.batchBytes / 1048576.0, a_s.batches, a_s.lz4fCalls, zlibMb, a_s.zlibCalls,
        mbOut + zlibMb > 0 ? 100.0 * mbOut / (mbOut + zlibMb) : 0.0, a_s.bufErrors, a_s.emptyCalls, a_s.zlibFailures,
        a_s.zlibNoInput);
}

Lz4Hook::Stats Minus(const Lz4Hook::Stats& a_now, const Lz4Hook::Stats& a_then)
{
    Lz4Hook::Stats d;
    d.streams = a_now.streams - a_then.streams;
    d.completed = a_now.completed - a_then.completed;
    d.errors = a_now.errors - a_then.errors;
    d.bytesIn = a_now.bytesIn - a_then.bytesIn;
    d.bytesOut = a_now.bytesOut - a_then.bytesOut;
    d.decodeNs = a_now.decodeNs - a_then.decodeNs;
    d.bufErrors = a_now.bufErrors - a_then.bufErrors;
    d.emptyCalls = a_now.emptyCalls - a_then.emptyCalls;
    d.zlibFailures = a_now.zlibFailures - a_then.zlibFailures;
    d.zlibNoInput = a_now.zlibNoInput - a_then.zlibNoInput;
    d.zlibBytesOut = a_now.zlibBytesOut - a_then.zlibBytesOut;
    d.zlibCalls = a_now.zlibCalls - a_then.zlibCalls;
    d.batches = a_now.batches - a_then.batches;
    d.batchBytes = a_now.batchBytes - a_then.batchBytes;
    d.lz4fCalls = a_now.lz4fCalls - a_then.lz4fCalls;
    return d;
}

// Where the zlib output that LZ4 does not cover comes from (whole session).
void LogZlibCallers(const char* a_when)
{
    const auto top = Lz4Hook::TopZlibCallers(8);
    if (top.empty()) return;
    std::string line;
    for (const auto& c : top)
        line += std::format("{}{} {:.1f} MB/{} calls", line.empty() ? "" : ", ", c.site, c.bytes / 1048576.0, c.calls);
    logger::info("ZLIB ({}): by caller: {}", a_when, line);
}

const wchar_t* kRestoreHint =
    L"To fix it, update Faster Archives, or restore the archives: double-click \"Restore archives.cmd\" in the "
    L"Faster Archives folder beside the game (with Mod Organizer, beside its mods folder), or set bRestoreArchives=1 in Data\\F4SE\\Plugins\\FasterArchives.ini "
    L"and start the game again (with Mod Organizer and only copies in it, disable the mod \"";

LARGE_INTEGER s_loadStart{};
Lz4Hook::Stats s_atLoadStart;

// A call needs this many 64 KiB blocks to go to several CPU threads: anything smaller
// decodes in about the time it takes to wake a thread.
constexpr std::uint32_t kMinBatch = 4;

// Measured on real chunks: nothing gained beyond three. Never most of the cores: the game needs them.
unsigned AutoDecodeThreads()
{
    return std::thread::hardware_concurrency() >= 6 ? 3 : 1;
}
}  // namespace

std::string Prepare()
{
    const auto found = GameInflate::Locate(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
    if (!found.inflate)
        return found.problem;
    if (auto unusable = Lz4Hook::CheckEntry(found.inflate); !unusable.empty())
        return unusable;
    s_inflate = found.inflate;
    logger::info("inflate found: zlibStreamDetail vtable at {}, Inflate at {}, inflate at {}", Where(found.vtable),
        Where(found.wrapper), Where(found.inflate));
    return {};
}

void Install(std::size_t a_repackedArchives)
{
    s_repacked = a_repackedArchives;
    const std::string err = s_inflate ? Lz4Hook::Install(s_inflate) : "the game's zlib inflate could not be located";
    if (err.empty()) {
        logger::info("LZ4 decoder installed over inflate at {} ({} repacked archives in the load order)", Where(s_inflate),
            a_repackedArchives);
        Lz4Hook::SetReporter([](const char* a_line) { logger::warn("{}", a_line); });
        const unsigned threads = Settings::iDecodeThreads ? (std::min)(static_cast<unsigned>(Settings::iDecodeThreads), 16u) : AutoDecodeThreads();
        if (a_repackedArchives && threads > 1) {
            Lz4Inflate::EnableMultiCore(threads - 1, kMinBatch);
            logger::info("LZ4 decoding uses up to {} CPU threads for a call of {} blocks or more", threads, kMinBatch);
        }
        return;
    }
    logger::error("LZ4 decoder not installed: {}", err);
    if (a_repackedArchives == 0)
        return;  // nothing repacked: the game reads its archives as always

    const auto text = std::format(
        L"Faster Archives could not install its LZ4 decoder:\n{}\n\n{} archives are repacked and cannot be read "
        L"this session: textures, models and animations from them would be missing, and the game can crash.\n\n"
        L"Quit the game now? (Recommended)\n\n{}{}\" instead).",
        Wide(err), a_repackedArchives, kRestoreHint, Mo2Env::kModName);
    if (MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_YESNO | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND) == IDYES) {
        logger::info("the player chose to quit");
        spdlog::default_logger()->flush();
        TerminateProcess(GetCurrentProcess(), 1);
    }
}

void Check(const char* a_when)
{
    if (Lz4Hook::InstalledCount() == 0)
        return;
    if (const auto notes = Lz4Hook::Reclaim(); !notes.empty())
        logger::warn("{} ({})", notes, a_when);
    const auto problem = Lz4Hook::VerifyEntries();
    if (problem.empty())
        return;
    static std::atomic<bool> s_reported{ false };
    if (s_reported.exchange(true))
        return;
    logger::error("{} ({}). Repacked archives can only be read if that plugin passes calls on.", problem, a_when);
    if (s_repacked == 0)
        return;
    const auto text = std::format(
        L"Another plugin took over the game's zlib decompression after Faster Archives:\n{}\n\n{} archives are "
        L"repacked. If that plugin does not pass them on, textures, models and animations from them fail to load "
        L"(missing textures, endless loading screens).\n\nUpdate or remove that plugin. {}{}\" instead).",
        Wide(problem), s_repacked, kRestoreHint, Mo2Env::kModName);
    std::thread([text] {  // never block loading
        MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    }).detach();
}

void LogSummary(const char* a_when)
{
    logger::info("SUMMARY ({}): {}", a_when, Describe(Lz4Hook::GetStats()));
    const auto reads = ArchiveReads::GetStats();
    logger::info("DISK ({}): {} archives opened, {} of them through the Windows file cache; {} reads fetched {:.1f} MB at once and "
                 "answered {} pieces of 64 KB; {} other 64 KB reads",
        a_when, reads.archives, reads.cachedOpens, reads.diskReads, reads.diskBytes / 1048576.0, reads.piecesServed, reads.passed);
    if (std::strcmp(a_when, "exit") == 0 || std::strcmp(a_when, "game data loaded") == 0)
        LogZlibCallers(a_when);
}

void OnPreLoadGame()
{
    s_atLoadStart = Lz4Hook::GetStats();
    QueryPerformanceCounter(&s_loadStart);
}

void OnPostLoadGame()
{
    if (!s_loadStart.QuadPart) return;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const double seconds = static_cast<double>(now.QuadPart - s_loadStart.QuadPart) / static_cast<double>(freq.QuadPart);
    s_loadStart.QuadPart = 0;
    if (seconds < 0.05) return;  // the empty pre/post pair the main menu sends before a real load
    logger::info("SAVE LOAD: {:.2f}s; during it {}", seconds, Describe(Minus(Lz4Hook::GetStats(), s_atLoadStart)));
}

void StartProgressLog()
{
    std::thread([] {
        Lz4Hook::Stats last;
        for (;;) {
            Sleep(10'000);
            const auto s = Lz4Hook::GetStats();
            if (s.streams == last.streams && s.bytesOut == last.bytesOut && s.bufErrors == last.bufErrors &&
                s.emptyCalls == last.emptyCalls && s.zlibFailures == last.zlibFailures &&
                s.zlibNoInput == last.zlibNoInput && s.zlibBytesOut == last.zlibBytesOut)
                continue;
            last = s;
            logger::info("SUMMARY (running): {}", Describe(s));
        }
    }).detach();
}
}  // namespace Decoder
