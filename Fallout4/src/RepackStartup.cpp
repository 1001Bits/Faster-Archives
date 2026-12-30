#include "PCH.h"

#include "RepackStartup.h"

#include "Game.h"
#include "LoadOrder.h"
#include "Mo2Env.h"
#include "RepackDialog.h"
#include "RepackJob.h"
#include "Settings.h"

#include <format>
#include <optional>
#include <thread>

namespace RepackStartup
{
namespace
{
namespace fs = std::filesystem;

bool s_mo2 = false;
std::size_t s_repackedInUse = 0;

std::string Utf8(const fs::path& a_p)
{
    const auto s = a_p.u8string();
    return { reinterpret_cast<const char*>(s.data()), s.size() };
}

// The repack tool ships beside the plugin in Data\F4SE\Plugins\FasterArchives\.
fs::path ToolPath()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ToolPath), &self);
    wchar_t dll[MAX_PATH]{};
    GetModuleFileNameW(self, dll, MAX_PATH);
    return fs::path(dll).parent_path() / L"FasterArchives" / L"FasterArchivesTool.exe";
}

std::wstring Quote(const fs::path& a_p) { return L"\"" + a_p.wstring() + L"\""; }

// The game is restarted through F4SE's loader next to the game executable.
// Under MO2 the game must be started from Mod Organizer, so nothing is restarted.
fs::path LoaderToRestart()
{
    if (s_mo2) return {};
    const auto loader = Game::ExePath().parent_path() / (Game::IsVR() ? L"f4sevr_loader.exe" : L"f4se_loader.exe");
    std::error_code ec;
    return fs::exists(loader, ec) ? loader : fs::path{};
}

// Archives must not be replaced while the game has them open, and a dialog
// must not hold up a game that is starting. Start the repack tool (it waits
// for this process to exit, does the work without a time limit, then starts
// the game again) and close the game before it opens any archive.
// Returns false, leaving the game running untouched, if the tool cannot start.
bool HandOffAndExit(const std::wstring& a_args)
{
    const auto tool = ToolPath();
    std::error_code ec;
    if (!fs::exists(tool, ec)) {
        logger::error("{} is missing; reinstall Faster Archives", Utf8(tool));
        return false;
    }
    std::wstring cmd = Quote(tool) + L" " + a_args + L" --wait-pid " + std::to_wstring(GetCurrentProcessId());
    if (const auto loader = LoaderToRestart(); !loader.empty())
        cmd += L" --relaunch " + Quote(loader);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const auto workDir = tool.parent_path().wstring();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
            nullptr, workDir.c_str(), &si, &pi)) {
        logger::error("could not start {} (Windows error {})", Utf8(tool), GetLastError());
        return false;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    logger::info("handed off to {} {}; closing the game until it is done", Utf8(tool), Utf8(a_args));
    spdlog::default_logger()->flush();
    TerminateProcess(GetCurrentProcess(), 0);
    return true;
}

void ClearRestoreFlag()
{
    WritePrivateProfileStringW(L"Repack", L"bRestoreArchives", L"0", Settings::IniPath().c_str());
}

std::optional<RepackJob::Mode> RememberedMode()
{
    switch (Settings::iRepackMode) {
    case 1: return RepackJob::Mode::kBackup;
    case 2: return RepackJob::Mode::kReplace;
    case 3: return RepackJob::Mode::kMo2Mod;
    case 4: return RepackJob::Mode::kMo2GameInPlace;
    case 5: return RepackJob::Mode::kMo2InPlace;
    case 6: return RepackJob::Mode::kVortexInPlace;
    case 7: return RepackJob::Mode::kMo2InPlaceBackup;
    case 8: return RepackJob::Mode::kVortexInPlaceBackup;
    case 9: return RepackJob::Mode::kMo2ModsBackup;
    case 10: return RepackJob::Mode::kVortexModsBackup;
    case 11: return RepackJob::Mode::kVortexCopies;
    case 12: return RepackJob::Mode::kZipCopies;
    default: return std::nullopt;
    }
}

