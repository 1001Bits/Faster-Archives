#include "RepackDialog.h"

#include "Mo2Env.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <fstream>
#include <mutex>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>
#include <CommCtrl.h>
#include <ShObjIdl.h>  // the folder picker for the backup folder
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uuid.lib")
#ifdef FA_DIALOG_ART  // the repack tool: the picture on the offer pages
#    include <wincodec.h>
#endif

// Task dialogs live in Common Controls 6, which a DLL only gets through its own
// manifest (embedded as resource 2) activated around the call.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' " \
    "version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace RepackDialog
{
namespace
{
using RepackJob::Mode;

constexpr const wchar_t* kTitle = L"Faster Archives";
constexpr const wchar_t* kIniHint = L"Data\\F4SE\\Plugins\\FasterArchives.ini";
constexpr int kBackupButton = 101;
constexpr int kReplaceButton = 102;
constexpr int kZipButton = 103;  // another mod manager: copies in a zip
constexpr int kRepackButton = 201;
constexpr int kBackButton = 202;
constexpr int kChangeButton = 204;
constexpr int kNeverButton = 205;
// A way that keeps the originals asks next where they go (the "where" page):
constexpr int kNextButton = 206;
constexpr int kWhereNextButton = 207;
constexpr int kWhereDefaultRadio = 501;  // the default place: the Faster Archives folder's Backup, or our mod
constexpr int kWhereBrowseRadio = 502;   // a folder the player picks next with the Windows folder picker, on any drive
constexpr int kWhereVortexRadio = 503;   // Vortex: every archive, the game's own too, as copies in our Vortex mod
constexpr int kWayFirstRadio = 401;  // MO2 and Vortex: the ways to repack, 401 + index into State::ways
constexpr int kStopButton = 301;
constexpr int kProgressRange = 1000;

using TaskDialogIndirectFn = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);

std::wstring g_closingNote;
std::wstring g_cancelNote = L"Cancel leaves them as they are for now; Faster Archives asks again the next time you "
                            L"start the game.";
// The way to turn the offer down for good (until the archives change).
constexpr const wchar_t* kNeverLabel = L"Don't offer these again";
constexpr const wchar_t* kNeverLink = L"Don't offer these again\nLeaves them as they are until a mod or game update "
                                      L"changes them.";
constexpr const wchar_t* kNeverNote = L"\"Don't offer these again\" leaves them as they are until a mod or game "
                                      L"update changes them.";

std::wstring Wide(const std::string& a_utf8)
{
    if (a_utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& a_w)
{
    if (a_w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, a_w.data(), static_cast<int>(a_w.size()), nullptr, 0, nullptr, nullptr);
    std::string u(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, a_w.data(), static_cast<int>(a_w.size()), u.data(), n, nullptr, nullptr);
    return u;
}

// "1 archive", "3 archives"; a_what goes in front of the noun ("new or updated").
std::wstring Archives(std::size_t a_n, const wchar_t* a_what = L"")
{
    return std::format(L"{} {}{}archive{}", a_n, a_what, *a_what ? L" " : L"", a_n == 1 ? L"" : L"s");
}

std::wstring Drive(const std::filesystem::path& a_p)
{
    const auto root = a_p.root_name().wstring();
    return root.empty() ? a_p.wstring() : root;
}

// What the user does in Vortex after repacking into our Vortex mod.
std::wstring VortexSteps()
{
    return std::format(L"In Vortex: if the mod \"{}\" is not on the Mods page, close and reopen Vortex and choose Apply "
                       L"Changes when it reports mods changed on disk. Enable the mod and let it win its file conflicts: "
                       L"click its red lightning icon and set it to load after the other mods, or right-click it, choose "
                       L"Manage File Conflicts and pick it for each archive. Then deploy (Vortex also does this by itself "
                       L"when it starts the game). It is used from the next start of the game.",
        Mo2Env::kModName);
}

// Only the game with Faster Archives reads LZ4 in a Fallout 4 archive (the format has no LZ4 flag):
// tools with their own archive reader fail on repacked archives (tested with BSArch and Archive2).
constexpr const wchar_t* kToolsNote = L"Modding tools that unpack archives themselves, such as xEdit, xLODGen, "
                                      L"DynDOLOD, Archive2, the Creation Kit and BodySlide's previews, cannot read "
                                      L"repacked archives or repacked .csg geometry files.";

// A downgraded game (1.10, while Steam ships 1.11): Steam's file check would
// update it, so it cannot bring the game's original archives back.
bool Downgraded(const RepackJob::Plan& a_plan)
{
    return RepackJob::GameVersionAt(a_plan.dataDir).rfind("1.10.", 0) == 0;
}

// Where the originals are kept, and what that means for keeping the folder.
std::wstring KeptNote(const RepackJob::Plan& a_plan)
{
    // The default folder is in the game folder, except under Mod Organizer (beside its mods folder).
    const bool inGameFolder = a_plan.toolDir == a_plan.dataDir.parent_path() / L"Faster Archives";
    return L"Your originals will be kept in " + a_plan.backupDir.wstring() + L"; restoring puts them back." +
           (a_plan.CustomBackup() ? L" Keep that folder, and its drive connected, until you have restored."
            : inGameFolder        ? L" That folder is inside the game folder, so uninstalling the game deletes it too."
                                  : L" Keep that folder until you have restored.");
}

// How to restore, for every way that replaces archives. Short: the first page shows it under the ways and must fit
// beside the picture without scrolling (How to restore.txt has the rest).
std::wstring RestoreNote(const RepackJob::Plan& a_plan, bool a_mo2)
{
    return L"The game reads repacked archives only with Faster Archives installed. Restore them before you disable or "
           L"remove Faster Archives, and when a game update stops F4SE from loading: double-click \"Restore "
           L"archives.cmd\" in " + a_plan.toolDir.wstring() + L" (see How to restore.txt there), or set "
           L"bRestoreArchives=1 in " + std::wstring(kIniHint) +
           (a_mo2 ? L" and start the game once from Mod Organizer.\n\n" : L" and start the game once through F4SE.\n\n") +
           kToolsNote + L" Restore first when you need them.";
}

// Restoring an archive whose original was not kept.
constexpr const wchar_t* kConvertedNote = L"Restoring converts them back to zlib with every file inside identical, but "
                                          L"tools that check the exact original files, such as downgrade patchers, will "
                                          L"not accept them.";

std::wstring Warning(const RepackJob::Plan& a_plan, Mode a_mode, const std::wstring& /*a_restore*/)
{
    if (a_mode == Mode::kZipCopies) {
        return L"After repacking, install the zip with " + a_plan.otherManager + L" as a new mod and give it the highest "
               L"priority, so its archives win over the originals. You can delete the zip afterwards.\n\n"
               L"The game reads the repacked copies only with Faster Archives installed. To undo, disable or remove "
               L"that mod, before you disable or remove Faster Archives. When you update a mod, delete its archives "
               L"from that mod: Faster Archives then offers the new ones.\n\n" + std::wstring(kToolsNote) +
               L" Disable that mod while you run them.\n\nThese instructions are saved to " +
               (a_plan.toolDir / L"How to restore.txt").wstring() + L".";
    }
    if (a_mode == Mode::kVortexCopies) {
        return VortexSteps() + L" Vortex keeps the game's original archives while it deploys the copies over them.\n\n"
               L"The game reads the repacked copies only with Faster Archives installed. To undo, remove that mod in "
               L"Vortex and deploy: Vortex puts the game's original archives back. Do that before you disable or remove "
               L"Faster Archives.\n\n" + std::wstring(kToolsNote) + L" Disable that mod and deploy while you run them.\n\n"
               L"These instructions are saved to " + (a_plan.toolDir / L"How to restore.txt").wstring() + L".";
    }
    const bool steam = RepackJob::IsSteamManaged(a_plan.dataDir);
    if (RepackJob::KeepsInFolder(a_mode)) {
        const bool vortex = RepackJob::VortexInPlace(a_mode);
        return std::wstring(vortex                                  ? L"The archives are replaced where they are, also in Vortex's staging folder. "
                            : RepackJob::SizesOf(a_plan, true).count ? L"The archives are replaced where they are, also in your mods' folders. "
                                                                     : L"The archives are replaced where they are. ") +
               RestoreNote(a_plan, !vortex) + L"\n\n" +
               (RepackJob::KeepsGameInFolder(a_mode)
                    ? KeptNote(a_plan)
                    : L"Your mods' originals will be kept in " + a_plan.backupDir.wstring() + L"; restoring puts them "
                      L"back. Keep that folder, and its drive connected, until you have restored. The game's own are not "
                      L"kept. " + kConvertedNote);
    }
    if (a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace || a_mode == Mode::kVortexInPlace) {
        const bool vortex = a_mode == Mode::kVortexInPlace;
        const bool copies = a_mode == Mode::kMo2GameInPlace && RepackJob::SizesOf(a_plan, true).count;
        std::wstring w =
            std::wstring(a_mode == Mode::kMo2InPlace
                             ? L"The originals are not kept: the game's own archives and your mods' archives are replaced "
                               L"in their folders. "
                         : vortex && !a_plan.toVortexMod.empty()
                             ? L"The originals are not kept: the game's own archives, and your Vortex mods' archives in "
                               L"Vortex's staging folder, are replaced. "
                             : L"The game's own archives are replaced, their originals are not kept. ") +
            RestoreNote(a_plan, !vortex) + L"\n\n" + kConvertedNote;
        if (a_mode == Mode::kMo2InPlace)
            w += L" Reinstalling a mod in Mod Organizer also restores its original archives.";
        if (vortex && !a_plan.toVortexMod.empty())
            w += L" Reinstalling a mod in Vortex also restores its original archives.";
        if (Downgraded(a_plan))
            w += L" Your game is downgraded: Steam's file check would update it, so it cannot bring the game's "
                 L"original archives back.";
        else if (steam)
            w += L" Steam's \"Verify integrity of game files\" restores Bethesda's original base game archives.";
        if (copies)
            w += std::wstring(L"\n\nYour mods' archives are repacked as copies into the new mod \"") + Mo2Env::kModName +
                 L"\": enable it in Mod Organizer and drag it to the bottom of the mod list. To undo, disable or delete "
                 L"it, before you remove Faster Archives.";
        return w;
    }
    if (a_mode == Mode::kMo2Mod) {
        return std::wstring(L"After repacking, in Mod Organizer: enable \"") + Mo2Env::kModName +
               L"\" and drag it to the bottom of the mod list so it overrides the original archives. "
               L"It is used from the next start of the game.\n\n"
               L"The game reads the repacked copies only with Faster Archives installed. To undo, disable or delete "
               L"that mod in Mod Organizer, and do that before you disable or remove Faster Archives.\n\n" +
               std::wstring(kToolsNote) + L" Disable that mod while you run them.\n\n"
               L"These instructions are saved in the mod folder.";
    }
    std::wstring w = RestoreNote(a_plan, false) + L"\n\n";
    if (a_mode == Mode::kBackup) {
        w += KeptNote(a_plan);
        if (steam)
            w += L" If Steam's file check or a game update puts an original archive back, Faster Archives offers to "
                 L"repack it on the next start.";
    } else {
        w += L"The originals will not be kept. " + std::wstring(kConvertedNote) +
             L" Reinstalling a mod restores its original archives.";
        if (steam)
            w += L" Steam's \"Verify integrity of game files\" restores Bethesda's original base game archives.";
    }
    if (!a_plan.toVortexMod.empty())
        w += std::wstring(L"\n\nCopies of your Vortex mods' archives go into a new Vortex mod \"") + Mo2Env::kModName +
             L"\"; when the repack is done, Faster Archives shows how to enable it in Vortex. To undo, disable or remove "
             L"that mod in Vortex, before you remove Faster Archives.";
    return w;
}

constexpr const wchar_t* kOfferTitle = L"Faster Archives has detected unconverted archives";
constexpr std::size_t kListed = 12;  // archives named in the text; the rest under "Show all archives"

// "0.8 MB", "205 MB", "1.4 GB".
std::wstring Size(std::uint64_t a_bytes)
{
    const double mb = a_bytes / 1048576.0;
    if (mb < 10) return std::format(L"{:.1f} MB", mb);
    if (mb < 1024) return std::format(L"{:.0f} MB", mb);
    return std::format(L"{:.1f} GB", mb / 1024);
}

// The first a_count archives to repack, one per line, each after a line break.
std::wstring ArchiveLines(const RepackJob::Plan& a_plan, std::size_t a_count)
{
    std::wstring lines;
    for (std::size_t i = 0; i < a_count && i < a_plan.Count(); ++i) {
        const auto& c = a_plan.At(i);
        lines += std::format(L"\n\x2022 {} ({})", c.path.filename().wstring(), Size(c.info.fileSize));
    }
    return lines;
}

// What the plan offers: how many, their size and their names.
std::wstring OfferSummary(const RepackJob::Plan& a_plan)
{
    const auto n = a_plan.Count();
    auto text = std::format(L"{}{} {} unoptimised:{}", Archives(n), a_plan.loadOrderKnown ? L" in your load order" : L"",
        n == 1 ? L"is" : L"are", ArchiveLines(a_plan, kListed));
    if (n > kListed)
        text += std::format(L"\n\x2022 and {} more", n - kListed);
    const auto r = a_plan.replaced.size();
    const wchar_t* why = L"for example by a mod manager, Steam's file check or a modlist update.";
    if (r && n == 1)
        text += std::format(L"\n\nIt was repacked before and has since been replaced by its original, {}", why);
    else if (r && r == n)
        text += std::format(L"\n\nThey were repacked before and have since been replaced by their originals, {}", why);
    else if (r)
        text += std::format(L"\n\n{} of them {} repacked before and {} since been replaced by the original, {}", r,
            r == 1 ? L"was" : L"were", r == 1 ? L"has" : L"have", why);
    return text;
}

// Mixed plans: which archives go into the Vortex mod instead.
std::wstring VortexNote(const RepackJob::Plan& a_plan)
{
    const auto v = a_plan.toVortexMod.size();
    if (!v || a_plan.toRepack.empty())
        return {};
    return std::format(L"\n\n{} of them {} from your Vortex mods: {} repacked into a new Vortex mod \"{}\", and "
                       L"your mods stay untouched. The choice below is for the other {}.",
        v, v == 1 ? L"comes" : L"come", v == 1 ? L"it is" : L"those are", Mo2Env::kModName,
        Archives(a_plan.toRepack.size()));
}

// "D:" for a volume root ("d:\\").
std::wstring DriveName(const std::wstring& a_volume)
{
    if (a_volume.size() >= 2 && a_volume[1] == L':')
        return std::wstring(1, static_cast<wchar_t>(std::towupper(a_volume[0]))) + L":";
    return a_volume;
}

// What a way costs: the disk space it uses afterwards. With the backup folder on another drive, the
// originals' share there is named apart.
std::wstring Capitalized(std::wstring a_s)
{
    if (!a_s.empty()) a_s[0] = static_cast<wchar_t>(std::towupper(a_s[0]));
    return a_s;
}

std::wstring Space(const RepackJob::Plan& a_p, Mode a_m)
{
    const auto after = a_p.FinalGrowth(a_m);
    const auto more = [](std::int64_t a_bytes) {
        return std::format(L"about {} more disk space", Size(static_cast<std::uint64_t>((std::max)(a_bytes, std::int64_t{ 0 }))));
    };
    if (a_p.UsesBackupFolder(a_m) && a_p.BackupElsewhere(a_m)) {
        const auto backups = a_p.BackupBytes(a_m);
        return std::format(L"{}, and the originals' {} on {}", more(after - static_cast<std::int64_t>(backups)),
            Size(backups), Drive(a_p.backupDir));
    }
    return more(after);
}

// Shown only when a disk is too full: how much more must be freed, and where.
std::wstring NoRoomNote(const RepackJob::Plan& a_plan, Mode a_mode)
{
    std::wstring note;
    if (!a_plan.FolderNeeds(a_mode).empty()) {  // the originals kept in the backup folder: every drive involved
        for (const auto& [volume, more] : a_plan.FolderShortages(a_mode))
            note += std::format(L"\n\nDrive {} needs {} more free space.", DriveName(volume), Size(more));
        return note;
    }
    if (const auto need = a_plan.NeededBytes(a_mode); a_plan.freeBytes < need)
        note += std::format(L"\n\nDrive {} needs {} more free space.",
            Drive(RepackJob::IsMo2(a_mode) ? a_plan.outputDir
                  : a_plan.toRepack.empty() ? a_plan.vortexModDir
                                            : a_plan.dataDir),
            Size(need - a_plan.freeBytes));
    if (const auto need = a_plan.GameNeededBytes(a_mode); a_plan.gameFreeBytes < need)
        note += std::format(L"\n\nDrive {} needs {} more free space for the game's own archives.",
            Drive(a_plan.dataDir), Size(need - a_plan.gameFreeBytes));
    if (a_plan.vortexOtherDrive && !a_plan.toVortexMod.empty() && a_plan.vortexFreeBytes < a_plan.VortexNeededBytes())
        note += std::format(L"\n\nDrive {} needs {} more free space for the Vortex mod.",
            Drive(a_plan.vortexModDir), Size(a_plan.VortexNeededBytes() - a_plan.vortexFreeBytes));
    return note;
}

// More archives than the text names: the full list under "Show all archives".
// The task dialog lays out its collapsed "Show all archives" text as well, and
// cannot scroll: a few thousand lines overflow its height (a window 0 px high,
// or none at all). Longer lists show this many lines, and the dialog names a
// text file holding all of them.
constexpr std::size_t kMaxLines = 40;

std::wstring Bounded(const std::vector<std::wstring>& a_lines, const std::filesystem::path& a_file, bool a_bullets)
{
    const wchar_t* bullet = a_bullets ? L"\x2022 " : L"";
    std::wstring text;
    for (std::size_t i = 0; i < a_lines.size() && i < kMaxLines; ++i)
        text += (i ? L"\n" : L"") + std::wstring(bullet) + a_lines[i];
    if (a_lines.size() <= kMaxLines)
        return text;
    std::error_code ec;
    std::filesystem::create_directories(a_file.parent_path(), ec);
    std::ofstream out(a_file, std::ios::binary | std::ios::trunc);
    for (const auto& line : a_lines) out << Narrow(line) << "\r\n";
    out.close();
    const auto more = a_lines.size() - kMaxLines;
    return text + (out ? std::format(L"\n{}and {} more, all listed in {}", bullet, more, a_file.wstring())
                       : std::format(L"\n{}and {} more", bullet, more));
}

// Every archive the plan offers, for "Show all archives".
std::wstring AllArchives(const RepackJob::Plan& a_plan)
{
    std::vector<std::wstring> lines;
    for (std::size_t i = 0; i < a_plan.Count(); ++i) {
        const auto& c = a_plan.At(i);
        lines.push_back(std::format(L"{} ({})", c.path.filename().wstring(), Size(c.info.fileSize)));
    }
    return Bounded(lines, a_plan.toolDir / L"Offered archives.txt", true);
}

void ListAll(const std::wstring& a_all, TASKDIALOGCONFIG& a_c)
{
    if (a_all.empty())
        return;
    a_c.pszExpandedInformation = a_all.c_str();
    a_c.pszCollapsedControlText = L"Show all archives";
    a_c.pszExpandedControlText = L"Hide the list";
}

std::wstring HardLinkNote(const RepackJob::Plan& a_plan)
{
    std::wstring note;
    if (const auto n = a_plan.hardLinked.size())
        note += n == 1 ? std::wstring(L"\n\n1 archive is a hard link shared with another folder and stays as it is.")
                       : std::format(L"\n\n{} archives are hard links shared with another folder and stay as they are.", n);
    if (const auto n = a_plan.vortexDeployed.size())
        note += n == 1 ? std::wstring(L"\n\n1 archive was moved into Data by Vortex and stays as it is.")
                       : std::format(L"\n\n{} archives were moved into Data by Vortex and stay as they are.", n);
    return note;
}

enum class Page
{
    kChoice,
    kWays,   // MO2 and Vortex: the ways to repack (radio buttons), one size whichever is selected
    kWhere,  // where the originals are kept: the default place, or a folder the player picks
    kConfirm,
    kProgress,
    kDone,
};

struct State
{
    Page page{ Page::kChoice };
    const RepackJob::Plan* plan{ nullptr };
    unsigned threads{ 1 };
    std::wstring restoreCommand;
    Result result;

    // Page text must outlive navigation.
    std::wstring choiceContent, backupNote, replaceNote, zipNote, confirmTitle, confirmContent, warning;
    std::wstring allArchives;  // every archive, when there are more than the text names
    std::wstring allArchivesGame;  // the same without the Vortex mods' archives (modChoice)
    std::wstring doneTitle, doneContent, doneDetails;
    TASKDIALOG_BUTTON choiceButtons[3]{};
    TASKDIALOG_BUTTON confirmButtons[4]{};
    TASKDIALOG_BUTTON stopButton[1]{};
    TASKDIALOGCONFIG choice{}, confirm{}, progress{}, done{};
    // The "where" page: shown after a way that keeps the originals (kBackup, kMo2Mod) is chosen.
    TASKDIALOGCONFIG where{};
    TASKDIALOG_BUTTON whereRadios[3]{};
    TASKDIALOG_BUTTON whereButtons[2]{};
    std::wstring whereDefault, whereBrowse, whereContent;
    bool browseChosen{ false };  // "Browse for a folder" is selected
    bool vortexChosen{ false };  // "In a new Vortex mod" is selected (kVortexCopies)
    std::wstring whereVortex;
    Mode whereFor{ Mode::kBackup };  // the way it was opened for; its default
    bool wayChosen{ false };  // past the ways page: the confirmation of the way chosen
    bool viaWhere{ false };   // the confirmation came from the "where" page (Back returns there)
    bool acked{ false };      // the ways page's "I understand" is ticked
    bool confirmArt{ false }; // the confirm page is a first page (the short "as you chose before"): the picture shows
    std::vector<std::wstring> wayWarnings;  // the ways page: the undo and restore notes of each way
    std::filesystem::path lastFolder;  // the folder picked last (or remembered): where the folder picker opens
    bool enoughSpace{ false };
    bool anyModeFits{ false };
    bool needAck{ true };  // the confirm page waits for the "I understand" tick
    bool vortexOnly{ false };  // every archive goes into the Vortex mod: no backup/replace choice
    bool zipOnly{ false };     // another mod manager: every archive only as a copy in a zip
    // The plan offers the game's own archives and Vortex mods' archives: a tick
    // box chooses whether the Vortex mods' archives are copied too. plan then
    // points at full or at gameOnly.
    bool modChoice{ false };
    bool withMods{ true };
    const RepackJob::Plan* full{ nullptr };  // ownFull
    RepackJob::Plan ownFull;  // the offered plan, with the backup folder the player chooses
    RepackJob::Plan gameOnly;
    std::wstring modChoiceText;
    // MO2 and Vortex: the ways to repack (copies, in place, the game's own only), one radio button each.
    struct Way
    {
        Mode mode;
        bool withMods;
        int rank;  // preselection: the lowest that fits (originals kept first, "keep nothing" last)
        std::wstring text;
    };
    std::vector<Way> ways;
    std::size_t wayChoice{ 0 };
    TASKDIALOG_BUTTON radios[6]{};

    std::thread worker;
    std::atomic<bool> cancel{ false };
    std::atomic<bool> finished{ false };
    std::atomic<std::size_t> index{ 0 };
    std::atomic<std::uint64_t> archiveDone{ 0 };
    std::atomic<std::uint64_t> archiveTotal{ 1 };
    std::mutex nameMtx;
    std::wstring currentName;
    std::uint64_t totalWeight{ 1 };

    bool restoring{ false };  // the progress pages run Restore() instead of Apply()
    std::filesystem::path restoreDir;
    std::filesystem::path restoreMo2;  // a restore under MO2: our mod folder, whose copies go too
    std::atomic<std::size_t> count{ 1 };
};

HRESULT CALLBACK Callback(HWND a_hwnd, UINT a_msg, WPARAM a_wp, LPARAM, LONG_PTR a_ref);

// "Also repack the ... from your Vortex mods" ticked or unticked: every later
// page and the repack itself use the plan with or without them, and the choice
// page shows the box as it was left when the player comes back to it.
void SetWithMods(State& s, bool a_with)
{
    s.withMods = a_with;
    s.plan = a_with ? s.full : &s.gameOnly;
    s.result.modArchives = a_with;
    if (a_with)
        s.choice.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
    else
        s.choice.dwFlags &= ~TDF_VERIFICATION_FLAG_CHECKED;
}

// The ways to repack under MO2 or Vortex, from the most disk space (every original kept) to the least, each
// with what it costs: the disk space it uses afterwards. A way that keeps the originals asks next where.
void BuildWays(State& s)
{
    const auto& plan = *s.full;
    s.ways.clear();
    if (plan.outputDir.empty() && !plan.toVortexMod.empty()) {
        // Vortex: the game's own archives are backed up or replaced in Data, the
        // mods' copied into our Vortex mod or replaced in Vortex's staging folder.
        const auto vortexCount = plan.toVortexMod.size();
        if (s.modChoice) {
            const auto& g = s.gameOnly;
            s.ways = {
                { Mode::kBackup, true, 0,
                    std::format(L"Everything, keep all originals\n{}; the game's own backed up, copies of your Vortex "
                                L"mods' in a new Vortex mod; {}",
                        Archives(plan.Count()), Space(plan, Mode::kBackup)) },
                { Mode::kReplace, true, 1,
                    std::format(L"Everything, keep your mods' originals\nThe game's own archives are replaced ({}), your "
                                L"Vortex mods' are copied ({}); {}",
                        Archives(plan.toRepack.size()), Archives(vortexCount), Space(plan, Mode::kReplace)) },
                { Mode::kVortexInPlace, true, 4,
                    std::format(L"Everything, keep nothing\n{} replaced in place, also in Vortex's staging folder; {}. "
                                L"Restore before removing Faster Archives or running modding tools",
                        Archives(plan.Count()), Space(plan, Mode::kVortexInPlace)) },
                { Mode::kBackup, false, 2,
                    std::format(L"Only the game's own archives, keep the originals (less speed-up)\n{}; backed up, {}; "
                                L"your mods' archives will not be changed",
                        Archives(g.Count()), Space(g, Mode::kBackup)) },
                { Mode::kReplace, false, 3,
                    std::format(L"Only the game's own archives, replace them (less speed-up)\n{} replaced in place, "
                                L"{}; your mods' archives will not be changed",
                        Archives(g.Count()), Space(g, Mode::kReplace)) },
            };
        } else if (s.vortexOnly) {  // only archives of Vortex mods: copies or in place
            s.ways = {
                { Mode::kBackup, true, 0,
                    std::format(L"Keep the originals\n{}; copies in a new Vortex mod, {}", Archives(vortexCount),
                        Space(plan, Mode::kBackup)) },
                { Mode::kVortexInPlace, true, 4,
                    std::format(L"Replace the originals\n{} replaced in place in Vortex's staging folder; {}. Restore "
                                L"before removing Faster Archives or running modding tools",
                        Archives(vortexCount), Space(plan, Mode::kVortexInPlace)) },
            };
        }
    }
    if (!plan.outputDir.empty()) {
        const auto game = RepackJob::SizesOf(plan, false);
        const auto modArchives = RepackJob::SizesOf(plan, true);
        if (s.modChoice) {
            const auto& g = s.gameOnly;
            s.ways = {
                { Mode::kMo2Mod, true, 0,
                    std::format(L"Everything, keep all originals\n{}; copies in a new mod, {}", Archives(plan.Count()),
                        Space(plan, Mode::kMo2Mod)) },
                { Mode::kMo2GameInPlace, true, 1,
                    std::format(L"Everything, keep your mods' originals\nThe game's own archives are replaced ({}), your "
                                L"mods' are copied ({}); {}",
                        Archives(game.count), Archives(modArchives.count), Space(plan, Mode::kMo2GameInPlace)) },
                { Mode::kMo2InPlace, true, 4,
                    std::format(L"Everything, keep nothing\n{} replaced in place, also in your mods' folders; {}. "
                                L"Restore before removing Faster Archives or running modding tools",
                        Archives(plan.Count()), Space(plan, Mode::kMo2InPlace)) },
                { Mode::kMo2Mod, false, 2,
                    std::format(L"Only the game's own archives, keep the originals (less speed-up)\n{}; copies, {}; "
                                L"your mods' archives will not be changed",
                        Archives(g.Count()), Space(g, Mode::kMo2Mod)) },
                { Mode::kMo2InPlace, false, 3,
                    std::format(L"Only the game's own archives, replace them (less speed-up)\n{} replaced in place, "
                                L"{}; your mods' archives will not be changed",
                        Archives(g.Count()), Space(g, Mode::kMo2InPlace)) },
            };
        } else {  // only the game's own archives, or only the mods': copies or in place
            s.ways = {
                { Mode::kMo2Mod, true, 0,
                    std::format(L"Keep the originals\n{}; copies in a new mod, {}", Archives(plan.Count()),
                        Space(plan, Mode::kMo2Mod)) },
                { Mode::kMo2InPlace, true, 4,
                    std::format(L"Replace the originals\n{} replaced in place{}; {}. Restore before removing Faster "
                                L"Archives or running modding tools",
                        Archives(plan.Count()), modArchives.count ? L" in your mods' folders" : L"",
                        Space(plan, Mode::kMo2InPlace)) },
            };
        }
    }
}

// A way that keeps original files (the game's or the mods'): next, the "where" page asks where they go.
bool AsksWhere(const State& s, Mode a_mode)
{
    const auto& p = *s.plan;
    return a_mode == Mode::kMo2Mod || a_mode == Mode::kBackup ||
           (a_mode == Mode::kMo2GameInPlace && RepackJob::SizesOf(p, true).count) ||  // the mods' originals kept
           (a_mode == Mode::kReplace && !p.toVortexMod.empty());                       // the Vortex mods' originals kept
}

// "Browse" on the "where" page: the way a_default becomes, with the originals it keeps in the folder picked.
// Under MO2, and for Vortex mods' archives, the archives are then replaced where they are.
Mode FolderModeFor(const State& s, Mode a_default)
{
    switch (a_default) {
    case Mode::kMo2Mod: return Mode::kMo2InPlaceBackup;
    case Mode::kMo2GameInPlace: return Mode::kMo2ModsBackup;
    case Mode::kReplace: return Mode::kVortexModsBackup;
    case Mode::kZipCopies: return Mode::kZipCopies;  // the zip in the folder picked
    default: return s.plan->toVortexMod.empty() ? Mode::kBackup : Mode::kVortexInPlaceBackup;
    }
}

// The default backup folder (Backup in the Faster Archives folder) for both plans: the "where" page and the
// ways start from it; "Browse" replaces it.
void ResetBackupFolder(State& s)
{
    s.ownFull.backupDir = RepackJob::BackupDirFor(s.ownFull.dataDir);
    s.gameOnly.backupDir = s.ownFull.backupDir;
    s.ownFull.zipDir = s.ownFull.toolDir;
    s.gameOnly.zipDir = s.ownFull.zipDir;
}

// The plain choice page's "Back up the originals": what it costs, and where they go.
void SetBackupNote(State& s)
{
    auto space = Space(*s.full, Mode::kBackup);
    if (!space.empty()) space[0] = static_cast<wchar_t>(std::towupper(space[0]));
    s.backupNote = std::format(L"Back up the originals\n{}. Next you choose where to keep them: the default folder, or "
                               L"one of your own on any drive. You can put them back at any time.",
        space);
    s.choiceButtons[0] = { kBackupButton, s.backupNote.c_str() };
}

// The first page under another mod manager: its one way, copies in a zip.
void SetZipNote(State& s)
{
    s.zipNote = std::format(L"Copies in a zip for {}\n{}. You install the zip as a mod; your files stay as they are.",
        s.full->otherManager, Capitalized(Space(*s.full, Mode::kZipCopies)));
    s.choiceButtons[0] = { kZipButton, s.zipNote.c_str() };
}

// "Choose backup folder...": the Windows folder picker, starting in the current backup folder. A drive's
// root gets a folder of its own for the backups. True when the player chose a folder that can hold them;
// it then applies to both plans.
bool ChooseBackupFolder(State& s, HWND a_owner)
{
    const bool zip = s.whereFor == Mode::kZipCopies;  // the folder for the zip, not for originals
    std::filesystem::path chosen;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog* picker = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
        DWORD options = 0;
        picker->GetOptions(&options);
        picker->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        picker->SetTitle(zip ? L"Choose where Faster Archives saves the zip"
                             : L"Choose where Faster Archives keeps your original archives");
        picker->SetOkButtonLabel(L"Use this folder");
        std::error_code ec;
        auto start = !s.lastFolder.empty() ? s.lastFolder : zip ? s.full->zipDir : s.full->backupDir;
        while (start.has_relative_path() && !std::filesystem::is_directory(start, ec)) start = start.parent_path();
        IShellItem* folder = nullptr;
        if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            picker->SetFolder(folder);
            folder->Release();
        }
        if (SUCCEEDED(picker->Show(a_owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(picker->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    chosen = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        picker->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    if (chosen.empty())
        return false;
    if (!chosen.has_relative_path())  // a drive: the backups (or the zip) get a folder of their own there
        chosen /= zip ? L"Faster Archives" : L"Fallout 4 Backup";
    if (const auto why = RepackJob::BackupFolderProblem(*s.full, chosen); !why.empty()) {
        const auto text = std::format(L"Faster Archives cannot {} in\n{}\n\n{}. Choose another folder, for example one "
                                      L"on another drive.",
            zip ? L"save the zip" : L"keep your original archives", chosen.wstring(), why);
        MessageBoxW(a_owner, text.c_str(), kTitle, MB_OK | MB_ICONWARNING);
        return false;
    }
    (zip ? s.ownFull.zipDir : s.ownFull.backupDir) = chosen;
    (zip ? s.gameOnly.zipDir : s.gameOnly.backupDir) = chosen;
    s.lastFolder = chosen;
    return true;
}

// The "where" page, for a way that keeps the originals (s.whereFor): the default place, or a folder the
// player picks on any drive. Each says what it means for that way.
void BuildWhere(State& s)
{
    ResetBackupFolder(s);
    const auto& p = *s.plan;
    const auto def = s.whereFor;
    const auto space = Space(p, def);
    if (def == Mode::kZipCopies) {
        s.whereDefault = std::format(L"Default location\nSaves \"{}\" in {}; {}",
            RepackJob::ZipPathFor(p.zipDir).filename().wstring(), p.zipDir.wstring(), space);
        s.whereBrowse = L"Browse for a folder\x2026\nAny folder on any drive, for example one with more free space";
    } else if (def == Mode::kMo2GameInPlace || def == Mode::kReplace) {  // the game's own replaced, the mods' originals kept
        const bool mo2 = def == Mode::kMo2GameInPlace;
        s.whereDefault = std::format(L"Default: in a new {}mod\nThe game's own archives are replaced; your mods' originals "
                                     L"stay where they are and repacked copies go into the new {}mod \"{}\", {}",
            mo2 ? L"" : L"Vortex ", mo2 ? L"" : L"Vortex ", Mo2Env::kModName, space);
        s.whereBrowse = std::format(L"Browse for a folder\x2026\nEvery archive is replaced where it is, also in {}; the "
                                    L"originals of your mods' archives are moved to a folder you choose, on any drive",
            mo2 ? L"your mods' folders" : L"Vortex's staging folder");
    } else if (def == Mode::kMo2Mod) {
        s.whereDefault = std::format(L"Default: in a new mod\nYour originals stay where they are; repacked copies go into "
                                     L"the new mod \"{}\", {}",
            Mo2Env::kModName, space);
        s.whereBrowse = std::format(L"Browse for a folder\x2026\nThe archives are replaced where they are{}, and their "
                                    L"originals are moved to a folder you choose, on any drive",
            RepackJob::SizesOf(p, true).count ? L", also in your mods' folders" : L"");
    } else if (FolderModeFor(s, def) == Mode::kVortexInPlaceBackup) {
        s.whereDefault = p.toRepack.empty()
            ? std::format(L"Default: in a new Vortex mod\nYour Vortex mods stay as they are; repacked copies go into the "
                          L"new Vortex mod \"{}\", {}",
                  Mo2Env::kModName, space)
            : std::format(L"Default location\nThe game's own originals are moved to {}, repacked copies of your Vortex "
                          L"mods' archives go into the new Vortex mod \"{}\"; {}",
                  p.backupDir.wstring(), Mo2Env::kModName, space);
        s.whereBrowse = std::format(L"Browse for a folder\x2026\nThe archives are replaced where they are{}, and their "
                                    L"originals are moved to a folder you choose, on any drive",
            p.toRepack.empty() ? L" in Vortex's staging folder" : L", also in Vortex's staging folder");
    } else {
        s.whereDefault = std::format(L"Default location\nMoves them to {}; {}", p.backupDir.wstring(), space);
        s.whereBrowse = L"Browse for a folder\x2026\nAny folder on any drive, for example one with more free space";
    }
    // Vortex: the game's own archives can go into the Vortex mod as copies too; nothing in the game folder changes.
    const bool vortexChoice = def == Mode::kBackup && !p.vortexModDir.empty() && !p.toRepack.empty();
    if (vortexChoice)
        s.whereVortex = std::format(L"In a new Vortex mod\n{} go into the new Vortex mod \"{}\" as copies; your game "
                                    L"files stay as they are, and Vortex puts them back when you remove the mod, {}",
            p.toVortexMod.empty() ? L"The game's archives" : L"All archives, the game's own too", Mo2Env::kModName,
            Space(p, Mode::kVortexCopies));
    if (!vortexChoice) s.vortexChosen = false;
    const bool fits = p.Fits(def);
    if (!fits && !(vortexChoice && s.vortexChosen)) s.browseChosen = true;  // no room in the default place: elsewhere
    s.whereContent = L"Choose one, then press Next. " + g_cancelNote;
    if (const auto note = NoRoomNote(p, def); !fits && note.size() > 2)  // after its leading blank line
        s.whereContent = note.substr(2) + L" Choose a folder on another drive, or free up space.\n\n" + g_cancelNote;
    UINT radios = 0;
    s.whereRadios[radios++] = { kWhereDefaultRadio, s.whereDefault.c_str() };
    if (vortexChoice) s.whereRadios[radios++] = { kWhereVortexRadio, s.whereVortex.c_str() };
    s.whereRadios[radios++] = { kWhereBrowseRadio, s.whereBrowse.c_str() };
    s.whereButtons[0] = { kWhereNextButton, L"Next" };
    s.whereButtons[1] = { kBackButton, L"Back" };

    auto& c = s.where;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = def == Mode::kZipCopies ? L"Where should the zip be saved?" : L"Where should your original archives be kept?";
    c.pszContent = s.whereContent.c_str();
    c.pRadioButtons = s.whereRadios;
    c.cRadioButtons = radios;
    c.nDefaultRadioButton = s.vortexChosen ? kWhereVortexRadio : s.browseChosen ? kWhereBrowseRadio : kWhereDefaultRadio;
    c.pButtons = s.whereButtons;
    c.cButtons = 2;
    c.nDefaultButton = kWhereNextButton;
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// Picks way a_index of the mod manager page (its mode, and the plan with or without the mods' archives).
void SelectWay(State& s, std::size_t a_index)
{
    s.wayChoice = a_index;
    s.result.mode = s.ways[a_index].mode;
    if (s.modChoice) SetWithMods(s, s.ways[a_index].withMods);
}

// MO2 or Vortex: the ways to repack as radio buttons. One size whichever is selected: the same text and
// tick box for each, so selecting another only selects it; what that way means follows on the next page.
void BuildWaysPage(State& s)
{
    const auto& full = *s.full;
    s.needAck = true;
    s.enoughSpace = true;
    s.confirmTitle = kOfferTitle;
    s.confirmContent = std::format(L"{}\n\nChoose how much disk space Faster Archives may use. Repacked copies go into a new "
                                   L"{}mod \"{}\".{}\n\n{} {}",
        OfferSummary(full), full.outputDir.empty() ? L"Vortex " : L"", Mo2Env::kModName, HardLinkNote(full), g_cancelNote,
        kNeverNote);
    // Each way's undo and restore notes, as on its confirmation. The page is laid out with the longest (and a
    // spare line), then shows the selected way's in its place: selecting another changes the text, not the size.
    s.wayWarnings.clear();
    std::size_t longest = 0;
    const auto weight = [](const std::wstring& a_t) {
        return a_t.size() + 80 * static_cast<std::size_t>(std::count(a_t.begin(), a_t.end(), L'\n'));
    };
    for (const auto& w : s.ways) {
        const auto& plan = w.withMods || !s.modChoice ? full : s.gameOnly;
        const bool copiesOnly = plan.toRepack.empty() && !RepackJob::VortexInPlace(w.mode);
        s.wayWarnings.push_back(copiesOnly ? VortexSteps() + L"\n\nThe game reads the repacked copies only with Faster "
                                                             L"Archives installed. To undo, disable or remove that mod in "
                                                             L"Vortex, and do that before you disable or remove Faster "
                                                             L"Archives.\n\n" + kToolsNote +
                                                             L" Disable that mod and deploy while you run them."
                                           : Warning(plan, w.mode, s.restoreCommand));
        if (weight(s.wayWarnings.back()) > weight(s.wayWarnings[longest])) longest = s.wayWarnings.size() - 1;
    }
    s.warning = s.wayWarnings.empty() ? std::wstring() : s.wayWarnings[longest] + L"\n";
    s.confirmButtons[0] = { kNextButton, L"Next" };
    s.confirmButtons[1] = { kNeverButton, kNeverLabel };
    for (std::size_t i = 0; i < s.ways.size(); ++i)
        s.radios[i] = { kWayFirstRadio + static_cast<int>(i), s.ways[i].text.c_str() };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION | (s.acked ? TDF_VERIFICATION_FLAG_CHECKED : 0);
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.allArchives, c);
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = 2;
    c.nDefaultButton = kNextButton;
    c.pszVerificationText = L"I understand that I must restore or undo this before removing Faster Archives";
    c.pRadioButtons = s.radios;
    c.cRadioButtons = static_cast<UINT>(s.ways.size());
    c.nDefaultRadioButton = kWayFirstRadio + static_cast<int>(s.wayChoice);
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// MO2 or Vortex: the confirmation of the way chosen (and of where its originals go), with what it means and
// how to undo it. The ways page took the acknowledgement.
void BuildConfirmMod(State& s)
{
    s.confirmArt = false;
    if (!s.wayChosen && !s.ways.empty()) {
        BuildWaysPage(s);
        return;
    }
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.needAck = s.ways.empty();  // the ways page asked for it already
    s.enoughSpace = p.Fits(mode);
    s.anyModeFits = s.enoughSpace;
    const bool vortexCopies = s.vortexOnly && !RepackJob::VortexInPlace(mode);  // only Vortex mods' archives, as copies
    // Its own title, like the confirmation without a mod manager: the ways page listed the archives already
    // (they are still under "Show all archives").
    const wchar_t* kept = RepackJob::KeepsGameInFolder(mode) || mode == Mode::kBackup ? L"originals backed up"
                        : RepackJob::KeepsInFolder(mode)                                 ? L"your mods' originals backed up"
                        : mode == Mode::kMo2Mod || vortexCopies || mode == Mode::kVortexCopies ? L"originals kept"
                        : mode == Mode::kMo2GameInPlace || mode == Mode::kReplace       ? L"your mods' originals kept"
                                                                                        : L"originals replaced";
    s.confirmTitle = std::format(L"Repack {} ({}, {})?", Archives(p.Count()), Size(p.TotalSourceBytes()), kept);
    const auto folder = p.backupDir.wstring();
    if (vortexCopies) {
        s.confirmContent = std::format(
            L"Faster Archives repacks them into a new Vortex mod \"{}\":\n{}\nYour original files and mods stay "
            L"untouched. The copies take about {} of disk space, next to the originals.{}",
            Mo2Env::kModName, p.vortexModDir.wstring(), Size(p.vortexEstimatedBytes), NoRoomNote(p, mode));
    } else if (!RepackJob::IsMo2(mode)) {  // Vortex
        std::wstring what;
        const std::wstring where = p.toRepack.empty() ? L"Your Vortex mods' archives are replaced in Vortex's staging folder"
                                                      : L"The archives are replaced where they are, in the game folder and in "
                                                        L"Vortex's staging folder";
        if (mode == Mode::kVortexCopies)
            what = std::wstring(L"Repacked copies of ") + (p.toVortexMod.empty() ? L"the game's archives" : L"every archive, the game's own too,") +
                   L" go into a new Vortex mod \"" + Mo2Env::kModName + L"\"; nothing in the game folder is changed.";
        else if (mode == Mode::kVortexInPlace)
            what = where + L": no originals are kept.";
        else if (mode == Mode::kVortexInPlaceBackup)
            what = where + L"; their originals are kept in " + folder + L".";
        else if (mode == Mode::kVortexModsBackup)
            what = where + L"; the originals of your Vortex mods' archives are kept in " + folder +
                   L", the game's own are not kept.";
        else if (mode == Mode::kBackup)
            what = L"The game's own archives are moved to " + folder + L" and replaced.";
        else
            what = L"The game's own archives are replaced; their originals are not kept.";
        if (!p.toVortexMod.empty() && !RepackJob::VortexInPlace(mode) && mode != Mode::kVortexCopies)
            what += std::wstring(L" Copies of your Vortex mods' archives go into a new Vortex mod \"") + Mo2Env::kModName +
                    L"\"; your mods stay as they are.";
        s.confirmContent = what + HardLinkNote(p) + NoRoomNote(p, mode);
    } else {
        const bool mods = RepackJob::SizesOf(p, true).count != 0;
        const wchar_t* what = mode == Mode::kMo2Mod
            ? L"Repacked copies go into a new mod \"{0}\"; the originals in your mods and in the game folder stay as they are."
            : mode == Mode::kMo2GameInPlace
            ? L"The game's own archives are replaced in the game folder; copies of your mods' archives go into a new mod \"{0}\"."
            : mode == Mode::kMo2InPlaceBackup && mods
            ? L"The archives are replaced where they are, in the game folder and in your mods' folders; their originals are "
              L"kept in {1}."
            : mode == Mode::kMo2InPlaceBackup
            ? L"The archives are replaced where they are, in the game folder; their originals are kept in {1}."
            : mode == Mode::kMo2ModsBackup
            ? L"The archives are replaced where they are, in the game folder and in your mods' folders; the originals of "
              L"your mods' archives are kept in {1}, the game's own are not kept."
            : L"The archives are replaced where they are, in the game folder and in your mods' folders: no originals are kept.";
        s.confirmContent = std::vformat(what, std::make_wformat_args(Mo2Env::kModName, folder)) + NoRoomNote(p, mode);
    }
    if (!s.enoughSpace)
        s.confirmContent += L" Go back and choose a way that needs less disk space, or free up space.";
    else
        s.confirmContent += L"\n\n" + g_cancelNote;
    s.warning = vortexCopies ? VortexSteps() + L"\n\nThe game reads the repacked copies only with Faster Archives "
                                               L"installed. To undo, disable or remove that mod in Vortex, and do that "
                                               L"before you disable or remove Faster Archives.\n\n" + kToolsNote +
                                               L" Disable that mod and deploy while you run them."
                             : Warning(p, mode, s.restoreCommand);
    UINT buttons = 0;
    s.confirmButtons[buttons++] = { kRepackButton, L"Repack now" };
    s.confirmButtons[buttons++] = s.ways.empty() ? TASKDIALOG_BUTTON{ kNeverButton, kNeverLabel }
                                                 : TASKDIALOG_BUTTON{ kBackButton, L"Back" };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = !s.enoughSpace                                                     ? TD_ERROR_ICON
                  : mode == Mode::kMo2InPlace || mode == Mode::kVortexInPlace ? TD_WARNING_ICON
                                                                              : TD_INFORMATION_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.withMods ? s.allArchives : s.allArchivesGame, c);
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = buttons;
    c.nDefaultButton = kRepackButton;
    if (s.needAck && s.enoughSpace)  // no ways page before it (Vortex only, one way)
        c.pszVerificationText = L"I understand that I must restore or undo this before removing Faster Archives";
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

void BuildConfirm(State& s)
{
    s.confirmArt = false;
    if (RepackJob::IsMo2(s.result.mode) || s.vortexOnly || !s.ways.empty()) {
        BuildConfirmMod(s);
        return;
    }
    s.needAck = true;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.enoughSpace = p.Fits(mode);
    s.confirmTitle = std::format(L"Repack {} ({}, {})?", Archives(p.Count()), Size(p.TotalSourceBytes()),
        mode == Mode::kZipCopies ? L"copies in a zip" : mode == Mode::kBackup ? L"originals backed up" : L"originals replaced");
    s.confirmContent = ArchiveLines(p, kListed).substr(1);  // drop the first line break
    if (p.Count() > kListed)
        s.confirmContent += std::format(L"\n\x2022 and {} more", p.Count() - kListed);
    if (mode == Mode::kBackup)
        s.confirmContent += L"\n\nThe originals are moved to " + p.backupDir.wstring() + L".";
    if (mode == Mode::kZipCopies)
        s.confirmContent += L"\n\nRepacked copies go into " + RepackJob::ZipPathFor(p.zipDir).wstring() + L", which you "
                            L"install with " + p.otherManager + L" as a mod. Nothing in the game folder changes.";
    s.confirmContent += VortexNote(p) + NoRoomNote(p, mode);
    if (!s.enoughSpace && mode == Mode::kZipCopies)
        s.confirmContent += L" Go back and choose a folder on another drive, or free up space.";
    if (!s.enoughSpace && mode == Mode::kBackup && p.Fits(Mode::kReplace))
        s.confirmContent += L" Or go back and choose to replace the originals, which needs less.";
    s.anyModeFits = mode == Mode::kZipCopies || p.Fits(Mode::kBackup) || p.Fits(Mode::kReplace);
    if (!s.anyModeFits)
        s.confirmContent += L"\n\nThe game will start with the original archives. Faster Archives asks again "
                            L"the next time you start the game.";
    if (s.enoughSpace)
        s.confirmContent += L"\n\n" + g_cancelNote;
    s.warning = Warning(p, mode, s.restoreCommand);
    UINT buttons = 0;
    s.confirmButtons[buttons++] = { kRepackButton, L"Repack now" };
    s.confirmButtons[buttons++] = { kBackButton, L"Back" };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = s.enoughSpace ? TD_WARNING_ICON : TD_ERROR_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.withMods ? s.allArchives : s.allArchivesGame, c);
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = buttons;
    c.nDefaultButton = kBackButton;
    if (s.enoughSpace)
        c.pszVerificationText = mode == Mode::kZipCopies ? L"I understand that I must remove that mod before removing Faster Archives"
                              : mode == Mode::kBackup ? L"I understand that I must restore them before removing Faster Archives"
                                                      : L"I understand that the originals are not kept and that I must restore "
                                                        L"before removing Faster Archives";
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// The user chose before: confirm repacking the new or updated archives the
// same way. No tick needed again; the earlier choice can still be changed.
void BuildConfirmShort(State& s)
{
    s.confirmArt = true;
    s.needAck = false;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.enoughSpace = p.Fits(mode);
    s.anyModeFits = s.enoughSpace || mode == Mode::kZipCopies ||  // a zip can go to another drive
                    (RepackJob::IsMo2(mode) ? p.Fits(Mode::kMo2Mod) || p.Fits(Mode::kMo2GameInPlace) || p.Fits(Mode::kMo2InPlace) ||
                                                  p.Fits(Mode::kMo2InPlaceBackup) || p.Fits(Mode::kMo2ModsBackup)
                                            : p.Fits(Mode::kBackup) || p.Fits(Mode::kReplace) || p.Fits(Mode::kVortexInPlace) ||
                                                  p.Fits(Mode::kVortexInPlaceBackup) || p.Fits(Mode::kVortexModsBackup));
    const wchar_t* how = mode == Mode::kZipCopies ? L"as copies in a new zip, as you chose before"
                       : (s.vortexOnly && !RepackJob::VortexInPlace(mode)) || mode == Mode::kVortexCopies
                             ? L"as copies in the Vortex mod, as before"
                       : RepackJob::KeepsGameInFolder(mode) ? L"replacing them where they are with the originals kept in the "
                                                              L"backup folder, as you chose before"
                       : RepackJob::KeepsInFolder(mode) ? L"replacing them where they are with your mods' originals kept "
                                                          L"in the backup folder, as you chose before"
                       : mode == Mode::kVortexInPlace   ? L"replacing the originals where they are, as you chose before"
                       : mode == Mode::kBackup          ? L"with the originals backed up, as you chose before"
                       : mode == Mode::kReplace         ? L"replacing the originals, as you chose before"
                       : mode == Mode::kMo2GameInPlace  ? L"the game's own in place and your mods' as copies in the Mod "
                                                          L"Organizer mod, as you chose before"
                       : mode == Mode::kMo2InPlace      ? L"replacing the originals where they are, as you chose before"
                                                        : L"into the Mod Organizer mod, as before";
    if (s.modChoice && (mode == Mode::kMo2InPlace || mode == Mode::kMo2InPlaceBackup || mode == Mode::kMo2ModsBackup))
        s.modChoiceText = std::format(L"Also repack the {} from your mods (in place, in their folders)",
            Archives(s.full->ModArchiveCount()));
    else if (s.modChoice && RepackJob::IsMo2(mode))
        s.modChoiceText = std::format(L"Also repack the {} from your mods (copies, about {} more disk space)",
            Archives(s.full->ModArchiveCount()), Size(s.full->ModArchiveEstimate()));
    else if (s.modChoice && RepackJob::VortexInPlace(mode))
        s.modChoiceText = std::format(L"Also repack the {} from your Vortex mods (in place, in Vortex's staging folder)",
            Archives(s.full->ModArchiveCount()));
    s.confirmTitle = kOfferTitle;
    s.confirmContent = std::format(L"{}\n\nRepack {} now, {}?{}{}{}", OfferSummary(p),
        p.Count() == 1 ? L"it" : L"them", how, VortexNote(p), HardLinkNote(p), NoRoomNote(p, mode));
    if (!s.enoughSpace)
        s.confirmContent += s.anyModeFits ? L" Or change the choice."
                                          : L" The game starts with the original archives; Faster Archives asks "
                                            L"again next time.";
    else
        s.confirmContent += L"\n\n" + g_cancelNote;
    s.confirmContent += L" " + std::wstring(kNeverNote);
    if (p.UsesBackupFolder(mode))
        s.confirmContent += L"\n\nThe originals are moved to " + p.backupDir.wstring() + L".";
    if (mode == Mode::kZipCopies)
        s.confirmContent += L"\n\nThe zip is saved in " + p.zipDir.wstring() + L".";
    s.warning = mode == Mode::kMo2Mod
        ? std::wstring(L"The copies are used from the next start of the game. To undo, disable or delete \"") +
              Mo2Env::kModName + L"\" in Mod Organizer."
        : mode == Mode::kZipCopies
        ? L"Install the zip with " + p.otherManager + L" as a new mod and give it the highest priority. To undo, "
              L"disable or remove that mod."
        : mode == Mode::kVortexCopies
        ? std::wstring(L"To undo, remove \"") + Mo2Env::kModName + L"\" in Vortex and deploy: Vortex puts the game's "
              L"original archives back."
        : L"To restore later, double-click \"Restore archives.cmd\" in " + p.toolDir.wstring() + L".";
    if (mode == Mode::kMo2GameInPlace && RepackJob::SizesOf(p, true).count)
        s.warning += std::wstring(L"\n\nCopies of your mods' archives are used once \"") + Mo2Env::kModName +
                     L"\" is enabled and last in the mod list.";
    if (!RepackJob::IsMo2(mode) && !RepackJob::VortexInPlace(mode) && (!p.toVortexMod.empty() || mode == Mode::kVortexCopies))
        s.warning += L"\n\n" + VortexSteps();
    UINT buttons = 0;
    s.confirmButtons[buttons++] = { kRepackButton, L"Repack now" };
    if ((!RepackJob::IsMo2(mode) && !s.vortexOnly) || s.ways.size() > 1)
        s.confirmButtons[buttons++] = { kChangeButton, L"Change the choice" };
    s.confirmButtons[buttons++] = { kNeverButton, kNeverLabel };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = s.enoughSpace ? TD_INFORMATION_ICON : TD_ERROR_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.withMods ? s.allArchives : s.allArchivesGame, c);
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = buttons;
    c.nDefaultButton = kRepackButton;
    if (s.modChoice) {  // the same choice as on the first offer, for new or updated mods
        c.pszVerificationText = s.modChoiceText.c_str();
        if (s.withMods)
            c.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
    }
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// What gets a repacked copy used when its original lies in Overwrite. Create Mod
// puts the new mod at the bottom of the list, below ours, and it has to end up
// above ours.
std::wstring OverwriteSteps()
{
    return std::wstring(L"Right-click Overwrite, choose Create Mod and tick the new mod. Then drag \"") + Mo2Env::kModName +
           L"\" below it, to the very bottom of the mod list, and start the game again.";
}

void BuildDone(State& s)
{
    const auto& r = s.result.report;
    // A run that stopped for disk space: free space first, the game is not restarted.
    const auto spaceNote = [&](const std::filesystem::path& a_where, const std::wstring& a_what, const wchar_t* a_next) {
        return std::format(L"\n\nStopped because the disk is almost full: {} free on {}. {} Free up space on {}, then {}",
            Size(r.freeAtStop), Drive(a_where), a_what, Drive(a_where), a_next);
    };
    if (s.restoring) {
        s.doneTitle = r.lowSpace ? L"Restoring stopped: the disk is almost full"
                    : r.cancelled ? L"Restoring stopped"
                    : (r.failed ? L"Restoring finished with problems" : L"Archives restored");
        s.doneContent = r.converted ? std::format(L"{} restored: {} put back from the backup, {} converted back to zlib.",
                                          Archives(r.done), r.done - r.converted, r.converted)
                                    : std::format(L"{} restored.", Archives(r.done));
        if (!r.done && !r.failed && !r.cancelled && !r.lowSpace)
            s.doneContent = L"No repacked archives were found: nothing to restore.";
        if (r.lowSpace)
            s.doneContent += std::format(L"\n\nStopped because the disk is almost full: {} free on {}. Free up space, "
                                         L"then start the game again with bRestoreArchives=1 to finish.",
                Size(r.freeAtStop), Drive(r.lowSpaceDir));
        if (r.failed)
            s.doneContent += std::format(L"\n{} could not be restored; see the details. Start the game again "
                                         L"with bRestoreArchives=1 to retry.", Archives(r.failed));
        if (r.cancelled)
            s.doneContent += L"\nThe remaining archives are still repacked and need Faster Archives. Start the game "
                             L"again with bRestoreArchives=1 to finish.";
        if (r.vortexModLeft)
            s.doneContent += std::format(L"\n\n{}Remove the Vortex mod \"{}\" in Vortex and deploy, before you remove "
                                         L"Faster Archives: it holds copies of your Vortex mods' archives.",
                r.vortexCopies ? std::format(L"{} of them {} copies Vortex deploys from that mod, converted back there. ",
                                     Archives(r.vortexCopies), r.vortexCopies == 1 ? L"was one of the" : L"were")
                               : std::wstring(),
                Mo2Env::kModName);
    } else {
        const auto& p = *s.plan;
        const std::size_t left = p.Count() - (std::min)(p.Count(), r.done + r.failed + r.skipped);
        s.doneTitle = r.lowSpace ? L"Repacking stopped: the disk is almost full"
                    : r.cancelled ? L"Repacking stopped" : (r.failed ? L"Repacking finished with problems" : L"Repacking finished");
        s.doneContent = std::format(L"{} repacked ({} \x2192 {}).", Archives(r.done), Size(r.bytesBefore), Size(r.bytesAfter));
        if (r.failed)
            s.doneContent += std::format(L"\nNot repacked: {}, left as {} were; the game reads {} as always.",
                Archives(r.failed), r.failed == 1 ? L"it was" : L"they were", r.failed == 1 ? L"it" : L"them");
        if (left && r.cancelled)
            s.doneContent += std::format(L"\nNot started: {}. Faster Archives offers {} again on the next start.",
                Archives(left), left == 1 ? L"it" : L"them");
        if (r.lowSpace)
            s.doneContent += spaceNote(!r.lowSpaceDir.empty()                     ? r.lowSpaceDir
                                       : RepackJob::IsMo2(s.result.mode)          ? p.outputDir
                                       : s.vortexOnly                            ? p.vortexModDir
                                                                                 : p.dataDir,
                std::format(L"Not repacked yet: {}; the game reads {} normally.", Archives(left), left == 1 ? L"it" : L"them"),
                L"start the game: Faster Archives offers them again.");
        if (s.result.mode == Mode::kZipCopies) {
            if (!r.zipFile.empty())
                s.doneContent += std::format(L"\n\nThey are in {}. Install it with {} as a new mod and give it the "
                                             L"highest priority, so its archives win over the originals; then start the "
                                             L"game. You can delete the zip afterwards. To undo, disable or remove that mod.",
                    r.zipFile.wstring(), p.otherManager);
        } else if (s.result.mode == Mode::kMo2Mod ||
            (s.result.mode == Mode::kMo2GameInPlace && RepackJob::SizesOf(p, true).count)) {
            s.doneContent += std::wstring(L"\n\nBefore you start the game again, enable \"") + Mo2Env::kModName +
                             L"\" in Mod Organizer and drag it to the bottom of the mod list.";
            std::size_t inOverwrite = 0;
            for (const auto& c : p.toRepack) inOverwrite += Mo2Env::InOverwrite(c.realSource);
            if (inOverwrite)
                s.doneContent += std::format(L"\n\n{} {} in Mod Organizer's Overwrite, which outranks every mod. {}",
                    Archives(inOverwrite), inOverwrite == 1 ? L"is" : L"are", OverwriteSteps());
            if (s.result.mode == Mode::kMo2GameInPlace)
                s.doneContent += L"\n\nTo restore later, double-click \"Restore archives.cmd\" in " + p.toolDir.wstring() + L".";
        } else if (s.result.mode == Mode::kMo2InPlace || s.result.mode == Mode::kMo2GameInPlace ||
                   s.result.mode == Mode::kMo2InPlaceBackup || s.result.mode == Mode::kMo2ModsBackup) {
            s.doneContent += L"\n\nThe game uses them from its next start; nothing to do in Mod Organizer.\n\nTo "
                             L"restore later, double-click \"Restore archives.cmd\" in " + p.toolDir.wstring() + L".";
        } else if (RepackJob::VortexInPlace(s.result.mode)) {
            s.doneContent += L"\n\nThe game uses them from its next start; nothing to do in Vortex.\n\nTo restore "
                             L"later, double-click \"Restore archives.cmd\" in " + p.toolDir.wstring() + L".";
        } else {
            if (r.updatedInPlace)
                s.doneContent += std::format(L"\n\n{} that Vortex already deploys from \"{}\" {} updated there: the "
                                             L"game uses {} right away, nothing to do in Vortex.",
                    Archives(r.updatedInPlace), Mo2Env::kModName, r.updatedInPlace == 1 ? L"was" : L"were",
                    r.updatedInPlace == 1 ? L"it" : L"them");
            if (r.vortexDone)
                s.doneContent += L"\n\nBefore you start the game again: " + VortexSteps();
            if (!p.toRepack.empty() && s.result.mode != Mode::kVortexCopies)
                s.doneContent += L"\n\nTo restore later, double-click \"Restore archives.cmd\" in " + p.toolDir.wstring() + L".";
        }
        if (p.UsesBackupFolder(s.result.mode) && r.done)
            s.doneContent += L" The originals are in " + p.backupDir.wstring() + L".";
    }
    if (!g_closingNote.empty() && !r.lowSpace && !r.vortexDone && r.zipFile.empty())  // no restart onto a full disk, before Vortex deploys or the zip is installed
        s.doneContent += L"\n\n" + g_closingNote;
    std::vector<std::wstring> details;
    for (const auto& m : r.messages) details.push_back(Wide(m));
    s.doneDetails = Bounded(details,
        (s.restoring ? RepackJob::ToolDirFor(s.restoreDir) : s.plan->toolDir) / L"Last run details.txt", false);

    auto& c = s.done;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = r.failed ? TD_WARNING_ICON : TD_INFORMATION_ICON;
    c.pszMainInstruction = s.doneTitle.c_str();
    c.pszContent = s.doneContent.c_str();
    if (!s.doneDetails.empty()) {
        c.pszExpandedInformation = s.doneDetails.c_str();
        c.pszCollapsedControlText = L"Show details";
        c.pszExpandedControlText = L"Hide details";
    }
    c.dwCommonButtons = TDCBF_OK_BUTTON;
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

void StartWorker(State& s)
{
    s.totalWeight = 0;
    if (!s.restoring) {
        for (std::size_t k = 0; k < s.plan->Count(); ++k)
            s.totalWeight += (std::max)(s.plan->At(k).info.fileSize, std::uint64_t{ 1 });
        RepackJob::WriteRestoreInstructions(*s.plan, s.result.mode, Narrow(s.restoreCommand));
    }
    s.worker = std::thread([&s] {
        const auto progress = [&s](std::size_t i, std::size_t n, const std::string& name, std::uint64_t d, std::uint64_t t) {
            s.index.store(i);
            s.count.store((std::max)(n, std::size_t{ 1 }));
            s.archiveDone.store(d);
            s.archiveTotal.store((std::max)(t, std::uint64_t{ 1 }));
            std::lock_guard lk(s.nameMtx);
            s.currentName = Wide(name);
        };
        s.result.report = s.restoring ? RepackJob::Restore(s.restoreDir, s.threads, progress, &s.cancel, s.restoreMo2)
                                      : RepackJob::Apply(*s.plan, s.result.mode, s.threads, progress, &s.cancel);
        s.finished.store(true);
    });
}

void UpdateProgress(State& s, HWND a_hwnd)
{
    const auto i = s.index.load();
    const double frac = static_cast<double>(s.archiveDone.load()) / s.archiveTotal.load();
    std::wstring name;
    {
        std::lock_guard lk(s.nameMtx);
        name = s.currentName;
    }
    std::size_t n = 0;
    double overall = 0.0;
    if (s.restoring) {  // archive sizes are not known up front: count archives
        n = s.count.load();
        overall = (i + frac) / n;
    } else {
        const auto& p = *s.plan;
        n = p.Count();
        std::uint64_t before = 0;
        for (std::size_t k = 0; k < i && k < n; ++k) before += (std::max)(p.At(k).info.fileSize, std::uint64_t{ 1 });
        const double weight = i < n ? static_cast<double>((std::max)(p.At(i).info.fileSize, std::uint64_t{ 1 })) : 0.0;
        overall = (before + frac * weight) / s.totalWeight;
    }
    SendMessageW(a_hwnd, TDM_SET_PROGRESS_BAR_POS, static_cast<WPARAM>(overall * kProgressRange), 0);
    const auto text = s.cancel.load()
        ? std::wstring(L"Stopping after the current archive\x2026")
        : std::format(L"Archive {} of {}: {} ({:.0f}%)", (std::min)(i + 1, n), n, name, frac * 100.0);
    SendMessageW(a_hwnd, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(text.c_str()));
}

#ifdef FA_DIALOG_ART
// ── The picture in the top right of the offer pages ─────────────────────────
// A task dialog has no place for a picture: it is drawn over the empty space
// to the right of the archive list, each time after the dialog's content
// window has painted. That space is measured from the page's own text (the
// title and the lines above the first paragraph): the picture shrinks with it
// and stays away when it would be too small, so it never covers text.
constexpr int kArtResource = 101;  // RCDATA in the tool (art.rc): a PNG

struct Art
{
    bool tried{ false };
    IWICImagingFactory* wic{ nullptr };
    IWICBitmapSource* source{ nullptr };  // decoded, 32 bpp premultiplied BGRA
    UINT width{ 0 }, height{ 0 };
    HBITMAP bitmap{ nullptr };  // scaled to at
    RECT at{};                  // in the content window's client area
    bool shown{ false };
    HWND content{ nullptr };    // the dialog's DirectUIHWND, subclassed
    WNDPROC original{ nullptr };
    const State* state{ nullptr };  // for placing it again (kArtTimer)
};
Art g_art;
constexpr UINT_PTR kArtTimer = 0xFA01;  // places the picture again once the dialog has laid out a change

void PlaceArt(const State& s, HWND a_dialog);

// A page taller than the screen scrolls its text: a picture drawn over it
// would stay put while the text moves under it.
bool Scrolls(HWND a_dialog)
{
    bool found = false;
    EnumChildWindows(
        a_dialog,
        [](HWND a_child, LPARAM a_found) -> BOOL {
            wchar_t cls[16]{};
            GetClassNameW(a_child, cls, 16);
            RECT r{};
            if (std::wstring_view(cls) == L"ScrollBar" && IsWindowVisible(a_child) &&
                (GetWindowLongW(a_child, GWL_STYLE) & SBS_VERT) && GetWindowRect(a_child, &r) && r.bottom > r.top) {
                *reinterpret_cast<bool*>(a_found) = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found;
}

bool LoadArt()
{
    if (g_art.tried) return g_art.source != nullptr;
    g_art.tried = true;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&LoadArt), &self);
    const HRSRC res = FindResourceW(self, MAKEINTRESOURCEW(kArtResource), MAKEINTRESOURCEW(10));  // RT_RCDATA
    const HGLOBAL data = res ? LoadResource(self, res) : nullptr;
    auto* bytes = data ? static_cast<BYTE*>(LockResource(data)) : nullptr;
    const DWORD size = res ? SizeofResource(self, res) : 0;
    if (!bytes || !size) return false;
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    static constexpr CLSID kWicFactory = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    const bool ok =
        SUCCEEDED(CoCreateInstance(kWicFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_art.wic))) &&
        SUCCEEDED(g_art.wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromMemory(bytes, size)) &&
        SUCCEEDED(g_art.wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(g_art.wic->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
            WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(converter->GetSize(&g_art.width, &g_art.height)) && g_art.width && g_art.height;
    if (ok) {
        g_art.source = converter;
        converter = nullptr;
    }
    for (IUnknown* u : { static_cast<IUnknown*>(converter), static_cast<IUnknown*>(frame),
             static_cast<IUnknown*>(decoder), static_cast<IUnknown*>(stream) })
        if (u) u->Release();
    return ok;
}

HBITMAP ScaledArt(int a_w, int a_h)
{
    IWICBitmapScaler* scaler = nullptr;
    if (FAILED(g_art.wic->CreateBitmapScaler(&scaler)))
        return nullptr;
    HBITMAP bitmap = nullptr;
    if (SUCCEEDED(scaler->Initialize(g_art.source, static_cast<UINT>(a_w), static_cast<UINT>(a_h),
            WICBitmapInterpolationModeFant))) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = a_w;
        info.bmiHeader.biHeight = -a_h;  // top-down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        const UINT stride = static_cast<UINT>(a_w) * 4;
        if (bitmap && FAILED(scaler->CopyPixels(nullptr, stride, stride * static_cast<UINT>(a_h), static_cast<BYTE*>(bits)))) {
            DeleteObject(bitmap);
            bitmap = nullptr;
        }
    }
    scaler->Release();
    return bitmap;
}

// Draws the picture where the content window has just repainted (a_region):
// drawn twice over itself, its soft edges would darken.
void PaintArt(HWND a_content, HRGN a_region)
{
    HDC dc = GetDC(a_content);
    HDC mem = CreateCompatibleDC(dc);
    const auto old = SelectObject(mem, g_art.bitmap);
    SelectClipRgn(dc, a_region);
    const BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    const int w = g_art.at.right - g_art.at.left, h = g_art.at.bottom - g_art.at.top;
    GdiAlphaBlend(dc, g_art.at.left, g_art.at.top, w, h, mem, 0, 0, w, h, blend);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(a_content, dc);
}

LRESULT CALLBACK ContentProc(HWND a_hwnd, UINT a_msg, WPARAM a_wp, LPARAM a_lp)
{
    if (a_msg == WM_TIMER && a_wp == kArtTimer) {
        KillTimer(a_hwnd, kArtTimer);
        if (g_art.state) PlaceArt(*g_art.state, GetParent(a_hwnd));
        return 0;
    }
    if (a_msg != WM_PAINT || !g_art.shown || !g_art.bitmap)
        return CallWindowProcW(g_art.original, a_hwnd, a_msg, a_wp, a_lp);
    HRGN region = CreateRectRgn(0, 0, 0, 0);
    const int kind = GetUpdateRgn(a_hwnd, region, FALSE);
    const auto result = CallWindowProcW(g_art.original, a_hwnd, a_msg, a_wp, a_lp);
    if (kind != NULLREGION && kind != ERROR)
        PaintArt(a_hwnd, region);
    DeleteObject(region);
    return result;
}

// Places the picture for the page just shown, or hides it.
void PlaceArt(const State& s, HWND a_dialog)
{
    if (!LoadArt())
        return;
    HWND content = FindWindowExW(a_dialog, nullptr, L"DirectUIHWND", nullptr);
    if (!content)
        return;
    if (content != g_art.content) {
        g_art.content = content;
        g_art.original = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(content, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ContentProc)));
    }
    g_art.state = &s;
    const bool wasShown = g_art.shown;
    g_art.shown = false;
    // Only on the first page; the pages after it have none.
    const std::wstring* text = s.page == Page::kChoice                     ? &s.choiceContent
                             : s.page == Page::kWays                       ? &s.confirmContent
                             : s.page == Page::kConfirm && s.confirmArt ? &s.confirmContent
                                                                          : nullptr;
    const std::wstring title = s.page == Page::kChoice ? std::wstring(kOfferTitle) : s.confirmTitle;
    if (!text || Scrolls(a_dialog)) {
        if (wasShown) InvalidateRect(content, nullptr, TRUE);
        return;
    }
    UINT dpi = 96;
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    if (const auto forWindow = reinterpret_cast<UINT(WINAPI*)(HWND)>(GetProcAddress(user, "GetDpiForWindow")))
        dpi = forWindow(a_dialog);
    const auto px = [dpi](int a_v) { return MulDiv(a_v, static_cast<int>(dpi), 96); };
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = sizeof(metrics);
    using SpiForDpi = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT, UINT);
    const auto spi = reinterpret_cast<SpiForDpi>(GetProcAddress(user, "SystemParametersInfoForDpi"));
    if (!(spi ? spi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi)
              : SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)))
        return;
    // The task dialog's layout at 96 DPI: text starts 53 px from the left
    // (beside the main icon), the main instruction (about 12 pt beside the
    // text's 9 pt) at 12 px, the text at 47 px.
    LOGFONTW headFont = metrics.lfMessageFont;
    headFont.lfHeight = headFont.lfHeight * 4 / 3;
    HDC dc = GetDC(content);
    const HFONT body = CreateFontIndirectW(&metrics.lfMessageFont), head = CreateFontIndirectW(&headFont);
    const auto oldFont = SelectObject(dc, head);
    SIZE extent{};
    GetTextExtentPoint32W(dc, title.c_str(), static_cast<int>(title.size()), &extent);
    int textRight = px(53) + extent.cx;
    SelectObject(dc, body);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    const auto top = text->substr(0, text->find(L"\n\n"));  // the lines above the first paragraph
    int lines = 0;
    for (std::size_t at = 0; at <= top.size(); ++lines) {
        auto end = top.find(L'\n', at);
        if (end == std::wstring::npos) end = top.size();
        GetTextExtentPoint32W(dc, top.c_str() + at, static_cast<int>(end - at), &extent);
        textRight = (std::max)(textRight, static_cast<int>(px(53) + extent.cx));
        at = end + 1;
    }
    SelectObject(dc, oldFont);
    DeleteObject(body);
    DeleteObject(head);
    ReleaseDC(content, dc);

    RECT client{};
    GetClientRect(content, &client);
    const int left = textRight + px(24), right = client.right - px(20);
    // The dialog sets lines about 1 px closer than the font's height (15 px at 96 DPI).
    const int topY = px(10), bottomY = px(47) + lines * (tm.tmHeight - px(1)) - px(8);
    int h = (std::min)(bottomY - topY, px(250));
    int w = MulDiv(h, static_cast<int>(g_art.width), static_cast<int>(g_art.height));
    if (w > right - left) {
        w = right - left;
        h = MulDiv(w, static_cast<int>(g_art.height), static_cast<int>(g_art.width));
    }
    if (h < px(110)) {  // too little room beside the text: no picture on this page
        if (wasShown) InvalidateRect(content, nullptr, TRUE);
        return;
    }
    const RECT at{ right - w, topY, right, topY + h };
    if (!g_art.bitmap || at.right - at.left != g_art.at.right - g_art.at.left || at.bottom - at.top != g_art.at.bottom - g_art.at.top) {
        if (g_art.bitmap) DeleteObject(g_art.bitmap);
        g_art.bitmap = ScaledArt(w, h);
    }
    if (wasShown) InvalidateRect(content, &g_art.at, TRUE);
    g_art.at = at;
    g_art.shown = g_art.bitmap != nullptr;
    InvalidateRect(content, &g_art.at, TRUE);
}
// After "Show all archives": the page may now scroll.
void PlaceArtLater(HWND a_dialog)
{
    if (HWND content = FindWindowExW(a_dialog, nullptr, L"DirectUIHWND", nullptr); content && content == g_art.content)
        SetTimer(content, kArtTimer, 50, nullptr);
}
#else
void PlaceArt(const State&, HWND) {}
void PlaceArtLater(HWND) {}
#endif

// While a button waits for the tick box, the keyboard focus would land on the next button, "Don't offer these
// again", so Enter or Space would decline the offer: the tick box gets it instead, once the page is shown.
constexpr UINT_PTR kFocusTimer = 0xFA02;
bool g_focusTicked = false;  // the tick box is shown ticked (the ways page after Back): kept so

void CALLBACK FocusVerification(HWND a_hwnd, UINT, UINT_PTR a_id, DWORD)
{
    KillTimer(a_hwnd, a_id);
    SendMessageW(a_hwnd, TDM_CLICK_VERIFICATION, g_focusTicked ? TRUE : FALSE, TRUE);  // as it is, with the focus
}

// "Don't offer these again" closes the offer until the archives change: asked first, No by default.
bool ConfirmDecline(const State& s, HWND a_owner)
{
    const auto& p = s.full ? *s.full : *s.plan;
    const auto n = p.Count();
    const auto text = std::format(L"Leave {} as {} {}?\n\nFaster Archives will not offer {} again until a mod or game "
                                  L"update changes {}. To be offered {} again, delete {}\n\nTo repack {}: choose No, "
                                  L"tick the box and choose {}.",
        n == 1 ? std::wstring(L"this archive") : std::format(L"these {} archives", n), n == 1 ? L"it" : L"they",
        n == 1 ? L"is" : L"are", n == 1 ? L"it" : L"them", n == 1 ? L"it" : L"them", n == 1 ? L"it" : L"them",
        RepackJob::NotRepackedListFor(p.dataDir).wstring(), n == 1 ? L"it" : L"them",
        s.page == Page::kWays ? L"Next" : L"Repack now");
    return MessageBoxW(a_owner, text.c_str(), kTitle, MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) == IDYES;
}

void Navigate(State& s, HWND a_hwnd, Page a_page, TASKDIALOGCONFIG& a_config)
{
    s.page = a_page;
    SendMessageW(a_hwnd, TDM_NAVIGATE_PAGE, 0, reinterpret_cast<LPARAM>(&a_config));
}

HRESULT CALLBACK Callback(HWND a_hwnd, UINT a_msg, WPARAM a_wp, LPARAM, LONG_PTR a_ref)
{
    auto& s = *reinterpret_cast<State*>(a_ref);
    switch (a_msg) {
    case TDN_CREATED:
        SetForegroundWindow(a_hwnd);  // started by the game, which has just closed
        [[fallthrough]];
    case TDN_NAVIGATED:
        PlaceArt(s, a_hwnd);
        PlaceArtLater(a_hwnd);  // the first page shows its scroll bar only after this notification
        if (s.page == Page::kWays) {
            SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kNextButton, s.acked ? TRUE : FALSE);  // after "I understand"
            g_focusTicked = s.acked;
            SetTimer(a_hwnd, kFocusTimer, 10, FocusVerification);
            if (s.wayChoice < s.wayWarnings.size())  // in the room laid out for the longest: no resize
                SendMessageW(a_hwnd, TDM_UPDATE_ELEMENT_TEXT, TDE_FOOTER,
                    reinterpret_cast<LPARAM>(s.wayWarnings[s.wayChoice].c_str()));
        } else if (s.page == Page::kConfirm && (s.needAck || !s.enoughSpace)) {
            // Enabled only once the restore instructions are acknowledged.
            SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kRepackButton, FALSE);
            if (s.needAck && s.enoughSpace) {
                g_focusTicked = false;
                SetTimer(a_hwnd, kFocusTimer, 10, FocusVerification);
            }
        } else if (s.page == Page::kWhere && !s.plan->Fits(s.whereFor)) {
            SendMessageW(a_hwnd, TDM_ENABLE_RADIO_BUTTON, kWhereDefaultRadio, FALSE);  // no room there: a folder elsewhere
        } else if (s.page == Page::kProgress && !s.worker.joinable()) {
            SendMessageW(a_hwnd, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, kProgressRange));
            StartWorker(s);
        }
        break;
    case TDN_EXPANDO_BUTTON_CLICKED:
        PlaceArtLater(a_hwnd);
        break;
    case TDN_RADIO_BUTTON_CLICKED:
        if (s.page == Page::kWhere) {
            s.browseChosen = static_cast<int>(a_wp) == kWhereBrowseRadio;
            s.vortexChosen = static_cast<int>(a_wp) == kWhereVortexRadio;
            break;
        }
        // The ways page stays as it is: only the selection changes.
        if (const auto i = static_cast<std::size_t>(static_cast<int>(a_wp) - kWayFirstRadio);
            s.page == Page::kWays && i < s.ways.size()) {
            SelectWay(s, i);
            if (i < s.wayWarnings.size())  // its undo and restore notes, in the same room
                SendMessageW(a_hwnd, TDM_UPDATE_ELEMENT_TEXT, TDE_FOOTER, reinterpret_cast<LPARAM>(s.wayWarnings[i].c_str()));
        }
        break;
    case TDN_VERIFICATION_CLICKED:
        if (s.page == Page::kWays) {  // "I understand" on the ways page
            s.acked = a_wp != 0;
            SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kNextButton, s.acked ? TRUE : FALSE);
        } else if (s.modChoice && s.page == Page::kChoice) {
            SetWithMods(s, a_wp != 0);
        } else if (s.modChoice && s.page == Page::kConfirm && !s.needAck) {  // the short confirmation
            SetWithMods(s, a_wp != 0);
            BuildConfirmShort(s);  // its text and its space check follow the choice
            Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
        } else if (s.page == Page::kConfirm) {  // "I understand"
            SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kRepackButton, (a_wp && s.enoughSpace) ? TRUE : FALSE);
        }
        break;
    case TDN_BUTTON_CLICKED:
        switch (static_cast<int>(a_wp)) {
        case kBackupButton:  // where they go comes next
            s.result.mode = s.whereFor = Mode::kBackup;
            s.browseChosen = false;
            s.vortexChosen = false;
            BuildWhere(s);
            Navigate(s, a_hwnd, Page::kWhere, s.where);
            return S_FALSE;
        case kZipButton:  // where the zip goes comes next
            s.result.mode = s.whereFor = Mode::kZipCopies;
            s.browseChosen = false;
            s.vortexChosen = false;
            BuildWhere(s);
            Navigate(s, a_hwnd, Page::kWhere, s.where);
            return S_FALSE;
        case kReplaceButton:
            s.result.mode = Mode::kReplace;
            s.wayChosen = false;
            s.viaWhere = false;
            BuildConfirm(s);
            Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            return S_FALSE;
        case kNextButton:  // from the ways page: where the originals go, or the confirmation
            if (AsksWhere(s, s.result.mode)) {
                s.whereFor = s.result.mode;
                s.browseChosen = false;
                s.vortexChosen = false;
                BuildWhere(s);
                Navigate(s, a_hwnd, Page::kWhere, s.where);
            } else {
                s.wayChosen = true;
                s.viaWhere = false;
                BuildConfirm(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            }
            return S_FALSE;
        case kWhereNextButton:
            if (s.vortexChosen) {  // every archive as copies in our Vortex mod
                ResetBackupFolder(s);
                s.result.mode = Mode::kVortexCopies;
                s.wayChosen = true;
                s.viaWhere = true;
                BuildConfirm(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            } else if (!s.browseChosen) {  // the default place
                ResetBackupFolder(s);
                s.result.mode = s.whereFor;
                s.wayChosen = true;
                s.viaWhere = true;
                BuildConfirm(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            } else if (ChooseBackupFolder(s, a_hwnd)) {  // a folder that cannot hold the backups is refused; the page stays
                s.result.mode = FolderModeFor(s, s.whereFor);
                s.wayChosen = true;
                s.viaWhere = true;
                BuildConfirm(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            }
            return S_FALSE;
        case kBackButton:
        case kChangeButton:
            if (a_wp == kBackButton && s.page == Page::kConfirm && s.viaWhere) {  // back to where they go
                BuildWhere(s);
                Navigate(s, a_hwnd, Page::kWhere, s.where);
                return S_FALSE;
            }
            // Back to the ways (the mod manager page) or the first page, from the default backup folder.
            s.wayChosen = false;
            s.viaWhere = false;
            ResetBackupFolder(s);
            if (!s.ways.empty()) {
                SelectWay(s, s.wayChoice);
                BuildWays(s);
                BuildConfirmMod(s);  // the ways page
                Navigate(s, a_hwnd, Page::kWays, s.confirm);
                return S_FALSE;
            }
            if (s.zipOnly) SetZipNote(s);
            else SetBackupNote(s);
            Navigate(s, a_hwnd, Page::kChoice, s.choice);
            return S_FALSE;
        case kRepackButton:
            s.result.action = Action::kRepacked;
            Navigate(s, a_hwnd, Page::kProgress, s.progress);
            return S_FALSE;
        case kNeverButton:  // closes the dialog: nothing changes, and these archives are not offered again
            if (!ConfirmDecline(s, a_hwnd))
                return S_FALSE;
            s.result.declined = true;
            break;
        case kStopButton:
        case IDCANCEL:
            if (s.page == Page::kProgress) {  // never close mid-archive
                s.cancel.store(true);
                SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kStopButton, FALSE);
                UpdateProgress(s, a_hwnd);
                return S_FALSE;
            }
            break;  // before repacking: closed, nothing changes, offered again next start (kCancelled)
        default:  // OK on the result page
            break;
        }
        break;
    case TDN_TIMER:
        if (s.page != Page::kProgress || !s.worker.joinable())
            break;
        if (s.finished.load()) {
            s.worker.join();
            BuildDone(s);
            Navigate(s, a_hwnd, Page::kDone, s.done);
        } else {
            UpdateProgress(s, a_hwnd);
        }
        break;
    default:
        break;
    }
    return S_OK;
}

// Our own Common Controls 6 manifest (resource 2 in a DLL, 1 in an EXE),
// activated for the lifetime of this object.
struct CommonControls6
{
    HANDLE actCtx{ INVALID_HANDLE_VALUE };
    ULONG_PTR cookie{ 0 };
    bool activated{ false };
    HMODULE comctl{ nullptr };
    TaskDialogIndirectFn taskDialog{ nullptr };

    CommonControls6()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&Size), &self);
        for (const auto id : { 2, 1 }) {
            ACTCTXW ctx{};
            ctx.cbSize = sizeof(ctx);
            ctx.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID;
            ctx.hModule = self;
            ctx.lpResourceName = MAKEINTRESOURCEW(id);
            actCtx = CreateActCtxW(&ctx);
            if (actCtx != INVALID_HANDLE_VALUE) break;
        }
        activated = actCtx != INVALID_HANDLE_VALUE && ActivateActCtx(actCtx, &cookie);
        comctl = LoadLibraryW(L"comctl32.dll");
        taskDialog = comctl ? reinterpret_cast<TaskDialogIndirectFn>(GetProcAddress(comctl, "TaskDialogIndirect")) : nullptr;
    }
    ~CommonControls6()
    {
        if (comctl) FreeLibrary(comctl);
        if (activated) DeactivateActCtx(0, cookie);
        if (actCtx != INVALID_HANDLE_VALUE) ReleaseActCtx(actCtx);
    }
    CommonControls6(const CommonControls6&) = delete;
    CommonControls6& operator=(const CommonControls6&) = delete;
};

