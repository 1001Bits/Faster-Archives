#include "RepackJob.h"

#include "Mo2Env.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <unordered_map>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

#include "Game.h"
#include "Settings.h"

namespace RepackJob
{
namespace
{
namespace fs = std::filesystem;

constexpr const wchar_t* kPartSuffix = L".lz4-part";
constexpr const wchar_t* kNewSuffix = L".lz4-new";
constexpr const wchar_t* kLegacyBackupSuffix = L".bak";  // the Python prototype's backups, next to the archive
constexpr const wchar_t* kIntentName = L"in-progress";
constexpr const wchar_t* kMo2Manifest = L"Faster Archives - sources.txt";
constexpr const wchar_t* kMo2Instructions = L"Faster Archives - How to restore.txt";
constexpr const wchar_t* kRunLogName = L"repack.log";
constexpr const wchar_t* kMo2RunLog = L"Faster Archives - repack.log";
constexpr const wchar_t* kMo2GameVersion = L"Faster Archives - game version.txt";
constexpr const wchar_t* kInstalledList = L"repacked.txt";
constexpr const wchar_t* kVortexManifest = L"vortex-sources.txt";  // in the tool folder, for the Vortex mod
constexpr const wchar_t* kNotRepackedList = L"not-repacked.txt";
constexpr const wchar_t* kInsideList = L"repacked-in-mods.txt";
constexpr const wchar_t* kHiddenSuffix = L".mohidden";  // MO2 links no file ending in it into Data
// Under MO2 the new copy of a game archive replaced in place is made here, outside
// the virtual Data folder (a file created there would land in Overwrite).
constexpr const wchar_t* kWorkDir = L"work";
constexpr const char* kDeclined = "declined";  // the reason recorded when the player turned the offer down

std::string Utf8(const fs::path& a_p)
{
    const auto s = a_p.u8string();
    return { reinterpret_cast<const char*>(s.data()), s.size() };
}

std::string Win32Error(DWORD a_code)
{
    switch (a_code) {
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:   return "the file is in use by another program";
    case ERROR_ACCESS_DENIED:    return "access denied";
    case ERROR_NOT_SAME_DEVICE:  return "the backup folder is on a different drive";
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return "the disk is full";
    case ERROR_FILE_NOT_FOUND:   return "file not found";
    default:                     return "Windows error " + std::to_string(a_code);
    }
}

void ClearReadOnly(const fs::path& a_p) noexcept
{
    const DWORD attrs = GetFileAttributesW(a_p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(a_p.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
}

std::uint64_t FileSizeOrZero(const fs::path& a_p) noexcept
{
    std::error_code ec;
    const auto sz = fs::file_size(a_p, ec);
    return ec ? 0 : static_cast<std::uint64_t>(sz);
}

std::wstring Lower(std::wstring a_s)
{
    if (!a_s.empty())
        CharLowerBuffW(a_s.data(), static_cast<DWORD>(a_s.size()));
    return a_s;
}

// A rename on one volume. Never copies: a cross-volume move fails instead of
// silently copying gigabytes.
std::string Move(const fs::path& a_from, const fs::path& a_to, bool a_replace)
{
    if (a_replace) ClearReadOnly(a_to);
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (a_replace ? MOVEFILE_REPLACE_EXISTING : 0u);
    if (MoveFileExW(a_from.c_str(), a_to.c_str(), flags))
        return {};
    return Win32Error(GetLastError());
}

bool EndsWithI(const std::wstring& a_s, const std::wstring& a_suffix)
{
    if (a_s.size() < a_suffix.size()) return false;
    return Lower(a_s.substr(a_s.size() - a_suffix.size())) == Lower(a_suffix);
}

std::vector<fs::path> FilesEndingWith(const fs::path& a_dir, const std::wstring& a_suffix)
{
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(a_dir, ec)) {
        std::error_code typeEc;
        if (e.is_regular_file(typeEc) && EndsWithI(e.path().filename().wstring(), a_suffix))
            out.push_back(e.path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

fs::path WithSuffix(const fs::path& a_p, const wchar_t* a_suffix)
{
    return fs::path(a_p.wstring() + a_suffix);
}

// Writes a_from's bytes over a_to, keeping a_to's file identity: its hard
// links see the new bytes. When a_preserveTargetTime is true (repacking a
// Vortex hard-linked file), a_to's original timestamps are preserved so Vortex
// does not flag external modification; when false (restoring from backup),
// a_from's timestamps are restored. a_started: a_to was opened for writing, so
// a failure may have left it half-written.
std::string Overwrite(const fs::path& a_from, const fs::path& a_to, bool& a_started, bool a_preserveTargetTime = true)
{
    a_started = false;
    const HANDLE in = CreateFileW(a_from.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE)
        return Win32Error(GetLastError());
    ClearReadOnly(a_to);
    const HANDLE out = CreateFileW(a_to.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        const auto err = Win32Error(GetLastError());
        CloseHandle(in);
        return err;
    }
    FILETIME created{}, accessed{}, written{};
    const bool haveTime = GetFileTime(a_preserveTargetTime ? out : in, &created, &accessed, &written) != FALSE;
    a_started = true;
    std::string err;
    std::vector<char> buf(std::size_t{ 4 } << 20);
    for (DWORD got = 0, put = 0;;) {
        if (!ReadFile(in, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
            err = Win32Error(GetLastError());
            break;
        }
        if (got == 0)
            break;
        if (!WriteFile(out, buf.data(), got, &put, nullptr) || put != got) {
            err = Win32Error(GetLastError());
            break;
        }
    }
    if (err.empty() && (!SetEndOfFile(out) || (haveTime && !SetFileTime(out, &created, &accessed, &written)) ||
                           !FlushFileBuffers(out)))
        err = Win32Error(GetLastError());
    CloseHandle(out);
    CloseHandle(in);
    return err;
}

// Finishes copies that were being written into a deployed file of our Vortex
// mod when the tool stopped: X.bsa.lz4-new holds the complete, verified copy.
std::vector<std::string> FinishCopies(const fs::path& a_dir)
{
    std::vector<std::string> notes;
    std::error_code ec;
    for (const auto& next : FilesEndingWith(a_dir, kNewSuffix)) {
        const auto& w = next.wstring();
        const fs::path target = w.substr(0, w.size() - std::wcslen(kNewSuffix));
        bool started = false;
        const auto err = fs::exists(target, ec) ? Overwrite(next, target, started) : Move(next, target, false);
        if (err.empty())
            fs::remove(next, ec);
        notes.push_back((err.empty() ? "finished writing the repacked copy " : "could not finish writing the repacked copy ") +
                        Utf8(target.filename()) + (err.empty() ? "" : ": " + err));
    }
    return notes;
}

std::uint64_t SystemFreeBytes(const fs::path& a_dir)
{
    ULARGE_INTEGER avail{};
    if (!GetDiskFreeSpaceExW(a_dir.c_str(), &avail, nullptr, nullptr))
        return 0;
    return avail.QuadPart;
}

std::uint64_t (*g_freeBytes)(const fs::path&) = SystemFreeBytes;

std::uint64_t FreeBytes(const fs::path& a_dir) { return g_freeBytes(a_dir); }

std::string GbText(std::uint64_t a_bytes)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f GB", a_bytes / 1073741824.0);
    return buf;
}

// Empty when a_bytes still fit on a_dir's volume above the reserve.
std::string NoRoomFor(const fs::path& a_dir, std::uint64_t a_bytes, std::uint64_t& a_free)
{
    a_free = FreeBytes(a_dir);
    const std::uint64_t need = a_bytes > (std::numeric_limits<std::uint64_t>::max)() - kReserveBytes
        ? (std::numeric_limits<std::uint64_t>::max)()
        : a_bytes + kReserveBytes;
    if (a_free >= need) return {};
    return "the disk is almost full (" + GbText(a_free) + " free, needs " + GbText(need) + ")";
}

// Appends what a run did, with the free space at each step, to repack.log.
class RunLog
{
public:
    explicit RunLog(const fs::path& a_file)
    {
        std::error_code ec;
        fs::create_directories(a_file.parent_path(), ec);
        _out.open(a_file, std::ios::binary | std::ios::app);
    }

    void Line(const std::string& a_text)
    {
        if (!_out) return;
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S  ", &local);
        _out << stamp << a_text << "\r\n";
        _out.flush();
    }

private:
    std::ofstream _out;
};

void StopForSpace(Report& a_r, RunLog& a_log, const fs::path& a_dir, std::uint64_t a_free, const std::string& a_message)
{
    a_r.lowSpace = true;
    a_r.freeAtStop = a_free;
    a_r.lowSpaceDir = a_dir;
    a_r.messages.push_back(a_message);
    a_log.Line("stopped: " + a_message);
}

// The marker of a swap in progress: an archive name in Data, or for a file
// inside a mod "inside\t<file>\t<backup>" (renames) or "overwrite\t<file>\t<new
// bytes>" (written in place). Recover() finishes or rolls back from it.
void WriteIntentText(const fs::path& a_toolDir, const std::string& a_text)
{
    std::error_code ec;
    fs::create_directories(a_toolDir, ec);
    const auto file = a_toolDir / kIntentName;
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << a_text;
    }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
    }
}

void WriteIntent(const fs::path& a_toolDir, const fs::path& a_archive)
{
    std::error_code ec;
    fs::create_directories(a_toolDir, ec);
    const auto file = a_toolDir / kIntentName;
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << Utf8(a_archive.filename());
    }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
    }
}

void ClearIntent(const fs::path& a_toolDir)
{
    std::error_code ec;
    fs::remove(a_toolDir / kIntentName, ec);
}

// ── MO2 sources manifest: name \t size \t table hash \t real source path ────
// ── Installed in place (repacked.txt): name \t size \t table hash ──────────
struct Source
{
    Bsa::Fingerprint id;
    fs::path real;  // MO2 only
};
using Manifest = std::map<std::wstring, Source>;  // keyed by lower-case file name

bool FlushFile(const fs::path& a_file);

bool Identify(const fs::path& a_p, Source& a_out)
{
    const auto id = Bsa::Identify(a_p);
    if (!id) return false;
    a_out.id = *id;
    return true;
}

// Never throws: text that is not valid UTF-8 (a damaged list, an odd Vortex
// manifest) gives an empty path, which matches no file.
fs::path FromUtf8(const std::string& a_s)
{
    try {
        return fs::path(std::u8string(reinterpret_cast<const char8_t*>(a_s.data()), a_s.size()));
    } catch (...) {
        return {};
    }
}

// Lines of a_fields tab-separated fields, the last one taking the rest.
Manifest ReadList(const fs::path& a_file, std::size_t a_fields)
{
    Manifest m;
    std::ifstream in(a_file, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f;
        std::size_t at = 0;
        for (std::size_t tab; f.size() + 1 < a_fields && (tab = line.find('\t', at)) != std::string::npos; at = tab + 1)
            f.push_back(line.substr(at, tab - at));
        f.push_back(line.substr(at));
        if (f.size() != a_fields) continue;
        Source src;
        try {
            src.id.size = std::stoull(f[1]);
            src.id.tableHash = std::stoull(f[2], nullptr, 16);
        } catch (...) {
            continue;
        }
        if (a_fields > 3) src.real = FromUtf8(f[3]);
        m[Lower(FromUtf8(f[0]).wstring())] = src;
    }
    return m;
}

bool WriteList(const fs::path& a_file, const Manifest& a_m, const std::map<std::wstring, fs::path>& a_names, bool a_real)
{
    std::error_code ec;
    fs::create_directories(a_file.parent_path(), ec);
    const auto tmp = WithSuffix(a_file, kPartSuffix);
    bool wroteOk = false;
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        for (const auto& [key, src] : a_m) {
            const auto it = a_names.find(key);
            const fs::path name = it != a_names.end() ? it->second : fs::path(key);
            char hash[17];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(src.id.tableHash));
            out << Utf8(name) << '\t' << src.id.size << '\t' << hash;
            if (a_real) out << '\t' << Utf8(src.real);
            out << "\r\n";
        }
        out.flush();
        wroteOk = static_cast<bool>(out);
    }
    if (!wroteOk || !FlushFile(tmp)) {
        fs::remove(tmp, ec);
        return false;
    }
    ClearReadOnly(a_file);
    if (!MoveFileExW(tmp.c_str(), a_file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// The sources manifest of a mod folder: inside it for MO2; beside the game for
// Vortex, which would deploy it into Data like every other file of the mod.
Manifest ReadManifestAt(const fs::path& a_file) { return ReadList(a_file, 4); }

void WriteManifestAt(const fs::path& a_file, const Manifest& a_m, const std::map<std::wstring, fs::path>& a_names)
{
    WriteList(a_file, a_m, a_names, true);
}

Manifest ReadManifest(const fs::path& a_dir) { return ReadManifestAt(a_dir / kMo2Manifest); }

Manifest ReadInstalled(const fs::path& a_toolDir) { return ReadList(a_toolDir / kInstalledList, 3); }

void WriteInstalled(const fs::path& a_toolDir, const Manifest& a_m, const std::map<std::wstring, fs::path>& a_names)
{
    std::error_code ec;
    if (a_m.empty())
        fs::remove(a_toolDir / kInstalledList, ec);
    else
        WriteList(a_toolDir / kInstalledList, a_m, a_names, false);
}

// ── Not repacked (not-repacked.txt): name \t size \t table hash \t reason ──
// Archives the player declined, or that cannot be repacked (the reason is
// kept in Source::real). BuildPlan leaves them out until they change, so
// neither brings the offer back, and with it a closed game, on every start.
struct NotRepacked
{
    fs::path name;
    Bsa::Fingerprint id;
    std::string reason;
};

std::map<std::wstring, fs::path> NamesIn(const fs::path& a_dir);

// Removes our MO2 copy of a_name when it was made from an older version of its
// source than a_source: kept, it would override the updated archive. True
// when a copy was removed.
bool RemoveOlderCopy(const fs::path& a_modDir, const fs::path& a_name, const Bsa::Fingerprint& a_source)
{
    std::error_code ec;
    auto manifest = ReadManifest(a_modDir);
    const auto key = Lower(a_name.filename().wstring());
    const auto it = manifest.find(key);
    const auto copy = a_modDir / a_name.filename();
    if (it == manifest.end() || it->second.id == a_source || !fs::exists(copy, ec))
        return false;
    if (!fs::remove(copy, ec))
        return false;
    manifest.erase(it);
    WriteManifestAt(a_modDir / kMo2Manifest, manifest, NamesIn(a_modDir));
    return true;
}

// ── Repacked inside their mods (repacked-in-mods.txt): size \t table hash \t
// the mod's file \t where its original is kept ──────────────────────────────
struct InsideRecord
{
    Bsa::Fingerprint id;  // of our repacked file
    fs::path real;
    fs::path backup;
};
using InsideList = std::map<std::wstring, InsideRecord>;  // keyed by the lower-case real path

InsideList ReadInsideList(const fs::path& a_toolDir)
{
    InsideList list;
    std::ifstream in(a_toolDir / kInsideList, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f;
        std::size_t at = 0;
        for (std::size_t tab; f.size() < 3 && (tab = line.find('\t', at)) != std::string::npos; at = tab + 1)
            f.push_back(line.substr(at, tab - at));
        f.push_back(line.substr(at));
        if (f.size() != 4) continue;
        InsideRecord r;
        try {
            r.id.size = std::stoull(f[0]);
            r.id.tableHash = std::stoull(f[1], nullptr, 16);
        } catch (...) {
            continue;
        }
        r.real = FromUtf8(f[2]);
        r.backup = FromUtf8(f[3]);
        if (!r.real.empty()) list[Lower(r.real.wstring())] = r;
    }
    return list;
}

bool WriteInsideList(const fs::path& a_toolDir, const InsideList& a_list)
{
    std::error_code ec;
    const auto file = a_toolDir / kInsideList;
    if (a_list.empty()) {
        ClearReadOnly(file);
        fs::remove(file, ec);
        return true;
    }
    fs::create_directories(a_toolDir, ec);
    const auto tmp = WithSuffix(file, kPartSuffix);
    bool wroteOk = false;
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        for (const auto& [key, r] : a_list) {
            char hash[17];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(r.id.tableHash));
            out << r.id.size << '\t' << hash << '\t' << Utf8(r.real) << '\t' << Utf8(r.backup) << "\r\n";
        }
        out.flush();
        wroteOk = static_cast<bool>(out);
    }
    if (!wroteOk || !FlushFile(tmp)) {
        fs::remove(tmp, ec);
        return false;
    }
    ClearReadOnly(file);
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// A file in the game's own Data folder (not one a mod holds).
bool InGameData(const fs::path& a_file, const fs::path& a_dataDir)
{
    return Lower(a_file.parent_path().lexically_normal().wstring()) == Lower(a_dataDir.lexically_normal().wstring());
}

std::wstring (*g_volumeOf)(const fs::path&) = nullptr;  // tests: which folders count as another drive

// The volume a path is on (its mount point, lower case), found from its nearest existing folder.
std::wstring VolumeOf(const fs::path& a_path)
{
    if (g_volumeOf) return g_volumeOf(a_path);
    std::error_code ec;
    auto at = a_path;
    while (at.has_relative_path() && !fs::exists(at, ec)) at = at.parent_path();
    wchar_t buf[MAX_PATH + 1]{};
    if (!at.empty() && GetVolumePathNameW(at.c_str(), buf, MAX_PATH)) return Lower(buf);
    return Lower(a_path.root_path().wstring());
}

bool SameVolume(const fs::path& a_a, const fs::path& a_b) { return VolumeOf(a_a) == VolumeOf(a_b); }

// A folder path for comparisons: normalised, lower case, without a trailing separator.
std::wstring FolderKey(const fs::path& a_dir)
{
    auto key = Lower(a_dir.lexically_normal().wstring());
    while (key.size() > 3 && (key.back() == L'\\' || key.back() == L'/')) key.pop_back();
    return key;
}

fs::path (*g_realPath)(const fs::path&) = nullptr;

fs::path RealOf(const fs::path& a_path) { return g_realPath ? g_realPath(a_path) : Mo2Env::RealPath(a_path); }

void Remember(const fs::path& a_toolDir, const std::vector<NotRepacked>& a_items)
{
    if (a_items.empty())
        return;
    auto list = ReadList(a_toolDir / kNotRepackedList, 4);
    std::map<std::wstring, fs::path> names;
    for (const auto& i : a_items) {
        const auto key = Lower(i.name.filename().wstring());
        list[key] = { i.id, FromUtf8(i.reason) };
        names[key] = i.name.filename();
    }
    WriteList(a_toolDir / kNotRepackedList, list, names, true);
}

// The string value starting at a_s[a_at] (just past its opening quote), JSON
// escapes resolved. a_at ends past the closing quote.
std::string JsonString(const std::string& a_s, std::size_t& a_at)
{
    std::string out;
    while (a_at < a_s.size() && a_s[a_at] != '"') {
        char c = a_s[a_at++];
        if (c != '\\' || a_at >= a_s.size()) {
            out += c;
            continue;
        }
        c = a_s[a_at++];
        if (c == 'u' && a_at + 4 <= a_s.size()) {
            auto code = static_cast<unsigned>(std::strtoul(a_s.substr(a_at, 4).c_str(), nullptr, 16));
            a_at += 4;
            if (code >= 0xD800 && code <= 0xDBFF && a_at + 6 <= a_s.size() && a_s[a_at] == '\\' && a_s[a_at + 1] == 'u') {
                const auto low = static_cast<unsigned>(std::strtoul(a_s.substr(a_at + 2, 4).c_str(), nullptr, 16));
                if (low >= 0xDC00 && low <= 0xDFFF) {  // a surrogate pair: one character outside the BMP
                    a_at += 6;
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
            }
            if (code >= 0xD800 && code <= 0xDFFF)
                code = 0xFFFD;  // an unpaired surrogate has no UTF-8 form
            if (code < 0x80) {
                out += static_cast<char>(code);
            } else if (code < 0x800) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
        } else {
            out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
        }
    }
    ++a_at;
    return out;
}

std::map<std::wstring, fs::path> NamesIn(const fs::path& a_dir)
{
    std::map<std::wstring, fs::path> names;
    for (const auto& p : FilesEndingWith(a_dir, L".bsa")) names[Lower(p.filename().wstring())] = p.filename();
    return names;
}
}  // namespace

fs::path ToolDirFor(const fs::path& a_dataDir) { return Settings::ToolFolderFor(a_dataDir); }
fs::path WorkDirFor(const fs::path& a_dataDir) { return a_dataDir.parent_path() / L"Faster Archives" / kWorkDir; }

namespace
{
// The work folder once empty, and under MO2 its <root>\Faster Archives too: nothing of ours stays in the
// game folder for Root Builder to take.
void RemoveWorkDir(const fs::path& a_dataDir)
{
    std::error_code ec;
    const auto work = WorkDirFor(a_dataDir);
    if (fs::is_empty(work, ec)) fs::remove(work, ec);
    const auto parent = work.parent_path();
    if (FolderKey(parent) != FolderKey(ToolDirFor(a_dataDir)) && fs::is_empty(parent, ec)) fs::remove(parent, ec);
}
}  // namespace

bool IsSteamManaged(const fs::path& a_dataDir)
{
    return Lower(fs::path(a_dataDir).make_preferred().wstring()).find(L"\\steamapps\\common\\") != std::wstring::npos;
}
fs::path BackupDirFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / L"Backup"; }

bool Plan::CustomBackup() const
{
    return !backupDir.empty() && FolderKey(backupDir) != FolderKey(BackupDirFor(dataDir));
}

std::wstring BackupFolderProblem(const Plan& a_plan, const fs::path& a_dir)
{
    if (a_dir.empty() || !a_dir.is_absolute())
        return L"choose a folder on a drive";
    const auto dir = FolderKey(a_dir);
    const auto inside = [&](const fs::path& a_root) {
        if (a_root.empty()) return false;
        const auto root = FolderKey(a_root);
        return dir == root || dir.rfind(root + L"\\", 0) == 0;
    };
    if (inside(a_plan.dataDir))
        return L"it is inside the game's Data folder, where the game would load the originals again";
    if (!a_plan.outputDir.empty() && (inside(a_plan.outputDir.parent_path()) ||
                                         inside(a_plan.outputDir.parent_path().parent_path() / L"overwrite")))
        return L"it is inside Mod Organizer's mods or Overwrite folder, where Mod Organizer would load the originals again";
    if (!a_plan.vortexModDir.empty() && inside(a_plan.vortexModDir.parent_path()))
        return L"it is inside Vortex's staging folder, where Vortex would deploy the originals again";
    if (inside(WorkDirFor(a_plan.dataDir)))
        return L"it is Faster Archives' own work folder";
    if (!a_plan.outputDir.empty() && inside(a_plan.dataDir.parent_path()) && !inside(a_plan.toolDir))
        return L"it is inside the game folder, where Mod Organizer's Root Builder would move it into Overwrite";
    std::error_code ec;
    // Probe writability in the target folder if it already exists, or in its
    // nearest existing ancestor without leaving new folders behind on disk.
    auto probeDir = a_dir;
    while (probeDir.has_relative_path() && !fs::exists(probeDir, ec)) probeDir = probeDir.parent_path();
    if (probeDir.empty() || !fs::is_directory(probeDir, ec))
        return L"Faster Archives cannot write there";
    const auto probe = probeDir / (L"Faster Archives write test-" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    {
        std::ofstream out(probe, std::ios::binary | std::ios::trunc);
        if (!out || !(out << "test"))
            return L"Faster Archives cannot write there";
    }
    fs::remove(probe, ec);
    return {};
}

std::uint32_t LinkCount(const fs::path& a_file)
{
    HANDLE h = CreateFileW(a_file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    CloseHandle(h);
    return ok ? info.nNumberOfLinks : 0;
}

namespace
{
std::wstring FastUtf8ToWide(std::string_view a_s)
{
    if (a_s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, a_s.data(), static_cast<int>(a_s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, a_s.data(), static_cast<int>(a_s.size()), w.data(), n);
    return w;
}

void SkipWs(const std::string& a_s, std::size_t& a_at) noexcept
{
    while (a_at < a_s.size() && (a_s[a_at] == ' ' || a_s[a_at] == '\t' || a_s[a_at] == '\r' || a_s[a_at] == '\n'))
        ++a_at;
}

// Skips one JSON value starting at a_at (string, object, array, number, literal).
void SkipJsonValue(const std::string& a_s, std::size_t& a_at)
{
    SkipWs(a_s, a_at);
    if (a_at >= a_s.size()) return;
    const char c = a_s[a_at];
    if (c == '"') {
        ++a_at;
        while (a_at < a_s.size() && a_s[a_at] != '"') {
            if (a_s[a_at] == '\\' && a_at + 1 < a_s.size()) a_at += 2;
            else ++a_at;
        }
        if (a_at < a_s.size()) ++a_at;
        return;
    }
    if (c == '{' || c == '[') {
        const char open = c, close = c == '{' ? '}' : ']';
        int depth = 1;
        ++a_at;
        while (a_at < a_s.size() && depth > 0) {
            if (a_s[a_at] == '"') {
                ++a_at;
                while (a_at < a_s.size() && a_s[a_at] != '"') {
                    if (a_s[a_at] == '\\' && a_at + 1 < a_s.size()) a_at += 2;
                    else ++a_at;
                }
                if (a_at < a_s.size()) ++a_at;
            } else {
                if (a_s[a_at] == open) ++depth;
                else if (a_s[a_at] == close) --depth;
                ++a_at;
            }
        }
        return;
    }
    while (a_at < a_s.size() && a_s[a_at] != ',' && a_s[a_at] != '}' && a_s[a_at] != ']' &&
           a_s[a_at] != ' ' && a_s[a_at] != '\t' && a_s[a_at] != '\r' && a_s[a_at] != '\n')
        ++a_at;
}
}  // namespace

bool VortexDeployment::Staged() const
{
    const auto m = Lower(method);
    return !staging.empty() && (m.find(L"hardlink") != std::wstring::npos || m.find(L"symlink") != std::wstring::npos);
}

// Vortex writes vortex.deployment.json (and vortex.deployment.<mod type>.json)
// into each folder it deploys to: the staging folder, the deployment method,
// and every file as "relPath" with the mod folder ("source") it comes from.
VortexDeployment ReadVortexDeployment(const fs::path& a_dataDir)
{
    VortexDeployment d;
    for (const auto& manifest : FilesEndingWith(a_dataDir, L".json")) {
        if (Lower(manifest.filename().wstring()).rfind(L"vortex.deployment", 0) != 0) continue;
        std::ifstream in(manifest, std::ios::binary);
        if (!in) continue;
        std::string text;
        const auto sz = FileSizeOrZero(manifest);
        if (sz > 0) {
            text.resize(static_cast<std::size_t>(sz));
            in.read(text.data(), static_cast<std::streamsize>(text.size()));
            text.resize(static_cast<std::size_t>(in.gcount()));
        }
        if (text.size() >= 3 && text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
        std::size_t at = 0;
        SkipWs(text, at);
        if (at >= text.size() || text[at] != '{') continue;
        ++at;
        while (at < text.size()) {
            SkipWs(text, at);
            if (at >= text.size() || text[at] == '}') break;
            if (text[at] == ',') {
                ++at;
                continue;
            }
            if (text[at] != '"') break;
            ++at;
            const auto key = JsonString(text, at);
            SkipWs(text, at);
            if (at >= text.size() || text[at] != ':') break;
            ++at;
            SkipWs(text, at);
            if (key == "stagingPath" && at < text.size() && text[at] == '"') {
                ++at;
                const auto val = JsonString(text, at);
                if (!val.empty() && d.staging.empty()) d.staging = fs::path(FastUtf8ToWide(val)).make_preferred();
            } else if (key == "deploymentMethod" && at < text.size() && text[at] == '"') {
                ++at;
                const auto val = JsonString(text, at);
                if (!val.empty() && d.method.empty()) d.method = FastUtf8ToWide(val);
            } else if (key == "files" && at < text.size() && text[at] == '[') {
                ++at;
                while (at < text.size()) {
                    SkipWs(text, at);
                    if (at >= text.size() || text[at] == ']') {
                        if (at < text.size()) ++at;
                        break;
                    }
                    if (text[at] == ',') {
                        ++at;
                        continue;
                    }
                    if (text[at] != '{') {
                        SkipJsonValue(text, at);
                        continue;
                    }
                    ++at;
                    std::string rel, src;
                    while (at < text.size()) {
                        SkipWs(text, at);
                        if (at >= text.size() || text[at] == '}') {
                            if (at < text.size()) ++at;
                            break;
                        }
                        if (text[at] == ',') {
                            ++at;
                            continue;
                        }
                        if (text[at] != '"') {
                            SkipJsonValue(text, at);
                            continue;
                        }
                        ++at;
                        const auto fkey = JsonString(text, at);
                        SkipWs(text, at);
                        if (at >= text.size() || text[at] != ':') break;
                        ++at;
                        SkipWs(text, at);
                        if (fkey == "relPath" && at < text.size() && text[at] == '"') {
                            ++at;
                            rel = JsonString(text, at);
                        } else if (fkey == "source" && at < text.size() && text[at] == '"') {
                            ++at;
                            src = JsonString(text, at);
                        } else {
                            SkipJsonValue(text, at);
                        }
                    }
                    if (!rel.empty()) {
                        auto relKey = Lower(FastUtf8ToWide(rel));
                        std::replace(relKey.begin(), relKey.end(), L'/', L'\\');
                        auto srcWide = FastUtf8ToWide(src);
                        if (!srcWide.empty()) d.deployedMods.insert(Lower(srcWide));
                        d.sources[std::move(relKey)] = std::move(srcWide);
                    }
                }
            } else {
                SkipJsonValue(text, at);
            }
        }
    }
    return d;
}

std::vector<std::wstring> VortexDeployed(const fs::path& a_dataDir)
{
    std::vector<std::wstring> out;
    for (const auto& [rel, source] : ReadVortexDeployment(a_dataDir).sources) out.push_back(rel);
    return out;  // sorted: the map's order
}
fs::path SkipOfferMarker(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / L"skip-next-offer"; }

std::wstring ToolMutexName(const fs::path& a_dataDir)
{
    std::error_code ec;
    auto canonical = fs::weakly_canonical(a_dataDir, ec);
    if (ec) canonical = a_dataDir;
    auto text = Lower(canonical.make_preferred().wstring());
    while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) text.pop_back();
    std::uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a of the lower-case path
    for (const wchar_t c : text) {
        h ^= static_cast<std::uint16_t>(c);
        h *= 0x100000001b3ull;
    }
    return std::format(L"Local\\FasterArchives-{:016x}", h);
}

bool ToolRunning(const fs::path& a_dataDir)
{
    const HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, ToolMutexName(a_dataDir).c_str());
    if (!h) return false;
    CloseHandle(h);
    return true;
}

std::string GameVersionAt(const fs::path& a_dataDir)
{
    std::error_code ec;
    for (const auto* exe : { L"SkyrimSE.exe", L"SkyrimVR.exe" }) {
        const auto path = a_dataDir.parent_path() / exe;
        if (!fs::exists(path, ec)) continue;
        const auto v = Game::VersionOf(path);
        return v.Known() ? std::format("{}.{}.{}.{}", v.major, v.minor, v.patch, v.build) : std::string();
    }
    return {};
}

std::string RecordedGameVersion(const fs::path& a_mo2Mod)
{
    std::ifstream in(a_mo2Mod / kMo2GameVersion, std::ios::binary);
    std::string version;
    std::getline(in, version);
    while (!version.empty() && (version.back() == '\r' || version.back() == ' ')) version.pop_back();
    return version;
}

void RecordGameVersion(const fs::path& a_mo2Mod, const std::string& a_version)
{
    if (a_version.empty()) return;
    std::ofstream out(a_mo2Mod / kMo2GameVersion, std::ios::binary | std::ios::trunc);
    out << a_version << "\r\n";
}

fs::path RunLogFor(const fs::path& a_dataDir, const fs::path&)
{
    // Also under Mod Organizer: a log in the mods folder would show as a mod of its own there.
    return ToolDirFor(a_dataDir) / kRunLogName;
}

void AppendRunLog(const fs::path& a_log, const std::string& a_text) { RunLog(a_log).Line(a_text); }

std::vector<std::string> LastRun(const fs::path& a_log, std::size_t a_max)
{
    constexpr std::size_t kStamp = 21;  // "2026-10-31 15:40:12  "
    std::ifstream in(a_log, std::ios::binary);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > kStamp && line.compare(kStamp, kRunStart.size(), kRunStart) == 0) lines.clear();
        lines.push_back(std::move(line));
    }
    if (lines.size() > a_max) lines.erase(lines.begin(), lines.end() - static_cast<std::ptrdiff_t>(a_max));
    return lines;
}

// The Vortex mod's copies come on top in every mode: its originals stay.
Plan::Sizes Plan::SizesOf(bool a_inGameData) const
{
    Sizes s;
    for (const auto& c : toRepack) {
        // Without MO2 every archive of toRepack is in the game's own Data folder.
        const bool game = outputDir.empty() || c.realSource.empty() || InGameData(c.realSource, dataDir);
        if (game != a_inGameData) continue;
        const auto est = c.info.EstimatedLz4Size();
        ++s.count;
        s.source += c.info.fileSize;
        s.estimate += est;
        s.largest = (std::max)(s.largest, est);
    }
    return s;
}

bool Plan::CopiesIntoOurMod(Mode a_mode) const
{
    if (a_mode == Mode::kMo2Mod) return !toRepack.empty();
    if (a_mode == Mode::kMo2GameInPlace) return SizesOf(false).count > 0;
    return false;
}

namespace
{
// Replaced in place, keeping nothing: the growth, plus one new copy before its swap
// (archives are done one after another, so only the largest new copy counts once).
struct InPlace
{
    std::uint64_t growth{ 0 }, largest{ 0 };
    InPlace& Add(const Candidate& a_c)
    {
        const auto est = a_c.info.EstimatedLz4Size();
        growth += est > a_c.info.fileSize ? est - a_c.info.fileSize : 0;
        largest = (std::max)(largest, est);
        return *this;
    }
    InPlace& Add(const std::vector<Candidate>& a_list)
    {
        for (const auto& c : a_list) Add(c);
        return *this;
    }
    [[nodiscard]] std::uint64_t Need() const noexcept { return growth + largest; }
};

std::int64_t Growth(const std::vector<Candidate>& a_list)
{
    std::int64_t growth = 0;
    for (const auto& c : a_list)
        growth += static_cast<std::int64_t>(c.info.EstimatedLz4Size()) - static_cast<std::int64_t>(c.info.fileSize);
    return growth;
}

// a_mode keeps originals in the backup folder by drive (FolderNeeds applies).
bool ByFolder(const Plan& a_p, Mode a_mode)
{
    return KeepsInFolder(a_mode) || (a_mode == Mode::kBackup && !a_p.toRepack.empty() && a_p.CustomBackup());
}

// Each archive a_mode replaces in place (kBackup's, or every one under KeepsInFolder), with the folder it is
// replaced in (the game's own: the Data folder, where its new copy is made too) and whether its original is
// kept in the backup folder (not the game's own under kMo2ModsBackup and kVortexModsBackup).
template <class F>
void ForEachInPlace(const Plan& a_p, Mode a_mode, F&& a_f)
{
    if (a_mode != Mode::kBackup && !KeepsInFolder(a_mode)) return;
    const bool mo2 = !a_p.outputDir.empty();
    const bool gameKept = KeepsGameOriginals(a_mode);
    for (const auto& c : a_p.toRepack) {
        const bool game = !mo2 || c.realSource.empty() || InGameData(c.realSource, a_p.dataDir);
        a_f(c, game ? a_p.dataDir : c.realSource.parent_path(), !game || gameKept);
    }
    if (a_mode == Mode::kBackup) return;
    for (const auto& c : a_p.toVortexMod)
        if (!c.refresh) a_f(c, c.realSource.parent_path(), true);
    for (const auto& c : a_p.toRepackInside) a_f(c, (c.realSource.empty() ? c.path : c.realSource).parent_path(), true);
    for (const auto& c : a_p.toMoveInside) a_f(c, c.realSource.parent_path(), true);
}

// Each archive whose original a_mode keeps in the backup folder, with the folder it is replaced in.
template <class F>
void ForEachKept(const Plan& a_p, Mode a_mode, F&& a_f)
{
    ForEachInPlace(a_p, a_mode, [&](const Candidate& a_c, const fs::path& a_dir, bool a_kept) {
        if (a_kept) a_f(a_c, a_dir);
    });
}
}  // namespace

std::uint64_t Plan::NeededBytes(Mode a_mode) const
{
    if (!Count())
        return 0;
    if (ByFolder(*this, a_mode)) {  // the drive freeBytes is for (MO2: the mods folder's)
        const auto need = FolderNeeds(a_mode);
        const auto it = need.find(VolumeOf(outputDir.empty() ? dataDir : outputDir));
        return it == need.end() ? 0 : it->second;
    }
    const auto game = SizesOf(true);
    const auto mods = SizesOf(false);
    const std::uint64_t vortexCopies = vortexOtherDrive ? 0 : vortexEstimatedBytes;
    const std::uint64_t gameHere = gameOtherDrive ? 0 : game.InPlaceNeed();  // MO2: the game folder's drive
    std::uint64_t need = 0;
    switch (a_mode) {
    case Mode::kBackup:  // originals are moved on the same volume, not copied
    case Mode::kMo2Mod:
        need = (toRepack.empty() ? 0 : estimatedBytes) + vortexCopies + insideBytes;
        break;
    case Mode::kReplace:  // one archive's new copy exists before its swap
        need = game.InPlaceNeed() + vortexCopies + insideBytes;
        break;
    case Mode::kMo2GameInPlace:
        need = gameHere + mods.estimate + insideBytes;
        break;
    case Mode::kMo2InPlace: {  // the mods' drive; the game folder's too when it is the same
        InPlace here;
        for (const auto& c : toRepack)
            if (!gameOtherDrive || !(c.realSource.empty() || InGameData(c.realSource, dataDir))) here.Add(c);
        need = here.Add(toRepackInside).Need();
        break;
    }
    case Mode::kVortexInPlace:  // the new copies are made beside the tool, on the Data drive
        need = InPlace().Add(toRepack).Add(toVortexMod).Add(toRepackInside).Need();
        break;
    }
    return need ? need + kReserveBytes : 0;  // nothing written on this drive (Vortex staging elsewhere)
}

std::uint64_t Plan::GameNeededBytes(Mode a_mode) const
{
    if (a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kMo2ModsBackup) {
        if (!gameOtherDrive) return 0;
        const auto need = FolderNeeds(a_mode);
        const auto it = need.find(VolumeOf(dataDir));
        return it == need.end() ? 0 : it->second;
    }
    if (!gameOtherDrive || (a_mode != Mode::kMo2GameInPlace && a_mode != Mode::kMo2InPlace))
        return 0;
    const auto game = SizesOf(true);
    return game.count ? game.InPlaceNeed() + kReserveBytes : 0;
}

std::uint64_t Plan::VortexNeededBytes(Mode a_mode) const noexcept
{
    if (a_mode == Mode::kVortexInPlace) {
        std::uint64_t growth = 0;
        for (const auto& c : toVortexMod) {
            if (c.refresh) {
                growth += c.info.EstimatedLz4Size();
            } else if (c.info.fileSize > 0) {
                const auto est = c.info.EstimatedLz4Size();
                if (est > c.info.fileSize) growth += est - c.info.fileSize;
            }
        }
        for (const auto& c : toRepackInside) {
            if (c.info.fileSize > 0) {
                const auto est = c.info.EstimatedLz4Size();
                if (est > c.info.fileSize) growth += est - c.info.fileSize;
            }
        }
        return growth ? growth + kReserveBytes : 0;
    }
    return toVortexMod.empty() ? 0 : vortexEstimatedBytes + kReserveBytes;
}

bool Plan::Fits(Mode a_mode) const
{
    if (ByFolder(*this, a_mode))
        return FolderShortages(a_mode).empty();
    const auto vortexNeed = vortexOtherDrive ? VortexNeededBytes(a_mode) : 0;
    const auto gameNeed = GameNeededBytes(a_mode);
    return freeBytes >= NeededBytes(a_mode) &&
           (!vortexNeed || vortexFreeBytes >= vortexNeed) &&
           (!gameNeed || gameFreeBytes >= gameNeed);
}

std::uint64_t Plan::NeededWithRestorePoint(Mode) const noexcept
{
    return estimatedBytes + (vortexOtherDrive ? 0 : vortexEstimatedBytes) + insideBytes + kReserveBytes;
}

std::int64_t Plan::FinalGrowth(Mode a_mode) const noexcept
{
    const auto game = SizesOf(true);
    const auto mods = SizesOf(false);
    const auto grow = [](const Sizes& a_s) {
        return static_cast<std::int64_t>(a_s.estimate) - static_cast<std::int64_t>(a_s.source);
    };
    // Inside the mods with originals kept (hidden, or copied aside), each new copy adds its size.
    const auto insideKept = static_cast<std::int64_t>(insideEstimatedBytes);
    const auto vortexCopies = static_cast<std::int64_t>(vortexEstimatedBytes);
    switch (a_mode) {
    case Mode::kBackup:
    case Mode::kMo2Mod:
        return static_cast<std::int64_t>(estimatedBytes) + vortexCopies + insideKept;
    case Mode::kReplace:
        return grow(game) + grow(mods) + vortexCopies + insideKept;
    case Mode::kMo2GameInPlace:
        return grow(game) + static_cast<std::int64_t>(mods.estimate) + insideKept;
    case Mode::kMo2InPlace:
        return grow(game) + grow(mods) + Growth(toRepackInside);
    case Mode::kVortexInPlace:
        return grow(game) + grow(mods) + Growth(toVortexMod) + Growth(toRepackInside);
    case Mode::kMo2InPlaceBackup:
    case Mode::kMo2ModsBackup:
        return grow(game) + grow(mods) + Growth(toRepackInside) + static_cast<std::int64_t>(BackupBytes(a_mode));
    case Mode::kVortexInPlaceBackup:
    case Mode::kVortexModsBackup:
        return grow(game) + grow(mods) + Growth(toVortexMod) + Growth(toRepackInside) +
               static_cast<std::int64_t>(BackupBytes(a_mode));
    }
    return 0;
}

std::uint64_t Plan::BackupBytes(Mode a_mode) const noexcept
{
    std::uint64_t bytes = 0;
    ForEachKept(*this, a_mode, [&](const Candidate& a_c, const fs::path&) { bytes += a_c.info.fileSize; });
    return bytes;
}

bool Plan::BackupElsewhere(Mode a_mode) const
{
    if (!UsesBackupFolder(a_mode)) return false;
    const auto backupVolume = VolumeOf(backupDir);
    std::set<std::wstring> looked;
    bool elsewhere = true;
    ForEachKept(*this, a_mode, [&](const Candidate&, const fs::path& a_dir) {
        if (elsewhere && looked.insert(a_dir.wstring()).second && VolumeOf(a_dir) == backupVolume) elsewhere = false;
    });
    return elsewhere;
}

std::map<std::wstring, std::uint64_t> Plan::FolderNeeds(Mode a_mode) const
{
    std::map<std::wstring, std::uint64_t> need;
    if (!Count() || !ByFolder(*this, a_mode)) return need;
    std::map<std::wstring, std::uint64_t> largest;
    std::map<std::wstring, std::wstring> volumes;  // folder -> its volume, looked up once
    const auto volumeOf = [&](const fs::path& a_dir) -> std::wstring {
        auto it = volumes.find(a_dir.wstring());
        if (it == volumes.end()) it = volumes.emplace(a_dir.wstring(), VolumeOf(a_dir)).first;
        return it->second;
    };
    const auto backupVolume = VolumeOf(backupDir);
    const auto toolVolume = volumeOf(toolDir);
    const bool mo2 = !outputDir.empty();
    ForEachInPlace(*this, a_mode, [&](const Candidate& a_c, const fs::path& a_dir, bool a_kept) {
        const auto volume = volumeOf(a_dir);
        const auto est = a_c.info.EstimatedLz4Size();
        need[volume] += est > a_c.info.fileSize ? est - a_c.info.fileSize : 0;  // the growth
        // Vortex staging archives stage their temporary new copy in toolDir (on the Data volume).
        const bool vortexStaging = !mo2 && !InGameData(a_dir / L"x", dataDir);
        const auto& tempVol = vortexStaging ? toolVolume : volume;
        if (vortexStaging) need[tempVol];  // ensure the Data/tool volume is checked even when toRepack is empty
        largest[tempVol] = (std::max)(largest[tempVol], est);  // one new copy before its swap
        if (a_kept) need[backupVolume] += a_c.info.fileSize;  // the original, renamed or copied into the folder
    });
    const auto vortexDir = vortexModDir.empty() ? dataDir : vortexModDir;
    if (a_mode == Mode::kBackup) {
        if (vortexEstimatedBytes) need[volumeOf(vortexDir)] += vortexEstimatedBytes;  // copies into the Vortex mod
        if (insideBytes) need[volumeOf(dataDir)] += insideBytes;  // inside the mods, originals beside them
    } else {
        for (const auto& c : toVortexMod)
            if (c.refresh) need[volumeOf(vortexDir)] += c.info.EstimatedLz4Size();  // our deployed copy, renewed
    }
    for (auto& [volume, bytes] : need) bytes += largest[volume] + kReserveBytes;
    return need;
}

std::map<std::wstring, std::uint64_t> Plan::FolderShortages(Mode a_mode) const
{
    std::map<std::wstring, std::uint64_t> missing;
    for (const auto& [volume, need] : FolderNeeds(a_mode))
        if (const auto free = FreeBytes(fs::path(volume)); free < need) missing[volume] = need - free;
    return missing;
}

namespace
{
// The current file our Vortex copy of a_name was made from. Vortex names mod
// folders after the version, so an updated mod can sit in a new folder: when
// the recorded one is gone, the only other staging folder with that archive is
// taken. Empty when that is not clear (none, or several and none unchanged).
// Pre-indexed top-level .bsa files across all Vortex staging mod folders
// (our own mod excluded) so BuildPlan avoids O(M * S) directory scans.
using StagedBsaIndex = std::unordered_map<std::wstring, std::vector<fs::path>>;

StagedBsaIndex IndexStagedBsas(const fs::path& a_staging)
{
    StagedBsaIndex index;
    std::error_code ec;
    const auto ours = Lower(Mo2Env::kModName);
    for (const auto& mod : fs::directory_iterator(a_staging, ec)) {
        std::error_code fileEc;
        if (!mod.is_directory(fileEc) || Lower(mod.path().filename().wstring()) == ours) continue;
        for (const auto& f : fs::directory_iterator(mod.path(), fileEc)) {
            std::error_code typeEc;
            if (f.is_regular_file(typeEc) && EndsWithI(f.path().filename().wstring(), L".bsa"))
                index[Lower(f.path().filename().wstring())].push_back(f.path());
        }
    }
    return index;
}

const std::vector<fs::path>& StagedFilesFrom(const StagedBsaIndex& a_index, const fs::path& a_name)
{
    static const std::vector<fs::path> kEmpty;
    const auto it = a_index.find(Lower(a_name.wstring()));
    return it == a_index.end() ? kEmpty : it->second;
}

fs::path VortexSourceOf(const StagedBsaIndex& a_staged, const fs::path& a_name, const Source& a_recorded)
{
    std::error_code ec;
    if (fs::exists(a_recorded.real, ec)) return a_recorded.real;
    std::vector<fs::path> found;
    for (const auto& file : StagedFilesFrom(a_staged, a_name)) {
        Source s;
        if (!Identify(file, s)) continue;
        if (s.id == a_recorded.id) return {};  // the same file, moved
        found.push_back(file);
    }
    return found.size() == 1 ? found.front() : fs::path{};
}

// Files in a Vortex staging folder that Vortex does not deploy or that are not
// game content (metadata, installers, readmes, docs, screenshots). Ignoring them
// avoids treating a mod Vortex flagged as "Redundant" (and the user disabled) as
// intentionally removed when all of its actual game files are still deployed.
bool IgnoredInVortexMod(const std::wstring& a_rel)
{
    if (a_rel.rfind(L"__", 0) == 0 || a_rel.rfind(L"fomod\\", 0) == 0 || a_rel.rfind(L"docs\\", 0) == 0 ||
        a_rel.rfind(L"doc\\", 0) == 0 || a_rel.rfind(L"documentation\\", 0) == 0 || a_rel.rfind(L".git\\", 0) == 0)
        return true;
    const auto slash = a_rel.find_last_of(L"\\/");
    const std::wstring_view name = slash == std::wstring::npos ? std::wstring_view(a_rel)
                                                               : std::wstring_view(a_rel).substr(slash + 1);
    if (name == L"meta.ini" || name == L"manifest.json" || name == L"version.txt")
        return true;
    for (const std::wstring_view prefix : { L"readme", L"changelog", L"changes", L"credits", L"license", L"licence" })
        if (name.rfind(prefix, 0) == 0) return true;
    const auto dot = name.rfind(L'.');
    if (dot != std::wstring_view::npos) {
        const auto ext = name.substr(dot);
        for (const std::wstring_view nonGame : { L".mohidden", L".bak", L".md", L".pdf", L".rtf", L".doc", L".docx",
                 L".html", L".htm", L".url", L".png", L".jpg", L".jpeg", L".gif", L".bmp", L".webp", L".7z", L".zip",
                 L".rar" })
            if (ext == nonGame) return true;
    }
    return false;
}

// Whether the deployment proves a staged mod is off: none of its files is deployed,
// and at least one game file is deployed by nobody, so no other mod won it. A mod
// holding only the archive our copy overrides (plus non-game metadata/readmes), or
// only files other mods win, cannot be told from an enabled one, and counts as on:
// Vortex's list of enabled mods is in a database that is locked while it runs.
bool ProvablyUndeployed(const VortexDeployment& a_deployment, const fs::path& a_modDir)
{
    if (a_deployment.deployedMods.count(Lower(a_modDir.filename().wstring())))
        return false;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(a_modDir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc)) continue;
        const auto rel = Lower(it->path().lexically_relative(a_modDir).wstring());
        if (IgnoredInVortexMod(rel)) continue;
        if (!a_deployment.sources.count(rel)) return true;
    }
    return false;
}

