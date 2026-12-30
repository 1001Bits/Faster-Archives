#include "RepackJob.h"

#include "Mo2Env.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <fstream>
#include <map>
#include <optional>
#include <set>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

#include "Game.h"
#include "Settings.h"

#include <zlib.h>

namespace RepackJob
{
namespace
{
namespace fs = std::filesystem;

constexpr const wchar_t* kPartSuffix = L".lz4-part";
constexpr const wchar_t* kNewSuffix = L".lz4-new";
constexpr const wchar_t* kIntentName = L"in-progress";
constexpr const wchar_t* kMo2Manifest = L"Faster Archives - sources.txt";
constexpr const wchar_t* kMo2Instructions = L"Faster Archives - How to restore.txt";
constexpr const wchar_t* kRunLogName = L"repack.log";
constexpr const wchar_t* kMo2RunLog = L"Faster Archives - repack.log";
constexpr const wchar_t* kMo2GameVersion = L"Faster Archives - game version.txt";
constexpr const wchar_t* kInstalledList = L"repacked.txt";
// MO2: mod archives repacked in place in their mod folders (name, size, table hash, real path).
constexpr const wchar_t* kModsInstalledList = L"mods-repacked.txt";
// MO2: new copies of the game's own archives are staged here, outside the virtual Data folder.
constexpr const wchar_t* kWorkDir = L"work";
// MO2: names the copy being staged beside a mod's archive, so Recover() can remove it.
constexpr const wchar_t* kStagingName = L"staging";
constexpr const wchar_t* kVortexManifest = L"vortex-sources.txt";  // in the tool folder, for the Vortex mod
constexpr const wchar_t* kNotRepackedList = L"not-repacked.txt";
// Originals kept in a backup folder the player chose, or by the modes that keep every original in one.
constexpr const wchar_t* kKeptList = L"backups.txt";
// kZipCopies: what each zip holds (name, size, table hash of the archive copied, the zip).
constexpr const wchar_t* kZipManifest = L"zip-sources.txt";
constexpr const wchar_t* kZipName = L"Faster Archives - Repacked";
// Amethyst Mod Manager drops this in the Data folder while it deploys into it.
constexpr const wchar_t* kAmethystMarker = L".mm_deployed";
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

// A rename on one volume. Never copies: a cross-volume move fails instead of
// silently copying gigabytes.
std::string Move(const fs::path& a_from, const fs::path& a_to, bool a_replace)
{
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (a_replace ? MOVEFILE_REPLACE_EXISTING : 0u);
    if (MoveFileExW(a_from.c_str(), a_to.c_str(), flags))
        return {};
    return Win32Error(GetLastError());
}

bool EndsWithI(const std::wstring& a_s, const std::wstring& a_suffix)
{
    if (a_s.size() < a_suffix.size()) return false;
    return std::equal(a_suffix.rbegin(), a_suffix.rend(), a_s.rbegin(),
        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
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

std::vector<fs::path> ArchiveFilesIn(const fs::path& a_dir)
{
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(a_dir, ec)) {
        std::error_code typeEc;
        const auto name = e.path().filename().wstring();
        if (e.is_regular_file(typeEc) && (EndsWithI(name, L".ba2") || EndsWithI(name, L".csg")))
            out.push_back(e.path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

fs::path WithSuffix(const fs::path& a_p, const wchar_t* a_suffix)
{
    return fs::path(a_p.wstring() + a_suffix);
}

// Writes a_from's bytes and times over a_to, keeping a_to's file: its hard
// links see the new bytes. a_started: a_to was opened for writing, so a
// failure may have left it half-written.
// a_keepTimes: a_to keeps its own times (a file Vortex links: it sees no change).
std::string Overwrite(const fs::path& a_from, const fs::path& a_to, bool& a_started, bool a_keepTimes = false)
{
    a_started = false;
    WIN32_FILE_ATTRIBUTE_DATA kept{};  // read before writing: the write moves the last-write time
    if (a_keepTimes && !GetFileAttributesExW(a_to.c_str(), GetFileExInfoStandard, &kept))
        return Win32Error(GetLastError());
    const HANDLE in = CreateFileW(a_from.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE)
        return Win32Error(GetLastError());
    const HANDLE out = CreateFileW(a_to.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        const auto err = Win32Error(GetLastError());
        CloseHandle(in);
        return err;
    }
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
    FILETIME created = kept.ftCreationTime, accessed = kept.ftLastAccessTime, written = kept.ftLastWriteTime;
    if (err.empty() && (!SetEndOfFile(out) || (!a_keepTimes && !GetFileTime(in, &created, &accessed, &written)) ||
                           !SetFileTime(out, &created, &accessed, &written) || !FlushFileBuffers(out)))
        err = Win32Error(GetLastError());
    CloseHandle(out);
    CloseHandle(in);
    return err;
}

// Finishes copies that were being written into a deployed file of our Vortex
// mod when the tool stopped: X.ba2.lz4-new holds the complete, verified copy.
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

fs::path (*g_realPath)(const fs::path&) = Mo2Env::RealPath;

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
    if (a_free >= a_bytes + kReserveBytes) return {};
    return "the disk is almost full (" + GbText(a_free) + " free, needs " + GbText(a_bytes + kReserveBytes) + ")";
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

// The marker of a swap in progress: an archive name in Data, or
// "kept\t<file>\t<backup>" while an original is renamed into the backup folder
// and the new copy (<file>.lz4-new) onto its place. Recover() finishes or
// rolls back from it.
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

void WriteIntent(const fs::path& a_toolDir, const fs::path& a_archive) { WriteIntentText(a_toolDir, Utf8(a_archive.filename())); }

void ClearIntent(const fs::path& a_toolDir)
{
    std::error_code ec;
    fs::remove(a_toolDir / kIntentName, ec);
}

fs::path FromUtf8(const std::string& a_s);

// MO2 in place: the archive a new copy is being staged beside in its mod
// folder (X.ba2.lz4-part, then X.ba2.lz4-new), so an interrupted run's
// leftovers are found again.
// a_overwrite: the complete copy (X.ba2.lz4-new) is being written into a_overwrite,
// a hard-linked file that keeps its identity: an interrupted write is finished,
// and the file gets back the times it had before (recorded here), as an
// uninterrupted write keeps them.
void WriteStaging(const fs::path& a_toolDir, const fs::path& a_target, const fs::path& a_overwrite = {})
{
    std::error_code ec;
    fs::create_directories(a_toolDir, ec);
    {
        std::ofstream out(a_toolDir / kStagingName, std::ios::binary | std::ios::trunc);
        out << Utf8(a_target);
        if (!a_overwrite.empty()) {
            out << '\n' << Utf8(a_overwrite);
            WIN32_FILE_ATTRIBUTE_DATA a{};
            const auto u64 = [](const FILETIME& a_t) {
                return (static_cast<unsigned long long>(a_t.dwHighDateTime) << 32) | a_t.dwLowDateTime;
            };
            if (GetFileAttributesExW(a_overwrite.c_str(), GetFileExInfoStandard, &a))
                out << '\n' << u64(a.ftCreationTime) << ' ' << u64(a.ftLastAccessTime) << ' ' << u64(a.ftLastWriteTime);
        }
    }
    if (!a_overwrite.empty()) {  // must be on disk before the original's bytes change
        HANDLE h = CreateFileW((a_toolDir / kStagingName).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(h);
            CloseHandle(h);
        }
    }
}

// Removes the marker; with a_discard also the staged files it names.
std::vector<std::string> ClearStaging(const fs::path& a_toolDir, bool a_discard)
{
    std::vector<std::string> notes;
    std::error_code ec;
    const auto marker = a_toolDir / kStagingName;
    if (a_discard) {
        std::ifstream in(marker, std::ios::binary);
        if (in) {
            std::string target, overwrite, times;
            std::getline(in, target);
            std::getline(in, overwrite);
            std::getline(in, times);
            in.close();
            const auto path = FromUtf8(target);
            const auto next = WithSuffix(path, kNewSuffix);
            if (!overwrite.empty() && !path.empty() && fs::exists(next, ec)) {
                // The complete copy was being written into a linked file: finish it.
                bool started = false;
                const auto err = Overwrite(next, FromUtf8(overwrite), started, true);
                unsigned long long c = 0, a = 0, w = 0;
                if (err.empty() && std::sscanf(times.c_str(), "%llu %llu %llu", &c, &a, &w) == 3) {
                    const auto ft = [](unsigned long long a_v) {
                        return FILETIME{ static_cast<DWORD>(a_v), static_cast<DWORD>(a_v >> 32) };
                    };
                    const FILETIME created = ft(c), accessed = ft(a), written = ft(w);
                    const HANDLE h = CreateFileW(FromUtf8(overwrite).c_str(), FILE_WRITE_ATTRIBUTES,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                    if (h != INVALID_HANDLE_VALUE) {
                        SetFileTime(h, &created, &accessed, &written);  // the times it had before the write
                        CloseHandle(h);
                    }
                }
                if (err.empty()) fs::remove(next, ec);
                notes.push_back((err.empty() ? "finished writing " : "could not finish writing ") +
                                Utf8(FromUtf8(overwrite).filename()) + (err.empty() ? "" : ": " + err));
            }
            for (const auto* suffix : { kPartSuffix, kNewSuffix })
                if (!path.empty() && fs::remove(WithSuffix(path, suffix), ec))
                    notes.push_back("discarded unfinished " + Utf8(WithSuffix(path, suffix).filename()));
        }
    }
    fs::remove(marker, ec);
    return notes;
}

// An original renamed into the backup folder while its new copy (<file>.lz4-new)
// takes its place ("kept" intent): finished when the new copy is there, else the
// original goes back. Before staged copies are discarded: one of them is that copy.
std::vector<std::string> FinishKeptSwap(const fs::path& a_toolDir)
{
    std::vector<std::string> notes;
    std::error_code ec;
    std::ifstream intent(a_toolDir / kIntentName, std::ios::binary);
    if (!intent)
        return notes;
    const std::string text((std::istreambuf_iterator<char>(intent)), std::istreambuf_iterator<char>());
    intent.close();
    const auto tab1 = text.find('\t');
    const auto tab2 = tab1 == std::string::npos ? std::string::npos : text.find('\t', tab1 + 1);
    if (tab2 == std::string::npos || text.substr(0, tab1) != "kept")
        return notes;
    const fs::path file = FromUtf8(text.substr(tab1 + 1, tab2 - tab1 - 1));
    const fs::path backup = FromUtf8(text.substr(tab2 + 1));
    const auto shown = Utf8(file.filename());
    const auto next = WithSuffix(file, kNewSuffix);
    if (!file.empty() && !fs::exists(file, ec)) {
        if (fs::exists(next, ec)) {
            const auto err = Move(next, file, false);
            notes.push_back(err.empty() ? "finished installing repacked " + shown
                                        : "could not finish installing " + shown + ": " + err);
        } else if (!backup.empty() && fs::exists(backup, ec)) {
            const auto err = Move(backup, file, false);
            notes.push_back(err.empty() ? "put back original " + shown : "could not put back original " + shown + ": " + err);
        }
    }
    ClearIntent(a_toolDir);
    return notes;
}

void RemoveWorkDir(const fs::path& a_dataDir);

// MO2 in place: a copy staged outside Data is renamed onto its original in one
// step, so an unfinished one is simply discarded; the original is intact.
std::vector<std::string> DiscardStaged(const fs::path& a_toolDir, const fs::path& a_dataDir)
{
    std::vector<std::string> notes = FinishKeptSwap(a_toolDir);
    std::error_code ec;
    const auto work = WorkDirFor(a_dataDir);
    for (const auto* suffix : { kPartSuffix, kNewSuffix })
        for (const auto& staged : FilesEndingWith(work, suffix)) {
            fs::remove(staged, ec);
            notes.push_back("discarded unfinished " + Utf8(staged.filename()));
        }
    RemoveWorkDir(a_dataDir);
    for (auto& note : ClearStaging(a_toolDir, true)) notes.push_back(std::move(note));
    return notes;
}

// ── MO2 / Vortex sources manifest: name \t size \t table hash \t real source path ──
// ── Installed in place (repacked.txt): name \t size \t table hash \t backup size \t backup hash ──
struct Source
{
    Ba2::Fingerprint id;
    fs::path real;            // sources manifests; not-repacked.txt: the reason
    Ba2::Fingerprint backup;  // repacked.txt: the original this install moved to Backup (size 0: none)
};

enum class ListKind
{
    kSources,
    kInstalled,
    kNotRepacked,  // like kSources, with the reason in Source::real
};
using Manifest = std::map<std::wstring, Source>;  // keyed by lower-case file name

std::wstring Lower(std::wstring a_s)
{
    for (auto& c : a_s) c = static_cast<wchar_t>(std::towlower(c));
    return a_s;
}

bool Identify(const fs::path& a_p, Source& a_out)
{
    const auto id = Ba2::Identify(a_p);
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

// Tab-separated lines; in a sources manifest the last field (a path) takes the
// rest of the line, in not-repacked.txt the reason does.
Manifest ReadList(const fs::path& a_file, ListKind a_kind)
{
    const std::size_t fields = a_kind == ListKind::kInstalled ? 5 : 4;
    Manifest m;
    std::ifstream in(a_file, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f;
        std::size_t at = 0;
        for (std::size_t tab; f.size() + 1 < fields && (tab = line.find('\t', at)) != std::string::npos; at = tab + 1)
            f.push_back(line.substr(at, tab - at));
        f.push_back(line.substr(at));
        if (f.size() != fields) continue;
        Source src;
        try {
            src.id.size = std::stoull(f[1]);
            src.id.tableHash = std::stoull(f[2], nullptr, 16);
            if (a_kind == ListKind::kInstalled) {
                src.backup.size = std::stoull(f[3]);
                src.backup.tableHash = std::stoull(f[4], nullptr, 16);
            }
        } catch (...) {
            continue;
        }
        if (a_kind != ListKind::kInstalled) src.real = FromUtf8(f[3]);
        m[Lower(FromUtf8(f[0]).wstring())] = src;
    }
    return m;
}

void WriteList(const fs::path& a_file, const Manifest& a_m, const std::map<std::wstring, fs::path>& a_names, ListKind a_kind)
{
    std::error_code ec;
    fs::create_directories(a_file.parent_path(), ec);
    const auto tmp = WithSuffix(a_file, kPartSuffix);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        for (const auto& [key, src] : a_m) {
            const auto it = a_names.find(key);
            const fs::path name = it != a_names.end() ? it->second : fs::path(key);
            char hash[17];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(src.id.tableHash));
            out << Utf8(name) << '\t' << src.id.size << '\t' << hash;
            if (a_kind != ListKind::kInstalled) {
                out << '\t' << Utf8(src.real);
            } else {
                std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(src.backup.tableHash));
                out << '\t' << src.backup.size << '\t' << hash;
            }
            out << "\r\n";
        }
    }
    (void)MoveFileExW(tmp.c_str(), a_file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

// The sources manifest of a mod folder: inside it for MO2; beside the game for
// Vortex, which would deploy it into Data like every other file of the mod.
Manifest ReadManifestAt(const fs::path& a_file) { return ReadList(a_file, ListKind::kSources); }

void WriteManifestAt(const fs::path& a_file, const Manifest& a_m, const std::map<std::wstring, fs::path>& a_names)
{
    WriteList(a_file, a_m, a_names, ListKind::kSources);
}

Manifest ReadManifest(const fs::path& a_dir) { return ReadManifestAt(a_dir / kMo2Manifest); }

Manifest ReadInstalled(const fs::path& a_toolDir) { return ReadList(a_toolDir / kInstalledList, ListKind::kInstalled); }

void WriteInstalled(const fs::path& a_toolDir, const Manifest& a_m, const std::map<std::wstring, fs::path>& a_names)
{
    std::error_code ec;
    if (a_m.empty())
        fs::remove(a_toolDir / kInstalledList, ec);
    else
        WriteList(a_toolDir / kInstalledList, a_m, a_names, ListKind::kInstalled);
}

// ── Originals kept in a backup folder (backups.txt): size \t table hash of the
// repacked archive \t its real path \t where its original is kept ──
struct KeptRecord
{
    Ba2::Fingerprint id;  // of the repacked archive that replaced the original
    fs::path real;
    fs::path backup;
};
using KeptList = std::map<std::wstring, KeptRecord>;  // keyed by the lower-case real path

std::wstring PathKey(const fs::path& a_p) { return Lower(a_p.lexically_normal().wstring()); }

KeptList ReadKept(const fs::path& a_toolDir)
{
    KeptList list;
    std::ifstream in(a_toolDir / kKeptList, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f;
        std::size_t at = 0;
        for (std::size_t tab; f.size() < 3 && (tab = line.find('\t', at)) != std::string::npos; at = tab + 1)
            f.push_back(line.substr(at, tab - at));
        f.push_back(line.substr(at));
        if (f.size() != 4) continue;
        KeptRecord r;
        try {
            r.id.size = std::stoull(f[0]);
            r.id.tableHash = std::stoull(f[1], nullptr, 16);
        } catch (...) {
            continue;
        }
        r.real = FromUtf8(f[2]);
        r.backup = FromUtf8(f[3]);
        if (!r.real.empty() && !r.backup.empty()) list[PathKey(r.real)] = r;
    }
    return list;
}

void WriteKept(const fs::path& a_toolDir, const KeptList& a_list)
{
    std::error_code ec;
    const auto file = a_toolDir / kKeptList;
    if (a_list.empty()) {
        fs::remove(file, ec);
        return;
    }
    fs::create_directories(a_toolDir, ec);
    const auto tmp = WithSuffix(file, kPartSuffix);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        for (const auto& [key, r] : a_list) {
            char hash[17];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(r.id.tableHash));
            out << r.id.size << '\t' << hash << '\t' << Utf8(r.real) << '\t' << Utf8(r.backup) << "\r\n";
        }
    }
    (void)MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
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

// The work folder once empty, and under Mod Organizer its <root>\Faster Archives too: nothing of ours
// stays in the game folder for Root Builder to take.
void RemoveWorkDir(const fs::path& a_dataDir)
{
    std::error_code ec;
    const auto work = WorkDirFor(a_dataDir);
    if (fs::is_empty(work, ec)) fs::remove(work, ec);
    const auto parent = work.parent_path();
    if (FolderKey(parent) != FolderKey(ToolDirFor(a_dataDir)) && fs::is_empty(parent, ec)) fs::remove(parent, ec);
}

// A file in the game's own Data folder (not one a mod holds).
bool InGameData(const fs::path& a_file, const fs::path& a_dataDir)
{
    return FolderKey(a_file.parent_path()) == FolderKey(a_dataDir);
}

// Where a_mode keeps the original of an archive replaced at a_target: the game's own as backupDir\X.ba2,
// a mod's as backupDir\<its mod folder>\X.ba2 (two mods can hold archives of the same name).
fs::path KeptPathOf(const fs::path& a_backupDir, const fs::path& a_target, bool a_fromMod)
{
    return a_fromMod ? a_backupDir / a_target.parent_path().filename() / a_target.filename()
                     : a_backupDir / a_target.filename();
}

// ── Not repacked (not-repacked.txt): name \t size \t table hash \t reason ──
// Archives the player declined, or that cannot be repacked. BuildPlan leaves
// them out until they change, so neither brings the offer back, and with it
// a closed game, on every start.
struct NotRepacked
{
    fs::path name;
    Ba2::Fingerprint id;
    std::string reason;
};

void Remember(const fs::path& a_toolDir, const std::vector<NotRepacked>& a_items)
{
    if (a_items.empty())
        return;
    auto list = ReadList(a_toolDir / kNotRepackedList, ListKind::kNotRepacked);
    std::map<std::wstring, fs::path> names;  // earlier entries keep their lower-case key as the name
    for (const auto& i : a_items) {
        const auto key = Lower(i.name.filename().wstring());
        Source s;
        s.id = i.id;
        s.real = FromUtf8(i.reason);
        list[key] = s;
        names[key] = i.name.filename();
    }
    WriteList(a_toolDir / kNotRepackedList, list, names, ListKind::kNotRepacked);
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
    for (const auto& p : ArchiveFilesIn(a_dir)) names[Lower(p.filename().wstring())] = p.filename();
    return names;
}
}  // namespace

fs::path ToolDirFor(const fs::path& a_dataDir) { return Settings::ToolFolderFor(a_dataDir); }
fs::path WorkDirFor(const fs::path& a_dataDir) { return a_dataDir.parent_path() / L"Faster Archives" / kWorkDir; }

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
    fs::create_directories(a_dir, ec);
    const auto probe = a_dir / L"Faster Archives write test.tmp";
    {
        std::ofstream out(probe, std::ios::binary | std::ios::trunc);
        if (!out || !(out << "test"))
            return L"Faster Archives cannot write there";
    }
    fs::remove(probe, ec);
    return {};
}

std::size_t KeptInBackupFolder(const fs::path& a_dataDir) { return ReadKept(ToolDirFor(a_dataDir)).size(); }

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
// The string value of a_key at or after a_from, before a_limit; a_from ends
// past it. Empty when the key is not there.
std::string JsonValue(const std::string& a_text, const char* a_key, std::size_t& a_from, std::size_t a_limit)
{
    const std::string key = std::string("\"") + a_key + "\"";
    auto at = a_text.find(key, a_from);
    if (at == std::string::npos || at >= a_limit) return {};
    at += key.size();
    while (at < a_text.size() && (a_text[at] == ' ' || a_text[at] == '\t' || a_text[at] == '\r' || a_text[at] == '\n' ||
                                     a_text[at] == ':'))
        ++at;
    if (at >= a_text.size() || a_text[at] != '"') return {};
    ++at;
    auto value = JsonString(a_text, at);
    a_from = at;
    return value;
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
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::size_t at = 0;
        if (const auto staging = JsonValue(text, "stagingPath", at, text.size()); !staging.empty() && d.staging.empty())
            d.staging = FromUtf8(staging).make_preferred();
        at = 0;
        if (const auto method = JsonValue(text, "deploymentMethod", at, text.size()); !method.empty() && d.method.empty())
            d.method = FromUtf8(method).wstring();
        for (at = 0;;) {
            auto rel = JsonValue(text, "relPath", at, text.size());
            if (rel.empty()) break;
            auto key = Lower(FromUtf8(rel).wstring());
            std::replace(key.begin(), key.end(), L'/', L'\\');
            auto from = at;
            const auto end = text.find('}', at);  // the source of this file, not the next one's
            d.sources[key] = FromUtf8(JsonValue(text, "source", from, end == std::string::npos ? text.size() : end)).wstring();
            if (!d.sources[key].empty()) d.deployedMods.insert(Lower(d.sources[key]));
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

std::string GameVersionAt(const fs::path& a_dataDir)
{
    std::error_code ec;
    for (const auto* exe : { L"Fallout4.exe", L"Fallout4VR.exe" }) {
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

fs::path RunLogFor(const fs::path& a_dataDir, const fs::path& a_mo2Mod)
{
    return a_mo2Mod.empty() ? ToolDirFor(a_dataDir) / kRunLogName : a_mo2Mod / kMo2RunLog;
}

void AppendRunLog(const fs::path& a_log, const std::string& a_text) { RunLog(a_log).Line(a_text); }

std::size_t RepackedInPlace(const fs::path& a_dataDir) { return ReadInstalled(ToolDirFor(a_dataDir)).size(); }

std::wstring ToolMutexName(const fs::path& a_dataDir)
{
    std::error_code ec;
    auto canonical = fs::weakly_canonical(a_dataDir, ec);
    if (ec) canonical = a_dataDir;
    std::uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a of the lower-case path
    for (const wchar_t c : Lower(canonical.make_preferred().wstring())) {
        h ^= static_cast<std::uint16_t>(c);
        h *= 0x100000001b3ull;
    }
    wchar_t name[64];
    std::swprintf(name, std::size(name), L"Local\\FasterArchives-%016llx", static_cast<unsigned long long>(h));
    return name;
}

bool ToolRunning(const fs::path& a_dataDir)
{
    const HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, ToolMutexName(a_dataDir).c_str());
    if (!h) return false;
    CloseHandle(h);
    return true;
}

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

PartSizes SizesOf(const Plan& a_plan, bool a_fromMod) noexcept
{
    PartSizes s;
    for (const auto& c : a_plan.toRepack) {
        if (c.fromMod != a_fromMod) continue;
        const auto est = c.info.EstimatedLz4Size();
        ++s.count;
        s.source += c.info.fileSize;
        s.estimate += est;
        s.largest = (std::max)(s.largest, est);
    }
    return s;
}

PartSizes VortexSizesOf(const Plan& a_plan) noexcept
{
    PartSizes s;
    for (const auto& c : a_plan.toVortexMod) {
        const auto est = c.info.EstimatedLz4Size();
        ++s.count;
        s.source += c.info.fileSize;
        s.estimate += est;
        s.largest = (std::max)(s.largest, est);
    }
    return s;
}

namespace
{
// The Vortex mods' archives: copies in our Vortex mod, or (kVortexInPlace)
// their growth in place plus the largest new copy before its write.
std::uint64_t VortexPart(const Plan& a_plan, Mode a_mode) noexcept
{
    if (a_mode == Mode::kVortexCopies)  // the game's own archives become copies there too
        return a_plan.vortexEstimatedBytes + a_plan.estimatedBytes;
    return a_mode == Mode::kVortexInPlace ? VortexSizesOf(a_plan).InPlaceNeed() : a_plan.vortexEstimatedBytes;
}

// MO2 modes: what is written on the mods folder's drive and on the game's
// Data drive (one copy per archive in our mod; the in-place growth plus the
// largest new copy before its swap where archives are replaced).
struct Mo2Need
{
    std::uint64_t mods{ 0 };
    std::uint64_t game{ 0 };
};

Mo2Need Mo2NeedOf(const Plan& a_plan, Mode a_mode) noexcept
{
    const auto game = SizesOf(a_plan, false);
    const auto mods = SizesOf(a_plan, true);
    Mo2Need n;
    if (a_mode == Mode::kMo2Mod) {
        n.mods = game.estimate + mods.estimate;
        return n;
    }
    n.game = game.InPlaceNeed();
    n.mods = a_mode == Mode::kMo2GameInPlace ? mods.estimate : mods.InPlaceNeed();
    return n;
}
}  // namespace

namespace
{
// a_mode keeps originals in the backup folder by drive (FolderNeeds applies).
bool ByFolder(const Plan& a_p, Mode a_mode)
{
    return KeepsInFolder(a_mode) || (a_mode == Mode::kBackup && !a_p.toRepack.empty() && a_p.CustomBackup()) ||
           a_mode == Mode::kZipCopies;
}

// Each archive a_mode replaces in place while keeping its original in the backup folder, with the folder it
// is replaced in (the game's own: the Data folder, where or beside which its new copy is made too).
template <class F>
void ForEachKept(const Plan& a_p, Mode a_mode, F&& a_f)
{
    if (a_mode != Mode::kBackup && !KeepsInFolder(a_mode)) return;
    for (const auto& c : a_p.toRepack) {
        const bool modFile = c.fromMod && !c.realSource.empty();
        if (a_mode == Mode::kBackup || a_mode == Mode::kVortexInPlaceBackup) {
            a_f(c, a_p.dataDir);
        } else if (c.refresh) {
            // a refresh of our copy stays a copy in our mod
        } else if (a_mode == Mode::kMo2InPlaceBackup || (a_mode == Mode::kMo2ModsBackup && modFile)) {
            a_f(c, modFile ? c.realSource.parent_path() : a_p.dataDir);
        }
    }
    if (a_mode != Mode::kVortexInPlaceBackup && a_mode != Mode::kVortexModsBackup) return;
    for (const auto& c : a_p.toVortexMod)
        if (!c.refresh) a_f(c, c.realSource.parent_path());
}
}  // namespace

// The Vortex mod's copies come on top in every mode: its originals stay.
std::uint64_t Plan::NeededBytes(Mode a_mode) const
{
    if (ByFolder(*this, a_mode)) {  // the drive freeBytes is for (MO2: the mods folder's)
        const auto need = FolderNeeds(a_mode);
        const auto it = need.find(VolumeOf(outputDir.empty() ? dataDir : outputDir));
        return it == need.end() ? 0 : it->second;
    }
    if (IsMo2(a_mode)) {
        if (toRepack.empty())
            return 0;
        const auto n = Mo2NeedOf(*this, a_mode);
        const auto here = n.mods + (gameOtherDrive ? 0 : n.game);
        return here ? here + kReserveBytes : 0;
    }
    const std::uint64_t vortex = vortexOtherDrive ? 0 : VortexPart(*this, a_mode);
    if (a_mode == Mode::kVortexCopies)  // nothing is written in Data: only the copies, on the staging drive
        return vortex ? vortex + kReserveBytes : 0;
    if (toRepack.empty() && !vortex)
        return 0;
    if (a_mode == Mode::kBackup)
        return estimatedBytes + vortex + kReserveBytes;  // originals are moved on the same volume, not copied
    const std::uint64_t growth = estimatedBytes > sourceBytes ? estimatedBytes - sourceBytes : 0;
    return growth + largestEstimate + vortex + kReserveBytes;  // one archive's new copy exists before its swap
}

std::uint64_t Plan::VortexNeededBytes(Mode a_mode) const
{
    if (ByFolder(*this, a_mode)) {
        const auto need = FolderNeeds(a_mode);
        const auto it = need.find(VolumeOf(vortexModDir));
        return it == need.end() ? 0 : it->second;
    }
    return VortexPart(*this, a_mode) + kReserveBytes;
}

std::uint64_t Plan::GameNeededBytes(Mode a_mode) const
{
    if (!IsMo2(a_mode) || !gameOtherDrive)
        return 0;
    if (ByFolder(*this, a_mode)) {
        const auto need = FolderNeeds(a_mode);
        const auto it = need.find(VolumeOf(dataDir));
        return it == need.end() ? 0 : it->second;
    }
    const auto n = Mo2NeedOf(*this, a_mode).game;
    return n ? n + kReserveBytes : 0;
}

bool Plan::Fits(Mode a_mode) const
{
    if (ByFolder(*this, a_mode))
        return FolderShortages(a_mode).empty();
    return freeBytes >= NeededBytes(a_mode) && gameFreeBytes >= GameNeededBytes(a_mode) &&
           (!vortexOtherDrive || (toVortexMod.empty() && a_mode != Mode::kVortexCopies) ||
               vortexFreeBytes >= VortexNeededBytes(a_mode));
}

std::uint64_t Plan::NeededWithRestorePoint(Mode) const noexcept
{
    return estimatedBytes + (vortexOtherDrive ? 0 : vortexEstimatedBytes) + kReserveBytes;
}

std::int64_t Plan::FinalGrowth(Mode a_mode) const noexcept
{
    const auto growth = [](const PartSizes& a_p) {
        return static_cast<std::int64_t>(a_p.estimate) - static_cast<std::int64_t>(a_p.source);
    };
    if (a_mode == Mode::kMo2GameInPlace)
        return growth(SizesOf(*this, false)) + static_cast<std::int64_t>(SizesOf(*this, true).estimate);
    const auto kept = static_cast<std::int64_t>(BackupBytes(a_mode));
    if (VortexInPlace(a_mode))
        return static_cast<std::int64_t>(estimatedBytes) - static_cast<std::int64_t>(sourceBytes) +
               growth(VortexSizesOf(*this)) + kept;
    if (a_mode == Mode::kMo2InPlaceBackup || a_mode == Mode::kMo2ModsBackup)
        return static_cast<std::int64_t>(estimatedBytes) - static_cast<std::int64_t>(sourceBytes) + kept;
    const auto vortex = static_cast<std::int64_t>(vortexEstimatedBytes);
    if (a_mode == Mode::kBackup || a_mode == Mode::kMo2Mod || a_mode == Mode::kVortexCopies || a_mode == Mode::kZipCopies)
        return static_cast<std::int64_t>(estimatedBytes) + vortex;
    return static_cast<std::int64_t>(estimatedBytes) - static_cast<std::int64_t>(sourceBytes) + vortex;
}

std::uint64_t Plan::BackupBytes(Mode a_mode) const noexcept
{
    if (a_mode == Mode::kBackup && toRepack.empty()) return 0;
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
    if (a_mode == Mode::kZipCopies) {  // the zip, and one archive's copy beside it until it goes in
        need[VolumeOf(zipDir.empty() ? toolDir : zipDir)] = estimatedBytes + largestEstimate + kReserveBytes;
        return need;
    }
    std::map<std::wstring, std::uint64_t> largest;
    std::map<std::wstring, std::wstring> volumes;  // folder -> its volume, looked up once
    const auto volumeOf = [&](const fs::path& a_dir) -> std::wstring {
        auto it = volumes.find(a_dir.wstring());
        if (it == volumes.end()) it = volumes.emplace(a_dir.wstring(), VolumeOf(a_dir)).first;
        return it->second;
    };
    const auto backupVolume = VolumeOf(backupDir);
    ForEachKept(*this, a_mode, [&](const Candidate& a_c, const fs::path& a_dir) {
        const auto volume = volumeOf(a_dir);
        const auto est = a_c.info.EstimatedLz4Size();
        need[volume] += est > a_c.info.fileSize ? est - a_c.info.fileSize : 0;  // the growth
        largest[volume] = (std::max)(largest[volume], est);  // one new copy before its swap
        need[backupVolume] += a_c.info.fileSize;              // the original, renamed or copied into the folder
    });
    // The game's own archives replaced without keeping them (kMo2ModsBackup, kVortexModsBackup): their growth.
    if (a_mode == Mode::kMo2ModsBackup || a_mode == Mode::kVortexModsBackup)
        for (const auto& c : toRepack) {
            if (c.refresh || (a_mode == Mode::kMo2ModsBackup && c.fromMod && !c.realSource.empty())) continue;
            const auto volume = volumeOf(dataDir);
            const auto est = c.info.EstimatedLz4Size();
            need[volume] += est > c.info.fileSize ? est - c.info.fileSize : 0;
            largest[volume] = (std::max)(largest[volume], est);
        }
    const auto vortexDir = vortexModDir.empty() ? dataDir : vortexModDir;
    if (a_mode == Mode::kBackup) {
        if (vortexEstimatedBytes) need[volumeOf(vortexDir)] += vortexEstimatedBytes;  // copies into the Vortex mod
    } else if (a_mode == Mode::kVortexInPlaceBackup || a_mode == Mode::kVortexModsBackup) {
        for (const auto& c : toVortexMod)
            if (c.refresh) need[volumeOf(vortexDir)] += c.info.EstimatedLz4Size();  // our deployed copy, renewed
    } else {
        for (const auto& c : toRepack)
            if (c.refresh) need[volumeOf(outputDir)] += c.info.EstimatedLz4Size();  // our copy in our mod, renewed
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
// The files named a_name in Vortex's staging folder, our own mod's aside.
std::vector<fs::path> StagedFilesNamed(const fs::path& a_staging, const fs::path& a_name)
{
    std::vector<fs::path> found;
    std::error_code ec;
    for (const auto& mod : fs::directory_iterator(a_staging, ec)) {
        std::error_code fileEc;
        if (!mod.is_directory(fileEc) || Lower(mod.path().filename().wstring()) == Lower(Mo2Env::kModName)) continue;
        if (fs::exists(mod.path() / a_name, fileEc)) found.push_back(mod.path() / a_name);
    }
    return found;
}

fs::path VortexSourceOf(const fs::path& a_staging, const fs::path& a_name, const Source& a_recorded)
{
    std::error_code ec;
    if (fs::exists(a_recorded.real, ec)) return a_recorded.real;
    std::vector<fs::path> found;
    for (const auto& file : StagedFilesNamed(a_staging, a_name)) {
        Source s;
        if (!Identify(file, s)) continue;
        if (s.id == a_recorded.id) return {};  // the same file, moved
        found.push_back(file);
    }
    return found.size() == 1 ? found.front() : fs::path{};
}

// Whether the deployment proves a staged mod is off: none of its files is deployed,
// and at least one is deployed by nobody, so no other mod won it. A mod holding only
// the archive our copy overrides, or only files other mods win, cannot be told from an
// enabled one, and counts as on: Vortex's list of enabled mods is in a database that is
// locked while it runs.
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
        // Never deployed: Vortex's own markers, a mod's installer.
        if (rel.rfind(L"__", 0) == 0 || rel.rfind(L"fomod\\", 0) == 0) continue;
        if (!a_deployment.sources.count(rel)) return true;
    }
    return false;
}
}  // namespace

namespace
{
// MO2: the original a recorded source stands for. Faster Archives 1.0.0 to
// 1.0.3 recorded the Data path for mod archives under current USVFS, which
// hides where a mod's file lives; through the virtual Data folder that path
// opens our own copy, so an updated mod went unnoticed. A file can also leave
// its recorded path: moved out of Overwrite with Create Mod, or its mod folder
// renamed. And a disabled mod's file no longer stands for what the game should
// read. Such a record is resolved by name among the other enabled mods
// (Mo2Env::ActiveFilesNamed): the file with the recorded fingerprint (unchanged),
// or else the only one, or the winner by the mod list (updated). A base game
// archive has none and stays as recorded (a hidden original).
fs::path OriginalOf(const fs::path& a_recorded, const fs::path& a_name, const Ba2::Fingerprint& a_id,
    const fs::path& a_outputDir, const fs::path& a_dataDir)
{
    std::error_code ec;
    if (a_recorded.empty() || (!fs::equivalent(a_recorded.parent_path(), a_dataDir, ec) && fs::exists(a_recorded, ec) &&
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

Plan Plan::WithoutModArchives() const
{
    Plan p = *this;
    p.toRepack.clear();
    p.sourceBytes = p.estimatedBytes = p.largestEstimate = 0;
    for (const auto& c : toRepack) {
        if (c.fromMod) {
            p.modsLeftOut.push_back(Utf8(c.path.filename()));
            continue;
        }
        const auto est = c.info.EstimatedLz4Size();
        p.sourceBytes += c.info.fileSize;
        p.estimatedBytes += est;
        p.largestEstimate = (std::max)(p.largestEstimate, est);
        p.toRepack.push_back(c);
    }
    p.toVortexMod.clear();
    p.vortexSourceBytes = p.vortexEstimatedBytes = 0;
    for (const auto& c : toVortexMod) {
        if (!InGameData(c.realSource, dataDir)) {
            p.modsLeftOut.push_back(Utf8(c.path.filename()));
            continue;
        }
        p.vortexSourceBytes += c.info.fileSize;  // a renewal of our copy of a game archive (kVortexCopies)
        p.vortexEstimatedBytes += c.info.EstimatedLz4Size();
        p.toVortexMod.push_back(c);
    }
    return p;
}

Plan Plan::ForZip() const
{
    Plan p = *this;
    for (const auto& c : toCopy) {
        const auto est = c.info.EstimatedLz4Size();
        p.sourceBytes += c.info.fileSize;
        p.estimatedBytes += est;
        p.largestEstimate = (std::max)(p.largestEstimate, est);
        p.toRepack.push_back(c);
    }
    p.toCopy.clear();
    return p;
}

std::size_t Plan::ModArchiveCount() const noexcept
{
    std::size_t n = 0;
    for (const auto& c : toVortexMod) n += !InGameData(c.realSource, dataDir);
    for (const auto& c : toRepack) n += c.fromMod;
    return n;
}

std::uint64_t Plan::ModArchiveEstimate() const noexcept
{
    std::uint64_t bytes = 0;
    for (const auto& c : toVortexMod)
        if (!InGameData(c.realSource, dataDir)) bytes += c.info.EstimatedLz4Size();
    for (const auto& c : toRepack)
        if (c.fromMod) bytes += c.info.EstimatedLz4Size();
    return bytes;
}

Plan BuildPlan(const fs::path& a_dataDir, const fs::path& a_mo2OutputDir, const LoadOrder::Loaded* a_loaded,
    bool a_modArchives)
{
    Plan plan;
    plan.loadOrderKnown = a_loaded != nullptr;
    plan.dataDir = fs::path(a_dataDir).make_preferred();
    plan.toolDir = ToolDirFor(plan.dataDir);
    plan.backupDir = BackupDirFor(plan.dataDir);
    const bool mo2 = !a_mo2OutputDir.empty();
    std::error_code ec;
    if (mo2) {
        plan.outputDir = fs::path(a_mo2OutputDir).make_preferred();
        plan.freeBytes = FreeBytes(fs::exists(plan.outputDir, ec) ? plan.outputDir : plan.outputDir.parent_path());
        // The game's own archives can be repacked in place, on the game's drive.
        plan.gameFreeBytes = FreeBytes(plan.dataDir);
        plan.gameOtherDrive = Lower(plan.outputDir.root_name().wstring()) != Lower(plan.dataDir.root_name().wstring());
    } else {
        plan.freeBytes = FreeBytes(plan.dataDir);
    }
    const Manifest installed = ReadInstalled(plan.toolDir);
    // Mod archives repacked in place under MO2, by name (their real paths in the records).
    const Manifest modsInstalled = ReadManifestAt(plan.toolDir / kModsInstalledList);
    const auto vortex = mo2 ? VortexDeployment{} : ReadVortexDeployment(plan.dataDir);
    plan.vortexMethod = vortex.method;
    if (vortex.Staged()) {
        plan.vortexModDir = (vortex.staging / Mo2Env::kModName).make_preferred();
        // Symbolic links allow a staging folder on another drive.
        if (Lower(plan.vortexModDir.root_name().wstring()) != Lower(plan.dataDir.root_name().wstring())) {
            plan.vortexOtherDrive = true;
            plan.vortexFreeBytes = FreeBytes(vortex.staging);
        }
    }
    // Amethyst Mod Manager marks the Data folder it deploys into (the game's own files wait in Data_Core).
    const bool amethyst = !mo2 && fs::exists(plan.dataDir / kAmethystMarker, ec);
    if (amethyst) plan.otherManager = L"Amethyst Mod Manager";
    const Manifest zipped = mo2 ? Manifest{} : ReadManifestAt(plan.toolDir / kZipManifest);
    plan.zipDir = plan.toolDir;
    // The sources of our mod's copies: MO2's mod folder, or Vortex's.
    const Manifest manifest = mo2 ? ReadManifest(plan.outputDir)
                              : vortex.Staged() ? ReadManifestAt(plan.toolDir / kVortexManifest)
                                                : Manifest{};
    // Declined, or failed in a way that repeats: left out until the archive
    // changes. Never applied to refreshing our own copies, which would
    // otherwise keep overriding the updated archive.
    const Manifest notRepacked = ReadList(plan.toolDir / kNotRepackedList, ListKind::kNotRepacked);
    auto leftOut = [&](const fs::path& a_path, const Ba2::Info& a_info) {
        const auto it = notRepacked.find(Lower(a_path.filename().wstring()));
        if (it == notRepacked.end() || it->second.id != a_info.Identity())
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
        return a_loaded && std::binary_search(a_loaded->names.begin(), a_loaded->names.end(), a_key);
    };
    // Copies of archives whose mod was deleted. The load order cannot find these:
    // the plugin usually went with the mod. An old MO2 record of the Data path
    // cannot be told from a hidden base game original, and stays.
    std::set<std::wstring> orphaned;
    if ((mo2 && Mo2Env::KnowsMods()) || vortex.Staged()) {
        const auto copies = mo2 ? plan.outputDir : plan.vortexModDir;
        for (const auto& [key, source] : manifest) {
            const auto name = source.real.filename();
            std::error_code inData;
            if (source.real.empty() || fs::equivalent(source.real.parent_path(), plan.dataDir, inData) ||
                fs::exists(source.real, ec) || !fs::exists(copies / name, ec) || iniListed(key) ||
                !(mo2 ? NoModHolds(name, copies) : StagedFilesNamed(vortex.staging, name).empty()))
                continue;
            orphaned.insert(key);
            plan.orphanedCopies.push_back(Utf8(name));
        }
    }

    auto add = [&](const fs::path& a_path, const Ba2::Info& a_info, const fs::path& a_real, bool a_fromMod = false) {
        const auto est = a_info.EstimatedLz4Size();
        plan.sourceBytes += a_info.fileSize;
        plan.estimatedBytes += est;
        plan.largestEstimate = (std::max)(plan.largestEstimate, est);
        plan.toRepack.push_back({ a_path, a_info, a_real, a_fromMod });
    };
    auto addVortex = [&](const fs::path& a_path, const Ba2::Info& a_info, const fs::path& a_real, bool a_fromMod) {
        plan.vortexSourceBytes += a_info.fileSize;
        plan.vortexEstimatedBytes += a_info.EstimatedLz4Size();
        plan.toVortexMod.push_back({ a_path, a_info, a_real, a_fromMod });
    };

    for (const auto& path : ArchiveFilesIn(plan.dataDir)) {
        if (a_loaded && !a_loaded->Contains(Lower(path.filename().wstring()))) {
            ++plan.notLoaded;
            continue;
        }
        std::string error;
        auto info = Ba2::Inspect(path, &error);
        if (!info) {
            plan.unreadable.push_back(Utf8(path.filename()) + ": " + error);
            continue;
        }
        if (info->codec == Ba2::Codec::kLz4 || info->codec == Ba2::Codec::kMixed)
            ++plan.lz4InUse;
        const auto key = Lower(path.filename().wstring());
        const auto deployed = vortex.sources.find(key);
        const auto entry = manifest.find(key);
        // Our copy is what the game sees (MO2, or deployed from our Vortex
        // mod). If its source changed (the mod was updated), repack from the
        // real updated file, even when the new version needs no repacking:
        // the old copy would otherwise keep overriding it.
        std::error_code eq;
        const bool ours = entry != manifest.end() &&
                          (mo2 ? info->IsRepacked() || fs::equivalent(path, plan.outputDir / path.filename(), eq)
                               : deployed != vortex.sources.end() && vortex.Staged() &&
                                     Lower(deployed->second) == Lower(Mo2Env::kModName));
        // A game archive our Vortex mod holds a copy of (kVortexCopies): deployed, Data links our copy and
        // Vortex keeps the original as X.ba2.vortex_backup. A copy that no longer is repacked (written over,
        // for example by a game update) is renewed in our mod; one Data does not link yet waits for a deploy.
        if (ours && !mo2 && InGameData(entry->second.real, plan.dataDir)) {
            if (info->NeedsRepack()) {
                addVortex(path, *info, path, false);
                plan.toVortexMod.back().refresh = true;
            } else if (!fs::equivalent(path, plan.vortexModDir / path.filename(), eq)) {
                plan.awaitingVortex.push_back(Utf8(path.filename()));
            } else {
                ++plan.alreadyRepacked;
            }
            continue;
        }
        if (ours) {
            if (orphaned.count(key))
                continue;
            const auto source = mo2 ? OriginalOf(entry->second.real, path.filename(), entry->second.id,
                                          plan.outputDir, plan.dataDir)
                                    : VortexSourceOf(vortex.staging, path.filename(), entry->second);
            // Only disabled mods hold it, and the game loads it: our copy would
            // put a disabled mod's files in the game. Not without knowing the load order.
            if (mo2 && a_loaded && !iniListed(key) && !source.empty() &&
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
                for (const auto& file : StagedFilesNamed(vortex.staging, path.filename())) {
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
                    if (const auto srcInfo = Ba2::Inspect(deployedOthers[0])) {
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
            // mod is disabled (the branch for MO2 below). The same file, or
            // failing that the same fingerprint, should the virtual path report
            // another file ID than our copy's.
            const auto copy = plan.outputDir / path.filename();
            Source now, ofCopy;
            const bool readable = !source.empty() && Identify(source, now);
            const bool hidden = mo2 && (fs::equivalent(source, copy, eq) ||
                                           (readable && Identify(copy, ofCopy) && now.id == ofCopy.id));
            if (hidden) ++plan.hiddenOriginals;
            if (!hidden && readable && now.id != entry->second.id) {
                if (const auto srcInfo = Ba2::Inspect(source)) {
                    if (mo2) add(source, *srcInfo, source);  // a refresh: never left out, see BuildPlan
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
        if (info->codec == Ba2::Codec::kNone) {
            ++plan.nothingToRepack;
            continue;
        }
        if (!info->NeedsRepack()) {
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
                plan.awaitingVortex.push_back(Utf8(path.filename()));
                continue;
            }
            if (leftOut(path, *info))
                continue;
            if (!a_modArchives) {  // the player repacks only the game's own archives
                plan.modsLeftOut.push_back(Utf8(path.filename()));
                continue;
            }
            if (modsInstalled.count(key))  // repacked in place before, put back since (a mod update)
                plan.replaced.push_back(Utf8(path.filename()));
            addVortex(path, *info, real, true);
            plan.toVortexMod.back().refresh = entry != manifest.end() && fs::exists(plan.vortexModDir / path.filename(), ec);
            continue;
        }
        if (!mo2) {
            const bool hardLink = LinkCount(path) > 1;
            // Another mod manager's archive: Amethyst's Data holds only its own deployment, and a link outside
            // Vortex comes from a manager Faster Archives does not know. Only ever a copy in a zip.
            if (amethyst || (plan.vortexMethod.empty() && (hardLink || fs::is_symlink(fs::symlink_status(path, ec))))) {
                if (plan.otherManager.empty()) plan.otherManager = L"your mod manager";
                if (const auto z = zipped.find(key); z != zipped.end() && fs::exists(z->second.real, ec)) {
                    if (Source now; Identify(path, now) && now.id == z->second.id) {
                        plan.awaitingInstall.push_back(Utf8(path.filename()));  // in a zip not installed yet
                        plan.waitingZip = z->second.real;
                        continue;
                    }
                }
                if (leftOut(path, *info))
                    continue;
                plan.toCopy.push_back({ path, *info, path, false });
                continue;
            }
            if (hardLink) {
                plan.hardLinked.push_back(Utf8(path.filename()));
                continue;
            }
            // A game archive our Vortex mod holds a copy of (kVortexCopies) that Vortex does not deploy yet:
            // the copy waits for the deploy. Changed since (a game update): its copy is renewed, a copy it stays.
            if (vortex.Staged() && entry != manifest.end() && InGameData(entry->second.real, plan.dataDir) &&
                fs::exists(plan.vortexModDir / path.filename(), ec)) {
                if (Source now; Identify(path, now) && now.id == entry->second.id) {
                    plan.awaitingVortex.push_back(Utf8(path.filename()));
                } else {
                    addVortex(path, *info, path, false);
                    plan.toVortexMod.back().refresh = true;
                }
                continue;
            }
            if (leftOut(path, *info))
                continue;
            if (installed.count(key))
                plan.replaced.push_back(Utf8(path.filename()));
            add(path, *info, path);
            continue;
        }
        // MO2 and the game sees the original: either our copy is not active
        // yet (mod disabled or not last, or the original in Overwrite), or there
        // is no current copy. The fingerprint decides, not the path: a file moved
        // out of Overwrite into a new mod is still the one our copy was made from.
        const auto real = g_realPath(path);
        Source now;
        if (entry != manifest.end() && fs::exists(plan.outputDir / path.filename(), ec) && Identify(real, now) &&
            now.id == entry->second.id) {
            (Mo2Env::InOverwrite(real) ? plan.inOverwrite : plan.awaitingEnable).push_back(Utf8(path.filename()));
            continue;
        }
        if (leftOut(path, *info))
            continue;
        // MO2 opens the game's own archives (base game, DLC, Creation Club) at
        // their own path in the game's Data folder; a mod's lives in its mod folder.
        std::error_code same;
        bool fromMod = !fs::equivalent(real.parent_path(), plan.dataDir, same);
        if (same)  // cannot be opened: compare the names
            fromMod = Lower(real.parent_path().wstring()) != Lower(plan.dataDir.wstring());
        if (fromMod && !a_modArchives) {  // the player repacks only the game's own archives
            plan.modsLeftOut.push_back(Utf8(path.filename()));
            continue;
        }
        if (installed.count(key) || modsInstalled.count(key))  // repacked in place before, put back since
            plan.replaced.push_back(Utf8(path.filename()));
        add(path, *info, real, fromMod);
        plan.toRepack.back().refresh = entry != manifest.end() && fs::exists(plan.outputDir / path.filename(), ec);
    }
    // MO2: the game's own archives first, then the mods' (the order Apply()
    // works in, so the progress follows the plan).
    if (mo2)
        std::stable_partition(plan.toRepack.begin(), plan.toRepack.end(), [](const Candidate& c) { return !c.fromMod; });
    return plan;
}

fs::path NotRepackedListFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / kNotRepackedList; }

namespace
{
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
    if (a_modDir.empty() || a_dataDir.empty() || !fs::exists(copy, ec) || !fs::equivalent(a_dataDir / name, copy, ec))
        return false;  // not our copy that the game sees
    auto manifest = ReadManifestAt(a_manifestFile);
    const auto it = manifest.find(Lower(name.wstring()));
    Source src;
    if (it == manifest.end() || !Identify(a_c.realSource, src) || it->second.id == src.id)
        return false;  // no update behind it
    std::uint64_t free = 0;
    if (auto why = NoRoomFor(a_modDir, fs::file_size(a_c.realSource, ec), free); !why.empty()) {
        a_error = why;
        return false;
    }
    const auto next = WithSuffix(copy, kNewSuffix);
    if (!CopyFileW(a_c.realSource.c_str(), next.c_str(), FALSE) || !FlushFile(next)) {
        a_error = Win32Error(GetLastError());
        fs::remove(next, ec);
        return false;
    }
    std::string err;
    if (LinkCount(copy) > 1) {
        bool started = false;
        err = Overwrite(next, copy, started);
        if (err.empty())
            fs::remove(next, ec);
        else if (!started)
            err = Move(next, copy, true);  // in use: replaced instead; Vortex deploys it again
        else {
            a_error = err + "; it is finished on the next start";
            return false;
        }
    } else {
        err = Move(next, copy, true);  // a symbolic link in Data leads to the new file
    }
    if (!err.empty()) {
        fs::remove(next, ec);
        a_error = err;
        return false;
    }
    src.real = a_c.realSource;
    it->second = src;
    WriteManifestAt(a_manifestFile, manifest, NamesIn(a_modDir));
    return true;
}
}  // namespace

std::size_t RememberDeclined(const Plan& a_plan)
{
    std::vector<NotRepacked> items;
    for (const auto* list : { &a_plan.toRepack, &a_plan.toVortexMod })
        for (const auto& c : *list) items.push_back({ c.path.filename(), c.info.Identity(), kDeclined });
    Remember(a_plan.toolDir, items);
    // Vortex: a declined update of an archive we keep a deployed copy of would
    // come back on every start (the older copy keeps overriding the update), so
    // that copy gets the updated original's bytes.
    std::size_t updated = 0;
    if (a_plan.outputDir.empty() && !a_plan.toVortexMod.empty()) {
        RunLog log(a_plan.toolDir / kRunLogName);
        for (const auto& c : a_plan.toVortexMod) {
            std::string why;
            if (PutBackUpdatedOriginal(a_plan.dataDir, a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, c, why)) {
                ++updated;
                log.Line(Utf8(c.path.filename()) + ": offer declined; the Vortex mod's copy now holds the updated original");
            } else if (!why.empty()) {
                log.Line(Utf8(c.path.filename()) + ": could not give the Vortex mod's copy the updated original: " + why);
            }
        }
    }
    // MO2: an offered archive with a copy in our mod has changed since that
    // copy was made. The older copy goes, so the game uses the updated
    // original, and the next start sees that original as declined instead of
    // offering to refresh the copy (with a closed game) every time.
    if (a_plan.outputDir.empty())
        return updated;
    auto manifest = ReadManifest(a_plan.outputDir);
    bool changed = false;
    std::error_code ec;
    for (const auto& c : a_plan.toRepack) {
        const auto key = Lower(c.path.filename().wstring());
        const auto copy = a_plan.outputDir / c.path.filename();
        if (!manifest.count(key) || !fs::exists(copy, ec) || !fs::remove(copy, ec))
            continue;
        manifest.erase(key);
        changed = true;
        ++updated;
        AppendRunLog(a_plan.outputDir / kMo2RunLog,
            Utf8(c.path.filename()) + ": offer declined; removed the older repacked copy, the game uses the original");
    }
    if (changed)
        WriteManifestAt(a_plan.outputDir / kMo2Manifest, manifest, NamesIn(a_plan.outputDir));
    return updated;
}

std::vector<std::string> RemoveLeftoverCopies(const Plan& a_plan)
{
    std::vector<std::string> notes;
    const bool mo2 = !a_plan.outputDir.empty();
    const auto copies = mo2 ? a_plan.outputDir : a_plan.vortexModDir;
    if (copies.empty() || (a_plan.orphanedCopies.empty() && a_plan.disabledCopies.empty()))
        return notes;
    const auto records = mo2 ? copies / kMo2Manifest : a_plan.toolDir / kVortexManifest;
    const auto runLog = mo2 ? copies / kMo2RunLog : a_plan.toolDir / kRunLogName;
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

std::vector<std::string> Recover(const fs::path& a_dataDir)
{
    std::vector<std::string> notes;
    std::error_code ec;
    const auto toolDir = ToolDirFor(a_dataDir);
    const auto backupDir = BackupDirFor(a_dataDir);
    notes = FinishKeptSwap(toolDir);

    for (const auto& part : FilesEndingWith(a_dataDir, kPartSuffix)) {
        fs::remove(part, ec);
        notes.push_back("removed incomplete " + Utf8(part.filename()));
    }

    // Only the archive named by the intent marker can be mid-swap. A missing
    // archive is otherwise treated as uninstalled by the user, never restored.
    std::ifstream intent(toolDir / kIntentName, std::ios::binary);
    if (intent) {
        std::string nameUtf8((std::istreambuf_iterator<char>(intent)), std::istreambuf_iterator<char>());
        intent.close();
        const fs::path name = FromUtf8(nameUtf8);
        const auto target = a_dataDir / name;
        if (!name.empty() && !fs::exists(target, ec)) {
            const auto next = WithSuffix(target, kNewSuffix);
            const auto backup = backupDir / name;
            if (fs::exists(next, ec)) {
                const auto err = Move(next, target, false);
                notes.push_back(err.empty() ? "finished installing repacked " + nameUtf8
                                            : "could not finish installing " + nameUtf8 + ": " + err);
            } else if (fs::exists(backup, ec)) {
                const auto err = Move(backup, target, false);
                notes.push_back(err.empty() ? "put back original " + nameUtf8
                                            : "could not put back original " + nameUtf8 + ": " + err);
            }
        }
        ClearIntent(toolDir);
    }

    for (const auto& next : FilesEndingWith(a_dataDir, kNewSuffix)) {
        fs::remove(next, ec);
        notes.push_back("discarded unfinished " + Utf8(next.filename()));
    }

    for (auto& note : DiscardStaged(toolDir, a_dataDir)) notes.push_back(std::move(note));

    // A copy left half-written into a file Vortex deploys from our mod (ApplyToMod).
    if (fs::exists(toolDir / kVortexManifest, ec))
        if (const auto vortex = ReadVortexDeployment(a_dataDir); vortex.Staged())
            for (auto& note : FinishCopies(vortex.staging / Mo2Env::kModName)) notes.push_back(std::move(note));
    return notes;
}

namespace
{
// The original's bytes copied completely to a_backup (any drive) before anything replaces it: written as
// X.lz4-part beside it, flushed, then renamed. An older backup of the same archive gives way: the current
// file is the original that must come back on restore.
std::string CopyAside(const fs::path& a_real, const fs::path& a_backup)
{
    std::error_code ec;
    fs::create_directories(a_backup.parent_path(), ec);
    const auto part = WithSuffix(a_backup, kPartSuffix);
    if (!CopyFileW(a_real.c_str(), part.c_str(), FALSE) || !FlushFile(part)) {
        const auto err = Win32Error(GetLastError());
        fs::remove(part, ec);
        return "could not keep a copy of the original: " + err;
    }
    return Move(part, a_backup, true);
}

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
        meta << "[General]\r\nmodid=0\r\nversion=\r\ncomments=Copies of your archives repacked into LZ4 by Faster "
                "Archives. Keep this mod enabled and last in the mod list while Faster Archives is installed; disable "
                "this mod before you remove Faster Archives.\r\n";
    }
    Manifest manifest = ReadManifestAt(a_to.manifest);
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
        const auto err = Repack::Convert(c.path, part, Repack::Target::kLz4, a_threads,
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
        if (e.empty() && !a_to.mo2 && LinkCount(dst) > 1) {
            // Vortex deploys our copy by hard link: the new copy is written into that
            // same file, so the game has it at once and Vortex still finds its own
            // link. A replaced file shows in Vortex as an external change, and its
            // "revert" would bring the old copy back. X.ba2.lz4-new keeps the
            // complete copy until the write is done (FinishCopies).
            const auto next = WithSuffix(dst, kNewSuffix);
            e = Move(part, next, true);
            bool started = false;
            if (e.empty()) e = Overwrite(next, dst, started);
            if (e.empty()) {
                fs::remove(next, ec);
                inPlace = true;
            } else if (!started) {
                e = Move(next, dst, true);  // in use: replaced instead; Vortex deploys it again
            } else {
                e += "; it is finished on the next start";
            }
        } else if (e.empty()) {
            e = Move(part, dst, true);
        }
        if (!e.empty()) {
            fs::remove(part, ec);
            if (!err.empty() && stats.permanent) {
                // Fails the same way every time: not offered again until it changes.
                Remember(a_to.toolDir, { { c.path.filename(), c.info.Identity(), err } });
                log.Line(name + ": not offered again until it changes");
                // An older copy of ours would keep overriding the updated archive.
                const auto key = Lower(c.path.filename().wstring());
                std::string why;
                if (a_to.mo2 && manifest.count(key) && fs::exists(dst, ec)) {
                    fs::remove(dst, ec);
                    manifest.erase(key);
                    WriteManifestAt(a_to.manifest, manifest, NamesIn(out));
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
        manifest[Lower(c.path.filename().wstring())] = src;
        WriteManifestAt(a_to.manifest, manifest, NamesIn(out));
        ++r.done;
        if (inPlace) ++r.updatedInPlace;
        r.bytesBefore += stats.inFileBytes;
        r.bytesAfter += stats.outFileBytes;
        log.Line(name + ": " + GbText(stats.inFileBytes) + " -> " + GbText(stats.outFileBytes) + ", " +
                 std::to_string(stats.converted) + " entries re-encoded, " + GbText(FreeBytes(out)) + " free" +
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
    // A backup folder the player chose, or every original kept (kVortexInPlaceBackup): each original is
    // recorded in backups.txt, where Restore() finds it on any drive.
    const bool folder = KeepsGameInFolder(a_mode) || (a_mode == Mode::kBackup && a_plan.CustomBackup());
    KeptList kept = folder ? ReadKept(a_plan.toolDir) : KeptList{};
    RunLog log(a_plan.toolDir / kRunLogName);
    log.Line(std::string("repack (") +
             (folder ? "originals to " + Utf8(a_plan.backupDir) : a_mode == Mode::kBackup ? "backup" : "replace") + "): " +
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
        const auto now = Ba2::Inspect(path);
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
        if (folder && !SameVolume(path, a_plan.backupDir)) {  // the original's copy on the backup drive
            fs::create_directories(a_plan.backupDir, ec);
            if (auto why = NoRoomFor(a_plan.backupDir, now->fileSize, free); !why.empty()) {
                StopForSpace(r, log, a_plan.backupDir, free, name + ": not started, " + why);
                break;
            }
        }
        const auto part = WithSuffix(path, kPartSuffix);
        const auto next = WithSuffix(path, kNewSuffix);
        Repack::Stats stats;
        const auto err = Repack::Convert(path, part, Repack::Target::kLz4, a_threads,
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

        Source original;  // what goes to Backup (backup mode)
        if (folder) {
            // The backup folder: the original goes there first (renamed on the same drive, copied completely
            // to another), recorded for Restore(), then the new copy takes its place.
            const auto backup = KeptPathOf(a_plan.backupDir, path, false);
            const auto key = PathKey(path);
            std::string e;
            Source s;
            bool copied = false;
            bool keepIntent = false;  // both renames failed: Recover() sorts it out on the next start
            if (!Identify(next, s)) {
                e = "could not read the repacked copy back";
            } else if (SameVolume(path, backup)) {
                fs::create_directories(backup.parent_path(), ec);
                kept[key] = { s.id, path, backup };
                WriteKept(a_plan.toolDir, kept);
                WriteIntentText(a_plan.toolDir, "kept\t" + Utf8(path) + "\t" + Utf8(backup));
                if (e = Move(path, backup, true); e.empty())
                    if (e = Move(next, path, false); !e.empty())
                        if (const auto back = Move(backup, path, false); !back.empty()) {
                            e += " (the original is " + Utf8(backup) + "; it is put back on the next start)";
                            keepIntent = true;
                        }
                if (!keepIntent) ClearIntent(a_plan.toolDir);
            } else if (e = CopyAside(path, backup); e.empty()) {
                copied = true;
                kept[key] = { s.id, path, backup };
                WriteKept(a_plan.toolDir, kept);
                e = Move(next, path, true);
            }
            if (!e.empty()) {
                if (keepIntent) {
                    fail(e);
                    break;  // the next start finishes this swap first
                }
                if (kept.erase(key)) WriteKept(a_plan.toolDir, kept);
                if (copied) fs::remove(backup, ec);  // the original is still in place
                fs::remove(next, ec);
                fail(e);
                continue;
            }
        } else if (a_mode == Mode::kBackup) {
            fs::create_directories(a_plan.backupDir, ec);
            const auto backup = a_plan.backupDir / path.filename();
            if (!Identify(path, original)) {
                fs::remove(next, ec);
                fail("could not read the original");
                continue;
            }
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
            // Restore puts a backup back only over the copy that was made from it.
            if (a_mode == Mode::kBackup) s.backup = original.id;
            installed[Lower(path.filename().wstring())] = s;
            WriteInstalled(a_plan.toolDir, installed, NamesIn(a_plan.dataDir));
        }
        log.Line(name + ": " + GbText(stats.inFileBytes) + " -> " + GbText(stats.outFileBytes) + ", " +
                 std::to_string(stats.converted) + " entries re-encoded, " + GbText(FreeBytes(a_plan.dataDir)) + " free");
    }
    return r;
}

// The names a records list is written with: each record's own file name.
std::map<std::wstring, fs::path> NamesOf(const Manifest& a_m)
{
    std::map<std::wstring, fs::path> names;
    for (const auto& [key, src] : a_m)
        if (!src.real.empty()) names[key] = src.real.filename();
    return names;
}

// Where an archive is replaced in place under MO2, and where its new copy is
// staged: never inside the virtual Data folder, where a new file would land in
// MO2's Overwrite. The game's own archive is reached through Data (a rename
// onto an existing file there replaces the real file); a mod's archive at its
// real place in its mod folder.
struct InPlaceTarget
{
    fs::path target;
    fs::path stageDir;
};

InPlaceTarget InPlaceTargetOf(const Candidate& a_c, const fs::path& a_dataDir)
{
    if (a_c.fromMod && !a_c.realSource.empty())
        return { a_c.realSource, a_c.realSource.parent_path() };
    return { a_c.path, WorkDirFor(a_dataDir) };
}

// Repacks a_list in place under MO2 or in Vortex's staging folder; a_first/a_total
// place it in the progress. The game's own archives are recorded in repacked.txt,
// the mods' in mods-repacked.txt with their real paths. a_keepGame / a_keepMods: the
// originals of the game's own / the mods' archives are kept in Plan::backupDir
// (recorded in backups.txt), else replaced.
Report ApplyInPlaceMo2(const Plan& a_plan, const std::vector<Candidate>& a_list, std::size_t a_first,
    std::size_t a_total, unsigned a_threads, const Progress& a_progress, const std::atomic<bool>* a_cancel,
    bool a_keepGame = false, bool a_keepMods = false)
{
    const bool a_keep = a_keepGame || a_keepMods;  // any original kept
    Report r;
    std::error_code ec;
    for (auto& note : DiscardStaged(a_plan.toolDir, a_plan.dataDir)) r.messages.push_back(std::move(note));
    Manifest installed = ReadInstalled(a_plan.toolDir);
    Manifest modsInstalled = ReadManifestAt(a_plan.toolDir / kModsInstalledList);
    KeptList kept = a_keep ? ReadKept(a_plan.toolDir) : KeptList{};
    RunLog log(RunLogFor(a_plan.dataDir, a_plan.outputDir));  // the log the plugin passes on under MO2
    for (const auto& note : r.messages) log.Line("recovery: " + note);
    const bool vortex = a_plan.outputDir.empty();  // Vortex's staging folder, not MO2's mods folder
    log.Line(std::string(vortex ? "repack in place in Vortex's staging folder" : "repack in place under Mod Organizer") +
             (a_keep ? " (originals to " + Utf8(a_plan.backupDir) + "): " : std::string(" (originals replaced): ")) +
             std::to_string(a_list.size()) + " archives");
    for (std::size_t i = 0; i < a_list.size(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& c = a_list[i];
        const auto name = Utf8(c.path.filename());
        const auto key = Lower(c.path.filename().wstring());
        auto fail = [&](const std::string& a_why) {
            ++r.failed;
            r.messages.push_back(name + ": " + a_why);
            log.Line(r.messages.back());
        };
        const auto [target, stageDir] = InPlaceTargetOf(c, a_plan.dataDir);

        // The archive may have changed since planning (a mod manager, a game update).
        const auto now = Ba2::Inspect(target);
        if (!now || !now->NeedsRepack()) {
            ++r.skipped;
            r.messages.push_back(name + ": skipped, no longer needs repacking");
            continue;
        }
        // Vortex's hard link: Data and the staging folder share this file, so
        // the new bytes go into it. Any other hard link is left alone.
        const bool linked = LinkCount(target) > 1;
        if (linked && !(vortex && c.fromMod)) {
            ++r.skipped;
            r.messages.push_back(name + ": skipped, it is a hard link shared with another folder");
            log.Line(r.messages.back());
            continue;
        }
        const auto estimate = now->EstimatedLz4Size();
        // Kept in the backup folder: renamed there on the same drive (a mod's own file), else first copied
        // there completely (another drive, a game archive seen through MO2's virtual Data folder, a file
        // Vortex deploys as a hard link, which keeps its identity).
        const bool modFile = c.fromMod && !c.realSource.empty();
        const bool keep = modFile ? a_keepMods : a_keepGame;
        const auto backup = keep ? KeptPathOf(a_plan.backupDir, target, modFile) : fs::path();
        const bool renameAside = keep && modFile && !linked && !vortex && SameVolume(target, backup);
        const bool copyAside = keep && !renameAside;
        fs::create_directories(stageDir, ec);  // a folder that does not exist reports no free space
        std::uint64_t free = 0;
        const auto hereToo = copyAside && SameVolume(stageDir, backup) ? now->fileSize : 0;
        if (auto why = NoRoomFor(stageDir, estimate + hereToo, free); !why.empty()) {
            StopForSpace(r, log, stageDir, free, name + ": not started, " + why);
            break;
        }
        if (copyAside && !hereToo) {  // the original's copy on the backup drive
            fs::create_directories(backup.parent_path(), ec);
            if (auto why = NoRoomFor(backup.parent_path(), now->fileSize, free); !why.empty()) {
                StopForSpace(r, log, backup.parent_path(), free, name + ": not started, " + why);
                break;
            }
        }
        const auto staged = stageDir / c.path.filename();
        const auto part = WithSuffix(staged, kPartSuffix);
        const auto next = WithSuffix(staged, kNewSuffix);
        if (c.fromMod) WriteStaging(a_plan.toolDir, staged);
        Repack::Stats stats;
        const auto err = Repack::Convert(target, part, Repack::Target::kLz4, a_threads,
            [&](std::uint64_t d, std::uint64_t t) {
                if (a_progress) a_progress(a_first + i, a_total, name, d, t);
            },
            a_cancel, &stats);
        if (err == "cancelled") {
            fs::remove(part, ec);
            ClearStaging(a_plan.toolDir, false);
            r.cancelled = true;
            log.Line("cancelled during " + name);
            break;
        }
        std::string e = err;
        if (e.empty()) e = Move(part, next, false);
        const auto keptKey = PathKey(target);
        bool copied = false;  // the original's complete copy is in the backup folder
        if (e.empty() && keep) {  // recorded before the swap: Restore() also finds an interrupted one
            Source s;
            if (!Identify(next, s)) e = "could not read the repacked copy back";
            else if (copyAside && (e = CopyAside(target, backup)).empty()) copied = true;
            else if (renameAside) fs::create_directories(backup.parent_path(), ec);
            if (e.empty()) {
                kept[keptKey] = { s.id, target, backup };
                WriteKept(a_plan.toolDir, kept);
            }
        }
        bool unfinished = false;  // a linked file left half-written: finished on the next start
        if (e.empty() && linked) {
            WriteStaging(a_plan.toolDir, staged, target);
            bool started = false;
            e = Overwrite(next, target, started, true);  // same file, same times: Vortex sees no change
            unfinished = !e.empty() && started;
            if (unfinished) e += "; it is finished on the next start";
        } else if (e.empty() && renameAside) {
            // Renames inside the mod's drive: the original into the backup folder, the new copy onto its place.
            WriteIntentText(a_plan.toolDir, "kept\t" + Utf8(target) + "\t" + Utf8(backup));
            if (e = Move(target, backup, true); e.empty())
                if (e = Move(next, target, false); !e.empty())
                    if (const auto back = Move(backup, target, false); !back.empty()) {
                        e += " (the original is " + Utf8(backup) + "; it is put back on the next start)";
                        unfinished = true;  // the intent stays: Recover() finishes or rolls back
                    }
            if (!unfinished) ClearIntent(a_plan.toolDir);
        } else if (e.empty()) {
            e = Move(next, target, true);  // one step: the original or the new copy, never neither
        }
        if (!e.empty() && keep && !unfinished) {  // the original is still in place
            if (kept.erase(keptKey)) WriteKept(a_plan.toolDir, kept);
            if (copied) fs::remove(backup, ec);
        }
        fs::remove(part, ec);
        if (!unfinished) {
            fs::remove(next, ec);
            ClearStaging(a_plan.toolDir, false);
        }
        if (!e.empty()) {
            if (!err.empty() && stats.permanent) {  // fails the same way every time: not offered again until it changes
                Remember(a_plan.toolDir, { { c.path.filename(), now->Identity(), err } });
                log.Line(name + ": not offered again until it changes");
            }
            if (auto why = NoRoomFor(stageDir, estimate, free); !why.empty()) {  // every later archive would fail too
                StopForSpace(r, log, stageDir, free, name + ": not repacked, " + why);
                break;
            }
            fail(e);
            continue;
        }
        ++r.done;
        r.bytesBefore += stats.inFileBytes;
        r.bytesAfter += stats.outFileBytes;
        if (Source s; Identify(target, s)) {
            if (c.fromMod) {
                s.real = target;
                modsInstalled[key] = s;
                WriteManifestAt(a_plan.toolDir / kModsInstalledList, modsInstalled, NamesOf(modsInstalled));
            } else {
                installed[key] = s;
                WriteInstalled(a_plan.toolDir, installed, NamesIn(a_plan.dataDir));
            }
        }
        log.Line(name + ": " + GbText(stats.inFileBytes) + " -> " + GbText(stats.outFileBytes) + ", " +
                 std::to_string(stats.converted) + " entries re-encoded, in place " +
                 (c.fromMod ? "in " + Utf8(target.parent_path()) : std::string("in the game's Data folder")) + ", " +
                 GbText(FreeBytes(stageDir)) + " free" + (keep ? "; original kept as " + Utf8(backup) : std::string()));
    }
    RemoveWorkDir(a_plan.dataDir);
    return r;
}
}  // namespace

namespace
{
std::uint64_t EstimateOf(const std::vector<Candidate>& a_list)
{
    std::uint64_t bytes = 0;
    for (const auto& c : a_list) bytes += c.info.EstimatedLz4Size();
    return bytes;
}
}  // namespace

namespace
{
std::uint64_t g_zip64From = 0xFFFFFFFFull;  // sizes and offsets from here on need ZIP64 records

// A zip of stored files (the archives are compressed already), with ZIP64 records where a size or an offset
// needs them, and UTF-8 names. Each file goes in whole; Finish() writes the central directory.
class ZipWriter
{
public:
    explicit ZipWriter(const fs::path& a_path) : _out(a_path, std::ios::binary | std::ios::trunc)
    {
        const std::time_t now = std::time(nullptr);
        std::tm t{};
        localtime_s(&t, &now);
        _date = static_cast<std::uint16_t>(((t.tm_year - 80) << 9) | ((t.tm_mon + 1) << 5) | t.tm_mday);
        _time = static_cast<std::uint16_t>((t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec / 2));
        _buffer.resize(std::size_t{ 4 } << 20);
    }

    [[nodiscard]] bool Ok() const { return static_cast<bool>(_out); }
    [[nodiscard]] std::size_t Entries() const { return _entries.size(); }

    // Appends a_file as a_name. Empty on success; after an error the zip cannot be finished.
    std::string Add(const fs::path& a_file, const std::string& a_name)
    {
        std::error_code ec;
        const auto size = fs::file_size(a_file, ec);
        std::ifstream in(a_file, std::ios::binary);
        if (ec || !in) return "cannot read the repacked copy";
        const bool big = size >= g_zip64From;
        Entry e{ a_name, 0, size, _at };
        U32(0x04034b50);
        U16(static_cast<std::uint16_t>(big ? 45 : 20));
        U16(0x0800);  // UTF-8 name
        U16(0);       // stored
        U16(_time);
        U16(_date);
        const auto crcAt = _at;
        U32(0);  // the CRC, once the data is in
        U32(big ? 0xFFFFFFFFu : static_cast<std::uint32_t>(size));
        U32(big ? 0xFFFFFFFFu : static_cast<std::uint32_t>(size));
        U16(static_cast<std::uint16_t>(a_name.size()));
        U16(static_cast<std::uint16_t>(big ? 20 : 0));
        Raw(a_name.data(), a_name.size());
        if (big) {
            U16(1);
            U16(16);
            U64(size);
            U64(size);
        }
        uLong crc = crc32(0L, Z_NULL, 0);
        for (std::uint64_t left = size; left;) {
            const auto n = static_cast<std::size_t>((std::min)(left, static_cast<std::uint64_t>(_buffer.size())));
            in.read(_buffer.data(), static_cast<std::streamsize>(n));
            if (static_cast<std::size_t>(in.gcount()) != n) return "cannot read the repacked copy";
            crc = crc32(crc, reinterpret_cast<const Bytef*>(_buffer.data()), static_cast<uInt>(n));
            Raw(_buffer.data(), n);
            left -= n;
        }
        e.crc = static_cast<std::uint32_t>(crc);
        _out.seekp(static_cast<std::streamoff>(crcAt));
        const unsigned char c[4] = { static_cast<unsigned char>(e.crc), static_cast<unsigned char>(e.crc >> 8),
            static_cast<unsigned char>(e.crc >> 16), static_cast<unsigned char>(e.crc >> 24) };
        _out.write(reinterpret_cast<const char*>(c), 4);
        _out.seekp(static_cast<std::streamoff>(_at));
        if (!_out) return "cannot write the zip (is the disk full?)";
        _entries.push_back(std::move(e));
        return {};
    }

    // The central directory, then the file is closed. Empty on success.
    std::string Finish()
    {
        const auto cdAt = _at;
        for (const auto& e : _entries) {
            const bool bigSize = e.size >= g_zip64From, bigAt = e.offset >= g_zip64From;
            const auto extra = static_cast<std::uint16_t>((bigSize ? 16 : 0) + (bigAt ? 8 : 0));
            U32(0x02014b50);
            U16(45);  // made by: 4.5, MS-DOS attributes
            U16(static_cast<std::uint16_t>(bigSize || bigAt ? 45 : 20));
            U16(0x0800);
            U16(0);
            U16(_time);
            U16(_date);
            U32(e.crc);
            U32(bigSize ? 0xFFFFFFFFu : static_cast<std::uint32_t>(e.size));
            U32(bigSize ? 0xFFFFFFFFu : static_cast<std::uint32_t>(e.size));
            U16(static_cast<std::uint16_t>(e.name.size()));
            U16(static_cast<std::uint16_t>(extra ? extra + 4 : 0));
            U16(0);  // comment
            U16(0);  // disk
            U16(0);  // internal attributes
            U32(0);  // external attributes
            U32(bigAt ? 0xFFFFFFFFu : static_cast<std::uint32_t>(e.offset));
            Raw(e.name.data(), e.name.size());
            if (extra) {
                U16(1);
                U16(extra);
                if (bigSize) {
                    U64(e.size);
                    U64(e.size);
                }
                if (bigAt) U64(e.offset);
            }
        }
        const auto cdSize = _at - cdAt;
        const auto n = static_cast<std::uint64_t>(_entries.size());
        const bool big = n >= 0xFFFF || cdAt >= g_zip64From || cdSize >= g_zip64From;
        if (big) {
            const auto at = _at;
            U32(0x06064b50);
            U64(44);
            U16(45);
            U16(45);
            U32(0);
            U32(0);
            U64(n);
            U64(n);
            U64(cdSize);
            U64(cdAt);
            U32(0x07064b50);
            U32(0);
            U64(at);
            U32(1);
        }
        U32(0x06054b50);
        U16(0);
        U16(0);
        U16(big ? std::uint16_t{ 0xFFFF } : static_cast<std::uint16_t>(n));
        U16(big ? std::uint16_t{ 0xFFFF } : static_cast<std::uint16_t>(n));
        U32(big ? 0xFFFFFFFFu : static_cast<std::uint32_t>(cdSize));
        U32(big ? 0xFFFFFFFFu : static_cast<std::uint32_t>(cdAt));
        U16(0);
        _out.close();
        return _out ? std::string() : "cannot write the zip (is the disk full?)";
    }

    void Close() { _out.close(); }

private:
    struct Entry
    {
        std::string name;
        std::uint32_t crc;
        std::uint64_t size;
        std::uint64_t offset;
    };
    void Raw(const void* a_p, std::size_t a_n)
    {
        _out.write(static_cast<const char*>(a_p), static_cast<std::streamsize>(a_n));
        _at += a_n;
    }
    void U16(std::uint16_t a_v)
    {
        const unsigned char b[2] = { static_cast<unsigned char>(a_v), static_cast<unsigned char>(a_v >> 8) };
        Raw(b, 2);
    }
    void U32(std::uint32_t a_v)
    {
        const unsigned char b[4] = { static_cast<unsigned char>(a_v), static_cast<unsigned char>(a_v >> 8),
            static_cast<unsigned char>(a_v >> 16), static_cast<unsigned char>(a_v >> 24) };
        Raw(b, 4);
    }
    void U64(std::uint64_t a_v)
    {
        U32(static_cast<std::uint32_t>(a_v));
        U32(static_cast<std::uint32_t>(a_v >> 32));
    }

    std::ofstream _out;
    std::uint64_t _at{ 0 };
    std::vector<Entry> _entries;
    std::vector<char> _buffer;
    std::uint16_t _time{ 0 }, _date{ 0 };
};

// kZipCopies: each archive of the plan (Plan::ForZip) repacked into a copy beside the zip, then moved into it;
// nothing in the game folder changes. The zip is written as <name>.zip.lz4-part and named once finished, if
// stopped early with the archives done so far. zip-sources.txt then records what it holds.
Report ApplyToZip(const Plan& a_plan, unsigned a_threads, const Progress& a_progress, const std::atomic<bool>* a_cancel)
{
    Report r;
    std::error_code ec;
    const auto dir = a_plan.zipDir.empty() ? a_plan.toolDir : a_plan.zipDir;
    fs::create_directories(dir, ec);
    const auto zipPath = ZipPathFor(dir);
    const auto partZip = WithSuffix(zipPath, kPartSuffix);
    const auto count = a_plan.toRepack.size();
    RunLog log(a_plan.toolDir / kRunLogName);
    log.Line("repack into the zip " + Utf8(zipPath) + " for " + Utf8(a_plan.otherManager) + ": " +
             std::to_string(count) + " archives, " + GbText(FreeBytes(dir)) + " free, " +
             GbText(a_plan.estimatedBytes + a_plan.largestEstimate + kReserveBytes) + " needed");
    for (const auto& part : FilesEndingWith(dir, kPartSuffix)) fs::remove(part, ec);  // an interrupted run's
    ZipWriter zip(partZip);
    if (!zip.Ok()) {
        r.failed = count;
        r.messages.push_back("cannot write " + Utf8(partZip));
        log.Line(r.messages.back());
        return r;
    }
    Manifest zipped = ReadManifestAt(a_plan.toolDir / kZipManifest);
    std::map<std::wstring, fs::path> names;
    bool broken = false;  // a write into the zip failed: it cannot be finished
    for (std::size_t i = 0; i < count; ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& c = a_plan.toRepack[i];
        const auto name = Utf8(c.path.filename());
        Source src;
        if (!Identify(c.path, src)) {
            ++r.failed;
            r.messages.push_back(name + ": source file not found");
            log.Line(r.messages.back());
            continue;
        }
        src.real = zipPath;
        const auto estimate = c.info.EstimatedLz4Size();
        std::uint64_t free = 0;
        if (auto why = NoRoomFor(dir, 2 * estimate, free); !why.empty()) {  // the copy, then its bytes in the zip
            StopForSpace(r, log, dir, free, name + ": not started, " + why);
            break;
        }
        const auto copy = WithSuffix(dir / c.path.filename(), kPartSuffix);
        Repack::Stats stats;
        const auto err = Repack::Convert(c.path, copy, Repack::Target::kLz4, a_threads,
            [&](std::uint64_t d, std::uint64_t t) {
                if (a_progress) a_progress(i, count, name, d, t);
            },
            a_cancel, &stats);
        if (err == "cancelled") {
            fs::remove(copy, ec);
            r.cancelled = true;
            log.Line("cancelled during " + name);
            break;
        }
        if (!err.empty()) {
            fs::remove(copy, ec);
            if (stats.permanent) {
                // Fails the same way every time: not offered again until it changes.
                Remember(a_plan.toolDir, { { c.path.filename(), c.info.Identity(), err } });
                log.Line(name + ": not offered again until it changes");
            }
            ++r.failed;
            r.messages.push_back(name + ": " + err);
            log.Line(r.messages.back());
            continue;
        }
        const auto added = zip.Add(copy, name);
        fs::remove(copy, ec);
        if (!added.empty()) {
            r.failed += count - i;
            r.messages.push_back(name + ": " + added);
            log.Line(r.messages.back());
            broken = true;
            break;
        }
        const auto key = Lower(c.path.filename().wstring());
        zipped[key] = src;
        names[key] = c.path.filename();
        ++r.done;
        r.bytesBefore += stats.inFileBytes;
        r.bytesAfter += stats.outFileBytes;
        log.Line(name + ": " + GbText(stats.inFileBytes) + " -> " + GbText(stats.outFileBytes) + ", " +
                 std::to_string(stats.converted) + " entries re-encoded, into the zip; " + GbText(FreeBytes(dir)) + " free");
    }
    std::string finished = broken || !zip.Entries() ? std::string("nothing to keep") : zip.Finish();
    if (broken || !zip.Entries()) zip.Close();
    if (finished.empty()) finished = Move(partZip, zipPath, false);
    if (!finished.empty()) {
        fs::remove(partZip, ec);
        if (r.done && !broken) {  // the zip itself failed: its archives are not anywhere
            r.failed += r.done;
            r.messages.push_back(Utf8(zipPath.filename()) + ": " + finished);
            log.Line(r.messages.back());
        }
        if (broken) r.failed += r.done;
        r.done = 0;
        r.bytesBefore = r.bytesAfter = 0;
        return r;
    }
    WriteManifestAt(a_plan.toolDir / kZipManifest, zipped, names);
    r.zipFile = zipPath;
    log.Line("zip finished: " + Utf8(zipPath) + ", " + std::to_string(r.done) + " archives, " +
             GbText(fs::file_size(zipPath, ec)));
    return r;
}
}  // namespace

fs::path ZipPathFor(const fs::path& a_dir)
{
    std::error_code ec;
    for (int n = 1; n < 1000; ++n) {
        const auto p = a_dir / (std::wstring(kZipName) + (n == 1 ? std::wstring() : L" " + std::to_wstring(n)) + L".zip");
        if (!fs::exists(p, ec)) return p;
    }
    return a_dir / (std::wstring(kZipName) + L".zip");
}

void SetZip64From(std::uint64_t a_bytes) { g_zip64From = a_bytes; }

Report Apply(const Plan& a_plan, Mode a_mode, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel)
{
    if (a_mode == Mode::kZipCopies)
        return ApplyToZip(a_plan, a_threads, a_progress, a_cancel);
    if (a_mode == Mode::kVortexCopies) {
        // Every archive into our Vortex mod, the game's own first (the plan's order); nothing in Data changes.
        std::vector<Candidate> all = a_plan.toRepack;
        all.insert(all.end(), a_plan.toVortexMod.begin(), a_plan.toVortexMod.end());
        const ModTarget vortex{ a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, a_plan.toolDir / kRunLogName,
            "Vortex mod", false, a_plan.toolDir, a_plan.dataDir };
        auto r = ApplyToMod(all, vortex, 0, a_plan.Count(),
            a_plan.estimatedBytes + a_plan.vortexEstimatedBytes + kReserveBytes, a_threads, a_progress, a_cancel);
        r.vortexDone = r.done - r.updatedInPlace;
        return r;
    }
    if (VortexInPlace(a_mode)) {
        // The game's own archives as in replace mode (or into the backup folder), then the Vortex mods' in
        // their staging folder.
        const bool keep = KeepsInFolder(a_mode);  // the Vortex mods' originals
        Report r;
        if (!a_plan.toRepack.empty())
            r = ApplyInPlace(a_plan, KeepsGameInFolder(a_mode) ? a_mode : Mode::kReplace, a_threads, a_progress, a_cancel);
        if (a_plan.toVortexMod.empty() || r.cancelled || r.lowSpace)
            return r;
        std::vector<Candidate> inPlace, renewed;
        for (const auto& c : a_plan.toVortexMod) (c.refresh ? renewed : inPlace).push_back(c);
        if (!inPlace.empty())
            Merge(r, ApplyInPlaceMo2(a_plan, inPlace, a_plan.toRepack.size(), a_plan.Count(), a_threads, a_progress,
                         a_cancel, false, keep));
        if (renewed.empty() || r.cancelled || r.lowSpace)
            return r;
        const ModTarget vortex{ a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, a_plan.toolDir / kRunLogName,
            "Vortex mod", false, a_plan.toolDir, a_plan.dataDir };
        auto copies = ApplyToMod(renewed, vortex, a_plan.toRepack.size() + inPlace.size(), a_plan.Count(),
            EstimateOf(renewed) + kReserveBytes, a_threads, a_progress, a_cancel);
        copies.vortexDone = copies.done - copies.updatedInPlace;
        Merge(r, std::move(copies));
        return r;
    }
    if (a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace || KeepsInFolder(a_mode)) {
        // The game's own archives come first in the plan (BuildPlan), then the mods'.
        std::vector<Candidate> inPlace, toCopy;
        for (const auto& c : a_plan.toRepack)
            (c.refresh || (c.fromMod && a_mode == Mode::kMo2GameInPlace) ? toCopy : inPlace).push_back(c);
        Report r;
        if (!inPlace.empty())
            r = ApplyInPlaceMo2(a_plan, inPlace, 0, a_plan.toRepack.size(), a_threads, a_progress, a_cancel,
                KeepsGameInFolder(a_mode), KeepsInFolder(a_mode));
        if (toCopy.empty() || r.cancelled || r.lowSpace)
            return r;
        const ModTarget mo2{ a_plan.outputDir, a_plan.outputDir / kMo2Manifest, a_plan.outputDir / kMo2RunLog,
            "MO2 mod", true, a_plan.toolDir };
        auto copies = ApplyToMod(toCopy, mo2, inPlace.size(), a_plan.toRepack.size(), EstimateOf(toCopy) + kReserveBytes,
            a_threads, a_progress, a_cancel);
        if (copies.done) RecordGameVersion(a_plan.outputDir, GameVersionAt(a_plan.dataDir));
        Merge(r, std::move(copies));
        return r;
    }
    if (a_mode == Mode::kMo2Mod) {
        const ModTarget mo2{ a_plan.outputDir, a_plan.outputDir / kMo2Manifest, a_plan.outputDir / kMo2RunLog,
            "MO2 mod", true, a_plan.toolDir };
        auto r = ApplyToMod(a_plan.toRepack, mo2, 0, a_plan.toRepack.size(), a_plan.NeededBytes(a_mode), a_threads,
            a_progress, a_cancel);
        // With the mod enabled its copies hide originals in the game's Data
        // folder; the game version they were made with tells a game update.
        if (r.done) RecordGameVersion(a_plan.outputDir, GameVersionAt(a_plan.dataDir));
        return r;
    }
    Report r;
    if (!a_plan.toRepack.empty())
        r = ApplyInPlace(a_plan, a_mode, a_threads, a_progress, a_cancel);
    if (a_plan.toVortexMod.empty() || r.cancelled || r.lowSpace)
        return r;
    const ModTarget vortex{ a_plan.vortexModDir, a_plan.toolDir / kVortexManifest, a_plan.toolDir / kRunLogName,
        "Vortex mod", false, a_plan.toolDir, a_plan.dataDir };
    auto copies = ApplyToMod(a_plan.toVortexMod, vortex, a_plan.toRepack.size(), a_plan.Count(),
        a_plan.vortexEstimatedBytes + kReserveBytes, a_threads, a_progress, a_cancel);
    copies.vortexDone = copies.done - copies.updatedInPlace;
    Merge(r, std::move(copies));
    return r;
}

namespace
{
// A mod's archive repacked in place that left its recorded path: its mod folder
// renamed, or moved out of Overwrite with Create Mod. The file with the recorded
// fingerprint among the mod folders beside it, or beside Overwrite; empty when
// none. A restore can run outside MO2, so it looks on disk.
fs::path MovedTo(const fs::path& a_recorded, const Ba2::Fingerprint& a_id)
{
    const auto above = a_recorded.parent_path().parent_path();
    for (const auto& mods : { above, above / L"mods" }) {
        std::error_code ec;
        for (const auto& mod : fs::directory_iterator(mods, ec)) {
            const auto file = mod.path() / a_recorded.filename();
            if (const auto id = Ba2::Identify(file); id && *id == a_id) return file;
        }
    }
    return {};
}

// Converts back the archives a records list says were repacked in place:
// a_game, the game's own (repacked.txt) through a_dataDir, their zlib copies
// staged in the work folder (under MO2 a new file inside Data would land in
// Overwrite); otherwise the mods' (mods-repacked.txt) at their real paths.
// Only an archive still identical to the recorded copy is touched: an updated
// one (a mod update, Steam's file check) is left as it is.
void RestoreRecorded(const fs::path& a_dataDir, bool a_game, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel, Report& a_r, RunLog& a_log, const std::set<std::wstring>& a_skip)
{
    std::error_code ec;
    const auto toolDir = ToolDirFor(a_dataDir);
    const auto backupDir = BackupDirFor(a_dataDir);
    Manifest records = a_game ? ReadInstalled(toolDir) : ReadManifestAt(toolDir / kModsInstalledList);
    if (records.empty())
        return;
    const auto save = [&] {
        if (a_game) WriteInstalled(toolDir, records, NamesIn(a_dataDir));
        else WriteManifestAt(toolDir / kModsInstalledList, records, NamesOf(records));
    };
    const auto count = records.size();
    std::size_t i = 0;
    for (auto it = records.begin(); it != records.end(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            a_r.cancelled = true;
            a_log.Line("cancelled");
            break;
        }
        const auto& rec = it->second;
        const fs::path name = a_game ? fs::path(it->first) : rec.real.filename();
        auto target = a_game ? a_dataDir / it->first : rec.real;
        if (!a_game && !fs::exists(target, ec))
            if (auto moved = MovedTo(target, rec.id); !moved.empty()) target = std::move(moved);
        if (a_skip.count(PathKey(target))) {  // its kept original comes back once its drive is there again
            ++it;
            continue;
        }
        const auto stageDir = a_game ? WorkDirFor(a_dataDir) : target.parent_path();
        const auto label = Utf8(name);
        if (a_progress) a_progress(i, count, label, 0, 1);
        const auto now = Ba2::Identify(target);
        const auto info = now ? Ba2::Inspect(target) : std::nullopt;
        if (!now || *now != rec.id || !info || (info->codec != Ba2::Codec::kLz4 && info->codec != Ba2::Codec::kMixed)) {
            a_r.messages.push_back(label + (!now ? ": no longer installed, nothing to restore"
                                                 : ": changed since it was repacked, left as it is"));
            a_log.Line(a_r.messages.back());
            it = records.erase(it);
            save();
            continue;
        }
        const auto before = fs::file_size(target, ec);
        const auto backup = backupDir / name;
        bool useBackup = false;
        if (a_game && rec.backup.size != 0 && fs::exists(backup, ec)) {
            const auto backupInfo = Ba2::Inspect(backup);
            useBackup = backupInfo && backupInfo->Identity() == rec.backup && !backupInfo->IsRepacked() &&
                        backupInfo->codec != Ba2::Codec::kMixed;
        }
        std::string e;
        if (useBackup) {
            e = Move(backup, target, true);
        } else {
            fs::create_directories(stageDir, ec);  // a folder that does not exist reports no free space
            std::uint64_t free = 0;
            if (auto why = NoRoomFor(stageDir, before, free); !why.empty()) {
                StopForSpace(a_r, a_log, stageDir, free, label + ": not started, " + why);
                break;
            }
            const auto staged = stageDir / name;
            const auto part = WithSuffix(staged, kPartSuffix);
            const auto next = WithSuffix(staged, kNewSuffix);
            const bool linked = !a_game && LinkCount(target) > 1;  // Vortex's hard link: written back into it
            if (!a_game) WriteStaging(toolDir, staged);
            const auto err = Repack::Convert(target, part, Repack::Target::kZlib, a_threads,
                [&](std::uint64_t d, std::uint64_t t) {
                    if (a_progress) a_progress(i, count, label, d, t);
                },
                a_cancel);
            if (err == "cancelled") {
                fs::remove(part, ec);
                ClearStaging(toolDir, false);
                a_r.cancelled = true;
                a_log.Line("cancelled during " + label);
                break;
            }
            e = err;
            if (e.empty()) e = Move(part, next, false);
            bool unfinished = false;
            if (e.empty() && linked) {
                WriteStaging(toolDir, staged, target);
                bool started = false;
                e = Overwrite(next, target, started, true);
                unfinished = !e.empty() && started;
                if (unfinished) e += "; it is finished on the next start";
            } else if (e.empty()) {
                e = Move(next, target, true);
            }
            fs::remove(part, ec);
            if (!unfinished) {
                fs::remove(next, ec);
                ClearStaging(toolDir, false);
            }
        }
        if (!e.empty()) {
            ++a_r.failed;
            a_r.messages.push_back(label + ": " + e);
            a_log.Line(a_r.messages.back());
            ++it;
            continue;
        }
        if (!useBackup) ++a_r.converted;
        ++a_r.done;
        a_r.bytesBefore += before;
        a_r.bytesAfter += fs::file_size(target, ec);
        a_log.Line(label + (useBackup ? ": original put back" : ": converted back to zlib (no backup)") +
                   (a_game ? std::string() : " in " + Utf8(target.parent_path())));
        if (a_progress) a_progress(i, count, label, 1, 1);
        it = records.erase(it);
        save();
    }
    RemoveWorkDir(a_dataDir);
}
}  // namespace

namespace
{
// Puts back the originals kept in a backup folder (backups.txt) over the archives that are still the
// repacked copy made from them. An archive updated since keeps its update (its older original stays in
// the folder). a_skip receives the archives whose original may still come back but cannot now (the
// drive of the backup folder is not connected, or putting it back failed): the passes after this leave
// them alone instead of converting them. A kept original that is gone lets them convert it instead.
void PutBackKept(const fs::path& a_dataDir, const Progress& a_progress, const std::atomic<bool>* a_cancel,
    Report& a_r, RunLog& a_log, std::set<std::wstring>& a_skip)
{
    std::error_code ec;
    const auto toolDir = ToolDirFor(a_dataDir);
    auto list = ReadKept(toolDir);
    if (list.empty())
        return;
    a_log.Line("restore from the backup folder: " + std::to_string(list.size()) + " archives");
    Manifest installed = ReadInstalled(toolDir);
    Manifest modsInstalled = ReadManifestAt(toolDir / kModsInstalledList);
    std::set<fs::path> emptied;  // folders kept originals came from, and the backup folders above them
    const auto total = list.size();
    std::size_t i = 0;
    for (auto it = list.begin(); it != list.end(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            a_r.cancelled = true;
            a_log.Line("cancelled");
            break;
        }
        auto rec = it->second;
        // A mod's archive whose mod folder was renamed, or moved out of Overwrite with Create Mod.
        if (!fs::exists(rec.real, ec))
            if (auto moved = MovedTo(rec.real, rec.id); !moved.empty()) rec.real = std::move(moved);
        const auto name = Utf8(rec.real.filename());
        const bool game = InGameData(rec.real, a_dataDir);
        const auto folderOf = [&] {  // the backup folder itself: above a mod's folder in it
            return game ? rec.backup.parent_path() : rec.backup.parent_path().parent_path();
        };
        auto note = [&](const std::string& a_text) {
            a_r.messages.push_back(name + ": " + a_text);
            a_log.Line(a_r.messages.back());
        };
        if (a_progress) a_progress(i, total, name, 0, 1);
        const auto now = Ba2::Identify(rec.real);
        if (!now || *now != rec.id) {
            const auto spare = Ba2::Identify(rec.backup);
            if (now && spare && *spare == *now) {  // never replaced (an interrupted run): the spare copy goes
                fs::remove(rec.backup, ec);
                emptied.insert(rec.backup.parent_path());
                emptied.insert(folderOf());
            } else {
                note(std::string(!now ? "no longer installed, nothing to restore" : "changed since it was repacked, left as it is") +
                     (spare ? "; the older original is kept as " + Utf8(rec.backup) : std::string()));
            }
            it = list.erase(it);
            WriteKept(toolDir, list);
            continue;
        }
        if (!fs::exists(rec.backup, ec)) {
            if (!fs::exists(rec.backup.root_path(), ec)) {  // a drive that is not connected now
                ++a_r.failed;
                note("its original is on drive " + Utf8(rec.backup.root_name()) + ", which is not connected: connect it "
                     "and restore again");
                a_skip.insert(PathKey(rec.real));
                ++it;
                continue;
            }
            note("its original is gone from " + Utf8(rec.backup.parent_path()) + "; converted back to zlib instead");
            it = list.erase(it);
            WriteKept(toolDir, list);
            continue;
        }
        const auto kept = Ba2::Inspect(rec.backup);
        if (!kept || kept->IsRepacked() || kept->codec == Ba2::Codec::kMixed) {
            note("the file kept as its original (" + Utf8(rec.backup) + ") is not one; converted back to zlib instead");
            it = list.erase(it);
            WriteKept(toolDir, list);
            continue;
        }
        const auto before = fs::file_size(rec.real, ec);
        std::string err;
        if (LinkCount(rec.real) > 1) {
            // Vortex deploys it as a hard link: the original's bytes go back into the file, which keeps its
            // identity. A complete copy beside it first, so an interrupted write is finished on the next start.
            const auto next = WithSuffix(rec.real, kNewSuffix);
            std::uint64_t free = 0;
            if (auto why = NoRoomFor(rec.real.parent_path(), kept->fileSize, free); !why.empty()) {
                StopForSpace(a_r, a_log, rec.real.parent_path(), free, name + ": not started, " + why);
                break;
            }
            WriteStaging(toolDir, rec.real);
            if (!CopyFileW(rec.backup.c_str(), next.c_str(), FALSE) || !FlushFile(next)) {
                err = "could not copy the original back: " + Win32Error(GetLastError());
                fs::remove(next, ec);
                ClearStaging(toolDir, false);
            } else {
                WriteStaging(toolDir, rec.real, rec.real);
                bool started = false;
                err = Overwrite(next, rec.real, started, true);
                if (!err.empty() && started) {
                    err += "; it is finished on the next start";
                } else {
                    fs::remove(next, ec);
                    ClearStaging(toolDir, false);
                }
            }
            if (err.empty()) fs::remove(rec.backup, ec);
        } else if (SameVolume(rec.backup, rec.real)) {
            err = Move(rec.backup, rec.real, true);  // one rename: the original or the repacked file, never neither
        } else {
            // A backup folder on another drive: a complete copy beside the archive (a game archive's in the
            // work folder: under MO2 a new file in Data would land in Overwrite), then one rename onto it.
            const auto stage = game ? WorkDirFor(a_dataDir) / (rec.real.filename().wstring() + kNewSuffix)
                                    : WithSuffix(rec.real, kNewSuffix);
            fs::create_directories(stage.parent_path(), ec);
            std::uint64_t free = 0;
            if (auto why = NoRoomFor(stage.parent_path(), kept->fileSize, free); !why.empty()) {
                StopForSpace(a_r, a_log, stage.parent_path(), free, name + ": not started, " + why);
                break;
            }
            if (!game) WriteStaging(toolDir, rec.real);  // an interrupted copy beside it is discarded
            if (!CopyFileW(rec.backup.c_str(), stage.c_str(), FALSE) || !FlushFile(stage))
                err = "could not copy the original back: " + Win32Error(GetLastError());
            else
                err = Move(stage, rec.real, true);
            if (!err.empty()) fs::remove(stage, ec);
            if (!game) ClearStaging(toolDir, false);
            if (err.empty()) fs::remove(rec.backup, ec);
        }
        if (!err.empty()) {
            ++a_r.failed;
            note(err);
            a_skip.insert(PathKey(rec.real));
            ++it;
            continue;
        }
        if (a_progress) a_progress(i, total, name, 1, 1);
        ++a_r.done;
        a_r.bytesBefore += before;
        a_r.bytesAfter += fs::file_size(rec.real, ec);
        a_log.Line(name + ": original put back from " + Utf8(rec.backup.parent_path()));
        emptied.insert(rec.backup.parent_path());
        emptied.insert(folderOf());
        // No longer repacked: the records that would convert it back go too.
        const auto byName = Lower(rec.real.filename().wstring());
        if (game && installed.erase(byName))
            WriteInstalled(toolDir, installed, NamesIn(a_dataDir));
        if (const auto m = modsInstalled.find(byName);
            !game && m != modsInstalled.end() && (PathKey(m->second.real) == PathKey(rec.real) ||
                                                     PathKey(m->second.real) == PathKey(it->second.real))) {
            modsInstalled.erase(m);
            WriteManifestAt(toolDir / kModsInstalledList, modsInstalled, NamesOf(modsInstalled));
        }
        it = list.erase(it);
        WriteKept(toolDir, list);
    }
    RemoveWorkDir(a_dataDir);
    // Folders left empty: a mod's folder in the backup folder, then the backup folder itself (deepest first).
    for (auto dir = emptied.rbegin(); dir != emptied.rend(); ++dir)
        if (dir->has_relative_path() && fs::is_empty(*dir, ec)) fs::remove(*dir, ec);
}
}  // namespace

std::size_t RepackedInPlaceUnderMo2(const fs::path& a_dataDir)
{
    const auto toolDir = ToolDirFor(a_dataDir);
    return ReadInstalled(toolDir).size() + ReadManifestAt(toolDir / kModsInstalledList).size() + ReadKept(toolDir).size();
}

Report Restore(const fs::path& a_dataDir, unsigned a_threads, const Progress& a_progress,
    const std::atomic<bool>* a_cancel, const fs::path& a_mo2Mod)
{
    Report r;
    for (auto& note : Recover(a_dataDir)) r.messages.push_back(std::move(note));
    std::error_code ec;
    const auto backupDir = BackupDirFor(a_dataDir);

    RunLog log(RunLogFor(a_dataDir, a_mo2Mod));
    log.Line(std::string(a_mo2Mod.empty() ? "restore" : "restore under Mod Organizer") + ": " +
             GbText(FreeBytes(a_dataDir)) + " free");
    for (const auto& note : r.messages) log.Line("recovery: " + note);
    // Originals kept in a backup folder first: every pass below would convert those archives instead.
    std::set<std::wstring> waiting;
    PutBackKept(a_dataDir, a_progress, a_cancel, r, log, waiting);
    if (r.cancelled || r.lowSpace)
        return r;
    if (!a_mo2Mod.empty()) {
        // The virtual Data folder also shows the mods' archives and our copies:
        // only what the records name is converted back, then the copies go.
        RestoreRecorded(a_dataDir, true, a_threads, a_progress, a_cancel, r, log, waiting);
        if (!r.cancelled && !r.lowSpace)
            RestoreRecorded(a_dataDir, false, a_threads, a_progress, a_cancel, r, log, waiting);
        if (!r.cancelled && !r.lowSpace && fs::exists(a_mo2Mod, ec)) {
            auto copies = RestoreMo2(a_mo2Mod);
            if (copies.done)
                r.messages.push_back(std::to_string(copies.done) + (copies.done == 1 ? " repacked copy" : " repacked copies") +
                                     " removed from the mod \"" + Utf8(Mo2Env::kModName) + "\"");
            copies.done = 0;  // removed, not restored: not counted as restored archives
            Merge(r, std::move(copies));
        }
        if (r.converted)
            r.messages.push_back(std::to_string(r.converted) + " archives had no backup (the originals were replaced) "
                "and were converted back to zlib: every file inside is the same, the archive files are not "
                "byte-identical to the originals");
        return r;
    }
    Manifest installed = ReadInstalled(ToolDirFor(a_dataDir));
    const auto installedCount = installed.size();
    const Manifest modsInstalled = ReadManifestAt(ToolDirFor(a_dataDir) / kModsInstalledList);
    // Copies in our Vortex mod that Vortex deploys into Data: converted back in that file, so nothing the
    // game or a tool reads stays repacked; the mod itself is the player's to remove in Vortex.
    const Manifest vortexCopies = ReadManifestAt(ToolDirFor(a_dataDir) / kVortexManifest);
    const auto vortexModDir = vortexCopies.empty() ? fs::path() : ReadVortexDeployment(a_dataDir).staging / Mo2Env::kModName;
    std::vector<fs::path> ourCopies;  // their files in our Vortex mod
    std::vector<fs::path> repacked;
    for (const auto& path : ArchiveFilesIn(a_dataDir)) {
        // Only an archive that is still repacked is touched: a newer version
        // installed since (a mod update) is never overwritten by an old backup.
        const auto info = Ba2::Inspect(path);
        if (!info || (info->codec != Ba2::Codec::kLz4 && info->codec != Ba2::Codec::kMixed))
            continue;
        // A link a mod manager deployed (our Vortex mod's copy): undone in the
        // mod manager, never by replacing the link here.
        if (fs::is_symlink(fs::symlink_status(path, ec)) || LinkCount(path) > 1) {
            const auto copy = vortexModDir / path.filename();
            if (!vortexModDir.empty() && vortexCopies.count(Lower(path.filename().wstring())) && fs::exists(copy, ec) &&
                fs::equivalent(fs::canonical(path, ec), copy, ec)) {
                ourCopies.push_back(copy);  // our Vortex mod's copy: converted back below
            } else if (!modsInstalled.count(Lower(path.filename().wstring()))) {  // else restored at its staging path below
                r.messages.push_back(Utf8(path.filename()) + ": left as it is, a mod manager deploys it as a link; "
                                     "disable that mod there");
                log.Line(r.messages.back());
            }
            continue;
        }
        if (waiting.count(PathKey(path)))  // its kept original comes back once its drive is there again
            continue;
        repacked.push_back(path);
    }
    for (std::size_t i = 0; i < repacked.size(); ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& path = repacked[i];
        const auto name = Utf8(path.filename());
        if (a_progress) a_progress(i, repacked.size(), name, 0, 1);
        const auto before = fs::file_size(path, ec);
        const auto backup = backupDir / path.filename();
        // A backup is only put back over the very copy that was made from it
        // (repacked.txt records both): never over a later version repacked
        // without a backup, and never one that is not in the game's form.
        bool useBackup = false;
        if (const auto rec = installed.find(Lower(path.filename().wstring()));
            rec != installed.end() && rec->second.backup.size != 0 && fs::exists(backup, ec)) {
            const auto now = Ba2::Identify(path);
            const auto backupInfo = Ba2::Inspect(backup);
            useBackup = now && *now == rec->second.id && backupInfo && backupInfo->Identity() == rec->second.backup &&
                        !backupInfo->IsRepacked() && backupInfo->codec != Ba2::Codec::kMixed;
        }
        if (useBackup) {
            if (auto e = Move(backup, path, true); !e.empty()) {
                ++r.failed;
                r.messages.push_back(name + ": " + e);
                log.Line(r.messages.back());
                continue;
            }
            log.Line(name + ": original put back");
        } else {
            // No usable backup (the originals were replaced): convert the LZ4
            // entries back to zlib. The zlib copy is no larger than the LZ4
            // archive it replaces.
            std::uint64_t free = 0;
            if (auto why = NoRoomFor(a_dataDir, before, free); !why.empty()) {
                StopForSpace(r, log, a_dataDir, free, name + ": not started, " + why);
                break;
            }
            const auto part = WithSuffix(path, kPartSuffix);
            const auto next = WithSuffix(path, kNewSuffix);
            const auto err = Repack::Convert(path, part, Repack::Target::kZlib, a_threads,
                [&](std::uint64_t d, std::uint64_t t) {
                    if (a_progress) a_progress(i, repacked.size(), name, d, t);
                },
                a_cancel);
            if (err == "cancelled") {
                r.cancelled = true;
                log.Line("cancelled during " + name);
                break;
            }
            std::string e = err;
            if (e.empty()) e = Move(part, next, false);
            if (e.empty()) e = Move(next, path, true);
            if (!e.empty()) {
                fs::remove(part, ec);
                fs::remove(next, ec);
                if (auto why = NoRoomFor(a_dataDir, before, free); !why.empty()) {
                    StopForSpace(r, log, a_dataDir, free, name + ": not restored, " + why);
                    break;
                }
                ++r.failed;
                r.messages.push_back(name + ": " + e);
                log.Line(r.messages.back());
                continue;
            }
            ++r.converted;
            log.Line(name + ": converted back to zlib (no backup), " + GbText(FreeBytes(a_dataDir)) + " free");
        }
        if (a_progress) a_progress(i, repacked.size(), name, 1, 1);
        ++r.done;
        r.bytesBefore += before;
        r.bytesAfter += fs::file_size(path, ec);
        installed.erase(Lower(path.filename().wstring()));
    }
    if (installed.size() != installedCount)
        WriteInstalled(ToolDirFor(a_dataDir), installed, NamesIn(a_dataDir));
    // Mod archives repacked in place under MO2: at their real paths, from here too.
    if (!r.cancelled && !r.lowSpace)
        RestoreRecorded(a_dataDir, false, a_threads, a_progress, a_cancel, r, log, waiting);

    // Our Vortex mod's deployed copies: the zlib bytes written into the same file, its times kept, so Vortex
    // keeps its link and sees no change. An interrupted write is finished on the next start (staging marker).
    const auto toolDir = ToolDirFor(a_dataDir);
    for (std::size_t i = 0; i < ourCopies.size() && !r.cancelled && !r.lowSpace; ++i) {
        if (a_cancel && a_cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            log.Line("cancelled");
            break;
        }
        const auto& copy = ourCopies[i];
        const auto name = Utf8(copy.filename());
        if (a_progress) a_progress(i, ourCopies.size(), name, 0, 1);
        const auto before = fs::file_size(copy, ec);
        std::uint64_t free = 0;
        if (auto why = NoRoomFor(copy.parent_path(), before, free); !why.empty()) {
            StopForSpace(r, log, copy.parent_path(), free, name + ": not started, " + why);
            break;
        }
        const auto part = WithSuffix(copy, kPartSuffix);
        const auto next = WithSuffix(copy, kNewSuffix);
        WriteStaging(toolDir, copy);
        const auto err = Repack::Convert(copy, part, Repack::Target::kZlib, a_threads,
            [&](std::uint64_t d, std::uint64_t t) {
                if (a_progress) a_progress(i, ourCopies.size(), name, d, t);
            },
            a_cancel);
        if (err == "cancelled") {
            fs::remove(part, ec);
            ClearStaging(toolDir, false);
            r.cancelled = true;
            log.Line("cancelled during " + name);
            break;
        }
        std::string e = err;
        if (e.empty()) e = Move(part, next, false);
        bool unfinished = false;
        if (e.empty()) {
            WriteStaging(toolDir, copy, copy);
            bool started = false;
            e = Overwrite(next, copy, started, true);
            unfinished = !e.empty() && started;
            if (unfinished) e += "; it is finished on the next start";
        }
        fs::remove(part, ec);
        if (!unfinished) {
            fs::remove(next, ec);
            ClearStaging(toolDir, false);
        }
        if (!e.empty()) {
            ++r.failed;
            r.messages.push_back(name + ": " + e);
            log.Line(r.messages.back());
            continue;
        }
        ++r.done;
        ++r.converted;
        ++r.vortexCopies;
        r.bytesBefore += before;
        r.bytesAfter += fs::file_size(copy, ec);
        log.Line(name + ": converted back to zlib in the Vortex mod \"" + Utf8(Mo2Env::kModName) + "\" (a copy Vortex deploys)");
        if (a_progress) a_progress(i, ourCopies.size(), name, 1, 1);
    }

    // Leftover backups are never forced back over newer files.
    for (const auto& backup : ArchiveFilesIn(backupDir)) {
        const auto target = a_dataDir / backup.filename();
        r.messages.push_back(Utf8(backup.filename()) +
            (fs::exists(target, ec) ? ": backup kept, the archive was updated after repacking"
                                    : ": backup kept, the archive is no longer installed"));
    }
    if (r.converted)
        r.messages.push_back(std::to_string(r.converted) + " archives had no backup (the originals were replaced) and "
            "were converted back to zlib: every file inside is the same, the archive files are not byte-identical to "
            "the originals");
    if (fs::is_empty(backupDir, ec))
        fs::remove(backupDir, ec);
    if (!vortexCopies.empty()) {
        r.vortexModLeft = true;
        r.messages.push_back("archives of your Vortex mods were repacked into the Vortex mod \"" +
            Utf8(Mo2Env::kModName) + "\": remove that mod in Vortex and deploy, before you remove Faster Archives");
        log.Line(r.messages.back());
    }
    return r;
}

Report RestoreMo2(const fs::path& a_outputDir)
{
    Report r;
    std::error_code ec;
    const auto manifest = ReadManifest(a_outputDir);
    for (const auto& path : ArchiveFilesIn(a_outputDir)) {
        if (!manifest.count(Lower(path.filename().wstring()))) {
            r.messages.push_back(Utf8(path.filename()) + ": kept, not created by Faster Archives");
            continue;
        }
        r.bytesBefore += fs::file_size(path, ec);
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

void SetRealPathProbe(fs::path (*a_probe)(const fs::path&)) { g_realPath = a_probe ? a_probe : Mo2Env::RealPath; }
void SetVolumeProbe(std::wstring (*a_probe)(const fs::path&)) { g_volumeOf = a_probe; }

namespace
{
constexpr const char* kVortexParagraph = "Archives that Vortex deploys from your mods were not changed.";

std::string VortexParagraph(const Plan& a_plan)
{
    return std::string("\r\n") + kVortexParagraph + " Faster Archives repacked copies\r\n" +
           "of them into the Vortex mod \"" + Utf8(Mo2Env::kModName) + "\"" +
           (a_plan.vortexModDir.empty() ? std::string(".") : ":\r\n  " + Utf8(a_plan.vortexModDir)) + "\r\n" +
           "To undo, disable or remove that mod in Vortex and deploy. Do that BEFORE you remove\r\n" +
           "Faster Archives: the game cannot read the repacked copies without it.\r\n" +
           "When one of those mods is updated, Faster Archives repacks its archives again on the\r\n" +
           "next start.\r\n";
}
}  // namespace

namespace
{
// Where the originals are kept (kBackup into a folder the player chose, KeepsInFolder). a_gameToo: also
// the game's own; otherwise those were replaced and are converted back on restore.
std::string KeptParagraph(const Plan& a_plan, bool a_gameToo = true)
{
    return std::string(a_gameToo ? "Your original archives are in\r\n  " : "The originals of your mods' archives are in\r\n  ") +
           Utf8(a_plan.backupDir) + "\r\n" +
           (a_gameToo ? "(the game's own at the top, those of each mod in a folder named after the mod).\r\n"
                      : "(in a folder named after each mod). The game's own archives were replaced, not backed\r\n"
                        "up: restoring converts them back to zlib, every file inside identical.\r\n") +
           "Restoring puts each of them back where it came from, also from another drive; every\r\n" +
           "one is listed with both places in\r\n  " + Utf8(a_plan.toolDir / kKeptList) + "\r\n" +
           "Keep that folder, and its drive connected, until you have restored. Without it,\r\n" +
           "restoring converts the repacked archives back to zlib instead: every file inside is\r\n" +
           "identical, but the archive files are not byte-identical to the originals.\r\n";
}

fs::path g_restoreTool;  // the running repack tool, set by it

// Restore archives.cmd in a_toolDir and the copy of a_tool it runs. Under MO2 (a_mo2Mod) the tool finds
// the Faster Archives folder beside the mods folder from it.
void WriteRestoreScriptIn(const fs::path& a_toolDir, const fs::path& a_tool, const fs::path& a_dataDir,
    const fs::path& a_mo2Mod)
{
    std::error_code ec;
    fs::create_directories(a_toolDir, ec);
    const auto copy = a_toolDir / L"FasterArchivesTool.exe";
    if (!fs::equivalent(a_tool, copy, ec))  // never over itself when restoring from the copy
        fs::copy_file(a_tool, copy, fs::copy_options::overwrite_existing, ec);
    std::ofstream out(a_toolDir / L"Restore archives.cmd", std::ios::binary | std::ios::trunc);
    out << "@echo off\r\n"
        << "chcp 65001 >nul\r\n"
        << "rem Faster Archives: puts your original archives back. Close the game first.\r\n"
        << "rem See \"How to restore.txt\" in this folder.\r\n"
        << "\"" << Utf8(copy) << "\" --restore \"" << Utf8(a_dataDir) << "\" --gui";
    if (!a_mo2Mod.empty())
        out << " --mo2-mod \"" << Utf8(a_mo2Mod) << "\"";
    out << "\r\n";
}

// Restore archives.cmd and the tool copy it runs: written with every repack,
// so they match the version that made the archives.
void WriteRestoreScript(const Plan& a_plan, Mode /*a_mode*/)
{
    if (g_restoreTool.empty())
        return;
    WriteRestoreScriptIn(a_plan.toolDir, g_restoreTool, a_plan.dataDir, a_plan.outputDir);
}
}  // namespace

void SetRestoreTool(const fs::path& a_tool) { g_restoreTool = a_tool; }
fs::path RestoreToolFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / L"FasterArchivesTool.exe"; }
fs::path RestoreScriptFor(const fs::path& a_dataDir) { return ToolDirFor(a_dataDir) / L"Restore archives.cmd"; }

void WriteRestoreInstructions(const Plan& a_plan, Mode a_mode, const std::string& a_restoreCommand)
{
    std::error_code ec;
    if (a_mode == Mode::kZipCopies) {  // nothing in the game folder changes: no restore script
        fs::create_directories(a_plan.toolDir, ec);
        std::ofstream out(a_plan.toolDir / L"How to restore.txt", std::ios::binary | std::ios::trunc);
        out << "Faster Archives repacked copies of your archives into a zip, saved in\r\n  "
            << Utf8(a_plan.zipDir.empty() ? a_plan.toolDir : a_plan.zipDir) << "\r\n"
            << "Nothing in the game folder was changed.\r\n\r\n"
            << "Install the zip with " << Utf8(a_plan.otherManager) << " as a new mod and give it the highest\r\n"
            << "priority, so its archives win over the originals. You can delete the zip afterwards.\r\n\r\n"
            << "The game reads the repacked copies only with Faster Archives installed. To undo, disable or\r\n"
            << "remove that mod. Do that BEFORE you disable or uninstall Faster Archives, and whenever a\r\n"
            << "game update stops F4SE from loading.\r\n\r\n"
            << "When you update a mod, delete its archives from that mod: Faster Archives then offers the new\r\n"
            << "ones on the next start, in a new zip.\r\n\r\n"
            << "Modding tools that unpack archives themselves, such as xEdit, xLODGen, DynDOLOD,\r\n"
            << "Archive2, the Creation Kit and the previews in BodySlide and Outfit Studio, cannot read\r\n"
            << "the repacked copies: disable that mod while you run them.\r\n";
        return;
    }
    WriteRestoreScript(a_plan, a_mode);
    if (VortexInPlace(a_mode)) {
        const bool kept = KeepsInFolder(a_mode);
        fs::create_directories(a_plan.toolDir, ec);
        std::ofstream out(a_plan.toolDir / L"How to restore.txt", std::ios::binary | std::ios::trunc);
        out << (kept ? "Faster Archives repacked archives in place, keeping the originals in a backup folder:\r\n"
                     : "Faster Archives repacked archives in place, replacing the originals:\r\n")
            << "  - the game's own archives in\r\n    " << Utf8(a_plan.dataDir) << "\r\n"
            << "  - archives of your Vortex mods in Vortex's staging folder, each listed with its place in\r\n    "
            << Utf8(a_plan.toolDir / kModsInstalledList) << "\r\n\r\n"
            << "Repacked archives are LZ4 archives. The game itself only reads zlib archives, so it needs\r\n"
            << "Faster Archives to read them. Restore them BEFORE you disable or uninstall Faster Archives,\r\n"
            << "and whenever a game update stops F4SE from loading: otherwise textures and models from\r\n"
            << "them are missing and the game can crash.\r\n\r\n"
            << "To restore, double-click \"Restore archives.cmd\" in this folder (close the game first). It\r\n"
            << "works without the game, also when F4SE does not start or Faster Archives is removed.\r\n"
            << "Or use either:\r\n"
            << "  1. In Data\\F4SE\\Plugins\\FasterArchives.ini set  bRestoreArchives=1\r\n"
            << "     and start the game once through F4SE. The archives are restored before loading.\r\n"
            << "  2. Without the game (also when F4SE does not start), run:\r\n     " << a_restoreCommand << "\r\n"
            << "     It finds the archives in Vortex's staging folder too.\r\n\r\n"
            << "Modding tools that unpack archives themselves, such as xEdit, xLODGen, DynDOLOD,\r\n"
            << "Archive2, the Creation Kit and the previews in BodySlide and Outfit Studio, cannot read\r\n"
            << "repacked archives or repacked geometry files (the .csg files behind precombines) either:\r\n"
            << "restore first when you need them on these files.\r\n\r\n";
        if (kept)
            out << KeptParagraph(a_plan, KeepsGameInFolder(a_mode));
        else
            out << "The originals were replaced, not backed up. Restoring converts the repacked archives back\r\n"
                << "to zlib: every file inside is identical to the original, but the archive files are not\r\n"
                << "byte-identical to the originals. Tools that check or patch the exact original files (for\r\n"
                << "example downgrade patchers, or a modlist installer checking its files) will not accept them.\r\n"
                << "Reinstalling a mod in Vortex also restores that mod's original archives.\r\n";
        if (!kept && IsSteamManaged(a_plan.dataDir))
            out << "Steam > Fallout 4 > Properties > Installed Files > Verify integrity of game files\r\n"
                << "restores Bethesda's original base game archives, unless you have downgraded the game:\r\n"
                << "Steam would update it to the current version.\r\n";
        out << "\r\nWhen a mod or game update puts an original archive back, Faster Archives offers to\r\n"
            << "repack it on the next start.\r\n";
        return;
    }
    if (a_mode == Mode::kMo2GameInPlace || a_mode == Mode::kMo2InPlace || a_mode == Mode::kMo2InPlaceBackup ||
        a_mode == Mode::kMo2ModsBackup) {
        const bool kept = KeepsInFolder(a_mode);
        // Copies of the mods' archives (kMo2GameInPlace) keep their own instructions in the mod folder.
        if (a_mode == Mode::kMo2GameInPlace && SizesOf(a_plan, true).count)
            WriteRestoreInstructions(a_plan, Mode::kMo2Mod, a_restoreCommand);
        fs::create_directories(a_plan.toolDir, ec);
        std::ofstream out(a_plan.toolDir / L"How to restore.txt", std::ios::binary | std::ios::trunc);
        out << (kept ? "Faster Archives repacked archives in place under Mod Organizer, keeping the originals in a\r\n"
                       "backup folder:\r\n"
                     : "Faster Archives repacked archives in place under Mod Organizer, replacing the originals:\r\n")
            << "  - the game's own archives in\r\n    " << Utf8(a_plan.dataDir) << "\r\n";
        if (a_mode != Mode::kMo2GameInPlace)
            out << "  - archives in your mods' own folders, each listed with its place in\r\n    "
                << Utf8(a_plan.toolDir / kModsInstalledList) << "\r\n";
        out << "\r\n"
            << "Repacked archives are LZ4 archives. The game itself only reads zlib archives, so it needs\r\n"
            << "Faster Archives to read them. Restore them BEFORE you disable or uninstall Faster Archives,\r\n"
            << "and whenever a game update stops F4SE from loading: otherwise textures and models from\r\n"
            << "them are missing and the game can crash.\r\n\r\n"
            << "To restore, double-click \"Restore archives.cmd\" in this folder (close the game first). It\r\n"
            << "works without the game, also when F4SE does not start or Faster Archives is removed.\r\n"
            << "Or use either:\r\n"
            << "  1. In Data\\F4SE\\Plugins\\FasterArchives.ini set  bRestoreArchives=1\r\n"
            << "     and start the game once from Mod Organizer. The archives are restored before loading.\r\n"
            << "  2. Without the game (also when F4SE does not start), run:\r\n     " << a_restoreCommand << "\r\n"
            << "     It finds the archives in your mods' folders too.\r\n\r\n"
            << "Modding tools that unpack archives themselves, such as xEdit, xLODGen, DynDOLOD,\r\n"
            << "Archive2, the Creation Kit and the previews in BodySlide and Outfit Studio, cannot read\r\n"
            << "repacked archives or repacked geometry files (the .csg files behind precombines) either:\r\n"
            << "restore first when you need them on these files.\r\n\r\n";
        if (kept)
            out << KeptParagraph(a_plan, KeepsGameInFolder(a_mode));
        else
            out << "The originals were replaced, not backed up. Restoring converts the repacked archives back\r\n"
                << "to zlib: every file inside is identical to the original, but the archive files are not\r\n"
                << "byte-identical to the originals. Tools that check or patch the exact original files (for\r\n"
                << "example downgrade patchers, or a modlist installer checking its files) will not accept them.\r\n"
                << "Reinstalling a mod in Mod Organizer also restores that mod's original archives.\r\n";
        if (!kept && IsSteamManaged(a_plan.dataDir))
            out << "Steam > Fallout 4 > Properties > Installed Files > Verify integrity of game files\r\n"
                << "restores Bethesda's original base game archives, unless you have downgraded the game:\r\n"
                << "Steam would update it to the current version.\r\n";
        if (a_mode == Mode::kMo2GameInPlace && SizesOf(a_plan, true).count)
            out << "\r\nArchives from your mods were not changed: their repacked copies are in the mod\r\n  "
                << Utf8(a_plan.outputDir) << "\r\n"
                << "Keep it enabled and last in the mod list. To undo, disable or delete it in Mod Organizer,\r\n"
                << "BEFORE you remove Faster Archives.\r\n";
        out << "\r\nWhen a mod or game update puts an original archive back, Faster Archives offers to\r\n"
            << "repack it on the next start.\r\n";
        return;
    }
    if (a_mode == Mode::kVortexCopies) {
        fs::create_directories(a_plan.toolDir, ec);
        std::ofstream out(a_plan.toolDir / L"How to restore.txt", std::ios::binary | std::ios::trunc);
        out << "Faster Archives repacked copies of your archives, the game's own too, into the Vortex mod\r\n"
            << "\"" << Utf8(Mo2Env::kModName) << "\"" << (a_plan.vortexModDir.empty() ? std::string() : ":\r\n  " + Utf8(a_plan.vortexModDir))
            << "\r\n\r\n"
            << "Nothing in the game folder was changed. When Vortex deploys the copies over the game's own\r\n"
            << "archives it keeps the originals (as .vortex_backup files) and puts them back when the mod\r\n"
            << "is removed or purged.\r\n\r\n"
            << "The game reads the repacked copies only with Faster Archives installed. To undo, remove that\r\n"
            << "mod in Vortex and deploy. Do that BEFORE you disable or uninstall Faster Archives, and\r\n"
            << "whenever a game update stops F4SE from loading.\r\n\r\n"
            << "Modding tools that unpack archives themselves, such as xEdit, xLODGen, DynDOLOD,\r\n"
            << "Archive2, the Creation Kit and the previews in BodySlide and Outfit Studio, cannot read\r\n"
            << "the repacked copies: disable that mod and deploy while you run them.\r\n\r\n"
            << "When a mod or game update changes an archive, Faster Archives repacks its copy again on the\r\n"
            << "next start.\r\n";
        return;
    }
    if (a_mode == Mode::kMo2Mod) {
        fs::create_directories(a_plan.outputDir, ec);
        std::ofstream out(a_plan.outputDir / kMo2Instructions, std::ios::binary | std::ios::trunc);
        out << "This mod holds copies of your archives repacked into LZ4 by Faster Archives. The\r\n"
            << "original files in your other mods and in the game folder were not changed.\r\n\r\n"
            << "Keep this mod enabled and LAST in the mod list (it must override the original\r\n"
            << "archives) while Faster Archives is installed. The game itself cannot read LZ4 archives:\r\n"
            << "Faster Archives decodes them.\r\n\r\n"
            << "To undo: disable or delete this mod in Mod Organizer. Do that BEFORE you disable or\r\n"
            << "uninstall Faster Archives, and whenever a game update stops F4SE from loading.\r\n\r\n"
            << "Modding tools that unpack archives themselves, such as xEdit, xLODGen, DynDOLOD,\r\n"
            << "Archive2, the Creation Kit and the previews in BodySlide and Outfit Studio, cannot\r\n"
            << "read these copies: disable this mod while you run them.\r\n\r\n"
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
        << "Repacked archives are LZ4 archives. The game itself only reads zlib archives, so it needs\r\n"
        << "Faster Archives to read them. Restore them BEFORE you disable or uninstall Faster Archives,\r\n"
        << "and whenever a game update stops F4SE from loading: otherwise textures and models from\r\n"
        << "them are missing and the game can crash.\r\n\r\n"
        << "To restore, double-click \"Restore archives.cmd\" in this folder (close the game first). It\r\n"
        << "works without the game, also when F4SE does not start or Faster Archives is removed.\r\n"
        << "Or use either:\r\n"
        << "  1. In Data\\F4SE\\Plugins\\FasterArchives.ini set  bRestoreArchives=1\r\n"
        << "     and start the game once through F4SE. The archives are restored before loading.\r\n"
        << "  2. Without the game (also when F4SE does not start), run:\r\n     " << a_restoreCommand << "\r\n\r\n"
        << "Modding tools that unpack archives themselves, such as xEdit, xLODGen, DynDOLOD,\r\n"
        << "Archive2, the Creation Kit and the previews in BodySlide and Outfit Studio, cannot read\r\n"
        << "repacked archives or repacked geometry files (the .csg files behind precombines) either:\r\n"
        << "restore first when you need them on these files.\r\n\r\n";
    const bool steam = IsSteamManaged(a_plan.dataDir);
    if (a_mode == Mode::kBackup && a_plan.CustomBackup()) {
        out << "Your original archives are in\r\n  " << Utf8(a_plan.backupDir) << "\r\n"
            << "Restoring puts them back, also from another drive; each is listed with both places in\r\n  "
            << Utf8(a_plan.toolDir / kKeptList) << "\r\n"
            << "Copying them back into the Data folder (replacing the repacked files) also works. Keep that\r\n"
            << "folder, and its drive connected, until you have restored.\r\n";
    } else if (a_mode == Mode::kBackup) {
        out << "Your original archives are in\r\n  " << Utf8(a_plan.backupDir) << "\r\n"
            << "Restoring puts them back. Copying them back into the Data folder (replacing the repacked\r\n"
            << "files) also works. The backup folder is inside the game folder: uninstalling the game\r\n"
            << "deletes it too.\r\n";
    } else {
        out << "The original archives were replaced, not backed up. Restoring converts the repacked\r\n"
            << "archives back to zlib: every file inside is identical to the original, but the archive\r\n"
            << "files are not byte-identical to Bethesda's. Tools that check or patch the exact original\r\n"
            << "files (for example downgrade patchers) will not accept them.\r\n"
            << "Reinstalling a mod in your mod manager also restores that mod's original archives.\r\n";
        if (steam)
            out << "Steam > Fallout 4 > Properties > Installed Files > Verify integrity of game files\r\n"
                << "restores Bethesda's original base game archives.\r\n";
    }
    if (vortexMod)
        out << VortexParagraph(a_plan);
    if (steam)
        out << "\r\nSteam: Steam does not check game files on its own. Verify integrity of game files,\r\n"
            << "or a game update that changes an archive, downloads Steam's original of that archive\r\n"
            << "again (repacked archives count as modified). The game reads that original as always, and\r\n"
            << "Faster Archives offers to repack it on the next start.\r\n";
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
    const auto old = a_dataDir.parent_path() / L"Faster Archives";
    if (a_toolDir.empty() || FolderKey(old) == FolderKey(a_toolDir))
        return notes;
    // What Root Builder took out of the game folder: the files themselves. In the game folder there are then
    // only its copies of them, made when the program that runs now started; it deletes them when that closes.
    const auto swept = a_overwriteDir.empty() ? fs::path() : a_overwriteDir / L"Root" / L"Faster Archives";
    const bool fromSwept = !swept.empty() && fs::is_directory(swept, ec);
    if (!fromSwept && !fs::is_directory(old, ec))
        return notes;
    std::size_t moved = 0;
    bool backupsMoved = false;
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
            const auto target = a_toolDir / rel;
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
            backupsMoved = backupsMoved || backup;
        }
    };
    if (fromSwept) bring(swept, true);
    bring(old, false);
    if (moved)
        notes.push_back(std::format("moved {} files into {} from {}{}", moved, Utf8(a_toolDir), Utf8(old),
            fromSwept ? " and from " + Utf8(swept) + " (Root Builder had moved them there)" : std::string()));

    // The paths written into the moved files follow.
    const auto oldU8 = Utf8(old), newU8 = Utf8(a_toolDir);
    const auto help = a_toolDir / L"How to restore.txt";
    if (backupsMoved) {
        for (const auto& file : { a_toolDir / kKeptList, a_toolDir / kIntentName, help })
            ReplaceInFile(file, oldU8 + "\\Backup\\", newU8 + "\\Backup\\");
        ReplaceInFile(help, oldU8 + "\\Backup\r\n", newU8 + "\\Backup\r\n");
    }
    for (const auto* name : { kKeptList, kModsInstalledList })
        ReplaceInFile(help, oldU8 + "\\" + Utf8(name) + "\r\n", newU8 + "\\" + Utf8(name) + "\r\n");
    ReplaceInFile(help, oldU8 + "\\FasterArchivesTool.exe\"", newU8 + "\\FasterArchivesTool.exe\"");
    if (!a_mo2Mod.empty()) {
        // The restore command line finds the folder from the mod folder.
        const auto data = "--restore \"" + Utf8(a_dataDir) + "\"";
        std::string text;
        if (std::ifstream in{ help, std::ios::binary })
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (text.find("--mo2-mod") == std::string::npos)
            ReplaceInFile(help, data + "\r\n", data + " --gui --mo2-mod \"" + Utf8(a_mo2Mod) + "\"\r\n");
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
