#pragma once

// Which archives the game loads, so only those are offered for repacking:
// the archives its INI archive lists name, and for every active plugin
// <name>.bsa and <name> - Textures.bsa. Active plugins are the base game's
// masters, the Creation Club plugins Skyrim.ccc lists and those plugins.txt
// marks with '*'. Under Mod Organizer the game (and the repack tool it starts)
// sees the profile's plugins.txt and INIs at these same places.
// Game-independent, for the tests.

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>
#include <ShlObj.h>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace LoadOrder
{
namespace fs = std::filesystem;

struct Sources
{
    fs::path pluginsTxt;                // %LOCALAPPDATA%\<game>\Plugins.txt
    std::vector<fs::path> inis;         // lowest priority first
    fs::path ccc;                       // <game folder>\Skyrim.ccc
    std::vector<std::wstring> masters;  // always active
    // More archive names per plugin (lower case, " - meshes0"), see ExtenderSuffixes.
    // kLanguage in one stands for the voice language ("en").
    std::vector<std::wstring> extraSuffixes;
    // Engine built-in defaults for [Archive] lists when no INI sets the key
    // (Skyrim VR ships no Skyrim_Default.ini and relies on these defaults).
    std::wstring defaultArchiveList;
    std::wstring defaultArchiveList2;
    std::wstring defaultVrArchiveList;
};

inline constexpr wchar_t kLanguage = L'\x01';

inline std::wstring Lower(std::wstring a_s)
{
    if (!a_s.empty())
        CharLowerBuffW(a_s.data(), static_cast<DWORD>(a_s.size()));
    return a_s;
}

inline std::wstring Trim(const std::wstring& a_s)
{
    const auto b = a_s.find_first_not_of(L" \t\r\n");
    const auto e = a_s.find_last_not_of(L" \t\r\n");
    return b == std::wstring::npos ? std::wstring{} : a_s.substr(b, e - b + 1);
}

// The lines of a text file. The game, LOOT and Mod Organizer write plugins.txt
// in the ANSI code page, other tools in UTF-8: a file that is valid UTF-8 is
// read as UTF-8 (byte order mark dropped), any other in the ANSI code page,
// the one the game itself reads plugin names in.
inline std::vector<std::wstring> Lines(const fs::path& a_file)
{
    std::ifstream in(a_file, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    std::wstring wide;
    const auto convert = [&](UINT a_codePage, DWORD a_flags) {
        const int n = MultiByteToWideChar(a_codePage, a_flags, text.data(), static_cast<int>(text.size()), nullptr, 0);
        if (n <= 0) return false;
        wide.resize(static_cast<std::size_t>(n));
        return MultiByteToWideChar(a_codePage, a_flags, text.data(), static_cast<int>(text.size()), wide.data(), n) == n;
    };
    if (!text.empty() && !convert(CP_UTF8, MB_ERR_INVALID_CHARS) && !convert(CP_ACP, 0))
        wide.clear();
    std::vector<std::wstring> lines;
    std::size_t at = 0;
    while (at < wide.size()) {
        auto end = wide.find(L'\n', at);
        if (end == std::wstring::npos) end = wide.size();
        lines.push_back(Trim(wide.substr(at, end - at)));
        at = end + 1;
    }
    return lines;
}

// Reads one INI key from a_file using Lines() so UTF-8 BOM and UTF-8 archive
// names work reliably (GetPrivateProfileStringW skips a BOM-prefixed first
// section and decodes UTF-8 with CP_ACP). Returns nullopt when absent.
inline std::optional<std::wstring> ReadIniValue(const fs::path& a_file, const wchar_t* a_section, const wchar_t* a_key)
{
    const auto wantSection = Lower(a_section);
    const auto wantKey = Lower(a_key);
    std::wstring section;
    std::optional<std::wstring> found;
    for (const auto& raw : Lines(a_file)) {
        if (raw.empty() || raw[0] == L';' || raw[0] == L'#') continue;
        if (raw.size() >= 2 && raw.front() == L'[' && raw.back() == L']') {
            section = Lower(Trim(raw.substr(1, raw.size() - 2)));
            continue;
        }
        if (section != wantSection) continue;
        const auto eq = raw.find(L'=');
        if (eq == std::wstring::npos) continue;
        if (Lower(Trim(raw.substr(0, eq))) != wantKey) continue;
        auto val = raw.substr(eq + 1);
        // Strip leading/trailing whitespace and matching enclosing quotes (as GetPrivateProfileStringW does).
        const auto b = val.find_first_not_of(L" \t");
        if (b == std::wstring::npos) {
            found = std::wstring{};
        } else {
            const auto e = val.find_last_not_of(L" \t");
            val = val.substr(b, e - b + 1);
            if (val.size() >= 2 && ((val.front() == L'"' && val.back() == L'"') || (val.front() == L'\'' && val.back() == L'\'')))
                val = val.substr(1, val.size() - 2);
            found = std::move(val);
        }
    }
    return found;
}

// Archive Name Extender (an SKSE plugin) makes the game load more archives per
// plugin than <name>.bsa and <name> - Textures.bsa: " - Textures0" to " - Textures8",
// " - Meshes0" to " - Meshes8", " - Sounds0" to " - Sounds9", " - Voices_<language>0"
// to 11, " - Animations", " - Interface", " - Misc", " - Patch", " - Shaders", and
// those its INI adds (sAdditionalArchivePrefix=" - a, - b"). Found by its files in
// Data\SKSE\Plugins (any name with "archivenameextender"); empty when it is not there.
inline std::vector<std::wstring> ExtenderSuffixes(const fs::path& a_dataDir)
{
    std::vector<std::wstring> out;
    std::error_code ec;
    bool found = false;
    std::vector<fs::path> inis;
    for (const auto& e : fs::directory_iterator(a_dataDir / L"SKSE" / L"Plugins", ec)) {
        const auto name = Lower(e.path().filename().wstring());
        if (name.find(L"archivenameextender") == std::wstring::npos) continue;
        found = true;
        if (Lower(e.path().extension().wstring()) == L".ini") inis.push_back(e.path());
    }
    if (!found) return out;
    for (const auto* s : { L" - animations", L" - interface", L" - misc", L" - patch", L" - shaders" }) out.push_back(s);
    for (int i = 0; i <= 8; ++i) {
        out.push_back(L" - meshes" + std::to_wstring(i));
        out.push_back(L" - textures" + std::to_wstring(i));
    }
    for (int i = 0; i <= 9; ++i) out.push_back(L" - sounds" + std::to_wstring(i));
    for (int i = 0; i <= 11; ++i) out.push_back(std::wstring(L" - voices_") + kLanguage + std::to_wstring(i));
    for (const auto& ini : inis) {
        const auto val = ReadIniValue(ini, L"General", L"sAdditionalArchivePrefix");
        if (!val || val->empty()) continue;
        const auto& buf = *val;
        for (std::size_t at = 0; at <= buf.size();) {
            auto end = buf.find(L',', at);
            if (end == std::wstring::npos) end = buf.size();
            auto prefix = buf.substr(at, end - at);  // its leading space belongs to it: " - example2"
            prefix.erase(prefix.find_last_not_of(L" \t\"") + 1);
            if (!prefix.empty() && prefix.find_first_not_of(L" \t\"") != std::wstring::npos)
                out.push_back(Lower(prefix.substr(prefix.find_first_not_of(L"\""))));
            at = end + 1;
        }
    }
    return out;
}

// The sources for the game installed around a_dataDir; nullopt when that is
// not a Skyrim install (then every archive in the folder counts).
inline std::optional<Sources> Locate(const fs::path& a_dataDir)
{
    std::error_code ec;
    const auto root = a_dataDir.parent_path();
    const bool vr = fs::exists(root / L"SkyrimVR.exe", ec);
    if (!vr && !fs::exists(root / L"SkyrimSE.exe", ec))
        return std::nullopt;
    const bool gog = !vr && fs::exists(root / L"Galaxy64.dll", ec) && !fs::exists(root / L"steam_api64.dll", ec);
    const wchar_t* game = vr ? L"Skyrim VR" : gog ? L"Skyrim Special Edition GOG" : L"Skyrim Special Edition";

    Sources s;
    wchar_t* folder = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder)))
        s.pluginsTxt = fs::path(folder) / game / L"Plugins.txt";
    CoTaskMemFree(folder);
    folder = nullptr;
    fs::path myGames;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &folder)))
        myGames = fs::path(folder) / L"My Games" / game;
    CoTaskMemFree(folder);
    s.inis.push_back(root / L"Skyrim_Default.ini");
    if (vr) s.inis.push_back(root / L"Skyrim.ini");
    if (!myGames.empty()) {
        s.inis.push_back(myGames / L"Skyrim.ini");
        if (vr) s.inis.push_back(myGames / L"SkyrimVR.ini");
        s.inis.push_back(myGames / L"SkyrimCustom.ini");
    }
    s.defaultArchiveList = L"Skyrim - Misc.bsa, Skyrim - Shaders.bsa, Skyrim - Interface.bsa, Skyrim - Animations.bsa, "
                           L"Skyrim - Meshes0.bsa, Skyrim - Meshes1.bsa, Skyrim - Sounds.bsa";
    s.defaultArchiveList2 = L"Skyrim - Voices_en0.bsa, Skyrim - Textures0.bsa, Skyrim - Textures1.bsa, Skyrim - Textures2.bsa, "
                            L"Skyrim - Textures3.bsa, Skyrim - Textures4.bsa, Skyrim - Textures5.bsa, Skyrim - Textures6.bsa, "
                            L"Skyrim - Textures7.bsa, Skyrim - Textures8.bsa, Skyrim - Patch.bsa";
    if (vr) s.defaultVrArchiveList = L"Skyrim_VR - Main.bsa";
    s.ccc = root / L"Skyrim.ccc";
    s.masters = { L"Skyrim.esm", L"Update.esm", L"Dawnguard.esm", L"HearthFires.esm", L"Dragonborn.esm",
        L"_ResourcePack.esl" };
    if (vr) s.masters.push_back(L"SkyrimVR.esm");
    s.extraSuffixes = ExtenderSuffixes(a_dataDir);
    return s;
}

