#include "RepackDialog.h"

#include "Mo2Env.h"

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <format>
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
#include <ShObjIdl.h>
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
constexpr const wchar_t* kIniHint = L"Data\\SKSE\\Plugins\\FasterArchives.ini";
constexpr int kBackupButton = 101;
constexpr int kReplaceButton = 102;
constexpr int kRepackButton = 201;
constexpr int kBackButton = 202;
constexpr int kChangeButton = 204;
constexpr int kFolderButton = 206;  // the backup folder, chosen with the Windows folder picker
constexpr int kNextButton = 207;    // a backup choice: on to the page that says where the originals go
constexpr const wchar_t* kFolderLabel = L"Choose backup folder\x2026";
constexpr int kStopButton = 301;
constexpr int kProgressRange = 1000;
// The offer pages' width in dialog units: the same on every page, whichever buttons and tick box it has.
constexpr UINT kOfferWidth = 380;

using TaskDialogIndirectFn = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);

std::wstring g_closingNote;
std::wstring g_cancelNote = L"Cancel leaves them as they are for now; Faster Archives asks again the next time you "
                            L"start the game.";
// The way to turn the offer down for good (until the archives change).
constexpr int kNeverButton = 205;
constexpr int kWayFirstRadio = 401;  // MO2 and Vortex: the ways to repack, 401 + index into State::ways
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
    return std::format(L"In Vortex: the repacked archives are in a new mod, \"{}\", separate from Faster Archives "
                       L"itself. Vortex adds it switched off, so enable it on the Mods page. If it is not listed, close and "
                       L"reopen Vortex and choose Apply Changes when it reports mods changed on disk. Then let it win its file "
                       L"conflicts: "
                       L"click its red lightning icon and set it to load after the other mods, or right-click it, choose "
                       L"Manage File Conflicts and pick it for each archive. Keep the original mods enabled even if Vortex "
                       L"flags them as \"Redundant\" (that only means this mod overrides their archives). Then deploy "
                       L"(Vortex also does this by itself when it starts the game). It is used from the next start of the game.",
        Mo2Env::kModName);
}

// Only copies into our Vortex mod: the steps in Vortex, and how to undo.
std::wstring VortexModWarning()
{
    return VortexSteps() + L"\n\nThe copies use the same LZ4 format as Bethesda's archives, so the game reads them with "
                           L"or without Faster Archives. To undo, disable or remove that mod in Vortex.";
}

// Archives repacked inside the mods that hold them: which, and why.
std::wstring InsideNote(const RepackJob::Plan& a_plan)
{
    const auto n = a_plan.toRepackInside.size();
    const auto m = a_plan.toMoveInside.size();
    if (!n && !m)
        return {};
    std::wstring note = L"\n\nBecause " + a_plan.insideReason + L", ";
    if (n)
        note += std::format(L"{} {} repacked inside the mod{} that hold{} {}", Archives(n), n == 1 ? L"is" : L"are",
            n == 1 ? L"" : L"s", n == 1 ? L"s" : L"", n == 1 ? L"it" : L"them");
    if (n && m)
        note += L", and ";
    if (m)
        note += std::format(L"{} repacked earlier {} from \"{}\" into the mod{} {} came from", Archives(m),
            m == 1 ? L"moves" : L"move", Mo2Env::kModName, m == 1 ? L"" : L"s", m == 1 ? L"it" : L"they");
    note += !a_plan.outputDir.empty()
        ? std::wstring(L". Each original stays beside it as a hidden .mohidden file.")
        : L". Vortex keeps deploying them, and copies of the originals go to " + (a_plan.backupDir / L"Vortex").wstring() + L".";
    return note;
}

// How to undo archives repacked inside the mods.
std::wstring InsideUndo(const RepackJob::Plan& a_plan)
{
    return L"Archives repacked inside their mods keep Bethesda's LZ4 format, so the game reads them with or without "
           L"Faster Archives. To put the originals back, double-click \"Restore archives.cmd\" in " +
           a_plan.toolDir.wstring() + L" (also after Faster Archives is removed), or set bRestoreArchives=1 in " +
           std::wstring(kIniHint) + L" and start the game once. Reinstalling a mod also brings back its original "
           L"archives.";
}

// MO2: Overwrite outranks every mod; Create Mod turns it into a mod our copy can be placed below.
std::wstring OverwriteSteps()
{
    return std::wstring(L"Right-click Overwrite, choose Create Mod and tick the new mod. Then drag \"") + Mo2Env::kModName +
           L"\" below it, to the very bottom of the mod list, and start the game again.";
}

// The modes that replace archives where they are: no originals are kept.
std::wstring ReplacedNote(Mode a_mode)
{
    return std::wstring(a_mode == Mode::kMo2GameInPlace ? L"The game's own originals are not kept. "
                                                          : L"The originals are not kept. ") +
           L"Repacked archives use the same LZ4 format as Bethesda's own archives: the game, mod managers, xEdit and "
           L"archive tools read them with or without Faster Archives. Tools that check or patch the exact original files "
           L"(for example downgrade patchers) will not accept them. Steam's \"Verify integrity of game files\" brings back "
           L"the base game's archives, and reinstalling a mod brings back its own.";
}

std::wstring Warning(const RepackJob::Plan& a_plan, Mode a_mode, const std::wstring& a_restore)
{
    if (a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace || a_mode == Mode::kVortexInPlace) {
        std::wstring w = ReplacedNote(a_mode);
        if (a_plan.CopiesIntoOurMod(a_mode))
            w += std::wstring(L"\n\nCopies of your mods' archives go into a new mod: after repacking, press F5 in Mod "
                              L"Organizer to refresh the mod list, enable \"") +
                 Mo2Env::kModName + L"\" (it is added switched off) and drag it to the bottom of the mod list. To undo "
                 L"those, disable or delete it.";
        if (a_mode == Mode::kMo2GameInPlace && a_plan.InsideCount())
            w += L"\n\n" + InsideUndo(a_plan);
        w += L"\n\nThese instructions are saved to " + (a_plan.toolDir / L"How to restore.txt").wstring() + L".";
        return w;
    }
    if (a_mode == Mode::kMo2Mod) {
        std::wstring w;
        if (!a_plan.toRepack.empty())
            w = std::wstring(L"After repacking, in Mod Organizer: press F5 to refresh the mod list, enable \"") +
                Mo2Env::kModName + L"\" (it is added switched off) and drag it to the bottom of the mod list so it "
                L"overrides the original archives. "
                L"It is used from the next start of the game.\n\n"
                L"The copies use the same LZ4 format as Bethesda's archives, so the game reads them with or without "
                L"Faster Archives. To undo, disable or delete that mod in Mod Organizer.";
        if (a_plan.InsideCount())
            w += (w.empty() ? L"" : L"\n\n") + InsideUndo(a_plan);
        if (!a_plan.toRepack.empty())
            w += L"\n\nThese instructions are saved in the mod folder.";
        return w;
    }
    std::wstring w =
        L"Repacked archives use the same LZ4 format as Bethesda's own archives: the game reads them with or "
        L"without Faster Archives, so you can disable or uninstall the mod without restoring anything.\n\n";
    const bool steam = RepackJob::IsSteamManaged(a_plan.dataDir);
    if (a_mode == Mode::kBackup || RepackJob::KeepsInFolder(a_mode)) {
        w += (RepackJob::KeepsGameOriginals(a_mode) ? L"Your originals will be kept in " : L"Your mods' originals will be kept in ") +
             a_plan.backupDir.wstring() +
             L".\n\nTo put them back:\n"
             L"\x2022 double-click \"Restore archives.cmd\" in " + a_plan.toolDir.wstring() +
             L" (also after Faster Archives is removed), or\n"
             L"\x2022 set bRestoreArchives=1 in " + std::wstring(kIniHint) + L" and start the game once through "
             L"SKSE" + (RepackJob::IsMo2(a_mode) ? L" from Mod Organizer" : L"") + L", or\n"
             L"\x2022 run: " + a_restore;
        if (a_plan.CustomBackup())
            w += L"\nKeep that folder until you put them back.";
        else if (a_mode == Mode::kBackup)
            w += L"\nCopying them back into Data also works. That folder is inside the game folder, so uninstalling the "
                 L"game deletes it too.";
        if (!RepackJob::KeepsGameOriginals(a_mode))
            w += std::wstring(L"\n\nThe game's own archives are replaced without a backup.") +
                 (steam ? L" Steam's \"Verify integrity of game files\" restores Bethesda's originals." : L"");
    } else {
        w += L"The originals will not be kept. Every file inside is identical, but the archive files are not "
             L"byte-identical to Bethesda's. The game, mod managers, xEdit and archive tools work normally with "
             L"them; tools that check or patch the exact original files (for example downgrade patchers) will not "
             L"accept them. Reinstalling a mod restores its original archives.";
        if (steam)
            w += L" Steam's \"Verify integrity of game files\" restores Bethesda's original base game archives.";
    }
    if (steam)
        w += L"\n\nSteam does not check game files on its own. \"Verify integrity of game files\", or a game "
             L"update that changes an archive, downloads Steam's original of that archive again; Faster Archives "
             L"then offers to repack it on the next start.";
    if (!a_plan.toVortexMod.empty())
        w += L"\n\nYour Vortex mods stay untouched: their archives are repacked into a new Vortex mod. " + VortexSteps() +
             L" To undo, disable or remove that mod in Vortex.";
    if (a_plan.InsideCount())
        w += L"\n\n" + InsideUndo(a_plan);
    w += L"\n\nThese instructions are saved to " + (a_plan.toolDir / L"How to restore.txt").wstring() + L".";
    return w;
}

