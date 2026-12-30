#pragma once

// FasterArchives.ini, next to the plugin DLL.

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <format>
#include <optional>
#include <string>

namespace Settings
{
// [General]
inline bool bEnableParallel{ true };  // master switch for parallel decoding
inline bool bFullReplace{ true };     // decode in place of the engine (0: decode, then overwrite its output)
inline int iThreadCount{ 0 };         // decode workers; 0 = CPU threads - 2, at least 2
inline bool bEnableLogging{ false };  // per-entry timings and running throughput summaries
// Diagnostics, not in the shipped INI: the engine decodes and answers every
// read; the plugin decodes each repacked large entry too and compares its
// bytes with what the engine handed out.
inline bool bVerify{ false };
// Experiment, not in the shipped INI: small entries (256 KiB or less) of every
// archive are read and decoded by the plugin on a stream's first read too, and
// the stream's later reads answered from memory instead of by the engine's
// chunked decode. With bVerify, those are compared as well.
inline bool bServeSmallEntries{ false };

// [Repack]
inline bool bOfferRepack{ true };  // offer to repack archives that still decode on one core
// Put the backed-up original archives back on the next start; switches itself
// back off once that ran.
inline bool bRestoreArchives{ false };
// The user's first repack choice, remembered so later prompts (new or updated
// mods) are a short confirmation: 0 none yet, 1 backup, 2 replace, 3 Mod
// Organizer mod, 4 MO2 with the game's own archives replaced, 5 MO2 with every
// archive replaced, 6 Vortex with every archive replaced, 7 MO2 all replaced
// with originals in backup folder, 8 Vortex all replaced with originals in
// backup folder, 9 MO2 mods' originals in backup folder, 10 Vortex mods'
// originals in backup folder. Written by the repack tool.
inline int iRepackMode{ 0 };
// Repack archives inside the mods that hold them (Mod Organizer, Vortex) instead
// of into a separate mod. Also on by itself when PGLite or PGPatcher is found.
inline bool bRepackInsideMods{ false };
// Mod Organizer and Vortex: also repack the archives of the player's mods. 0 =
// only the game's own archives (base game, DLC, Creation Club), which saves the
// space of the copies. Written by the repack tool when the player chooses that.
inline bool bRepackModArchives{ true };
// Custom backup folder (empty = default Faster Archives\Backup).
inline std::wstring sBackupFolder;

// The repack choices above (iMode, bRepackModArchives, bRepackInsideMods,
// sBackupFolder) and the messages shown once are also kept in remembered.ini in
// the Faster Archives folder (ToolFolderFor): a mod update replaces
// FasterArchives.ini with a fresh copy and would forget them. A value written
// in FasterArchives.ini still wins (the player's own edit) and is copied there.
inline constexpr wchar_t kRememberedName[] = L"remembered.ini";

namespace detail
{
[[nodiscard]] inline std::filesystem::path ModulePath(HMODULE a_module)
{
    std::wstring buf(512, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(a_module, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1 || buf.size() >= 32768) {
            buf.resize(n);
            return std::filesystem::path(buf);
        }
        buf.resize(buf.size() * 2);
    }
}
}  // namespace detail

[[nodiscard]] inline std::filesystem::path IniPath()
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&IniPath), &self) ||
        !self)
        return {};
    auto path = detail::ModulePath(self);
    return path.empty() ? std::filesystem::path{} : path.replace_extension(L".ini");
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

// The game's own: the process is SkyrimSE.exe (or SkyrimVR.exe) beside Data.
[[nodiscard]] inline std::filesystem::path RememberedForThisGame()
{
    return RememberedFor(detail::ModulePath(nullptr).parent_path() / L"Data");
}

