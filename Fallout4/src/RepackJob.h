#pragma once

// Planning, applying and undoing the in-place repack of a game's Data folder.
//
// Every step is a rename on one volume, so an interruption (crash, power loss,
// killed process) leaves a state Recover() can finish or roll back from the
// files alone:
//
//   X.ba2.lz4-part   being written; always deleted on recovery
//   X.ba2.lz4-new    complete, verified and flushed; installed by a rename
//
//   backup:  X.ba2 -> <root>\Faster Archives\Backup\X.ba2, then X.ba2.lz4-new -> X.ba2
//   replace: X.ba2.lz4-new -> X.ba2 (atomic replace)
//
// The game's own reader only knows zlib: repacked archives need the plugin's
// decoder. Restore() therefore puts every repacked archive back into zlib
// form: from its backup where there is one (and the archive is still the
// repacked copy), otherwise by converting the LZ4 entries back to zlib.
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
// The player can also choose to repack in place under MO2 (kMo2GameInPlace for
// the game's own archives, kMo2InPlace for the mods' archives too). The tool
// then runs inside MO2's virtual file system, where a file created in Data
// lands in Overwrite but a rename onto an existing file reaches the real file
// (tested with MO2's usvfs): the new copy is staged outside Data, in
// <root>\Faster Archives\work for the game's own archives and beside the real
// file in its mod folder for a mod's, and renamed onto the original.
// repacked.txt records the game's own archives, "mods-repacked.txt" in the
// tool folder each mod archive with its real path, so Restore() finds both
// from inside or outside MO2. Under MO2 everything else of the Faster Archives
// folder (records, backups, the restore script) sits beside the mods folder
// (Settings::ToolFolderFor), out of reach of Root Builder.
//
// Under Vortex the player can also choose to repack the mods' archives in
// place (kVortexInPlace): each is repacked in Vortex's staging folder. A hard
// link (Vortex's default) keeps its file: the new bytes are written into that
// same file, with its times, so Data and staging stay one file and Vortex sees
// no change; X.ba2.lz4-new beside it holds the complete copy until the write is
// done, and the "staging" marker in the tool folder names it for Recover().
// A symbolic link's target is replaced by a rename. They are recorded in
// mods-repacked.txt with their real paths, like MO2's.
//
// Otherwise archives Vortex deploys from its staging folder (hard or symbolic links) are
// left alone too: copies go into the Vortex mod "Faster Archives - Repacked"
// in the staging folder, which the user enables and lets win the conflicts.
// vortex-sources.txt in the tool folder records their sources (in the mod
// folder Vortex would deploy it into Data).
//
// kVortexCopies puts the game's own archives into that Vortex mod too (recorded
// with their Data path). Until Vortex deploys them the originals stay in Data
// and the copies wait (awaitingVortex); once deployed, Data links our copies
// and the original waits as X.ba2.vortex_backup, which Vortex puts back.
//
// kZipCopies is for another mod manager: Amethyst Mod Manager marks the Data
// folder it deploys into with .mm_deployed, others show as links in Data
// without a Vortex deployment. Their archives are never changed where they
// are: every archive is repacked into a copy inside one zip (stored, with
// ZIP64 records where needed) that the player installs with that manager as a
// mod with the highest priority. zip-sources.txt in the tool folder records
// what each zip holds, so those archives are not offered again until they
// change or the zip is gone.
//
// The originals can also be kept in a backup folder the player chooses
// (Plan::backupDir, on any drive): kBackup keeps the game's own archives there,
// kMo2InPlaceBackup / kVortexInPlaceBackup replace every archive in place and
// keep each original there, and kMo2ModsBackup / kVortexModsBackup the same with
// only the mods' originals kept (the game's own as backupDir\X.ba2, a mod's as
// backupDir\<its mod folder>\X.ba2). On the same drive an original is renamed
// into the folder; on another, through MO2's virtual Data folder, or for a file
// Vortex deploys as a hard link, it is first copied there completely (written as
// X.ba2.lz4-part, flushed, then renamed), so the archive itself is still only
// ever swapped by one rename or one write. Each such original is recorded in
// "backups.txt" in the tool folder with its real path and its backup's, so
// Restore() puts it back wherever the folder is. The default folder
// (<root>\Faster Archives\Backup) under kBackup keeps its older form: found
// by name, recorded in repacked.txt only.

