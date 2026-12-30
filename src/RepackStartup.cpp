#include "PCH.h"

#include "RepackStartup.h"

#include "DecompressHooks.h"
#include "Game.h"
#include "LoadOrder.h"
#include "Mo2Env.h"
#include "RepackDialog.h"
#include "RepackJob.h"
#include "Settings.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <thread>

namespace RepackStartup
{
namespace
{
namespace fs = std::filesystem;

bool s_mo2 = false;

std::string Utf8(const fs::path& a_p)
{
    const auto s = a_p.u8string();
    return { reinterpret_cast<const char*>(s.data()), s.size() };
}

// The repack tool ships beside the plugin in Data\SKSE\Plugins\FasterArchives\.
fs::path ToolPath()
{
    const auto ini = Settings::IniPath();
    return ini.empty() ? fs::path{} : ini.parent_path() / L"FasterArchives" / L"FasterArchivesTool.exe";
}

std::wstring Quote(const fs::path& a_p) { return L"\"" + a_p.wstring() + L"\""; }

// The game is restarted through SKSE's loader next to the game executable.
// Under MO2 the game must be started from Mod Organizer, so nothing is restarted.
fs::path LoaderToRestart()
{
    if (s_mo2) return {};
    const auto loader = Game::ExePath().parent_path() / (Game::IsVR() ? L"sksevr_loader.exe" : L"skse64_loader.exe");
    std::error_code ec;
    return fs::exists(loader, ec) ? loader : fs::path{};
}

// Archives must not be replaced while the game has them open, and a dialog
// should not hold up a game that is starting. Start the repack tool (it
// waits for this process to exit, does the work without a time limit, then
// starts the game again) and close the game before it opens any archive.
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
    default: return std::nullopt;
    }
}

// The tool's --mode name of a mode.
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

// Where the player finds the log, for the one-time notices.
std::wstring LogHint()
{
    const auto dir = Game::LogDirectory();
    return L"FasterArchives.log in " + (dir ? dir->wstring() : std::wstring(L"Documents\\My Games\\...\\SKSE")) +
           L" lists what it found.\n\nThis message is shown once.";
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
}  // namespace

