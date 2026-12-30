// FasterArchivesTool — Faster Archives' archive tool. Works without the game.
//
//   FasterArchivesTool --dialog  <Data folder>                 the first-start flow the plugin starts
//   FasterArchivesTool --plan    <Data folder>                 what would be repacked and the space needed
//   FasterArchivesTool --apply   <Data folder> --mode backup|replace|mo2|mo2-game-in-place|mo2-in-place|vortex-in-place --yes
//   FasterArchivesTool --restore <Data folder> [--yes]         put the backed-up originals back
//   FasterArchivesTool --verify  <archive.bsa | folder>        convert and check in memory, write nothing
//   FasterArchivesTool <archive.bsa | folder> --out <folder>   write repacked copies elsewhere
//
//   --mo2-mod <folder>  Mod Organizer 2: repack into that mod folder instead of in place
//                       (found automatically when the tool runs from inside MO2)
//   --threads N         worker threads (default: all cores)
//
// Started by the plugin (which closes the game first, see RepackStartup.cpp):
//   --wait-pid N        wait for the game process to exit before touching archives
//   --relaunch <exe>    start the game again afterwards (skse64_loader.exe / sksevr_loader.exe)
//   --ini <file>        remember the repack choice there ([Repack] iMode)
//   --gui               restore with the progress window instead of console output

#include "BsaFormat.h"
#include "LoadOrder.h"
#include "Mo2Env.h"
#include "RepackDialog.h"
#include "RepackEngine.h"
#include "RepackJob.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

#include "Settings.h"

namespace fs = std::filesystem;

namespace
{
constexpr const char* kToolVersion = "1.1.4";

std::string Utf8(const std::wstring& a_w)
{
    if (a_w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, a_w.data(), static_cast<int>(a_w.size()), nullptr, 0, nullptr, nullptr);
    std::string u(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, a_w.data(), static_cast<int>(a_w.size()), u.data(), n, nullptr, nullptr);
    return u;
}

std::wstring WideFromUtf8(const std::string& a_u)
{
    if (a_u.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, a_u.data(), static_cast<int>(a_u.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, a_u.data(), static_cast<int>(a_u.size()), w.data(), n);
    return w;
}

fs::path CleanDir(fs::path a_p)
{
    if (a_p.empty()) return {};
    a_p = a_p.lexically_normal().make_preferred();
    auto w = a_p.wstring();
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    return fs::path(w);
}

double Gb(std::uint64_t a_b) { return a_b / 1073741824.0; }

// The Data folder (and MO2 mod folder) of a --dialog, --apply or --restore run:
// what the run does goes to their run log, which the plugin copies into its
// own log on the next start. Also read by wmain's last-resort catch.
fs::path g_target, g_mo2;
HANDLE g_lock = nullptr;  // RepackJob::ToolMutexName of the target while this run may change archives

// False when another run of the tool already works on a_data's archives.
bool Lock(const fs::path& a_data)
{
    g_lock = CreateMutexW(nullptr, TRUE, RepackJob::ToolMutexName(a_data).c_str());
    if (g_lock && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_lock);
        g_lock = nullptr;
        return false;
    }
    return true;
}

void Unlock()
{
    if (!g_lock) return;
    ReleaseMutex(g_lock);
    CloseHandle(g_lock);
    g_lock = nullptr;
}

void Note(const std::string& a_text)
{
    if (!g_target.empty()) RepackJob::AppendRunLog(RepackJob::RunLogFor(g_target, g_mo2), a_text);
}

void WaitForProcessExit(DWORD a_pid)
{
    if (!a_pid) return;
    if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, a_pid)) {
        WaitForSingleObject(h, 60'000);
        CloseHandle(h);
    }
}

// The --mode name of a mode, and back.
const wchar_t* ModeName(RepackJob::Mode a_mode)
{
    switch (a_mode) {
    case RepackJob::Mode::kBackup: return L"backup";
    case RepackJob::Mode::kReplace: return L"replace";
    case RepackJob::Mode::kMo2Mod: return L"mo2";
    case RepackJob::Mode::kMo2GameInPlace: return L"mo2-game-in-place";
    case RepackJob::Mode::kMo2InPlace: return L"mo2-in-place";
    case RepackJob::Mode::kVortexInPlace: return L"vortex-in-place";
    case RepackJob::Mode::kMo2InPlaceBackup: return L"mo2-in-place-backup";
    case RepackJob::Mode::kVortexInPlaceBackup: return L"vortex-in-place-backup";
    case RepackJob::Mode::kMo2ModsBackup: return L"mo2-mods-backup";
    case RepackJob::Mode::kVortexModsBackup: return L"vortex-mods-backup";
    }
    return L"backup";
}