#include "Ba2Format.h"
#include "LoadOrder.h"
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
    kMo2GameInPlace,  // MO2: the game's own archives replaced in place, the mods' archives as copies
    kMo2InPlace,      // MO2: every archive replaced in place, in Data and in the mod folders
    kVortexInPlace,   // Vortex: the game's own archives replaced in Data, the mods' in Vortex's staging folder
    // Every archive replaced in place, its original kept in Plan::backupDir:
    kMo2InPlaceBackup,     // MO2: in Data and in the mods' folders
    kVortexInPlaceBackup,  // Vortex: in Data and in Vortex's staging folder
    // Every archive replaced in place, only the mods' originals kept in Plan::backupDir (the game's own not):
    kMo2ModsBackup,     // MO2: the mods' archives in their folders
    kVortexModsBackup,  // Vortex: the mods' archives in Vortex's staging folder
    // Vortex: every archive, the game's own too, as a copy in our Vortex mod; nothing in Data is changed.
    // Vortex deploys a copy over a game file by keeping the original (X.ba2.vortex_backup) and puts it
    // back when the mod is removed or purged.
    kVortexCopies,
    // Another mod manager (Amethyst Mod Manager, or links in Data from one Faster Archives does not know):
    // every archive as a copy in a zip (Plan::zipDir) the player installs with it as a mod; nothing in the
    // game folder is changed.
    kZipCopies,
};

// One of the Mod Organizer modes (Plan::outputDir is set for each).
[[nodiscard]] constexpr bool IsMo2(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2Mod || a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace ||
           a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kMo2ModsBackup;
}
// Every archive replaced where it is, originals kept in Plan::backupDir (every one, or only the mods').
[[nodiscard]] constexpr bool KeepsInFolder(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kVortexInPlaceBackup || a_mode == Mode::kMo2ModsBackup ||
           a_mode == Mode::kVortexModsBackup;
}
// Of those, the ones that keep the game's own originals too.
[[nodiscard]] constexpr bool KeepsGameInFolder(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kVortexInPlaceBackup;
}
// Vortex: the archives are replaced where they are, also in Vortex's staging folder.
[[nodiscard]] constexpr bool VortexInPlace(Mode a_mode) noexcept
{
    return a_mode == Mode::kVortexInPlace || a_mode == Mode::kVortexInPlaceBackup || a_mode == Mode::kVortexModsBackup;
}
// The game's own archives are replaced or backed up in place (not copied).
[[nodiscard]] constexpr bool GameInPlace(Mode a_mode) noexcept { return a_mode != Mode::kMo2Mod; }
// The mods' archives become copies in our MO2 mod.
[[nodiscard]] constexpr bool ModsAsCopies(Mode a_mode) noexcept
{
    return a_mode == Mode::kMo2Mod || a_mode == Mode::kMo2GameInPlace;
}

struct Candidate
{
    std::filesystem::path path;        // file read for repacking
    Ba2::Info info;
    std::filesystem::path realSource;  // MO2: real location of the original
    // From one of the player's mods (a Vortex mod, or an MO2 mod outside the
    // game's own Data folder), not the game's own: base game, DLC, Creation Club.
    bool fromMod{ false };
    // Renews a copy already in our MO2 or Vortex mod. It stays a copy whichever way
    // the player picks: the new original repacked in place would leave the old
    // copy overriding it.
    bool refresh{ false };
};