// Lower-case file names the game's INI files list in [Archive], sorted.
inline std::vector<std::wstring> IniArchives(const Sources& a_s)
{
    std::vector<std::wstring> out;
    // [Archive] lists: the last INI that sets a key wins; absent everywhere, the engine default applies.
    const std::pair<const wchar_t*, const std::wstring*> keys[] = {
        { L"sResourceArchiveList", &a_s.defaultArchiveList },
        { L"sResourceArchiveList2", &a_s.defaultArchiveList2 },
        { L"sVrResourceArchiveList", &a_s.defaultVrArchiveList },
    };
    for (const auto& [key, def] : keys) {
        std::wstring list = *def;
        for (const auto& ini : a_s.inis) {
            if (const auto val = ReadIniValue(ini, L"Archive", key))
                list = *val;
        }
        for (std::size_t at = 0; at <= list.size();) {
            auto end = list.find(L',', at);
            if (end == std::wstring::npos) end = list.size();
            if (const auto name = Trim(list.substr(at, end - at)); !name.empty()) out.push_back(Lower(name));
            at = end + 1;
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Lower-case file names of the archives the game loads, sorted.
inline std::vector<std::wstring> Archives(const Sources& a_s)
{
    std::vector<std::wstring> out = IniArchives(a_s);
    std::vector<std::wstring> plugins = a_s.masters;
    for (const auto& line : Lines(a_s.ccc))
        if (!line.empty() && line[0] != L'#') plugins.push_back(line);
    for (const auto& line : Lines(a_s.pluginsTxt))
        if (line.size() > 1 && line[0] == L'*') plugins.push_back(Trim(line.substr(1)));
    // The voice language, from the base game's voice archives ("skyrim - voices_en0.bsa"); English otherwise.
    std::vector<std::wstring> languages;
    for (const auto& name : out) {
        const std::wstring head = L"skyrim - voices_";
        if (name.rfind(head, 0) == 0 && name.size() > head.size() + 5) {  // <language>0.bsa
            auto language = name.substr(head.size(), name.size() - head.size() - 4);
            while (!language.empty() && std::iswdigit(language.back())) language.pop_back();
            if (!language.empty() && std::find(languages.begin(), languages.end(), language) == languages.end())
                languages.push_back(language);
        }
    }
    if (languages.empty()) languages.push_back(L"en");
    for (const auto& plugin : plugins) {
        const auto stem = Lower(fs::path(plugin).stem().wstring());
        out.push_back(stem + L".bsa");
        out.push_back(stem + L" - textures.bsa");
        for (const auto& suffix : a_s.extraSuffixes) {
            const auto at = suffix.find(kLanguage);
            if (at == std::wstring::npos) {
                out.push_back(stem + suffix + L".bsa");
                continue;
            }
            for (const auto& language : languages)
                out.push_back(stem + suffix.substr(0, at) + language + suffix.substr(at + 1) + L".bsa");
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// The archives the game installed around a_dataDir loads; nullopt outside a
// Skyrim install (then every archive in the folder counts).
inline std::optional<std::vector<std::wstring>> ForDataDir(const fs::path& a_dataDir)
{
    const auto sources = Locate(a_dataDir);
    if (!sources) return std::nullopt;
    return Archives(*sources);
}

// The archives the game's INI files list around a_dataDir (never removed as
// leftovers: the game may not start without them); nullopt outside a Skyrim install.
inline std::optional<std::vector<std::wstring>> IniListedForDataDir(const fs::path& a_dataDir)
{
    const auto sources = Locate(a_dataDir);
    if (!sources) return std::nullopt;
    return IniArchives(*sources);
}
}  // namespace LoadOrder
