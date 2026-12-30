#pragma once

// Planning, applying and undoing the in-place repack of a game's Data folder.
//
// Every step is a rename on one volume, so an interruption (crash, power loss,
// killed process) leaves a state Recover() can finish or roll back from the
// files alone:
//
//   X.bsa.lz4-part   being written; always deleted on recovery
//   X.bsa.lz4-new    complete, verified and flushed; installed by a rename
//
//   backup:  X.bsa -> <root>\Faster Archives\Backup\X.bsa, then X.bsa.lz4-new -> X.bsa
//   replace: X.bsa.lz4-new -> X.bsa (atomic replace)
//
// Repacked archives keep Bethesda's frame format, so the game reads them with
// or without the plugin: restoring is never needed to keep the game working.
// Restore() puts backups back where the current archive is still a repacked
// one (also the X.bsa.bak backups of the Python prototype repacker).
//
// <root>\Faster Archives\repacked.txt records each archive installed in place
// (name, size, record-table hash), so an archive a mod manager, Steam or a
// modlist update put back is recognised as replaced rather than new.
//
// Under Mod Organizer 2 (kMo2Mod) nothing in Data is touched: Data is virtual,
// so repacked copies are written into one mod folder the user enables last.
// "Faster Archives - sources.txt" in that folder records each copy's real
// source file, size and record-table hash, so an updated mod is repacked again
// instead of the old copy silently overriding it. Archives are never told
// apart by file time: Vortex re-dates the base game archives.
//
// Archives Vortex deploys from its staging folder (hard or symbolic links) are
// left alone too: copies go into the Vortex mod "Faster Archives - Repacked"
// in the staging folder, which the user enables and lets win the conflicts.
// vortex-sources.txt in the tool folder records their sources (in the mod
// folder Vortex would deploy it into Data).
//
// To use less disk space the player can also replace archives where they are,
// keeping no originals (the game and tools read repacked archives either way;
// Steam's file check and reinstalling a mod bring originals back):
//   kMo2GameInPlace  MO2: the game's own archives replaced in the game folder,
//                    the mods' kept (copies in our mod, or inside the mods)
//   kMo2InPlace      MO2: every archive replaced, also in the mods' folders
//   kVortexInPlace   Vortex: the game's own replaced in Data, the mods' in
//                    Vortex's staging folder
// The repack tool runs inside MO2's virtual file system, where a file created
// in Data lands in Overwrite but a rename onto an existing file reaches the
// real file (as tested for the Fallout 4 edition with MO2's usvfs). So the new
// copy of a game archive is made in <root>\Faster Archives\work and renamed onto
// its Data path; a mod's beside its real file in the mod folder. Vortex's
// staging file gets the new bytes written into it (Vortex keeps its link).
// Under MO2 everything else of the Faster Archives folder (records, backups,
// the restore script) sits beside the mods folder (Settings::ToolFolderFor).
//
// The originals can also be kept in a backup folder the player chooses
// (Plan::backupDir, on any drive): kBackup keeps the game's own archives there,
// and kMo2InPlaceBackup / kVortexInPlaceBackup replace every archive in place and
// keep each original there. On the same drive an original is renamed into the
// folder; on another it is first copied there completely (flushed, then renamed
// from X.lz4-part), so the archive itself is still only ever swapped by one
// rename. Each such original is recorded in repacked-in-mods.txt with its real
// path, so Restore() puts it back wherever the folder is.

