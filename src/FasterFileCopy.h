#pragma once

// Faster File Copy speeds up archive reads its own way: it serves them from a
// cache of decompressed files and warms that cache into memory at the main
// menu. Next to Faster Archives it only gets in the way, so Faster Archives
// switches it off in its INI. SKSE loads plugins alphabetically, so
// FasterArchives.dll runs before FasterFileCopy.dll reads that INI and the
// change takes effect at once. Game-independent, for the tests.

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace FasterFileCopy
{
enum class Result
{
    kNotInstalled,
    kAlreadyOff,
    kTurnedOff,
    kFailed,  // FasterFileCopy.ini could not be written
};

// a_pluginsDir: Data\SKSE\Plugins.
[[nodiscard]] inline bool Installed(const std::filesystem::path& a_pluginsDir)
{
    std::error_code ec;
    return std::filesystem::exists(a_pluginsDir / L"FasterFileCopy.dll", ec);
}

// Sets [General] bEnabled=0 in FasterFileCopy.ini when FasterFileCopy.dll is
// installed in a_pluginsDir.
[[nodiscard]] inline Result TurnOff(const std::filesystem::path& a_pluginsDir)
{
    if (!Installed(a_pluginsDir))
        return Result::kNotInstalled;
    const auto ini = a_pluginsDir / L"FasterFileCopy.ini";
    wchar_t buf[16]{};
    GetPrivateProfileStringW(L"General", L"bEnabled", L"1", buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
    std::wstring value = buf;
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (value == L"0" || value == L"false" || value == L"no" || value == L"off")
        return Result::kAlreadyOff;
    return WritePrivateProfileStringW(L"General", L"bEnabled", L"0", ini.c_str()) ? Result::kTurnedOff : Result::kFailed;
}
}  // namespace FasterFileCopy
