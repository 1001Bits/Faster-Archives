#pragma once

// First-start repack flow: choose backup or replace (a way that keeps the
// originals then asks where: the default place, or a folder the player picks
// on any drive), confirm with the restore instructions, run the repack with
// progress, show the result. Every page before the repack can be cancelled;
// nothing changes then.
// Blocks the calling thread until the user is done. Run by the repack tool
// (FasterArchivesTool.exe --dialog), which the plugin starts before the game opens
// its archives.

#include "RepackJob.h"

#include <optional>
#include <string>

namespace RepackDialog
{
enum class Action
{
    kCancelled,  // closed before repacking (also when nothing fits on the disk); nothing changed
    kRepacked,   // ran (report says how many succeeded, failed or were left after a stop)
};

struct Result
{
    Action action{ Action::kCancelled };
    // kCancelled with "Don't offer these again": these archives are left out
    // until they change. Cancel alone only puts the offer off to the next start.
    bool declined{ false };
    // false: the player chose to repack only the game's own archives and to
    // leave the archives of their mods (MO2 or Vortex) as they are.
    bool modArchives{ true };
    RepackJob::Mode mode{ RepackJob::Mode::kBackup };
    // The backup folder in effect (the default one, or the one the player picked
    // with "Browse" on the "where" page): remembered when the mode used it.
    std::filesystem::path backupDir;
    std::filesystem::path zipDir;  // kZipCopies: the folder the zip went to
    RepackJob::Report report;
};

// a_restoreCommand: shown in the warning and written to "How to restore.txt".
// A plan with an outputDir runs the Mod Organizer 2 flow: one page with the
// ways to repack (copies, the game's own in place, everything in place, the
// game's own only) as radio buttons. With a_remembered (the user chose
// before) the dialog opens on a short "repack these too?" confirmation; the
// earlier choice can still be changed from there.
Result RunFirstStart(const RepackJob::Plan& a_plan, unsigned a_threads, const std::wstring& a_restoreCommand,
    std::optional<RepackJob::Mode> a_remembered = std::nullopt);

// Sentence shown on the result page about what happens next (default: none).
void SetClosingNote(const std::wstring& a_note);
// What Cancel does, shown on the offer pages (default: asked again on the next
// start). The repack tool adds what happens to the game, which has closed.
void SetCancelNote(const std::wstring& a_note);

// MO2: the repacked copies exist but the mod is not enabled, or not last.
void ShowMo2EnableReminder(const RepackJob::Plan& a_plan);

// Vortex: the repacked copies exist but Vortex does not deploy them (yet).
void ShowVortexEnableReminder(const RepackJob::Plan& a_plan);
// Another mod manager: the zip made before is not installed yet (Plan::awaitingInstall).
void ShowZipInstallReminder(const RepackJob::Plan& a_plan);

// Restores every repacked archive (RepackJob::Restore) with a progress window
// that cannot be closed mid-archive. Blocks until done. a_mo2Mod: run under
// Mod Organizer, whose mod folder holds our copies (removed too).
RepackJob::Report RunRestore(const std::filesystem::path& a_dataDir, unsigned a_threads,
    const std::filesystem::path& a_mo2Mod = {});
}  // namespace RepackDialog
