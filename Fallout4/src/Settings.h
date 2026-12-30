#pragma once

// FasterArchives.ini, next to the plugin DLL.
//
// There is deliberately no switch for the decoder itself: the game cannot
// read repacked archives without it. Players undo the repack instead
// (bRestoreArchives, or the mod manager for its mod).

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <format>
#include <string>

namespace Settings
{
// [General]
inline bool bEnableLogging{ false };  // a running summary every 10 s and each save load's numbers
// CPU threads that decode one texture chunk together: 0 = chosen automatically,
// 1 = one thread, >1 = that many threads.
inline int iDecodeThreads{ 0 };
// Read a whole texture or file from an archive at once, not in 64 KB pieces.
inline bool bWholeChunkReads{ true };
// Let archives go through Windows' file cache, so what was read once is in memory the next time.
inline bool bWindowsFileCache{ true };

// [Repack]
inline bool bOfferRepack{ true };  // offer to repack archives that are still in zlib form
// Put the original archives back on the next start; switches itself back off
// once that ran.
inline bool bRestoreArchives{ false };
// The user's first repack choice, remembered so later prompts (new or updated
// mods) are a short confirmation: 0 none yet, 1 backup, 2 replace, 3 Mod
// Organizer mod acknowledged, 4 Mod Organizer game's own in place, 5 Mod
// Organizer everything in place, 6 Vortex everything in place. Written by the
// repack tool.
inline int iRepackMode{ 0 };
// Mod Organizer and Vortex: also repack the archives of the player's mods, as
// copies in the mod "Faster Archives - Repacked" (they take about as much space
// again). 0 = only the game's own archives (base game, DLC, Creation Club).
// Written by the repack tool when the player chooses that.
inline bool bRepackModArchives{ true };

// The repack choices above and the messages shown once are also kept in
// remembered.ini in the Faster Archives folder (ToolFolderFor): a mod update
// replaces FasterArchives.ini with a fresh copy and would forget them. A value
// written in FasterArchives.ini still wins (the player's own edit) and is copied there.
inline constexpr wchar_t kRememberedName[] = L"remembered.ini";

[[nodiscard]] inline std::filesystem::path IniPath()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&IniPath), &self);
    wchar_t dll[MAX_PATH]{};
    GetModuleFileNameW(self, dll, MAX_PATH);
    return std::filesystem::path(dll).replace_extension(L".ini");
}

// The Faster Archives folder: <game folder>\Faster Archives, outside the Data
// folder (Mod Organizer's virtual Data would put new files in Overwrite). Under
// Mod Organizer it sits beside the mods folder instead (UseToolFolder): Root
// Builder, a Mod Organizer plugin, moves every new file of the game folder into
// Overwrite when a program closes and copies it all back before the next one
// starts, which with the backups takes minutes on every start.
[[nodiscard]] inline std::filesystem::path& ToolFolderOverride()
{
    static std::filesystem::path s_folder;
    return s_folder;
}
inline void UseToolFolder(const std::filesystem::path& a_folder) { ToolFolderOverride() = a_folder; }
[[nodiscard]] inline std::filesystem::path ToolFolderFor(const std::filesystem::path& a_dataDir)
{
    return ToolFolderOverride().empty() ? a_dataDir.parent_path() / L"Faster Archives" : ToolFolderOverride();
}

// Beside the Faster Archives folder's other files (repacked.txt, the backups).
[[nodiscard]] inline std::filesystem::path RememberedFor(const std::filesystem::path& a_dataDir)
{
    return ToolFolderFor(a_dataDir) / kRememberedName;
}

// The game's own: the process is Fallout4.exe (or Fallout4VR.exe) beside Data.
[[nodiscard]] inline std::filesystem::path RememberedForThisGame()
{
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return RememberedFor(std::filesystem::path(exe).parent_path() / L"Data");
}

namespace detail
{
inline std::wstring Read(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key)
{
    wchar_t buf[64]{};
    GetPrivateProfileStringW(a_section, a_key, L"", buf, static_cast<DWORD>(std::size(buf)), a_ini.c_str());
    std::wstring v = buf;
    for (auto& c : v) c = static_cast<wchar_t>(std::towlower(c));
    return v;
}

// A text value as written (a folder path): any length, its case kept.
inline std::wstring ReadText(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key)
{
    std::wstring buf(32768, L'\0');
    const DWORD n = GetPrivateProfileStringW(a_section, a_key, L"", buf.data(), static_cast<DWORD>(buf.size()), a_ini.c_str());
    buf.resize(n);
    return buf;
}

inline bool Bool(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key, bool a_default)
{
    const auto v = Read(a_ini, a_section, a_key);
    if (v == L"1" || v == L"true" || v == L"yes" || v == L"on") return true;
    if (v == L"0" || v == L"false" || v == L"no" || v == L"off") return false;
    return a_default;
}

inline int Int(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key, int a_default)
{
    const auto v = Read(a_ini, a_section, a_key);
    try {
        return v.empty() ? a_default : std::stoi(v);
    } catch (...) {
        return a_default;
    }
}

inline bool ParseBool(const std::wstring& a_v, bool a_default)
{
    if (a_v == L"1" || a_v == L"true" || a_v == L"yes" || a_v == L"on") return true;
    if (a_v == L"0" || a_v == L"false" || a_v == L"no" || a_v == L"off") return false;
    return a_default;
}
}  // namespace detail

