// FasterArchivesTool — Faster Archives' archive tool. Works without the game.
//
//   FasterArchivesTool --dialog  <Data folder>                 the first-start flow the plugin starts
//   FasterArchivesTool --plan    <Data folder>                 what would be repacked and the space needed
//   FasterArchivesTool --apply   <Data folder> --mode backup|replace|... --yes [--backup-dir <folder>]
//   FasterArchivesTool --restore <Data folder> [--yes]         put every repacked archive back into zlib form
//   FasterArchivesTool --verify  <archive.ba2 | folder>        convert and check in memory, write nothing
//   FasterArchivesTool <archive.ba2 | folder> --out <folder>   write repacked copies elsewhere
//
//   --mo2-mod <folder>  Mod Organizer 2: repack into that mod folder instead of in place
//                       (found automatically when the tool runs from inside MO2)
//   --mo2-modlist <file>  the profile's modlist.txt: which mods are enabled
//   --threads N         worker threads (default: all cores)
//   --backup-dir <folder>  keep the originals there (any drive), instead of the
//                       remembered sBackupFolder or <game>\Faster Archives\Backup
//
// Started by the plugin (which closes the game first, see RepackStartup.cpp):
//   --wait-pid N        wait for the game process to exit before touching archives
//   --relaunch <exe>    start the game again afterwards (f4se_loader.exe / f4sevr_loader.exe)
//   --ini <file>        remember the repack choices there ([Repack] iMode, bRepackModArchives, sBackupFolder);
//                       they are always also kept in <game>\Faster Archives\remembered.ini
//   --gui               restore with the progress window instead of console output

#include "Ba2Format.h"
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
constexpr const char* kToolVersion = FA_VERSION;

std::string Utf8(const std::wstring& a_w)
{
    if (a_w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, a_w.data(), static_cast<int>(a_w.size()), nullptr, 0, nullptr, nullptr);
    std::string u(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, a_w.data(), static_cast<int>(a_w.size()), u.data(), n, nullptr, nullptr);
    return u;
}

double Gb(std::uint64_t a_b) { return a_b / 1073741824.0; }

// The Data folder (and MO2 mod folder) of a --dialog, --apply or --restore run:
// what the run does goes to their run log, which the plugin copies into its
// own log on the next start. Also read by wmain's last-resort catch.
fs::path g_target, g_mo2;
HANDLE g_lock = nullptr;  // RepackJob::ToolMutexName of g_target while this run may change archives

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
    case RepackJob::Mode::kMo2GameInPlace: return L"mo2-game-inplace";
    case RepackJob::Mode::kMo2InPlace: return L"mo2-inplace";
    case RepackJob::Mode::kVortexInPlace: return L"vortex-inplace";
    case RepackJob::Mode::kMo2InPlaceBackup: return L"mo2-inplace-backup";
    case RepackJob::Mode::kVortexInPlaceBackup: return L"vortex-inplace-backup";
    case RepackJob::Mode::kMo2ModsBackup: return L"mo2-mods-backup";
    case RepackJob::Mode::kVortexModsBackup: return L"vortex-mods-backup";
    case RepackJob::Mode::kVortexCopies: return L"vortex-copies";
    case RepackJob::Mode::kZipCopies: return L"zip";
    }
    return L"backup";
}

std::optional<RepackJob::Mode> ModeNamed(const std::wstring& a_name)
{
    for (const auto m : { RepackJob::Mode::kBackup, RepackJob::Mode::kReplace, RepackJob::Mode::kMo2Mod,
             RepackJob::Mode::kMo2GameInPlace, RepackJob::Mode::kMo2InPlace, RepackJob::Mode::kVortexInPlace,
             RepackJob::Mode::kMo2InPlaceBackup, RepackJob::Mode::kVortexInPlaceBackup, RepackJob::Mode::kMo2ModsBackup,
             RepackJob::Mode::kVortexModsBackup, RepackJob::Mode::kVortexCopies, RepackJob::Mode::kZipCopies })
        if (a_name == ModeName(m)) return m;
    return std::nullopt;
}

