#include "Mo2Env.h"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>
#include <TlHelp32.h>

namespace Mo2Env
{
namespace
{
namespace fs = std::filesystem;

std::vector<std::string> g_notes;  // the steps of the last Detect()

std::string Utf8(const fs::path& a_p)
{
    const auto s = a_p.u8string();
    return { reinterpret_cast<const char*>(s.data()), s.size() };
}

void Note(const std::string& a_text) { g_notes.push_back(a_text); }

bool EqualsI(const std::wstring& a_a, const wchar_t* a_b)
{
    const std::wstring b = a_b;
    if (a_a.size() != b.size()) return false;
    for (std::size_t i = 0; i < b.size(); ++i)
        if (std::towlower(a_a[i]) != std::towlower(b[i])) return false;
    return true;
}

std::optional<fs::path> ProcessImage(DWORD a_pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, a_pid);
    if (!h) {
        Note("a running ModOrganizer.exe (process " + std::to_string(a_pid) + ") could not be inspected, Windows error " +
             std::to_string(GetLastError()));
        return std::nullopt;
    }
    wchar_t buf[32768];
    DWORD n = static_cast<DWORD>(std::size(buf));
    const BOOL ok = QueryFullProcessImageNameW(h, 0, buf, &n);
    CloseHandle(h);
    if (!ok) return std::nullopt;
    return fs::path(std::wstring(buf, n));
}

// The game is started by MO2 directly or through skse64_loader; walk a few
// parents up to ModOrganizer.exe.
std::optional<fs::path> FindModOrganizerExe()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return std::nullopt;
    std::optional<fs::path> found;
    DWORD pid = GetCurrentProcessId();
    for (int depth = 0; depth < 6 && !found; ++depth) {
        PROCESSENTRY32W e{};
        e.dwSize = sizeof(e);
        DWORD parent = 0;
        for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
            if (e.th32ProcessID == pid) {
                parent = e.th32ParentProcessID;
                break;
            }
        }
        if (!parent) break;
        e = {};
        e.dwSize = sizeof(e);
        for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
            if (e.th32ProcessID == parent && EqualsI(e.szExeFile, L"ModOrganizer.exe")) {
                found = ProcessImage(parent);
                break;
            }
        }
        pid = parent;
    }
    CloseHandle(snap);
    return found;
}

fs::path CleanDir(fs::path a_p)
{
    if (a_p.empty()) return {};
    a_p = a_p.lexically_normal().make_preferred();
    auto w = a_p.wstring();
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    return fs::path(w);
}

std::wstring Widen(const std::string& a_utf8)
{
    if (a_utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), w.data(), n);
    return w;
}

// MO2 writes values via Qt QSettings::IniFormat: optional enclosing quotes "...",
// optional @ByteArray(...), doubled backslashes, and \xNN / \xNNNN escapes.
std::wstring IniPath(std::string a_value)
{
    if (a_value.size() >= 2 && a_value.front() == '"' && a_value.back() == '"')
        a_value = a_value.substr(1, a_value.size() - 2);
    if (a_value.rfind("@ByteArray(", 0) == 0 && !a_value.empty() && a_value.back() == ')')
        a_value = a_value.substr(11, a_value.size() - 12);
    auto hexDigit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string utf8;
    std::wstring out;
    auto flushUtf8 = [&] {
        if (!utf8.empty()) {
            out += Widen(utf8);
            utf8.clear();
        }
    };
    for (std::size_t i = 0; i < a_value.size(); ++i) {
        if (a_value[i] == '\\' && i + 1 < a_value.size()) {
            if (a_value[i + 1] == '\\') {
                utf8 += '\\';
                ++i;
                continue;
            }
            if (a_value[i + 1] == 'x' || a_value[i + 1] == 'X') {
                unsigned code = 0;
                int digits = 0;
                std::size_t j = i + 2;
                while (j < a_value.size() && digits < 4) {
                    const int d = hexDigit(a_value[j]);
                    if (d < 0) break;
                    code = (code << 4) | static_cast<unsigned>(d);
                    ++j;
                    ++digits;
                }
                if (digits > 0) {
                    flushUtf8();
                    out += static_cast<wchar_t>(code);
                    i = j - 1;
                    continue;
                }
            }
        }
        utf8 += a_value[i];
    }
    flushUtf8();
    return out;
}

