#pragma once

// Faster File Copy speeds up archive reads its own way: it memory-maps the
// archives, keeps a cache of decompressed files and warms that cache in the
// background. Next to Faster Archives there is little left for it to do and
// it only costs memory and disk time, so Faster Archives switches it off in
// its INI. F4SE loads plugins alphabetically, so FasterArchives.dll runs
// before FasterFileCopyFO4.dll reads that INI and the change takes effect at
// once. Game-independent, for the tests.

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
    kFailed,  // FasterFileCopyFO4.ini could not be written
};

inline constexpr const wchar_t* kDll = L"FasterFileCopyFO4.dll";
inline constexpr const wchar_t* kIni = L"FasterFileCopyFO4.ini";

// a_pluginsDir: Data\F4SE\Plugins.
[[nodiscard]] inline bool Installed(const std::filesystem::path& a_pluginsDir)
{
    std::error_code ec;
    return std::filesystem::exists(a_pluginsDir / kDll, ec);
}

// Sets [General] bEnabled = false in FasterFileCopyFO4.ini when
// FasterFileCopyFO4.dll is installed in a_pluginsDir. Faster File Copy then
// installs no cache and passes every read straight on.
[[nodiscard]] inline Result TurnOff(const std::filesystem::path& a_pluginsDir)
{
    if (!Installed(a_pluginsDir))
        return Result::kNotInstalled;
    const auto ini = a_pluginsDir / kIni;
    wchar_t buf[16]{};
    GetPrivateProfileStringW(L"General", L"bEnabled", L"true", buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
    std::wstring value = buf;
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (value == L"0" || value == L"false" || value == L"no" || value == L"off")
        return Result::kAlreadyOff;
    // Its own INI writes true/false, which every version of it reads.
    return WritePrivateProfileStringW(L"General", L"bEnabled", L"false", ini.c_str()) ? Result::kTurnedOff : Result::kFailed;
}

}  // namespace FasterFileCopy