// In FasterArchives.ini (a_ini, may be empty) and in remembered.ini in the
// Faster Archives folder, which a mod update does not replace.
void RememberMode(const fs::path& a_ini, const fs::path& a_data, RepackJob::Mode a_mode)
{
    const int value = static_cast<int>(a_mode) + 1;  // iMode: 1 backup ... 6 vortex-inplace, 7 to 10 with a backup folder, 11 vortex-copies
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
        "  --apply   <Data folder> --mode backup|replace|vortex-inplace|vortex-inplace-backup|mo2|mo2-game-inplace|\n"
        "            mo2-inplace|mo2-inplace-backup|mo2-mods-backup|vortex-mods-backup|vortex-copies|zip --yes\n"
        "  --backup-dir <folder>                           keep the originals there (any drive)\n"
        "  --restore <Data folder> [--yes]                 put every repacked archive back into zlib form\n"
        "  --verify  <archive.ba2 | folder>                convert and check in memory, write nothing\n"
        "  <archive.ba2 | folder> --out <folder>           write repacked copies elsewhere\n"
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
    // Under MO2 as Restore archives.cmd runs it: the Faster Archives folder is found from the mod folder.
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

fs::path g_ini;        // FasterArchives.ini (--ini)
fs::path g_backupDir;  // --backup-dir: the backup folder, before the remembered sBackupFolder

// The plan for the archives the game loads (every archive outside a game install).
// a_modArchives: also the archives of the player's mods (FasterArchives.ini bRepackModArchives).
RepackJob::Plan PlanFor(const fs::path& a_data, const fs::path& a_mo2, bool a_modArchives = true)
{
    const auto loaded = LoadOrder::ForDataDir(a_data);
    auto plan = RepackJob::BuildPlan(a_data, a_mo2, loaded ? &*loaded : nullptr, a_modArchives);
    // The backup folder the player chose before (sBackupFolder), unless it cannot hold the backups now
    // (a drive that is not connected): then the default one, and the dialog shows which.
    const fs::path folder = !g_backupDir.empty()
        ? g_backupDir
        : fs::path(Settings::Remembered(g_ini, Settings::RememberedFor(a_data), L"Repack", L"sBackupFolder", true));
    if (!folder.empty()) {
        if (const auto why = RepackJob::BackupFolderProblem(plan, folder); why.empty())
            plan.backupDir = fs::path(folder).make_preferred();
        else
            Note("backup folder " + Utf8(folder.wstring()) + " not used: " + Utf8(why));
    }
    // Another mod manager: the folder for the zip the player chose before (sZipFolder).
    if (const fs::path zip = Settings::Remembered(g_ini, Settings::RememberedFor(a_data), L"Repack", L"sZipFolder", true);
        !zip.empty() && !plan.otherManager.empty()) {
        if (const auto why = RepackJob::BackupFolderProblem(plan, zip); why.empty())
            plan.zipDir = fs::path(zip).make_preferred();
        else
            Note("zip folder " + Utf8(zip.wstring()) + " not used: " + Utf8(why));
    }
    return plan;
}

bool ModArchivesWanted(const fs::path& a_ini, const fs::path& a_data)
{
    const auto v = Settings::Remembered(a_ini, Settings::RememberedFor(a_data), L"Repack", L"bRepackModArchives");
    return !(v == L"0" || v == L"false" || v == L"no" || v == L"off");
}

int Plan(const fs::path& a_data, const fs::path& a_mo2)
{
    const auto plan = PlanFor(a_data, a_mo2);
    std::printf("%s\n", Utf8(a_data.wstring()).c_str());
    if (!a_mo2.empty()) std::printf("MO2 mode: repacked copies go to %s\n", Utf8(plan.outputDir.wstring()).c_str());
    for (const auto& a : plan.awaitingEnable) std::printf("  ready   %s (enable the mod, last in the list)\n", a.c_str());
    for (const auto& a : plan.inOverwrite) std::printf("  ready   %s (in Overwrite, which outranks every mod: use Create Mod on it)\n", a.c_str());
    for (const auto& a : plan.orphanedCopies) std::printf("  remove  %s (the mod it came from was deleted)\n", a.c_str());
    for (const auto& a : plan.disabledCopies) std::printf("  remove  %s (the mod it came from is disabled)\n", a.c_str());
    for (const auto& c : plan.toRepack)
        std::printf("  repack  %-60s %8.2f GB -> ~%.2f GB\n", Utf8(c.path.filename().wstring()).c_str(),
            Gb(c.info.fileSize), Gb(c.info.EstimatedLz4Size()));
    for (const auto& u : plan.unreadable) std::printf("  skip    %s\n", u.c_str());
    for (const auto& h : plan.hardLinked) std::printf("  skip    %s (hard link shared with another folder)\n", h.c_str());
    for (const auto& c : plan.toVortexMod)
        std::printf("  vortex  %-60s %8.2f GB -> ~%.2f GB\n", Utf8(c.path.filename().wstring()).c_str(),
            Gb(c.info.fileSize), Gb(c.info.EstimatedLz4Size()));
    for (const auto& a : plan.awaitingVortex) std::printf("  ready   %s (enable and deploy the Vortex mod)\n", a.c_str());
    for (const auto& v : plan.vortexDeployed) std::printf("  skip    %s (moved into Data by Vortex)\n", v.c_str());
    for (const auto& c : plan.toCopy)
        std::printf("  zip     %-60s %8.2f GB -> ~%.2f GB (deployed by %s)\n", Utf8(c.path.filename().wstring()).c_str(),
            Gb(c.info.fileSize), Gb(c.info.EstimatedLz4Size()), Utf8(plan.otherManager).c_str());
    for (const auto& a : plan.awaitingInstall) std::printf("  ready   %s (in a zip not installed yet)\n", a.c_str());
    for (const auto& r : plan.replaced) std::printf("  again   %s (repacked before, put back to an original since)\n", r.c_str());
    for (const auto& d : plan.declined) std::printf("  skip    %s (offer declined)\n", d.c_str());
    for (const auto& n : plan.notRepackable) std::printf("  skip    %s\n", n.c_str());
    for (const auto& v : plan.modsLeftOut) std::printf("  skip    %s (from a mod, bRepackModArchives=0)\n", v.c_str());
    std::printf("%zu to repack (%.2f GB -> ~%.2f GB), %zu already repacked, %zu with nothing to repack%s\n",
        plan.toRepack.size(), Gb(plan.sourceBytes), Gb(plan.estimatedBytes), plan.alreadyRepacked, plan.nothingToRepack,
        plan.loadOrderKnown ? "" : " (not a game folder: every archive counts)");
    if (!plan.toVortexMod.empty())
        std::printf("%zu deployed by Vortex (%.2f GB -> ~%.2f GB) go into the Vortex mod %s\n", plan.toVortexMod.size(),
            Gb(plan.vortexSourceBytes), Gb(plan.vortexEstimatedBytes), Utf8(plan.vortexModDir.wstring()).c_str());
    std::printf("backup folder: %s%s\n", Utf8(plan.backupDir.wstring()).c_str(), plan.CustomBackup() ? " (chosen)" : "");
    if (plan.notLoaded)
        std::printf("%zu archives are not in the load order and are left as they are\n", plan.notLoaded);
    return 0;
}

int Apply(const fs::path& a_data, RepackJob::Mode a_mode, const fs::path& a_mo2, unsigned a_threads)
{
    auto plan = PlanFor(a_data, RepackJob::IsMo2(a_mode) ? a_mo2 : fs::path{});
    if (a_mode == RepackJob::Mode::kZipCopies) plan = plan.ForZip();
    if (!plan.Count()) {
        std::printf("nothing to repack\n");
        return 0;
    }
    if (!plan.Fits(a_mode)) {
        if (const auto shortages = plan.FolderShortages(a_mode); !shortages.empty()) {
            for (const auto& [volume, more] : shortages)
                std::fprintf(stderr, "not enough free space on %s: %.2f GB more needed\n", Utf8(volume).c_str(), Gb(more));
            return 1;
        }
        std::fprintf(stderr, "not enough free space: need %.2f GB, free %.2f GB\n",
            Gb(plan.NeededBytes(a_mode)), Gb(plan.freeBytes));
        if (plan.GameNeededBytes(a_mode))
            std::fprintf(stderr, "on the game's drive: need %.2f GB, free %.2f GB\n", Gb(plan.GameNeededBytes(a_mode)),
                Gb(plan.gameFreeBytes));
        return 1;
    }
    RepackJob::WriteRestoreInstructions(plan, a_mode, Utf8(RestoreCommand(a_data, plan.outputDir)));
    const auto r = RepackJob::Apply(plan, a_mode, a_threads, PrintProgress);
    PrintReport(r, "repacked");
    return r.failed ? 1 : 0;
}

std::vector<fs::path> ArchivesIn(const fs::path& a_input)
{
    std::vector<fs::path> archives;
    std::error_code ec;
    if (fs::is_directory(a_input, ec)) {
        for (const auto& e : fs::directory_iterator(a_input, ec)) {
            auto ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (e.is_regular_file() && (ext == L".ba2" || ext == L".csg")) archives.push_back(e.path());
        }
        std::sort(archives.begin(), archives.end());
    } else if (fs::is_regular_file(a_input, ec)) {
        archives.push_back(a_input);
    }
    return archives;
}

// Every compressed entry is decoded, re-encoded and decoded again through the
// plugin's own decoder, the way the game's reader feeds it; nothing is written.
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
        const auto info = Ba2::Inspect(a, &why);
        if (!info) {
            std::printf("  skip    %s: %s\n", name.c_str(), why.c_str());
            continue;
        }
        if (!info->NeedsRepack()) {
            std::printf("  skip    %s: %s\n", name.c_str(), info->IsRepacked() ? "already repacked" : "nothing to repack");
            continue;
        }
        Repack::Stats st;
        const auto err = Repack::Convert(a, {}, Repack::Target::kLz4, a_threads,
            [&](std::uint64_t d, std::uint64_t t) { PrintProgress(0, 1, name, d, t); }, nullptr, &st);
        if (!err.empty()) {
            std::printf("\n  FAILED  %s: %s\n", name.c_str(), err.c_str());
            ++failed;
            continue;
        }
        ++checked;
        in += st.inFileBytes;
        outBytes += st.outFileBytes;
        std::printf("\n  ok      %s: %llu re-encoded, %llu kept; %.3f -> %.3f GB\n", name.c_str(),
            (unsigned long long)st.converted, (unsigned long long)st.copied, Gb(st.inFileBytes), Gb(st.outFileBytes));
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
    if (fs::equivalent(archives.front().parent_path(), a_out, ec)) {
        std::fprintf(stderr, "refusing: --out is the input's own folder\n");
        return 2;
    }
    int failed = 0;
    for (const auto& a : archives) {
        const auto info = Ba2::Inspect(a);
        if (!info || !info->NeedsRepack()) {
            std::printf("  skip    %s (nothing to repack)\n", Utf8(a.filename().wstring()).c_str());
            continue;
        }
        Repack::Stats st;
        const auto dst = a_out / a.filename();
        const auto part = fs::path(dst.wstring() + L".lz4-part");  // never leave a truncated archive behind
        auto err = Repack::Convert(a, part, Repack::Target::kLz4, a_threads,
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
    {
        wchar_t self[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, self, MAX_PATH))
            RepackJob::SetRestoreTool(self);  // copied beside the backups with "Restore archives.cmd"
    }
    std::wstring command;
    fs::path target, out, mo2, modList, relaunch, ini;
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
            const auto named = ModeNamed(argv[++i]);
            if (!named) return Usage();
            mode = *named;
            modeGiven = true;
        } else if (a == L"--out" && i + 1 < argc) {
            out = argv[++i];
        } else if (a == L"--mo2-mod" && i + 1 < argc) {
            mo2 = argv[++i];
        } else if (a == L"--mo2-modlist" && i + 1 < argc) {
            modList = argv[++i];
        } else if (a == L"--wait-pid" && i + 1 < argc) {
            waitPid = static_cast<DWORD>(_wtoi(argv[++i]));
        } else if (a == L"--relaunch" && i + 1 < argc) {
            relaunch = argv[++i];
        } else if (a == L"--ini" && i + 1 < argc) {
            ini = argv[++i];
            g_ini = ini;
        } else if (a == L"--backup-dir" && i + 1 < argc) {
            g_backupDir = argv[++i];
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
                                 L"window. Let that one finish; it starts the game again when it is done.",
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
    if (mo2.empty() && Mo2Env::Active()) {  // started from MO2: never touch the virtual Data folder
        if (const auto env = Mo2Env::Detect(target)) {
            mo2 = env->modsDir / Mo2Env::kModName;
            if (modList.empty()) modList = env->modListFile;
        } else {
            std::fprintf(stderr, "running inside Mod Organizer but its mods folder was not found; pass --mo2-mod\n");
            return 2;
        }
    }
    if (!mo2.empty() && modeGiven && !RepackJob::IsMo2(mode)) {
        std::fprintf(stderr, "under Mod Organizer use --mode mo2, mo2-game-inplace, mo2-inplace, mo2-inplace-backup or mo2-mods-backup\n");
        return 2;
    }
    if (!mo2.empty() && !RepackJob::IsMo2(mode)) mode = RepackJob::Mode::kMo2Mod;
    // Under MO2's virtual file system a mod's file reports its Data path: its real
    // place is found by file ID among the files of this mods folder.
    if (!mo2.empty() && Mo2Env::Active()) {
        Mo2Env::UseModsDir(mo2.parent_path());
        if (!modList.empty()) Mo2Env::UseModList(modList, target);
    }
    if (RepackJob::IsMo2(mode) && mo2.empty()) {
        std::fprintf(stderr, "the Mod Organizer modes need --mo2-mod <mod folder>\n");
        return 2;
    }
    // Under MO2 the Faster Archives folder sits beside the mods folder, as the plugin uses it.
    if (!mo2.empty()) Settings::UseToolFolder(mo2.parent_path().parent_path() / L"Faster Archives");
    if (changes) {
        g_target = target;
        g_mo2 = mo2;
        Note(std::format("{}FasterArchivesTool {} {}{}", RepackJob::kRunStart, kToolVersion, Utf8(command.substr(2)),
            waitPid ? ", started by the game" : ""));
    }

    if (command == L"--plan") return Plan(target, mo2);
    if (command == L"--dialog") {
        const auto plan = PlanFor(target, mo2, ModArchivesWanted(ini, target));
        for (const auto& note : RepackJob::RemoveLeftoverCopies(plan)) std::printf("%s\n", note.c_str());
        if (!plan.OfferCount() && (!plan.awaitingEnable.empty() || !plan.inOverwrite.empty() || !plan.awaitingVortex.empty() ||
                                      !plan.awaitingInstall.empty())) {
            Note("nothing to repack; reminded that the repacked copies wait in the mod manager");
            for (const auto& a : plan.awaitingEnable) Note("waiting for the MO2 mod: " + a);
            for (const auto& a : plan.inOverwrite) Note("kept back by MO2's Overwrite: " + a);
            RepackDialog::ShowMo2EnableReminder(plan);
            RepackDialog::ShowVortexEnableReminder(plan);
            RepackDialog::ShowZipInstallReminder(plan);
            Relaunch(target, relaunch);
            return 0;
        }
        if (!plan.OfferCount()) {
            std::printf("nothing to repack in %s\n", Utf8(target.wstring()).c_str());
            Note("nothing to repack");
            Relaunch(target, relaunch);
            return 0;
        }
        Note(std::format("offered {} archives ({} in place or into the MO2 mod, {} into the Vortex mod), {:.1f} GB",
            plan.Count(), plan.toRepack.size(), plan.toVortexMod.size(), Gb(plan.TotalSourceBytes())));
        if (!plan.toCopy.empty())
            Note(std::format("{} archives deployed by {} are offered only as copies in a zip", plan.toCopy.size(),
                Utf8(plan.otherManager)));
        const auto r = RepackDialog::RunFirstStart(plan, threads, RestoreCommand(target, mo2),
            modeGiven ? std::optional<RepackJob::Mode>(mode) : std::nullopt);  // --mode: the short confirmation
        if (r.action == RepackDialog::Action::kRepacked) {
            PrintReport(r.report, "repacked");
            if (r.report.done && (RepackJob::IsMo2(r.mode) || !plan.toRepack.empty() || RepackJob::VortexInPlace(r.mode) ||
                                     r.mode == RepackJob::Mode::kVortexCopies || r.mode == RepackJob::Mode::kZipCopies))
                RememberMode(ini, target, r.mode);  // Vortex only: there was no choice to remember
            if (r.report.done && plan.UsesBackupFolder(r.mode)) {  // later repacks and the dialog use it too
                RepackJob::Plan used = plan;
                used.backupDir = r.backupDir;
                Settings::Remember(ini, Settings::RememberedFor(target), L"Repack", L"sBackupFolder",
                    used.CustomBackup() ? r.backupDir.wstring() : std::wstring());
            }
            if (r.report.done && r.mode == RepackJob::Mode::kZipCopies)  // later zips go there too
                Settings::Remember(ini, Settings::RememberedFor(target), L"Repack", L"sZipFolder",
                    r.zipDir == plan.toolDir ? std::wstring() : r.zipDir.wstring());
            if (!r.modArchives) {  // only the game's own archives, also from now on
                Settings::Remember(ini, Settings::RememberedFor(target), L"Repack", L"bRepackModArchives", L"0");
                Note(std::format("the {} archives of your mods were left out, also on later starts "
                                 "(bRepackModArchives=0, kept in {})",
                    plan.ModArchiveCount(), Utf8(Settings::RememberedFor(target).wstring())));
            }
            const std::string kept = " to " + Utf8(r.backupDir.wstring());
            const std::string how =
                r.mode == RepackJob::Mode::kMo2Mod                ? "into the MO2 mod"
                : r.mode == RepackJob::Mode::kMo2GameInPlace      ? "MO2: the game's own in place, the mods' into the MO2 mod"
                : r.mode == RepackJob::Mode::kMo2InPlace          ? "MO2: in place, originals replaced"
                : r.mode == RepackJob::Mode::kMo2InPlaceBackup    ? "MO2: in place, originals backed up" + kept
                : r.mode == RepackJob::Mode::kMo2ModsBackup       ? "MO2: in place, the mods' originals backed up" + kept
                : r.mode == RepackJob::Mode::kVortexModsBackup    ? "in place, also in Vortex's staging folder, the mods' originals backed up" + kept
                : r.mode == RepackJob::Mode::kZipCopies           ? "copies into the zip " + Utf8(r.report.zipFile.wstring())
                : r.mode == RepackJob::Mode::kVortexCopies        ? "every archive into the Vortex mod"
                : r.mode == RepackJob::Mode::kVortexInPlace       ? "in place, also in Vortex's staging folder"
                : r.mode == RepackJob::Mode::kVortexInPlaceBackup ? "in place, also in Vortex's staging folder, originals backed up" + kept
                : plan.toRepack.empty()                           ? "into the Vortex mod"
                : r.mode == RepackJob::Mode::kBackup              ? "in place, originals backed up" + kept
                                                                  : "in place, originals replaced";
            Note(std::format("finished ({}): {} repacked, {} failed, {} skipped{}{}{}", how, r.report.done,
                r.report.failed, r.report.skipped,
                r.report.updatedInPlace ? std::format("; {} written into files Vortex deploys", r.report.updatedInPlace)
                                        : std::string(),
                r.report.cancelled ? "; stopped by the player" : "",
                r.report.lowSpace ? "; stopped, the disk is almost full" : ""));
        } else if (r.declined) {
            std::printf("not repacked: declined, not offered again until they change\n");
            RepackJob::RememberDeclined(plan.otherManager.empty() ? plan : plan.ForZip());
            Note(std::format("the offer was declined; these {} archives are left as they are and not offered again until "
                             "they change ({})",
                plan.OfferCount(), Utf8(RepackJob::NotRepackedListFor(target).wstring())));
        } else {
            std::printf("not repacked: cancelled, offered again next start\n");
            Note("the offer was cancelled; nothing changed, offered again next start");
        }
        // Never restart the game onto a full disk, or before Vortex deploys the new copies: the running game
        // keeps the archives open, so the deploy could fail. The result page says what to do.
        if (!r.report.lowSpace && !r.report.vortexDone && r.report.zipFile.empty())
            Relaunch(target, relaunch);
        else if (!relaunch.empty())
            Note(r.report.lowSpace    ? "the game is not started again: the disk is almost full"
                 : r.report.vortexDone ? "the game is not started again: Vortex must deploy the new mod first"
                                       : "the game is not started again: the zip must be installed in the mod manager first");
        return 0;
    }
    if (command == L"--apply") {
        if (!modeGiven || !yes) {
            std::fprintf(stderr, "--apply needs --mode and --yes (or use --dialog)\n");
            return 2;
        }
        return Apply(target, mode, mo2, threads);
    }
    if (command == L"--restore") {
        if (!yes) {
            const auto msg = mo2.empty()
                ? L"Restore every repacked archive in\n" + target.wstring() + L"\n(put back the backed-up originals, convert the "
                  L"others back to zlib)?\n\nClose the game first."
                : L"Restore the archives Faster Archives repacked in place (in the game's Data folder and in your mods' "
                  L"folders: the kept originals put back, the others converted back to zlib), and remove its repacked "
                  L"copies from\n" + mo2.wstring() + L"?\n\nClose the game first.";
            if (MessageBoxW(nullptr, msg.c_str(), L"Faster Archives", MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
                return 1;
        }
        if (!mo2.empty() && !gui) {
            // Archives repacked in place (in Data and in the mods' folders) are
            // converted back, then the copies in our mod are removed.
            const auto r = RepackJob::Restore(target, threads, PrintProgress, nullptr, mo2);
            PrintReport(r, "restored");
            return r.failed ? 1 : 0;
        }
        if (gui) {
            const auto r = RepackDialog::RunRestore(target, threads, mo2);
            Note(std::format("restore finished: {} restored ({} converted back to zlib{}), {} failed{}{}{}", r.done,
                r.converted, r.vortexCopies ? std::format(", {} of them copies in the Vortex mod", r.vortexCopies) : "",
                r.failed, r.cancelled ? "; stopped by the player" : "", r.lowSpace ? "; stopped, the disk is almost full" : "",
                r.vortexModLeft ? "; the Vortex mod with copies is still installed, to be removed in Vortex" : ""));
            Relaunch(target, relaunch);
            return r.failed ? 1 : 0;
        }
        const auto r = RepackJob::Restore(target, threads, PrintProgress);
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
            const auto text = L"Faster Archives stopped because of an unexpected error:\n" + std::wstring(why.begin(), why.end()) +
                              L"\n\nStart the game again. An archive left half-done is finished or put back on the next start.";
            MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_OK | MB_ICONERROR | MB_TOPMOST);
            break;
        }
    }
    return 3;
}