std::optional<RepackJob::Mode> ModeNamed(const std::wstring& a_name)
{
    for (const auto m : { RepackJob::Mode::kBackup, RepackJob::Mode::kReplace, RepackJob::Mode::kMo2Mod,
             RepackJob::Mode::kMo2GameInPlace, RepackJob::Mode::kMo2InPlace, RepackJob::Mode::kVortexInPlace,
             RepackJob::Mode::kMo2InPlaceBackup, RepackJob::Mode::kVortexInPlaceBackup, RepackJob::Mode::kMo2ModsBackup,
             RepackJob::Mode::kVortexModsBackup })
        if (a_name == ModeName(m)) return m;
    return std::nullopt;
}

// In FasterArchives.ini (a_ini, may be empty) and in remembered.ini beside the
// game, which a mod update does not replace.
void RememberMode(const fs::path& a_ini, const fs::path& a_data, RepackJob::Mode a_mode)
{
    const int value = static_cast<int>(a_mode) + 1;  // iMode: 1 backup ... 6 vortex-in-place, 7 to 10 with a backup folder
    Settings::Remember(a_ini, Settings::RememberedFor(a_data), L"Repack", L"iMode", std::to_wstring(value));
}

// The restarted game skips the offer once, so it can never loop back here.
void Relaunch(const fs::path& a_data, const fs::path& a_loader)
{
    Unlock();  // the game started now must not find the archives still in use
    if (a_loader.empty()) return;
    std::error_code ec;
    fs::create_directories(RepackJob::ToolDirFor(a_data), ec);
    { std::ofstream marker(RepackJob::SkipOfferMarker(a_data), std::ios::binary | std::ios::trunc); }
    std::wstring cmd = L"\"" + a_loader.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const auto dir = a_loader.parent_path().wstring();
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Note("started the game again: " + Utf8(a_loader.wstring()));
    } else {
        const DWORD error = GetLastError();
        Note(std::format("could not start the game again (Windows error {}): {}", error, Utf8(a_loader.wstring())));
        fs::remove(RepackJob::SkipOfferMarker(a_data), ec);
        MessageBoxW(nullptr, L"Faster Archives could not start the game again. Please start it yourself.",
            L"Faster Archives", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    }
}

int Usage()
{
    std::fprintf(stderr,
        "FasterArchivesTool %s\n"
        "  --dialog  <Data folder>                         first-start repack dialog\n"
        "  --plan    <Data folder>                         list what would be repacked\n"
        "  --apply   <Data folder> --mode backup|replace|mo2|mo2-game-in-place|mo2-in-place|vortex-in-place|\n"
        "            mo2-in-place-backup|vortex-in-place-backup|mo2-mods-backup|vortex-mods-backup --yes\n"
        "  --backup-dir <folder>                           keep the originals there (any drive)\n"
        "  --restore <Data folder> [--yes]                 put the backed-up originals back\n"
        "  --verify  <archive.bsa | folder>                convert and check in memory, write nothing\n"
        "  <archive.bsa | folder> --out <folder>           write repacked copies elsewhere\n"
        "  --mo2-mod <folder>                              MO2: repack into this mod folder\n"
        "  --mo2-modlist <file>                            MO2: the profile's modlist.txt\n"
        "  --threads N\n", kToolVersion);
    return 2;
}

// The copy beside the archives' backups (RepackJob::SetRestoreTool): it still
// works after Faster Archives is removed.
std::wstring RestoreCommand(const fs::path& a_data, const fs::path& a_mo2)
{
    const auto data = fs::path(a_data).make_preferred();
    // Under MO2 as Restore archives.cmd runs it: the originals kept for the archives replaced where they are.
    return L"\"" + RepackJob::RestoreToolFor(data).wstring() + L"\" --restore \"" + data.wstring() + L"\"" +
           (a_mo2.empty() ? std::wstring() : L" --gui --mo2-mod \"" + fs::path(a_mo2).make_preferred().wstring() + L"\"");
}

void PrintProgress(std::size_t a_i, std::size_t a_n, const std::string& a_name, std::uint64_t a_d, std::uint64_t a_t)
{
    std::printf("\r  [%zu/%zu] %s %3.0f%%   ", a_i + 1, a_n, a_name.c_str(), a_t ? 100.0 * a_d / a_t : 100.0);
    std::fflush(stdout);
}