void BuildProgress(State& s, const wchar_t* a_title)
{
    s.stopButton[0] = { kStopButton, L"Stop after this archive" };
    auto& g = s.progress;
    g = {};
    g.cbSize = sizeof(g);
    g.dwFlags = TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_SIZE_TO_CONTENT;
    g.pszWindowTitle = kTitle;
    g.pszMainInstruction = a_title;
    g.pszContent = L"Preparing\x2026";
    g.pButtons = s.stopButton;
    g.cButtons = 1;
    g.pfCallback = Callback;
    g.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// Plain message boxes for hosts without Common Controls 6. Same rules: a choice
// is required, and only a disk with room for neither mode lets the game continue.
Result RunWithMessageBoxes(State& s)
{
    s.wayChosen = true;  // no "where" page: the default place
    // Cancel is "not now"; asked once more whether to leave these archives out until they change.
    const auto putOff = [&s] {
        const auto ask = L"Offer these archives again the next time you start the game?\n\nYes: ask again next "
                         L"time.\nNo: don't offer them again until a mod or game update changes them.";
        if (MessageBoxW(nullptr, ask, kTitle, MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDNO)
            s.result.declined = true;
        return s.result;
    };
    const auto finish = [&s] {
        s.result.action = Action::kRepacked;
        StartWorker(s);
        s.worker.join();
        BuildDone(s);
        const auto summary = s.doneContent + (s.doneDetails.empty() ? L"" : L"\n\n" + s.doneDetails);
        MessageBoxW(nullptr, summary.c_str(), s.doneTitle.c_str(), MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        return s.result;
    };
    if (s.modChoice && s.ways.empty()) {
        const auto ask = s.modChoiceText + L"?\n\nYes: repack them too.\nNo: only the game's own archives.";
        if (MessageBoxW(nullptr, ask.c_str(), kOfferTitle, MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDNO)
            SetWithMods(s, false);
    }
    if (s.zipOnly) {  // the one way, into the default folder
        s.result.mode = Mode::kZipCopies;
        BuildConfirm(s);
        if (!s.enoughSpace) {
            MessageBoxW(nullptr, s.confirmContent.c_str(), kTitle, MB_OK | MB_ICONERROR | MB_TOPMOST);
            return s.result;
        }
        const auto text = s.confirmContent + L"\n\n" + s.warning + L"\n\nOK: repack now.  Cancel: leave them as they are.";
        if (MessageBoxW(nullptr, text.c_str(), s.confirmTitle.c_str(),
                MB_OKCANCEL | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND) != IDOK)
            return putOff();
        return finish();
    }
    if (RepackJob::IsMo2(s.result.mode) || s.vortexOnly || !s.ways.empty()) {  // the preselected way
        BuildConfirm(s);
        if (!s.enoughSpace) {
            MessageBoxW(nullptr, s.confirmContent.c_str(), kTitle, MB_OK | MB_ICONERROR | MB_TOPMOST);
            return s.result;
        }
        const auto text = s.confirmContent + L"\n\n" + s.warning + L"\n\nOK: repack now.  Cancel: leave them as they are.";
        if (MessageBoxW(nullptr, text.c_str(), s.confirmTitle.c_str(),
                MB_OKCANCEL | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND) != IDOK)
            return putOff();  // nothing changes
        return finish();
    }
    for (;;) {
        const auto ask = std::format(L"{}\n\nYes: back up the originals.\nNo: replace the originals.\n"
                                     L"Cancel: leave them as they are.",
            s.choiceContent);
        const int choice = MessageBoxW(nullptr, ask.c_str(), kOfferTitle,
            MB_YESNOCANCEL | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND);
        if (choice == IDCANCEL)
            return putOff();  // nothing changes
        s.result.mode = choice == IDYES ? Mode::kBackup : Mode::kReplace;
        BuildConfirm(s);
        if (!s.enoughSpace) {
            MessageBoxW(nullptr, s.confirmContent.c_str(), kTitle, MB_OK | MB_ICONERROR | MB_TOPMOST);
            if (!s.anyModeFits)
                return s.result;
            continue;
        }
        const auto confirm = s.confirmContent + L"\n\n" + s.warning +
                             L"\n\nOK: repack now.  Cancel: go back and choose again.";
        if (MessageBoxW(nullptr, confirm.c_str(), s.confirmTitle.c_str(),
                MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST) == IDOK)
            break;
    }
    return finish();
}
}  // namespace

Result RunFirstStart(const RepackJob::Plan& a_plan, unsigned a_threads, const std::wstring& a_restoreCommand,
    std::optional<RepackJob::Mode> a_remembered)
{
    State s;
    s.threads = a_threads;
    s.restoreCommand = a_restoreCommand;
    if (!a_plan.OfferCount())
        return s.result;
    // Another mod manager deploys into Data: every archive only as a copy in a zip.
    s.zipOnly = !a_plan.otherManager.empty();
    s.ownFull = s.zipOnly ? a_plan.ForZip() : a_plan;  // the player may choose another backup folder
    s.full = &s.ownFull;
    s.plan = &s.ownFull;
    if (a_plan.CustomBackup()) s.lastFolder = a_plan.backupDir;  // chosen before: the folder picker opens there
    const auto& plan = s.ownFull;
    s.vortexOnly = plan.toRepack.empty();
    // Both the game's own archives and archives of the player's mods: the
    // mods' archives become copies (MO2, Vortex), so the player picks.
    const auto mods = plan.ModArchiveCount();
    s.modChoice = !s.zipOnly && mods && mods < plan.Count();  // a zip takes every archive: no choice
    if (s.modChoice) {
        s.gameOnly = plan.WithoutModArchives();
        if (plan.outputDir.empty()) {
            s.modChoiceText = std::format(L"Also repack the {} from your Vortex mods (copies in a new Vortex mod, about "
                                          L"{} more disk space)",
                Archives(mods), Size(plan.ModArchiveEstimate()));
        } else {
            s.modChoiceText = std::format(L"Also repack the {} from your mods (copies, about {} more disk space)",
                Archives(mods), Size(plan.ModArchiveEstimate()));
        }
    }
    ResetBackupFolder(s);  // the ways and the first page start from the default place; "where" comes after
    BuildWays(s);

    s.choiceContent = std::format(L"{}{}{}{}\n\nWhat should happen to the original files? {}", OfferSummary(plan),
        VortexNote(plan),
        s.modChoice ? L" To save that space, untick the box at the bottom: only the game's own archives are then "
                         L"repacked, now and later, with less speed-up."
                       : L"",
        HardLinkNote(plan), g_cancelNote);
    if (s.zipOnly)
        s.choiceContent = std::format(L"{}\n\n{} deploys your mods, so Faster Archives leaves your files as they are: it "
                                      L"puts repacked copies into a zip that you install as a mod. {}",
            OfferSummary(plan), Capitalized(plan.otherManager), g_cancelNote);
    if (plan.Count() > kListed)
        s.allArchives = AllArchives(plan);
    if (s.modChoice && s.gameOnly.Count() > kListed) {
        s.allArchivesGame = AllArchives(s.gameOnly);
        if (plan.Count() > kListed)
            s.allArchives = AllArchives(plan);  // Offered archives.txt lists every archive offered
    }
    // What stays used afterwards, for the archives these two buttons are about
    // (the Vortex mods' copies have their own figure on the tick box).
    const auto grown = plan.estimatedBytes > plan.sourceBytes ? plan.estimatedBytes - plan.sourceBytes : 0;
    SetBackupNote(s);
    s.replaceNote = std::format(L"Replace the originals\nAbout {} more disk space, the least. Restoring later converts the "
                                L"archives back, but the original files are gone.",
        Size(grown));
    s.choiceButtons[1] = { kReplaceButton, s.replaceNote.c_str() };
    s.choiceButtons[2] = { kNeverButton, kNeverLink };
    if (s.zipOnly) {
        SetZipNote(s);
        s.choiceButtons[1] = { kNeverButton, kNeverLink };
    }

    auto& c = s.choice;
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = kOfferTitle;
    c.pszContent = s.choiceContent.c_str();
    ListAll(s.allArchives, c);
    c.pButtons = s.choiceButtons;
    c.cButtons = s.zipOnly ? 2 : 3;
    c.nDefaultButton = s.zipOnly ? kZipButton : kBackupButton;
    if (s.modChoice) {
        c.pszVerificationText = s.modChoiceText.c_str();
        c.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
    }
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);

    BuildProgress(s, L"Repacking archives\x2026");
    CommonControls6 cc6;

    const bool mo2 = !plan.outputDir.empty();
    const bool remembered = a_remembered && (RepackJob::IsMo2(*a_remembered) == mo2) &&
                            (!s.vortexOnly || !s.ways.empty()) && ((*a_remembered == Mode::kZipCopies) == s.zipOnly);
    if (remembered) {  // the short confirmation names the folder chosen before
        s.ownFull.backupDir = a_plan.backupDir;
        s.gameOnly.backupDir = a_plan.backupDir;
        s.ownFull.zipDir = a_plan.zipDir;
    }
    if (!s.ways.empty()) {
        // Preselected: the way that keeps the most originals and fits the free
        // space (the lowest rank); never "keep nothing" unless nothing else fits.
        // A remembered way is preselected when the player opens the choice again.
        std::size_t pick = 0;
        int best = 1 << 30;
        for (std::size_t i = 0; i < s.ways.size(); ++i) {
            const auto& o = s.ways[i];
            const auto& p = o.withMods || !s.modChoice ? plan : s.gameOnly;
            if (o.rank < best && p.Fits(o.mode)) {
                pick = i;
                best = o.rank;
            }
        }
        // Only Vortex mods' archives: an earlier backup or replace kept them as copies. A way with the
        // originals in a folder is the way that keeps them, answered "Browse" on the "where" page.
        auto rememberedWay = s.vortexOnly && a_remembered && !RepackJob::VortexInPlace(*a_remembered)
            ? Mode::kBackup : a_remembered.value_or(Mode::kBackup);
        if (rememberedWay == Mode::kMo2InPlaceBackup) rememberedWay = Mode::kMo2Mod;
        if (rememberedWay == Mode::kVortexInPlaceBackup) rememberedWay = Mode::kBackup;
        if (rememberedWay == Mode::kMo2ModsBackup) rememberedWay = Mode::kMo2GameInPlace;
        if (rememberedWay == Mode::kVortexModsBackup) rememberedWay = Mode::kReplace;
        if (rememberedWay == Mode::kVortexCopies) rememberedWay = Mode::kBackup;
        if (remembered)
            for (std::size_t i = 0; i < s.ways.size(); ++i)
                if (s.ways[i].mode == rememberedWay && (!s.modChoice || s.ways[i].withMods)) {
                    pick = i;
                    break;
                }
        SelectWay(s, pick);
        if (remembered)  // as chosen before, also when that was not one of these ways
            s.result.mode = s.vortexOnly && !RepackJob::VortexInPlace(*a_remembered) ? Mode::kBackup : *a_remembered;
    }
    if (!s.ways.empty() || s.vortexOnly || remembered) {
        if (s.ways.empty()) {
            // Vortex only: no originals change. No Vortex mods' archives this time: an earlier way that also
            // replaced theirs is the same as backing up or replacing the game's own.
            s.result.mode = !remembered                                    ? Mode::kBackup
                          : *a_remembered == Mode::kVortexInPlaceBackup ? Mode::kBackup
                          : *a_remembered == Mode::kVortexInPlace       ? Mode::kReplace
                                                                        : *a_remembered;
        }
        s.page = !remembered && !s.ways.empty() ? Page::kWays : Page::kConfirm;
        if (remembered) BuildConfirmShort(s);
        else BuildConfirm(s);
    }
    Result result;
    BOOL acknowledged = FALSE;  // without this out-parameter the "I understand" box is created disabled
    const bool onConfirm = s.page == Page::kConfirm || s.page == Page::kWays;
    if (cc6.taskDialog && SUCCEEDED(cc6.taskDialog(onConfirm ? &s.confirm : &s.choice, nullptr, nullptr, &acknowledged))) {
        if (s.worker.joinable()) s.worker.join();  // closed while finishing: wait, never abandon a swap
        result = s.result;
    } else {
        result = RunWithMessageBoxes(s);
    }
    result.backupDir = s.ownFull.backupDir;
    result.zipDir = s.ownFull.zipDir;
    return result;
}

RepackJob::Report RunRestore(const std::filesystem::path& a_dataDir, unsigned a_threads,
    const std::filesystem::path& a_mo2Mod)
{
    State s;
    s.restoring = true;
    s.threads = a_threads;
    s.restoreDir = a_dataDir;
    s.restoreMo2 = a_mo2Mod;
    s.result.mode = Mode::kBackup;  // only selects the restore texts
    s.page = Page::kProgress;
    BuildProgress(s, L"Restoring archives\x2026");
    CommonControls6 cc6;
    if (cc6.taskDialog && SUCCEEDED(cc6.taskDialog(&s.progress, nullptr, nullptr, nullptr))) {
        if (s.worker.joinable()) s.worker.join();
        return s.result.report;
    }
    // No task dialog: restore without progress, then report.
    StartWorker(s);
    s.worker.join();
    BuildDone(s);
    const auto summary = s.doneContent + (s.doneDetails.empty() ? L"" : L"\n\n" + s.doneDetails);
    MessageBoxW(nullptr, summary.c_str(), s.doneTitle.c_str(), MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    return s.result.report;
}

void SetClosingNote(const std::wstring& a_note) { g_closingNote = a_note; }
void SetCancelNote(const std::wstring& a_note) { g_cancelNote = a_note; }

void ShowMo2EnableReminder(const RepackJob::Plan& a_plan)
{
    // A message box cannot scroll: the log names every archive.
    const auto named = [](const std::vector<std::string>& a_names) {
        constexpr std::size_t kShown = 15;
        std::wstring text;
        for (std::size_t i = 0; i < a_names.size() && i < kShown; ++i) text += L"\n\x2022 " + Wide(a_names[i]);
        if (a_names.size() > kShown)
            text += std::format(L"\n\x2022 and {} more, all named in the log", a_names.size() - kShown);
        return text;
    };
    std::wstring text;
    if (const auto n = a_plan.inOverwrite.size())
        text += std::format(
            L"Faster Archives has repacked {} into the mod \"{}\", but the game still reads the {} in Mod Organizer's "
            L"Overwrite, the entry at the very bottom of the mod list. Overwrite outranks every mod, so moving the mod "
            L"cannot change this.\n\n{}\n\nIn Overwrite:{}",
            Archives(n), Mo2Env::kModName, n == 1 ? L"original" : L"originals", OverwriteSteps(),
            named(a_plan.inOverwrite));
    if (const auto n = a_plan.awaitingEnable.size())
        text += (text.empty() ? L"" : L"\n\n") +
                std::format(L"Faster Archives has repacked {} into the mod \"{}\", but Mod Organizer is not using {} "
                            L"yet.\n\nEnable that mod and drag it to the bottom of the mod list, then start the game "
                            L"again.\n\nWaiting:{}",
                    Archives(n), Mo2Env::kModName, n == 1 ? L"it" : L"them", named(a_plan.awaitingEnable));
    if (text.empty())
        return;
    text += std::format(L"\n\nUntil then the game uses the archives it used before.\n\nbOfferRepack=0 in {} turns "
                        L"these messages off.", kIniHint);
    MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}

void ShowZipInstallReminder(const RepackJob::Plan& a_plan)
{
    const auto n = a_plan.awaitingInstall.size();
    if (!n)
        return;
    const auto text = std::format(
        L"Faster Archives has repacked {} into\n{}\nbut {} not installed yet.\n\nInstall that zip with {} as a new mod "
        L"and give it the highest priority, so its archives win over the originals. Until then the game uses the "
        L"archives it used before. Delete the zip to be offered {} again instead.\n\nbOfferRepack=0 in {} turns these "
        L"messages off.",
        Archives(n), a_plan.waitingZip.wstring(), n == 1 ? L"it is" : L"they are", a_plan.otherManager,
        n == 1 ? L"it" : L"them", kIniHint);
    MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}

void ShowVortexEnableReminder(const RepackJob::Plan& a_plan)
{
    if (a_plan.awaitingVortex.empty())
        return;
    const auto text = std::format(
        L"Faster Archives has repacked {} into the Vortex mod \"{}\", but Vortex is not deploying {} yet.\n\n{}\n\n"
        L"Until then the game uses the archives it used before.\n\nbOfferRepack=0 in {} turns these messages off.",
        Archives(a_plan.awaitingVortex.size()), Mo2Env::kModName, a_plan.awaitingVortex.size() == 1 ? L"it" : L"them",
        VortexSteps(), kIniHint);
    MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}
}  // namespace RepackDialog