struct Plan
{
    std::filesystem::path dataDir;
    std::filesystem::path toolDir;    // <root>\Faster Archives
    std::filesystem::path backupDir;  // <root>\Faster Archives\Backup, or a folder the player chose
    std::filesystem::path outputDir;  // MO2: the repacked-archives mod folder; empty otherwise
    std::vector<Candidate> toRepack;  // archives with zlib entries
    std::size_t alreadyRepacked{ 0 };
    // Archives in the load order the game reads in LZ4 form now (Data as the
    // game sees it: also our MO2 or Vortex copies, and copies awaiting renewal).
    std::size_t lz4InUse{ 0 };
    std::size_t nothingToRepack{ 0 };  // no compressed entries
    std::vector<std::string> unreadable;  // "name: reason"
    std::vector<std::string> awaitingEnable;  // MO2: copy is ready, the mod is not enabled or not last
    // MO2: copy is ready, but the game reads the original from Overwrite, which
    // outranks every mod: moving our mod cannot help, the file has to move.
    std::vector<std::string> inOverwrite;
    // Copies in our MO2 or Vortex mod to remove (RemoveLeftoverCopies). Orphaned:
    // no mod folder holds the archive any more, the mod was deleted. Disabled: only
    // disabled mods hold it, yet the game would read our copy. A disabled mod's
    // archive the game does not load stays: enabling the mod again needs no repack.
    // Vortex keeps its list of enabled mods in a database that cannot be read while
    // it runs, so a mod counts as disabled only when its deployment proves it (see
    // ProvablyUndeployed in RepackJob.cpp).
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
    // Archives of the player's mods (Vortex or MO2) left as they are because
    // the player chose to repack only the game's own archives (bRepackModArchives=0).
    std::vector<std::string> modsLeftOut;
    bool loadOrderKnown{ false };   // only archives the game loads were considered
    std::size_t notLoaded{ 0 };     // archives in the folder the game does not load: left alone
    std::uint64_t sourceBytes{ 0 };       // current size of toRepack
    std::uint64_t estimatedBytes{ 0 };    // their estimated size afterwards
    std::uint64_t largestEstimate{ 0 };
    std::uint64_t freeBytes{ 0 };         // on the Data volume (MO2: the mod folder's)
    // MO2: the game's Data folder lies on another drive than the mods folder;
    // archives repacked in place there are checked against that drive alone.
    bool gameOtherDrive{ false };
    std::uint64_t gameFreeBytes{ 0 };     // MO2: on the game's Data volume
    // Symbolic-link deployments allow a Vortex staging folder on another
    // drive: the Vortex copies are then checked against that drive alone.
    bool vortexOtherDrive{ false };
    std::uint64_t vortexFreeBytes{ 0 };   // on that drive
    // Another mod manager deploys into this Data folder (not Mod Organizer, not Vortex): "Amethyst Mod
    // Manager" (its marker Data\.mm_deployed), or "your mod manager" when archives in Data are links into
    // another manager's folders. Its archives are offered only as copies in a zip the player installs with it
    // (toCopy, kZipCopies): changed where they are, they would change that manager's own files or be undone
    // by its next deploy. Empty otherwise.
    std::wstring otherManager;
    std::vector<Candidate> toCopy;
    // In a zip made before (zip-sources.txt) that is still there, while Data still has the original: not
    // installed yet. waitingZip names such a zip.
    std::vector<std::string> awaitingInstall;
    std::filesystem::path waitingZip;
    std::filesystem::path zipDir;  // kZipCopies: the folder the zip is saved in (the tool folder, or one chosen)

    // Everything to repack: toRepack, then toVortexMod.
    [[nodiscard]] std::size_t Count() const noexcept { return toRepack.size() + toVortexMod.size(); }
    [[nodiscard]] const Candidate& At(std::size_t a_i) const
    {
        return a_i < toRepack.size() ? toRepack[a_i] : toVortexMod[a_i - toRepack.size()];
    }
    [[nodiscard]] std::uint64_t TotalSourceBytes() const noexcept { return sourceBytes + vortexSourceBytes; }
    // Everything offered: Count(), and the archives only a zip of copies takes (toCopy).
    [[nodiscard]] std::size_t OfferCount() const noexcept { return Count() + toCopy.size(); }
    // The plan of a kZipCopies run: toCopy joins toRepack, every archive a copy in the zip.
    [[nodiscard]] Plan ForZip() const;

