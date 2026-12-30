#pragma once

// First-start repack flow: choose backup or replace, confirm with the restore
// instructions, run the repack with progress, show the result. Every page
// before the repack can be cancelled; nothing changes then.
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
    RepackJob::Report report;
    // The backup folder in effect (the player may have chosen one): remembered when the mode used it.
    std::filesystem::path backupDir;
};

// a_restoreCommand: shown in the warning and written to "How to restore.txt".
// A plan with an outputDir runs the Mod Organizer 2 flow: a single "create the
// mod" confirmation, originals untouched. With a_remembered (the user chose
// before) the dialog opens on a short "repack these too?" confirmation; the
// earlier choice can still be changed from there.
Result RunFirstStart(const RepackJob::Plan& a_plan, unsigned a_threads, const std::wstring& a_restoreCommand,
    std::optional<RepackJob::Mode> a_remembered = std::nullopt);

// Sentence shown on the result page about what happens next (default: none).
void SetClosingNote(const std::wstring& a_note);
// What Cancel does, shown on the offer pages (default: asked again next start).
// The repack tool adds what happens to the game, which has closed.
void SetCancelNote(const std::wstring& a_note);

// MO2: the repacked copies exist but the mod is not enabled, or not last.
void ShowMo2EnableReminder(const RepackJob::Plan& a_plan);

// Vortex: the repacked copies exist but Vortex does not deploy them (yet).
void ShowVortexEnableReminder(const RepackJob::Plan& a_plan);

// Puts the backed-up originals back with a progress window that cannot be
// closed mid-archive. Blocks until done.
// a_insideOnly: only the archives repacked inside the mods (under MO2).
RepackJob::Report RunRestore(const std::filesystem::path& a_dataDir, bool a_insideOnly = false);
}  // namespace RepackDialog