// MO2: the original a recorded source stands for. A file can leave its recorded
// path: moved out of Overwrite with Create Mod, or its mod folder renamed. And a
// disabled mod's file no longer stands for what the game should read. Such a
// record is resolved by name among the enabled mods (Mo2Env::ActiveFilesNamed):
// the file with the recorded fingerprint (unchanged), or else the only one, or
// the winner by the mod list (updated). A base game archive has none and stays
// as recorded (a hidden original).
fs::path OriginalOf(const fs::path& a_recorded, const fs::path& a_name, const Bsa::Fingerprint& a_id,
    const fs::path& a_outputDir, const fs::path& a_dataDir)
{
    std::error_code ec;
    if (a_recorded.empty() || (!InGameData(a_recorded, a_dataDir) && fs::exists(a_recorded, ec) &&
                                  !Mo2Env::InInactiveMod(a_recorded)))
        return a_recorded;  // a mod's own path: recorded right
    std::vector<fs::path> others;
    for (const auto& f : Mo2Env::ActiveFilesNamed(a_name))
        if (!fs::equivalent(f.parent_path(), a_outputDir, ec)) others.push_back(f);
    for (const auto& f : others)
        if (Source s; Identify(f, s) && s.id == a_id) return f;
    return others.size() == 1 || (!others.empty() && Mo2Env::KnowsEnabledMods()) ? others[0] : a_recorded;
}