// What the repack tool did since the previous start (it starts the game again
// itself, or the player does): its run log, copied so one log tells it all.
void LogToolRun(const fs::path& a_runLog, const std::optional<fs::file_time_type>& a_since)
{
    std::error_code ec;
    const auto written = fs::last_write_time(a_runLog, ec);
    if (ec || (a_since && written <= *a_since))
        return;
    logger::info("the repack tool ran since the last start; from {}:", Utf8(a_runLog));
    for (const auto& line : RepackJob::LastRun(a_runLog)) logger::info("  | {}", line);
}

// The flag is read back: a restore must neither be lost silently nor start
// again on every start because the INI could not be changed.
bool ClearRestoreFlagChecked()
{
    ClearRestoreFlag();
    return GetPrivateProfileIntW(L"Repack", L"bRestoreArchives", 1, Settings::IniPath().c_str()) == 0;
}

void ShowLater(std::wstring a_text, UINT a_icon)
{
    std::thread([text = std::move(a_text), a_icon] {  // never block loading
        MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_OK | a_icon | MB_TOPMOST | MB_SETFOREGROUND);
    }).detach();
}

}  // namespace

void OnLoad(const fs::path& a_dataDir, const bool a_offer, const std::optional<fs::file_time_type> a_previousLog)
{
    fs::path mo2Out;
    fs::path mo2ModList;
    fs::path mo2Overwrite;
    if (Mo2Env::Active()) {
        s_mo2 = true;
        const auto env = Mo2Env::Detect(a_dataDir);
        for (const auto& note : Mo2Env::DetectNotes()) logger::info("Mod Organizer: {}", note);
        if (env) {
            mo2Out = env->modsDir / Mo2Env::kModName;
            mo2ModList = env->modListFile;
            mo2Overwrite = env->overwriteDir;
            logger::info("Mod Organizer detected; repacked archives go to {}", Utf8(mo2Out));
            // Beside the mods folder, never in the game folder: Root Builder would move it into Overwrite when the
            // game closes and copy it back on every start.
            Settings::UseToolFolder(env->modsDir.parent_path() / L"Faster Archives");
            logger::info("Faster Archives folder: {}", Utf8(RepackJob::ToolDirFor(a_dataDir)));
        } else {
            logger::warn("Mod Organizer detected but its mods folder was not found; the Data folder is left alone");
        }
    }
    LogToolRun(RepackJob::RunLogFor(a_dataDir, mo2Out), a_previousLog);

    // The repack tool is still working on these archives (the game was started
    // again while its window is open): nothing here may touch them, and the
    // game must not read archives that are being replaced.
    if (RepackJob::ToolRunning(a_dataDir)) {
        logger::warn("the repack tool is still working on this game's archives; closing the game");
        spdlog::default_logger()->flush();
        MessageBoxW(nullptr, L"Faster Archives is still repacking or restoring this game's archives in another window.\n\n"
                             L"Let it finish first: the game is closed now, and the repack tool starts it again when it "
                             L"is done.",
            L"Faster Archives", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
        TerminateProcess(GetCurrentProcess(), 0);
    }

    // What an earlier version kept in the game folder (or Root Builder took from there) moves beside the
    // mods folder. After the check above: never under a running repack tool.
    if (!mo2Out.empty()) {
        try {
            for (const auto& note : RepackJob::MoveToolFolder(a_dataDir, RepackJob::ToolDirFor(a_dataDir), mo2Overwrite,
                     ToolPath(), mo2Out))
                logger::info("Faster Archives folder: {}", note);
        } catch (const std::exception& e) {  // never in the way of the rest of the start
            logger::error("Faster Archives folder: moving the earlier one stopped: {}", e.what());
        }
    }
    Settings::Load();  // the remembered choices, from the Faster Archives folder
    logger::info("choices from {}", Settings::Describe());

    // The restarted game after the repack tool must not hand off again.
    std::error_code ec;
    const auto marker = RepackJob::SkipOfferMarker(a_dataDir);
    const bool skipOffer = fs::exists(marker, ec);
    if (skipOffer) {
        fs::remove(marker, ec);
        logger::info("started again by the repack tool; no repack offer this time");
    }

    if (Settings::bRestoreArchives) {
        // The remembered choice goes too: after a restore, a new offer asks again.
        Settings::Remember(Settings::IniPath(), Settings::RememberedFor(a_dataDir), L"Repack", L"iMode", L"0");
        if (!ClearRestoreFlagChecked()) {
            // Never hand off with a flag that stays set: every start would restore again.
            logger::error("bRestoreArchives could not be reset in {}; the restore was not started", Utf8(Settings::IniPath()));
            ShowLater(L"Faster Archives could not change " + Settings::IniPath().wstring() +
                          L" (is it read-only?), so it did not start the restore.\n\nDouble-click \"Restore "
                          L"archives.cmd\" in " + RepackJob::ToolDirFor(a_dataDir).wstring() + L" instead.",
                MB_ICONWARNING);
        } else if (s_mo2 && (mo2Out.empty() || !RepackJob::RepackedInPlaceUnderMo2(a_dataDir))) {
            // Only copies in our mod: undone in Mod Organizer itself.
            ShowLater(std::wstring(L"Under Mod Organizer, the original archives come back by disabling or deleting "
                                   L"the mod \"") + Mo2Env::kModName + L"\" in Mod Organizer.",
                MB_ICONINFORMATION);
        } else if (s_mo2) {
            // Archives repacked in place (in Data or in the mods' folders): the
            // tool converts them back from inside Mod Organizer and removes the copies.
            logger::info("restore requested under Mod Organizer: {} archives repacked in place, and the copies in {}",
                RepackJob::RepackedInPlaceUnderMo2(a_dataDir), Utf8(mo2Out));
            if (HandOffAndExit(L"--restore " + Quote(a_dataDir) + L" --gui --yes --mo2-mod " + Quote(mo2Out)))
                return;
            WritePrivateProfileStringW(L"Repack", L"bRestoreArchives", L"1", Settings::IniPath().c_str());
            logger::error("the restore could not be started; bRestoreArchives stays set for the next start");
        } else {
            if (skipOffer)
                logger::info("restore requested right after a run of the repack tool; starting it");
            if (HandOffAndExit(L"--restore " + Quote(a_dataDir) + L" --gui --yes"))
                return;
            // The tool could not start: keep the request for the next start.
            WritePrivateProfileStringW(L"Repack", L"bRestoreArchives", L"1", Settings::IniPath().c_str());
            logger::error("the restore could not be started; bRestoreArchives stays set for the next start");
        }
    }

    // Under Mod Organizer the next run recovers an interrupted one, except a game archive's new copy left in
    // the work folder in the game folder: Root Builder would carry it into Overwrite and back on every start.
    if (!s_mo2 || fs::exists(RepackJob::WorkDirFor(a_dataDir), ec)) {
        for (const auto& note : RepackJob::Recover(a_dataDir)) logger::info("recovery: {}", note);
    }

    const auto loaded = LoadOrder::ForDataDir(a_dataDir);  // only archives the game loads are offered
    const auto plan =
        RepackJob::BuildPlan(a_dataDir, mo2Out, loaded ? &*loaded : nullptr, Settings::bRepackModArchives);
    s_repackedInUse = plan.lz4InUse;
    if (!s_mo2 && !plan.otherManager.empty())
        logger::info("{} deploys into this Data folder: its archives are offered only as copies in a zip",
            plan.otherManager == L"your mod manager" ? std::string("another mod manager (archives in Data are links)")
                                                     : Utf8(plan.otherManager));
    else if (!s_mo2 && plan.vortexMethod.empty())
        logger::info("no Mod Organizer or Vortex deployment found");
    else if (!s_mo2)
        logger::info("Vortex deploys into this Data folder ({})", Utf8(plan.vortexMethod));
    if (!loaded)
        logger::info("the load order could not be read; every archive in Data is considered");
    if (plan.notLoaded)
        logger::info("{} archives are not in the load order; left as they are", plan.notLoaded);
    for (const auto& u : plan.unreadable) logger::info("left as it is: {}", u);
    for (const auto& h : plan.hardLinked)
        logger::info("{} is a hard link shared with another folder (a mod manager deployment?); left as it is", h);
    for (const auto& v : plan.vortexDeployed)
        logger::info("{} was moved into Data by Vortex (no staging copy); left as it is", v);
    for (const auto& c : plan.toRepack)
        logger::info("{} ({:.0f} MB) is in zlib form: to repack", Utf8(c.path.filename()), c.info.fileSize / 1048576.0);
    for (const auto& c : plan.toVortexMod)
        logger::info("{} is deployed by Vortex: offered for the Vortex mod", Utf8(c.path.filename()));
    for (const auto& c : plan.toCopy)
        logger::info("{} ({:.0f} MB) is in zlib form, deployed by the mod manager: offered as a copy in a zip",
            Utf8(c.path.filename()), c.info.fileSize / 1048576.0);
    for (const auto& a : plan.awaitingInstall)
        logger::info("{} is in the zip {}, which is not installed yet", a, Utf8(plan.waitingZip));
    if (!plan.modsLeftOut.empty())
        logger::info("{} archives of your mods are left as they are: only the game's own archives are repacked "
                     "(bRepackModArchives=0)", plan.modsLeftOut.size());
    for (const auto& v : plan.awaitingVortex)
        logger::info("{} is repacked in the Vortex mod, but Vortex still deploys the original", v);
    // Every waiting archive by name, and the file the game reads instead.
    const auto readsFrom = [&](const std::string& a_name) {
        return Utf8(Mo2Env::RealPath(a_dataDir / std::u8string(a_name.begin(), a_name.end())));
    };
    for (const auto& a : plan.inOverwrite)
        logger::info("{} is repacked in the MO2 mod, but the game reads {}: Overwrite outranks every mod, use Create "
                     "Mod on it", a, readsFrom(a));
    for (const auto& a : plan.awaitingEnable)
        logger::info("{} is repacked in the MO2 mod, but the game reads {}: enable that mod, last in the list", a,
            readsFrom(a));
    // Our MO2 copies hide originals in the game's own Data folder, so a game
    // update to those is only seen through the game version they were made with.
    if (s_mo2 && !mo2Out.empty() && plan.hiddenOriginals) {
        const auto current = RepackJob::GameVersionAt(a_dataDir);
        const auto recorded = RepackJob::RecordedGameVersion(mo2Out);
        if (recorded.empty()) {
            RepackJob::RecordGameVersion(mo2Out, current);  // copies made before the version was recorded
        } else if (!current.empty() && recorded != current) {
            logger::warn("the game was updated from {} to {} after its archives were repacked into {}; {} copies may "
                         "be older than the archives they replace",
                recorded, current, Utf8(mo2Out), plan.hiddenOriginals);
            const std::wstring from(recorded.begin(), recorded.end()), to(current.begin(), current.end());
            NoticeOnce(L"GameUpdated-" + to,
                L"The game was updated from " + from + L" to " + to + L" after Faster Archives repacked base game "
                L"archives into the mod \"" + Mo2Env::kModName + L"\". Archives the update changed are still replaced "
                L"by the older copies.\n\nTo refresh them, disable that mod in Mod Organizer, start the game once and "
                L"accept the offer, then enable the mod again.\n\nThis message is shown once.");
        }
    }
    for (const auto& r : plan.replaced)
        logger::info("{} was repacked before and has been put back to an original since (a mod manager, Steam's file "
                     "check or a modlist update)", r);
    for (const auto& n : plan.notRepackable)
        logger::info("left as it is, a repack failed on it earlier and would again: {}", n);
    if (!plan.declined.empty()) {
        std::string names;
        for (const auto& d : plan.declined) names += (names.empty() ? "" : ", ") + d;
        logger::info("left as they are, the offer was declined: {} (delete {} to be offered them again)", names,
            Utf8(RepackJob::NotRepackedListFor(a_dataDir)));
    }
    logger::info("{} archives to repack ({} into the Vortex mod), {} already repacked, {} with nothing to repack, {} "
                 "declined, {} that cannot be repacked, {} waiting for the MO2 mod, {} kept back by MO2's Overwrite, "
                 "{} for the Vortex mod",
        plan.Count(), plan.toVortexMod.size(), plan.alreadyRepacked, plan.nothingToRepack, plan.declined.size(),
        plan.notRepackable.size(), plan.awaitingEnable.size(), plan.inOverwrite.size(), plan.awaitingVortex.size());

    if (a_offer && s_mo2 && mo2Out.empty())
        NoticeOnce(L"Mo2ModsFolderNotFound",
            L"Faster Archives runs under Mod Organizer, but could not find Mod Organizer's mods folder, so it cannot "
            L"offer to repack your archives.\n\n" + LogHint());
    if (!a_offer || (s_mo2 && mo2Out.empty()))
        return;
    if (Settings::bOfferRepack)
        for (const auto& note : RepackJob::RemoveLeftoverCopies(plan)) logger::info("{}", note);
    if (!plan.OfferCount() && !plan.alreadyRepacked && plan.awaitingEnable.empty() && plan.inOverwrite.empty() &&
        plan.awaitingVortex.empty() && plan.awaitingInstall.empty() &&
        plan.declined.empty() && plan.modsLeftOut.empty() && Settings::bOfferRepack)
        NoticeOnce(L"NothingToRepack",
            L"Faster Archives found no archives in your load order that it can speed up, so it does nothing in this "
            L"setup.\n\n" + LogHint());
    if (plan.OfferCount()) {
        if (!Settings::bOfferRepack) {
            logger::info("not offering to repack (bOfferRepack=0)");
            return;
        }
        if (skipOffer) {
            logger::info("{} archives still to repack; offered again on the next start", plan.OfferCount());
            return;
        }
        // No room for any way to repack: the offer could only close the game
        // (under MO2 without starting it again) to say so, on every start.
        // A zip can go to any drive (its "where" page): never held back here.
        if (plan.otherManager.empty() && (s_mo2 ? !plan.Fits(RepackJob::Mode::kMo2Mod) && !plan.Fits(RepackJob::Mode::kMo2GameInPlace) &&
                        !plan.Fits(RepackJob::Mode::kMo2InPlace)
                  : !plan.Fits(RepackJob::Mode::kBackup) && !plan.Fits(RepackJob::Mode::kReplace) &&
                        !plan.Fits(RepackJob::Mode::kVortexInPlace))) {
            const auto mode = s_mo2                    ? RepackJob::Mode::kMo2InPlace
                            : plan.toVortexMod.empty() ? RepackJob::Mode::kReplace
                                                       : RepackJob::Mode::kVortexInPlace;  // the least needed
            // The drive that is short: the Vortex staging drive, MO2's game drive, or the main one.
            const bool vortexDrive = !s_mo2 && plan.freeBytes >= plan.NeededBytes(mode);
            const bool gameDrive = s_mo2 && plan.freeBytes >= plan.NeededBytes(mode);
            const auto free = vortexDrive ? plan.vortexFreeBytes : gameDrive ? plan.gameFreeBytes : plan.freeBytes;
            const auto needed = vortexDrive ? plan.VortexNeededBytes(mode)
                              : gameDrive   ? plan.GameNeededBytes(mode)
                                            : plan.NeededBytes(mode);
            const auto drive = (vortexDrive ? plan.vortexModDir
                                : gameDrive ? a_dataDir
                                : s_mo2     ? mo2Out
                                            : a_dataDir).root_name().wstring();
            logger::warn("{} archives to repack, but drive {} has {:.1f} GB free and needs {:.1f} GB; not offered "
                         "until there is room",
                plan.Count(), Utf8(drive), free / 1073741824.0, needed / 1073741824.0);
            NoticeOnce(L"NoRoomToRepack",
                std::format(L"Faster Archives found {} archives it can speed up, but drive {} needs about {:.1f} GB more "
                            L"free space to repack them. It offers them on a later start, once there is room.\n\n",
                    plan.Count(), drive, (needed - (std::min)(free, needed)) / 1073741824.0) +
                    LogHint());
            return;
        }
        std::wstring args = L"--dialog " + Quote(a_dataDir) + L" --ini " + Quote(Settings::IniPath());
        if (s_mo2) args += L" --mo2-mod " + Quote(mo2Out);
        if (s_mo2 && !mo2ModList.empty()) args += L" --mo2-modlist " + Quote(mo2ModList);  // the same plan as here
        if (const auto mode = RememberedMode(); mode && RepackJob::IsMo2(*mode) == s_mo2)
            args += *mode == RepackJob::Mode::kBackup          ? L" --mode backup"
                  : *mode == RepackJob::Mode::kReplace         ? L" --mode replace"
                  : *mode == RepackJob::Mode::kMo2GameInPlace  ? L" --mode mo2-game-inplace"
                  : *mode == RepackJob::Mode::kMo2InPlace      ? L" --mode mo2-inplace"
                  : *mode == RepackJob::Mode::kVortexInPlace   ? L" --mode vortex-inplace"
                  : *mode == RepackJob::Mode::kMo2InPlaceBackup    ? L" --mode mo2-inplace-backup"
                  : *mode == RepackJob::Mode::kVortexInPlaceBackup ? L" --mode vortex-inplace-backup"
                  : *mode == RepackJob::Mode::kMo2ModsBackup       ? L" --mode mo2-mods-backup"
                  : *mode == RepackJob::Mode::kVortexModsBackup    ? L" --mode vortex-mods-backup"
                  : *mode == RepackJob::Mode::kVortexCopies        ? L" --mode vortex-copies"
                  : *mode == RepackJob::Mode::kZipCopies           ? L" --mode zip"
                                                               : L" --mode mo2";
        HandOffAndExit(args);  // returns only if the tool could not start
    } else if (!Settings::bOfferRepack) {
        return;  // no reminders either
    } else if (s_mo2 && (!plan.awaitingEnable.empty() || !plan.inOverwrite.empty())) {
        std::thread([plan] { RepackDialog::ShowMo2EnableReminder(plan); }).detach();  // never block loading
    } else if (!plan.awaitingVortex.empty()) {
        std::thread([plan] { RepackDialog::ShowVortexEnableReminder(plan); }).detach();
    } else if (!plan.awaitingInstall.empty()) {
        std::thread([plan] { RepackDialog::ShowZipInstallReminder(plan); }).detach();
    }
}

std::size_t RepackedInUse() { return s_repackedInUse; }

std::wstring LogHint()
{
    const auto dir = Game::LogDirectory();
    return L"FasterArchives.log in " + (dir ? dir->wstring() : std::wstring(L"Documents\\My Games\\Fallout4\\F4SE")) +
           L" lists what it found.\n\nThis message is shown once.";
}

void NoticeOnce(const std::wstring& a_id, const std::wstring& a_text)
{
    // Kept beside the game too: a mod update would show it again.
    const auto ini = Settings::IniPath();
    const auto kept = Settings::RememberedForThisGame();
    if (const auto shown = Settings::Remembered(ini, kept, L"Notices", a_id.c_str()); !shown.empty() && shown != L"0")
        return;
    Settings::Remember(ini, kept, L"Notices", a_id.c_str(), L"1");
    logger::info("shown once ({}): {}", Utf8(a_id), Utf8(a_text));
    // On its own thread, like the reminders: the game never waits on it.
    std::thread([a_text] {
        MessageBoxW(nullptr, a_text.c_str(), L"Faster Archives", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
    }).detach();
}
}  // namespace RepackStartup