constexpr const wchar_t* kOfferTitle = L"Faster Archives has detected unconverted archives";
constexpr std::size_t kListed = 12;  // archives named in the text; the rest under "Show all archives"
// Lines in an expandable section at most, so the expanded dialog still fits a
// 1080p screen with its buttons. Thousands (a large load order) make the task
// dialog taller than Windows allows, and it then opens 0 px high and unusable.
constexpr std::size_t kExpandedMax = 30;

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
    // Only moves: these are repacked already, in our own mod.
    auto text = n == a_plan.toMoveInside.size()
        ? std::format(L"{} repacked earlier into \"{}\" must move into the mod{} {} came from:{}", Archives(n),
              Mo2Env::kModName, n == 1 ? L"" : L"s", n == 1 ? L"it" : L"they", ArchiveLines(a_plan, kListed))
        : std::format(L"{}{} {} unoptimised ({}):{}", Archives(n), a_plan.loadOrderKnown ? L" in your load order" : L"",
              n == 1 ? L"is" : L"are", Size(a_plan.TotalSourceBytes()), ArchiveLines(a_plan, kListed));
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

// Mixed plans: which archives go into the Vortex mod instead (or are replaced in its staging folder). With
// a_choiceBelow the page still asks backup or replace (for the other archives); otherwise a_mode was chosen.
std::wstring VortexNote(const RepackJob::Plan& a_plan, Mode a_mode = Mode::kBackup, bool a_choiceBelow = true)
{
    const auto v = a_plan.toVortexMod.size();
    if (!v || a_plan.toRepack.empty())
        return {};
    if (a_mode == Mode::kVortexInPlace || a_mode == Mode::kVortexInPlaceBackup || a_mode == Mode::kVortexModsBackup)
        return std::format(L"\n\n{} of them {} from your Vortex mods: {} replaced in Vortex's staging folder.", v,
            v == 1 ? L"comes" : L"come", v == 1 ? L"it is" : L"those are");
    const auto others = a_plan.toRepack.size();
    const auto rest = a_choiceBelow ? std::format(L"The choice below is for the other {}.", Archives(others))
                    : std::format(L"The other {} {} replaced where {}{}.", Archives(others), others == 1 ? L"is" : L"are",
                          others == 1 ? L"it is" : L"they are",
                          a_mode == Mode::kBackup ? L", with the originals backed up" : L"");
    return std::format(L"\n\n{} of them {} from your Vortex mods: {} repacked into a new Vortex mod \"{}\", and "
                       L"your mods stay untouched. {}",
        v, v == 1 ? L"comes" : L"come", v == 1 ? L"it is" : L"those are", Mo2Env::kModName, rest);
}

// "C:" for a drive root ("c:\\"), the path itself for a mount point.
std::wstring DriveName(const std::wstring& a_volume)
{
    if (a_volume.size() >= 2 && a_volume[1] == L':')
        return std::wstring(1, static_cast<wchar_t>(std::towupper(a_volume[0]))) + L":";
    return a_volume;
}

// What a way costs: the extra disk space it uses afterwards. With a backup folder on another drive, the
// originals' share there is named apart.
std::wstring Space(const RepackJob::Plan& a_p, Mode a_m)
{
    const auto after = a_p.FinalGrowth(a_m);
    const auto extra = [](std::int64_t a_bytes) {
        return a_bytes > 0 ? std::format(L"about {} extra disk space", Size(static_cast<std::uint64_t>(a_bytes)))
                           : std::wstring(L"no extra disk space");
    };
    if (a_p.UsesBackupFolder(a_m) && a_p.BackupElsewhere(a_m)) {
        const auto backups = a_p.BackupBytes(a_m);
        return std::format(L"{}, backups {} on {}", extra(after - static_cast<std::int64_t>(backups)), Size(backups),
            Drive(a_p.backupDir));
    }
    return extra(after);
}

// Shown only when a disk is too full: how much more must be freed, and where.
std::wstring NoRoomNote(const RepackJob::Plan& a_plan, Mode a_mode)
{
    std::wstring note;
    if (!a_plan.FolderNeeds(a_mode).empty()) {  // the originals kept in the backup folder: every drive involved
        for (const auto& [volume, more] : a_plan.FolderShortages(a_mode))
            note += std::format(L"\n\nDrive {} does not have enough free space: free up {} more.", DriveName(volume),
                Size(more));
        return note;
    }
    if (const auto need = a_plan.NeededBytes(a_mode); a_plan.freeBytes < need)
        note += std::format(L"\n\nDrive {} does not have enough free space: free up {} more.",
            Drive(RepackJob::IsMo2(a_mode)                                     ? a_plan.outputDir
                  : a_plan.toRepack.empty() && a_mode != Mode::kVortexInPlace ? a_plan.vortexModDir
                                                                               : a_plan.dataDir),
            Size(need - a_plan.freeBytes));
    if (const auto need = a_plan.GameNeededBytes(a_mode); need && a_plan.gameFreeBytes < need)
        note += std::format(L"\n\nNot enough free space on {} for the game's own archives: free up {} more.",
            Drive(a_plan.dataDir), Size(need - a_plan.gameFreeBytes));
    if (const auto need = a_plan.vortexOtherDrive ? a_plan.VortexNeededBytes(a_mode) : 0;
        need && a_plan.vortexFreeBytes < need)
        note += std::format(L"\n\nNot enough free space on {} for the Vortex mod: free up {} more.",
            Drive(a_plan.vortexModDir), Size(need - a_plan.vortexFreeBytes));
    return note;
}

// More archives than the text names: the full list under "Show all archives".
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
    kConfirm,
    kBackupPlace,     // a backup choice's second page: where the originals are kept
    kConfirmReplace,  // a choice that keeps no originals: its second page, with the tick box
    kProgress,
    kDone,
};

struct State
{
    Page page{ Page::kChoice };
    const RepackJob::Plan* plan{ nullptr };  // the one in effect: full, or gameOnly
    RepackJob::Plan ownFull;  // the offered plan, with the backup folder the player chooses
    // Both the game's own archives and archives of the player's mods: the player
    // may leave the mods' archives as they are (bRepackModArchives=0).
    const RepackJob::Plan* full{ nullptr };
    std::optional<RepackJob::Plan> gameOnly;
    bool modChoice{ false };
    bool withMods{ true };
    std::wstring modChoiceText;  // the message-box question
    // MO2 and Vortex: the ways to repack (keep the originals, keep the mods' only,
    // keep none; the game's own archives only), one radio button each.
    struct Way
    {
        Mode mode;
        bool withMods;
        int rank;  // how many originals it keeps, most first (0): the preselection takes the first that fits
        std::wstring text;
    };
    std::vector<Way> ways;
    std::size_t wayChoice{ 0 };
    TASKDIALOG_BUTTON radios[6]{};
    unsigned threads{ 1 };
    std::wstring restoreCommand;
    Result result;

    // Page text must outlive navigation.
    std::wstring choiceContent, backupNote, replaceNote, confirmTitle, confirmContent, warning;
    std::wstring allArchives;  // every archive, when there are more than the text names
    std::wstring doneTitle, doneContent, doneDetails;
    TASKDIALOG_BUTTON choiceButtons[3]{};
    TASKDIALOG_BUTTON confirmButtons[4]{};
    TASKDIALOG_BUTTON stopButton[1]{};
    TASKDIALOGCONFIG choice{}, confirm{}, progress{}, done{};
    bool enoughSpace{ false };
    bool anyModeFits{ false };
    bool needAck{ true };  // the confirm page waits for the "I understand" tick
    bool shortPage{ false };  // the confirm page is the short one (the choice made before)
    bool vortexOnly{ false };  // every archive goes into the Vortex mod: no backup/replace choice

    std::thread worker;
    std::atomic<bool> cancel{ false };
    std::atomic<bool> finished{ false };
    // Guarded together under progressMtx so archive index, byte counters and name
    // are always read as a consistent snapshot (never mixing old done with new total).
    std::mutex progressMtx;
    std::size_t index{ 0 };
    std::size_t count{ 1 };
    std::uint64_t archiveDone{ 0 };
    std::uint64_t archiveTotal{ 1 };
    std::wstring currentName;
    std::wstring lastProgressText;
    std::uint64_t totalWeight{ 1 };

    bool restoring{ false };  // the progress pages run Restore() instead of Apply()
    bool restoreInsideOnly{ false };  // under MO2: only the archives repacked inside the mods
    std::filesystem::path restoreDir;
};

