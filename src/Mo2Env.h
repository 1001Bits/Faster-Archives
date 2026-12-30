#pragma once

// Mod Organizer 2 awareness. Under MO2 the game's Data folder is virtual
// (USVFS), so archives are never replaced in place: repacked copies go into a
// separate mod the user enables at the bottom of the mod list.

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Mo2Env
{
inline constexpr const wchar_t* kModName = L"Faster Archives - Repacked";

struct Info
{
    std::filesystem::path mo2Dir;       // folder of ModOrganizer.exe
    std::filesystem::path instanceDir;  // folder of ModOrganizer.ini
    std::filesystem::path modsDir;
    std::filesystem::path overwriteDir;
    std::filesystem::path gameDir;      // the game folder the instance manages
    std::filesystem::path modListFile;  // modlist.txt of the profile selected in ModOrganizer.ini
};

// True when this process runs inside MO2's virtual file system.
[[nodiscard]] bool Active() noexcept;

// Locates the running MO2 instance and its mods folder. The candidates are the
// ModOrganizer.exe in this process's parent chain and every running one (SKSE's
// loader may have exited, which breaks the chain). The one whose mods folder
// holds a file the game opens through Data (the same file, by file ID) wins;
// else the parent, or the instance whose game folder is this one. Relative
// paths in ModOrganizer.ini are taken from the instance folder. a_dataDir: the
// game's Data folder (empty: beside this process's executable). Also makes
// RealPath find files in that mods folder. What it tried is in DetectNotes().
[[nodiscard]] std::optional<Info> Detect(const std::filesystem::path& a_dataDir = {});
// Makes RealPath find files in a_modsDir (and overwrite) without Detect(): the
// repack tool, which is given the mods folder. Empty a_overwriteDir: beside a_modsDir.
void UseModsDir(const std::filesystem::path& a_modsDir, const std::filesystem::path& a_overwriteDir = {});
// The instance whose ModOrganizer.ini is in a_instanceDir: its mods, overwrite
// and game folders, relative ones taken from a_instanceDir. Empty when there is
// no ini or no mods folder.
[[nodiscard]] std::optional<Info> ReadInstance(const std::filesystem::path& a_instanceDir);
// One line per step of the last Detect(), for the log.
[[nodiscard]] const std::vector<std::string>& DetectNotes();
// The mods folder a_dataDir's files come from: the parent of the first folder
// holding a meta.ini (an MO2 mod) that a file in a_dataDir really opens, as
// a_realOf tells (Mo2Env::RealPath under MO2). Empty when none does.
[[nodiscard]] std::filesystem::path ModsDirSeenFrom(const std::filesystem::path& a_dataDir,
    std::filesystem::path (*a_realOf)(const std::filesystem::path&));

// The real location of a file that may be virtual (an MO2 mod file, or the
// file itself outside MO2). Current USVFS reports a mod's file by its virtual
// path, so a file at the top of a mod folder is found by its file ID in the
// mods folder Detect() or UseModsDir() named. Falls back to the given path.
[[nodiscard]] std::filesystem::path RealPath(const std::filesystem::path& a_path);
// Every file named a_name at the top of a mod folder (or overwrite) in the mods
// folder Detect() or UseModsDir() named; empty without one.
[[nodiscard]] std::vector<std::filesystem::path> FilesNamed(const std::filesystem::path& a_name);
// Whether a_path lies at the top of the Overwrite folder Detect() or UseModsDir()
// named. MO2 maps Overwrite last, so its files outrank those of every mod.
[[nodiscard]] bool InOverwrite(const std::filesystem::path& a_path);
// Whether the files of a mods folder are known: Detect() or UseModsDir() found one.
[[nodiscard]] bool KnowsMods();
// Reads which mods a profile's modlist.txt enables, for a mods folder Detect() or
// UseModsDir() named (Detect() does this itself). Ignored when a_dataDir shows a
// file of a mod the list does not enable: it is not the profile the game runs
// with. Without a list every mod counts as enabled.
void UseModList(const std::filesystem::path& a_modList, const std::filesystem::path& a_dataDir);
[[nodiscard]] bool KnowsEnabledMods();
// FilesNamed that MO2 can show the game: Overwrite first, then the enabled mods,
// the highest priority first. Without a mod list, all of FilesNamed.
[[nodiscard]] std::vector<std::filesystem::path> ActiveFilesNamed(const std::filesystem::path& a_name);
// Whether a_path lies in a mod folder the mod list does not enable (disabled, or
// a backup MO2 never lists). False without a mod list, and outside the mods folder.
[[nodiscard]] bool InInactiveMod(const std::filesystem::path& a_path);
}  // namespace Mo2Env
