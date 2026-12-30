// Remembered repack choices: kept beside the game, so a fresh FasterArchives.ini from a mod update does not forget them.
#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

#include "Settings.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace
{
bool g_failed = false;

void Check(bool a_ok, const char* a_what)
{
    std::printf("%s %s\n", a_ok ? "ok  " : "FAIL", a_what);
    if (!a_ok) g_failed = true;
}

void WriteText(const fs::path& a_file, const std::string& a_text)
{
    fs::create_directories(a_file.parent_path());
    std::ofstream(a_file, std::ios::binary | std::ios::trunc) << a_text;
}

// FasterArchives.ini as 1.0.8 ships it: the remembered keys only as comments.
const char* kShipped = "[General]\r\nbEnableParallel=1\r\n[Repack]\r\nbOfferRepack=1\r\nbRestoreArchives=0\r\n"
                       ";iMode=0\r\n;bRepackInsideMods=0\r\n;bRepackModArchives=1\r\n";

void Reset()
{
    Settings::iRepackMode = 0;
    Settings::bRepackModArchives = true;
    Settings::bRepackInsideMods = false;
}
}  // namespace

int main()
{
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const auto root = fs::path(tmp) / (L"fa-settings-test-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto data = root / L"game" / L"Data";
    const auto ini = data / L"SKSE" / L"Plugins" / L"FasterArchives.ini";
    const auto kept = Settings::RememberedFor(data);
    Check(kept == root / L"game" / L"Faster Archives" / L"remembered.ini", "remembered.ini sits in <game>\\Faster Archives, outside Data");
    // Under Mod Organizer the Faster Archives folder sits beside the mods folder (Root Builder empties the game folder).
    Settings::UseToolFolder(root / L"MO2" / L"Faster Archives");
    Check(Settings::RememberedFor(data) == root / L"MO2" / L"Faster Archives" / L"remembered.ini",
        "under Mod Organizer remembered.ini sits in the Faster Archives folder beside the mods folder");
    Settings::UseToolFolder({});
    Check(Settings::RememberedFor(data) == kept, "without Mod Organizer it is in the game folder again");

    // The tool remembers "keep nothing" under Vortex (6) and "only the game's own archives".
    WriteText(ini, kShipped);
    Check(Settings::Remember(ini, kept, L"Repack", L"iMode", L"6"), "iMode written");
    Check(Settings::Remember(ini, kept, L"Repack", L"bRepackModArchives", L"0"), "bRepackModArchives written");
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::iRepackMode == 6, "iMode 6 is kept, not cut back to 0");
    Check(!Settings::bRepackModArchives, "bRepackModArchives=0 read");

    // A mod update puts a fresh FasterArchives.ini in place.
    WriteText(ini, kShipped);
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::iRepackMode == 6, "after a mod update the repack choice is still remembered");
    Check(!Settings::bRepackModArchives, "after a mod update 'only the game's own archives' is still remembered");

    // The player sets bRepackModArchives=1 in FasterArchives.ini: it wins and is copied over.
    WriteText(ini, std::string(kShipped) + "bRepackModArchives=1\r\n");
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::bRepackModArchives, "the player's own value in FasterArchives.ini wins");
    WriteText(ini, kShipped);
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::bRepackModArchives, "and stays after the next mod update");

    // The player's bRepackInsideMods=1 (no PGLite) survives an update too.
    WriteText(ini, std::string(kShipped) + "bRepackInsideMods=1\r\n");
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::bRepackInsideMods, "bRepackInsideMods=1 read");
    WriteText(ini, kShipped);
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::bRepackInsideMods, "bRepackInsideMods=1 still set after a mod update");

    // A restore resets the choice in both.
    Check(Settings::Remember(ini, kept, L"Repack", L"iMode", L"0"), "iMode reset");
    WriteText(ini, kShipped);
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::iRepackMode == 0, "after a restore and a mod update the next offer asks again");

    // Every remembered mode is read back; nonsense counts as no choice.
    for (int mode = 1; mode <= 10; ++mode) {
        Settings::Remember(ini, kept, L"Repack", L"iMode", std::to_wstring(mode));
        Reset();
        Settings::LoadFrom(ini, kept);
        Check(Settings::iRepackMode == mode, ("iMode " + std::to_string(mode) + " read back").c_str());
    }
    Settings::Remember(ini, kept, L"Repack", L"iMode", L"11");
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::iRepackMode == 0, "an unknown iMode means no choice");

    // A message shown once stays shown after a mod update.
    Settings::Remember(ini, kept, L"Notices", L"NothingToRepack", L"1");
    WriteText(ini, kShipped);
    Check(Settings::Remembered(ini, kept, L"Notices", L"NothingToRepack") == L"1", "a shown notice is still known after a mod update");

    // An older FasterArchives.ini that still holds a choice (1.0.7 and before) hands it over.
    fs::remove(kept, ec);
    WriteText(ini, "[Repack]\r\niMode=2\r\nbRepackModArchives=0\r\n");
    Reset();
    Settings::LoadFrom(ini, kept);
    Check(Settings::iRepackMode == 2 && !Settings::bRepackModArchives, "an older INI's choices are read");
    Check(Settings::Remembered({}, kept, L"Repack", L"iMode") == L"2", "and copied into remembered.ini");

    // No FasterArchives.ini path at all (the tool run by hand): remembered.ini alone.
    Reset();
    Settings::LoadFrom({}, kept);
    Check(Settings::iRepackMode == 2, "remembered.ini alone is enough");

    // Long sBackupFolder (> 63 chars) preserves full length and original case, and survives mod updates.
    const std::wstring longPath = L"D:\\Games\\Skyrim Special Edition Backups\\My Very Long Custom Faster Archives Originals Folder";
    Check(longPath.size() > 80, "test backup path exceeds 64 chars");
    WriteText(ini, kShipped);
    Check(Settings::Remember(ini, kept, L"Repack", L"sBackupFolder", longPath), "long sBackupFolder written");
    Check(Settings::RememberedRaw(ini, kept, L"Repack", L"sBackupFolder") == longPath,
        "long sBackupFolder read back without truncation or case loss");
    WriteText(ini, kShipped);  // mod update replaces FasterArchives.ini (commented ;sBackupFolder=)
    Settings::sBackupFolder.clear();
    Settings::LoadFrom(ini, kept);
    Check(Settings::sBackupFolder == longPath, "long sBackupFolder survives a mod update");
    // Explicitly uncommenting empty sBackupFolder= in FasterArchives.ini resets the remembered folder.
    WriteText(ini, std::string(kShipped) + "sBackupFolder=\r\n");
    Settings::LoadFrom(ini, kept);
    Check(Settings::sBackupFolder.empty(), "explicit empty sBackupFolder= resets remembered folder");
    WriteText(ini, kShipped);
    Settings::sBackupFolder = L"stale";
    Settings::LoadFrom(ini, kept);
    Check(Settings::sBackupFolder.empty(), "reset empty sBackupFolder persists in remembered.ini");

    fs::remove_all(root, ec);
    std::printf(g_failed ? "SOME CHECKS FAILED\n" : "all checks passed\n");
    return g_failed ? 1 : 0;
}