HRESULT CALLBACK Callback(HWND a_hwnd, UINT a_msg, WPARAM a_wp, LPARAM, LONG_PTR a_ref);

// Picks way a_index of the MO2 or Vortex page: its mode, and the plan with or without the mods' archives.
// The picture goes beside the lines above the first paragraph break (the archive list). A short list gets
// empty lines below it, so the picture fits there too.
void MakeArtRoom(std::wstring& a_text)
{
#ifdef FA_DIALOG_ART
    constexpr std::ptrdiff_t kLines = 9;
    auto end = a_text.find(L"\n\n");
    if (end == std::wstring::npos) end = a_text.size();
    const auto lines = std::count(a_text.begin(), a_text.begin() + static_cast<std::ptrdiff_t>(end), L'\n') + 1;
    for (auto i = lines; i < kLines; ++i, end += 2) a_text.insert(end, L"\n ");  // an empty line, not a break
#else
    (void)a_text;
#endif
}

void SelectWay(State& s, std::size_t a_index)
{
    s.wayChoice = a_index;
    s.result.mode = s.ways[a_index].mode;
    if (s.modChoice) {
        s.withMods = s.ways[a_index].withMods;
        s.plan = s.withMods ? s.full : &*s.gameOnly;
        s.result.modArchives = s.withMods;
    }
}

// The ways to repack, from the most disk space (every original kept) to the least, one radio button each.
// Each says what it costs: the extra disk space it uses afterwards. The free-space check (Fits) also covers
// what repacking needs for a while.
void BuildWays(State& s)
{
    const auto& plan = *s.full;
    const bool mo2 = !plan.outputDir.empty();
    // Where the originals go, when the player chose a folder (the page after a backup choice).
    const auto to = plan.CustomBackup() ? L" to " + plan.backupDir.wstring() : std::wstring();
    if (mo2) {
        const auto modCount = plan.SizesOf(false).count + plan.InsideCount();
        if (s.modChoice) {
            const auto& g = *s.gameOnly;
            s.ways = {
                { Mode::kMo2InPlaceBackup, true, 0,
                    std::format(L"Everything, back up original files\n{} replaced in place, originals backed up{}; {}",
                        Archives(plan.Count()), to, Space(plan, Mode::kMo2InPlaceBackup)) },
                { Mode::kMo2Mod, true, 1,
                    std::format(L"Everything, in a separate mod, keep original files\n{} repacked into the new mod \"{}\", "
                                L"your game and mod files stay as they are; {}",
                        Archives(plan.Count()), Mo2Env::kModName, Space(plan, Mode::kMo2Mod)) },
                { Mode::kMo2ModsBackup, true, 2,
                    std::format(L"Everything, back up original mod files, replace game files\n{} replaced in place, your "
                                L"mods' originals backed up{}; {}",
                        Archives(plan.Count()), to, Space(plan, Mode::kMo2ModsBackup)) },
                { Mode::kMo2InPlace, true, 5,
                    std::format(L"Everything, replace game and mod files\n{} replaced in place, also in your mods' folders; {}",
                        Archives(plan.Count()), Space(plan, Mode::kMo2InPlace)) },
                { Mode::kMo2InPlaceBackup, false, 3,
                    std::format(L"Only game files, back up original files (less speed-up)\n{} replaced in place, originals "
                                L"backed up{}; {}; your mods' archives will not be changed",
                        Archives(g.Count()), to, Space(g, Mode::kMo2InPlaceBackup)) },
                { Mode::kMo2InPlace, false, 4,
                    std::format(L"Only game files, replace them (less speed-up)\n{} replaced in place; {}; your mods' "
                                L"archives will not be changed",
                        Archives(g.Count()), Space(g, Mode::kMo2InPlace)) },
            };
        } else {
            s.ways = {
                { Mode::kMo2InPlaceBackup, true, 0,
                    std::format(L"Back up original files\n{} replaced in place, originals backed up{}; {}",
                        Archives(plan.Count()), to, Space(plan, Mode::kMo2InPlaceBackup)) },
                { Mode::kMo2Mod, true, 1,
                    std::format(L"Put them in a separate mod, keep original files\n{} repacked into the new mod \"{}\", "
                                L"your original files stay as they are; {}",
                        Archives(plan.Count()), Mo2Env::kModName, Space(plan, Mode::kMo2Mod)) },
                { Mode::kMo2InPlace, true, 5,
                    std::format(L"Replace original files\n{} replaced in place{}; {}", Archives(plan.Count()),
                        modCount ? L" in your mods' folders" : L" in the game folder", Space(plan, Mode::kMo2InPlace)) },
            };
        }
        // PGLite or PGPatcher (or bRepackInsideMods): the mods' archives stay inside their own mods, so there is
        // no separate mod to choose.
        if (plan.InsideCount())
            std::erase_if(s.ways, [](const auto& a_way) { return a_way.mode == Mode::kMo2Mod; });
    } else if (!plan.toVortexMod.empty() || plan.InsideCount()) {
        // Vortex: the game's own archives in Data, the mods' in its staging folder.
        if (s.modChoice || !s.vortexOnly) {
            s.ways = {
                { Mode::kVortexInPlaceBackup, true, 0,
                    std::format(L"{}back up original files\n{} replaced in place, also in Vortex's staging folder, "
                                L"originals backed up{}; {}",
                        s.modChoice ? L"Everything, " : L"", Archives(plan.Count()), to,
                        Space(plan, Mode::kVortexInPlaceBackup)) },
                // Backup mode with the mods' archives: copies of those go into our Vortex mod, the game's own are
                // replaced in place with their originals in the backup folder.
                { Mode::kBackup, true, 1,
                    std::format(L"{}in a separate mod, keep original files\n{} repacked, your mods' into the new mod "
                                L"\"{}\" and the game's own in place with the originals backed up{}; {}",
                        s.modChoice ? L"Everything, " : L"", Archives(plan.Count()), Mo2Env::kModName, to,
                        Space(plan, Mode::kBackup)) },
                { Mode::kVortexModsBackup, true, 2,
                    std::format(L"{}back up original mod files, replace game files\n{} replaced in place, also in Vortex's "
                                L"staging folder, your mods' originals backed up{}; {}",
                        s.modChoice ? L"Everything, " : L"", Archives(plan.Count()), to,
                        Space(plan, Mode::kVortexModsBackup)) },
                { Mode::kVortexInPlace, true, 5,
                    std::format(L"{}replace game and mod files\n{} replaced in place, also in Vortex's staging folder; {}",
                        s.modChoice ? L"Everything, " : L"", Archives(plan.Count()), Space(plan, Mode::kVortexInPlace)) },
            };
            if (!s.modChoice) {  // a capital first letter without "Everything, "
                for (auto& w : s.ways) w.text[0] = static_cast<wchar_t>(std::towupper(w.text[0]));
            } else {
                const auto& g = *s.gameOnly;
                s.ways.push_back({ Mode::kBackup, false, 3,
                    std::format(L"Only game files, back up original files (less speed-up)\n{} replaced in place, originals "
                                L"backed up{}; {}; your mods' archives will not be changed",
                        Archives(g.Count()), to, Space(g, Mode::kBackup)) });
                s.ways.push_back({ Mode::kReplace, false, 4,
                    std::format(L"Only game files, replace them (less speed-up)\n{} replaced in place; {}; your mods' "
                                L"archives will not be changed",
                        Archives(g.Count()), Space(g, Mode::kReplace)) });
            }
        } else {  // only archives of Vortex mods
            const auto vortexCount = plan.toVortexMod.size() + plan.InsideCount();
            s.ways = {
                { Mode::kVortexInPlaceBackup, true, 0,
                    std::format(L"Back up original files\n{} replaced in place in Vortex's staging folder, originals "
                                L"backed up{}; {}",
                        Archives(vortexCount), to, Space(plan, Mode::kVortexInPlaceBackup)) },
                { Mode::kBackup, true, 1,
                    std::format(L"Put them in a separate mod, keep original files\n{} repacked into the new mod \"{}\", "
                                L"your mods stay as they are; {}",
                        Archives(plan.toVortexMod.size()), Mo2Env::kModName, Space(plan, Mode::kBackup)) },
                { Mode::kVortexInPlace, true, 5,
                    std::format(L"Replace original files\n{} replaced in place in Vortex's staging folder; {}",
                        Archives(vortexCount), Space(plan, Mode::kVortexInPlace)) },
            };
        }
        // PGLite or PGPatcher (or bRepackInsideMods): the mods' archives stay inside their own mods, so there is
        // no separate mod to choose.
        if (plan.InsideCount() || plan.toVortexMod.empty())
            std::erase_if(s.ways, [](const auto& a_way) { return a_way.mode == Mode::kBackup && a_way.withMods; });
    } else {
        // No mod manager: the archives in Data, their originals backed up or not.
        s.ways = {
            { Mode::kBackup, true, 0,
                std::format(L"Back up original files\n{} replaced in place, originals backed up{}; {}", Archives(plan.Count()),
                    to, Space(plan, Mode::kBackup)) },
            { Mode::kReplace, true, 5,
                std::format(L"Replace original files\n{} replaced in place; {}", Archives(plan.Count()),
                    Space(plan, Mode::kReplace)) },
        };
    }
}