std::string AsciiLower(std::string a_s)
{
    for (auto& c : a_s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return a_s;
}

// Reads ModOrganizer.ini once into section/key -> decoded value map (handles UTF-8 BOM).
std::unordered_map<std::string, std::wstring> ReadAllSettings(const fs::path& a_ini)
{
    std::unordered_map<std::string, std::wstring> out;
    std::ifstream in(a_ini, std::ios::binary);
    std::string line, section;
    bool firstLine = true;
    while (std::getline(in, line)) {
        if (firstLine) {
            firstLine = false;
            if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 1 && line.front() == '[' && line.back() == ']') {
            section = AsciiLower(line.substr(1, line.size() - 2));
        } else if (const auto eq = line.find('='); eq != std::string::npos) {
            const auto key = section + '\n' + AsciiLower(line.substr(0, eq));
            out[key] = IniPath(line.substr(eq + 1));
        }
    }
    return out;
}

std::wstring LookupSetting(const std::unordered_map<std::string, std::wstring>& a_map, const char* a_section, const char* a_key)
{
    const auto it = a_map.find(AsciiLower(a_section) + '\n' + AsciiLower(a_key));
    return it == a_map.end() ? std::wstring{} : it->second;
}

std::wstring CurrentInstanceName()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Mod Organizer Team\\Mod Organizer", 0, KEY_READ, &key) != ERROR_SUCCESS)
        return {};
    wchar_t buf[512]{};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    std::wstring name;
    if (RegQueryValueExW(key, L"CurrentInstance", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS &&
        type == REG_SZ)
        name = buf;
    RegCloseKey(key);
    return name;
}

std::wstring Expand(std::wstring a_value, const fs::path& a_base)
{
    const std::wstring token = L"%BASE_DIR%";
    const std::wstring repl = a_base.wstring();
    for (std::size_t at = a_value.find(token); at != std::wstring::npos; at = a_value.find(token, at + repl.size()))
        a_value.replace(at, token.size(), repl);
    return a_value;
}

// Every running ModOrganizer.exe.
std::vector<fs::path> RunningModOrganizers()
{
    std::vector<fs::path> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        if (EqualsI(e.szExeFile, L"ModOrganizer.exe"))
            if (const auto image = ProcessImage(e.th32ProcessID)) out.push_back(*image);
    CloseHandle(snap);
    return out;
}

std::optional<Info> InstanceOf(const fs::path& a_exe)
{
    Info info;
    info.mo2Dir = a_exe.parent_path();

    // Portable instance: the ini sits next to the executable (portable.txt, or
    // no global instance selected). Otherwise a global instance in LocalAppData.
    std::error_code ec;
    const auto instanceName = CurrentInstanceName();
    if (fs::exists(info.mo2Dir / L"portable.txt", ec) ||
        (instanceName.empty() && fs::exists(info.mo2Dir / L"ModOrganizer.ini", ec))) {
        info.instanceDir = info.mo2Dir;
        Note("Mod Organizer " + Utf8(a_exe) + ": portable instance");
    } else {
        wchar_t local[32768]{};
        const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
        if (envLen == 0 || envLen >= std::size(local) || instanceName.empty()) {
            Note("Mod Organizer " + Utf8(a_exe) + ": no portable.txt and no instance selected in its instance manager");
            return std::nullopt;
        }
        info.instanceDir = fs::path(local) / L"ModOrganizer" / instanceName;
        Note("Mod Organizer " + Utf8(a_exe) + ": instance \"" + Utf8(instanceName) + "\" (the one last selected in its "
             "instance manager)");
    }
    auto read = ReadInstance(info.instanceDir);
    if (read) read->mo2Dir = info.mo2Dir;
    return read;
}
}  // namespace

std::optional<Info> ReadInstance(const fs::path& a_instanceDir)
{
    Info info;
    info.mo2Dir = a_instanceDir;
    info.instanceDir = a_instanceDir;
    std::error_code ec;
    const auto ini = info.instanceDir / L"ModOrganizer.ini";
    if (!fs::exists(ini, ec)) {
        Note("  " + Utf8(ini) + " does not exist");
        return std::nullopt;
    }

    // Relative paths in ModOrganizer.ini (a portable instance's "..\") are relative to the instance folder.
    auto resolve = [&](const fs::path& a_p) {
        return CleanDir(a_p.empty() || a_p.is_absolute() ? a_p : info.instanceDir / a_p);
    };
    const auto settings = ReadAllSettings(ini);
    const auto base = LookupSetting(settings, "Settings", "base_directory");
    const fs::path baseDir = base.empty() ? CleanDir(info.instanceDir) : resolve(base);
    const auto mods = Expand(LookupSetting(settings, "Settings", "mod_directory"), baseDir);
    info.modsDir = mods.empty() ? CleanDir(baseDir / L"mods") : resolve(mods);
    const auto overwrite = Expand(LookupSetting(settings, "Settings", "overwrite_directory"), baseDir);
    info.overwriteDir = overwrite.empty() ? CleanDir(baseDir / L"overwrite") : resolve(overwrite);
    info.gameDir = resolve(LookupSetting(settings, "General", "gamePath"));
    const auto profiles = Expand(LookupSetting(settings, "Settings", "profiles_directory"), baseDir);
    const auto profile = LookupSetting(settings, "General", "selected_profile");
    if (!profile.empty())
        info.modListFile = ((profiles.empty() ? baseDir / L"profiles" : resolve(profiles)) / profile / L"modlist.txt").make_preferred();
    Note("  " + Utf8(ini) + ": mods folder " + Utf8(info.modsDir) + ", game folder " + Utf8(info.gameDir));
    if (!fs::is_directory(info.modsDir, ec)) {
        Note("  that mods folder does not exist");
        return std::nullopt;
    }
    return info;
}