void PrintReport(const RepackJob::Report& a_r, const char* a_verb)
{
    std::printf("\n%s %zu archive%s, %zu failed%s (%.2f GB -> %.2f GB)\n", a_verb, a_r.done, a_r.done == 1 ? "" : "s", a_r.failed,
        a_r.lowSpace ? ", stopped: the disk is almost full" : a_r.cancelled ? ", stopped early" : "",
        Gb(a_r.bytesBefore), Gb(a_r.bytesAfter));
    for (const auto& m : a_r.messages) std::printf("  %s\n", m.c_str());
}

fs::path g_ini;  // FasterArchives.ini (--ini): bRepackInsideMods
fs::path g_backupDir;  // --backup-dir: the backup folder, before the remembered sBackupFolder

// The plan for the archives the game loads (every archive outside a game install).
// Archives a mod holds stay inside it when PGLite or PGPatcher is found, or with
// bRepackInsideMods=1 (as the plugin decides).
RepackJob::Plan PlanFor(const fs::path& a_data, const fs::path& a_mo2)
{
    const auto sources = LoadOrder::Locate(a_data);
    std::optional<std::vector<std::wstring>> loaded, iniListed;
    if (sources) {
        iniListed = LoadOrder::IniArchives(*sources);
        loaded = LoadOrder::Archives(*sources);
    }
    const auto kept = Settings::RememberedFor(a_data);  // also when FasterArchives.ini was replaced by an update
    const bool setting = Settings::detail::ParseBool(Settings::Remembered(g_ini, kept, L"Repack", L"bRepackInsideMods"), false);
    const bool modArchives = Settings::detail::ParseBool(Settings::Remembered(g_ini, kept, L"Repack", L"bRepackModArchives"), true);
    const auto reason = RepackJob::InsideModsReason(a_data, setting);
    auto plan = RepackJob::BuildPlan(a_data, a_mo2, loaded ? &*loaded : nullptr, !reason.empty(), modArchives,
        iniListed ? &*iniListed : nullptr);
    plan.insideReason = reason;
    // The backup folder the player chose before (sBackupFolder), unless it cannot hold the backups now
    // (a drive that is not connected): then the default one, and the dialog shows which.
    const fs::path folder = !g_backupDir.empty() ? g_backupDir : fs::path(Settings::RememberedRaw(g_ini, kept, L"Repack", L"sBackupFolder"));
    if (!folder.empty()) {
        if (const auto why = RepackJob::BackupFolderProblem(plan, folder); why.empty())
            plan.backupDir = folder;
        else
            Note("backup folder " + Utf8(folder.wstring()) + " not used: " + Utf8(why));
    }
    return plan;
}