// MO2: whether no mod folder (or Overwrite) holds a_name any more, our copy aside.
bool NoModHolds(const fs::path& a_name, const fs::path& a_outputDir)
{
    std::error_code ec;
    for (const auto& f : Mo2Env::FilesNamed(a_name))
        if (!fs::equivalent(f.parent_path(), a_outputDir, ec)) return false;
    return true;
}
}  // namespace

namespace
{
// Where a candidate goes, and the sizes it adds to the plan.
enum class Into
{
    kRepack,
    kVortex,
    kInside,
    kMoveInside,
};

void Tally(Plan& a_plan, Into a_into, const Candidate& a_c)
{
    const bool mo2 = !a_plan.outputDir.empty();
    const auto size = a_c.info.fileSize;
    const auto est = a_c.info.EstimatedLz4Size();
    std::error_code ec;
    switch (a_into) {
    case Into::kRepack:
        a_plan.sourceBytes += size;
        a_plan.estimatedBytes += est;
        a_plan.largestEstimate = (std::max)(a_plan.largestEstimate, est);
        a_plan.toRepack.push_back(a_c);
        break;
    case Into::kVortex:
        a_plan.vortexSourceBytes += size;
        a_plan.vortexEstimatedBytes += est;
        a_plan.toVortexMod.push_back(a_c);
        break;
    case Into::kInside:
        a_plan.insideSourceBytes += size;
        a_plan.insideEstimatedBytes += est;
        a_plan.insideBytes += est + (mo2 ? 0 : size);  // Vortex keeps a copy of the original
        a_plan.toRepackInside.push_back(a_c);
        break;
    case Into::kMoveInside:
        a_plan.insideSourceBytes += size;
        a_plan.insideBytes += mo2 ? 0 : FileSizeOrZero(a_c.realSource);  // our copy is moved or written there
        a_plan.toMoveInside.push_back(a_c);
        break;
    }
}
}  // namespace

Plan Plan::WithoutModArchives() const
{
    Plan p = *this;
    p.toRepack.clear();
    p.toVortexMod.clear();
    p.toRepackInside.clear();
    p.toMoveInside.clear();
    p.sourceBytes = p.estimatedBytes = p.largestEstimate = 0;
    p.vortexSourceBytes = p.vortexEstimatedBytes = 0;
    p.insideSourceBytes = p.insideEstimatedBytes = p.insideBytes = 0;
    const std::pair<const std::vector<Candidate>*, Into> lists[] = { { &toRepack, Into::kRepack },
        { &toVortexMod, Into::kVortex }, { &toRepackInside, Into::kInside }, { &toMoveInside, Into::kMoveInside } };
    for (const auto& [list, into] : lists)
        for (const auto& c : *list) {
            if (c.fromMod) p.modsLeftOut.push_back(Utf8(c.path.filename()));
            else Tally(p, into, c);
        }
    return p;
}

std::size_t Plan::ModArchiveCount() const noexcept
{
    std::size_t n = 0;
    for (const auto* list : { &toRepack, &toVortexMod, &toRepackInside, &toMoveInside })
        for (const auto& c : *list) n += c.fromMod;
    return n;
}