// The backup folder for both plans (with and without the mods' archives).
void SetBackupDir(State& s, const std::filesystem::path& a_dir)
{
    s.ownFull.backupDir = a_dir;
    if (s.gameOnly) s.gameOnly->backupDir = a_dir;
}

// "Choose backup folder...": the Windows folder picker, starting in the current backup folder. A drive's
// root gets a folder of its own for the backups. True when the player chose a folder that can hold them;
// it then applies to both plans.
bool ChooseBackupFolder(State& s, HWND a_owner)
{
    std::filesystem::path chosen;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog* picker = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
        DWORD options = 0;
        picker->GetOptions(&options);
        picker->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        picker->SetTitle(L"Choose where Faster Archives keeps your original archives");
        picker->SetOkButtonLabel(L"Use this folder");
        std::error_code ec;
        auto start = s.full->backupDir;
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
    if (!chosen.has_relative_path())  // a drive: the backups get a folder of their own there
        chosen /= L"Faster Archives Backup";
    if (const auto why = RepackJob::BackupFolderProblem(*s.full, chosen); !why.empty()) {
        const auto text = std::format(L"Faster Archives cannot keep your original archives in\n{}\n\n{}. Choose another "
                                      L"folder, for example one on another drive.",
            chosen.wstring(), why);
        MessageBoxW(a_owner, text.c_str(), kTitle, MB_OK | MB_ICONWARNING);
        return false;
    }
    SetBackupDir(s, chosen);
    return true;
}