// A remembered value: FasterArchives.ini's when it has one, copied into
// a_remembered so that a mod update keeps it; otherwise a_remembered's. Empty
// when neither has it. Lower case, or with a_text as written (a folder path).
inline std::wstring Remembered(const std::filesystem::path& a_ini, const std::filesystem::path& a_remembered,
    const wchar_t* a_section, const wchar_t* a_key, bool a_text = false)
{
    const auto read = a_text ? detail::ReadText : detail::Read;
    const auto own = a_ini.empty() ? std::wstring{} : read(a_ini, a_section, a_key);
    if (a_remembered.empty()) return own;
    const auto kept = read(a_remembered, a_section, a_key);
    if (own.empty()) return kept;
    if (own != kept) {
        std::error_code ec;
        std::filesystem::create_directories(a_remembered.parent_path(), ec);
        WritePrivateProfileStringW(a_section, a_key, own.c_str(), a_remembered.c_str());
    }
    return own;
}

// Writes a remembered value to both: FasterArchives.ini for this install as it
// is, a_remembered for after a mod update. True if either took it.
inline bool Remember(const std::filesystem::path& a_ini, const std::filesystem::path& a_remembered,
    const wchar_t* a_section, const wchar_t* a_key, const std::wstring& a_value)
{
    bool ok = false;
    if (!a_ini.empty())
        ok = WritePrivateProfileStringW(a_section, a_key, a_value.c_str(), a_ini.c_str()) != 0;
    if (!a_remembered.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(a_remembered.parent_path(), ec);
        ok = WritePrivateProfileStringW(a_section, a_key, a_value.c_str(), a_remembered.c_str()) != 0 || ok;
    }
    return ok;
}

// a_remembered may be empty (then only a_ini counts).
inline void LoadFrom(const std::filesystem::path& a_ini, const std::filesystem::path& a_remembered)
{
    bEnableLogging = detail::Bool(a_ini, L"General", L"bEnableLogging", bEnableLogging);
    iDecodeThreads = (std::max)(0, detail::Int(a_ini, L"General", L"iDecodeThreads", iDecodeThreads));
    bWholeChunkReads = detail::Bool(a_ini, L"General", L"bWholeChunkReads", bWholeChunkReads);
    bWindowsFileCache = detail::Bool(a_ini, L"General", L"bWindowsFileCache", bWindowsFileCache);
    bOfferRepack = detail::Bool(a_ini, L"Repack", L"bOfferRepack", bOfferRepack);
    bRestoreArchives = detail::Bool(a_ini, L"Repack", L"bRestoreArchives", bRestoreArchives);
    int mode = 0;
    try {
        const auto v = Remembered(a_ini, a_remembered, L"Repack", L"iMode");
        mode = v.empty() ? 0 : std::stoi(v);
    } catch (...) {
        mode = 0;
    }
    iRepackMode = mode < 0 || mode > 12 ? 0 : mode;
    bRepackModArchives = detail::ParseBool(Remembered(a_ini, a_remembered, L"Repack", L"bRepackModArchives"), bRepackModArchives);
}

inline void Load() { LoadFrom(IniPath(), RememberedForThisGame()); }
// FasterArchives.ini alone, before the Faster Archives folder is known (Mod
// Organizer not detected yet): nothing is written beside the game.
inline void LoadIniOnly() { LoadFrom(IniPath(), {}); }

// The settings in effect, for the log.
[[nodiscard]] inline std::string Describe()
{
    std::error_code ec;
    const auto kept = RememberedForThisGame();
    const auto keptU8 = kept.u8string();  // any folder name, never an exception
    return std::format("{}: bEnableLogging={} iDecodeThreads={} bWholeChunkReads={} bWindowsFileCache={} bOfferRepack={} bRestoreArchives={} iMode={} bRepackModArchives={}{}",
        std::filesystem::exists(IniPath(), ec) ? "FasterArchives.ini" : "FasterArchives.ini missing, defaults",
        int(bEnableLogging), iDecodeThreads, int(bWholeChunkReads), int(bWindowsFileCache), int(bOfferRepack), int(bRestoreArchives), iRepackMode, int(bRepackModArchives),
        std::filesystem::exists(kept, ec) ? " (choices kept in " + std::string(keptU8.begin(), keptU8.end()) + ")" : std::string());
}
}  // namespace Settings