Plan BuildPlan(const fs::path& a_dataDir, const fs::path& a_mo2OutputDir, const std::vector<std::wstring>* a_loaded,
    bool a_insideMods, bool a_modArchives, const std::vector<std::wstring>* a_iniListed)
{
    Plan plan;
    plan.insideMods = a_insideMods;
    plan.loadOrderKnown = a_loaded != nullptr;
    plan.dataDir = fs::path(a_dataDir).make_preferred();
    plan.toolDir = ToolDirFor(plan.dataDir);
    plan.backupDir = BackupDirFor(plan.dataDir);
    const bool mo2 = !a_mo2OutputDir.empty();
    std::error_code ec;
    if (mo2) {
        plan.outputDir = fs::path(a_mo2OutputDir).make_preferred();
        plan.freeBytes = FreeBytes(fs::exists(plan.outputDir, ec) ? plan.outputDir : plan.outputDir.parent_path());
        // The game's own archives replaced in place are on the game folder's drive.
        plan.gameOtherDrive = !SameVolume(plan.outputDir, plan.dataDir);
        if (plan.gameOtherDrive) plan.gameFreeBytes = FreeBytes(plan.dataDir);
    } else {
        plan.freeBytes = FreeBytes(plan.dataDir);
    }
    const Manifest installed = mo2 ? Manifest{} : ReadInstalled(plan.toolDir);
    const auto vortex = mo2 ? VortexDeployment{} : ReadVortexDeployment(plan.dataDir);
    plan.vortexMethod = vortex.method;
    StagedBsaIndex stagedIndex;
    if (vortex.Staged()) {
        plan.vortexModDir = (vortex.staging / Mo2Env::kModName).make_preferred();
        stagedIndex = IndexStagedBsas(vortex.staging);
        // Symbolic links allow a staging folder on another drive.
        if (!SameVolume(plan.vortexModDir, plan.dataDir)) {
            plan.vortexOtherDrive = true;
            plan.vortexFreeBytes = FreeBytes(vortex.staging);
        }
    }
    // The sources of our mod's copies: MO2's mod folder, or Vortex's.
    const Manifest manifest = mo2 ? ReadManifest(plan.outputDir)
                              : vortex.Staged() ? ReadManifestAt(plan.toolDir / kVortexManifest)
                                                : Manifest{};
    // Declined, or failed in a way that repeats: left out until the archive
    // changes. Never applied to refreshing our own copies, which would
    // otherwise keep overriding the updated archive.
    const Manifest notRepacked = ReadList(plan.toolDir / kNotRepackedList, 4);
    auto leftOut = [&](const fs::path& a_path, const Bsa::Info& a_info) {
        const auto it = notRepacked.find(Lower(a_path.filename().wstring()));
        if (it == notRepacked.end() || !(it->second.id == a_info.Identity()))
            return false;
        const auto reason = Utf8(it->second.real);
        if (reason == kDeclined)
            plan.declined.push_back(Utf8(a_path.filename()));
        else
            plan.notRepackable.push_back(Utf8(a_path.filename()) + ": " + reason);
        return true;
    };

    // Listed in the game's INI: the game may not start without it, so never removed.
    auto iniListed = [&](const std::wstring& a_key) {
        return a_iniListed && std::binary_search(a_iniListed->begin(), a_iniListed->end(), a_key);
    };
    // Copies of archives whose mod was deleted. The load order cannot find these:
    // the plugin usually went with the mod. A record of a path in the game's own
    // Data folder cannot be told from a hidden base game original, and stays.
    std::set<std::wstring> orphaned;
    if ((mo2 && Mo2Env::KnowsMods()) || vortex.Staged()) {
        const auto copies = mo2 ? plan.outputDir : plan.vortexModDir;
        for (const auto& [key, source] : manifest) {
            const auto name = source.real.filename();
            if (source.real.empty() || InGameData(source.real, plan.dataDir) || fs::exists(source.real, ec) ||
                !fs::exists(copies / name, ec) || iniListed(key) ||
                !(mo2 ? NoModHolds(name, copies) : StagedFilesFrom(stagedIndex, name).empty()))
                continue;
            orphaned.insert(key);
            plan.orphanedCopies.push_back(Utf8(name));
        }
    }

    // The player repacks only the game's own archives: a mod's archive is left as it is.
    auto modLeftOut = [&](const fs::path& a_path, bool a_fromMod) {
        if (!a_fromMod || a_modArchives)
            return false;
        plan.modsLeftOut.push_back(Utf8(a_path.filename()));
        return true;
    };
    // a_fromMod: an archive of the player's mods (false for a refresh of our copy, never left out).
    auto add = [&](const fs::path& a_path, const Bsa::Info& a_info, const fs::path& a_real, bool a_fromMod) {
        if (!modLeftOut(a_path, a_fromMod)) Tally(plan, Into::kRepack, { a_path, a_info, a_real, a_fromMod });
    };
    auto addVortex = [&](const fs::path& a_path, const Bsa::Info& a_info, const fs::path& a_real, bool a_fromMod) {
        if (!modLeftOut(a_path, a_fromMod)) Tally(plan, Into::kVortex, { a_path, a_info, a_real, a_fromMod });
    };
    // Inside the mods: only files a mod holds (MO2: not the game's own Data folder).
    auto inMod = [&](const fs::path& a_real) { return a_insideMods && !a_real.empty() && !InGameData(a_real, plan.dataDir); };
    auto addInside = [&](const fs::path& a_path, const Bsa::Info& a_info, const fs::path& a_real, bool a_fromMod) {
        if (!modLeftOut(a_path, a_fromMod)) Tally(plan, Into::kInside, { a_path, a_info, a_real, a_fromMod });
    };
    // Our copy moves into the mod: MO2 renames it there; Vortex copies the original first.
    auto addMoveInside = [&](const fs::path& a_copy, const fs::path& a_real) {
        const auto copyInfo = Bsa::Inspect(a_copy);
        if (!copyInfo)
            return false;
        if (leftOut(a_copy, *copyInfo) || modLeftOut(a_copy, true))
            return true;  // declined, or the mods' archives stay as they are: our copy stays where it is
        Tally(plan, Into::kMoveInside, { a_copy, *copyInfo, a_real, true });
        return true;
    };

    for (const auto& path : FilesEndingWith(plan.dataDir, L".bsa")) {
        if (a_loaded && !std::binary_search(a_loaded->begin(), a_loaded->end(), Lower(path.filename().wstring()))) {
            ++plan.notLoaded;
            continue;
        }
        std::string error;
        auto info = Bsa::Inspect(path, &error);
        if (!info) {
            plan.unreadable.push_back(Utf8(path.filename()) + ": " + error);
            continue;
        }
        const auto key = Lower(path.filename().wstring());
        const auto deployed = vortex.sources.find(key);
        const auto entry = manifest.find(key);
        // Our copy is what the game sees (MO2, or deployed from our Vortex
        // mod). If its source changed (the mod was updated), repack from the
        // real updated file, even when the new version needs no repacking:
        // the old copy would otherwise keep overriding it (Convert copies what
        // it does not re-encode, so such a copy is not in the parallel form,
        // and is recognised here before the form is looked at).
        std::error_code eq;
        const bool ours = entry != manifest.end() &&
                          (mo2 ? info->codec == Bsa::Codec::kParallel ||
                                     fs::equivalent(path, plan.outputDir / path.filename(), eq)
                               : deployed != vortex.sources.end() && vortex.Staged() &&
                                     Lower(deployed->second) == Lower(Mo2Env::kModName));
        if (ours) {
            if (orphaned.count(key))
                continue;
            const auto source = mo2 ? OriginalOf(entry->second.real, path.filename(), entry->second.id,
                                          plan.outputDir, plan.dataDir)
                                    : VortexSourceOf(stagedIndex, path.filename(), entry->second);
            // Only disabled mods hold it, and the game loads it: our copy would
            // put a disabled mod's files in the game. Not without knowing the load order.
            if (mo2 && a_loaded && !iniListed(key) && !source.empty() && !InGameData(source, plan.dataDir) &&
                (Mo2Env::InInactiveMod(source) || !fs::exists(source, ec))) {
                plan.disabledCopies.push_back(Utf8(path.filename()));
                continue;
            }
            // Vortex: the same, as far as its deployment proves the mod is off. With
            // the same archive in another mod that may be on the copy is still right;
            // with several deployed mods holding another version nothing tells which one wins.
            if (!mo2 && fs::exists(entry->second.real, ec) &&
                ProvablyUndeployed(vortex, entry->second.real.parent_path())) {
                std::vector<fs::path> deployedOthers;
                bool others = false, same = false;
                for (const auto& file : StagedFilesFrom(stagedIndex, path.filename())) {
                    const auto deployedMod = vortex.deployedMods.count(Lower(file.parent_path().filename().wstring())) != 0;
                    if (fs::equivalent(file, entry->second.real, ec) ||
                        (!deployedMod && ProvablyUndeployed(vortex, file.parent_path())))
                        continue;
                    others = true;
                    Source s;
                    same |= Identify(file, s) && s.id == entry->second.id;
                    if (deployedMod) deployedOthers.push_back(file);
                }
                if (!same && deployedOthers.size() == 1) {
                    if (const auto srcInfo = Bsa::Inspect(deployedOthers[0])) {
                        addVortex(deployedOthers[0], *srcInfo, deployedOthers[0], false);
                        plan.toVortexMod.back().refresh = true;
                        continue;
                    }
                }
                if (!others && a_loaded && !iniListed(key)) {
                    plan.disabledCopies.push_back(Utf8(path.filename()));
                    continue;
                }
            }
            // An original in the game's own Data folder: with our mod enabled,
            // MO2 opens our copy at its path, so the original cannot be seen
            // there, which is not an update. It is checked again whenever the
            // mod is disabled (the branch for MO2 below).
            // The same file, or failing that the same fingerprint, should the
            // virtual path report another file id than our copy's.
            const auto copy = plan.outputDir / path.filename();
            Source now, ofCopy;
            const bool readable = !source.empty() && Identify(source, now);
            const bool hidden = mo2 && (fs::equivalent(source, copy, eq) ||
                                           (readable && Identify(copy, ofCopy) && now.id == ofCopy.id));
            if (hidden) ++plan.hiddenOriginals;
            // Inside the mods since: an unchanged source gets our copy, an updated
            // one is repacked in place (the older copy is removed then).
            if (!hidden && readable && inMod(source)) {
                const auto ourCopy = (mo2 ? plan.outputDir : plan.vortexModDir) / path.filename();
                if (now.id == entry->second.id && addMoveInside(ourCopy, source))
                    continue;
                if (now.id != entry->second.id)
                    if (const auto srcInfo = Bsa::Inspect(source)) {
                        addInside(source, *srcInfo, source, false);  // a refresh
                        plan.toRepackInside.back().refresh = true;
                        continue;
                    }
            }
            if (!hidden && readable && now.id != entry->second.id) {
                if (const auto srcInfo = Bsa::Inspect(source)) {
                    if (mo2) add(source, *srcInfo, source, false);  // a refresh
                    else addVortex(source, *srcInfo, source, false);
                    (mo2 ? plan.toRepack : plan.toVortexMod).back().refresh = true;
                    continue;
                }
            }
            // Vortex: our copy was renewed, but Data still links the old one until the next deploy.
            if (!mo2 && !fs::equivalent(path, plan.vortexModDir / path.filename(), eq) && !eq) {
                plan.awaitingVortex.push_back(Utf8(path.filename()));
                continue;
            }
            ++plan.alreadyRepacked;
            continue;
        }
        // Vortex still deploys a copy of ours that is gone from our mod (renewed
        // inside the mod it came from): Data keeps the old bytes until a deploy.
        if (!mo2 && entry == manifest.end() && deployed != vortex.sources.end() && vortex.Staged() &&
            Lower(deployed->second) == Lower(Mo2Env::kModName) && !fs::exists(plan.vortexModDir / path.filename(), ec)) {
            plan.awaitingVortex.push_back(Utf8(path.filename()));
            continue;
        }
        if (info->codec == Bsa::Codec::kNone || info->codec == Bsa::Codec::kSmall) {
            ++plan.nothingToRepack;
            continue;
        }
        if (info->codec == Bsa::Codec::kParallel) {
            ++plan.alreadyRepacked;
            continue;
        }
        if (!mo2 && deployed != vortex.sources.end()) {
            if (!vortex.Staged() || deployed->second.empty()) {
                plan.vortexDeployed.push_back(Utf8(path.filename()));
                continue;
            }
            // Vortex links it from a mod's staging folder: repack a copy into
            // our own Vortex mod, unless that copy is ready and only waits for
            // the user to enable and deploy it.
            const auto real = (vortex.staging / deployed->second / path.filename()).make_preferred();
            Source now;
            if (entry != manifest.end() && fs::exists(plan.vortexModDir / path.filename(), ec) &&
                Lower(entry->second.real.wstring()) == Lower(real.wstring()) && Identify(real, now) &&
                now.id == entry->second.id) {
                if (inMod(real) && addMoveInside(plan.vortexModDir / path.filename(), real))
                    continue;
                plan.awaitingVortex.push_back(Utf8(path.filename()));
                continue;
            }
            if (leftOut(path, *info))
                continue;
            if (inMod(real))
                addInside(path, *info, real, true);
            else
                addVortex(path, *info, real, true);
            continue;
        }
        if (!mo2) {
            if (LinkCount(path) > 1 || fs::is_symlink(path, ec)) {
                plan.hardLinked.push_back(Utf8(path.filename()));
                continue;
            }
            if (leftOut(path, *info))
                continue;
            if (installed.count(key))
                plan.replaced.push_back(Utf8(path.filename()));
            add(path, *info, path, false);
            continue;
        }
        // MO2 and the game sees the original: either our copy is not active
        // yet (mod disabled or not last, or the original in Overwrite), or there
        // is no current copy. The fingerprint decides, not the path: a file moved
        // out of Overwrite into a new mod is still the one our copy was made from.
        const auto real = RealOf(path);
        Source now;
        if (entry != manifest.end() && fs::exists(plan.outputDir / path.filename(), ec) && Identify(real, now) &&
            now.id == entry->second.id) {
            if (inMod(real) && addMoveInside(plan.outputDir / path.filename(), real))
                continue;
            (Mo2Env::InOverwrite(real) ? plan.inOverwrite : plan.awaitingEnable).push_back(Utf8(path.filename()));
            continue;
        }
        if (leftOut(path, *info))
            continue;
        if (inMod(real))
            addInside(path, *info, real, true);
        else
            add(path, *info, real, !InGameData(real, plan.dataDir));
    }
    return plan;
}

fs::path NotRepackedListFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / kNotRepackedList; }

std::vector<std::string> RemoveLeftoverCopies(const Plan& a_plan)
{
    std::vector<std::string> notes;
    const bool mo2 = !a_plan.outputDir.empty();
    const auto copies = mo2 ? a_plan.outputDir : a_plan.vortexModDir;
    if (copies.empty() || (a_plan.orphanedCopies.empty() && a_plan.disabledCopies.empty()))
        return notes;
    const auto records = mo2 ? copies / kMo2Manifest : a_plan.toolDir / kVortexManifest;
    const auto runLog = RunLogFor(a_plan.dataDir, a_plan.outputDir);
    auto manifest = ReadManifestAt(records);
    const auto removeAll = [&](const std::vector<std::string>& a_names, const char* a_why) {
        for (const auto& text : a_names) {
            const auto name = FromUtf8(text);
            const auto copy = copies / name;
            const auto seen = a_plan.dataDir / name;
            // What the game sees in Data goes first. MO2: USVFS then takes it out of
            // this session's view of Data as well, which the real path does not.
            // Vortex: that is the deployed link, and a file gone from both Data and
            // the staging folder is no change it asks about, nor needs a deploy.
            std::error_code ec;
            if (fs::equivalent(seen, copy, ec)) DeleteFileW(seen.c_str());
            fs::remove(copy, ec);
            if (fs::exists(copy, ec)) {
                notes.push_back(text + ": could not remove the repacked copy, " + a_why + "; tried again on the next start");
                continue;
            }
            manifest.erase(Lower(name.wstring()));
            notes.push_back(text + ": removed the repacked copy, " + a_why);
            AppendRunLog(runLog, notes.back());
        }
    };
    removeAll(a_plan.orphanedCopies, "the mod it came from was deleted");
    removeAll(a_plan.disabledCopies, "the mod it came from is disabled");
    WriteManifestAt(records, manifest, NamesIn(copies));
    return notes;
}

namespace
{
bool PutBackUpdatedOriginal(const fs::path& a_dataDir, const fs::path& a_modDir, const fs::path& a_manifestFile,
    const Candidate& a_c, std::string& a_error);
}  // namespace

std::size_t RememberDeclined(const Plan& a_plan)
{
    std::vector<NotRepacked> items;
    for (const auto* list : { &a_plan.toRepack, &a_plan.toVortexMod, &a_plan.toRepackInside, &a_plan.toMoveInside })
        for (const auto& c : *list) items.push_back({ c.path.filename(), c.info.Identity(), kDeclined });
    Remember(a_plan.toolDir, items);
    // A declined refresh of our copy would otherwise come back on every start
    // (refreshes ignore the list, since the older copy keeps overriding the
    // update). MO2: without that copy the updated original is used. Vortex:
    // the copy gets the updated original's bytes.
    std::size_t updated = 0;
    const bool mo2 = !a_plan.outputDir.empty();
    for (const auto* list : { &a_plan.toRepack, &a_plan.toRepackInside })
        for (const auto& c : *list)
            if (mo2) updated += RemoveOlderCopy(a_plan.outputDir, c.path.filename(), c.info.Identity());
    RunLog log(a_plan.toolDir / kRunLogName);
    std::vector<const Candidate*> vortexRefreshes;
    for (const auto* list : { &a_plan.toVortexMod, &a_plan.toRepackInside })
        for (const auto& c : *list)
            if (!mo2) vortexRefreshes.push_back(&c);
    for (const auto* pc : vortexRefreshes) {
        const auto& c = *pc;
        std::string why;
        if (PutBackUpdatedOriginal(a_plan.dataDir, a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, c, why)) {
            ++updated;
            log.Line(Utf8(c.path.filename()) + ": the Vortex mod's copy now holds the updated original");
        } else if (!why.empty()) {
            log.Line(Utf8(c.path.filename()) + ": could not give the Vortex mod's copy the updated original: " + why);
        }
    }
    return updated;
}

std::vector<std::string> Recover(const fs::path& a_dataDir)
{
    std::vector<std::string> notes;
    std::error_code ec;
    const auto toolDir = ToolDirFor(a_dataDir);
    const auto backupDir = BackupDirFor(a_dataDir);

    for (const auto& part : FilesEndingWith(a_dataDir, kPartSuffix)) {
        fs::remove(part, ec);
        notes.push_back("removed incomplete " + Utf8(part.filename()));
    }
    for (const auto& part : FilesEndingWith(toolDir, kPartSuffix)) {
        // Leave manifest temp files alone only if not leftover; at startup no tool is running.
        fs::remove(part, ec);
        notes.push_back("removed incomplete " + Utf8(part.filename()));
    }
    for (const auto& part : FilesEndingWith(backupDir, kPartSuffix)) {
        fs::remove(part, ec);
        notes.push_back("removed incomplete " + Utf8(part.filename()));
    }
    // MO2, originals replaced: a new copy still in the work folder was never renamed onto its archive.
    for (const auto* suffix : { kPartSuffix, kNewSuffix })
        for (const auto& left : FilesEndingWith(WorkDirFor(a_dataDir), suffix)) {
            fs::remove(left, ec);
            notes.push_back("removed unfinished " + Utf8(left.filename()));
        }
    RemoveWorkDir(a_dataDir);

    // Only the archive named by the intent marker can be mid-swap. A missing
    // archive is otherwise treated as uninstalled by the user, never restored.
    // Never clear the intent marker or delete its .lz4-new if recovery hits a
    // transient error: keep them intact so the next start can retry.
    fs::path protectedNew;
    std::ifstream intent(toolDir / kIntentName, std::ios::binary);
    if (intent) {
        std::string nameUtf8((std::istreambuf_iterator<char>(intent)), std::istreambuf_iterator<char>());
        intent.close();
        bool clearIntent = true;
        // A file inside a mod: "inside\t<file>\t<backup>" or "overwrite\t<file>\t<new bytes>".
        const auto tab1 = nameUtf8.find('\t');
        const auto tab2 = tab1 == std::string::npos ? std::string::npos : nameUtf8.find('\t', tab1 + 1);
        if (tab2 != std::string::npos) {
            const auto kind = nameUtf8.substr(0, tab1);
            const fs::path file = FromUtf8(nameUtf8.substr(tab1 + 1, tab2 - tab1 - 1));
            const fs::path other = FromUtf8(nameUtf8.substr(tab2 + 1));
            const auto shown = Utf8(file.filename());
            if (kind == "inside" && !file.empty()) {
                fs::remove(WithSuffix(file, kPartSuffix), ec);
                const auto next = WithSuffix(file, kNewSuffix);
                if (!fs::exists(file, ec)) {
                    if (fs::exists(next, ec)) {
                        const auto err = Move(next, file, false);
                        if (!err.empty()) {
                            clearIntent = false;
                            protectedNew = next;
                        }
                        notes.push_back(err.empty() ? "finished repacking " + shown + " inside its mod"
                                                    : "could not finish repacking " + shown + ": " + err);
                    } else if (!other.empty() && fs::exists(other, ec)) {
                        const auto err = Move(other, file, false);
                        if (!err.empty()) clearIntent = false;
                        notes.push_back(err.empty() ? "put back original " + shown
                                                    : "could not put back original " + shown + ": " + err);
                    }
                } else if (fs::exists(next, ec)) {
                    fs::remove(next, ec);
                    notes.push_back("discarded unfinished " + Utf8(next.filename()));
                }
            } else if (kind == "overwrite" && !file.empty() && !other.empty() && fs::exists(other, ec)) {
                bool started = false;
                const auto err = Overwrite(other, file, started);
                if (!err.empty()) clearIntent = false;
                notes.push_back(err.empty() ? "finished writing the repacked " + shown + " inside its mod"
                                            : "could not finish writing " + shown + ": " + err);
                if (err.empty() && InGameData(other, toolDir))  // our own temporary copy beside the tool
                    fs::remove(other, ec);
            } else if (kind == "restore-stage" && !file.empty() && !other.empty()) {
                if (fs::exists(other, ec)) {
                    fs::remove(other, ec);
                    notes.push_back("removed unfinished restore staging file " + Utf8(other.filename()));
                }
            }
            if (clearIntent) ClearIntent(toolDir);
            nameUtf8.clear();
        }
        const fs::path name = FromUtf8(nameUtf8);
        const auto target = a_dataDir / name;
        if (!name.empty() && !fs::exists(target, ec)) {
            const auto next = WithSuffix(target, kNewSuffix);
            const auto backup = backupDir / name;
            if (fs::exists(next, ec)) {
                const auto err = Move(next, target, false);
                if (!err.empty()) {
                    clearIntent = false;
                    protectedNew = next;
                }
                notes.push_back(err.empty() ? "finished installing repacked " + nameUtf8
                                            : "could not finish installing " + nameUtf8 + ": " + err);
            } else if (fs::exists(backup, ec)) {
                const auto err = Move(backup, target, false);
                if (!err.empty()) clearIntent = false;
                notes.push_back(err.empty() ? "put back original " + nameUtf8
                                            : "could not put back original " + nameUtf8 + ": " + err);
            }
        }
        if (clearIntent) ClearIntent(toolDir);
    }

    for (const auto& next : FilesEndingWith(a_dataDir, kNewSuffix)) {
        if (!protectedNew.empty() && FolderKey(next) == FolderKey(protectedNew)) continue;
        fs::remove(next, ec);
        notes.push_back("discarded unfinished " + Utf8(next.filename()));
    }

    // A copy left half-written into a file Vortex deploys from our mod (ApplyToMod).
    if (fs::exists(toolDir / kVortexManifest, ec))
        if (const auto vortex = ReadVortexDeployment(a_dataDir); vortex.Staged())
            for (auto& note : FinishCopies(vortex.staging / Mo2Env::kModName)) notes.push_back(std::move(note));
    return notes;
}