namespace
{
// ── Real locations by file identity ─────────────────────────────────────────
// Current USVFS reports a mod's file by its virtual Data path (it hooks
// NtQueryObject and NtQueryInformationFile), so GetFinalPathNameByHandle does
// not tell where the file really is. Opening it still opens the real file, and
// its file ID gives it away: it is compared with the files of the mods folder.
struct FileId
{
    DWORD volume{ 0 };
    ULONGLONG index{ 0 };
    bool operator==(const FileId&) const = default;
};

std::optional<FileId> IdOf(const fs::path& a_path)
{
    HANDLE h = CreateFileW(a_path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    CloseHandle(h);
    if (!ok) return std::nullopt;
    return FileId{ info.dwVolumeSerialNumber, (ULONGLONG{ info.nFileIndexHigh } << 32) | info.nFileIndexLow };
}

std::wstring LowerName(const fs::path& a_name)
{
    auto s = a_name.wstring();
    if (!s.empty())
        CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

// The files at the top of each mod folder (and of overwrite), by lower-case name.
using NameIndex = std::unordered_map<std::wstring, std::vector<fs::path>>;
NameIndex g_index;
fs::path g_overwrite;  // the Overwrite folder of those mods
fs::path g_mods;       // the mods folder itself
// The mods the profile's modlist.txt enables, by lower-case name, with their line
// there: MO2 writes the highest priority first. Empty: not known.
std::unordered_map<std::wstring, int> g_enabled;

NameIndex IndexOf(const fs::path& a_modsDir, const fs::path& a_overwriteDir)
{
    NameIndex index;
    std::error_code ec;
    auto addFolder = [&](const fs::path& a_folder, bool a_skipMeta) {
        std::error_code fileEc;
        for (const auto& f : fs::directory_iterator(a_folder, fileEc)) {
            std::error_code typeEc;
            if (!f.is_regular_file(typeEc)) continue;
            auto key = LowerName(f.path().filename());
            if (a_skipMeta && key == L"meta.ini") continue;  // MO2 metadata, never virtualized into Data
            index[std::move(key)].push_back(f.path());
        }
    };
    for (const auto& mod : fs::directory_iterator(a_modsDir, ec)) {
        std::error_code typeEc;
        if (mod.is_directory(typeEc)) addFolder(mod.path(), true);
    }
    if (!a_overwriteDir.empty()) addFolder(a_overwriteDir, false);
    return index;
}

// The file of a_index that a_dataFile really opens; empty when none.
fs::path RealIn(const NameIndex& a_index, const fs::path& a_dataFile)
{
    const auto it = a_index.find(LowerName(a_dataFile.filename()));
    if (it == a_index.end()) return {};
    const auto id = IdOf(a_dataFile);
    if (!id) return {};
    for (const auto& candidate : it->second)
        if (IdOf(candidate) == id) return candidate;
    return {};
}

// A file of a_dataDir that a_index proves the game opens from those mods; empty when none.
fs::path ProofIn(const NameIndex& a_index, const fs::path& a_dataDir)
{
    std::error_code ec;
    int looked = 0;
    for (const auto& e : fs::directory_iterator(a_dataDir, ec)) {
        std::error_code typeEc;
        if (!e.is_regular_file(typeEc) || !a_index.count(LowerName(e.path().filename()))) continue;
        if (++looked > 200) break;
        if (auto real = RealIn(a_index, e.path()); !real.empty()) return real;
    }
    return {};
}

fs::path FinalPath(const fs::path& a_path)
{
    HANDLE h = CreateFileW(a_path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return a_path;
    wchar_t buf[32768];
    const DWORD n = GetFinalPathNameByHandleW(h, buf, static_cast<DWORD>(std::size(buf)), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (n == 0 || n >= std::size(buf)) return a_path;
    std::wstring p(buf, n);
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) p = L"\\\\" + p.substr(8);
    else if (p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);
    return fs::path(p);
}
}  // namespace

bool Active() noexcept
{
    return GetModuleHandleW(L"usvfs_x64.dll") != nullptr;
}

fs::path ModsDirSeenFrom(const fs::path& a_dataDir, fs::path (*a_realOf)(const fs::path&))
{
    std::error_code ec;
    const auto data = a_dataDir.lexically_normal();
    int looked = 0;
    for (const auto& e : fs::directory_iterator(a_dataDir, ec)) {
        std::error_code typeEc;
        if (!e.is_regular_file(typeEc)) continue;
        if (++looked > 2000) break;
        const auto real = a_realOf(e.path()).lexically_normal();
        const auto folder = real.parent_path();
        if (folder.empty() || fs::equivalent(folder, data, typeEc)) continue;  // the game's own file
        if (fs::exists(folder / L"meta.ini", typeEc))  // MO2 writes one into every mod folder
            return folder.parent_path().make_preferred();
    }
    return {};
}

const std::vector<std::string>& DetectNotes() { return g_notes; }

void UseModsDir(const fs::path& a_modsDir, const fs::path& a_overwriteDir)
{
    std::error_code ec;
    const auto modsDir = CleanDir(a_modsDir);
    auto overwrite = CleanDir(a_overwriteDir);
    if (overwrite.empty() && !modsDir.empty() && fs::is_directory(modsDir.parent_path() / L"overwrite", ec))
        overwrite = CleanDir(modsDir.parent_path() / L"overwrite");  // the usual place
    g_index = modsDir.empty() ? NameIndex{} : IndexOf(modsDir, overwrite);
    g_overwrite = modsDir.empty() ? fs::path{} : overwrite;
    g_mods = modsDir;
    g_enabled.clear();
}

void UseModList(const fs::path& a_modList, const fs::path& a_dataDir)
{
    g_enabled.clear();
    std::ifstream in(a_modList, std::ios::binary);
    std::unordered_map<std::wstring, int> enabled;
    std::string line;
    bool firstLine = true;
    for (int at = 0; std::getline(in, line); ++at) {
        if (firstLine) {
            firstLine = false;
            if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 1 && line[0] == '+') enabled[LowerName(fs::path(Widen(line.substr(1))))] = at;
    }
    if (enabled.empty()) {
        Note("no enabled mods read from " + Utf8(a_modList) + "; every mod counts as enabled");
        return;
    }
    // Proof it is the profile the game runs with: what Data shows from a mod folder comes from a mod it enables.
    // Check all candidates matching FileId so a hard-linked disabled mod doesn't falsely reject a valid list.
    std::error_code ec;
    int looked = 0;
    for (const auto& e : fs::directory_iterator(a_dataDir, ec)) {
        std::error_code fileEc;
        if (!e.is_regular_file(fileEc)) continue;
        const auto it = g_index.find(LowerName(e.path().filename()));
        if (it == g_index.end()) continue;
        if (++looked > 200) break;
        const auto id = IdOf(e.path());
        if (!id) continue;
        fs::path disabledMatch;
        bool enabledOrOverwrite = false;
        for (const auto& candidate : it->second) {
            if (IdOf(candidate) != id) continue;
            if (!fs::equivalent(candidate.parent_path().parent_path(), g_mods, fileEc)) {
                enabledOrOverwrite = true;  // overwrite or outside mods
                break;
            }
            if (enabled.count(LowerName(candidate.parent_path().filename()))) {
                enabledOrOverwrite = true;
                break;
            }
            if (disabledMatch.empty()) disabledMatch = candidate;
        }
        if (!enabledOrOverwrite && !disabledMatch.empty()) {
            Note("the game opens " + Utf8(disabledMatch) + ", a mod " + Utf8(a_modList) + " does not enable: that is not the "
                 "profile the game runs with; every mod counts as enabled");
            return;
        }
    }
    g_enabled = std::move(enabled);
    Note("enabled mods read from " + Utf8(a_modList));
}

std::optional<Info> Detect(const fs::path& a_dataDir)
{
    g_notes.clear();
    fs::path dataDir = a_dataDir;
    if (dataDir.empty()) {
        std::wstring self(512, L'\0');
        for (;;) {
            const DWORD n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
            if (n == 0) break;
            if (n < self.size() - 1 || self.size() >= 32768) {
                self.resize(n);
                dataDir = fs::path(self).parent_path() / L"Data";
                break;
            }
            self.resize(self.size() * 2);
        }
    }
    const auto gameDir = dataDir.parent_path();
    std::error_code ec;

    // The instances that may run the game: check the parent chain first; only
    // enumerate all running instances if the parent chain did not already prove it.
    std::vector<Info> candidates;
    std::vector<NameIndex> builtIndices;
    std::optional<std::size_t> parent;
    if (const auto exe = FindModOrganizerExe()) {
        if (const auto info = InstanceOf(*exe)) {
            parent = candidates.size();
            candidates.push_back(*info);
        }
    } else {
        Note("Mod Organizer is not among this process's parents (SKSE's loader may have exited); checking running ones");
    }

    auto tryProve = [&](std::size_t a_idx) -> bool {
        const auto& c = candidates[a_idx];
        auto index = IndexOf(c.modsDir, c.overwriteDir);
        if (const auto proof = ProofIn(index, dataDir); !proof.empty()) {
            Note("the game opens " + Utf8(proof.filename()) + " from " + Utf8(proof.parent_path()) + ": mods folder " +
                 Utf8(c.modsDir));
            g_index = std::move(index);
            g_overwrite = c.overwriteDir;
            g_mods = c.modsDir;
            UseModList(c.modListFile, dataDir);
            return true;
        }
        builtIndices.push_back(std::move(index));
        return false;
    };

    if (parent && tryProve(*parent))
        return candidates[*parent];

    for (const auto& running : RunningModOrganizers()) {
        if (parent && fs::equivalent(running.parent_path(), candidates[*parent].mo2Dir, ec)) continue;
        if (const auto info = InstanceOf(running)) {
            candidates.push_back(*info);
            if (tryProve(candidates.size() - 1))
                return candidates.back();
        }
    }

    // No proof (no mod file at the top of Data): reuse the already-built index for the parent or matching game instance.
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if ((parent && *parent == i) || fs::equivalent(c.gameDir, gameDir, ec)) {
            Note("no file in Data could be traced to a mod folder; using " + Utf8(c.modsDir) +
                 (parent && *parent == i ? " (Mod Organizer started the game)" : " (the instance that manages this game)"));
            g_index = std::move(builtIndices[i]);
            g_overwrite = c.overwriteDir;
            g_mods = c.modsDir;
            UseModList(c.modListFile, dataDir);
            return c;
        }
        Note("  " + Utf8(c.mo2Dir) + " manages another game folder");
    }
    // Older USVFS reports real paths, so a mod's file shows where its mods folder is.
    if (const auto seen = ModsDirSeenFrom(dataDir, FinalPath); !seen.empty()) {
        Note("mods folder the game sees: " + Utf8(seen));
        Info info;
        info.modsDir = seen;
        info.gameDir = gameDir;
        UseModsDir(seen, {});
        return info;
    }
    Note("no Mod Organizer instance could be matched to " + Utf8(dataDir));
    return std::nullopt;
}

fs::path RealPath(const fs::path& a_path)
{
    if (!g_index.empty())
        if (auto real = RealIn(g_index, a_path); !real.empty()) return real;
    return FinalPath(a_path);
}

std::vector<fs::path> FilesNamed(const fs::path& a_name)
{
    const auto it = g_index.find(LowerName(a_name.filename()));
    return it == g_index.end() ? std::vector<fs::path>{} : it->second;
}

bool InOverwrite(const fs::path& a_path)
{
    std::error_code ec;
    return !g_overwrite.empty() && fs::equivalent(a_path.parent_path(), g_overwrite, ec);
}

bool KnowsMods() { return !g_index.empty(); }

bool KnowsEnabledMods() { return !g_enabled.empty(); }

std::vector<fs::path> ActiveFilesNamed(const fs::path& a_name)
{
    auto files = FilesNamed(a_name);
    if (g_enabled.empty()) return files;
    std::vector<std::pair<int, fs::path>> ranked;
    for (auto& f : files) {
        if (InOverwrite(f)) ranked.emplace_back(-1, std::move(f));
        else if (const auto it = g_enabled.find(LowerName(f.parent_path().filename())); it != g_enabled.end())
            ranked.emplace_back(it->second, std::move(f));
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    files.clear();
    for (auto& r : ranked) files.push_back(std::move(r.second));
    return files;
}

bool InInactiveMod(const fs::path& a_path)
{
    if (g_enabled.empty()) return false;
    const auto mod = a_path.parent_path();
    std::error_code ec;
    return fs::equivalent(mod.parent_path(), g_mods, ec) && !g_enabled.count(LowerName(mod.filename()));
}
}  // namespace Mo2Env