#include "BsaFormat.h"
#include "RepackEngine.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace RepackJob
{
// A repack never takes the disk below this much free space.
inline constexpr std::uint64_t kReserveBytes = 2ull << 30;

enum class Mode
{
    kBackup,
    kReplace,
    kMo2Mod,          // copies into Plan::outputDir; originals untouched
    kMo2GameInPlace,  // MO2: the game's own archives replaced in place, the mods' kept
    kMo2InPlace,      // MO2: every archive replaced in place, in Data and in the mods' folders
    kVortexInPlace,   // Vortex: the game's own replaced in Data, the mods' in Vortex's staging folder
    // Every archive replaced in place, its original kept in Plan::backupDir:
    kMo2InPlaceBackup,     // MO2: in Data and in the mods' folders
    kVortexInPlaceBackup,  // Vortex: in Data and in Vortex's staging folder
    // Every archive replaced in place, only the mods' originals kept in Plan::backupDir (the game's own:
    // Steam's file check brings them back):
    kMo2ModsBackup,     // MO2
    kVortexModsBackup,  // Vortex
};

// One of the Mod Organizer modes (Plan::outputDir is set for each).
[[nodiscard]] constexpr bool IsMo2(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2Mod || a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace ||
           a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kMo2ModsBackup;
}
// Every archive replaced where it is, originals kept in Plan::backupDir (every one, or the mods' only).
[[nodiscard]] constexpr bool KeepsInFolder(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kVortexInPlaceBackup ||
           a_mode == Mode::kMo2ModsBackup || a_mode == Mode::kVortexModsBackup;
}
// The game's own originals are kept in Plan::backupDir too, not only the mods'.
[[nodiscard]] constexpr bool KeepsGameOriginals(Mode a_mode) noexcept
{
    return a_mode == Mode::kBackup || a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kVortexInPlaceBackup;
}
// No original is kept of the archives a mod holds: they are replaced where they are.
[[nodiscard]] constexpr bool ModsReplaced(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2InPlace || a_mode == Mode::kVortexInPlace;
}

struct Candidate
{
    std::filesystem::path path;        // file read for repacking
    Bsa::Info info;
    std::filesystem::path realSource;  // MO2: real location of the original
    // An archive of one of the player's mods (deployed by Vortex, or under MO2
    // from outside the game's own Data folder), not the game's own: base game,
    // DLC, Creation Club. A refresh of a copy we made earlier is never one: an
    // older copy would keep overriding the update.
    bool fromMod{ false };
    // The update of a copy of ours the game reads now (MO2: our mod wins; Vortex:
    // deployed from our mod). Vortex renews that copy in place, whichever way the
    // player picks: replacing the mod's own file would leave Data linking the old copy.
    bool refresh{ false };
};

struct Plan
{
    std::filesystem::path dataDir;
    std::filesystem::path toolDir;    // <root>\Faster Archives
    std::filesystem::path backupDir;  // <root>\Faster Archives\Backup, or a folder the player chose
    std::filesystem::path outputDir;  // MO2: the repacked-archives mod folder; empty otherwise
    std::vector<Candidate> toRepack;  // archives with large entries decoded on one core
    std::size_t alreadyRepacked{ 0 };
    std::size_t nothingToRepack{ 0 };  // no compressed entries, or only small ones
    std::vector<std::string> unreadable;  // "name: reason"
    std::vector<std::string> awaitingEnable;  // MO2: copy is ready, the mod is not enabled or not last
    // MO2: copy is ready, but the original lies in Overwrite, which outranks every
    // mod: moving our mod cannot help, Create Mod can.
    std::vector<std::string> inOverwrite;
    // Copies in our MO2 or Vortex mod to remove (RemoveLeftoverCopies). Orphaned:
    // no mod holds the archive any more (the mod was deleted). Disabled: only
    // disabled mods hold it, and the game loads it, so our copy would put a
    // disabled mod's files in the game. Never an archive the game's INI lists.
    std::vector<std::string> orphanedCopies;
    std::vector<std::string> disabledCopies;
    // MO2: our copies whose originals lie in the game's own Data folder; with
    // the mod enabled they hide those originals, so a game update to them is
    // only seen through the game version (RecordedGameVersion).
    std::size_t hiddenOriginals{ 0 };
    // Hard links shared with another folder (a Vortex deployment, a test copy):
    // replacing one would break the link, keep the old copy on disk as well and
    // look like an outside change to the program that made it. Left as they are.
    std::vector<std::string> hardLinked;
    // Deployed by Vortex by moving the files into Data (no staging copy):
    // left as they are.
    std::vector<std::string> vortexDeployed;
    // Vortex deploys these from its staging folder: they are repacked into one
    // new mod there (vortexModDir), which the user enables in Vortex; the mods'
    // own files stay untouched.
    std::filesystem::path vortexModDir;
    std::wstring vortexMethod;  // Vortex's deployment method when it deploys into this Data folder
    std::vector<Candidate> toVortexMod;
    std::uint64_t vortexSourceBytes{ 0 };
    std::uint64_t vortexEstimatedBytes{ 0 };
    std::vector<std::string> awaitingVortex;  // copy ready, Vortex still deploys the original
    // Part of toRepack: repacked here before, then put back to the original
    // (a mod manager, Steam's file check or a modlist update).
    std::vector<std::string> replaced;
    // Left out until they change (not-repacked.txt): offers the player
    // declined, and archives that cannot be repacked ("name: reason").
    std::vector<std::string> declined;
    std::vector<std::string> notRepackable;
    // Inside the mods (see InsideModsReason): an archive a mod holds is repacked
    // in that mod's own file instead of into our mod, so tools that tell files
    // apart by the mod they come from (PGLite, PGPatcher) see the same owner as
    // before. MO2: the original stays beside it as X.bsa.mohidden, which MO2
    // does not link into Data. Vortex: the staging file Vortex deploys is
    // written in place (Vortex keeps its link), and a copy of the original goes
    // to Backup\Vortex. Base game archives in the game's own Data folder still go
    // into our mod under MO2, and in place as always otherwise.
    // Candidate::path: the file read; realSource: the mod's file repacked.
    bool insideMods{ false };
    std::wstring insideReason;  // why: shown in the offer (set by the caller)
    std::vector<Candidate> toRepackInside;
    // Inside the mods switched on after our copies were made: each copy in our
    // MO2 or Vortex mod moves into the mod it came from. path: our copy;
    // realSource: the mod's file it replaces.
    std::vector<Candidate> toMoveInside;
    std::uint64_t insideSourceBytes{ 0 };
    std::uint64_t insideEstimatedBytes{ 0 };  // the new copies of toRepackInside
    std::uint64_t insideBytes{ 0 };  // space they need: new copies, and copies of Vortex originals
    // Archives of the player's mods left as they are because the player repacks
    // only the game's own archives (bRepackModArchives=0).
    std::vector<std::string> modsLeftOut;

    // The same plan with the mods' archives left out (modsLeftOut): only the
    // game's own archives, and refreshes of our earlier copies.
    [[nodiscard]] Plan WithoutModArchives() const;
    // The candidates from the player's mods (Candidate::fromMod).
    [[nodiscard]] std::size_t ModArchiveCount() const noexcept;
    bool loadOrderKnown{ false };   // only archives the game loads were considered
    std::size_t notLoaded{ 0 };     // archives in the folder the game does not load: left alone
    std::uint64_t sourceBytes{ 0 };       // current size of toRepack
    std::uint64_t estimatedBytes{ 0 };    // their estimated size afterwards
    std::uint64_t largestEstimate{ 0 };
    std::uint64_t freeBytes{ 0 };         // on the Data volume (MO2: the mods folder's)
    // Symbolic-link deployments allow a Vortex staging folder on another
    // drive: the Vortex copies are then checked against that drive alone.
    bool vortexOtherDrive{ false };
    std::uint64_t vortexFreeBytes{ 0 };   // on that drive
    // MO2: the game folder on another drive than the mods folder; the game's own
    // archives replaced in place (kMo2GameInPlace, kMo2InPlace) are checked there.
    bool gameOtherDrive{ false };
    std::uint64_t gameFreeBytes{ 0 };     // on that drive

    // The candidates of toRepack in the game's own Data folder (MO2: the game's
    // own archives), or the others (a mod's, or a refresh of our copy of one).
    struct Sizes
    {
        std::size_t count{ 0 };
        std::uint64_t source{ 0 };
        std::uint64_t estimate{ 0 };
        std::uint64_t largest{ 0 };
        // Replaced in place: the growth, plus one new copy before its swap.
        [[nodiscard]] std::uint64_t InPlaceNeed() const noexcept
        {
            return (estimate > source ? estimate - source : 0) + largest;
        }
    };
    [[nodiscard]] Sizes SizesOf(bool a_inGameData) const;
    // a_mode copies archives into our MO2 mod (the player enables it).
    [[nodiscard]] bool CopiesIntoOurMod(Mode a_mode) const;

    // Everything offered: toRepack, toVortexMod, toRepackInside, then toMoveInside.
    [[nodiscard]] std::size_t Count() const noexcept
    {
        return toRepack.size() + toVortexMod.size() + toRepackInside.size() + toMoveInside.size();
    }
    [[nodiscard]] std::size_t InsideCount() const noexcept { return toRepackInside.size() + toMoveInside.size(); }
    [[nodiscard]] const Candidate& At(std::size_t a_i) const
    {
        if (a_i < toRepack.size()) return toRepack[a_i];
        a_i -= toRepack.size();
        if (a_i < toVortexMod.size()) return toVortexMod[a_i];
        a_i -= toVortexMod.size();
        if (a_i < toRepackInside.size()) return toRepackInside[a_i];
        return toMoveInside[a_i - toRepackInside.size()];
    }
    [[nodiscard]] std::uint64_t TotalSourceBytes() const noexcept
    {
        return sourceBytes + vortexSourceBytes + insideSourceBytes;
    }

    // Free space required on the Data volume (MO2: the mod folder's) before
    // starting, keeping a 2 GiB reserve; the Vortex copies count here when
    // they go to the same drive, and under MO2 the game's own archives replaced
    // in place when the game folder is on the same drive. 0 when nothing is
    // written there.
    [[nodiscard]] std::uint64_t NeededBytes(Mode a_mode) const;
    // MO2 with the game folder on another drive: the space the game's own
    // archives need there when they are replaced in place (0 otherwise).
    [[nodiscard]] std::uint64_t GameNeededBytes(Mode a_mode) const;
    // Free space required on the Vortex staging drive when it is another one.
    [[nodiscard]] std::uint64_t VortexNeededBytes() const noexcept { return vortexEstimatedBytes + kReserveBytes; }
    [[nodiscard]] std::uint64_t VortexNeededBytes(Mode a_mode) const noexcept;
    // Every drive written to has room for a_mode.
    [[nodiscard]] bool Fits(Mode a_mode) const;
    // The same while Windows keeps a restore point (shadow copy) of the volume:
    // it preserves every replaced archive, so each new copy costs its full size.
    // Not detectable without admin rights; Apply() stops cleanly if it happens.
    [[nodiscard]] std::uint64_t NeededWithRestorePoint(Mode a_mode) const noexcept;
    // Net change in used disk space once finished.
    [[nodiscard]] std::int64_t FinalGrowth(Mode a_mode) const noexcept;

    // a_mode keeps originals in backupDir: the game's own under kBackup, every archive under KeepsInFolder.
    [[nodiscard]] bool UsesBackupFolder(Mode a_mode) const noexcept
    {
        return KeepsInFolder(a_mode) || (a_mode == Mode::kBackup && !toRepack.empty());
    }
    // backupDir is a folder the player chose, not <root>\Faster Archives\Backup.
    [[nodiscard]] bool CustomBackup() const;
    // The size of the originals a_mode keeps in backupDir.
    [[nodiscard]] std::uint64_t BackupBytes(Mode a_mode) const noexcept;
    // backupDir is on a drive none of a_mode's kept originals come from: they cost space there, not here.
    [[nodiscard]] bool BackupElsewhere(Mode a_mode) const;
    // Space per drive when a_mode keeps originals in backupDir by drive (KeepsInFolder, or kBackup into a
    // folder the player chose): drive root -> bytes needed there before starting, the reserve included.
    // Empty for the other modes (NeededBytes and its siblings apply).
    [[nodiscard]] std::map<std::wstring, std::uint64_t> FolderNeeds(Mode a_mode) const;
    // The drives in FolderNeeds without that much free space: drive root -> how much more is needed.
    [[nodiscard]] std::map<std::wstring, std::uint64_t> FolderShortages(Mode a_mode) const;
};

// The Faster Archives folder (Settings::ToolFolderFor): <root>\Faster Archives, or under Mod Organizer the
// folder beside its mods folder.
[[nodiscard]] std::filesystem::path ToolDirFor(const std::filesystem::path& a_dataDir);
// Where a game archive's new copy is made under MO2 before its rename onto the Data path:
// <root>\Faster Archives\work, on the game's drive and outside Data, also when the Faster Archives folder
// is elsewhere. It only exists while the tool works, so Root Builder never finds it.
[[nodiscard]] std::filesystem::path WorkDirFor(const std::filesystem::path& a_dataDir);
// Under Mod Organizer: moves what earlier versions kept in <root>\Faster Archives, and what Root Builder took
// from there into a_overwriteDir\Root\Faster Archives, into a_toolDir. Never overwrites a file there.
// Backups move too, and the paths recorded for them follow, except backups in the game folder on another
// drive than a_toolDir (copying them would hold up the game's start; their records stay valid). Root
// Builder's copies of the moved files in the game folder go, and its new copies of the work folder go back
// there for recovery. Restore archives.cmd is written again for a_tool (the running plugin's tool), and
// a_mo2Mod. One note per step, for the log.
std::vector<std::string> MoveToolFolder(const std::filesystem::path& a_dataDir, const std::filesystem::path& a_toolDir,
    const std::filesystem::path& a_overwriteDir, const std::filesystem::path& a_tool, const std::filesystem::path& a_mo2Mod);
// Number of names the file has on its volume (1 = not a hard link); 0 when unknown.
[[nodiscard]] std::uint32_t LinkCount(const std::filesystem::path& a_file);
// What a_dataDir's Vortex deployment manifests (vortex.deployment*.json) say.
struct VortexDeployment
{
    std::filesystem::path staging;                  // "stagingPath": one folder per mod
    std::wstring method;                            // "deploymentMethod"
    std::map<std::wstring, std::wstring> sources;   // lower-case relPath -> the mod folder deploying it
    std::set<std::wstring> deployedMods;            // lower-case mod folders deploying at least one file
    // Deployed as hard links or symbolic links to the staging folder (not moved).
    [[nodiscard]] bool Staged() const;
};
[[nodiscard]] VortexDeployment ReadVortexDeployment(const std::filesystem::path& a_dataDir);
// Lower-case relative paths listed in a_dataDir's Vortex deployment manifests.
[[nodiscard]] std::vector<std::wstring> VortexDeployed(const std::filesystem::path& a_dataDir);
// True when the Data folder is inside a Steam library (steamapps\common).
[[nodiscard]] bool IsSteamManaged(const std::filesystem::path& a_dataDir);
[[nodiscard]] std::filesystem::path BackupDirFor(const std::filesystem::path& a_dataDir);
// Why a_dir cannot hold a_plan's backups (empty when it can): inside the game's Data folder, a mod
// manager's mods or staging folder, or the tool's own work folder, where the game or the mod manager
// would load the originals again; under Mod Organizer inside the game folder, which Root Builder empties
// into Overwrite; or a folder that cannot be created or written.
[[nodiscard]] std::wstring BackupFolderProblem(const Plan& a_plan, const std::filesystem::path& a_dir);
// Written by the repack tool before it restarts the game, consumed by the
// plugin: the restarted game must not hand off to the tool again in the same round.
[[nodiscard]] std::filesystem::path SkipOfferMarker(const std::filesystem::path& a_dataDir);
// The named mutex the repack tool holds while it may change a_dataDir's
// archives (one per Data folder, any spelling of its path). A game started
// meanwhile must not touch them, nor recover the archive being swapped.
[[nodiscard]] std::wstring ToolMutexName(const std::filesystem::path& a_dataDir);
[[nodiscard]] bool ToolRunning(const std::filesystem::path& a_dataDir);
// The repack tool's run log: <root>\Faster Archives\repack.log, also under Mod Organizer
// (a_mo2Mod is not used any more: a log there would show as a mod of its own).
[[nodiscard]] std::filesystem::path RunLogFor(const std::filesystem::path& a_dataDir,
    const std::filesystem::path& a_mo2Mod = {});
// Appends one time-stamped line to a run log.
void AppendRunLog(const std::filesystem::path& a_log, const std::string& a_text);
// The version of the game installed around a_dataDir ("1.7.104.0"), empty when unknown.
[[nodiscard]] std::string GameVersionAt(const std::filesystem::path& a_dataDir);
// The game version a MO2 mod folder's copies were made with, empty when not recorded.
[[nodiscard]] std::string RecordedGameVersion(const std::filesystem::path& a_mo2Mod);
void RecordGameVersion(const std::filesystem::path& a_mo2Mod, const std::string& a_version);
// Each run of the tool starts its lines with this.
inline constexpr std::string_view kRunStart = "== ";
// The lines of the last run in a_log (from its last kRunStart line), at most the last a_max.
[[nodiscard]] std::vector<std::string> LastRun(const std::filesystem::path& a_log, std::size_t a_max = 40);

// Inspects every *.bsa in a_dataDir (record tables and a few entry heads only).
// A non-empty a_mo2OutputDir plans the MO2 mode into that mod folder. With
// a_loaded (sorted lower-case file names, see LoadOrder.h) only the archives
// the game loads are considered.
// Without a_modArchives (bRepackModArchives=0) archives of the player's mods are
// not offered (Plan::modsLeftOut); refreshes of copies we made earlier still are.
// a_iniListed: the archives the game's INI files list (sorted, lower case),
// never removed as leftovers: the game may not start without them.
[[nodiscard]] Plan BuildPlan(const std::filesystem::path& a_dataDir,
    const std::filesystem::path& a_mo2OutputDir = {}, const std::vector<std::wstring>* a_loaded = nullptr,
    bool a_insideMods = false, bool a_modArchives = true, const std::vector<std::wstring>* a_iniListed = nullptr);
// Removes the copies of a_plan.orphanedCopies and disabledCopies, what the game
// sees in Data first. One note per archive, for the log.
std::vector<std::string> RemoveLeftoverCopies(const Plan& a_plan);

// Why archives must be repacked inside the mods that hold them (Plan::insideMods),
// empty when they need not: PGLite or PGPatcher's output in a_dataDir (both tell
// files apart by the mod they come from), or a_setting (bRepackInsideMods).
[[nodiscard]] std::wstring InsideModsReason(const std::filesystem::path& a_dataDir, bool a_setting);
// Archives were repacked inside the mods that hold them (repacked-in-mods.txt).
[[nodiscard]] bool HasInsideRepacks(const std::filesystem::path& a_dataDir);

// <root>\Faster Archives\not-repacked.txt: archives the player declined, and
// archives a repack failed on in a way that repeats (name, size, record-table
// hash, reason). BuildPlan leaves each out until it changes; deleting the file
// brings every offer back. Under MO2 the game cannot be restarted after the
// offer, so an offer that came back on every start would close the game every time.
[[nodiscard]] std::filesystem::path NotRepackedListFor(const std::filesystem::path& a_dataDir);
// The player turned the offer down: records every archive a_plan offered.
// An older copy of ours that an offered archive would have refreshed is dealt
// with so the game uses the updated original: removed under MO2, and under
// Vortex given the original's bytes in the deployed file itself. Returns how many.
std::size_t RememberDeclined(const Plan& a_plan);

struct Report
{
    std::size_t done{ 0 };
    std::size_t failed{ 0 };
    std::size_t skipped{ 0 };     // changed since planning (no longer needs it, now a hard link): left as it is
    std::size_t vortexDone{ 0 };  // of done: copies written into the Vortex mod that Vortex must deploy
    // Of done: Vortex copies the game folder already links, written into that
    // same file (the game has them at once; nothing to do in Vortex).
    std::size_t updatedInPlace{ 0 };
    bool cancelled{ false };
    bool lowSpace{ false };          // stopped because the next archive no longer fit on the disk
    std::uint64_t freeAtStop{ 0 };   // free bytes on that volume when it stopped
    std::filesystem::path lowSpaceDir;  // a folder on that volume
    std::uint64_t bytesBefore{ 0 };
    std::uint64_t bytesAfter{ 0 };
    std::vector<std::string> messages;  // per-archive failures and notes
};

// a_index/a_count: archive position; a_done/a_total: stored bytes in it.
using Progress = std::function<void(std::size_t a_index, std::size_t a_count,
    const std::string& a_archive, std::uint64_t a_done, std::uint64_t a_total)>;

// Repacks every candidate: toRepack in place (or into the MO2 mod), then
// toVortexMod into the Vortex mod. An archive that fails in a way that repeats
// is recorded in not-repacked.txt, and an older copy of ours made way for the
// updated original (as RememberDeclined does). Stops between archives when a_cancel is set, and
// (lowSpace) when free space no longer covers the next archive plus the
// reserve: other programs share the disk, so it is checked before each one.
// Archives already done stay repacked and remain readable. Each run appends
// to repack.log in the tool folder (MO2: in the mod folder).
Report Apply(const Plan& a_plan, Mode a_mode, unsigned a_threads,
    const Progress& a_progress = {}, const std::atomic<bool>* a_cancel = nullptr);

// Finishes or rolls back steps interrupted mid-archive. Returns notes.
std::vector<std::string> Recover(const std::filesystem::path& a_dataDir);

// Puts the backed-up originals back over archives that are still repacked.
// Archives without a backup stay as they are (the game reads them either way).
// Also those repacked inside their mods (RestoreInside). a_insideOnly: only
// those (under MO2, where Data is virtual and our own mod is undone in MO2).
Report Restore(const std::filesystem::path& a_dataDir, const Progress& a_progress = {},
    const std::atomic<bool>* a_cancel = nullptr, bool a_insideOnly = false);
// Puts back the originals of archives repacked inside their mods, where the
// mod's file is still our repacked copy.
Report RestoreInside(const std::filesystem::path& a_dataDir, const Progress& a_progress = {},
    const std::atomic<bool>* a_cancel = nullptr);

// MO2: removes Faster Archives' archives and files from the mod folder.
Report RestoreMo2(const std::filesystem::path& a_outputDir);

// The repack tool names itself: WriteRestoreInstructions() then also puts a
// copy of it into the tool folder with "Restore archives.cmd", which puts the
// kept originals back on a double-click, also after Faster Archives is removed.
// Written when a run keeps originals (backups, or inside the mods), and
// refreshed by every later run once it exists.
void SetRestoreTool(const std::filesystem::path& a_tool);
[[nodiscard]] std::filesystem::path RestoreToolFor(const std::filesystem::path& a_dataDir);
[[nodiscard]] std::filesystem::path RestoreScriptFor(const std::filesystem::path& a_dataDir);
// The originals a_mode keeps for a restore to put back: backups of the game's
// archives, or originals kept beside archives repacked inside their mods.
[[nodiscard]] bool KeepsRestorableOriginals(const Plan& a_plan, Mode a_mode) noexcept;

// Writes "How to restore.txt" into the tool folder (MO2: into the mod folder).
// a_restoreCommand is shown verbatim.
void WriteRestoreInstructions(const Plan& a_plan, Mode a_mode, const std::string& a_restoreCommand);

// Tests: replaces the free-space query (nullptr restores the real one).
void SetFreeSpaceProbe(std::uint64_t (*a_probe)(const std::filesystem::path&));
// Tests: replaces Mo2Env::RealPath, where MO2's virtual file system is simulated.
void SetRealPathProbe(std::filesystem::path (*a_probe)(const std::filesystem::path&));
// Tests: replaces the volume lookup (which folders share a drive); nullptr restores the real one.
void SetVolumeProbe(std::wstring (*a_probe)(const std::filesystem::path&));
}  // namespace RepackJob