namespace
{
// A mod folder our copies are written into (MO2's or Vortex's), with the
// manifest of their sources and the run log.
struct ModTarget
{
    fs::path dir;
    fs::path manifest;
    fs::path runLog;
    const char* what;  // for the run log
    bool mo2;          // MO2 reads meta.ini from the mod folder
    fs::path toolDir;  // where archives that cannot be repacked are recorded
    fs::path dataDir;  // the game's Data folder (Vortex deploys our copies into it)
};

bool FlushFile(const fs::path& a_file)
{
    const HANDLE h = CreateFileW(a_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const bool ok = FlushFileBuffers(h) != FALSE;
    CloseHandle(h);
    return ok;
}

// The original's bytes copied completely to a_backup (any drive) before anything replaces it: written as
// X.lz4-part beside it, flushed, then renamed. An older backup of the same archive gives way: the current
// file is the original that must come back on restore.
std::string CopyAside(const fs::path& a_real, const fs::path& a_backup)
{
    std::error_code ec;
    fs::create_directories(a_backup.parent_path(), ec);
    const auto part = WithSuffix(a_backup, kPartSuffix);
    ClearReadOnly(part);
    if (!CopyFileW(a_real.c_str(), part.c_str(), FALSE) || !FlushFile(part)) {
        const auto err = Win32Error(GetLastError());
        fs::remove(part, ec);
        return "could not keep a copy of the original: " + err;
    }
    return Move(part, a_backup, true);
}

// What ApplyInside keeps of each original it replaces.
enum class Keep
{
    kNone,    // nothing (kMo2GameInPlace, kMo2InPlace, kVortexInPlace)
    kBeside,  // inside the mods: MO2's as X.bsa.mohidden beside it, Vortex's copied to Backup\Vortex
    kFolder,  // in Plan::backupDir (kMo2InPlaceBackup, kVortexInPlaceBackup)
};

// Vortex: our deployed copy of an archive whose mod was updated gets the
// updated original's bytes, written into that same file the way a renewed copy
// is (FinishCopies completes an interrupted write), so the game uses the
// update at once and Vortex still finds its own link. For an update the player
// declined or that cannot be repacked: kept, the older copy would bring the
// offer back on every start. It cannot just be removed: Data holds it as a
// hard link, so the game would keep using it, and Vortex would report the
// removal as an outside change. True when done; a_error says why not when it
// was needed but failed.
bool PutBackUpdatedOriginal(const fs::path& a_dataDir, const fs::path& a_modDir, const fs::path& a_manifestFile,
    const Candidate& a_c, std::string& a_error)
{
    a_error.clear();
    std::error_code ec;
    const auto name = a_c.path.filename();
    const auto copy = a_modDir / name;
    if (a_modDir.empty() || !fs::exists(copy, ec) || !fs::equivalent(a_dataDir / name, copy, ec))
        return false;  // not our copy that the game sees
    auto manifest = ReadManifestAt(a_manifestFile);
    const auto it = manifest.find(Lower(name.wstring()));
    Source src;
    if (it == manifest.end() || !Identify(a_c.realSource, src) || it->second.id == src.id)
        return false;  // no update behind it
    std::uint64_t free = 0;
    const auto srcSize = FileSizeOrZero(a_c.realSource);
    if (auto why = NoRoomFor(a_modDir, srcSize, free); !why.empty()) {
        a_error = why;
        return false;
    }
    const auto next = WithSuffix(copy, kNewSuffix);
    ClearReadOnly(next);
    if (!CopyFileW(a_c.realSource.c_str(), next.c_str(), FALSE) || !FlushFile(next)) {
        a_error = Win32Error(GetLastError());
        fs::remove(next, ec);
        return false;
    }
    src.real = a_c.realSource;
    const auto prevEntry = it->second;
    std::string err;
    if (LinkCount(copy) > 1) {
        // Record the updated source before Overwrite so FinishCopies() leaves vortex-sources.txt in sync on crash.
        it->second = src;
        auto names = NamesIn(a_modDir);
        names[Lower(name.wstring())] = name;
        WriteManifestAt(a_manifestFile, manifest, names);
        bool started = false;
        err = Overwrite(next, copy, started);
        if (err.empty()) {
            fs::remove(next, ec);
        } else if (!started) {
            err = Move(next, copy, true);  // in use: replaced instead; Vortex deploys it again
        } else {
            a_error = err + "; it is finished on the next start";
            return false;
        }
        if (!err.empty()) {
            it->second = prevEntry;
            WriteManifestAt(a_manifestFile, manifest, names);
            fs::remove(next, ec);
            a_error = err;
            return false;
        }
        return true;
    }
    err = Move(next, copy, true);  // a symbolic link in Data leads to the new file
    if (!err.empty()) {
        fs::remove(next, ec);
        a_error = err;
        return false;
    }
    it->second = src;
    auto names = NamesIn(a_modDir);
    names[Lower(name.wstring())] = name;
    WriteManifestAt(a_manifestFile, manifest, names);
    return true;
}

// The run log's account of one converted archive.
std::string Converted(const Repack::Stats& a_stats)
{
    auto text = std::to_string(a_stats.converted) + " entries re-encoded";
    if (a_stats.kept)
        text += ", " + std::to_string(a_stats.kept) + " kept as they were to stay under 2 GB";
    return text;
}

void Merge(Report& a_into, Report&& a_from)
{
    a_into.done += a_from.done;
    a_into.failed += a_from.failed;
    a_into.skipped += a_from.skipped;
    a_into.vortexDone += a_from.vortexDone;
    a_into.updatedInPlace += a_from.updatedInPlace;
    a_into.cancelled = a_into.cancelled || a_from.cancelled;
    if (a_from.lowSpace) {
        a_into.lowSpace = true;
        a_into.freeAtStop = a_from.freeAtStop;
        a_into.lowSpaceDir = a_from.lowSpaceDir;
    }
    a_into.bytesBefore += a_from.bytesBefore;
    a_into.bytesAfter += a_from.bytesAfter;
    for (auto& m : a_from.messages) a_into.messages.push_back(std::move(m));
}

// Repacks a_list into the mod folder; a_first/a_total place it in the progress.
Report ApplyToMod(const std::vector<Candidate>& a_list, const ModTarget& a_to, std::size_t a_first, std::size_t a_total,
    std::uint64_t a_needed, unsigned a_threads, const Progress& a_progress, const std::atomic<bool>* a_cancel)
{
    Report r;
    std::error_code ec;
    const auto& out = a_to.dir;
    fs::create_directories(out, ec);
    if (!fs::is_directory(out, ec)) {
        r.failed += a_list.size();
        r.messages.push_back("cannot create the mod folder " + Utf8(out));
        return r;
    }
    for (const auto& part : FilesEndingWith(out, kPartSuffix)) fs::remove(part, ec);
    if (a_to.mo2 && !fs::exists(out / L"meta.ini", ec)) {
        std::ofstream meta(out / L"meta.ini", std::ios::binary);
        meta << "[General]\r\nmodid=0\r\nversion=\r\ncomments=Copies of your archives repacked by Faster Archives "
                "for parallel decompression. Keep this mod enabled and last in the mod list.\r\n";
    }
    Manifest manifest = ReadManifestAt(a_to.manifest);
    auto modNames = NamesIn(out);
    RunLog log(a_to.runLog);
    log.Line(std::string("repack into the ") + a_to.what + ": " + std::to_string(a_list.size()) + " archives, " +
             GbText(FreeBytes(out)) + " free, " + GbText(a_needed) + " needed");
    if (!a_to.mo2) {
        for (auto& note : FinishCopies(out)) {
            log.Line("recovery: " + note);
            r.messages.push_back(std::move(note));
        }
    }
    for (std::size_t i = 0; i < a_list.size(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& c = a_list[i];
        const auto name = Utf8(c.path.filename());
        Source src;
        if (!Identify(c.realSource, src)) {
            ++r.failed;
            r.messages.push_back(name + ": source file not found");
            log.Line(r.messages.back());
            continue;
        }
        src.real = c.realSource;
        const auto estimate = c.info.EstimatedLz4Size();
        std::uint64_t free = 0;
        if (auto why = NoRoomFor(out, estimate, free); !why.empty()) {
            StopForSpace(r, log, out, free, name + ": not started, " + why);
            break;
        }
        const auto dst = out / c.path.filename();
        const auto part = WithSuffix(dst, kPartSuffix);
        Repack::Stats stats;
        const auto err = Repack::Convert(c.path, part, a_threads,
            [&](std::uint64_t d, std::uint64_t t) {
                if (a_progress) a_progress(a_first + i, a_total, name, d, t);
            },
            a_cancel, &stats);
        if (err == "cancelled") {
            r.cancelled = true;
            log.Line("cancelled during " + name);
            break;
        }
        std::string e = err;
        bool inPlace = false;
        bool manifestSaved = false;
        const auto mKey = Lower(c.path.filename().wstring());
        const auto next = WithSuffix(dst, kNewSuffix);
        if (e.empty() && !a_to.mo2 && LinkCount(dst) > 1) {
            // Vortex deploys our copy by hard link: the new copy is written into that
            // same file, so the game has it at once and Vortex still finds its own
            // link. X.bsa.lz4-new keeps the complete copy until the write is done (FinishCopies).
            // Update vortex-sources.txt before Overwrite so FinishCopies() stays in sync after a crash.
            e = Move(part, next, true);
            bool started = false;
            if (e.empty()) {
                const auto oldIt = manifest.find(mKey);
                const bool hadOld = oldIt != manifest.end();
                const Source oldSrc = hadOld ? oldIt->second : Source{};
                manifest[mKey] = src;
                modNames[mKey] = c.path.filename();
                WriteManifestAt(a_to.manifest, manifest, modNames);
                manifestSaved = true;
                e = Overwrite(next, dst, started);
                if (e.empty()) {
                    fs::remove(next, ec);
                    inPlace = true;
                } else if (!started) {
                    e = Move(next, dst, true);  // in use: replaced instead; Vortex deploys it again
                    if (!e.empty()) {
                        fs::remove(next, ec);
                        if (hadOld) manifest[mKey] = oldSrc;
                        else manifest.erase(mKey);
                        WriteManifestAt(a_to.manifest, manifest, modNames);
                        manifestSaved = false;
                    }
                } else {
                    e += "; it is finished on the next start";
                }
            }
        } else if (e.empty()) {
            e = Move(part, dst, true);
        }
        if (!e.empty()) {
            fs::remove(part, ec);
            if (e.find("next start") == std::string::npos) fs::remove(next, ec);
            if (!err.empty() && stats.permanent) {
                // Fails the same way every time: not offered again until it changes.
                Remember(a_to.toolDir, { { c.path.filename(), c.info.Identity(), err } });
                log.Line(name + ": not offered again until it changes");
                // An older copy of ours would keep overriding the updated archive.
                std::string why;
                if (a_to.mo2 && RemoveOlderCopy(out, c.path.filename(), c.info.Identity())) {
                    manifest = ReadManifestAt(a_to.manifest);
                    log.Line(name + ": removed the older repacked copy; the game uses the original");
                } else if (!a_to.mo2 && PutBackUpdatedOriginal(a_to.dataDir, out, a_to.manifest, c, why)) {
                    manifest = ReadManifestAt(a_to.manifest);
                    log.Line(name + ": the Vortex mod's copy now holds the updated original");
                } else if (!why.empty()) {
                    log.Line(name + ": could not give the Vortex mod's copy the updated original: " + why);
                }
            }
            if (auto why = NoRoomFor(out, estimate, free); !why.empty()) {  // every later archive would fail too
                StopForSpace(r, log, out, free, name + ": not repacked, " + why);
                break;
            }
            ++r.failed;
            r.messages.push_back(name + ": " + e);
            log.Line(r.messages.back());
            continue;
        }
        if (!manifestSaved) {
            manifest[mKey] = src;
            modNames[mKey] = c.path.filename();
            WriteManifestAt(a_to.manifest, manifest, modNames);
        }
        ++r.done;
        if (inPlace) ++r.updatedInPlace;
        r.bytesBefore += stats.inFileBytes;
        r.bytesAfter += stats.outFileBytes;
        log.Line(name + ": " + GbText(stats.inFileBytes) + " -> " + GbText(stats.outFileBytes) + ", " +
                 Converted(stats) + ", " + GbText(FreeBytes(out)) + " free" +
                 (inPlace ? "; written into the file Vortex deploys" : ""));
    }
    return r;
}

Report ApplyInPlace(const Plan& a_plan, Mode a_mode, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel)
{
    Report r;
    for (auto& note : Recover(a_plan.dataDir)) r.messages.push_back(std::move(note));
    std::error_code ec;
    Manifest installed = ReadInstalled(a_plan.toolDir);
    auto dataNames = NamesIn(a_plan.dataDir);
    // A backup folder the player chose: its originals are recorded where Restore() finds them anywhere.
    const bool custom = a_mode == Mode::kBackup && a_plan.CustomBackup();
    InsideList kept = custom ? ReadInsideList(a_plan.toolDir) : InsideList{};
    RunLog log(a_plan.toolDir / kRunLogName);
    log.Line(std::string("repack (") + (a_mode == Mode::kBackup ? "backup" : "replace") + "): " +
             std::to_string(a_plan.toRepack.size()) + " archives, " + GbText(FreeBytes(a_plan.dataDir)) + " free, " +
             GbText(a_plan.NeededBytes(a_mode)) + " needed");
    for (const auto& note : r.messages) log.Line("recovery: " + note);
    for (std::size_t i = 0; i < a_plan.toRepack.size(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& path = a_plan.toRepack[i].path;
        const auto name = Utf8(path.filename());
        auto fail = [&](const std::string& a_why) {
            ++r.failed;
            r.messages.push_back(name + ": " + a_why);
            log.Line(r.messages.back());
        };

        // The archive may have changed since planning (a mod manager, a game update).
        const auto now = Bsa::Inspect(path);
        if (!now || !now->NeedsRepack()) {
            ++r.skipped;
            r.messages.push_back(name + ": skipped, no longer needs repacking");
            continue;
        }

        if (LinkCount(path) > 1) {
            ++r.skipped;
            r.messages.push_back(name + ": skipped, it is a hard link shared with another folder");
            log.Line(r.messages.back());
            continue;
        }
        // The new copy exists next to the original until the swap.
        const auto estimate = now->EstimatedLz4Size();
        std::uint64_t free = 0;
        if (auto why = NoRoomFor(a_plan.dataDir, estimate, free); !why.empty()) {
            StopForSpace(r, log, a_plan.dataDir, free, name + ": not started, " + why);
            break;
        }
        if (custom && !SameVolume(path, a_plan.backupDir)) {  // the original's copy on the backup drive
            fs::create_directories(a_plan.backupDir, ec);
            if (auto why = NoRoomFor(a_plan.backupDir, now->fileSize, free); !why.empty()) {
                StopForSpace(r, log, a_plan.backupDir, free, name + ": not started, " + why);
                break;
            }
        }
        const auto part = WithSuffix(path, kPartSuffix);
        const auto next = WithSuffix(path, kNewSuffix);
        Repack::Stats stats;
        const auto err = Repack::Convert(path, part, a_threads,
            [&](std::uint64_t d, std::uint64_t t) {
                if (a_progress) a_progress(i, a_plan.Count(), name, d, t);
            },
            a_cancel, &stats);
        if (err == "cancelled") {
            r.cancelled = true;
            log.Line("cancelled during " + name);
            break;
        }
        if (!err.empty()) {
            if (stats.permanent) {  // fails the same way every time: not offered again until it changes
                Remember(a_plan.toolDir, { { path.filename(), now->Identity(), err } });
                log.Line(name + ": not offered again until it changes");
            }
            if (auto why = NoRoomFor(a_plan.dataDir, estimate, free); !why.empty()) {  // every later archive would fail too
                StopForSpace(r, log, a_plan.dataDir, free, name + ": not repacked, " + why);
                break;
            }
            fail(err);
            continue;
        }
        if (auto e = Move(part, next, false); !e.empty()) {
            fs::remove(part, ec);
            fail(e);
            continue;
        }

        if (custom) {
            // The player's backup folder: the original goes there first (renamed on the same drive, copied
            // completely to another), recorded for Restore(), then the new copy takes its place.
            const auto backup = a_plan.backupDir / path.filename();
            const auto key = Lower(path.wstring());
            std::string e;
            Source s;
            bool copied = false;
            if (!Identify(next, s)) {
                e = "could not read the repacked copy back";
            } else if (SameVolume(path, backup)) {
                fs::create_directories(backup.parent_path(), ec);
                kept[key] = { s.id, path, backup };
                WriteInsideList(a_plan.toolDir, kept);
                WriteIntentText(a_plan.toolDir, "inside\t" + Utf8(path) + "\t" + Utf8(backup));
                if (e = Move(path, backup, true); e.empty())
                    if (e = Move(next, path, false); !e.empty())
                        if (const auto back = Move(backup, path, false); !back.empty())
                            e += " (the original is " + Utf8(backup) + ")";
                ClearIntent(a_plan.toolDir);
            } else if (e = CopyAside(path, backup); e.empty()) {
                copied = true;
                kept[key] = { s.id, path, backup };
                WriteInsideList(a_plan.toolDir, kept);
                e = Move(next, path, true);
            }
            if (!e.empty()) {
                if (kept.erase(key)) WriteInsideList(a_plan.toolDir, kept);
                if (copied) fs::remove(backup, ec);  // the original is still in place
                fs::remove(next, ec);
                fail(e);
                continue;
            }
        } else if (a_mode == Mode::kBackup) {
            fs::create_directories(a_plan.backupDir, ec);
            const auto backup = a_plan.backupDir / path.filename();
            WriteIntent(a_plan.toolDir, path);
            // A backup of an older version of this archive is replaced: the
            // current file is the original that must come back on restore.
            if (auto e = Move(path, backup, true); !e.empty()) {
                ClearIntent(a_plan.toolDir);
                fs::remove(next, ec);
                fail(e);
                continue;
            }
            if (auto e = Move(next, path, false); !e.empty()) {
                const auto back = Move(backup, path, false);
                ClearIntent(a_plan.toolDir);
                fs::remove(next, ec);
                fail(e + (back.empty() ? " (original put back)" : " (original is in the backup folder: " + back + ")"));
                continue;
            }
            ClearIntent(a_plan.toolDir);
        } else if (auto e = Move(next, path, true); !e.empty()) {
            fs::remove(next, ec);
            fail(e);
            continue;
        }
        ++r.done;
        r.bytesBefore += stats.inFileBytes;
        r.bytesAfter += stats.outFileBytes;
        if (Source s; Identify(path, s)) {
            const auto iKey = Lower(path.filename().wstring());
            installed[iKey] = s;
            dataNames[iKey] = path.filename();
            WriteInstalled(a_plan.toolDir, installed, dataNames);
        }
        log.Line(name + ": " + GbText(stats.inFileBytes) + " -> " + GbText(stats.outFileBytes) + ", " +
                 Converted(stats) + ", " + GbText(FreeBytes(a_plan.dataDir)) + " free");
    }
    return r;
}

// Repacks a_repack, then puts our copies a_moves in place, where each archive
// is (Candidate::realSource), never as a copy in our own mod.
// With a_keep (inside the mods): MO2's file is swapped by renames, its original
// kept beside it as X.bsa.mohidden; Vortex's staging file keeps its identity and
// gets the new bytes (Overwrite), after a copy of the original went to
// Backup\Vortex\<mod>. Each swap is recorded in repacked-in-mods.txt before it
// happens, and marked for Recover() while it happens.
// Without a_keep (kMo2GameInPlace, kMo2InPlace, kVortexInPlace) no original is
// kept: MO2's file is replaced by one rename (a game archive's new copy is made
// in <root>\Faster Archives\work and renamed onto its Data path, which reaches
// the real file through MO2's virtual file system); Vortex's gets the new bytes.
// Keep::kFolder (kMo2InPlaceBackup, kVortexInPlaceBackup) keeps each original in
// Plan::backupDir: <folder>\X.bsa for a game archive, <folder>\<mod folder>\X.bsa
// for a mod's. A MO2 mod's file on that drive is renamed there; anything else is
// copied there completely first (another drive, a game archive seen through MO2's
// virtual Data folder, a file Vortex deploys), then replaced as without a_keep.
Report ApplyInside(const Plan& a_plan, const std::vector<Candidate>& a_repack, const std::vector<Candidate>& a_moves,
    Keep a_keep, std::size_t a_first, std::size_t a_total, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel)
{
    Report r;
    std::error_code ec;
    const bool mo2 = !a_plan.outputDir.empty();
    for (auto& note : Recover(a_plan.dataDir)) r.messages.push_back(std::move(note));
    RunLog log(RunLogFor(a_plan.dataDir, a_plan.outputDir));
    log.Line(a_keep == Keep::kFolder ? "repack in place, originals kept in " + Utf8(a_plan.backupDir) + ": " +
                                           std::to_string(a_repack.size()) + " archives, " + std::to_string(a_moves.size()) +
                                           " moved from our mod"
             : a_keep == Keep::kBeside ? "repack inside the mods (" + Utf8(a_plan.insideReason) + "), originals kept: " +
                          std::to_string(a_repack.size()) + " archives, " + std::to_string(a_moves.size()) +
                          " moved from our mod, " + GbText(a_plan.insideBytes) + " needed"
                    : "repack in place, originals replaced: " + std::to_string(a_repack.size()) + " archives, " +
                          std::to_string(a_moves.size()) + " moved from our mod");
    InsideList list = ReadInsideList(a_plan.toolDir);
    Manifest installed = ReadInstalled(a_plan.toolDir);  // the game's own archives replaced in place
    auto dataNames = NamesIn(a_plan.dataDir);
    const auto work = WorkDirFor(a_plan.dataDir);
    const auto ourDir = mo2 ? a_plan.outputDir : a_plan.vortexModDir;
    const auto manifestFile = mo2 ? a_plan.outputDir / kMo2Manifest : a_plan.toolDir / kVortexManifest;
    Manifest manifest = ReadManifestAt(manifestFile);
    auto ourNames = ourDir.empty() ? std::map<std::wstring, fs::path>{} : NamesIn(ourDir);
    // Our copy in our own mod is done with once the mod's own file is repacked.
    auto dropOurCopy = [&](const fs::path& a_name) {
        const auto key = Lower(a_name.filename().wstring());
        if (!manifest.count(key))
            return;
        ClearReadOnly(ourDir / a_name.filename());
        fs::remove(ourDir / a_name.filename(), ec);
        manifest.erase(key);
        ourNames.erase(key);
        WriteManifestAt(manifestFile, manifest, ourNames);
    };
    auto record = [&](const fs::path& a_real, const fs::path& a_backup, const fs::path& a_newBytes) {
        Source s;
        if (!Identify(a_newBytes, s))
            return false;
        list[Lower(a_real.wstring())] = { s.id, a_real, a_backup };
        WriteInsideList(a_plan.toolDir, list);
        return true;
    };
    auto unrecord = [&](const fs::path& a_real) {
        list.erase(Lower(a_real.wstring()));
        WriteInsideList(a_plan.toolDir, list);
    };
    auto vortexBackupOf = [&](const fs::path& a_real) {
        return a_plan.toolDir / L"Backup" / L"Vortex" / a_real.parent_path().filename() / a_real.filename();
    };
    // The original's bytes are copied aside, completely, before the file is written.
    auto copyAside = [](const fs::path& a_real, const fs::path& a_backup) { return CopyAside(a_real, a_backup); };
    // Vortex: the new bytes go into the deployed file itself.
    auto writeInto = [&](const fs::path& a_from, const fs::path& a_real) -> std::string {
        WriteIntentText(a_plan.toolDir, "overwrite\t" + Utf8(a_real) + "\t" + Utf8(a_from));
        bool started = false;
        auto err = Overwrite(a_from, a_real, started);
        if (!err.empty() && started)
            return err + "; it is finished on the next start";  // the marker stays for Recover()
        ClearIntent(a_plan.toolDir);
        return err;
    };

    const auto count = a_repack.size() + a_moves.size();
    for (std::size_t i = 0; i < count; ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const bool move = i >= a_repack.size();
        const auto& c = move ? a_moves[i - a_repack.size()] : a_repack[i];
        // MO2: a game archive is replaced through its Data path; everything else at its real place.
        const bool gameArchive = mo2 && a_keep != Keep::kBeside && !move &&
                                 InGameData(c.realSource.empty() ? c.path : c.realSource, a_plan.dataDir);
        const auto real = gameArchive ? c.path : c.realSource;
        const auto name = Utf8(real.filename());
        const auto index = a_first + i;
        auto fail = [&](const std::string& a_why) {
            ++r.failed;
            r.messages.push_back(name + ": " + a_why);
            log.Line(r.messages.back());
        };
        auto skip = [&](const std::string& a_why) {
            ++r.skipped;
            r.messages.push_back(name + ": " + a_why);
            log.Line(r.messages.back());
        };
        Source current;
        if (!Identify(real, current)) {
            fail("the mod's archive was not found");
            continue;
        }
        if (move) {  // our copy only fits the version it was made from
            const auto entry = manifest.find(Lower(c.path.filename().wstring()));
            if (entry == manifest.end() || !(entry->second.id == current.id) || !fs::exists(c.path, ec)) {
                skip("skipped, the mod's archive changed since; offered again on the next start");
                continue;
            }
        } else if (const auto now = Bsa::Inspect(real); !now || !now->NeedsRepack()) {
            // If this was a refresh of an older copy of ours and the updated archive no longer
            // needs repacking, make way for the updated archive so it does not loop on every start.
            if (c.refresh) {
                if (mo2) {
                    dropOurCopy(real.filename());
                } else {
                    std::string why;
                    if (PutBackUpdatedOriginal(a_plan.dataDir, ourDir, manifestFile, c, why))
                        manifest = ReadManifestAt(manifestFile);
                }
            }
            skip("skipped, no longer needs repacking");
            continue;
        }
        const auto backup = a_keep == Keep::kNone ? fs::path()
                          : a_keep == Keep::kFolder
                              ? (gameArchive || InGameData(real, a_plan.dataDir)
                                        ? a_plan.backupDir / real.filename()
                                        : a_plan.backupDir / real.parent_path().filename() / real.filename())
                          : mo2 ? WithSuffix(real, kHiddenSuffix)
                                : vortexBackupOf(real);
        // Kept in the folder by a complete copy, not a rename: another drive, a game archive seen through
        // MO2's virtual Data folder, or a file Vortex deploys (it keeps its identity).
        const bool folderCopy = a_keep == Keep::kFolder && (gameArchive || !mo2 || !SameVolume(real, backup));
        if (mo2 && a_keep == Keep::kBeside && fs::exists(backup, ec)) {
            skip("left as it is, " + Utf8(backup.filename()) + " already exists in its mod");
            continue;
        }
        if (gameArchive) fs::create_directories(work, ec);  // a folder that does not exist reports no free space
        const auto spaceDir = gameArchive ? work : mo2 ? real.parent_path() : a_plan.toolDir;
        // The new copy, and a copied original on the same drive (Vortex inside the mods: in the tool folder).
        const auto need = (move ? 0 : c.info.EstimatedLz4Size()) + (a_keep == Keep::kBeside && !mo2 ? current.id.size : 0) +
                          (folderCopy && SameVolume(spaceDir, backup) ? current.id.size : 0);
        std::uint64_t free = 0;
        if (auto why = NoRoomFor(spaceDir, need, free); !why.empty()) {
            StopForSpace(r, log, spaceDir, free, name + ": not started, " + why);
            break;
        }
        if (folderCopy && !SameVolume(spaceDir, backup)) {  // the original's copy on the backup drive
            fs::create_directories(backup.parent_path(), ec);
            if (auto why = NoRoomFor(backup.parent_path(), current.id.size, free); !why.empty()) {
                StopForSpace(r, log, backup.parent_path(), free, name + ": not started, " + why);
                break;
            }
        }
        if (a_progress) a_progress(index, a_total, name, 0, 1);

        // The new bytes: converted from the mod's file, or our copy.
        fs::path newBytes = c.path;
        Repack::Stats stats;
        if (!move) {
            newBytes = gameArchive ? work / (real.filename().wstring() + kPartSuffix)
                     : mo2         ? WithSuffix(real, kPartSuffix)
                                   : a_plan.toolDir / (real.filename().wstring() + kPartSuffix);
            fs::create_directories(newBytes.parent_path(), ec);
            if (mo2 && !gameArchive) WriteIntentText(a_plan.toolDir, "inside\t" + Utf8(real) + "\t" + Utf8(backup));
            const auto err = Repack::Convert(c.path, newBytes, a_threads,
                [&](std::uint64_t d, std::uint64_t t) {
                    if (a_progress) a_progress(index, a_total, name, d, t);
                },
                a_cancel, &stats);
            if (err == "cancelled") {
                ClearIntent(a_plan.toolDir);
                r.cancelled = true;
                log.Line("cancelled during " + name);
                break;
            }
            if (!err.empty()) {
                ClearIntent(a_plan.toolDir);
                if (stats.permanent) {
                    Remember(a_plan.toolDir, { { real.filename(), c.info.Identity(), err } });
                    log.Line(name + ": not offered again until it changes");
                    if (c.refresh) {
                        std::string why;
                        if (mo2 && RemoveOlderCopy(ourDir, real.filename(), c.info.Identity())) {
                            manifest = ReadManifestAt(manifestFile);
                            log.Line(name + ": removed the older repacked copy; the game uses the original");
                        } else if (!mo2 && PutBackUpdatedOriginal(a_plan.dataDir, ourDir, manifestFile, c, why)) {
                            manifest = ReadManifestAt(manifestFile);
                            log.Line(name + ": the Vortex mod's copy now holds the updated original");
                        }
                    }
                }
                if (auto why = NoRoomFor(spaceDir, need, free); !why.empty()) {
                    StopForSpace(r, log, spaceDir, free, name + ": not repacked, " + why);
                    break;
                }
                fail(err);
                continue;
            }
        }

        std::string err;
        if (mo2 && (a_keep == Keep::kNone || folderCopy)) {
            // One rename onto the original: the original or the new copy, never neither. A game archive's
            // new copy waits in the work folder (a leftover there is discarded on the next run). Kept in the
            // backup folder: the original is copied there completely first, and recorded.
            bool copiedAside = false;
            if (folderCopy) {
                err = copyAside(real, backup);
                copiedAside = err.empty();
                if (err.empty() && !record(real, backup, newBytes)) err = "could not read the repacked copy back";
            }
            const auto next = gameArchive ? work / (real.filename().wstring() + kNewSuffix) : WithSuffix(real, kNewSuffix);
            if (err.empty()) {
                if (!gameArchive) WriteIntentText(a_plan.toolDir, "inside\t" + Utf8(real) + "\t");
                bool copied = false;
                err = Move(newBytes, next, true);
                if (!err.empty() && move) {  // our mod on another drive: copied instead
                    copied = CopyFileW(newBytes.c_str(), next.c_str(), FALSE) && FlushFile(next);
                    err = copied ? std::string() : Win32Error(GetLastError());
                }
                if (err.empty()) {
                    err = Move(next, real, true);
                    if (!err.empty()) {
                        if (move && !copied) (void)Move(next, newBytes, true);  // our copy back into our mod
                        else fs::remove(next, ec);
                    }
                }
                ClearIntent(a_plan.toolDir);
            }
            if (!err.empty() && folderCopy) {  // the original is still in place
                unrecord(real);
                if (copiedAside) fs::remove(backup, ec);
            }
            if (!err.empty() && !move) fs::remove(newBytes, ec);
            if (err.empty() && gameArchive) {
                if (Source s; Identify(real, s)) {
                    const auto iKey = Lower(real.filename().wstring());
                    installed[iKey] = s;
                    dataNames[iKey] = real.filename();
                    WriteInstalled(a_plan.toolDir, installed, dataNames);
                }
            }
        } else if (mo2) {
            // Renames inside the mod folder: new copy beside the file, original hidden (or into the backup
            // folder on the same drive), new copy in its place.
            if (a_keep == Keep::kFolder) fs::create_directories(backup.parent_path(), ec);
            const auto next = WithSuffix(real, kNewSuffix);
            WriteIntentText(a_plan.toolDir, "inside\t" + Utf8(real) + "\t" + Utf8(backup));
            bool copied = false;  // our copy is still in our mod (moved: it must go back there on failure)
            err = Move(newBytes, next, true);
            if (!err.empty() && move) {  // our mod on another drive: copied instead
                copied = CopyFileW(newBytes.c_str(), next.c_str(), FALSE) && FlushFile(next);
                err = copied ? std::string() : Win32Error(GetLastError());
            }
            const bool nextExists = err.empty();
            auto undoNext = [&] {
                if (move && !copied) (void)Move(next, newBytes, true);  // our copy back into our mod
                else fs::remove(next, ec);
            };
            if (err.empty() && !record(real, backup, next)) err = "could not read the repacked copy back";
            if (err.empty()) {
                if (err = Move(real, backup, a_keep == Keep::kFolder); !err.empty()) {
                    unrecord(real);
                    undoNext();
                } else if (err = Move(next, real, false); !err.empty()) {
                    const auto back = Move(backup, real, false);
                    unrecord(real);
                    undoNext();
                    if (!back.empty()) err += " (the original is " + Utf8(backup) + ")";
                }
            } else if (nextExists) {
                undoNext();
            }
            ClearIntent(a_plan.toolDir);
            if (!err.empty() && !move) fs::remove(newBytes, ec);
        } else {
            // Vortex: (a complete copy of the original first, when kept), then the new bytes into the deployed file.
            bool copiedAside = false;
            if (a_keep != Keep::kNone) {
                err = copyAside(real, backup);
                copiedAside = err.empty();
                if (err.empty() && !record(real, backup, newBytes)) err = "could not read the repacked copy back";
            }
            if (err.empty()) {
                err = writeInto(newBytes, real);
            }
            const bool interruptedOverwrite = err.find("next start") != std::string::npos;
            if (!err.empty() && !interruptedOverwrite) {
                if (a_keep != Keep::kNone) {
                    unrecord(real);
                    if (copiedAside) fs::remove(backup, ec);
                }
            }
            if (!move && !interruptedOverwrite) fs::remove(newBytes, ec);
            if (interruptedOverwrite) {
                // Keep the in-progress intent intact for Recover(): never let a later archive clobber it.
                fail(err);
                break;
            }
        }
        if (!err.empty()) {
            fail(err);
            continue;
        }
        dropOurCopy(real.filename());
        ++r.done;
        r.bytesBefore += current.id.size;
        r.bytesAfter += FileSizeOrZero(real);
        if (a_progress) a_progress(index, a_total, name, 1, 1);
        log.Line(name + (move ? ": our copy moved into its mod (" : gameArchive ? ": repacked in place (" : ": repacked inside its mod (") +
                 Utf8(real.parent_path()) + ")" + (move ? std::string() : ", " + Converted(stats)) +
                 (a_keep != Keep::kNone ? "; original kept as " + Utf8(backup) : std::string("; original replaced")));
    }
    RemoveWorkDir(a_plan.dataDir);
    return r;
}
}  // namespace

Report Apply(const Plan& a_plan, Mode a_mode, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel)
{
    const auto first = a_plan.toRepack.size() + a_plan.toVortexMod.size();
    // Inside the mods, originals kept (PGLite, PGPatcher): the mods' archives under kBackup, kReplace, kMo2Mod
    // and kMo2GameInPlace.
    auto inside = [&](Report& a_r) {
        if (a_plan.InsideCount() && !a_r.cancelled && !a_r.lowSpace)
            Merge(a_r, ApplyInside(a_plan, a_plan.toRepackInside, a_plan.toMoveInside, Keep::kBeside, first, a_plan.Count(),
                           a_threads, a_progress, a_cancel));
    };
    const ModTarget ourMo2Mod{ a_plan.outputDir, a_plan.outputDir / kMo2Manifest,
        a_plan.outputDir / kMo2RunLog, "MO2 mod", true, a_plan.toolDir, a_plan.dataDir };
    if (a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace || a_mode == Mode::kMo2InPlaceBackup ||
        a_mode == Mode::kMo2ModsBackup) {
        // MO2, replaced in place: the game's own archives first, then the mods'.
        std::vector<Candidate> game, mods;
        for (const auto& c : a_plan.toRepack)
            (c.realSource.empty() || InGameData(c.realSource, a_plan.dataDir) ? game : mods).push_back(c);
        if (a_mode == Mode::kMo2ModsBackup) {
            // The game's own replaced (nothing kept), then the mods' with their originals in the backup folder.
            Report r = ApplyInside(a_plan, game, {}, Keep::kNone, 0, a_plan.Count(), a_threads, a_progress, a_cancel);
            mods.insert(mods.end(), a_plan.toRepackInside.begin(), a_plan.toRepackInside.end());
            if ((!mods.empty() || !a_plan.toMoveInside.empty()) && !r.cancelled && !r.lowSpace)
                Merge(r, ApplyInside(a_plan, mods, a_plan.toMoveInside, Keep::kFolder, game.size(), a_plan.Count(),
                             a_threads, a_progress, a_cancel));
            return r;
        }
        if (a_mode != Mode::kMo2GameInPlace) {
            game.insert(game.end(), mods.begin(), mods.end());
            game.insert(game.end(), a_plan.toRepackInside.begin(), a_plan.toRepackInside.end());
            return ApplyInside(a_plan, game, a_plan.toMoveInside,
                a_mode == Mode::kMo2InPlaceBackup ? Keep::kFolder : Keep::kNone, 0, a_plan.Count(), a_threads,
                a_progress, a_cancel);
        }
        Report r = ApplyInside(a_plan, game, {}, Keep::kNone, 0, a_plan.Count(), a_threads, a_progress, a_cancel);
        if (!mods.empty() && !r.cancelled && !r.lowSpace)  // the mods' archives kept: copies in our mod
            Merge(r, ApplyToMod(mods, ourMo2Mod, game.size(), a_plan.Count(), a_plan.SizesOf(false).estimate + kReserveBytes,
                         a_threads, a_progress, a_cancel));
        inside(r);
        return r;
    }
    if (a_mode == Mode::kVortexInPlace || a_mode == Mode::kVortexInPlaceBackup || a_mode == Mode::kVortexModsBackup) {
        // The game's own archives as in replace mode (or backup mode, keeping originals), then the Vortex
        // mods' in their staging folder (their originals kept in the backup folder, or not).
        const bool keepGame = a_mode == Mode::kVortexInPlaceBackup;
        const auto keepMods = a_mode == Mode::kVortexInPlace ? Keep::kNone : Keep::kFolder;
        Report r;
        if (!a_plan.toRepack.empty())
            r = ApplyInPlace(a_plan, keepGame ? Mode::kBackup : Mode::kReplace, a_threads, a_progress, a_cancel);
        if (r.cancelled || r.lowSpace)
            return r;
        // A copy of ours the game reads now is renewed where it is (Data links it), not
        // replaced in the mod it came from: Data would keep linking the old copy until a deploy.
        std::vector<Candidate> renewed, mods;
        for (const auto& c : a_plan.toVortexMod) (c.refresh ? renewed : mods).push_back(c);
        if (!renewed.empty()) {
            const ModTarget vortex{ a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, a_plan.toolDir / kRunLogName,
                "Vortex mod", false, a_plan.toolDir, a_plan.dataDir };
            std::uint64_t need = kReserveBytes;
            for (const auto& c : renewed) need += c.info.EstimatedLz4Size();
            auto copies = ApplyToMod(renewed, vortex, a_plan.toRepack.size(), a_plan.Count(), need, a_threads,
                a_progress, a_cancel);
            copies.vortexDone = copies.done - copies.updatedInPlace;
            Merge(r, std::move(copies));
            if (r.cancelled || r.lowSpace)
                return r;
        }
        mods.insert(mods.end(), a_plan.toRepackInside.begin(), a_plan.toRepackInside.end());
        if (!mods.empty() || !a_plan.toMoveInside.empty())
            Merge(r, ApplyInside(a_plan, mods, a_plan.toMoveInside, keepMods,
                         a_plan.toRepack.size() + renewed.size(),
                         a_plan.Count(), a_threads, a_progress, a_cancel));
        return r;
    }
    if (a_mode == Mode::kMo2Mod) {
        Report r;
        if (!a_plan.toRepack.empty()) {
            r = ApplyToMod(a_plan.toRepack, ourMo2Mod, 0, a_plan.Count(), a_plan.NeededBytes(a_mode), a_threads, a_progress,
                a_cancel);
            // With the mod enabled its copies hide originals in the game's Data
            // folder; the game version they were made with tells a game update.
            if (r.done) RecordGameVersion(a_plan.outputDir, GameVersionAt(a_plan.dataDir));
        }
        inside(r);
        return r;
    }
    Report r;
    if (!a_plan.toRepack.empty())
        r = ApplyInPlace(a_plan, a_mode, a_threads, a_progress, a_cancel);
    if (!a_plan.toVortexMod.empty() && !r.cancelled && !r.lowSpace) {
        const ModTarget vortex{ a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, a_plan.toolDir / kRunLogName,
            "Vortex mod", false, a_plan.toolDir, a_plan.dataDir };
        auto copies = ApplyToMod(a_plan.toVortexMod, vortex, a_plan.toRepack.size(), a_plan.Count(),
            a_plan.vortexEstimatedBytes + kReserveBytes, a_threads, a_progress, a_cancel);
        copies.vortexDone = copies.done - copies.updatedInPlace;
        Merge(r, std::move(copies));
    }
    inside(r);
    return r;
}

namespace
{
// Where an archive repacked inside its mod went: a folder beside its mod folder
// (renamed), or in the mods folder beside Overwrite (Create Mod), holding a file
// of that name with the recorded fingerprint. Empty when none does.
fs::path MovedTo(const fs::path& a_recorded, const Bsa::Fingerprint& a_id)
{
    const auto above = a_recorded.parent_path().parent_path();
    for (const auto& mods : { above, above / L"mods" }) {
        std::error_code ec;
        for (const auto& mod : fs::directory_iterator(mods, ec)) {
            const auto file = mod.path() / a_recorded.filename();
            if (Source s; Identify(file, s) && s.id == a_id) return file;
        }
    }
    return {};
}
}  // namespace

Report RestoreInside(const fs::path& a_dataDir, const Progress& a_progress, const std::atomic<bool>* a_cancel)
{
    Report r;
    std::error_code ec;
    const auto toolDir = ToolDirFor(a_dataDir);
    auto list = ReadInsideList(toolDir);
    if (list.empty())
        return r;
    Manifest installed = ReadInstalled(toolDir);
    const auto installedBefore = installed.size();
    RunLog log(toolDir / kRunLogName);
    log.Line("restore inside the mods and from the backup folder: " + std::to_string(list.size()) + " archives");
    std::set<std::pair<fs::path, bool>> emptied;  // folders restored originals came from; true: a mod's folder in them
    const auto total = list.size();
    std::size_t i = 0;
    for (auto it = list.begin(); it != list.end(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        auto rec = it->second;
        // Its mod folder renamed, or moved out of Overwrite with Create Mod: found by its fingerprint.
        if (!fs::exists(rec.real, ec))
            if (const auto moved = MovedTo(rec.real, rec.id); !moved.empty()) {
                const auto hidden = WithSuffix(moved, kHiddenSuffix);
                if (EndsWithI(rec.backup.wstring(), kHiddenSuffix) && fs::exists(hidden, ec)) rec.backup = hidden;
                rec.real = moved;
            }
        const auto name = Utf8(rec.real.filename());
        if (a_progress) a_progress(i, total, name, 0, 1);
        const bool realExists = fs::exists(rec.real, ec);
        Source now;
        const bool readable = realExists && Identify(rec.real, now);
        // Protect valid updated archives (readable && now.id != rec.id) and removed mods (!realExists).
        // If rec.real still exists but is unreadable/corrupt (e.g. half-written), still restore the backup over it.
        if (!realExists || (readable && !(now.id == rec.id))) {
            // The mod was updated or removed since: its own file stays as it is.
            r.messages.push_back(name + (realExists ? ": left as it is, the mod's archive changed since"
                                                    : ": left as it is, the mod's archive is gone") +
                                 (fs::exists(rec.backup, ec) ? "; the older original is kept as " + Utf8(rec.backup) : ""));
            log.Line(r.messages.back());
            it = list.erase(it);
            continue;
        }
        if (!fs::exists(rec.backup, ec)) {
            ++r.failed;
            r.messages.push_back(name + ": the original is missing (" + Utf8(rec.backup) + ")");
            log.Line(r.messages.back());
            it = list.erase(it);
            continue;
        }
        const auto before = FileSizeOrZero(rec.real);
        std::string err;
        bool interruptedOverwrite = false;
        if (EndsWithI(rec.backup.wstring(), kHiddenSuffix)) {
            err = Move(rec.backup, rec.real, true);  // MO2: the hidden original takes its place again
        } else if (LinkCount(rec.real) > 1) {
            // Vortex deploys it as a hard link: the original's bytes go back into the file, which keeps its identity.
            WriteIntentText(toolDir, "overwrite\t" + Utf8(rec.real) + "\t" + Utf8(rec.backup));
            bool started = false;
            err = Overwrite(rec.backup, rec.real, started, false);  // restore original timestamps too
            if (err.empty() || !started) ClearIntent(toolDir);
            else interruptedOverwrite = true;
            if (err.empty()) fs::remove(rec.backup, ec);
        } else if (SameVolume(rec.backup, rec.real)) {
            err = Move(rec.backup, rec.real, true);  // one rename: the original or the repacked file, never neither
        } else {
            // A backup folder on another drive: a complete copy beside the archive (a game archive's in the work
            // folder, outside a virtual Data folder), then one rename onto it.
            const auto stage = InGameData(rec.real, a_dataDir) ? WorkDirFor(a_dataDir) / (rec.real.filename().wstring() + kNewSuffix)
                                                               : WithSuffix(rec.real, kNewSuffix);
            fs::create_directories(stage.parent_path(), ec);
            WriteIntentText(toolDir, "restore-stage\t" + Utf8(rec.real) + "\t" + Utf8(stage));
            ClearReadOnly(stage);
            if (!CopyFileW(rec.backup.c_str(), stage.c_str(), FALSE) || !FlushFile(stage))
                err = "could not copy the original back: " + Win32Error(GetLastError());
            else
                err = Move(stage, rec.real, true);
            if (!err.empty()) fs::remove(stage, ec);
            ClearIntent(toolDir);
            if (err.empty()) fs::remove(rec.backup, ec);
            RemoveWorkDir(a_dataDir);
        }
        if (!err.empty()) {
            ++r.failed;
            r.messages.push_back(name + ": " + err);
            log.Line(r.messages.back());
            if (interruptedOverwrite) break;  // preserve in-progress intent for Recover()
            ++it;
            continue;
        }
        if (InGameData(rec.real, a_dataDir))
            installed.erase(Lower(rec.real.filename().wstring()));
        if (a_progress) a_progress(i, total, name, 1, 1);
        ++r.done;
        r.bytesBefore += before;
        r.bytesAfter += FileSizeOrZero(rec.real);
        log.Line(name + ": original put back in " + Utf8(rec.real.parent_path()));
        if (!EndsWithI(rec.backup.wstring(), kHiddenSuffix)) {
            // A mod's original sits in a folder named after its mod inside the backup folder; a game archive's
            // directly in the backup folder.
            const auto dir = rec.backup.parent_path();
            const bool modFolder = !InGameData(rec.real, a_dataDir) &&
                                   Lower(dir.filename().wstring()) == Lower(rec.real.parent_path().filename().wstring());
            emptied.emplace(dir, modFolder);
        }
        it = list.erase(it);
    }
    WriteInsideList(toolDir, list);
    if (installed.size() != installedBefore)
        WriteInstalled(toolDir, installed, NamesIn(a_dataDir));
    // A backup folder's mod folders left empty, and the backup folder itself when nothing is left in it.
    // Never anything above it (the player's own folders), and never a drive.
    for (const auto& [dir, modFolder] : emptied) {
        if (dir.has_relative_path() && fs::is_empty(dir, ec)) fs::remove(dir, ec);
        if (const auto up = dir.parent_path(); modFolder && up.has_relative_path() && fs::is_empty(up, ec)) fs::remove(up, ec);
    }
    // Empty folders of Vortex originals.
    const auto vortexBackups = BackupDirFor(a_dataDir) / L"Vortex";
    for (const auto& dir : fs::directory_iterator(vortexBackups, ec))
        if (fs::is_empty(dir.path(), ec)) fs::remove(dir.path(), ec);
    if (fs::is_empty(vortexBackups, ec)) fs::remove(vortexBackups, ec);
    return r;
}

Report Restore(const fs::path& a_dataDir, const Progress& a_progress, const std::atomic<bool>* a_cancel,
    bool a_insideOnly)
{
    Report r;
    for (auto& note : Recover(a_dataDir)) r.messages.push_back(std::move(note));
    // Inside the mods first: Vortex deploys those into Data, where the pass
    // below would take them for archives repacked without a backup.
    Merge(r, RestoreInside(a_dataDir, a_progress, a_cancel));
    if (a_insideOnly || r.cancelled)
        return r;
    std::error_code ec;
    const auto backupDir = BackupDirFor(a_dataDir);
    Manifest installed = ReadInstalled(ToolDirFor(a_dataDir));
    const auto installedCount = installed.size();

    RunLog log(ToolDirFor(a_dataDir) / kRunLogName);
    log.Line("restore: " + GbText(FreeBytes(a_dataDir)) + " free");
    for (const auto& note : r.messages) log.Line("recovery: " + note);
    struct Item
    {
        fs::path archive, backup;
    };
    std::vector<Item> items;
    std::size_t withoutBackup = 0;
    for (const auto& path : FilesEndingWith(a_dataDir, L".bsa")) {
        // Only an archive that is still repacked (or damaged/unreadable with a backup)
        // is replaced: a valid newer version installed since is never overwritten.
        const auto info = Bsa::Inspect(path);
        if (info && info->codec != Bsa::Codec::kParallel)
            continue;
        auto backup = backupDir / path.filename();
        if (!fs::exists(backup, ec))
            backup = WithSuffix(path, kLegacyBackupSuffix);
        if (!fs::exists(backup, ec)) {
            if (info) ++withoutBackup;
            continue;
        }
        items.push_back({ path, backup });
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& [path, backup] = items[i];
        const auto name = Utf8(path.filename());
        if (a_progress) a_progress(i, items.size(), name, 0, 1);
        const auto before = FileSizeOrZero(path);
        if (auto e = Move(backup, path, true); !e.empty()) {
            ++r.failed;
            r.messages.push_back(name + ": " + e);
            log.Line(r.messages.back());
            continue;
        }
        if (a_progress) a_progress(i, items.size(), name, 1, 1);
        ++r.done;
        r.bytesBefore += before;
        r.bytesAfter += FileSizeOrZero(path);
        installed.erase(Lower(path.filename().wstring()));
        log.Line(name + ": original put back");
    }
    if (installed.size() != installedCount)
        WriteInstalled(ToolDirFor(a_dataDir), installed, NamesIn(a_dataDir));

    // Leftover backups are never forced back over newer files.
    for (const auto& backup : FilesEndingWith(backupDir, L".bsa")) {
        const auto target = a_dataDir / backup.filename();
        r.messages.push_back(Utf8(backup.filename()) +
            (fs::exists(target, ec) ? ": backup kept, the archive was updated after repacking"
                                    : ": backup kept, the archive is no longer installed"));
    }
    if (withoutBackup)
        r.messages.push_back(std::to_string(withoutBackup) +
            " archives already decode in parallel and have no backup (repacked replacing the originals, or "
            "shipped this way): they stay as they are, and the game reads them with or without Faster Archives");
    if (fs::is_empty(backupDir, ec))
        fs::remove(backupDir, ec);
    if (!ReadManifestAt(ToolDirFor(a_dataDir) / kVortexManifest).empty())
        r.messages.push_back("archives of your Vortex mods were repacked into the Vortex mod \"" +
            Utf8(Mo2Env::kModName) + "\": they stay until you remove that mod in Vortex");
    return r;
}

Report RestoreMo2(const fs::path& a_outputDir)
{
    Report r;
    std::error_code ec;
    const auto manifest = ReadManifest(a_outputDir);
    for (const auto& path : FilesEndingWith(a_outputDir, L".bsa")) {
        if (!manifest.count(Lower(path.filename().wstring()))) {
            r.messages.push_back(Utf8(path.filename()) + ": kept, not created by Faster Archives");
            continue;
        }
        r.bytesBefore += FileSizeOrZero(path);
        ClearReadOnly(path);
        if (fs::remove(path, ec)) ++r.done;
        else {
            ++r.failed;
            r.messages.push_back(Utf8(path.filename()) + ": could not delete");
        }
    }
    for (const auto* f : { kMo2Manifest, kMo2Instructions, kMo2RunLog, kMo2GameVersion, L"meta.ini" })
        fs::remove(a_outputDir / f, ec);
    for (const auto& part : FilesEndingWith(a_outputDir, kPartSuffix)) fs::remove(part, ec);
    if (fs::is_empty(a_outputDir, ec)) fs::remove(a_outputDir, ec);
    return r;
}

void SetFreeSpaceProbe(std::uint64_t (*a_probe)(const fs::path&))
{
    g_freeBytes = a_probe ? a_probe : SystemFreeBytes;
}

void SetRealPathProbe(fs::path (*a_probe)(const fs::path&)) { g_realPath = a_probe; }

void SetVolumeProbe(std::wstring (*a_probe)(const fs::path&)) { g_volumeOf = a_probe; }

std::wstring InsideModsReason(const fs::path& a_dataDir, bool a_setting)
{
    std::error_code ec;
    if (fs::exists(a_dataDir / L"SKSE" / L"Plugins" / L"PGLite.dll", ec))
        return L"PGLite is installed";
    for (const auto* output : { L"PGPatcher.esp", L"ParallaxGen.esp", L"ParallaxGen_Diff.json" })
        if (fs::exists(a_dataDir / output, ec))
            return L"PGPatcher's output is installed";
    if (a_setting)
        return L"bRepackInsideMods=1 is set";
    return {};
}

bool HasInsideRepacks(const fs::path& a_dataDir) { return !ReadInsideList(ToolDirFor(a_dataDir)).empty(); }

namespace
{
constexpr const char* kVortexParagraph = "Archives that Vortex deploys from your mods were not changed.";

std::string VortexParagraph(const Plan& a_plan)
{
    return std::string("\r\n") + kVortexParagraph + " Faster Archives repacked copies\r\n" +
           "of them into the Vortex mod \"" + Utf8(Mo2Env::kModName) + "\"" +
           (a_plan.vortexModDir.empty() ? std::string(".") : ":\r\n  " + Utf8(a_plan.vortexModDir)) + "\r\n" +
           "Keep the original mods enabled even if Vortex flags them as \"Redundant\".\r\n" +
           "To undo, disable or remove that mod in Vortex and deploy.\r\n" +
           "When one of those mods is updated, Faster Archives repacks its archives again on the\r\n" +
           "next start.\r\n";
}
}  // namespace

namespace
{
fs::path g_restoreTool;  // the running repack tool, set by it

std::string EscapeCmd(const std::string& a_s)
{
    std::string out;
    out.reserve(a_s.size());
    for (const char c : a_s) {
        out += c;
        if (c == '%') out += '%';
    }
    return out;
}

// Restore archives.cmd in a_toolDir and the copy of a_tool it runs. Under MO2 (a_mo2Mod) the tool finds
// the Faster Archives folder beside the mods folder from it.
void WriteRestoreScriptIn(const fs::path& a_toolDir, const fs::path& a_tool, const fs::path& a_dataDir,
    const fs::path& a_mo2Mod)
{
    std::error_code ec;
    fs::create_directories(a_toolDir, ec);
    const auto copy = a_toolDir / L"FasterArchivesTool.exe";
    if (!fs::equivalent(a_tool, copy, ec))  // never over itself when it runs from the copy
        fs::copy_file(a_tool, copy, fs::copy_options::overwrite_existing, ec);
    std::ofstream out(a_toolDir / L"Restore archives.cmd", std::ios::binary | std::ios::trunc);
    out << "@echo off\r\n"
        << "chcp 65001 >nul\r\n"
        << "rem Faster Archives: puts your original archives back. Close the game first.\r\n"
        << "rem It works without Faster Archives installed. See \"How to restore.txt\" in this folder.\r\n"
        << "\"" << EscapeCmd(Utf8(copy)) << "\" --restore \"" << EscapeCmd(Utf8(a_dataDir)) << "\" --gui";
    if (!a_mo2Mod.empty())
        out << " --mo2-mod \"" << EscapeCmd(Utf8(a_mo2Mod)) << "\"";
    out << "\r\n";
}

// Restore archives.cmd and the tool copy it runs: written when a run keeps originals,
// and refreshed with every later run, so they match the newest version.
void WriteRestoreScript(const Plan& a_plan, Mode a_mode)
{
    std::error_code ec;
    const auto script = RestoreScriptFor(a_plan.dataDir);
    if (g_restoreTool.empty() || (!KeepsRestorableOriginals(a_plan, a_mode) && !fs::exists(script, ec)))
        return;
    WriteRestoreScriptIn(a_plan.toolDir, g_restoreTool, a_plan.dataDir, a_plan.outputDir);
}
}  // namespace

void SetRestoreTool(const fs::path& a_tool) { g_restoreTool = a_tool; }
fs::path RestoreToolFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / L"FasterArchivesTool.exe"; }
fs::path RestoreScriptFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / L"Restore archives.cmd"; }

bool KeepsRestorableOriginals(const Plan& a_plan, Mode a_mode) noexcept
{
    const bool insideKept = a_plan.InsideCount() && (a_mode == Mode::kBackup || a_mode == Mode::kReplace ||
                                                        a_mode == Mode::kMo2Mod || a_mode == Mode::kMo2GameInPlace);
    return (a_mode == Mode::kBackup && !a_plan.toRepack.empty()) || insideKept || KeepsInFolder(a_mode);
}

void WriteRestoreInstructions(const Plan& a_plan, Mode a_mode, const std::string& a_restoreCommand)
{
    std::error_code ec;
    WriteRestoreScript(a_plan, a_mode);
    if (KeepsInFolder(a_mode)) {
        // Replaced where they are, the originals kept in the backup folder (the mods' only, or every one).
        const bool mo2 = IsMo2(a_mode);
        const bool game = KeepsGameOriginals(a_mode);
        fs::create_directories(a_plan.toolDir, ec);
        std::ofstream out(a_plan.toolDir / L"How to restore.txt", std::ios::binary | std::ios::trunc);
        out << "Faster Archives replaced archives where they are:\r\n";
        if (a_plan.SizesOf(true).count)
            out << "  - the game's own archives in\r\n    " << Utf8(a_plan.dataDir) << "\r\n"
                << (game ? "" : "    (no originals kept: Steam > Skyrim > Properties > Installed Files > Verify\r\n"
                                "    integrity of game files brings them back)\r\n");
        if (a_plan.SizesOf(false).count || !a_plan.toVortexMod.empty() || a_plan.InsideCount())
            out << (mo2 ? "  - your mods' archives in their mod folders\r\n" : "  - your mods' archives in Vortex's staging folder\r\n");
        out << "\r\nThe original archives" << (game ? "" : " of your mods") << " are kept in\r\n  "
            << Utf8(a_plan.backupDir) << "\r\n\r\n"
            << "To put them back, use one of:\r\n"
            << "  1. Double-click \"Restore archives.cmd\" in this folder (close the game"
            << (mo2 ? " and Mod Organizer" : "") << " first).\r\n"
            << "     It also works after Faster Archives is removed.\r\n"
            << "  2. In Data\\SKSE\\Plugins\\FasterArchives.ini set  bRestoreArchives=1\r\n"
            << "     and start the game once through SKSE" << (mo2 ? " from Mod Organizer" : "") << ".\r\n"
            << "  3. Without the game, run:\r\n     " << a_restoreCommand << "\r\n\r\n"
            << "Keep that folder until you put the originals back. A mod updated or removed since keeps\r\n"
            << "its new archive; its old original then stays in that folder.\r\n\r\n"
            << "Repacked archives use the same LZ4 format as Bethesda's own archives: the game, mod\r\n"
            << "managers, xEdit and archive tools read them with or without Faster Archives installed.\r\n";
        return;
    }
    if (a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace || a_mode == Mode::kVortexInPlace) {
        // Replaced where they are, no originals kept.
        if (a_plan.CopiesIntoOurMod(a_mode)) WriteRestoreInstructions(a_plan, Mode::kMo2Mod, a_restoreCommand);
        fs::create_directories(a_plan.toolDir, ec);
        std::ofstream out(a_plan.toolDir / L"How to restore.txt", std::ios::binary | std::ios::trunc);
        const bool mods = a_mode != Mode::kMo2GameInPlace &&
                          (a_plan.SizesOf(false).count || !a_plan.toVortexMod.empty() || a_plan.InsideCount());
        out << "Faster Archives replaced archives where they are, keeping no originals:\r\n";
        if (a_plan.SizesOf(true).count)
            out << "  - the game's own archives in\r\n    " << Utf8(a_plan.dataDir) << "\r\n";
        if (mods)
            out << (a_mode == Mode::kVortexInPlace ? "  - your mods' archives in Vortex's staging folder\r\n"
                                                   : "  - your mods' archives in their mod folders\r\n");
        out << "\r\nRepacked archives use the same LZ4 format as Bethesda's own archives: the game, mod\r\n"
            << "managers, xEdit and archive tools read them with or without Faster Archives installed.\r\n"
            << "Every file inside is identical to the original, but tools that check or patch the exact\r\n"
            << "original files (for example downgrade patchers) will not accept them.\r\n\r\n"
            << "To get original archives back:\r\n"
            << "  - Steam > Skyrim > Properties > Installed Files > Verify integrity of game files\r\n"
            << "    restores Bethesda's base game archives.\r\n"
            << "  - Reinstalling a mod in your mod manager restores that mod's archives.\r\n";
        if (a_plan.CopiesIntoOurMod(a_mode))
            out << "\r\nCopies of your mods' archives are in the Mod Organizer mod \"" << Utf8(Mo2Env::kModName)
                << "\":\r\ndisable or delete it in Mod Organizer to undo those.\r\n";
        return;
    }
    if (a_mode == Mode::kMo2Mod) {
        fs::create_directories(a_plan.outputDir, ec);
        std::ofstream out(a_plan.outputDir / kMo2Instructions, std::ios::binary | std::ios::trunc);
        out << "This mod holds copies of your archives repacked by Faster Archives for parallel\r\n"
            << "decompression. The original files in your other mods and in the game folder were not\r\n"
            << "changed.\r\n\r\n"
            << "Keep this mod enabled and LAST in the mod list (it must override the original\r\n"
            << "archives). The copies use the same LZ4 format as Bethesda's archives, so the game reads\r\n"
            << "them with or without Faster Archives installed; with it, they load faster.\r\n\r\n"
            << "To undo: disable or delete this mod in Mod Organizer.\r\n\r\n"
            << "When a mod you use is updated, Faster Archives repacks its archives again on the\r\n"
            << "next start.\r\n";
        return;
    }
    fs::create_directories(a_plan.toolDir, ec);
    const auto file = a_plan.toolDir / L"How to restore.txt";
    if (a_plan.toRepack.empty()) {
        // Only copies into the Vortex mod: what the file says about archives
        // repacked in place before stays true, so it is kept.
        std::string text;
        if (std::ifstream in{ file, std::ios::binary })
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (text.find(kVortexParagraph) != std::string::npos)
            return;
        std::ofstream out(file, std::ios::binary | std::ios::app);
        if (text.empty())
            out << "Faster Archives, for the game's archives in\r\n  " << Utf8(a_plan.dataDir) << "\r\n";
        out << VortexParagraph(a_plan);
        return;
    }
    const bool vortexMod = !a_plan.toVortexMod.empty() || !ReadManifestAt(a_plan.toolDir / kVortexManifest).empty();
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "Faster Archives repacked the game's archives in\r\n  " << Utf8(a_plan.dataDir) << "\r\n\r\n"
        << "Repacked archives use the same LZ4 format as Bethesda's own archives: the game reads\r\n"
        << "them with or without Faster Archives installed, so you can disable or uninstall the mod\r\n"
        << "without restoring anything. Faster Archives only makes them load faster.\r\n\r\n";
    const bool steam = IsSteamManaged(a_plan.dataDir);
    if (a_mode == Mode::kBackup) {
        out << "Your original archives are in\r\n  " << Utf8(a_plan.backupDir) << "\r\n\r\n"
            << "To put them back, use one of:\r\n"
            << "  1. Double-click \"Restore archives.cmd\" in this folder (close the game first). It\r\n"
            << "     also works after Faster Archives is removed.\r\n"
            << "  2. In Data\\SKSE\\Plugins\\FasterArchives.ini set  bRestoreArchives=1\r\n"
            << "     and start the game once through SKSE. The originals are put back before loading.\r\n"
            << "  3. Without the game, run:\r\n     " << a_restoreCommand << "\r\n\r\n"
            << "Copying them back into the Data folder (replacing the repacked files) also works.";
        if (a_plan.CustomBackup())
            out << " Keep that\r\nfolder until you put the originals back.\r\n";
        else
            out << " The\r\nbackup folder is inside the game folder: uninstalling the game deletes it too.\r\n";
    } else {
        out << "The original archives were replaced, not backed up. Every file inside is identical to\r\n"
            << "the original, but the archive files are not byte-identical to Bethesda's. The game, mod\r\n"
            << "managers, xEdit and archive tools work normally with them; tools that check or patch the\r\n"
            << "exact original files (for example downgrade patchers) will not accept them.\r\n"
            << "Reinstalling a mod in your mod manager restores that mod's original archives.\r\n";
        if (steam)
            out << "Steam > Skyrim > Properties > Installed Files > Verify integrity of game files\r\n"
                << "restores Bethesda's original base game archives.\r\n";
    }
    if (vortexMod)
        out << VortexParagraph(a_plan);
    if (steam)
        out << "\r\nSteam: Steam does not check game files on its own. Verify integrity of game files,\r\n"
            << "or a game update that changes an archive, downloads Steam's original of that archive\r\n"
            << "again (repacked archives count as modified). Faster Archives then offers to repack it\r\n"
            << "on the next start.\r\n";
}

namespace
{
// Every file below a_dir, in its subfolders too.
std::vector<fs::path> FilesBelow(const fs::path& a_dir)
{
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(a_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (it->is_regular_file(typeEc)) files.push_back(it->path());
    }
    return files;
}

// The empty folders below a_dir, deepest first, then a_dir itself when it is empty.
void RemoveEmptyFolders(const fs::path& a_dir)
{
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (fs::recursive_directory_iterator it(a_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (it->is_directory(typeEc)) dirs.push_back(it->path());
    }
    std::sort(dirs.rbegin(), dirs.rend());  // a folder sorts after its parent
    for (const auto& d : dirs)
        if (fs::is_empty(d, ec)) fs::remove(d, ec);
    if (fs::is_empty(a_dir, ec)) fs::remove(a_dir, ec);
}

// Replaces every a_from in a_file (ASCII letters in any case: Windows paths) by a_to. True when it changed.
bool ReplaceInFile(const fs::path& a_file, const std::string& a_from, const std::string& a_to)
{
    std::string text;
    {
        std::ifstream in(a_file, std::ios::binary);
        if (!in) return false;
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const auto lower = [](std::string a_s) {
        for (auto& c : a_s)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return a_s;
    };
    const auto hay = lower(text), needle = lower(a_from);
    std::string out;
    std::size_t at = 0;
    bool changed = false;
    for (std::size_t hit; !needle.empty() && (hit = hay.find(needle, at)) != std::string::npos; at = hit + needle.size()) {
        out.append(text, at, hit - at);
        out += a_to;
        changed = true;
    }
    if (!changed) return false;
    out.append(text, at, std::string::npos);
    const auto tmp = WithSuffix(a_file, kPartSuffix);
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        o << out;
        if (!o) return false;
    }
    return Move(tmp, a_file, true).empty();
}

std::optional<std::uintmax_t> SizeOf(const fs::path& a_file)
{
    std::error_code ec;
    const auto size = fs::file_size(a_file, ec);
    return ec ? std::nullopt : std::optional<std::uintmax_t>(size);
}
}  // namespace

std::vector<std::string> MoveToolFolder(const fs::path& a_dataDir, const fs::path& a_toolDir, const fs::path& a_overwriteDir,
    const fs::path& a_tool, const fs::path& a_mo2Mod)
{
    std::vector<std::string> notes;
    std::error_code ec;
    const auto old = (a_dataDir.parent_path() / L"Faster Archives").make_preferred();
    if (a_toolDir.empty() || FolderKey(old) == FolderKey(a_toolDir))
        return notes;
    // What Root Builder took out of the game folder: the files themselves. In the game folder there are then
    // only its copies of them, made when the program that runs now started; it deletes them when that closes.
    const auto swept = a_overwriteDir.empty() ? fs::path() : (a_overwriteDir / L"Root" / L"Faster Archives").make_preferred();
    const bool fromSwept = !swept.empty() && fs::is_directory(swept, ec);
    if (!fromSwept && !fs::is_directory(old, ec))
        return notes;
    std::size_t moved = 0;
    std::vector<fs::path> movedBackups;
    const auto bring = [&](const fs::path& a_from, bool a_swept) {
        for (const auto& file : FilesBelow(a_from)) {
            const auto rel = file.lexically_relative(a_from);
            const auto first = Lower(rel.begin()->wstring());
            if (first == kWorkDir) {
                // An unfinished new copy belongs in the game folder, where recovery looks for it.
                if (!a_swept) continue;
                const auto back = old / rel;
                if (fs::exists(back, ec)) {
                    fs::remove(file, ec);
                } else {
                    fs::create_directories(back.parent_path(), ec);
                    if (!MoveFileExW(file.c_str(), back.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH))
                        notes.push_back("could not move " + Utf8(file) + " back: " + Win32Error(GetLastError()));
                }
                continue;
            }
            const bool backup = first == L"backup";
            const auto target = (a_toolDir / rel).make_preferred();
            if (fs::exists(target, ec)) {
                const auto here = SizeOf(file), there = SizeOf(target);
                if (!a_swept && fromSwept && here && here == there)
                    fs::remove(file, ec);  // Root Builder's copy of the file just brought over
                else
                    notes.push_back("kept both " + Utf8(file) + " and " + Utf8(target));
                continue;
            }
            if (backup && !a_swept && !SameVolume(old, a_toolDir))
                continue;  // backups on the game's drive stay: their records lead to them
            fs::create_directories(target.parent_path(), ec);
            if (!MoveFileExW(file.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)) {
                notes.push_back("could not move " + Utf8(file) + ": " + Win32Error(GetLastError()));
                continue;
            }
            ++moved;
            if (backup) movedBackups.push_back(rel);
        }
    };
    if (fromSwept) bring(swept, true);
    bring(old, false);
    if (moved)
        notes.push_back(std::format("moved {} files into {} from {}{}", moved, Utf8(a_toolDir), Utf8(old),
            fromSwept ? " and from " + Utf8(swept) + " (Root Builder had moved them there)" : std::string()));

    // The paths written into the moved files follow — rewrite only backup paths
    // that actually moved so cross-volume backups still in old\Backup stay valid.
    const auto oldU8 = Utf8(old), newU8 = Utf8(fs::path(a_toolDir).make_preferred());
    if (!movedBackups.empty()) {
        for (const auto& rel : movedBackups) {
            const auto relU8 = Utf8(fs::path(rel).make_preferred());
            for (const auto* name : { kInsideList, kIntentName, L"How to restore.txt" })
                ReplaceInFile(a_toolDir / name, oldU8 + "\\" + relU8, newU8 + "\\" + relU8);
        }
        if (SameVolume(old, a_toolDir) || !fs::exists(old / L"Backup", ec)) {
            ReplaceInFile(a_toolDir / L"How to restore.txt", oldU8 + "\\Backup\r\n", newU8 + "\\Backup\r\n");
        }
    }
    ReplaceInFile(a_toolDir / L"How to restore.txt", oldU8 + "\\FasterArchivesTool.exe\"", newU8 + "\\FasterArchivesTool.exe\"");
    if (!a_mo2Mod.empty()) {
        const auto data = "--restore \"" + Utf8(a_dataDir) + "\"";
        std::string text;
        if (std::ifstream in{ a_toolDir / L"How to restore.txt", std::ios::binary })
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (text.find("--mo2-mod") == std::string::npos)
            ReplaceInFile(a_toolDir / L"How to restore.txt", data + "\r\n",
                data + " --gui --mo2-mod \"" + Utf8(a_mo2Mod) + "\"\r\n");
    }
    if (fs::exists(a_toolDir / L"Restore archives.cmd", ec) && !a_tool.empty() && fs::exists(a_tool, ec)) {
        WriteRestoreScriptIn(a_toolDir, a_tool, a_dataDir, a_mo2Mod);
        if (moved) notes.push_back("Restore archives.cmd written again for " + Utf8(a_toolDir));
    }

    if (fromSwept) {
        RemoveEmptyFolders(swept);
        if (fs::is_empty(swept.parent_path(), ec)) fs::remove(swept.parent_path(), ec);  // Overwrite\Root
    }
    RemoveEmptyFolders(old);
    return notes;
}
}  // namespace RepackJob