// MO2 or Vortex: one confirmation page. With more than one way to repack (keep
// the originals, or keep none) they are radio buttons, and the page follows the choice.
void BuildConfirmMod(State& s)
{
    s.shortPage = false;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    // A choice page: Next leads to where the originals go (a backup choice) or to the confirmation; the tick box
    // is on that page.
    const bool toPlace = p.UsesBackupFolder(mode);
    s.needAck = false;
    s.enoughSpace = p.Fits(mode);
    s.anyModeFits = s.enoughSpace;
    s.confirmTitle = p.Count() == p.toMoveInside.size() ? L"Faster Archives moves repacked archives into their mods"
                                                        : kOfferTitle;
    // Copies into our own mod (MO2's, or Vortex's with only Vortex mods' archives).
    const bool toOurMod = mode == Mode::kMo2Mod ? !p.toRepack.empty()
                        : mode == Mode::kBackup && s.vortexOnly ? !p.toVortexMod.empty()
                                                                : p.CopiesIntoOurMod(mode);
    const std::wstring vortexKept = !p.toVortexMod.empty()
        ? std::format(L" Copies of your Vortex mods' archives go into a new Vortex mod \"{}\"; your mods stay as they are.",
              Mo2Env::kModName)
        : std::wstring();
    std::wstring what;
    switch (mode) {
    case Mode::kMo2Mod:
    case Mode::kBackup:
        if (mode == Mode::kBackup && !s.vortexOnly) {
            what = std::wstring(p.toVortexMod.empty() ? L"The archives are replaced where they are"
                                                      : L"The game's own archives are replaced where they are") +
                   L". On the next page you choose where their originals are kept." + vortexKept;
        } else if (toOurMod) {
            what = std::format(L"Faster Archives repacks {} into a new {}mod \"{}\":\n{}{}",
                p.InsideCount() ? L"the game's own archives" : L"them", s.vortexOnly ? L"Vortex " : L"", Mo2Env::kModName,
                (s.vortexOnly ? p.vortexModDir : p.outputDir).wstring(),
                p.InsideCount() ? L"" : L"\nYour original files and mods stay untouched.");
        }
        what += InsideNote(p);
        break;
    case Mode::kReplace:
        what = std::wstring(p.toVortexMod.empty() ? L"The archives are replaced; their originals are not kept."
                                                  : L"The game's own archives are replaced; their originals are not kept.") +
               vortexKept + InsideNote(p);
        break;
    case Mode::kMo2GameInPlace:
        what = std::wstring(L"The game's own archives are replaced in the game folder; their originals are not kept.") +
               (p.CopiesIntoOurMod(mode)
                       ? std::format(L" Copies of your mods' archives go into a new mod \"{}\"; your mods stay as they are.",
                             Mo2Env::kModName)
                       : std::wstring()) +
               InsideNote(p);
        break;
    case Mode::kMo2InPlace:
        what = p.SizesOf(false).count || p.InsideCount()
            ? L"The archives are replaced where they are, in the game folder and in your mods' folders: no originals are kept."
            : L"The archives are replaced in the game folder: no originals are kept.";
        break;
    case Mode::kVortexInPlace:
        what = p.toRepack.empty()
            ? L"Your Vortex mods' archives are replaced in Vortex's staging folder: no originals are kept."
            : L"The archives are replaced where they are, in the game folder and in Vortex's staging folder: no originals "
              L"are kept.";
        break;
    case Mode::kMo2InPlaceBackup:
    case Mode::kVortexInPlaceBackup:
    case Mode::kMo2ModsBackup:
    case Mode::kVortexModsBackup:
        what = std::wstring(RepackJob::IsMo2(mode)
                       ? (p.SizesOf(false).count || p.InsideCount()
                                 ? L"The archives are replaced where they are, in the game folder and in your mods' folders"
                                 : L"The archives are replaced in the game folder")
                       : (p.toRepack.empty() ? L"Your Vortex mods' archives are replaced in Vortex's staging folder"
                                             : L"The archives are replaced where they are, in the game folder and in "
                                               L"Vortex's staging folder")) +
               (RepackJob::KeepsGameOriginals(mode)
                       ? L". On the next page you choose where their originals are kept."
                       : L". The game's own originals are not kept; on the next page you choose where your mods' "
                         L"originals are kept.");
        break;
    }
    if (what.rfind(L"\n\n", 0) == 0) what.erase(0, 2);  // InsideNote alone
    s.confirmContent = OfferSummary(p) + L"\n\n" + (s.ways.size() > 1 ? L"Choose how much disk space Faster Archives may use. " : L"") + what;
    s.confirmContent += NoRoomNote(p, mode);
    if (!s.enoughSpace) {
        bool other = false;  // another way fits
        for (const auto& w : s.ways)
            other = other || (w.withMods || !s.modChoice ? *s.full : *s.gameOnly).Fits(w.mode);
        s.anyModeFits = other;
        s.confirmContent += toPlace ? L" On the next page you can choose a backup folder on another drive."
                          : other ? L" Choose a way that needs less disk space, or free up space."
                                  : L" The game will start with the original archives; Faster Archives asks again the "
                                    L"next time you start the game.";
    }
    if (s.ways.size() > 1)  // the question the choices below answer
        s.confirmContent += s.modChoice ? L"\n\nWhich archives should be repacked?" : L"\n\nWhat should happen to the original files?";
    MakeArtRoom(s.confirmContent);
    s.warning = mode == Mode::kBackup && s.vortexOnly
        ? VortexModWarning()
        : Warning(p, mode, s.restoreCommand);  // shown by the message-box fallback; the next page has its own
    UINT buttons = 0;
    s.confirmButtons[buttons++] = { kNextButton, L"Next" };
    s.confirmButtons[buttons++] = { kNeverButton, kNeverLabel };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
    c.cxWidth = kOfferWidth;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;  // blue on every choice
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.allArchives, c);
    // No footer: where the originals go and how to undo is on the next page.
    c.pButtons = s.confirmButtons;
    c.cButtons = buttons;
    c.nDefaultButton = kNextButton;
    if (s.ways.size() > 1) {
        for (std::size_t i = 0; i < s.ways.size() && i < std::size(s.radios); ++i)
            s.radios[i] = { kWayFirstRadio + static_cast<int>(i), s.ways[i].text.c_str() };
        c.pRadioButtons = s.radios;
        c.cRadioButtons = static_cast<UINT>((std::min)(s.ways.size(), std::size(s.radios)));
        c.nDefaultRadioButton = kWayFirstRadio + static_cast<int>(s.wayChoice);
    }
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// A backup choice's second page: where the originals are kept, as an installer shows its destination folder.
// The game folder's Faster Archives\Backup is filled in (on the same drive: renamed there, nothing copied);
// Browse picks another folder, on any drive, and the line and its cost follow.
void BuildBackupPlace(State& s)
{
    s.needAck = false;  // no tick box: the player chose this way on the first page and pressed Next
    s.shortPage = false;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.enoughSpace = p.Fits(mode);
    s.anyModeFits = s.enoughSpace;
    s.confirmTitle = L"Where should Faster Archives keep your original archives?";
    // Which originals are kept, listed as on the first page (the picture goes beside the list).
    const bool all = RepackJob::KeepsGameOriginals(mode);
    std::size_t kept = 0;
    std::wstring lines;
    // Backup mode keeps only the originals of toRepack (listed first) in the folder: the Vortex mods' archives
    // are copied into our Vortex mod instead.
    const auto listed = mode == Mode::kBackup ? p.toRepack.size() : p.Count();
    for (std::size_t i = 0; i < listed; ++i) {
        const auto& c = p.At(i);
        if (!all && !c.fromMod) continue;
        if (++kept <= kListed) lines += std::format(L"\n\x2022 {} ({})", c.path.filename().wstring(), Size(c.info.fileSize));
    }
    if (kept > kListed) lines += std::format(L"\n\x2022 and {} more", kept - kListed);
    const auto v = p.toVortexMod.size();
    const auto copies = mode != Mode::kBackup || !v ? std::wstring()
                      : v == 1 ? std::format(L"\n\nA copy of the archive from your Vortex mods goes into the new mod \"{}\", "
                                             L"and your mods stay as they are.", Mo2Env::kModName)
                               : std::format(L"\n\nCopies of the {} archives from your Vortex mods go into the new mod "
                                             L"\"{}\", and your mods stay as they are.", v, Mo2Env::kModName);
    s.confirmContent = std::format(L"The originals of {}{} ({}) are kept in a backup folder:{}{}\n\nYou can put them back "
                                   L"at any time. A folder on another drive saves the space on this one: choose it with "
                                   L"Browse.\n\nThe originals go to:\n{} \x2014 {}",
        all ? L"" : L"your mods' ", Archives(kept), Size(p.BackupBytes(mode)), lines, copies, p.backupDir.wstring(),
        Space(p, mode));
    s.confirmContent += NoRoomNote(p, mode);
    if (!s.enoughSpace)
        s.confirmContent += L" Choose a folder on another drive with Browse, or go back.";
    MakeArtRoom(s.confirmContent);
    s.warning = Warning(p, mode, s.restoreCommand);
    s.confirmButtons[0] = { kRepackButton, L"Repack now" };
    s.confirmButtons[1] = { kFolderButton, L"Browse\x2026" };
    s.confirmButtons[2] = { kBackButton, L"Back" };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
    c.cxWidth = kOfferWidth;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = 3;
    c.nDefaultButton = kRepackButton;
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// A choice that keeps no originals: what is replaced, what it costs, and how to get originals back (the
// footer), before Repack now. The separate mod's page too: what goes into it, and the steps in Mod Organizer.
void BuildConfirmReplace(State& s)
{
    s.needAck = false;  // no tick box: the player chose this way on the first page and pressed Next
    s.shortPage = false;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.enoughSpace = p.Fits(mode);
    s.anyModeFits = s.enoughSpace;
    auto lines = ArchiveLines(p, kListed);
    if (p.Count() > kListed) lines += std::format(L"\n\x2022 and {} more", p.Count() - kListed);
    // Vortex mods' archives only, in backup mode: copies into our Vortex mod, nothing kept in a backup folder.
    const bool vortexMod = mode == Mode::kBackup && p.toRepack.empty() && !p.toVortexMod.empty();
    if (mode == Mode::kMo2Mod || vortexMod) {  // copies into our own mod: nothing is replaced
        s.confirmTitle = L"Put the repacked archives in a separate mod?";
        s.confirmContent = std::format(L"{} ({}) {} repacked into the new {}mod \"{}\", and your original files stay as "
                                       L"they are:{}\n\nThe mod's folder:\n{}\n\nThis costs {}.",
            Archives(p.Count()), Size(p.TotalSourceBytes()), p.Count() == 1 ? L"is" : L"are", vortexMod ? L"Vortex " : L"",
            Mo2Env::kModName, lines, (vortexMod ? p.vortexModDir : p.outputDir).wstring(), Space(p, mode));
    } else {
        s.confirmTitle = L"Replace the original archives?";
        s.confirmContent = std::format(L"{} ({}) {} replaced where {}, without keeping the originals:{}\n\nThis costs {}.",
            Archives(p.Count()), Size(p.TotalSourceBytes()), p.Count() == 1 ? L"is" : L"are",
            p.Count() == 1 ? L"it is" : L"they are", lines, Space(p, mode));
    }
    s.confirmContent += NoRoomNote(p, mode);
    if (!s.enoughSpace)
        s.confirmContent += L" Go back and choose a way that needs less disk space, or free up space.";
    MakeArtRoom(s.confirmContent);
    s.warning = vortexMod ? VortexModWarning() : Warning(p, mode, s.restoreCommand);
    s.confirmButtons[0] = { kRepackButton, L"Repack now" };
    s.confirmButtons[1] = { kBackButton, L"Back" };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
    c.cxWidth = kOfferWidth;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = 2;
    c.nDefaultButton = kRepackButton;
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

void BuildConfirm(State& s)
{
    if (RepackJob::IsMo2(s.result.mode) || s.vortexOnly || !s.ways.empty()) {
        BuildConfirmMod(s);
        return;
    }
    s.needAck = true;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.enoughSpace = p.Fits(mode);
    s.confirmTitle = std::format(L"Repack {} ({}, {})?", Archives(p.Count()), Size(p.TotalSourceBytes()),
        mode == Mode::kBackup ? L"originals backed up" : L"originals replaced");
    s.confirmContent = ArchiveLines(p, kListed).substr(1);  // drop the first line break
    if (p.Count() > kListed)
        s.confirmContent += std::format(L"\n\x2022 and {} more", p.Count() - kListed);
    s.confirmContent += VortexNote(p, mode, false) + InsideNote(p) + NoRoomNote(p, mode);
    if (!s.enoughSpace && mode == Mode::kBackup && p.Fits(Mode::kReplace))
        s.confirmContent += L" Or go back and choose to replace the originals, which needs less.";
    s.anyModeFits = p.Fits(Mode::kBackup) || p.Fits(Mode::kReplace);
    if (!s.anyModeFits)
        s.confirmContent += L"\n\nThe game will start with the original archives. Faster Archives asks again "
                            L"the next time you start the game.";
    if (s.enoughSpace)
        s.confirmContent += L"\n\n" + g_cancelNote;
    s.warning = Warning(p, mode, s.restoreCommand);
    s.confirmButtons[0] = { kRepackButton, L"Repack now" };
    s.confirmButtons[1] = { kBackButton, L"Back" };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SIZE_TO_CONTENT | TDF_ALLOW_DIALOG_CANCELLATION;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = s.enoughSpace ? TD_WARNING_ICON : TD_ERROR_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.allArchives, c);
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = 2;
    c.nDefaultButton = kBackButton;
    if (s.enoughSpace)
        c.pszVerificationText = mode == Mode::kBackup ? L"I understand where my original archives are kept"
                                                      : L"I understand that the original archive files are not kept";
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
}

// The user chose before: confirm repacking the new or updated archives the
// same way. No tick needed again; the earlier choice can still be changed.
void BuildConfirmShort(State& s)
{
    s.needAck = false;
    s.shortPage = true;
    const auto& p = *s.plan;
    const auto mode = s.result.mode;
    s.enoughSpace = p.Fits(mode);
    bool other = false;  // another way fits
    for (const auto& w : s.ways)
        other = other || (w.withMods || !s.modChoice ? *s.full : *s.gameOnly).Fits(w.mode);
    s.anyModeFits = s.enoughSpace || other ||
                    (!RepackJob::IsMo2(mode) && (p.Fits(Mode::kBackup) || p.Fits(Mode::kReplace)));
    // Only Vortex mods' archives in backup mode: copies into our Vortex mod (the separate mod).
    const bool vortexMod = mode == Mode::kBackup && p.toRepack.empty() && !p.toVortexMod.empty();
    const wchar_t* how = vortexMod                    ? L"into the separate Vortex mod, as you chose before"
                       : mode == Mode::kBackup        ? L"with the originals backed up, as you chose before"
                       : mode == Mode::kReplace       ? L"replacing the originals, as you chose before"
                       : mode == Mode::kMo2GameInPlace ? L"replacing the game's own archives, as you chose before"
                       : mode == Mode::kMo2InPlace || mode == Mode::kVortexInPlace
                           ? L"replacing them where they are, as you chose before"
                       : RepackJob::KeepsInFolder(mode) && !RepackJob::KeepsGameOriginals(mode)
                           ? L"replacing them where they are with your mods' originals backed up, as you chose before"
                       : RepackJob::KeepsInFolder(mode)
                           ? L"replacing them where they are with the originals backed up, as you chose before"
                       : p.toRepack.empty() ? L"inside the mods that hold them"
                                            : L"into the Mod Organizer mod, as before";
    s.confirmTitle = p.Count() == p.toMoveInside.size() ? L"Faster Archives moves repacked archives into their mods"
                                                        : kOfferTitle;
    s.confirmContent = std::format(L"{}\n\nRepack {} now, {}?{}{}{}{}", OfferSummary(p),
        p.Count() == 1 ? L"it" : L"them", how, VortexNote(p, mode, false), InsideNote(p), HardLinkNote(p),
        NoRoomNote(p, mode));
    if (!s.enoughSpace)
        s.confirmContent += s.anyModeFits ? L" Or change the choice."
                                          : L" The game starts with the original archives; Faster Archives asks "
                                            L"again next time.";
    MakeArtRoom(s.confirmContent);
    s.warning = vortexMod ? std::wstring()
              : mode != Mode::kMo2Mod ? L"To restore later: " + (p.toolDir / L"How to restore.txt").wstring()
              : !p.toRepack.empty()
                  ? std::wstring(L"The copies are used from the next start of the game. To undo, disable or delete \"") +
                        Mo2Env::kModName + L"\" in Mod Organizer."
                  : std::wstring();
    if (p.InsideCount())
        s.warning += (s.warning.empty() ? L"" : L"\n\n") + InsideUndo(p);
    if (vortexMod)
        s.warning = VortexModWarning();
    else if (!RepackJob::IsMo2(mode) && mode != Mode::kVortexInPlace && mode != Mode::kVortexInPlaceBackup &&
             mode != Mode::kVortexModsBackup && !p.toVortexMod.empty())
        s.warning += L"\n\n" + VortexSteps() + L" To undo, disable or remove that mod in Vortex.";
    if (p.UsesBackupFolder(mode))
        s.confirmContent += (RepackJob::KeepsGameOriginals(mode) ? L"\n\nThe originals are backed up to "
                                                                 : L"\n\nYour mods' originals are backed up to ") +
                            p.backupDir.wstring() + L".";
    UINT buttons = 0;
    s.confirmButtons[buttons++] = { kRepackButton, L"Repack now" };
    if (s.ways.size() > 1 || !RepackJob::IsMo2(mode))  // another way to change to
        s.confirmButtons[buttons++] = { kChangeButton, L"Change the choice" };
    if (p.UsesBackupFolder(mode)) s.confirmButtons[buttons++] = { kFolderButton, kFolderLabel };
    s.confirmButtons[buttons++] = { kNeverButton, kNeverLabel };

    auto& c = s.confirm;
    c = {};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
    c.cxWidth = kOfferWidth;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = s.confirmTitle.c_str();
    c.pszContent = s.confirmContent.c_str();
    ListAll(s.allArchives, c);
    c.pszFooter = s.warning.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pButtons = s.confirmButtons;
    c.cButtons = buttons;
    c.nDefaultButton = kRepackButton;
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);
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
        s.doneTitle = r.cancelled ? L"Restoring stopped" : (r.failed ? L"Restoring finished with problems" : L"Archives restored");
        s.doneContent = std::format(L"{} put back.", Archives(r.done, L"original"));
        if (!r.done && !r.failed && !r.cancelled)
            s.doneContent = L"There were no original archives to put back: Faster Archives kept none (archives "
                            L"replaced without a backup), or they were put back already. Steam's \"Verify integrity "
                            L"of game files\" brings back the base game's archives, and reinstalling a mod brings "
                            L"back its own.";
        if (r.failed)
            s.doneContent += std::format(L"\n{} could not be restored; see the details. Start the game again "
                                         L"with bRestoreArchives=1 to retry.", Archives(r.failed));
        if (r.cancelled)
            s.doneContent += L"\nThe remaining archives are still repacked. Start the game again with "
                             L"bRestoreArchives=1 to finish.";
    } else {
        const auto& p = *s.plan;
        const std::size_t left = p.Count() - (std::min)(p.Count(), r.done + r.failed + r.skipped);
        s.doneTitle = r.lowSpace ? L"Repacking stopped: the disk is almost full"
                    : r.cancelled ? L"Repacking stopped" : (r.failed ? L"Repacking finished with problems" : L"Repacking finished");
        s.doneContent = std::format(L"{} repacked ({} \x2192 {}).", Archives(r.done), Size(r.bytesBefore), Size(r.bytesAfter));
        if (r.failed)
            s.doneContent += std::format(L"\nNot repacked: {}, left as {}; the game reads {} normally.",
                Archives(r.failed), r.failed == 1 ? L"it was" : L"they were", r.failed == 1 ? L"it" : L"them");
        if (left && r.cancelled)
            s.doneContent += std::format(L"\nNot started: {}. Faster Archives offers {} again on the next start.",
                Archives(left), left == 1 ? L"it" : L"them");
        if (r.lowSpace)
            s.doneContent += spaceNote(!r.lowSpaceDir.empty()           ? r.lowSpaceDir
                                       : s.result.mode == Mode::kMo2Mod ? p.outputDir
                                       : s.vortexOnly                  ? p.vortexModDir
                                                                       : p.dataDir,
                std::format(L"Not repacked yet: {}; the game reads {} normally.", Archives(left), left == 1 ? L"it" : L"them"),
                L"start the game: Faster Archives offers them again.");
        // Kept originals: where they are, and the double-click that puts them back.
        const auto restoreLine = (p.UsesBackupFolder(s.result.mode)
                                         ? L"\n\nThe originals are in " + p.backupDir.wstring() + L". To put them back later, double-click"
                                         : std::wstring(L"\n\nTo put the originals back later, double-click")) +
                                 L" \"Restore archives.cmd\" in " + p.toolDir.wstring() + L".";
        if (RepackJob::IsMo2(s.result.mode)) {
            if (RepackJob::KeepsInFolder(s.result.mode) && r.done) s.doneContent += restoreLine;
            if (p.CopiesIntoOurMod(s.result.mode) && r.done) {
                s.doneContent += std::wstring(L"\n\nBefore you start the game again, press F5 in Mod Organizer to "
                                              L"refresh the mod list, enable \"") +
                                 Mo2Env::kModName + L"\" (it is added switched off) and drag it to the bottom of the "
                                 L"mod list. Its folder: " +
                                 p.outputDir.wstring();
                std::size_t inOverwrite = 0;  // copies that cannot win where they are
                for (const auto& c : p.toRepack) inOverwrite += Mo2Env::InOverwrite(c.realSource);
                if (inOverwrite)
                    s.doneContent += std::format(L"\n\n{} {} in Mod Organizer's Overwrite, which outranks every mod. {}",
                        Archives(inOverwrite), inOverwrite == 1 ? L"is" : L"are", OverwriteSteps());
            }
            if (p.InsideCount() || s.result.mode != Mode::kMo2Mod)
                s.doneContent += L"\n\nArchives repacked where they are are used right away.";
        } else {
            if (r.updatedInPlace)
                s.doneContent += std::format(L"\n\n{} that Vortex already deploys from \"{}\" {} updated there: the "
                                             L"game uses {} right away, nothing to do in Vortex.",
                    Archives(r.updatedInPlace), Mo2Env::kModName, r.updatedInPlace == 1 ? L"was" : L"were",
                    r.updatedInPlace == 1 ? L"it" : L"them");
            if (r.vortexDone)
                s.doneContent += L"\n\nBefore you start the game again: " + VortexSteps();
            if (RepackJob::KeepsRestorableOriginals(p, s.result.mode))
                s.doneContent += restoreLine;
            else if (!p.toRepack.empty())
                s.doneContent += L"\n\nTo restore later: " + (p.toolDir / L"How to restore.txt").wstring();
        }
    }
    if (!g_closingNote.empty() && !r.lowSpace && !r.vortexDone)  // no restart onto a full disk or before Vortex deploys
        s.doneContent += L"\n\n" + g_closingNote;
    s.doneDetails.clear();
    for (std::size_t i = 0; i < r.messages.size() && i < kExpandedMax; ++i) s.doneDetails += Wide(r.messages[i]) + L"\n";
    if (r.messages.size() > kExpandedMax)
        s.doneDetails += std::format(L"and {} more, all in repack.log\n", r.messages.size() - kExpandedMax);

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
            std::lock_guard lk(s.progressMtx);
            s.index = i;
            s.count = (std::max)(n, std::size_t{ 1 });
            s.archiveDone = d;
            s.archiveTotal = (std::max)(t, std::uint64_t{ 1 });
            s.currentName = Wide(name);
        };
        try {
            s.result.report = s.restoring ? RepackJob::Restore(s.restoreDir, progress, &s.cancel, s.restoreInsideOnly)
                                          : RepackJob::Apply(*s.plan, s.result.mode, s.threads, progress, &s.cancel);
        } catch (const std::exception& e) {
            ++s.result.report.failed;
            s.result.report.messages.push_back(std::string("unexpected error: ") + e.what());
        } catch (...) {
            ++s.result.report.failed;
            s.result.report.messages.push_back("unexpected error");
        }
        s.finished.store(true);
    });
}