int Plan(const fs::path& a_data, const fs::path& a_mo2)
{
    const auto plan = PlanFor(a_data, a_mo2);
    std::printf("%s\n", Utf8(a_data.wstring()).c_str());
    if (!a_mo2.empty()) std::printf("MO2 mode: repacked copies go to %s\n", Utf8(plan.outputDir.wstring()).c_str());
    for (const auto& a : plan.awaitingEnable) std::printf("  ready   %s (enable the mod, last in the list)\n", a.c_str());
    for (const auto& c : plan.toRepack)
        std::printf("  repack  %-60s %8.2f GB -> ~%.2f GB\n", Utf8(c.path.filename().wstring()).c_str(),
            Gb(c.info.fileSize), Gb(c.info.EstimatedLz4Size()));
    for (const auto& u : plan.unreadable) std::printf("  skip    %s\n", u.c_str());
    for (const auto& h : plan.hardLinked) std::printf("  skip    %s (hard link shared with another folder)\n", h.c_str());
    for (const auto& c : plan.toVortexMod)
        std::printf("  vortex  %-60s %8.2f GB -> ~%.2f GB\n", Utf8(c.path.filename().wstring()).c_str(),
            Gb(c.info.fileSize), Gb(c.info.EstimatedLz4Size()));
    for (const auto& c : plan.toRepackInside)
        std::printf("  inside  %-60s %8.2f GB -> ~%.2f GB  (%s)\n", Utf8(c.realSource.filename().wstring()).c_str(),
            Gb(c.info.fileSize), Gb(c.info.EstimatedLz4Size()), Utf8(c.realSource.parent_path().wstring()).c_str());
    for (const auto& c : plan.toMoveInside)
        std::printf("  move    %-60s our copy into %s\n", Utf8(c.realSource.filename().wstring()).c_str(),
            Utf8(c.realSource.parent_path().wstring()).c_str());
    if (!plan.insideReason.empty())
        std::printf("archives a mod holds stay inside it: %s\n", Utf8(plan.insideReason).c_str());
    for (const auto& a : plan.awaitingVortex) std::printf("  ready   %s (enable and deploy the Vortex mod)\n", a.c_str());
    for (const auto& v : plan.vortexDeployed) std::printf("  skip    %s (moved into Data by Vortex)\n", v.c_str());
    for (const auto& r : plan.replaced) std::printf("  again   %s (repacked before, put back to an original since)\n", r.c_str());
    for (const auto& d : plan.declined) std::printf("  skip    %s (offer declined)\n", d.c_str());
    for (const auto& n : plan.notRepackable) std::printf("  skip    %s\n", n.c_str());
    std::printf("%zu to repack (%.2f GB -> ~%.2f GB), %zu already repacked, %zu with nothing to repack%s\n",
        plan.toRepack.size(), Gb(plan.sourceBytes), Gb(plan.estimatedBytes), plan.alreadyRepacked, plan.nothingToRepack,
        plan.loadOrderKnown ? "" : " (not a game folder: every archive counts)");
    if (!plan.toVortexMod.empty())
        std::printf("%zu deployed by Vortex (%.2f GB -> ~%.2f GB) go into the Vortex mod %s\n", plan.toVortexMod.size(),
            Gb(plan.vortexSourceBytes), Gb(plan.vortexEstimatedBytes), Utf8(plan.vortexModDir.wstring()).c_str());
    if (plan.notLoaded)
        std::printf("%zu archives are not in the load order and are left as they are\n", plan.notLoaded);
    return 0;
}

int Apply(const fs::path& a_data, RepackJob::Mode a_mode, const fs::path& a_mo2, unsigned a_threads)
{
    const auto plan = PlanFor(a_data, RepackJob::IsMo2(a_mode) ? a_mo2 : fs::path{});
    if (!plan.Count()) {
        std::printf("nothing to repack\n");
        return 0;
    }
    if (!plan.Fits(a_mode)) {
        const auto shortages = plan.FolderShortages(a_mode);
        if (!shortages.empty()) {
            for (const auto& [vol, more] : shortages)
                std::fprintf(stderr, "not enough free space on %s: need %.2f GB more\n", Utf8(vol).c_str(), Gb(more));
        } else {
            if (const auto need = plan.NeededBytes(a_mode); plan.freeBytes < need)
                std::fprintf(stderr, "not enough free space: need %.2f GB, free %.2f GB\n", Gb(need), Gb(plan.freeBytes));
            if (const auto need = plan.GameNeededBytes(a_mode); need && plan.gameFreeBytes < need)
                std::fprintf(stderr, "not enough free space on game drive: need %.2f GB, free %.2f GB\n", Gb(need),
                    Gb(plan.gameFreeBytes));
            if (const auto need = plan.vortexOtherDrive ? plan.VortexNeededBytes(a_mode) : 0;
                need && plan.vortexFreeBytes < need)
                std::fprintf(stderr, "not enough free space on Vortex drive: need %.2f GB, free %.2f GB\n", Gb(need),
                    Gb(plan.vortexFreeBytes));
        }
        return 1;
    }
    RepackJob::WriteRestoreInstructions(plan, a_mode, Utf8(RestoreCommand(a_data, plan.outputDir)));
    const auto r = RepackJob::Apply(plan, a_mode, a_threads, PrintProgress);
    PrintReport(r, "repacked");
    return (r.failed || r.lowSpace) ? 1 : 0;
}

std::vector<fs::path> ArchivesIn(const fs::path& a_input)
{
    std::vector<fs::path> archives;
    std::error_code ec;
    if (fs::is_directory(a_input, ec)) {
        for (const auto& e : fs::directory_iterator(a_input, ec)) {
            std::error_code typeEc;
            if (!e.is_regular_file(typeEc)) continue;
            auto ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (ext == L".bsa") archives.push_back(e.path());
        }
        std::sort(archives.begin(), archives.end());
    } else if (fs::is_regular_file(a_input, ec)) {
        archives.push_back(a_input);
    }
    return archives;
}