void OnLoad(const fs::path& a_dataDir, const bool a_offer, const std::optional<fs::file_time_type> a_previousLog)
{
    fs::path mo2Out, mo2ModList, mo2Overwrite;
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
            const auto folder = env->modsDir.parent_path() / L"Faster Archives";
            Settings::UseToolFolder(folder);
            logger::info("Faster Archives folder: {}", Utf8(folder));
            for (const auto& note : RepackJob::MoveToolFolder(a_dataDir, folder, env->overwriteDir, ToolPath(), mo2Out))
                logger::info("Faster Archives folder: {}", note);
        } else {
            logger::warn("Mod Organizer detected but its mods folder was not found; the Data folder is left alone");
        }
    }
    Settings::Load();  // the remembered choices, from the Faster Archives folder
    logger::info("choices from {}", Settings::Describe());
    LogToolRun(RepackJob::RunLogFor(a_dataDir, mo2Out), a_previousLog);

    // The repack tool is still working on these archives (the game was started
    // again while its window is open): nothing here may touch them, not even
    // recovery, and the game must not read archives that are being replaced.
    if (RepackJob::ToolRunning(a_dataDir)) {
        logger::warn("the repack tool is still working on this game's archives; closing the game");
        spdlog::default_logger()->flush();
        const std::wstring text = std::wstring(L"Faster Archives is still repacking or restoring this game's archives "
                                               L"in another window.\n\nLet it finish first: the game is closed now. ") +
                                  (s_mo2 ? L"Then start the game again from Mod Organizer."
                                         : L"The repack window starts the game again when it is done, or you start it.");
        MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
        TerminateProcess(GetCurrentProcess(), 0);
    }

    // The restarted game after the repack tool must not hand off again.
    std::error_code ec;
    const auto marker = RepackJob::SkipOfferMarker(a_dataDir);
    const bool skipOffer = fs::exists(marker, ec);
    if (skipOffer) {
        fs::remove(marker, ec);
        logger::info("started again by the repack tool; no repack offer this time");
    }

    if (Settings::bRestoreArchives) {
        ClearRestoreFlag();  // set it again to retry; never loops
        // The remembered choice goes too: after a restore, a new offer asks again.
        Settings::Remember(Settings::IniPath(), Settings::RememberedFor(a_dataDir), L"Repack", L"iMode", L"0");
        // Archives repacked inside the mods: the tool puts their originals back (the game must be closed).
        if (s_mo2 && !mo2Out.empty() && !skipOffer && RepackJob::HasInsideRepacks(a_dataDir)) {
            std::wstring restoreArgs = L"--restore " + Quote(a_dataDir) + L" --gui --yes --mo2-mod " + Quote(mo2Out);
            if (!mo2Overwrite.empty()) restoreArgs += L" --mo2-overwrite " + Quote(mo2Overwrite);
            if (HandOffAndExit(restoreArgs))
                return;
        }
        if (s_mo2) {
            std::thread([] {
                const auto text = std::wstring(L"Under Mod Organizer, the original archives come back by disabling or "
                                               L"deleting the mod \"") +
                                  Mo2Env::kModName + L"\" in Mod Organizer. Faster Archives changed nothing else.";
                MessageBoxW(nullptr, text.c_str(), L"Faster Archives", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
            }).detach();
        } else if (!skipOffer) {
            if (HandOffAndExit(L"--restore " + Quote(a_dataDir) + L" --gui --yes"))
                return;
        }
    }

    // Under MO2 only a swap inside a mod can be left half-done (the marker says which), or a game archive's new
    // copy left in the work folder.
    if (!s_mo2 || RepackJob::HasInsideRepacks(a_dataDir) || fs::exists(RepackJob::ToolDirFor(a_dataDir) / L"in-progress", ec) ||
        fs::exists(RepackJob::WorkDirFor(a_dataDir), ec)) {
        for (const auto& note : RepackJob::Recover(a_dataDir)) logger::info("recovery: {}", note);
    }
    if (a_offer && s_mo2 && mo2Out.empty())
        NoticeOnce(L"Mo2ModsFolderNotFound",
            L"Faster Archives runs under Mod Organizer, but could not find Mod Organizer's mods folder, so it cannot "
            L"offer to repack your archives.\n\n" + LogHint());
    if (!a_offer || (s_mo2 && mo2Out.empty()))
        return;

    // Locate load-order sources once (avoids triple SKSE\Plugins scan and double INI parse).
    const auto sources = LoadOrder::Locate(a_dataDir);
    std::optional<std::vector<std::wstring>> loaded, iniListed;
    if (sources) {
        if (!sources->extraSuffixes.empty())
            logger::info("Archive Name Extender found: {} more archive names per plugin count as loaded",
                sources->extraSuffixes.size());
        iniListed = LoadOrder::IniArchives(*sources);
        loaded = LoadOrder::Archives(*sources);
    }
    // PGLite and PGPatcher tell files apart by the mod they come from: archives
    // stay inside their own mods then (or when bRepackInsideMods=1).
    const auto insideReason = RepackJob::InsideModsReason(a_dataDir, Settings::bRepackInsideMods);
    auto plan = RepackJob::BuildPlan(a_dataDir, mo2Out, loaded ? &*loaded : nullptr, !insideReason.empty(),
        Settings::bRepackModArchives, iniListed ? &*iniListed : nullptr);
    if (!plan.modsLeftOut.empty())
        logger::info("{} archives of your mods are left as they are: only the game's own archives are repacked "
                     "(bRepackModArchives=0)", plan.modsLeftOut.size());
    plan.insideReason = insideReason;
    if (!insideReason.empty())
        logger::info("archives a mod holds are repacked inside that mod: {}", Utf8(insideReason));
    if (!s_mo2 && plan.vortexMethod.empty())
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
        logger::info("{} ({:.0f} MB) has large files the game decodes on one core: to repack", Utf8(c.path.filename()),
            c.info.fileSize / 1048576.0);
    for (const auto& c : plan.toVortexMod)
        logger::info("{} is deployed by Vortex: offered for the Vortex mod", Utf8(c.path.filename()));
    for (const auto& c : plan.toRepackInside)
        logger::info("{} ({:.0f} MB): to repack inside its mod ({})", Utf8(c.realSource.filename()),
            c.info.fileSize / 1048576.0, Utf8(c.realSource.parent_path()));
    for (const auto& c : plan.toMoveInside)
        logger::info("{}: our repacked copy moves into its mod ({})", Utf8(c.realSource.filename()),
            Utf8(c.realSource.parent_path()));
    for (const auto& v : plan.awaitingVortex)
        logger::info("{} is repacked in the Vortex mod, but Vortex still deploys the original", v);
    for (const auto& a : plan.awaitingEnable)
        logger::info("{} is repacked in the MO2 mod, but MO2 still shows the original (the mod disabled or not last)", a);
    for (const auto& a : plan.inOverwrite)
        logger::info("{} is repacked in the MO2 mod, but its original lies in Overwrite, which outranks every mod", a);
    for (const auto& o : plan.orphanedCopies)
        logger::info("{}: the mod it came from was deleted; its repacked copy is removed", o);
    for (const auto& d : plan.disabledCopies)
        logger::info("{}: only disabled mods hold it; its repacked copy is removed", d);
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
    logger::info("{} archives to repack ({} into the Vortex mod, {} inside their mods, {} moved into them), {} already "
                 "repacked, {} with nothing to repack, {} declined, {} that cannot be repacked, {} waiting for the MO2 "
                 "mod ({} with the original in Overwrite), {} for the Vortex mod",
        plan.Count(), plan.toVortexMod.size(), plan.toRepackInside.size(), plan.toMoveInside.size(),
        plan.alreadyRepacked, plan.nothingToRepack, plan.declined.size(), plan.notRepackable.size(),
        plan.awaitingEnable.size() + plan.inOverwrite.size(), plan.inOverwrite.size(), plan.awaitingVortex.size());
    // Copies that would keep a deleted or disabled mod's archive in the game.
    if (Settings::bOfferRepack)
        for (const auto& note : RepackJob::RemoveLeftoverCopies(plan)) logger::info("{}", note);

    // Our MO2 copies hide originals in the game's own Data folder, so a game
    // update to those is only seen through the game version they were made with.
    if (s_mo2 && plan.hiddenOriginals) {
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

    if (!plan.Count() && !plan.alreadyRepacked && plan.awaitingEnable.empty() && plan.inOverwrite.empty() &&
        plan.awaitingVortex.empty() && plan.declined.empty() && plan.modsLeftOut.empty() && Settings::bOfferRepack)
        NoticeOnce(L"NothingToRepack",
            L"Faster Archives found no archives in your load order that it can speed up, so it does nothing in this "
            L"setup.\n\n" + LogHint());

    if (plan.Count()) {
        if (!Settings::bOfferRepack) {
            logger::info("not offering to repack (bOfferRepack=0)");
            return;
        }
        if (skipOffer) {
            logger::info("{} archives still to repack; offered again on the next start", plan.Count());
            return;
        }
        // The game closes for the offer, and under MO2 the tool cannot start
        // it again: never close it for an offer the disk cannot hold.
        // Any way fits (including "Only game files" when both game and mod archives are present).
        const auto planFits = [&](const RepackJob::Plan& a_p) {
            return s_mo2 ? a_p.Fits(RepackJob::Mode::kMo2Mod) || a_p.Fits(RepackJob::Mode::kMo2GameInPlace) ||
                               a_p.Fits(RepackJob::Mode::kMo2InPlace)
                         : a_p.Fits(RepackJob::Mode::kBackup) || a_p.Fits(RepackJob::Mode::kReplace) ||
                               a_p.Fits(RepackJob::Mode::kVortexInPlace);
        };
        const auto mods = plan.ModArchiveCount();
        const bool fits = planFits(plan) || (mods && mods < plan.Count() && planFits(plan.WithoutModArchives()));
        if (!fits) {
            // The way that needs the least: every original replaced where it is.
            const auto mode = s_mo2 ? RepackJob::Mode::kMo2InPlace
                            : plan.toVortexMod.empty() && !plan.InsideCount() ? RepackJob::Mode::kReplace
                                                                              : RepackJob::Mode::kVortexInPlace;
            const auto gameNeed = plan.GameNeededBytes(mode);
            const bool gameShort = gameNeed && plan.gameFreeBytes < gameNeed;  // MO2: the game on another drive
            const auto need = gameShort ? gameNeed : plan.NeededBytes(mode);
            const auto free = gameShort ? plan.gameFreeBytes : plan.freeBytes;
            const auto where = s_mo2 && !gameShort ? plan.outputDir : plan.dataDir;
            const auto drive = where.root_name().wstring();
            const double moreGb = (need > free ? need - free : 0) / 1073741824.0;
            logger::warn("{} archives to repack, but not enough free space on {}: {:.1f} GB free, {:.1f} GB needed "
                         "(including a 2 GB reserve); not offered this time",
                plan.Count(), Utf8(where.root_name()), free / 1073741824.0, need / 1073741824.0);
            NoticeOnce(L"NotEnoughSpace",
                std::format(L"Faster Archives found {} archives it can speed up, but drive {} does not have enough free "
                            L"space to repack them. Free up about {:.1f} GB there; Faster Archives offers them again on "
                            L"a later start.\n\nThis message is shown once.",
                    plan.Count(), drive, moreGb < 0.1 ? 0.1 : moreGb));
            return;
        }
        std::wstring args = L"--dialog " + Quote(a_dataDir) + L" --ini " + Quote(Settings::IniPath());
        if (s_mo2) args += L" --mo2-mod " + Quote(mo2Out);
        if (s_mo2 && !mo2ModList.empty()) args += L" --mo2-modlist " + Quote(mo2ModList);  // the same plan as here
        if (s_mo2 && !mo2Overwrite.empty()) args += L" --mo2-overwrite " + Quote(mo2Overwrite);
        if (const auto mode = RememberedMode(); mode && RepackJob::IsMo2(*mode) == s_mo2)
            args += std::wstring(L" --mode ") + ModeName(*mode);
        HandOffAndExit(args);  // returns only if the tool could not start
    } else if (!Settings::bOfferRepack) {
        return;  // no reminders either
    } else if (s_mo2 && (!plan.awaitingEnable.empty() || !plan.inOverwrite.empty())) {
        std::thread([plan] { RepackDialog::ShowMo2EnableReminder(plan); }).detach();  // never block loading
    } else if (!plan.awaitingVortex.empty()) {
        std::thread([plan] { RepackDialog::ShowVortexEnableReminder(plan); }).detach();
    }
}

namespace
{
// Decoder time is wall time per entry, all blocks of an entry together.
std::string Describe(const FasterArchives::Stats& a_s)
{
    const double mbOut = a_s.bytesOut / 1048576.0;
    const double seconds = a_s.decodeNs / 1e9;
    return std::format("{} repacked archives; {} entries decoded in parallel ({} blocks, {} of them read in pieces "
                       "answered by {} reads), {:.1f} MB -> {:.1f} MB in {:.2f}s ({:.0f} MB/s); {} recovered by the "
                       "standard decoder, {} handed to the engine; {} large reads of other archives, {} reads left to "
                       "the engine; holding {:.1f} MB for {} streams",
        a_s.archives, a_s.parallel, a_s.blocks, a_s.pieceStreams, a_s.pieceReads, a_s.bytesIn / 1048576.0, mbOut,
        seconds, seconds > 0 ? mbOut / seconds : 0.0, a_s.sequential, a_s.engine, a_s.notRepacked, a_s.passthrough,
        a_s.heldBytes / 1048576.0, a_s.heldStreams) +
           (Settings::bServeSmallEntries ? std::format("; {} small entries decoded by the plugin ({:.1f} MB, {} of them "
                                                       "read in pieces)",
                                               a_s.smallEntries, a_s.smallBytes / 1048576.0, a_s.smallPieces)
                                         : std::string());
}

// How the game asked for compressed entries: what the parallel path can catch.
std::string Describe(const FasterArchives::ReadPatterns& a_p)
{
    const auto mb = [](std::uint64_t b) { return b / 1048576.0; };
    std::string sizes;
    static constexpr const char* kBucket[] = { "<=16B", "<=256B", "<=4K", "<=64K", "<=1M", ">1M" };
    for (int i = 0; i < FasterArchives::ReadPatterns::kSizeBuckets; ++i)
        if (a_p.firstPartialSize[i]) sizes += std::format("{}{} {}", sizes.empty() ? "" : ", ", kBucket[i], a_p.firstPartialSize[i]);
    std::vector<std::pair<std::uint64_t, std::string>> threads;
    for (int i = 0; i < FasterArchives::ReadPatterns::kThreads; ++i)
        if (a_p.threadId[i])
            threads.push_back({ a_p.threadBytes[i], std::format("tid {} {} streams {:.0f} MB", a_p.threadId[i],
                                                        a_p.threadStreams[i], mb(a_p.threadBytes[i])) });
    std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string who;
    for (const auto& t : threads) who += (who.empty() ? "" : "; ") + t.second;
    return std::format("large entries (>256 KB): {} read whole ({:.0f} MB), {} read in pieces ({:.0f} MB; first piece {}); "
                       "small entries: {} whole ({:.0f} MB), {} in pieces ({:.0f} MB); {} follow-up reads; {} reading threads: {}",
        a_p.firstWhole[1], mb(a_p.wholeBytes[1]), a_p.firstPartial[1], mb(a_p.partialBytes[1]), sizes.empty() ? "-" : sizes,
        a_p.firstWhole[0], mb(a_p.wholeBytes[0]), a_p.firstPartial[0], mb(a_p.partialBytes[0]), a_p.continued,
        threads.size(), who);
}

FasterArchives::Stats Minus(const FasterArchives::Stats& a_now, const FasterArchives::Stats& a_then)
{
    FasterArchives::Stats d = a_now;
    d.parallel -= a_then.parallel;
    d.blocks -= a_then.blocks;
    d.bytesIn -= a_then.bytesIn;
    d.bytesOut -= a_then.bytesOut;
    d.decodeNs -= a_then.decodeNs;
    d.sequential -= a_then.sequential;
    d.engine -= a_then.engine;
    d.notRepacked -= a_then.notRepacked;
    d.passthrough -= a_then.passthrough;
    d.pieceStreams -= a_then.pieceStreams;
    d.pieceReads -= a_then.pieceReads;
    d.smallEntries -= a_then.smallEntries;
    d.smallPieces -= a_then.smallPieces;
    d.smallBytes -= a_then.smallBytes;
    return d;
}

// With logging on: a summary every 10 s while the decoder is busy, so a
// stuck loading screen shows whether decoding stopped or goes on. Stopped
// cleanly during exit before static destructors tear down spdlog.
struct ProgressLogState
{
    std::mutex mtx;
    std::condition_variable cv;
    bool stop{ false };
    std::thread worker;
};
ProgressLogState* s_progressLog = nullptr;

void StopProgressLog() noexcept
{
    auto* p = s_progressLog;
    if (!p) return;
    {
        std::lock_guard lk(p->mtx);
        p->stop = true;
    }
    p->cv.notify_all();
    if (p->worker.joinable()) p->worker.join();
}

void StartProgressLog()
{
    if (s_progressLog) return;
    s_progressLog = new ProgressLogState;
    s_progressLog->worker = std::thread([] {
        auto* p = s_progressLog;
        FasterArchives::Stats last;
        std::uint64_t lastVerified = 0;
        for (;;) {
            {
                std::unique_lock lk(p->mtx);
                if (p->cv.wait_for(lk, std::chrono::seconds(10), [&] { return p->stop; }))
                    return;
            }
            const auto s = FasterArchives::GetStats();
            const auto verified = FasterArchives::GetVerifyStats().reads;
            if (s.parallel == last.parallel && s.engine == last.engine && s.notRepacked == last.notRepacked &&
                s.passthrough == last.passthrough && s.archives == last.archives && verified == lastVerified)
                continue;
            last = s;
            lastVerified = verified;
            LogSummary("running");
        }
    });
}

// A plugin that takes DoRead over after us without passing calls on turns the
// parallel decoder off. The archives still load (the game reads the repacked
// format itself), only slower, so this is logged rather than shown.
void CheckHook(const char* a_when)
{
    const auto problem = FasterArchives::VerifyHook();
    if (problem.empty())
        return;
    static std::atomic<bool> s_reported{ false };
    if (s_reported.exchange(true))
        return;
    logger::error("{} ({}). Repacked archives load in parallel only if that plugin passes calls on.", problem, a_when);
}

LARGE_INTEGER s_loadStart{};
FasterArchives::Stats s_atLoadStart;
}  // namespace

void OnPostLoad()
{
    if (GetModuleHandleW(L"FastDecompressSkyrim.dll"))
        logger::info("Faster Decompression found; it keeps speeding up the reads Faster Archives leaves to the engine");
    // Faster File Copy normally finds bEnabled=0 (set when this plugin loaded)
    // and stays out; if it hooked the archive streams anyway, they are put back.
    if (const auto ffc = GetModuleHandleW(L"FasterFileCopy.dll")) {
        if (const auto undone = FasterArchives::UndoHooksOf(ffc))
            logger::info("Faster File Copy hooked {} archive stream slots anyway; put them back as they were", undone);
    }
    if (Settings::bEnableLogging)
        StartProgressLog();
}

void LogSummary(const char* a_when)
{
    if (a_when && std::strcmp(a_when, "exit") == 0)
        StopProgressLog();
    logger::info("SUMMARY ({}): {}", a_when, Describe(FasterArchives::GetStats()));
    logger::info("READS ({}): {}", a_when, Describe(FasterArchives::GetReadPatterns()));
    if (Settings::bVerify) {
        const auto v = FasterArchives::GetVerifyStats();
        logger::info("VERIFY ({}): {} entries decoded by both, {} reads ({:.1f} MB) compared, {} mismatches, {} streams "
                     "compared on their first read only",
            a_when, v.entries, v.reads, v.bytes / 1048576.0, v.mismatches, v.unfollowed);
    }
}

void NoticeOnce(const std::wstring& a_id, const std::wstring& a_text)
{
    // Also kept in remembered.ini: a mod update replaces FasterArchives.ini, and the message would come back.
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

void OnPostPostLoad() { CheckHook("after every plugin loaded"); }

void OnDataLoaded()
{
    CheckHook("game data loaded");
    LogSummary("game data loaded");
}

void OnPreLoadGame()
{
    CheckHook("before save load");
    s_atLoadStart = FasterArchives::GetStats();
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
    if (seconds < 0.05) return;  // an empty pre/post pair, not a real load
    logger::info("SAVE LOAD: {:.2f}s; during it {}", seconds, Describe(Minus(FasterArchives::GetStats(), s_atLoadStart)));
    LogSummary("after save load");
}
}  // namespace RepackStartup
