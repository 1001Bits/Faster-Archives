#pragma once

// Which archives the game loads, so only those are offered for repacking:
// the archives its INI [Archive] lists name, and for every active plugin the
// archives named after it ("<plugin> - Main.ba2", "<plugin> - Textures.ba2",
// "<plugin> - Voices_en.ba2", "<plugin> - Geometry.csg", ...). Active plugins
// are the base game's masters, the Creation Club plugins Fallout4.ccc lists and
// those plugins.txt marks with '*'. Under Mod Organizer the game (and the repack
// tool it starts) sees the profile's plugins.txt and INIs at these same
// places. Game-independent, for the tests.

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
    fs::path pluginsTxt;                // %LOCALAPPDATA%\Fallout4\Plugins.txt
    std::vector<fs::path> inis;         // lowest priority first
    fs::path ccc;                       // <game folder>\Fallout4.ccc
    std::vector<std::wstring> masters;  // always active
};

inline std::wstring Lower(std::wstring a_s)
{
    std::transform(a_s.begin(), a_s.end(), a_s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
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

// The archives the game loads.
struct Loaded
{
    std::vector<std::wstring> names;     // lower-case file names from the INI lists, sorted
    std::vector<std::wstring> prefixes;  // lower-case "<active plugin> - ", sorted

    // a_name: a lower-case archive file name.
    [[nodiscard]] bool Contains(const std::wstring& a_name) const
    {
        if (std::binary_search(names.begin(), names.end(), a_name))
            return true;
        return std::any_of(prefixes.begin(), prefixes.end(),
            [&](const std::wstring& p) { return a_name.size() > p.size() && a_name.compare(0, p.size(), p) == 0; });
    }
};

// The sources for the game installed around a_dataDir; nullopt when that is
// not a Fallout 4 install (then every archive in the folder counts).
inline std::optional<Sources> Locate(const fs::path& a_dataDir)
{
    std::error_code ec;
    const auto root = a_dataDir.parent_path();
    const bool vr = fs::exists(root / L"Fallout4VR.exe", ec);
    if (!vr && !fs::exists(root / L"Fallout4.exe", ec))
        return std::nullopt;
    const wchar_t* game = vr ? L"Fallout4VR" : L"Fallout4";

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
    // The defaults beside the game (VR keeps them as Fallout4.ini there), then
    // the player's INIs.
    s.inis.push_back(root / L"Fallout4_Default.ini");
    if (vr) s.inis.push_back(root / L"Fallout4.ini");
    if (!myGames.empty()) {
        s.inis.push_back(myGames / L"Fallout4.ini");
        s.inis.push_back(myGames / L"Fallout4Custom.ini");
        if (vr) s.inis.push_back(myGames / L"Fallout4VrCustom.ini");
    }
    s.ccc = root / L"Fallout4.ccc";
    if (vr) {
        s.masters = { L"Fallout4.esm", L"Fallout4_VR.esm" };
    } else {
        s.masters = { L"Fallout4.esm", L"DLCRobot.esm", L"DLCworkshop01.esm", L"DLCCoast.esm", L"DLCworkshop02.esm",
            L"DLCworkshop03.esm", L"DLCNukaWorld.esm", L"DLCUltraHighResolution.esm" };
    }
    return s;
}

// The [Archive] lists of a_inis: the last INI that sets a key wins.
inline std::vector<std::wstring> IniArchives(const std::vector<fs::path>& a_inis)
{
    std::vector<std::wstring> out;
    for (const auto* key : { L"sResourceIndexFileList", L"sResourceStartUpArchiveList", L"sResourceArchiveList",
             L"sResourceArchiveList2", L"sResourceArchiveMemoryCacheList", L"sGeometryPackageList" }) {
        std::wstring list;
        for (const auto& ini : a_inis) {
            std::wstring buf(32768, L'\0');
            const auto n = GetPrivateProfileStringW(L"Archive", key, L"\x01", buf.data(), static_cast<DWORD>(buf.size()),
                ini.c_str());
            buf.resize(n);
            if (buf != L"\x01") list = buf;
        }
        for (std::size_t at = 0; at <= list.size();) {
            auto end = list.find(L',', at);
            if (end == std::wstring::npos) end = list.size();
            if (const auto name = Trim(list.substr(at, end - at)); !name.empty()) out.push_back(Lower(name));
            at = end + 1;
        }
    }
    return out;
}

inline Loaded Archives(const Sources& a_s)
{
    Loaded out;
    out.names = IniArchives(a_s.inis);
    std::vector<std::wstring> plugins = a_s.masters;
    for (const auto& line : Lines(a_s.ccc))
        if (!line.empty() && line[0] != L'#') plugins.push_back(line);
    for (const auto& line : Lines(a_s.pluginsTxt))
        if (line.size() > 1 && line[0] == L'*') plugins.push_back(Trim(line.substr(1)));
    for (const auto& plugin : plugins) {
        const auto stem = Lower(fs::path(plugin).stem().wstring());
        if (!stem.empty()) out.prefixes.push_back(stem + L" - ");
    }
    for (auto* list : { &out.names, &out.prefixes }) {
        std::sort(list->begin(), list->end());
        list->erase(std::unique(list->begin(), list->end()), list->end());
    }
    return out;
}

// The archives the game installed around a_dataDir loads; nullopt outside a
// Fallout 4 install (then every archive in the folder counts).
inline std::optional<Loaded> ForDataDir(const fs::path& a_dataDir)
{
    const auto sources = Locate(a_dataDir);
    if (!sources) return std::nullopt;
    return Archives(*sources);
}
}  // namespace LoadOrder