// Every large entry is decoded, re-encoded and decoded again through both the
// standard decoder and the plugin's parallel decoder; nothing is written.
int Verify(const fs::path& a_input, unsigned a_threads)
{
    const auto archives = ArchivesIn(a_input);
    if (archives.empty()) {
        std::fprintf(stderr, "no archives found\n");
        return 2;
    }
    int failed = 0, checked = 0;
    std::uint64_t in = 0, outBytes = 0;
    for (const auto& a : archives) {
        const auto name = Utf8(a.filename().wstring());
        std::string why;
        const auto info = Bsa::Inspect(a, &why);
        if (!info) {
            std::printf("  skip    %s: %s\n", name.c_str(), why.c_str());
            continue;
        }
        if (!info->NeedsRepack()) {
            std::printf("  skip    %s: %s\n", name.c_str(),
                info->codec == Bsa::Codec::kParallel ? "already decodes in parallel" : "nothing to repack");
            continue;
        }
        Repack::Stats st;
        const auto err = Repack::Convert(a, {}, a_threads,
            [&](std::uint64_t d, std::uint64_t t) { PrintProgress(0, 1, name, d, t); }, nullptr, &st);
        if (!err.empty()) {
            std::printf("\n  FAILED  %s: %s\n", name.c_str(), err.c_str());
            ++failed;
            continue;
        }
        ++checked;
        in += st.inFileBytes;
        outBytes += st.outFileBytes;
        std::printf("\n  ok      %s: %llu re-encoded, %llu kept%s; %.3f -> %.3f GB\n", name.c_str(),
            (unsigned long long)st.converted, (unsigned long long)(st.copied + st.kept),
            st.kept ? std::format(" ({} to stay under 2 GB)", st.kept).c_str() : "", Gb(st.inFileBytes),
            Gb(st.outFileBytes));
    }
    std::printf("verified %d archives, %d failed: %.3f GB -> %.3f GB after repacking\n", checked, failed, Gb(in), Gb(outBytes));
    return failed ? 1 : 0;
}

int CopyOut(const fs::path& a_input, const fs::path& a_out, unsigned a_threads)
{
    const auto archives = ArchivesIn(a_input);
    if (archives.empty()) {
        std::fprintf(stderr, "no archives found\n");
        return 2;
    }
    std::error_code ec;
    fs::create_directories(a_out, ec);
    const auto inParent = fs::absolute(archives.front(), ec).parent_path();
    if (!inParent.empty() && fs::equivalent(inParent, a_out, ec)) {
        std::fprintf(stderr, "refusing: --out is the input's own folder\n");
        return 2;
    }
    int failed = 0;
    for (const auto& a : archives) {
        const auto info = Bsa::Inspect(a);
        if (!info || !info->NeedsRepack()) {
            std::printf("  skip    %s (nothing to repack)\n", Utf8(a.filename().wstring()).c_str());
            continue;
        }
        Repack::Stats st;
        const auto dst = a_out / a.filename();
        const auto part = fs::path(dst.wstring() + L".lz4-part");  // never leave a truncated archive behind
        auto err = Repack::Convert(a, part, a_threads,
            [&](std::uint64_t d, std::uint64_t t) { PrintProgress(0, 1, Utf8(a.filename().wstring()), d, t); }, nullptr, &st);
        if (err.empty() && !MoveFileExW(part.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            err = "could not finalize " + Utf8(dst.filename().wstring());
            fs::remove(part, ec);
        }
        if (!err.empty()) {
            std::printf("\n  failed  %s: %s\n", Utf8(a.filename().wstring()).c_str(), err.c_str());
            ++failed;
            continue;
        }
        std::printf("\n  done    %s: %llu re-encoded, %llu kept; %.3f -> %.3f GB\n",
            Utf8(a.filename().wstring()).c_str(), (unsigned long long)st.converted, (unsigned long long)st.copied,
            Gb(st.inFileBytes), Gb(st.outFileBytes));
    }
    return failed ? 1 : 0;
}
}  // namespace