    // Free space required on the Data volume (MO2: the mod folder's) before
    // starting, keeping a 2 GiB reserve; the Vortex copies count here when
    // they go to the same drive. 0 when nothing is written there.
    [[nodiscard]] std::uint64_t NeededBytes(Mode a_mode) const;
    // MO2: free space required on the game's Data drive when it is another one
    // than the mods folder's (the game's own archives repacked in place); 0 otherwise.
    [[nodiscard]] std::uint64_t GameNeededBytes(Mode a_mode) const;
    // Free space required on the Vortex staging drive when it is another one.
    // (kVortexInPlace: the mods' archives grow in place instead of being copied.)
    [[nodiscard]] std::uint64_t VortexNeededBytes(Mode a_mode = Mode::kBackup) const;
    // Every drive written to has room for a_mode.
    [[nodiscard]] bool Fits(Mode a_mode) const;
    // The same while Windows keeps a restore point (shadow copy) of the volume:
    // it preserves every replaced archive, so each new copy costs its full size.
    // Not detectable without admin rights; Apply() stops cleanly if it happens.
    [[nodiscard]] std::uint64_t NeededWithRestorePoint(Mode a_mode) const noexcept;
    // Net change in used disk space once finished.
    [[nodiscard]] std::int64_t FinalGrowth(Mode a_mode) const noexcept;
    // The same plan with the mods' archives left out (modsLeftOut): only the
    // game's own archives are repacked.
    [[nodiscard]] Plan WithoutModArchives() const;
    // The candidates from the player's mods (Candidate::fromMod): how many, and
    // how large their repacked copies will be.
    [[nodiscard]] std::size_t ModArchiveCount() const noexcept;
    [[nodiscard]] std::uint64_t ModArchiveEstimate() const noexcept;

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

// Size totals of one kind of candidate (the game's own, or the mods').
struct PartSizes
{
    std::size_t count{ 0 };
    std::uint64_t source{ 0 };
    std::uint64_t estimate{ 0 };
    std::uint64_t largest{ 0 };
    // In-place growth: the new copy is written next to the original until the swap.
    [[nodiscard]] std::uint64_t InPlaceNeed() const noexcept
    {
        return count ? (estimate > source ? estimate - source : 0) + largest : 0;
    }
};
[[nodiscard]] PartSizes SizesOf(const Plan& a_plan, bool a_fromMod) noexcept;
// The same for the archives Vortex deploys from its staging folder (toVortexMod).
[[nodiscard]] PartSizes VortexSizesOf(const Plan& a_plan) noexcept;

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
// Builder's copies of the moved files in the game folder go, and its copies of the work folder go back
// there for recovery. Restore archives.cmd is written again for a_tool (the running plugin's tool) and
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
// would load the originals again; under Mod Organizer inside the game folder, where Root Builder would
// move them; or a folder that cannot be created or written.
[[nodiscard]] std::wstring BackupFolderProblem(const Plan& a_plan, const std::filesystem::path& a_dir);
// Originals kept in a backup folder the player chose, or by kMo2InPlaceBackup / kVortexInPlaceBackup
// (backups.txt), not restored since.
[[nodiscard]] std::size_t KeptInBackupFolder(const std::filesystem::path& a_dataDir);
// Written by the repack tool before it restarts the game, consumed by the
// plugin: the restarted game must not hand off to the tool again in the same round.
[[nodiscard]] std::filesystem::path SkipOfferMarker(const std::filesystem::path& a_dataDir);
// The repack tool's run log: <root>\Faster Archives\repack.log, or with a Mod
// Organizer mod folder "Faster Archives - repack.log" in that folder.
[[nodiscard]] std::filesystem::path RunLogFor(const std::filesystem::path& a_dataDir,
    const std::filesystem::path& a_mo2Mod = {});
// Archives recorded in <root>\Faster Archives\repacked.txt: repacked in place
// in that Data folder (not as a mod manager's mod) and not restored since.
[[nodiscard]] std::size_t RepackedInPlace(const std::filesystem::path& a_dataDir);
// The repack tool holds this named mutex while it works on a_dataDir's
// archives (dialog, repack, restore). The plugin checks it before it
// recovers anything or hands off, so two runs never touch the same files.
[[nodiscard]] std::wstring ToolMutexName(const std::filesystem::path& a_dataDir);
[[nodiscard]] bool ToolRunning(const std::filesystem::path& a_dataDir);
// The version of the game installed around a_dataDir ("1.11.240.0"), empty when unknown.
[[nodiscard]] std::string GameVersionAt(const std::filesystem::path& a_dataDir);
// The game version a MO2 mod folder's copies were made with, empty when not recorded.
[[nodiscard]] std::string RecordedGameVersion(const std::filesystem::path& a_mo2Mod);
void RecordGameVersion(const std::filesystem::path& a_mo2Mod, const std::string& a_version);
// Appends one time-stamped line to a run log.
void AppendRunLog(const std::filesystem::path& a_log, const std::string& a_text);
// Each run of the tool starts its lines with this.
inline constexpr std::string_view kRunStart = "== ";
// The lines of the last run in a_log (from its last kRunStart line), at most the last a_max.
[[nodiscard]] std::vector<std::string> LastRun(const std::filesystem::path& a_log, std::size_t a_max = 40);

// Inspects every *.ba2 in a_dataDir (record tables and a few entry heads only).
// A non-empty a_mo2OutputDir plans the MO2 mode into that mod folder. With
// a_loaded (see LoadOrder.h) only the archives the game loads are considered.
// Without a_modArchives, archives from the player's mods (deployed by Vortex,
// or under MO2 from outside the game's own Data folder) are not offered
// (modsLeftOut); refreshing copies we made earlier still is, or an old copy
// would keep overriding an updated mod.
[[nodiscard]] Plan BuildPlan(const std::filesystem::path& a_dataDir,
    const std::filesystem::path& a_mo2OutputDir = {}, const LoadOrder::Loaded* a_loaded = nullptr,
    bool a_modArchives = true);

// <root>\Faster Archives\not-repacked.txt: archives the player declined, and
// archives a repack failed on in a way that repeats (name, size, record-table
// hash, reason). BuildPlan leaves each out until it changes; deleting the file
// brings every offer back. Under MO2 the game cannot be restarted after the
// offer, so an offer that came back on every start would close the game every time.
[[nodiscard]] std::filesystem::path NotRepackedListFor(const std::filesystem::path& a_dataDir);
// The player turned the offer down: records every archive a_plan offered. An
// older repacked copy that would keep overriding a declined update is dealt
// with too (MO2: removed; Vortex: given the updated original's bytes in place).
// Returns how many such copies were handled.
std::size_t RememberDeclined(const Plan& a_plan);

struct Report
{
    std::size_t done{ 0 };
    std::size_t converted{ 0 };   // Restore: of done, archives without a backup converted back to zlib
    std::size_t failed{ 0 };
    std::size_t skipped{ 0 };     // changed since planning (no longer needs it, now a hard link): left as it is
    std::size_t vortexDone{ 0 };  // of done: copies written into the Vortex mod that Vortex must deploy
    // Of done: Vortex copies the game folder already links, written into that
    // same file (the game has them at once; nothing to do in Vortex).
    std::size_t updatedInPlace{ 0 };
    // Restore: of converted, copies in our Vortex mod that Vortex deploys, converted back in that file
    // (Vortex keeps its link); the mod itself is left for the player to remove in Vortex.
    std::size_t vortexCopies{ 0 };
    // Restore: our Vortex mod still holds copies; the player removes it in Vortex and deploys.
    bool vortexModLeft{ false };
    bool cancelled{ false };
    bool lowSpace{ false };          // stopped because the next archive no longer fit on the disk
    std::uint64_t freeAtStop{ 0 };   // free bytes on that volume when it stopped
    std::filesystem::path lowSpaceDir;  // a folder on that volume
    std::uint64_t bytesBefore{ 0 };
    std::uint64_t bytesAfter{ 0 };
    std::filesystem::path zipFile;      // kZipCopies: the zip written; empty when none was finished
    std::vector<std::string> messages;  // per-archive failures and notes
};

// a_index/a_count: archive position; a_done/a_total: stored bytes in it.
using Progress = std::function<void(std::size_t a_index, std::size_t a_count,
    const std::string& a_archive, std::uint64_t a_done, std::uint64_t a_total)>;

// Repacks every candidate: toRepack in place (or into the MO2 mod), then
// toVortexMod into the Vortex mod. An archive that fails in a way that repeats
// is recorded in not-repacked.txt (and an older MO2 copy of it removed, so the
// updated original is used). Stops between archives when a_cancel is set, and
// (lowSpace) when free space no longer covers the next archive plus the
// reserve: other programs share the disk, so it is checked before each one.
// Archives already done stay repacked and remain readable. Each run appends
// to repack.log in the tool folder (MO2: in the mod folder).
Report Apply(const Plan& a_plan, Mode a_mode, unsigned a_threads,
    const Progress& a_progress = {}, const std::atomic<bool>* a_cancel = nullptr);

// Finishes or rolls back steps interrupted mid-archive. Returns notes.
std::vector<std::string> Recover(const std::filesystem::path& a_dataDir);

// Puts every repacked archive in a_dataDir back into the game's zlib form:
// the backed-up original where there is one, otherwise a converted copy
// (every file inside identical). Archives updated since (a newer zlib
// version) are never overwritten by an old backup. Mod archives repacked in
// place under MO2 (mods-repacked.txt) are converted back at their real paths.
// Under MO2 (a_mo2Mod set: the tool runs inside the virtual file system) the
// game's own archives are only those repacked.txt records, through Data with
// the new copy staged outside it, and the copies in a_mo2Mod are removed too.
Report Restore(const std::filesystem::path& a_dataDir, unsigned a_threads, const Progress& a_progress = {},
    const std::atomic<bool>* a_cancel = nullptr, const std::filesystem::path& a_mo2Mod = {});
// Archives repacked in place under MO2 and not restored since (repacked.txt
// and mods-repacked.txt): a restore under MO2 has these to convert back.
[[nodiscard]] std::size_t RepackedInPlaceUnderMo2(const std::filesystem::path& a_dataDir);

// MO2: removes Faster Archives' archives and files from the mod folder.
Report RestoreMo2(const std::filesystem::path& a_outputDir);

// The repack tool names itself: WriteRestoreInstructions() then also puts a
// copy of it into the tool folder with "Restore archives.cmd", which restores
// every repacked archive on a double-click, also after Faster Archives is removed.
void SetRestoreTool(const std::filesystem::path& a_tool);
[[nodiscard]] std::filesystem::path RestoreToolFor(const std::filesystem::path& a_dataDir);
[[nodiscard]] std::filesystem::path RestoreScriptFor(const std::filesystem::path& a_dataDir);

// Writes "How to restore.txt" into the tool folder (MO2: into the mod folder).
// a_restoreCommand is shown verbatim.
void WriteRestoreInstructions(const Plan& a_plan, Mode a_mode, const std::string& a_restoreCommand);

// Tests: replaces the free-space query (nullptr restores the real one).
void SetFreeSpaceProbe(std::uint64_t (*a_probe)(const std::filesystem::path&));
// Tests: replaces MO2's real-location lookup of an archive (nullptr restores
// Mo2Env::RealPath); without MO2's virtual Data folder every file is real.
void SetRealPathProbe(std::filesystem::path (*a_probe)(const std::filesystem::path&));
// Tests: replaces the volume lookup (which folders share a drive); nullptr restores the real one.
void SetVolumeProbe(std::wstring (*a_probe)(const std::filesystem::path&));
// kZipCopies: the zip a run saves in a_dir, "Faster Archives - Repacked.zip", or "... 2.zip" and so on when
// that name is taken (an earlier zip, installed or not).
[[nodiscard]] std::filesystem::path ZipPathFor(const std::filesystem::path& a_dir);
// Tests: files and offsets from this size on get ZIP64 records (otherwise from 4 GiB), so small zips use them.
void SetZip64From(std::uint64_t a_bytes);

// Removes the copies of a_plan.orphanedCopies and disabledCopies, what the game
// sees of them in Data, and their records. Returns a line for the log per copy.
std::vector<std::string> RemoveLeftoverCopies(const Plan& a_plan);
}  // namespace RepackJob