namespace detail
{
// Reads a value with dynamic sizing (never truncating long paths) and a
// sentinel default so a missing/commented key (nullopt) is distinct from an
// explicitly empty value (L""). Preserves original case.
inline std::optional<std::wstring> ReadRaw(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key)
{
    if (a_ini.empty()) return std::nullopt;
    static constexpr wchar_t kMissing[] = L"\x01";
    std::wstring buf(256, L'\0');
    for (;;) {
        const DWORD n = GetPrivateProfileStringW(a_section, a_key, kMissing, buf.data(),
            static_cast<DWORD>(buf.size()), a_ini.c_str());
        if (n < buf.size() - 1 || buf.size() >= 32768) {
            buf.resize(n);
            if (buf == kMissing) return std::nullopt;
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

inline std::wstring Lower(std::wstring a_v)
{
    for (auto& c : a_v) c = static_cast<wchar_t>(std::towlower(c));
    return a_v;
}

inline std::wstring Read(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key)
{
    const auto v = ReadRaw(a_ini, a_section, a_key);
    return v ? Lower(*v) : std::wstring{};
}

inline bool ParseBool(const std::wstring& a_v, bool a_default)
{
    if (a_v == L"1" || a_v == L"true" || a_v == L"yes" || a_v == L"on") return true;
    if (a_v == L"0" || a_v == L"false" || a_v == L"no" || a_v == L"off") return false;
    return a_default;
}

inline bool Bool(const std::filesystem::path& a_ini, const wchar_t* a_section, const wchar_t* a_key, bool a_default)
{
    return ParseBool(Read(a_ini, a_section, a_key), a_default);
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
}  // namespace detail

// A remembered value preserving full length and original case (for paths like
// sBackupFolder). An explicitly set key in FasterArchives.ini (including an
// empty value like "sBackupFolder=") wins and is copied into a_remembered so
// that a mod update keeps it; otherwise a_remembered's value is used.
inline std::wstring RememberedRaw(const std::filesystem::path& a_ini, const std::filesystem::path& a_remembered,
    const wchar_t* a_section, const wchar_t* a_key)
{
    const auto own = detail::ReadRaw(a_ini, a_section, a_key);
    if (a_remembered.empty()) return own.value_or(std::wstring{});
    const auto kept = detail::ReadRaw(a_remembered, a_section, a_key);
    if (!own) return kept.value_or(std::wstring{});
    if (!kept || *own != *kept) {
        std::error_code ec;
        std::filesystem::create_directories(a_remembered.parent_path(), ec);
        WritePrivateProfileStringW(a_section, a_key, own->c_str(), a_remembered.c_str());
    }
    return *own;
}

// Lower-case variant of RememberedRaw for flags, modes and notices.
inline std::wstring Remembered(const std::filesystem::path& a_ini, const std::filesystem::path& a_remembered,
    const wchar_t* a_section, const wchar_t* a_key)
{
    return detail::Lower(RememberedRaw(a_ini, a_remembered, a_section, a_key));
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
    bEnableParallel = detail::Bool(a_ini, L"General", L"bEnableParallel", bEnableParallel);
    bFullReplace = detail::Bool(a_ini, L"General", L"bFullReplace", bFullReplace);
    iThreadCount = (std::max)(0, detail::Int(a_ini, L"General", L"iThreadCount", iThreadCount));
    bEnableLogging = detail::Bool(a_ini, L"General", L"bEnableLogging", bEnableLogging);
    bVerify = detail::Bool(a_ini, L"General", L"bVerify", bVerify);
    bServeSmallEntries = detail::Bool(a_ini, L"General", L"bServeSmallEntries", bServeSmallEntries);
    bOfferRepack = detail::Bool(a_ini, L"Repack", L"bOfferRepack", bOfferRepack);
    bRestoreArchives = detail::Bool(a_ini, L"Repack", L"bRestoreArchives", bRestoreArchives);
    int mode = 0;
    try {
        const auto v = Remembered(a_ini, a_remembered, L"Repack", L"iMode");
        mode = v.empty() ? 0 : std::stoi(v);
    } catch (...) {
        mode = 0;
    }
    iRepackMode = mode < 0 || mode > 10 ? 0 : mode;
    bRepackInsideMods = detail::ParseBool(Remembered(a_ini, a_remembered, L"Repack", L"bRepackInsideMods"), bRepackInsideMods);
    bRepackModArchives = detail::ParseBool(Remembered(a_ini, a_remembered, L"Repack", L"bRepackModArchives"), bRepackModArchives);
    sBackupFolder = RememberedRaw(a_ini, a_remembered, L"Repack", L"sBackupFolder");
}

inline void Load() { LoadFrom(IniPath(), RememberedForThisGame()); }
// FasterArchives.ini alone, before the Faster Archives folder is known (Mod
// Organizer not detected yet): nothing is written beside the game.
inline void LoadIniOnly() { LoadFrom(IniPath(), {}); }

// The settings in effect, for the log; the hidden diagnostics only when on.
[[nodiscard]] inline std::string Describe()
{
    std::error_code ec;
    const auto kept = RememberedForThisGame();
    const auto keptU8 = kept.u8string();  // any folder name, never an exception
    auto s = std::format("{}: bEnableParallel={} bFullReplace={} iThreadCount={} bEnableLogging={} "
                         "bOfferRepack={} bRestoreArchives={} iMode={} bRepackInsideMods={} bRepackModArchives={}{}",
        std::filesystem::exists(IniPath(), ec) ? "FasterArchives.ini" : "FasterArchives.ini missing, defaults",
        int(bEnableParallel), int(bFullReplace), iThreadCount, int(bEnableLogging),
        int(bOfferRepack), int(bRestoreArchives), iRepackMode, int(bRepackInsideMods), int(bRepackModArchives),
        std::filesystem::exists(kept, ec) ? " (choices kept in " + std::string(keptU8.begin(), keptU8.end()) + ")"
                                          : std::string());
    if (!sBackupFolder.empty()) {
        const auto u8 = std::filesystem::path(sBackupFolder).u8string();
        s += " sBackupFolder=" + std::string(u8.begin(), u8.end());
    }
    if (bVerify) s += " bVerify=1";
    if (bServeSmallEntries) s += " bServeSmallEntries=1";
    return s;
}
}  // namespace Settings