void UpdateProgress(State& s, HWND a_hwnd)
{
    std::size_t i = 0, cnt = 1;
    std::uint64_t done = 0, total = 1;
    std::wstring name;
    {
        std::lock_guard lk(s.progressMtx);
        i = s.index;
        cnt = s.count;
        done = s.archiveDone;
        total = s.archiveTotal;
        name = s.currentName;
    }
    const double frac = std::clamp(static_cast<double>(done) / static_cast<double>(total), 0.0, 1.0);
    std::size_t n = 0;
    double overall = 0.0;
    if (s.restoring) {  // archive sizes are not known up front: count archives
        n = cnt;
        overall = std::clamp((static_cast<double>(i) + frac) / static_cast<double>(n), 0.0, 1.0);
    } else {
        const auto& p = *s.plan;
        n = p.Count();
        std::uint64_t before = 0;
        for (std::size_t k = 0; k < i && k < n; ++k) before += (std::max)(p.At(k).info.fileSize, std::uint64_t{ 1 });
        const double weight = i < n ? static_cast<double>((std::max)(p.At(i).info.fileSize, std::uint64_t{ 1 })) : 0.0;
        overall = std::clamp((static_cast<double>(before) + frac * weight) / static_cast<double>(s.totalWeight), 0.0, 1.0);
    }
    SendMessageW(a_hwnd, TDM_SET_PROGRESS_BAR_POS, static_cast<WPARAM>(overall * kProgressRange), 0);
    const auto text = s.cancel.load()
        ? std::wstring(L"Stopping after the current archive\x2026")
        : std::format(L"Archive {} of {}: {} ({:.0f}%)", (std::min)(i + 1, n), n, name, frac * 100.0);
    if (text != s.lastProgressText) {
        s.lastProgressText = text;
        SendMessageW(a_hwnd, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(text.c_str()));
    }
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
    if (!dc) return;
    HDC mem = CreateCompatibleDC(dc);
    if (!mem) {
        ReleaseDC(a_content, dc);
        return;
    }
    const auto old = SelectObject(mem, g_art.bitmap);
    SelectClipRgn(dc, a_region);
    const BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    const int w = g_art.at.right - g_art.at.left, h = g_art.at.bottom - g_art.at.top;
    GdiAlphaBlend(dc, g_art.at.left, g_art.at.top, w, h, mem, 0, 0, w, h, blend);
    SelectClipRgn(dc, nullptr);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(a_content, dc);
}

