#pragma once

// The running game: its executable's version, whether it is Skyrim VR, and
// where SKSE plugins write their logs.

#include <array>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <format>
#include <optional>
#include <string>

#include <ShlObj.h>

namespace Game
{
[[nodiscard]] inline std::filesystem::path ExePath()
{
    std::wstring buf(512, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1 || buf.size() >= 32768) {
            buf.resize(n);
            return std::filesystem::path(buf);
        }
        buf.resize(buf.size() * 2);
    }
}

[[nodiscard]] inline bool IsVR()
{
    auto name = ExePath().filename().wstring();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"skyrimvr.exe";
}

struct Version
{
    std::uint16_t major{ 0 }, minor{ 0 }, patch{ 0 }, build{ 0 };

    // "1-7-104-0", the form the log has always used.
    [[nodiscard]] std::string String() const { return std::format("{}-{}-{}-{}", major, minor, patch, build); }
    // "1.7.104", the form players know.
    [[nodiscard]] std::string Short() const { return std::format("{}.{}.{}", major, minor, patch); }
    [[nodiscard]] bool Known() const noexcept { return major || minor || patch || build; }
};

// The ProductVersion text in an executable's version resource ("1.5.97.0").
// SE 1.5.97 and VR 1.4.15 leave the numeric version fields at 1.0.0.0, so the
// numbers are only the fallback when there is no such text.
[[nodiscard]] inline Version VersionOf(const std::filesystem::path& a_exe)
{
    Version v;
    const auto& exe = a_exe;
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &ignored);
    if (!size) return v;
    std::string data(size, '\0');
    if (!GetFileVersionInfoW(exe.c_str(), 0, size, data.data())) return v;

    struct Translation
    {
        WORD language, codePage;
    };
    Translation* translation = nullptr;
    UINT length = 0;
    std::wstring key = L"\\StringFileInfo\\040904B0\\ProductVersion";
    if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &length) &&
        translation && length >= sizeof(Translation))
        key = std::format(L"\\StringFileInfo\\{:04X}{:04X}\\ProductVersion", translation->language, translation->codePage);
    wchar_t* text = nullptr;
    if (VerQueryValueW(data.data(), key.c_str(), reinterpret_cast<void**>(&text), &length) && text && length > 1) {
        std::array<unsigned, 4> parts{};
        if (swscanf_s(text, L"%u.%u.%u.%u", &parts[0], &parts[1], &parts[2], &parts[3]) >= 3 ||
            swscanf_s(text, L"%u, %u, %u, %u", &parts[0], &parts[1], &parts[2], &parts[3]) >= 3) {
            v.major = static_cast<std::uint16_t>(parts[0]);
            v.minor = static_cast<std::uint16_t>(parts[1]);
            v.patch = static_cast<std::uint16_t>(parts[2]);
            v.build = static_cast<std::uint16_t>(parts[3]);
            return v;
        }
    }

    VS_FIXEDFILEINFO* info = nullptr;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info ||
        length < sizeof(VS_FIXEDFILEINFO))
        return v;
    v.major = HIWORD(info->dwProductVersionMS);
    v.minor = LOWORD(info->dwProductVersionMS);
    v.patch = HIWORD(info->dwProductVersionLS);
    v.build = LOWORD(info->dwProductVersionLS);
    return v;
}

// The running game's version.
[[nodiscard]] inline Version ExeVersion() { return VersionOf(ExePath()); }

// The GOG release's executable imports GOG Galaxy (the Steam ones steam_api64),
// so its DLL is loaded before any SKSE plugin, whatever else lies in the folder.
[[nodiscard]] inline bool IsGOG() { return GetModuleHandleW(L"Galaxy64.dll") != nullptr; }

// Documents\My Games\<game>\SKSE: "Skyrim VR", "Skyrim Special Edition GOG" or
// "Skyrim Special Edition", the folders the game and SKSE write to.
[[nodiscard]] inline std::optional<std::filesystem::path> LogDirectory()
{
    wchar_t* documents = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents)) || !documents) {
        CoTaskMemFree(documents);
        return std::nullopt;
    }
    std::filesystem::path dir = documents;
    CoTaskMemFree(documents);
    dir /= L"My Games";
    dir /= IsVR() ? L"Skyrim VR" : IsGOG() ? L"Skyrim Special Edition GOG" : L"Skyrim Special Edition";
    return dir / L"SKSE";
}
}  // namespace Game