int Run(int argc, wchar_t** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    if (const auto self = Settings::detail::ModulePath(nullptr); !self.empty())
        RepackJob::SetRestoreTool(self);  // copied beside the backups with "Restore archives.cmd"
    std::wstring command;
    fs::path target, out, mo2, relaunch, ini, modList, mo2Overwrite;
    DWORD waitPid = 0;
    bool gui = false;
    RepackJob::Mode mode = RepackJob::Mode::kBackup;
    bool modeGiven = false, yes = false;
    unsigned threads = (std::max)(1u, std::thread::hardware_concurrency());
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if ((a == L"--dialog" || a == L"--plan" || a == L"--apply" || a == L"--restore" || a == L"--verify") &&
            i + 1 < argc) {
            command = a;
            target = argv[++i];
        } else if (a == L"--mode" && i + 1 < argc) {
            const std::wstring m = argv[++i];
            const auto named = ModeNamed(m);
            if (!named) return Usage();
            mode = *named;
            modeGiven = true;
        } else if (a == L"--out" && i + 1 < argc) {
            out = argv[++i];
        } else if (a == L"--mo2-mod" && i + 1 < argc) {
            mo2 = CleanDir(argv[++i]);
        } else if (a == L"--mo2-modlist" && i + 1 < argc) {
            modList = argv[++i];
        } else if (a == L"--mo2-overwrite" && i + 1 < argc) {
            mo2Overwrite = CleanDir(argv[++i]);
        } else if (a == L"--wait-pid" && i + 1 < argc) {
            waitPid = static_cast<DWORD>(_wtoi(argv[++i]));
        } else if (a == L"--relaunch" && i + 1 < argc) {
            relaunch = argv[++i];
        } else if (a == L"--backup-dir" && i + 1 < argc) {
            g_backupDir = argv[++i];
        } else if (a == L"--ini" && i + 1 < argc) {
            ini = argv[++i];
            g_ini = ini;
        } else if (a == L"--gui") {
            gui = true;
        } else if (a == L"--threads" && i + 1 < argc) {
            threads = static_cast<unsigned>((std::max)(1, _wtoi(argv[++i])));
        } else if (a == L"--yes") {
            yes = true;
        } else if (target.empty() && a.rfind(L"--", 0) != 0) {
            target = a;
        } else {
            return Usage();
        }
    }
    if (target.empty()) return Usage();
    // Taken before waiting for the game: a game started again meanwhile finds
    // the lock and leaves the archives alone.
    const bool changes = command == L"--dialog" || command == L"--apply" || command == L"--restore";
    if (changes && !Lock(target)) {
        std::fprintf(stderr, "another run of FasterArchivesTool is already working on %s\n", Utf8(target.wstring()).c_str());
        if (waitPid || gui || command == L"--dialog")
            MessageBoxW(nullptr, L"Faster Archives is already repacking or restoring this game's archives in another "
                                 L"window. Let that one finish first.",
                L"Faster Archives", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        return 1;
    }
    WaitForProcessExit(waitPid);  // the game must be gone before archives change
    if (waitPid) {
        RepackDialog::SetClosingNote(!relaunch.empty() ? L"Press OK to start the game."
                                     : !mo2.empty()     ? L"Then start the game again from Mod Organizer."
                                                        : L"Start the game again when you are ready.");
        // The game closed for the offer: say so, or Cancel looks like a crash.
        RepackDialog::SetCancelNote(!relaunch.empty()
                ? L"Cancel leaves them as they are for now and starts the game; Faster Archives asks again next time."
            : !mo2.empty()
                ? L"Cancel leaves them as they are for now. The game has closed for this choice: start it again from "
                  L"Mod Organizer, and Faster Archives asks again."
                : L"Cancel leaves them as they are for now. The game has closed for this choice: start it again when "
                  L"you are ready, and Faster Archives asks again.");
    }
    if (command == L"--verify") return Verify(target, threads);
    bool detectedMo2 = false;
    if (mo2.empty() && Mo2Env::Active()) {  // started from MO2: never touch the virtual Data folder
        if (const auto env = Mo2Env::Detect(target)) {
            mo2 = CleanDir(env->modsDir / Mo2Env::kModName);
            detectedMo2 = true;
        } else {
            std::fprintf(stderr, "running inside Mod Organizer but its mods folder was not found; pass --mo2-mod\n");
            return 2;
        }
    }
    if (!mo2.empty() && modeGiven && !RepackJob::IsMo2(mode)) {
        std::fprintf(stderr, "--mo2-mod: only the Mod Organizer modes apply (mo2, mo2-game-in-place, mo2-in-place, "
                             "mo2-in-place-backup, mo2-mods-backup)\n");
        return 2;
    }
    if (!mo2.empty() && !RepackJob::IsMo2(mode)) mode = RepackJob::Mode::kMo2Mod;
    // Under MO2's virtual file system a mod's file reports its Data path: its real
    // place is found by file ID among the files of this mods folder.
    // Skip when Mo2Env::Detect() already populated g_index, g_overwrite and g_enabled.
    if (!mo2.empty() && Mo2Env::Active() && !detectedMo2) {
        Mo2Env::UseModsDir(mo2.parent_path(), mo2Overwrite);
        if (!modList.empty()) Mo2Env::UseModList(modList, target);  // which mods are enabled, as the plugin read it
    }
    if (RepackJob::IsMo2(mode) && mo2.empty()) {
        std::fprintf(stderr, "the Mod Organizer modes need --mo2-mod <mod folder>\n");
        return 2;
    }
    // Under MO2 the Faster Archives folder sits beside the mods folder, as the plugin decided (Root Builder).
    if (!mo2.empty()) Settings::UseToolFolder(mo2.parent_path().parent_path() / L"Faster Archives");
    if (command == L"--dialog" || command == L"--apply" || command == L"--restore") {
        g_target = target;
        g_mo2 = mo2;
        Note(std::format("{}FasterArchivesTool {} {}{}", RepackJob::kRunStart, kToolVersion, Utf8(command.substr(2)),
            waitPid ? ", started by the game" : ""));
    }

    if (command == L"--plan") return Plan(target, mo2);
    if (command == L"--dialog") {
        const auto plan = PlanFor(target, mo2);
        if (!plan.Count() && (!plan.awaitingEnable.empty() || !plan.inOverwrite.empty() || !plan.awaitingVortex.empty())) {
            Note("nothing to repack; reminded that the repacked copies wait in the mod manager");
            RepackDialog::ShowMo2EnableReminder(plan);
            RepackDialog::ShowVortexEnableReminder(plan);
            Relaunch(target, relaunch);
            return 0;
        }
        if (!plan.Count()) {
            std::printf("nothing to repack in %s\n", Utf8(target.wstring()).c_str());
            Note("nothing to repack");
            Relaunch(target, relaunch);
            return 0;
        }
        Note(std::format("offered {} archives ({} in place or into the MO2 mod, {} into the Vortex mod), {:.1f} GB",
            plan.Count(), plan.toRepack.size(), plan.toVortexMod.size(), Gb(plan.TotalSourceBytes())));
        const auto r = RepackDialog::RunFirstStart(plan, threads, RestoreCommand(target, mo2),
            modeGiven ? std::optional<RepackJob::Mode>(mode) : std::nullopt);  // --mode: the short confirmation
        if (r.action == RepackDialog::Action::kRepacked) {
            if (!r.modArchives) {  // remembered only when actually repacking, never on Cancel/Decline
                Settings::Remember(g_ini, Settings::RememberedFor(target), L"Repack", L"bRepackModArchives", L"0");
                Note(std::format("only the game's own archives: {} archives of your mods are left as they are, now and later "
                                 "(bRepackModArchives=0)", plan.ModArchiveCount()));
            }
            PrintReport(r.report, "repacked");
            if (r.report.done && (RepackJob::IsMo2(r.mode) || !plan.toRepack.empty() || r.mode == RepackJob::Mode::kBackup ||
                                     r.mode == RepackJob::Mode::kVortexInPlace || r.mode == RepackJob::Mode::kVortexInPlaceBackup ||
                                     r.mode == RepackJob::Mode::kVortexModsBackup))
                RememberMode(ini, target, r.mode);  // under Vortex, backup mode is the separate mod: a choice too
            if (r.report.done && plan.UsesBackupFolder(r.mode)) {  // later repacks and the dialog use it too
                RepackJob::Plan used = plan;
                used.backupDir = r.backupDir;
                Settings::Remember(ini, Settings::RememberedFor(target), L"Repack", L"sBackupFolder",
                    used.CustomBackup() ? r.backupDir.wstring() : std::wstring());
            }
            const auto how = "mode " + Utf8(ModeName(r.mode)) + (r.modArchives ? "" : ", only the game's own archives");
            Note(std::format("finished ({}{}): {} repacked, {} failed, {} skipped{}{}{}", how,
                plan.InsideCount() && (!plan.toRepack.empty() || !plan.toVortexMod.empty())
                    ? std::format("; {} inside their mods", plan.InsideCount())
                    : std::string(),
                r.report.done, r.report.failed, r.report.skipped,
                r.report.updatedInPlace ? std::format("; {} written into files Vortex deploys", r.report.updatedInPlace)
                                        : std::string(),
                r.report.cancelled ? "; stopped by the player" : "",
                r.report.lowSpace ? "; stopped, the disk is almost full" : ""));
        } else if (r.declined) {
            std::printf("not repacked: declined, not offered again until they change\n");
            const auto updated = RepackJob::RememberDeclined(plan);
            Note(std::format("the offer was declined; these {} archives are left as they are and not offered again until "
                             "they change ({}){}",
                plan.Count(), Utf8(RepackJob::NotRepackedListFor(target).wstring()),
                updated ? std::format("; {} older repacked copies made way for the updated originals", updated)
                        : std::string()));
        } else {
            std::printf("not repacked: cancelled, offered again next start\n");
            Note("the offer was cancelled; nothing changed, offered again next start");
        }
        // Never restart the game onto a full disk, or before Vortex deploys the new copies: the running game
        // keeps the archives open, so the deploy could fail. The result page says what to do.
        if (!r.report.lowSpace && !r.report.vortexDone)
            Relaunch(target, relaunch);
        else if (!relaunch.empty())
            Note(r.report.lowSpace ? "the game is not started again: the disk is almost full"
                                   : "the game is not started again: Vortex must deploy the new mod first");
        return 0;
    }
    if (command == L"--apply") {
        if (!modeGiven || !yes) {
            std::fprintf(stderr, "--apply needs --mode backup|replace and --yes (or use --dialog)\n");
            return 2;
        }
        return Apply(target, mode, mo2, threads);
    }
    if (command == L"--restore") {
        if (!yes) {  // "Restore archives.cmd", or by hand
            const auto msg = mo2.empty()
                ? L"Put the original archives back into\n" + target.wstring() + L"?\n\nClose the game first."
                : gui ? std::wstring(L"Put the original archives back inside your mods?\n\nClose the game and Mod "
                                     L"Organizer first. Copies in the mod \"") +
                            Mo2Env::kModName + L"\" are undone in Mod Organizer: disable or delete that mod."
                      : L"Remove Faster Archives' repacked archives from\n" + mo2.wstring() + L"?";
            if (MessageBoxW(nullptr, msg.c_str(), L"Faster Archives", MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
                return 1;
        }
        if (!mo2.empty() && gui) {  // started by the game: the originals of archives repacked inside the mods
            const auto r = RepackDialog::RunRestore(target, true);
            Note(std::format("restore inside the mods finished: {} put back, {} failed{}", r.done, r.failed,
                r.cancelled ? "; stopped by the player" : ""));
            return r.failed ? 1 : 0;
        }
        if (!mo2.empty()) {
            auto r = RepackJob::RestoreMo2(mo2);
            auto inside = RepackJob::RestoreInside(target, PrintProgress);
            r.done += inside.done;
            r.failed += inside.failed;
            for (auto& m : inside.messages) r.messages.push_back(std::move(m));
            PrintReport(r, "removed or put back");
            return r.failed ? 1 : 0;
        }
        if (gui) {
            const auto r = RepackDialog::RunRestore(target);
            Note(std::format("restore finished: {} put back, {} failed{}", r.done, r.failed,
                r.cancelled ? "; stopped by the player" : ""));
            Relaunch(target, relaunch);
            return r.failed ? 1 : 0;
        }
        const auto r = RepackJob::Restore(target, PrintProgress);
        PrintReport(r, "restored");
        return r.failed ? 1 : 0;
    }
    if (!out.empty()) return CopyOut(target, out, threads);
    return Usage();
}

// Never ends with an unhandled exception: started by the game, which has closed,
// the user must at least learn that it stopped.
int wmain(int argc, wchar_t** argv)
{
    std::string why = "unknown error";
    try {
        return Run(argc, argv);
    } catch (const std::exception& e) {
        why = e.what();
    } catch (...) {
    }
    std::fprintf(stderr, "FasterArchivesTool stopped: %s\n", why.c_str());
    try {
        Note("stopped by an unexpected error: " + why);
    } catch (...) {
    }
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--dialog" || std::wstring(argv[i]) == L"--gui") {
            const auto text = L"Faster Archives stopped because of an unexpected error:\n" + WideFromUtf8(why) +
                              L"\n\nStart the game again. An archive left half-done is finished or put back on the next start.";
            MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_OK | MB_ICONERROR | MB_TOPMOST);
            break;
        }
    }
    return 3;
}