void DetachArt(HWND a_content = nullptr)
{
    if (!g_art.content) return;
    if (a_content && a_content != g_art.content) return;
    KillTimer(g_art.content, kArtTimer);
    if (g_art.original && IsWindow(g_art.content))
        SetWindowLongPtrW(g_art.content, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_art.original));
    g_art.content = nullptr;
    g_art.original = nullptr;
    g_art.state = nullptr;
    g_art.shown = false;
}

LRESULT CALLBACK ContentProc(HWND a_hwnd, UINT a_msg, WPARAM a_wp, LPARAM a_lp)
{
    if (a_msg == WM_NCDESTROY) {
        const auto orig = g_art.original;
        DetachArt(a_hwnd);
        return orig ? CallWindowProcW(orig, a_hwnd, a_msg, a_wp, a_lp) : DefWindowProcW(a_hwnd, a_msg, a_wp, a_lp);
    }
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
    const std::wstring* text = s.page == Page::kChoice                                   ? &s.choiceContent
                             : s.page == Page::kConfirm || s.page == Page::kBackupPlace ||
                                       s.page == Page::kConfirmReplace
                                   ? &s.confirmContent
                                                                                        : nullptr;
    if (!text) {
        if (g_art.shown && g_art.content) {
            g_art.shown = false;
            InvalidateRect(g_art.content, nullptr, TRUE);
        }
        return;
    }
    if (!LoadArt())
        return;
    HWND content = FindWindowExW(a_dialog, nullptr, L"DirectUIHWND", nullptr);
    if (!content)
        return;
    if (content != g_art.content) {
        DetachArt();
        g_art.content = content;
        g_art.original = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(content, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ContentProc)));
    }
    g_art.state = &s;
    const bool wasShown = g_art.shown;
    g_art.shown = false;
    const std::wstring title = s.page == Page::kChoice ? std::wstring(kOfferTitle) : s.confirmTitle;
    if (Scrolls(a_dialog)) {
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
    if (!dc) return;
    const HFONT body = CreateFontIndirectW(&metrics.lfMessageFont), head = CreateFontIndirectW(&headFont);
    if (!body || !head) {
        if (body) DeleteObject(body);
        if (head) DeleteObject(head);
        ReleaseDC(content, dc);
        return;
    }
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
void DetachArt(HWND = nullptr) {}
#endif

// While Repack now waits for the tick box, the keyboard focus would land on the next button, "Don't offer these
// again", so Enter or Space would decline the offer: the tick box gets it instead, once the page is shown.
constexpr UINT_PTR kFocusTimer = 0xFA02;

void CALLBACK FocusVerification(HWND a_hwnd, UINT, UINT_PTR a_id, DWORD)
{
    KillTimer(a_hwnd, a_id);
    SendMessageW(a_hwnd, TDM_CLICK_VERIFICATION, FALSE, TRUE);  // left unticked, with the keyboard focus
}

// "Don't offer these again" closes the offer until the archives change: asked first, No by default.
bool ConfirmDecline(const State& s, HWND a_owner)
{
    const auto& p = s.full ? *s.full : *s.plan;
    const auto n = p.Count();
    const auto how = s.needAck ? L"tick the box and choose Repack now"
                   : s.shortPage ? L"choose Repack now"
                                 : L"choose Next";
    const auto text = std::format(L"Leave {} as {} {}?\n\nFaster Archives will not offer {} again until a mod or game "
                                  L"update changes {}. To be offered {} again, delete {}\n\nTo repack {}: choose No, "
                                  L"then {}.",
        n == 1 ? std::wstring(L"this archive") : std::format(L"these {} archives", n), n == 1 ? L"it" : L"they",
        n == 1 ? L"is" : L"are", n == 1 ? L"it" : L"them", n == 1 ? L"it" : L"them", n == 1 ? L"it" : L"them",
        RepackJob::NotRepackedListFor(p.dataDir).wstring(), n == 1 ? L"it" : L"them", how);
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
        if ((s.page == Page::kConfirm || s.page == Page::kBackupPlace || s.page == Page::kConfirmReplace) &&
            (s.needAck || !s.enoughSpace)) {
            // Enabled only once the restore instructions are acknowledged.
            SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kRepackButton, FALSE);
            if (s.needAck)
                SetTimer(a_hwnd, kFocusTimer, 10, FocusVerification);
        } else if (s.page == Page::kProgress && !s.worker.joinable()) {
            SendMessageW(a_hwnd, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, kProgressRange));
            StartWorker(s);
        }
        break;
    case TDN_EXPANDO_BUTTON_CLICKED:
        PlaceArtLater(a_hwnd);
        break;
    case TDN_RADIO_BUTTON_CLICKED:
        // Also sent for the preselected button: only a change rebuilds the page.
        if (s.page == Page::kConfirm && !s.ways.empty()) {
            const auto i = static_cast<std::size_t>(static_cast<int>(a_wp) - kWayFirstRadio);
            if (i < s.ways.size() && i != s.wayChoice) {
                SelectWay(s, i);
                BuildConfirm(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            }
        }
        break;
    case TDN_VERIFICATION_CLICKED:
        if (s.page == Page::kConfirm || s.page == Page::kBackupPlace || s.page == Page::kConfirmReplace)
            SendMessageW(a_hwnd, TDM_ENABLE_BUTTON, kRepackButton, (a_wp && s.enoughSpace) ? TRUE : FALSE);
        break;
    case TDN_BUTTON_CLICKED:
        switch (static_cast<int>(a_wp)) {
        case kBackupButton:
        case kReplaceButton:
            s.result.mode = a_wp == kBackupButton ? Mode::kBackup : Mode::kReplace;
            BuildConfirm(s);
            Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
            return S_FALSE;
        case kChangeButton:
            if (!s.ways.empty()) {  // MO2 and Vortex: the page with the ways
                BuildConfirmMod(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
                return S_FALSE;
            }
            [[fallthrough]];
        case kBackButton:
            if (s.page == Page::kBackupPlace || s.page == Page::kConfirmReplace) {  // back to the ways
                BuildConfirm(s);
                Navigate(s, a_hwnd, Page::kConfirm, s.confirm);
                return S_FALSE;
            }
            Navigate(s, a_hwnd, Page::kChoice, s.choice);
            return S_FALSE;
        case kNextButton:  // a backup choice: where the originals go; otherwise the confirmation
            if (s.plan->UsesBackupFolder(s.result.mode)) {
                BuildBackupPlace(s);
                Navigate(s, a_hwnd, Page::kBackupPlace, s.confirm);
            } else {
                BuildConfirmReplace(s);
                Navigate(s, a_hwnd, Page::kConfirmReplace, s.confirm);
            }
            return S_FALSE;
        case kRepackButton:
            s.result.action = Action::kRepacked;
            Navigate(s, a_hwnd, Page::kProgress, s.progress);
            return S_FALSE;
        case kFolderButton:  // Browse: the texts and the free-space checks follow the new folder
            if (ChooseBackupFolder(s, a_hwnd)) {
                BuildWays(s);
                if (s.page == Page::kBackupPlace) BuildBackupPlace(s);
                else if (s.shortPage) BuildConfirmShort(s);
                else BuildConfirm(s);
                Navigate(s, a_hwnd, s.page, s.confirm);
            }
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
    case TDN_DESTROYED:
        KillTimer(a_hwnd, kFocusTimer);
        DetachArt();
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
    // Cancel is "not now"; asked once more whether to leave these archives out until they change.
    const auto putOff = [&s] {
        const auto ask = L"Offer these archives again the next time you start the game?\n\nYes: ask again next "
                         L"time.\nNo: don't offer them again until a mod or game update changes them.";
        if (MessageBoxW(nullptr, ask, kTitle, MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDNO)
            s.result.declined = true;
        return s.result;
    };
    if (s.ways.size() > 1) {  // the ways, as two questions
        const auto keepAsk = L"Keep the original archives?\n\nYes: keep them (uses more disk space).\nNo: replace them "
                             L"where they are; no originals are kept.";
        const bool keep = MessageBoxW(nullptr, keepAsk, kTitle, MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
        int want = keep ? 0 : 5;  // Way::rank: 0 keeps every original, 5 none
        if (s.modChoice) {  // 3 and 4: the game's own only, kept or replaced
            const auto ask = s.modChoiceText + L"?\n\nYes: repack them too.\nNo: only the game's own archives.";
            const bool with = MessageBoxW(nullptr, ask.c_str(), kTitle, MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
            want = with ? want : (keep ? 3 : 4);
        }
        std::size_t pick = 0;
        for (std::size_t i = 0; i < s.ways.size(); ++i)
            if (s.ways[i].rank == want) pick = i;
        SelectWay(s, pick);
    }
    const auto finish = [&s] {
        s.result.action = Action::kRepacked;
        StartWorker(s);
        s.worker.join();
        BuildDone(s);
        const auto summary = s.doneContent + (s.doneDetails.empty() ? L"" : L"\n\n" + s.doneDetails);
        MessageBoxW(nullptr, summary.c_str(), s.doneTitle.c_str(), MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        return s.result;
    };
    if (RepackJob::IsMo2(s.result.mode) || s.vortexOnly || !s.ways.empty()) {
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
    s.ownFull = a_plan;
    s.plan = &s.ownFull;
    s.full = &s.ownFull;
    s.threads = a_threads;
    s.restoreCommand = a_restoreCommand;
    if (!a_plan.Count())
        return s.result;
    s.vortexOnly = a_plan.toRepack.empty();

    const bool mo2 = !a_plan.outputDir.empty();
    // The game's own archives and archives of the player's mods: the player may leave the mods' as they are.
    const auto mods = a_plan.ModArchiveCount();
    s.modChoice = mods && mods < a_plan.Count();
    if (s.modChoice) {
        s.gameOnly = a_plan.WithoutModArchives();
        s.modChoiceText = std::format(L"Also repack the {} from your {}mods", Archives(mods), mo2 ? L"" : L"Vortex ");
    }
    BuildWays(s);

    s.choiceContent = std::format(L"{}{}{}{}\n\nWhat should happen to the original files? {}", OfferSummary(a_plan),
        VortexNote(a_plan), InsideNote(a_plan), HardLinkNote(a_plan), g_cancelNote);
    if (a_plan.Count() > kListed) {
        s.allArchives = ArchiveLines(a_plan, kExpandedMax).substr(1);
        if (a_plan.Count() > kExpandedMax)
            s.allArchives += std::format(L"\n\x2022 and {} more, all listed in FasterArchives.log", a_plan.Count() - kExpandedMax);
    }
    s.backupNote = std::format(L"Back up the originals\nMoves them to {}; you can put them back at any time.",
        a_plan.backupDir.wstring());
    s.replaceNote = L"Replace the originals\nUses the least disk space. The game reads the repacked archives with or "
                    L"without Faster Archives, but the original files are gone.";
    s.choiceButtons[0] = { kBackupButton, s.backupNote.c_str() };
    s.choiceButtons[1] = { kReplaceButton, s.replaceNote.c_str() };
    s.choiceButtons[2] = { kNeverButton, kNeverLink };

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
    c.cButtons = 3;
    c.nDefaultButton = kBackupButton;
    c.pfCallback = Callback;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&s);

    BuildProgress(s, L"Repacking archives\x2026");
    CommonControls6 cc6;

    // The earlier choice applies when it was made for this kind of setup and is one of these ways (otherwise
    // the full page shows the ways once). Under Vortex, backup mode is the separate mod for the mods' archives.
    bool remembered = false;
    if (a_remembered && RepackJob::IsMo2(*a_remembered) == mo2)
        for (std::size_t i = 0; i < s.ways.size() && !remembered; ++i)
            if (s.ways[i].mode == *a_remembered && s.ways[i].withMods) {
                SelectWay(s, i);
                remembered = true;
            }
    if (!remembered && !s.ways.empty()) {
        // The way that keeps the most originals and fits on the disk.
        std::size_t pick = 0;
        int best = 1 << 30;
        for (std::size_t i = 0; i < s.ways.size(); ++i) {
            const auto& w = s.ways[i];
            if (w.rank < best && (w.withMods || !s.modChoice ? *s.full : *s.gameOnly).Fits(w.mode)) {
                best = w.rank;
                pick = i;
            }
        }
        SelectWay(s, pick);
    } else if (!remembered) {
        s.result.mode = mo2 ? Mode::kMo2InPlaceBackup : Mode::kBackup;
    }
    if (mo2 || s.vortexOnly || remembered || !s.ways.empty()) {
        s.page = Page::kConfirm;
        if (remembered) BuildConfirmShort(s);
        else BuildConfirm(s);
    }
    Result result;
    BOOL acknowledged = FALSE;  // without this out-parameter the "I understand" box is created disabled
    if (cc6.taskDialog && SUCCEEDED(cc6.taskDialog(s.page == Page::kConfirm ? &s.confirm : &s.choice, nullptr, nullptr, &acknowledged))) {
        if (s.worker.joinable()) s.worker.join();  // closed while finishing: wait, never abandon a swap
        result = s.result;
    } else {
        result = RunWithMessageBoxes(s);
    }
    result.backupDir = s.full->backupDir;
    return result;
}

RepackJob::Report RunRestore(const std::filesystem::path& a_dataDir, bool a_insideOnly)
{
    State s;
    s.restoring = true;
    s.restoreInsideOnly = a_insideOnly;
    s.restoreDir = a_dataDir;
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

// The archives a reminder is about; a message box cannot scroll, so the log names every one.
std::wstring Named(const std::vector<std::string>& a_names)
{
    constexpr std::size_t kShown = 15;
    std::wstring text;
    for (std::size_t i = 0; i < a_names.size() && i < kShown; ++i) text += L"\n\x2022 " + Wide(a_names[i]);
    if (a_names.size() > kShown)
        text += std::format(L"\n\x2022 and {} more, all named in FasterArchives.log", a_names.size() - kShown);
    return text;
}

void ShowMo2EnableReminder(const RepackJob::Plan& a_plan)
{
    std::wstring text;
    if (const auto n = a_plan.inOverwrite.size())
        text += std::format(
            L"Faster Archives has repacked {} into the mod \"{}\", but the game still reads the {} in Mod Organizer's "
            L"Overwrite, the entry at the very bottom of the mod list. Overwrite outranks every mod, so moving the mod "
            L"cannot change this.\n\n{}\n\nIn Overwrite:{}",
            Archives(n), Mo2Env::kModName, n == 1 ? L"original" : L"originals", OverwriteSteps(), Named(a_plan.inOverwrite));
    if (const auto n = a_plan.awaitingEnable.size())
        text += (text.empty() ? L"" : L"\n\n") +
                std::format(L"Faster Archives has repacked {} into the mod \"{}\", but Mod Organizer is not using {} "
                            L"yet.\n\nPress F5 in Mod Organizer to refresh the mod list, enable that mod and drag it "
                            L"to the bottom, then start the game again.\n\nWaiting:{}",
                    Archives(n), Mo2Env::kModName, n == 1 ? L"it" : L"them", Named(a_plan.awaitingEnable));
    if (text.empty())
        return;
    text += std::format(L"\n\nUntil then the game uses the archives it used before.\n\nbOfferRepack=0 in {} turns "
                        L"these messages off.", kIniHint);
    MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}

void ShowVortexEnableReminder(const RepackJob::Plan& a_plan)
{
    if (a_plan.awaitingVortex.empty())
        return;
    const auto text = std::format(
        L"Faster Archives has repacked {} into the Vortex mod \"{}\", but Vortex is not deploying {} yet.\n\n{}\n\n"
        L"Waiting:{}\n\nUntil then the game uses the archives it used before.\n\nbOfferRepack=0 in {} turns these "
        L"messages off.",
        Archives(a_plan.awaitingVortex.size()), Mo2Env::kModName, a_plan.awaitingVortex.size() == 1 ? L"it" : L"them",
        VortexSteps(), Named(a_plan.awaitingVortex), kIniHint);
    MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}
}  // namespace RepackDialog
