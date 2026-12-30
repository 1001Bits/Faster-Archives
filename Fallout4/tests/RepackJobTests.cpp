#include "TestBa2.h"

#include "Ba2Format.h"
#include "FasterFileCopy.h"
#include "LoadOrder.h"
#include "Mo2Env.h"
#include "RepackEngine.h"
#include "RepackJob.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

#include "Settings.h"

#include <zlib.h>

using namespace TestBa2;

namespace
{
std::uint64_t g_fakeFree = 0;  // free space reported to RepackJob in the low-space tests

// MO2's virtual Data folder, simulated: Mod - Textures.ba2 lives in the mod
// folder ModA under g_modsRoot, everything else in the game's own Data folder.
fs::path g_modsRoot;
fs::path ModArchiveRealPath(const fs::path& a_path)
{
    return a_path.filename() == "Mod - Textures.ba2" ? g_modsRoot / "ModA" / a_path.filename() : a_path;
}

fs::path TestRoot() { return fs::temp_directory_path() / ("fasterarchives-fo4-tests-" + std::to_string(GetCurrentProcessId())); }

// Another drive, simulated: folders under g_otherDrive are on volume "x:\\", everything else on "c:\\".
fs::path g_otherDrive;
std::wstring TwoDrives(const fs::path& a_p)
{
    const auto p = a_p.lexically_normal().wstring();
    if (_wcsicmp(p.c_str(), L"x:\\") == 0) return L"x:\\";
    if (!g_otherDrive.empty()) {
        const auto x = g_otherDrive.lexically_normal().wstring();
        if (_wcsnicmp(p.c_str(), x.c_str(), x.size()) == 0) return L"x:\\";
    }
    return L"c:\\";
}
std::uint64_t PlentyOfRoom(const fs::path&) { return 1ull << 40; }
std::uint64_t LittleOnX(const fs::path& a_p) { return TwoDrives(a_p) == L"x:\\" ? 1ull << 20 : 1ull << 40; }

// A drive root that does not exist on this machine ("Q:\\"), empty when every letter from Q is taken.
std::wstring MissingDrive()
{
    for (wchar_t d = L'Q'; d <= L'Z'; ++d) {
        const std::wstring root = std::wstring(1, d) + L":\\";
        if (GetDriveTypeW(root.c_str()) == DRIVE_NO_ROOT_DIR) return root;
    }
    return {};
}

std::string Replaced(std::string a_text, const std::string& a_from, const std::string& a_to)
{
    for (std::size_t at = 0; (at = a_text.find(a_from, at)) != std::string::npos; at += a_to.size())
        a_text.replace(at, a_from.size(), a_to);
    return a_text;
}

std::string U8(const fs::path& a_p)
{
    const auto s = a_p.u8string();
    return { reinterpret_cast<const char*>(s.data()), s.size() };
}

struct Game
{
    fs::path root, data;
    explicit Game(const std::string& a_name)
    {
        root = TestRoot() / a_name;
        std::error_code ec;
        fs::remove_all(root, ec);
        data = root / "Data";
        fs::create_directories(data);
        MakeArchive(data / "Mod - Main.ba2", false, { 90'000, 70'000, 200, 150'000 }, { true, true, false, true }, 10);
        MakeArchive(data / "Mod - Textures.ba2", true, { 300'000, 120'000, 80'000 }, { true, true, true }, 20);
        MakeArchive(data / "Plain - Main.ba2", false, { 5'000, 6'000 }, { false, false }, 30);  // nothing to repack
        fs::copy(data, root / "Originals");
    }
};

// One file in a zip, read back the way an unzip tool does: from the end record, through the central directory
// (ZIP64 records where its fields say so), to the local header and the stored bytes.
struct ZipEntry
{
    std::string name;
    Bytes data;
    bool crcOk{ false };
    bool zip64{ false };
};

std::vector<ZipEntry> ReadZip(const fs::path& a_zip)
{
    std::vector<ZipEntry> out;
    const auto b = ReadFile(a_zip);
    const auto u16 = [&](std::size_t a_at) { return static_cast<std::uint32_t>(b[a_at] | (b[a_at + 1] << 8)); };
    const auto u32 = [&](std::size_t a_at) { return u16(a_at) | (u16(a_at + 2) << 16); };
    const auto u64 = [&](std::size_t a_at) { return u32(a_at) | (static_cast<std::uint64_t>(u32(a_at + 4)) << 32); };
    if (b.size() < 22) return out;
    const auto end = b.size() - 22;
    if (u32(end) != 0x06054b50) return out;
    std::uint64_t count = u16(end + 10), cdAt = u32(end + 16);
    if (count == 0xFFFF || cdAt == 0xFFFFFFFFu) {  // the ZIP64 end record, named by its locator
        if (end < 20 || u32(end - 20) != 0x07064b50) return out;
        const auto at = static_cast<std::size_t>(u64(end - 12));
        if (u32(at) != 0x06064b50) return out;
        count = u64(at + 32);
        cdAt = u64(at + 48);
    }
    auto at = static_cast<std::size_t>(cdAt);
    for (std::uint64_t i = 0; i < count; ++i) {
        if (u32(at) != 0x02014b50 || u16(at + 10) != 0) return {};
        ZipEntry e;
        const auto crc = u32(at + 16);
        std::uint64_t size = u32(at + 24), offset = u32(at + 42);
        const auto nameLen = u16(at + 28), extraLen = u16(at + 30), commentLen = u16(at + 32);
        e.name.assign(reinterpret_cast<const char*>(&b[at + 46]), nameLen);
        const auto extra = at + 46 + nameLen;
        for (std::size_t x = extra; x + 4 <= extra + extraLen;) {
            const auto id = u16(x), len = u16(x + 2);
            if (id == 1) {
                e.zip64 = true;
                auto v = x + 4;
                if (size == 0xFFFFFFFFu) {
                    size = u64(v);
                    v += 16;  // the uncompressed size, then the compressed one (the same: stored)
                }
                if (offset == 0xFFFFFFFFu) offset = u64(v);
            }
            x += 4 + len;
        }
        const auto local = static_cast<std::size_t>(offset);
        if (u32(local) != 0x04034b50) return {};
        const auto data = local + 30 + u16(local + 26) + u16(local + 28);
        e.data.assign(b.begin() + static_cast<std::ptrdiff_t>(data), b.begin() + static_cast<std::ptrdiff_t>(data + size));
        e.crcOk = crc32(0L, e.data.data(), static_cast<uInt>(e.data.size())) == crc && u32(local + 14) == crc;
        out.push_back(std::move(e));
        at = extra + extraLen + commentLen;
    }
    return out;
}

bool Leftovers(const fs::path& a_dir)
{
    bool found = false;
    for (const auto& e : fs::directory_iterator(a_dir))
        found |= e.path().extension() == ".lz4-part" || e.path().extension() == ".lz4-new";
    return found;
}

std::string TextOf(const fs::path& a_p)
{
    const auto b = ReadFile(a_p);
    return std::string(b.begin(), b.end());
}

// Damages the checksum at the end of the first compressed entry, past the head
// Ba2::Inspect samples: the archive still reads as zlib, but cannot be decoded.
void DamageEntry(const fs::path& a_p)
{
    Ba2::Table t;
    {
        std::ifstream in(a_p, std::ios::binary);
        CHECK(Ba2::ReadTable(in, t).empty());
    }
    auto bytes = ReadFile(a_p);
    for (const auto& e : t.entries) {
        if (!e.packedSize) continue;
        bytes[e.offset + e.packedSize - 1] ^= 0xFF;
        break;
    }
    WriteFile(a_p, bytes);
}
}  // namespace

int main()
{
    // ── Conversion engine: zlib -> LZ4 -> zlib keeps every file ───────────
    {
        Game g("engine");
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {
            const auto src = g.data / name, lz = g.root / (std::string(name) + ".lz4"), back = g.root / (std::string(name) + ".zlib");
            const auto want = Contents(src);
            CHECK(!want.empty() && CodecOf(src) == Ba2::Codec::kZlib);
            Repack::Stats st;
            CHECK(Repack::Convert(src, lz, Repack::Target::kLz4, 3, {}, nullptr, &st).empty());
            CHECK(CodecOf(lz) == Ba2::Codec::kLz4);
            CHECK(Contents(lz) == want);
            CHECK(SameMetadata(src, lz));
            CHECK(st.converted > 0 && st.entries == want.size());
            CHECK(Repack::Convert(lz, back, Repack::Target::kZlib, 2).empty());
            CHECK(CodecOf(back) == Ba2::Codec::kZlib);
            CHECK(Contents(back) == want);
            CHECK(SameMetadata(src, back));
        }
        // Verify-only (no output): converts and checks, writes nothing.
        Repack::Stats st;
        CHECK(Repack::Convert(g.data / "Mod - Main.ba2", {}, Repack::Target::kLz4, 2, {}, nullptr, &st).empty());
        CHECK(st.outFileBytes > 0 && st.converted == 3);
        // Cancelled conversion leaves no output behind.
        std::atomic<bool> cancel{ true };
        const auto out = g.root / "cancelled.ba2";
        CHECK(Repack::Convert(g.data / "Mod - Main.ba2", out, Repack::Target::kLz4, 1, {}, &cancel) == "cancelled");
        CHECK(!fs::exists(out));
        // A non-archive is rejected without output.
        WriteFile(g.root / "junk.ba2", Bytes(100, 7));
        CHECK(!Repack::Convert(g.root / "junk.ba2", g.root / "junk-out.ba2", Repack::Target::kLz4, 1).empty());
        CHECK(!fs::exists(g.root / "junk-out.ba2"));
        // A failure in the archive itself repeats on every try; a file that
        // cannot be opened, or a cancellation, is no fault of the archive's.
        Repack::Stats junk;
        CHECK(!Repack::Convert(g.root / "junk.ba2", {}, Repack::Target::kLz4, 1, {}, nullptr, &junk).empty());
        CHECK(junk.permanent);
        const auto damaged = g.root / "damaged.ba2";
        fs::copy_file(g.data / "Mod - Main.ba2", damaged);
        DamageEntry(damaged);
        CHECK(CodecOf(damaged) == Ba2::Codec::kZlib);
        Repack::Stats bad;
        CHECK(!Repack::Convert(damaged, g.root / "damaged-out.ba2", Repack::Target::kLz4, 2, {}, nullptr, &bad).empty());
        CHECK(bad.permanent && !fs::exists(g.root / "damaged-out.ba2"));
        Repack::Stats missing;
        CHECK(!Repack::Convert(g.root / "missing.ba2", g.root / "missing-out.ba2", Repack::Target::kLz4, 1, {}, nullptr,
            &missing).empty());
        CHECK(!missing.permanent);
        Repack::Stats stopped;
        CHECK(Repack::Convert(g.data / "Mod - Main.ba2", out, Repack::Target::kLz4, 1, {}, &cancel, &stopped) == "cancelled");
        CHECK(!stopped.permanent);
        // The fingerprint follows the record table, not the file time.
        const auto before = Ba2::Identify(g.data / "Mod - Main.ba2");
        fs::last_write_time(g.data / "Mod - Main.ba2", fs::file_time_type::clock::now() - std::chrono::hours(24 * 365));
        CHECK(before && Ba2::Identify(g.data / "Mod - Main.ba2") == before);
        CHECK(Ba2::Identify(g.data / "Mod - Textures.ba2") != before);

        // Bytes after a zlib stream are nothing to refuse an archive for: the stream itself checks out.
        const std::vector<Bytes> paddedRaw = { Payload(70'000, 311), Payload(9'000, 312) };
        const auto padded = g.data / "Mod - Padded.ba2";
        const auto paddedLz4 = g.root / "Mod - Padded.lz4.ba2";
        MakeArchiveFrom(padded, false, paddedRaw, { true, true }, false, 16);
        CHECK(Repack::Convert(padded, paddedLz4, Repack::Target::kLz4, 2).empty());
        CHECK(CodecOf(paddedLz4) == Ba2::Codec::kLz4 && Contents(paddedLz4) == paddedRaw);
        fs::remove(padded);

        // Geometry .csg ("bcsg"): 64 KiB pages (last page 1..64 KiB), shape directory preserved,
        // and every page stays compressed even when incompressible (CsgStream has no raw branch).
        const std::vector<Bytes> pages = { Payload(65'536, 301), Noise(65'536, 302), Payload(22'704, 303) };
        const auto csg = g.data / "Mod - Geometry.csg";
        const auto csgLz4 = g.root / "Mod - Geometry.lz4.csg", csgZlib = g.root / "Mod - Geometry.zlib.csg";
        MakeCsgFrom(csg, pages, 5);
        const auto csgInfo = Ba2::Inspect(csg);
        CHECK(csgInfo && csgInfo->csg && csgInfo->codec == Ba2::Codec::kZlib && csgInfo->NeedsRepack());
        Repack::Stats csgSt;
        CHECK(Repack::Convert(csg, csgLz4, Repack::Target::kLz4, 2, {}, nullptr, &csgSt).empty());
        CHECK(csgSt.converted == 3 && csgSt.storedRaw == 0 && CodecOf(csgLz4) == Ba2::Codec::kLz4);
        CHECK(Contents(csgLz4) == pages && SameMetadata(csg, csgLz4));
        CHECK(Repack::Convert(csgLz4, csgZlib, Repack::Target::kZlib, 2).empty());
        CHECK(CodecOf(csgZlib) == Ba2::Codec::kZlib && Contents(csgZlib) == pages && SameMetadata(csg, csgZlib));
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 3);  // Mod - Main.ba2, Mod - Textures.ba2, Mod - Geometry.csg
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 3);
        CHECK(CodecOf(csg) == Ba2::Codec::kLz4 && Contents(csg) == pages);
        CHECK(RepackJob::Restore(g.data, 2).done == 3 && CodecOf(csg) == Ba2::Codec::kZlib && Contents(csg) == pages);
    }

    // ── Plan ─────────────────────────────────────────────────────────────
    {
        Game g("plan");
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 2);
        CHECK(plan.nothingToRepack == 1 && plan.alreadyRepacked == 0 && plan.unreadable.empty());
        CHECK(plan.estimatedBytes >= plan.sourceBytes);
        CHECK(plan.NeededBytes(RepackJob::Mode::kBackup) > plan.NeededBytes(RepackJob::Mode::kReplace));
        CHECK(plan.backupDir == g.root / "Faster Archives" / "Backup");
        CHECK(!plan.loadOrderKnown && plan.notLoaded == 0);
    }

    // ── A declined offer is not made again until the archive changes ─────
    {
        Game g("declined");
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 2);
        RepackJob::RememberDeclined(plan);
        CHECK(fs::exists(RepackJob::NotRepackedListFor(g.data)));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.declined.size() == 2 && plan.notRepackable.empty());
        MakeArchive(g.data / "Mod - Main.ba2", false, { 60'000, 70'000 }, { true, true }, 42);  // a mod update
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.declined.size() == 1);
        CHECK(!plan.toRepack.empty() && plan.toRepack[0].path.filename() == "Mod - Main.ba2");
        RepackJob::RememberDeclined(plan);  // declined again: the earlier decline is kept
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.declined.size() == 2);
        fs::remove(RepackJob::NotRepackedListFor(g.data));  // deleting the list brings every offer back
        CHECK(RepackJob::BuildPlan(g.data).toRepack.size() == 2);
    }

    // ── An archive a repack fails on in a way that repeats is not offered ─
    // ── again until it changes (no offer, and no closed game, every start) ─
    {
        Game g("not-repackable");
        DamageEntry(g.data / "Mod - Main.ba2");
        const auto damaged = ReadFile(g.data / "Mod - Main.ba2");
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 2);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 1 && r.failed == 1);
        CHECK(ReadFile(g.data / "Mod - Main.ba2") == damaged && !Leftovers(g.data));  // untouched
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.empty() && plan.declined.empty() && plan.notRepackable.size() == 1);
        CHECK(!plan.notRepackable.empty() && plan.notRepackable[0].rfind("Mod - Main.ba2: zlib entry failed", 0) == 0);
        MakeArchive(g.data / "Mod - Main.ba2", false, { 60'000, 70'000 }, { true, true }, 41);  // a mod update
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.notRepackable.empty());
    }

    // ── Backup mode: apply, then restore gives the original bytes back ───
    {
        Game g("backup");
        const auto plan = RepackJob::BuildPlan(g.data);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0 && !r.cancelled);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {
            CHECK(CodecOf(g.data / name) == Ba2::Codec::kLz4);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
            CHECK(ReadFile(plan.backupDir / name) == ReadFile(g.root / "Originals" / name));
        }
        CHECK(ReadFile(g.data / "Plain - Main.ba2") == ReadFile(g.root / "Originals" / "Plain - Main.ba2"));
        CHECK(!fs::exists(plan.backupDir / "Plain - Main.ba2"));
        CHECK(fs::exists(plan.toolDir / "repacked.txt"));
        const auto again = RepackJob::BuildPlan(g.data);
        CHECK(again.toRepack.empty() && again.alreadyRepacked == 2);  // nothing left to offer

        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2", "Plain - Main.ba2" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.backupDir) && !fs::exists(plan.toolDir / "repacked.txt"));
        CHECK(RepackJob::Restore(g.data, 1).done == 0);  // nothing repacked any more
    }

    // ── Replace mode: no backups; restore converts back to zlib ──────────
    {
        Game g("replace");
        auto plan = RepackJob::BuildPlan(g.data);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(!fs::exists(plan.backupDir));
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {
            CHECK(CodecOf(g.data / name) == Ba2::Codec::kLz4);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
        }
        // An archive put back to its original (Steam's file check, a mod manager) is offered as replaced.
        fs::copy_file(g.root / "Originals" / "Mod - Main.ba2", g.data / "Mod - Main.ba2", fs::copy_options::overwrite_existing);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.replaced.size() == 1 && plan.replaced[0] == "Mod - Main.ba2");
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2).done == 1);

        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 2);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {
            CHECK(CodecOf(g.data / name) == Ba2::Codec::kZlib);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
            CHECK(SameMetadata(g.data / name, g.root / "Originals" / name));
        }
        CHECK(!Leftovers(g.data));
    }

    // ── An old backup is never put back over a later version repacked ────
    // ── without a backup (backup first, then the mod updated, then replace) ─
    {
        Game g("stale-backup");
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 2);
        CHECK(RepackJob::RepackedInPlace(g.data) == 2);
        CHECK(plan.lz4InUse == 0 && RepackJob::BuildPlan(g.data).lz4InUse == 2);
        MakeArchive(g.data / "Mod - Main.ba2", false, { 61'000, 52'000 }, { true, true }, 123);  // v2, zlib
        const auto v2 = Contents(g.data / "Mod - Main.ba2");
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.replaced.size() == 1);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2).done == 1);
        const auto oldBackup = ReadFile(plan.backupDir / "Mod - Main.ba2");
        CHECK(oldBackup == ReadFile(g.root / "Originals" / "Mod - Main.ba2"));  // v1 still there
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.converted == 1 && back.failed == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib && Contents(g.data / "Mod - Main.ba2") == v2);
        CHECK(ReadFile(g.data / "Mod - Textures.ba2") == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(ReadFile(plan.backupDir / "Mod - Main.ba2") == oldBackup);  // kept, reported
        bool reported = false;
        for (const auto& m : back.messages) reported |= m.find("Mod - Main.ba2: backup kept") != std::string::npos;
        CHECK(reported && RepackJob::RepackedInPlace(g.data) == 0);
    }

    // ── One tool at a time per Data folder ───────────────────────────────
    {
        Game g("lock");
        CHECK(!RepackJob::ToolRunning(g.data));
        const auto name = RepackJob::ToolMutexName(g.data);
        CHECK(name == RepackJob::ToolMutexName(fs::path(g.data.wstring() + L"\\")) &&
              name != RepackJob::ToolMutexName(g.root / "Other"));
        auto upper = g.data.wstring();
        for (auto& c : upper) c = static_cast<wchar_t>(std::towupper(c));
        CHECK(name == RepackJob::ToolMutexName(upper));  // Windows paths ignore case
        const HANDLE held = CreateMutexW(nullptr, TRUE, name.c_str());
        CHECK(held && RepackJob::ToolRunning(g.data) && !RepackJob::ToolRunning(g.root / "Other"));
        CloseHandle(held);
        CHECK(!RepackJob::ToolRunning(g.data));
    }

    // ── A backup that is itself LZ4 (an earlier repack) is never put back ─
    {
        Game g("lz4-backup");
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2).done == 2);
        fs::create_directories(plan.backupDir);
        fs::copy_file(g.data / "Mod - Main.ba2", plan.backupDir / "Mod - Main.ba2");  // an LZ4 "original"
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.converted == 2);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(Contents(g.data / "Mod - Main.ba2") == Contents(g.root / "Originals" / "Mod - Main.ba2"));
    }

    // ── A mod updated after repacking (backup mode) ──────────────────────
    {
        Game g("updated");
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 2);
        // The mod manager installs a new version: a zlib archive replaces the repacked one.
        MakeArchive(g.data / "Mod - Main.ba2", false, { 40'000, 50'000 }, { true, true }, 99);
        const auto updated = ReadFile(g.data / "Mod - Main.ba2");
        const auto again = RepackJob::BuildPlan(g.data);
        CHECK(again.toRepack.size() == 1 && again.toRepack[0].path.filename() == "Mod - Main.ba2");
        // Restore must not put the outdated backup over the newer archive.
        const auto back = RepackJob::Restore(g.data, 1);
        CHECK(back.done == 1 && back.failed == 0);  // only the textures archive was still repacked
        CHECK(ReadFile(g.data / "Mod - Main.ba2") == updated);
        CHECK(fs::exists(plan.backupDir / "Mod - Main.ba2"));
        // Repacking again (the update plus the restored textures archive) replaces the
        // outdated backup with the current original.
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(g.data), RepackJob::Mode::kBackup, 1).done == 2);
        CHECK(ReadFile(plan.backupDir / "Mod - Main.ba2") == updated);
    }

    // ── Crash recovery ───────────────────────────────────────────────────
    {
        Game g("recover");
        const auto tool = g.root / "Faster Archives", backup = tool / "Backup";
        fs::create_directories(backup);
        const auto mainArc = g.data / "Mod - Main.ba2", texArc = g.data / "Mod - Textures.ba2";
        const auto original = ReadFile(mainArc);

        // a) A half-written output is always removed.
        WriteFile(fs::path(mainArc.wstring() + L".lz4-part"), Bytes(1000, 1));
        // b) Interrupted between "original to backup" and "install": finish the install.
        CHECK(Repack::Convert(mainArc, fs::path(mainArc.wstring() + L".lz4-new"), Repack::Target::kLz4, 1).empty());
        fs::rename(mainArc, backup / "Mod - Main.ba2");
        { std::ofstream(tool / "in-progress", std::ios::binary) << "Mod - Main.ba2"; }
        RepackJob::Recover(g.data);
        CHECK(!fs::exists(fs::path(mainArc.wstring() + L".lz4-part")));
        CHECK(fs::exists(mainArc) && CodecOf(mainArc) == Ba2::Codec::kLz4);
        CHECK(!fs::exists(fs::path(mainArc.wstring() + L".lz4-new")) && !fs::exists(tool / "in-progress"));
        CHECK(ReadFile(backup / "Mod - Main.ba2") == original);

        // c) Original moved to backup, new copy lost: put the original back.
        const auto texOriginal = ReadFile(texArc);
        fs::rename(texArc, backup / "Mod - Textures.ba2");
        { std::ofstream(tool / "in-progress", std::ios::binary) << "Mod - Textures.ba2"; }
        RepackJob::Recover(g.data);
        CHECK(ReadFile(texArc) == texOriginal && !fs::exists(backup / "Mod - Textures.ba2"));

        // d) No intent marker: a missing archive was uninstalled; never resurrect it.
        fs::remove(mainArc);
        RepackJob::Recover(g.data);
        CHECK(!fs::exists(mainArc) && fs::exists(backup / "Mod - Main.ba2"));

        // e) A finished new copy next to an existing archive is discarded (redone later).
        CHECK(Repack::Convert(texArc, fs::path(texArc.wstring() + L".lz4-new"), Repack::Target::kLz4, 1).empty());
        RepackJob::Recover(g.data);
        CHECK(!fs::exists(fs::path(texArc.wstring() + L".lz4-new")) && ReadFile(texArc) == texOriginal);
    }

    // ── Cancel stops between archives; finished ones stay valid ──────────
    {
        Game g("cancel");
        const auto plan = RepackJob::BuildPlan(g.data);
        std::atomic<bool> cancel{ false };
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 1,
            [&](std::size_t i, std::size_t, const std::string&, std::uint64_t d, std::uint64_t t) {
                if (i == 0 && d == t) cancel.store(true);  // first archive finished
            },
            &cancel);
        CHECK(r.cancelled && r.done == 1 && r.failed == 0);
        CHECK(CodecOf(plan.toRepack[0].path) == Ba2::Codec::kLz4);
        CHECK(CodecOf(plan.toRepack[1].path) == Ba2::Codec::kZlib);
        CHECK(Contents(plan.toRepack[0].path) == Contents(g.root / "Originals" / plan.toRepack[0].path.filename()));
        CHECK(!Leftovers(g.data));
    }

    // ── Texture archives keep every chunk compressed, as the game's do: ──
    // ── the texture streamer fails a stored chunk in a compressed archive ─
    {
        Game g("texture-chunks");
        // Chunks: compressible, incompressible (LZ4 cannot shrink it), stored, compressible.
        const std::vector<Bytes> raw = { Payload(200'000, 41), Noise(70'000, 42), Noise(50'000, 43), Payload(90'000, 44) };
        const auto arc = g.data / "Noise - Textures.ba2";
        MakeArchiveFrom(arc, true, raw, { true, true, false, true });
        auto stored = [](const fs::path& a_p) {
            std::ifstream in(a_p, std::ios::binary);
            Ba2::Table t;
            std::size_t n = 0;
            if (Ba2::ReadTable(in, t).empty())
                for (const auto& e : t.entries) n += e.packedSize == 0;
            return n;
        };
        CHECK(stored(arc) == 1 && Ba2::Inspect(arc)->NeedsRepack());

        const auto lz = g.root / "noise-lz4.ba2";
        CHECK(Repack::Convert(arc, lz, Repack::Target::kLz4, 2).empty());
        CHECK(stored(lz) == 0 && CodecOf(lz) == Ba2::Codec::kLz4 && Contents(lz) == raw);
        CHECK(!Ba2::Inspect(lz)->HasStoredTextureChunks() && !Ba2::Inspect(lz)->NeedsRepack());
        const auto back = g.root / "noise-zlib.ba2";
        CHECK(Repack::Convert(lz, back, Repack::Target::kZlib, 2).empty());
        CHECK(stored(back) == 0 && CodecOf(back) == Ba2::Codec::kZlib && Contents(back) == raw);

        // An early prototype repack (LZ4 with stored chunks) is planned and fixed.
        MakeArchiveFrom(arc, true, raw, { true, false, false, true }, true);
        CHECK(CodecOf(arc) == Ba2::Codec::kLz4 && Ba2::Inspect(arc)->HasStoredTextureChunks());
        const auto plan = RepackJob::BuildPlan(g.data);
        bool planned = false;
        for (const auto& c : plan.toRepack) planned |= c.path.filename() == "Noise - Textures.ba2";
        CHECK(planned);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2);
        CHECK(r.failed == 0 && !r.lowSpace);
        CHECK(stored(arc) == 0 && Contents(arc) == raw);
        CHECK(!Ba2::Inspect(arc)->NeedsRepack());
        // General-archive entries that do not shrink are still stored: the archive reader handles them.
        CHECK(stored(g.data / "Mod - Main.ba2") == 1);
    }

    // ── No compressed block may span more than one 64 KiB reader slice ───
    {
        Game g("block-limit");
        // A first block that LZ4 HC9 (the repacker's level) keeps compressed at 65526..65535 bytes.
        std::vector<Bytes> raw;
        for (std::size_t run = 200; run < 4000 && raw.empty(); ++run) {
            Bytes candidate = Noise(65536, 91);  // the tuned block, then compressible data
            std::memset(candidate.data(), 0, run);
            const auto rest = Payload(2 * 65536, 92);
            candidate.insert(candidate.end(), rest.begin(), rest.end());
            LZ4F_preferences_t prefs{};
            prefs.frameInfo.blockSizeID = LZ4F_max64KB;
            prefs.frameInfo.blockMode = LZ4F_blockIndependent;
            prefs.compressionLevel = 9;
            Bytes frame(LZ4F_compressFrameBound(candidate.size(), &prefs));
            frame.resize(LZ4F_compressFrame(frame.data(), frame.size(), candidate.data(), candidate.size(), &prefs));
            std::uint32_t first = 0;
            std::memcpy(&first, frame.data() + 7, 4);
            if (!(first & 0x80000000u) && first >= 65526 && first <= 65535) raw.push_back(candidate);
        }
        CHECK(raw.size() == 1);
        if (raw.size() == 1) {
            const auto src = g.root / "Starving - Main.ba2", lz = g.root / "Starving - Main.lz4.ba2";
            MakeArchiveFrom(src, false, raw, { true });
            CHECK(Repack::Convert(src, lz, Repack::Target::kLz4, 1).empty());  // the exact reader replay passes
            CHECK(Contents(lz) == raw);
            std::ifstream in(lz, std::ios::binary);
            Ba2::Table t;
            CHECK(Ba2::ReadTable(in, t).empty() && t.entries.size() == 1 && t.entries[0].packedSize > 7);
            if (t.entries.size() == 1 && t.entries[0].packedSize > 7) {
                Bytes frame(t.entries[0].packedSize);
                in.seekg(static_cast<std::streamoff>(t.entries[0].offset));
                in.read(reinterpret_cast<char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
                std::size_t at = 7;
                bool limited = true;
                for (;;) {
                    std::uint32_t word = 0;
                    std::memcpy(&word, frame.data() + at, 4);
                    if (!word) break;
                    const auto size = word & 0x7FFFFFFFu;
                    limited &= (word & 0x80000000u) || size <= 65525;
                    at += 4 + size;
                }
                CHECK(limited);
            }
        }
    }

    // ── Hard links outside Vortex (another mod manager's deployment) are never changed where they are: ──
    // ── only a copy in a zip takes them ──────────────────────────────────────────────────────────────
    {
        Game g("hard-links");
        const auto shared = g.root / "Staging";
        fs::create_directories(shared);
        const auto linked = g.data / "Mod - Textures.ba2";
        CHECK(CreateHardLinkW((shared / "Mod - Textures.ba2").c_str(), linked.c_str(), nullptr) != FALSE);
        CHECK(RepackJob::LinkCount(linked) == 2 && RepackJob::LinkCount(g.data / "Mod - Main.ba2") == 1);
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.ba2");
        CHECK(plan.hardLinked.empty() && plan.toCopy.size() == 1 && plan.toCopy[0].path.filename() == "Mod - Textures.ba2");
        CHECK(plan.otherManager == L"your mod manager" && plan.OfferCount() == 2 && plan.ForZip().Count() == 2);
        const auto before = ReadFile(linked);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 1);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(ReadFile(linked) == before && ReadFile(shared / "Mod - Textures.ba2") == before && RepackJob::LinkCount(linked) == 2);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4);
    }

    // ── Only archives the game loads are offered ─────────────────────────
    {
        Game g("load-order");  // Mod - Main/Textures need repacking; Plain - Main does not
        MakeArchive(g.data / "Inactive - Main.ba2", false, { 40'000 }, { true }, 50);
        MakeArchive(g.data / "Loose.ba2", false, { 40'000 }, { true }, 51);
        MakeArchive(g.data / "Listed.ba2", false, { 40'000 }, { true }, 52);
        WriteFile(g.root / "Fallout4_Default.ini", Text("[Archive]\r\nsResourceIndexFileList=Fallout4 - Textures1.ba2\r\n"
                                                        "SResourceArchiveList=Fallout4 - Meshes.ba2\r\n"
                                                        "sGeometryPackageList=Custom - Geometry.csg\r\n"));
        WriteFile(g.root / "Fallout4Custom.ini", Text("[Archive]\r\nsResourceArchiveList2=Listed.ba2, Fallout4 - Animations.ba2\r\n"));
        WriteFile(g.root / "Fallout4.ccc", Text("ccFoo.esl\r\n"));
        WriteFile(g.root / "plugins.txt", Text("\xEF\xBB\xBF# comment\r\n*Mod.esp\r\nInactive.esp\r\n"));
        LoadOrder::Sources s;
        s.pluginsTxt = g.root / "plugins.txt";
        s.inis = { g.root / "Fallout4_Default.ini", g.root / "Fallout4Custom.ini" };
        s.ccc = g.root / "Fallout4.ccc";
        s.masters = { L"Fallout4.esm" };
        const auto loaded = LoadOrder::Archives(s);
        CHECK(loaded.Contains(L"listed.ba2") && loaded.Contains(L"fallout4 - meshes.ba2"));  // INI lists, the custom one adds
        CHECK(loaded.Contains(L"custom - geometry.csg") && loaded.Contains(L"mod - geometry.csg"));
        CHECK(loaded.Contains(L"mod - main.ba2") && loaded.Contains(L"mod - textures.ba2"));  // named after an active plugin
        CHECK(loaded.Contains(L"fallout4 - textures1.ba2") && loaded.Contains(L"ccfoo - main.ba2"));
        CHECK(loaded.Contains(L"mod - voices_en.ba2"));
        CHECK(!loaded.Contains(L"inactive - main.ba2") && !loaded.Contains(L"loose.ba2") && !loaded.Contains(L"mod.ba2"));
        const auto plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.loadOrderKnown && plan.notLoaded == 3);  // Inactive - Main, Loose, Plain - Main
        CHECK(plan.toRepack.size() == 3);  // Listed, Mod - Main, Mod - Textures
        CHECK(!LoadOrder::Locate(g.data));  // no game executable: not a Fallout 4 install, every archive counts
        WriteFile(g.root / "Fallout4.exe", Bytes(16, 0));
        const auto located = LoadOrder::Locate(g.data);
        CHECK(located && located->masters.size() == 8 && located->ccc == g.root / "Fallout4.ccc");
        fs::remove(g.root / "Fallout4.exe");
        WriteFile(g.root / "Fallout4VR.exe", Bytes(16, 0));
        const auto vr = LoadOrder::Locate(g.data);
        CHECK(vr && vr->masters.size() == 2 && vr->masters[1] == L"Fallout4_VR.esm");
        CHECK(vr && vr->pluginsTxt.parent_path().filename() == L"Fallout4VR");

        // Plugin names beyond ASCII: the game, LOOT and Mod Organizer write plugins.txt in the ANSI
        // code page, other tools in UTF-8. Both are read, and neither stops the load-order check.
        const auto acp = [](const std::string& a_bytes) {
            std::wstring w(a_bytes.size(), L'\0');
            w.resize(static_cast<std::size_t>(MultiByteToWideChar(CP_ACP, 0, a_bytes.data(), static_cast<int>(a_bytes.size()),
                w.data(), static_cast<int>(w.size()))));
            return w;
        };
        WriteFile(g.root / "plugins.txt", Text("# ANSI\r\n*Caf\xE9.esp\r\n*Mod.esp\r\n"));
        bool threw = false;
        LoadOrder::Loaded ansi;
        try {
            ansi = LoadOrder::Archives(s);
        } catch (...) {
            threw = true;
        }
        CHECK(!threw && ansi.Contains(acp("caf\xE9 - main.ba2")) && ansi.Contains(L"mod - main.ba2"));
        WriteFile(g.root / "plugins.txt", Text("*\xC3\xA9t\xC3\xA9.esp\r\n"));
        const auto utf8 = LoadOrder::Archives(s);
        CHECK(utf8.Contains(L"\u00E9t\u00E9 - main.ba2") && utf8.Contains(L"\u00E9t\u00E9 - textures.ba2"));
    }

    // ── Faster File Copy is switched off in its INI, other settings kept ─
    {
        const auto dir = TestRoot() / "ffc";
        fs::create_directories(dir);
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kNotInstalled);
        WriteFile(dir / "FasterFileCopyFO4.dll", Bytes(16, 0));
        // Its own INI's style: '#' comments, spaces around '=', true/false.
        WriteFile(dir / "FasterFileCopyFO4.ini", Text("[General]\r\n# Master on/off.\r\nbEnabled = true\r\n"
                                                      "bBaselineMode = false\r\n\r\n[Archives]\r\nbEnableMmap = true\r\n"));
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kTurnedOff);
        wchar_t buf[16]{};
        GetPrivateProfileStringW(L"General", L"bEnabled", L"", buf, 16, (dir / "FasterFileCopyFO4.ini").c_str());
        CHECK(std::wstring(buf) == L"false");
        GetPrivateProfileStringW(L"Archives", L"bEnableMmap", L"", buf, 16, (dir / "FasterFileCopyFO4.ini").c_str());
        CHECK(std::wstring(buf) == L"true");
        const auto text = TextOf(dir / "FasterFileCopyFO4.ini");
        CHECK(text.find("bEnabled = true") == std::string::npos && text.find("# Master on/off.") != std::string::npos);
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kAlreadyOff);
        fs::remove(dir / "FasterFileCopyFO4.ini");  // no INI yet: Faster File Copy's defaults, enabled
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kTurnedOff);
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kAlreadyOff);
    }

    // ── Archives a Vortex deployment manifest lists are left as they are ─
    {
        Game g("vortex");
        // Vortex's format, with an escaped character and a file in a subfolder.
        WriteFile(g.data / "vortex.deployment.json",
            Text("{\r\n  \"version\": 2,\r\n  \"deploymentMethod\": \"move\",\r\n  \"files\": [\r\n"
                 "    {\"relPath\": \"Mod - Te\\u0078tures.ba2\", \"source\": \"Mod-1\", \"time\": 1},\r\n"
                 "    {\"relPath\" : \"textures\\\\a\\\\one.dds\", \"source\": \"Mod-1\", \"time\": 1}\r\n"
                 "  ]\r\n}\r\n"));
        const auto listed = RepackJob::VortexDeployed(g.data);
        CHECK(listed.size() == 2 && listed[0] == L"mod - textures.ba2" && listed[1] == L"textures\\a\\one.dds");

        // A character outside the BMP (a surrogate pair) and an unpaired surrogate never throw.
        fs::create_directories(g.root / "Odd");
        WriteFile(g.root / "Odd" / "vortex.deployment.json",
            Text("{\"deploymentMethod\": \"move\", \"files\": [{\"relPath\": \"A \\ud83d\\ude00.ba2\", "
                 "\"source\": \"x\"}, {\"relPath\": \"B \\ud800.ba2\", \"source\": \"y\"}]}"));
        const auto odd = RepackJob::VortexDeployed(g.root / "Odd");
        CHECK(odd.size() == 2 && odd[0] == L"a \U0001F600.ba2" && odd[1] == L"b \uFFFD.ba2");
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.ba2");
        CHECK(plan.vortexDeployed.size() == 1 && plan.vortexDeployed[0] == "Mod - Textures.ba2");
    }

    // ── Vortex hard-link deployment: copies go into our own Vortex mod ───
    {
        Game g("vortex-staged");  // Mod - Main.ba2 stays a real file in Data (a base game archive)
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.ba2");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            fs::remove(g.data / name);
            fs::create_hard_link(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            WriteFile(g.data / "vortex.deployment.json",
                Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                     "\"Mod - Textures.ba2\", \"source\": \"" + a_source + "\", \"time\": 1}]}"));
        };
        fs::create_directories(staging / "ModA-1-0");
        fs::copy_file(g.data / name, staging / "ModA-1-0" / name);
        deploy(staging / "ModA-1-0" / name, "ModA-1-0");

        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.ba2");
        CHECK(plan.toVortexMod.size() == 1 && plan.toVortexMod[0].path.filename() == name);
        CHECK(plan.vortexModDir == modDir && plan.hardLinked.empty() && plan.Count() == 2);
        CHECK(plan.NeededBytes(RepackJob::Mode::kReplace) > plan.vortexEstimatedBytes);
        std::size_t lastIndex = 0, lastCount = 0;
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2,
            [&](std::size_t i, std::size_t n, const std::string&, std::uint64_t, std::uint64_t) { lastIndex = i, lastCount = n; });
        CHECK(r.done == 2 && r.failed == 0 && lastIndex == 1 && lastCount == 2 && r.vortexDone == 1);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4);  // in place
        CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));  // the mod's own file untouched
        CHECK(ReadFile(staging / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        CHECK(RepackJob::LinkCount(g.data / name) == 2);
        CHECK(CodecOf(modDir / name) == Ba2::Codec::kLz4 && Contents(modDir / name) == Contents(g.root / "Originals" / name));
        CHECK(SameMetadata(modDir / name, g.root / "Originals" / name));
        CHECK(fs::exists(plan.toolDir / "vortex-sources.txt") && !fs::exists(modDir / "meta.ini"));
        CHECK(std::distance(fs::directory_iterator(modDir), fs::directory_iterator{}) == 1);  // only the archive

        // Not enabled and deployed yet: remind, don't repack again.
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.size() == 1 && plan.alreadyRepacked == 1);

        // Deployed, winning the conflict: Data links our copy.
        deploy(modDir / name, "Faster Archives - Repacked");
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty() && plan.alreadyRepacked == 2);

        // The mod is updated into a new staging folder (Vortex names them by version).
        fs::remove_all(staging / "ModA-1-0");
        fs::create_directories(staging / "ModA-1-1");
        MakeArchive(staging / "ModA-1-1" / name, true, { 200'000, 100'000 }, { true, true }, 55);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.empty() && plan.toVortexMod.size() == 1);
        CHECK(plan.Count() == 1 && fs::equivalent(plan.toVortexMod[0].path, staging / "ModA-1-1" / name));
        r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 1);
        CHECK(r.done == 1 && r.failed == 0 && !fs::exists(plan.backupDir / name));
        CHECK(Contents(modDir / name) == Contents(staging / "ModA-1-1" / name));
        // Data linked our copy: the new one was written into that same file, so the
        // game has it at once and Vortex still finds its own link (nothing to deploy).
        CHECK(r.updatedInPlace == 1 && r.vortexDone == 0);
        CHECK(fs::equivalent(g.data / name, modDir / name) && RepackJob::LinkCount(modDir / name) == 2);
        CHECK(!fs::exists(modDir / (name.wstring() + L".lz4-new")));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty() && plan.alreadyRepacked == 2);

        // An update the player declines: removing our copy would leave it in
        // Data (a hard link), so the updated original's bytes go into that same
        // file. The game uses the update, Vortex keeps its link, no new offer.
        MakeArchive(staging / "ModA-1-1" / name, true, { 200'000, 100'000 }, { true, true }, 56);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        CHECK(RepackJob::RememberDeclined(plan) == 1);
        CHECK(ReadFile(g.data / name) == ReadFile(staging / "ModA-1-1" / name));
        CHECK(fs::equivalent(g.data / name, modDir / name) && RepackJob::LinkCount(modDir / name) == 2);
        CHECK(!fs::exists(modDir / (name.wstring() + L".lz4-new")));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty());
        // The next update is offered again; repacked, it is written into that same file.
        MakeArchive(staging / "ModA-1-1" / name, true, { 200'000, 100'000 }, { true, true }, 55);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 1);
        CHECK(r.done == 1 && r.updatedInPlace == 1 && CodecOf(g.data / name) == Ba2::Codec::kLz4);
        CHECK(fs::equivalent(g.data / name, modDir / name) && RepackJob::LinkCount(modDir / name) == 2);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);

        // Stopped while writing into the deployed file: the next start finishes it
        // from the complete copy beside it, keeping Vortex's link.
        const auto good = ReadFile(modDir / name);
        fs::copy_file(modDir / name, modDir / (name.wstring() + L".lz4-new"));
        {
            std::fstream half(modDir / name, std::ios::binary | std::ios::in | std::ios::out);
            half.seekp(100);
            half.write("broken", 6);
        }
        CHECK(ReadFile(g.data / name) != good);
        const auto notes = RepackJob::Recover(g.data);
        CHECK(notes.size() == 1 && notes[0].find("finished writing") != std::string::npos);
        CHECK(ReadFile(g.data / name) == good && fs::equivalent(g.data / name, modDir / name));
        CHECK(!fs::exists(modDir / (name.wstring() + L".lz4-new")));

        // A Vortex-only run adds the Vortex part to the restore instructions once and
        // keeps what they say about the archives repacked in place.
        const auto howTo = plan.toolDir / "How to restore.txt";
        RepackJob::WriteRestoreInstructions(RepackJob::BuildPlan(g.data), RepackJob::Mode::kBackup, "restore");
        CHECK(TextOf(howTo).find("Vortex") != std::string::npos);
        auto vortexOnly = RepackJob::BuildPlan(g.data);
        vortexOnly.toVortexMod.emplace_back();
        const auto before = TextOf(howTo);
        RepackJob::WriteRestoreInstructions(vortexOnly, RepackJob::Mode::kBackup, "restore");
        CHECK(TextOf(howTo) == before);  // already there: unchanged

        // The mod is updated to a version with nothing compressed: our old copy
        // would keep overriding it, so it is replaced by a copy of the new one.
        MakeArchive(staging / "ModA-1-1" / name, true, { 5'000, 5'000 }, { false, false }, 90);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1 && CodecOf(staging / "ModA-1-1" / name) == Ba2::Codec::kNone);
        r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 1);
        CHECK(r.done == 1 && r.updatedInPlace == 1 && Contents(modDir / name) == Contents(staging / "ModA-1-1" / name));
        // That plain copy is still recognised as ours, so a later update is seen too.
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty() && plan.alreadyRepacked == 2);
        MakeArchive(staging / "ModA-1-1" / name, true, { 150'000, 60'000 }, { true, true }, 66);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1 && plan.toVortexMod[0].info.NeedsRepack());

        r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 1);
        CHECK(r.done == 1 && r.updatedInPlace == 1 && CodecOf(g.data / name) == Ba2::Codec::kLz4);

        // Restore converts the in-place archive back (no backup in replace mode), converts the copy Vortex
        // deploys from our mod back in that same file (the link and its times kept, so nothing the game or
        // xEdit reads stays repacked), and names the Vortex mod for the player to remove in Vortex.
        const auto copyTime = fs::last_write_time(modDir / name);
        const auto want = Contents(modDir / name);
        r = RepackJob::Restore(g.data, 2);
        bool named = false, linkLeft = false;
        for (const auto& m : r.messages) {
            named |= m.find("Vortex mod") != std::string::npos;
            linkLeft |= m.find("deploys it as a link") != std::string::npos;
        }
        CHECK(named && !linkLeft && r.vortexModLeft && r.vortexCopies == 1 && r.failed == 0);
        CHECK(fs::exists(modDir / name) && CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(fs::equivalent(g.data / name, modDir / name) && CodecOf(g.data / name) == Ba2::Codec::kZlib);
        CHECK(Contents(modDir / name) == want && fs::last_write_time(modDir / name) == copyTime);
        CHECK(!Leftovers(modDir) && !fs::exists(plan.toolDir / "staging"));
        // A link to anything else (not our copy) is still left alone, and now named in the run log too.
    }

    // ── Vortex: every archive, the game's own too, as copies in our Vortex mod (kVortexCopies). Nothing ──
    // ── in Data changes; the copies wait for a deploy; deployed, Vortex keeps the game's original as ──────
    // ── X.ba2.vortex_backup; a restore converts the deployed copies back, the originals stay ─────────────
    {
        Game g("vortex-copies");  // Mod - Main.ba2 is a game archive in Data; Mod - Textures.ba2 comes from ModA
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto main = fs::path("Mod - Main.ba2"), tex = fs::path("Mod - Textures.ba2");
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        const auto manifest = [&](const std::string& a_files) {
            WriteFile(g.data / "vortex.deployment.json",
                Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [" + a_files + "]}"));
        };
        fs::create_directories(staging / "ModA-1-0");
        fs::copy_file(g.data / tex, staging / "ModA-1-0" / tex);
        fs::remove(g.data / tex);
        fs::create_hard_link(staging / "ModA-1-0" / tex, g.data / tex);
        manifest("{\"relPath\": \"Mod - Textures.ba2\", \"source\": \"ModA-1-0\", \"time\": 1}");

        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.size() == 1);
        CHECK(plan.FinalGrowth(M::kVortexCopies) == plan.FinalGrowth(M::kBackup) && plan.Fits(M::kVortexCopies));
        CHECK(plan.NeededBytes(M::kVortexCopies) >= plan.estimatedBytes + plan.vortexEstimatedBytes);
        const auto r = RepackJob::Apply(plan, M::kVortexCopies, 2);
        CHECK(r.done == 2 && r.failed == 0 && r.vortexDone == 2);
        CHECK(ReadFile(g.data / main) == ReadFile(g.root / "Originals" / main));  // the game's own untouched
        CHECK(ReadFile(staging / "ModA-1-0" / tex) == ReadFile(g.root / "Originals" / tex));
        for (const auto& n : { main, tex }) {
            CHECK(CodecOf(modDir / n) == Ba2::Codec::kLz4 && Contents(modDir / n) == Contents(g.root / "Originals" / n));
        }
        CHECK(!fs::exists(plan.backupDir) && !fs::exists(plan.toolDir / "repacked.txt"));

        // Not deployed yet: both copies wait, nothing is offered again.
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.size() == 2);

        // Vortex deploys our mod: the game's original kept as X.ba2.vortex_backup, Data links our copies.
        fs::rename(g.data / main, g.data / "Mod - Main.ba2.vortex_backup");
        fs::create_hard_link(modDir / main, g.data / main);
        fs::remove(g.data / tex);
        fs::create_hard_link(modDir / tex, g.data / tex);
        manifest("{\"relPath\": \"Mod - Main.ba2\", \"source\": \"Faster Archives - Repacked\", \"time\": 1},"
                 "{\"relPath\": \"Mod - Textures.ba2\", \"source\": \"Faster Archives - Repacked\", \"time\": 1}");
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty() && plan.alreadyRepacked == 2);
        CHECK(plan.orphanedCopies.empty() && plan.disabledCopies.empty());

        // A restore converts the deployed copies back where Vortex links them; the originals stay for Vortex.
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.failed == 0 && back.vortexCopies == 2 && back.vortexModLeft);
        CHECK(CodecOf(g.data / main) == Ba2::Codec::kZlib && fs::equivalent(g.data / main, modDir / main));
        CHECK(Contents(g.data / main) == Contents(g.root / "Originals" / main));
        CHECK(ReadFile(g.data / "Mod - Main.ba2.vortex_backup") == ReadFile(g.root / "Originals" / main));

        // Without the Vortex mods' archives, only the game's: still copies.
        RepackJob::WriteRestoreInstructions(plan, M::kVortexCopies, "restore");
        CHECK(TextOf(plan.toolDir / "How to restore.txt").find(".vortex_backup") != std::string::npos);
    }

    // ── Vortex: a copy must not outlive its mod, or keep a mod that is off ─
    {
        Game g("vortex-leftovers");
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.ba2");
        const auto hi = staging / "Hi" / name;
        const auto lo = staging / "Lo" / name;
        const auto loaded = [] { LoadOrder::Loaded l; l.prefixes = { L"mod - " }; return l; }();
        const auto iniListed = [] { LoadOrder::Loaded l; l.names = { L"mod - textures.ba2" }; return l; }();
        // Vortex's manifest: file, mod, file, mod... Only winners are listed.
        const auto manifest = [&](const std::vector<std::pair<std::string, std::string>>& a_files) {
            std::string path = staging.string(), escaped, files;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            for (const auto& [rel, source] : a_files)
                files += (files.empty() ? "" : ", ") + ("{\"relPath\": \"" + rel + "\", \"source\": \"" + source + "\", \"time\": 1}");
            WriteFile(g.data / "vortex.deployment.json",
                Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [" + files + "]}"));
        };
        const auto linkInData = [&](const fs::path& a_from) {
            fs::remove(g.data / name);
            fs::create_hard_link(a_from, g.data / name);
        };
        fs::remove(g.data / "Mod - Main.ba2");  // only the mod's archive here
        fs::create_directories(hi.parent_path());
        fs::copy_file(g.data / name, hi);
        WriteFile(hi.parent_path() / "readme.txt", Bytes(16, 1));

        // Repacked from Hi, then our mod deployed over it. Hi's readme is deployed: Hi is on.
        linkInData(hi);
        manifest({ { "Mod - Textures.ba2", "Hi" }, { "readme.txt", "Hi" } });
        auto plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.toVortexMod.size() == 1);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 1);
        linkInData(modDir / name);
        manifest({ { "Mod - Textures.ba2", "Faster Archives - Repacked" }, { "readme.txt", "Hi" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 1 && plan.disabledCopies.empty() && plan.orphanedCopies.empty());
        // The manifest's folder names are matched whatever their case.
        CHECK(RepackJob::ReadVortexDeployment(g.data).deployedMods.count(L"hi") == 1);

        // Hi off: its readme is deployed by nobody. The game loads the archive and nothing else holds it.
        manifest({ { "Mod - Textures.ba2", "Faster Archives - Repacked" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.size() == 1 && plan.alreadyRepacked == 0);
        CHECK(RepackJob::BuildPlan(g.data, {}, &iniListed).disabledCopies.empty());  // the game may need it to start
        CHECK(RepackJob::BuildPlan(g.data).disabledCopies.empty());                  // the load order not known
        const LoadOrder::Loaded none;
        CHECK(RepackJob::BuildPlan(g.data, {}, &none).disabledCopies.empty());       // the game does not load it

        // Hi off, a deployed mod holds another version: renewed from that one.
        fs::create_directories(lo.parent_path());
        MakeArchive(lo, true, { 150'000, 60'000 }, { true, true }, 96);
        WriteFile(lo.parent_path() / "lo.txt", Bytes(16, 2));
        manifest({ { "Mod - Textures.ba2", "Faster Archives - Repacked" }, { "lo.txt", "Lo" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.toVortexMod.size() == 1 && fs::equivalent(plan.toVortexMod[0].path, lo) && plan.disabledCopies.empty());
        // That mod is off as well, its own file deployed by nobody: nothing else holds it.
        manifest({ { "Mod - Textures.ba2", "Faster Archives - Repacked" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.size() == 1);
        // That mod holds only this archive: whether it is on cannot be told. Left as it is.
        fs::remove(lo.parent_path() / "lo.txt");
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.empty() && plan.alreadyRepacked == 1);
        fs::remove_all(lo.parent_path());

        // Hi holds nothing else, so its deployment proves nothing: counts as on.
        fs::remove(hi.parent_path() / "readme.txt");
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.empty() && plan.alreadyRepacked == 1);

        // Hi off again: removed from Data and from the staging folder, and its record.
        WriteFile(hi.parent_path() / "readme.txt", Bytes(16, 1));
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(RepackJob::RemoveLeftoverCopies(plan).size() == 1);
        CHECK(!fs::exists(g.data / name) && !fs::exists(modDir / name) && fs::exists(hi));
        CHECK(TextOf(plan.toolDir / "vortex-sources.txt").find("Mod - Textures") == std::string::npos);

        // Made again, then the mod deleted: no mod folder holds it any more.
        linkInData(hi);
        manifest({ { "Mod - Textures.ba2", "Hi" }, { "readme.txt", "Hi" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.toVortexMod.size() == 1 && RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 1);
        linkInData(modDir / name);
        manifest({ { "Mod - Textures.ba2", "Faster Archives - Repacked" } });
        fs::remove_all(hi.parent_path());
        plan = RepackJob::BuildPlan(g.data);  // found without the load order: the plugin went with the mod
        CHECK(plan.Count() == 0 && plan.orphanedCopies.size() == 1 && plan.alreadyRepacked == 0);
        CHECK(RepackJob::BuildPlan(g.data, {}, &iniListed).orphanedCopies.empty());
        CHECK(RepackJob::RemoveLeftoverCopies(plan).size() == 1);
        CHECK(!fs::exists(g.data / name) && !fs::exists(modDir / name));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.orphanedCopies.empty() && plan.disabledCopies.empty());
    }

    // ── Vortex: only the game's own archives (bRepackModArchives=0) ───────
    // The Vortex mods' archives are left as they are and never offered, so no
    // copies are made and nothing comes back on the next start.
    {
        Game g("vortex-game-only");  // Mod - Main.ba2 stays a real file in Data (a base game archive)
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.ba2");
        fs::create_directories(staging / "ModA-1-0");
        fs::copy_file(g.data / name, staging / "ModA-1-0" / name);
        fs::remove(g.data / name);
        fs::create_hard_link(staging / "ModA-1-0" / name, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        WriteFile(g.data / "vortex.deployment.json",
            Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                 "\"Mod - Textures.ba2\", \"source\": \"ModA-1-0\", \"time\": 1}]}"));

        const auto both = RepackJob::BuildPlan(g.data);
        CHECK(both.toRepack.size() == 1 && both.toVortexMod.size() == 1 && both.modsLeftOut.empty());
        const auto gameOnly = RepackJob::BuildPlan(g.data, {}, nullptr, false);
        CHECK(gameOnly.toRepack.size() == 1 && gameOnly.toVortexMod.empty() && gameOnly.vortexEstimatedBytes == 0);
        CHECK(gameOnly.modsLeftOut.size() == 1 && gameOnly.modsLeftOut[0] == "Mod - Textures.ba2");
        CHECK(gameOnly.NeededBytes(RepackJob::Mode::kBackup) < both.NeededBytes(RepackJob::Mode::kBackup));
        // The dialog's untick gives the same plan.
        const auto trimmed = both.WithoutModArchives();
        CHECK(trimmed.Count() == 1 && trimmed.modsLeftOut == gameOnly.modsLeftOut);
        CHECK(trimmed.NeededBytes(RepackJob::Mode::kBackup) == gameOnly.NeededBytes(RepackJob::Mode::kBackup));
        const auto r = RepackJob::Apply(trimmed, RepackJob::Mode::kReplace, 2);
        CHECK(r.done == 1 && r.failed == 0 && r.vortexDone == 0);
        CHECK(!fs::exists(staging / "Faster Archives - Repacked"));  // no copies
        CHECK(ReadFile(staging / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));  // the mod untouched
        const auto again = RepackJob::BuildPlan(g.data, {}, nullptr, false);
        CHECK(again.Count() == 0 && again.modsLeftOut.size() == 1 && again.alreadyRepacked == 1);
    }

    // ── Vortex in place: the game's own archive replaced in Data, a mod's ─
    // ── in Vortex's staging folder, written into the hard-linked file ─────
    {
        Game g("vortex-inplace");
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.ba2");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        fs::remove(g.data / name);
        fs::create_hard_link(staged, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        WriteFile(g.data / "vortex.deployment.json",
            Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                 "\"Mod - Textures.ba2\", \"source\": \"ModA-1-0\", \"time\": 1}]}"));

        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.size() == 1);
        using M = RepackJob::Mode;
        CHECK(plan.FinalGrowth(M::kVortexInPlace) < plan.FinalGrowth(M::kReplace));
        CHECK(plan.Fits(M::kVortexInPlace));
        const auto timeBefore = fs::last_write_time(staged);
        const auto r = RepackJob::Apply(plan, M::kVortexInPlace, 2);
        CHECK(r.done == 2 && r.failed == 0 && r.vortexDone == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4);
        CHECK(CodecOf(staged) == Ba2::Codec::kLz4 && Contents(staged) == Contents(g.root / "Originals" / name));
        CHECK(RepackJob::LinkCount(g.data / name) == 2 && CodecOf(g.data / name) == Ba2::Codec::kLz4);  // still one file
        CHECK(fs::last_write_time(staged) == timeBefore);  // its own times: Vortex sees no change
        CHECK(!fs::exists(staging / "Faster Archives - Repacked"));  // no copies
        CHECK(!Leftovers(staged.parent_path()) && !fs::exists(plan.toolDir / "staging"));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 2);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);

        // Interrupted while writing into the linked file: the next start finishes
        // it and gives the file back the times recorded before the write.
        const auto complete = ReadFile(staged);
        WIN32_FILE_ATTRIBUTE_DATA times{};
        GetFileAttributesExW(staged.c_str(), GetFileExInfoStandard, &times);
        const auto u64 = [](const FILETIME& a_t) {
            return std::to_string((static_cast<unsigned long long>(a_t.dwHighDateTime) << 32) | a_t.dwLowDateTime);
        };
        WriteFile(fs::path(staged.wstring() + L".lz4-new"), complete);
        {
            std::fstream half(g.data / name, std::ios::in | std::ios::out | std::ios::binary);  // the same file
            const std::string zeros(4096, '\0');
            half.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        }
        CHECK(ReadFile(staged) != complete);
        {
            const auto line = u64(times.ftCreationTime) + " " + u64(times.ftLastAccessTime) + " " + u64(times.ftLastWriteTime);
            const auto marker = staged.u8string() + u8"\n" + staged.u8string() + u8"\n" +
                                std::u8string(line.begin(), line.end());
            WriteFile(plan.toolDir / "staging", Bytes(marker.begin(), marker.end()));
        }
        RepackJob::Recover(g.data);
        CHECK(ReadFile(staged) == complete && RepackJob::LinkCount(g.data / name) == 2);
        CHECK(fs::last_write_time(staged) == timeBefore);
        CHECK(!fs::exists(fs::path(staged.wstring() + L".lz4-new")) && !fs::exists(plan.toolDir / "staging"));

        // Restore, from outside any mod manager: both back to zlib, the link kept.
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.failed == 0 && back.converted == 2);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(CodecOf(staged) == Ba2::Codec::kZlib && Contents(staged) == Contents(g.root / "Originals" / name));
        CHECK(RepackJob::LinkCount(g.data / name) == 2 && fs::last_write_time(staged) == timeBefore);
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 0);
        for (const auto& m : back.messages) CHECK(m.find("deploys it as a link") == std::string::npos);
    }

    // ── MO2: only the game's own archives (bRepackModArchives=0) ─────────
    // Under MO2 every archive becomes a copy; the real location tells the
    // game's own archives (base game, DLC, Creation Club) from a mod's.
    {
        Game g("mo2-game-only");  // Mod - Main.ba2 is the game's own; Mod - Textures.ba2 comes from ModA
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        g_modsRoot = g.root / "mods";
        fs::create_directories(g_modsRoot / "ModA");
        fs::copy_file(g.data / "Mod - Textures.ba2", g_modsRoot / "ModA" / "Mod - Textures.ba2");
        RepackJob::SetRealPathProbe(ModArchiveRealPath);

        const auto both = RepackJob::BuildPlan(g.data, modDir);
        CHECK(both.toRepack.size() == 2 && both.ModArchiveCount() == 1 && both.modsLeftOut.empty());
        const auto gameOnly = RepackJob::BuildPlan(g.data, modDir, nullptr, false);
        CHECK(gameOnly.toRepack.size() == 1 && gameOnly.toRepack[0].path.filename() == "Mod - Main.ba2");
        CHECK(gameOnly.modsLeftOut.size() == 1 && gameOnly.modsLeftOut[0] == "Mod - Textures.ba2");
        // The dialog's choice gives the same plan.
        const auto trimmed = both.WithoutModArchives();
        CHECK(trimmed.Count() == 1 && trimmed.ModArchiveCount() == 0 && trimmed.estimatedBytes == gameOnly.estimatedBytes);
        CHECK(trimmed.NeededBytes(RepackJob::Mode::kMo2Mod) < both.NeededBytes(RepackJob::Mode::kMo2Mod));
        const auto r = RepackJob::Apply(trimmed, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(fs::exists(modDir / "Mod - Main.ba2") && !fs::exists(modDir / "Mod - Textures.ba2"));  // no copy of the mod's
        const auto again = RepackJob::BuildPlan(g.data, modDir, nullptr, false);
        CHECK(again.Count() == 0 && again.modsLeftOut.size() == 1 && again.awaitingEnable.size() == 1);
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── MO2 in place: the game's own archive replaced in Data, a mod's in ─
    // ── its own folder, no copies; a restore outside MO2 finds both ───────
    {
        Game g("mo2-inplace");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto toolDir = g.root / "Faster Archives";
        g_modsRoot = g.root / "mods";
        const auto modFile = g_modsRoot / "ModA" / "Mod - Textures.ba2";
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / "Mod - Textures.ba2", modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);

        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 2 && !plan.toRepack[0].fromMod && plan.toRepack[1].fromMod);  // the game's own first
        using M = RepackJob::Mode;
        CHECK(plan.FinalGrowth(M::kMo2InPlace) < plan.FinalGrowth(M::kMo2GameInPlace));
        CHECK(plan.FinalGrowth(M::kMo2GameInPlace) < plan.FinalGrowth(M::kMo2Mod));
        CHECK(plan.Fits(M::kMo2InPlace) && plan.GameNeededBytes(M::kMo2InPlace) == 0);  // one drive

        const auto r = RepackJob::Apply(plan, M::kMo2InPlace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && CodecOf(modFile) == Ba2::Codec::kLz4);
        CHECK(Contents(g.data / "Mod - Main.ba2") == Contents(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(Contents(modFile) == Contents(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(!fs::exists(modDir / "Mod - Main.ba2") && !fs::exists(modDir / "Mod - Textures.ba2"));  // no copies
        CHECK(!Leftovers(g.data) && !Leftovers(modFile.parent_path()));
        CHECK(!fs::exists(toolDir / "work") && !fs::exists(toolDir / "staging"));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 2);
        CHECK(TextOf(toolDir / "mods-repacked.txt").find("ModA") != std::string::npos);  // its real place
        RepackJob::WriteRestoreInstructions(plan, M::kMo2InPlace, "restore");
        CHECK(TextOf(toolDir / "How to restore.txt").find("mods' own folders") != std::string::npos);

        // MO2's view of Data shows the mod's repacked file: nothing left to offer.
        fs::copy_file(modFile, g.data / "Mod - Textures.ba2", fs::copy_options::overwrite_existing);
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);
        // The mod is updated (reinstalled): offered again, as replaced.
        fs::copy_file(g.root / "Originals" / "Mod - Textures.ba2", modFile, fs::copy_options::overwrite_existing);
        fs::copy_file(modFile, g.data / "Mod - Textures.ba2", fs::copy_options::overwrite_existing);
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 1 && plan.replaced.size() == 1 && plan.replaced[0] == "Mod - Textures.ba2");
        CHECK(RepackJob::Apply(plan, M::kMo2InPlace, 2).done == 1 && CodecOf(modFile) == Ba2::Codec::kLz4);

        // A restore from outside MO2: the game's own in Data, the mod's at its real place.
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.failed == 0 && back.converted >= 2);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib && CodecOf(modFile) == Ba2::Codec::kZlib);
        CHECK(Contents(modFile) == Contents(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 0 && !Leftovers(modFile.parent_path()));
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── MO2: the game's own archives in place, the mods' as copies; a ─────
    // ── restore under MO2 converts the first back and removes the copies ──
    {
        Game g("mo2-game-inplace");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto toolDir = g.root / "Faster Archives";
        g_modsRoot = g.root / "mods";
        const auto modFile = g_modsRoot / "ModA" / "Mod - Textures.ba2";
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / "Mod - Textures.ba2", modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);

        const auto plan = RepackJob::BuildPlan(g.data, modDir);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2GameInPlace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && !fs::exists(modDir / "Mod - Main.ba2"));
        CHECK(CodecOf(modDir / "Mod - Textures.ba2") == Ba2::Codec::kLz4);  // a copy of the mod's archive
        CHECK(ReadFile(modFile) == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));  // the mod untouched
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 1 && !fs::exists(toolDir / "work"));
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kMo2GameInPlace, "restore");
        CHECK(fs::exists(modDir / "Faster Archives - How to restore.txt") && fs::exists(toolDir / "How to restore.txt"));

        const auto back = RepackJob::Restore(g.data, 2, {}, nullptr, modDir);
        CHECK(back.failed == 0 && back.converted == 1);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(Contents(g.data / "Mod - Main.ba2") == Contents(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(!fs::exists(modDir / "Mod - Textures.ba2"));  // the copy removed
        CHECK(ReadFile(modFile) == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 0 && !fs::exists(toolDir / "work"));
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── MO2's mods folder: a mod's file found by its file ID ─────────────
    // Current USVFS reports a mod's file by its Data path; the same file's ID
    // finds it in the mods folder. A portable instance's paths are relative.
    {
        Game g("mo2-modsdir");
        const auto mods = g.root / "My Mods";
        const auto vfs = g.root / "VirtualData";
        fs::create_directories(mods / "Some Mod");
        WriteFile(mods / "Some Mod" / "meta.ini", Bytes(8, 'x'));
        WriteFile(mods / "Some Mod" / "Some Mod - Main.ba2", Bytes(64, 1));
        fs::create_directories(vfs);
        fs::create_hard_link(mods / "Some Mod" / "Some Mod - Main.ba2", vfs / "Some Mod - Main.ba2");
        CHECK(Mo2Env::RealPath(vfs / "Some Mod - Main.ba2") == vfs / "Some Mod - Main.ba2");  // no mods folder yet
        Mo2Env::UseModsDir(mods);
        CHECK(Mo2Env::RealPath(vfs / "Some Mod - Main.ba2") == mods / "Some Mod" / "Some Mod - Main.ba2");
        CHECK(Mo2Env::FilesNamed("some mod - main.ba2").size() == 1);
        Mo2Env::UseModsDir({});

        const auto mo2 = g.root / "[STB] Mod Organizer";
        fs::create_directories(mo2 / "mods");
        const std::string ini = "[General]\r\ngamePath=@ByteArray(..\\\\)\r\n[Settings]\r\nlanguage=en\r\n";
        WriteFile(mo2 / "ModOrganizer.ini", Bytes(ini.begin(), ini.end()));
        const auto instance = Mo2Env::ReadInstance(mo2);
        CHECK(instance && fs::equivalent(instance->gameDir, g.root) && instance->modsDir == mo2 / "mods");
        CHECK(instance && instance->overwriteDir == mo2 / "overwrite");
        CHECK(instance && instance->modListFile.empty());  // no profile selected in that ini
        const std::string withProfile = "[General]\r\nselected_profile=@ByteArray(My Profile)\r\n";
        WriteFile(mo2 / "ModOrganizer.ini", Bytes(withProfile.begin(), withProfile.end()));
        const auto profiled = Mo2Env::ReadInstance(mo2);
        CHECK(profiled && profiled->modListFile == mo2 / "profiles" / "My Profile" / "modlist.txt");
    }

    // ── MO2: a mod archive recorded under its Data path (1.0.0 to 1.0.3) ─
    // Through the virtual Data folder that path opens our copy, so an updated
    // mod went unnoticed. The original is found by name among the other mods.
    {
        Game g("mo2-old-record");
        const auto mods = g.root / "mods";
        const auto modDir = mods / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.ba2");
        fs::create_directories(mods / "ModA");
        fs::copy_file(g.data / name, mods / "ModA" / name);  // ModA ships this archive
        auto plan = RepackJob::BuildPlan(g.data, modDir);  // no mods folder known: records the Data path, as 1.0.3 did
        CHECK(plan.toRepack.size() == 2);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 2);
        for (const auto* n : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {  // enabled: Data opens our copies
            fs::remove(g.data / n);
            fs::create_hard_link(modDir / n, g.data / n);
        }
        Mo2Env::UseModsDir(mods);
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2 && plan.hiddenOriginals == 1);  // Main: the game's own
        MakeArchive(mods / "ModA" / name, true, { 200'000, 90'000 }, { true, true }, 66);  // ModA is updated
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 1 && !plan.toRepack.empty() && plan.toRepack[0].path == mods / "ModA" / name);
        Mo2Env::UseModsDir({});
    }

    // ── A Vortex staging folder on another drive is checked on its own ───
    {
        RepackJob::Plan p;
        p.toRepack.emplace_back();
        p.toVortexMod.emplace_back();
        p.estimatedBytes = 7ull << 30;
        p.vortexEstimatedBytes = 22ull << 30;
        p.freeBytes = 10ull << 30;
        CHECK(!p.Fits(RepackJob::Mode::kBackup));  // one drive: 29 GB on 10 GB
        p.vortexOtherDrive = true;
        p.vortexFreeBytes = 100ull << 30;
        CHECK(p.NeededBytes(RepackJob::Mode::kBackup) == (9ull << 30) && p.Fits(RepackJob::Mode::kBackup));
        p.vortexFreeBytes = 20ull << 30;
        CHECK(!p.Fits(RepackJob::Mode::kBackup));
        p.toRepack.clear();  // Vortex only: nothing is written on the Data drive
        p.freeBytes = 0;
        p.vortexFreeBytes = 100ull << 30;
        CHECK(p.NeededBytes(RepackJob::Mode::kBackup) == 0 && p.Fits(RepackJob::Mode::kBackup));
    }

    // ── Free space is checked before every archive: the run stops, it ────
    // ── never fills the disk, and the archives done so far stay valid ────
    {
        Game g("lowspace");
        const auto plan = RepackJob::BuildPlan(g.data);
        g_fakeFree = 100ull << 30;
        RepackJob::SetFreeSpaceProbe([](const fs::path&) { return g_fakeFree; });
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 1,
            [&](std::size_t i, std::size_t, const std::string&, std::uint64_t d, std::uint64_t t) {
                if (i == 0 && d == t) g_fakeFree = 1ull << 30;  // something else fills the disk meanwhile
            });
        CHECK(r.lowSpace && !r.cancelled && r.done == 1 && r.failed == 0);
        CHECK(r.freeAtStop == (1ull << 30));
        CHECK(CodecOf(plan.toRepack[0].path) == Ba2::Codec::kLz4);
        CHECK(Contents(plan.toRepack[0].path) == Contents(g.root / "Originals" / plan.toRepack[0].path.filename()));
        CHECK(ReadFile(plan.toRepack[1].path) == ReadFile(g.root / "Originals" / plan.toRepack[1].path.filename()));
        CHECK(!Leftovers(g.data));
        CHECK(TextOf(plan.toolDir / "repack.log").find("stopped: ") != std::string::npos);

        // Restoring converts without a backup: it stops the same way.
        const auto back = RepackJob::Restore(g.data, 1);
        CHECK(back.lowSpace && back.done == 0 && back.failed == 0);
        CHECK(CodecOf(plan.toRepack[0].path) == Ba2::Codec::kLz4);
        RepackJob::SetFreeSpaceProbe(nullptr);
        CHECK(RepackJob::Restore(g.data, 1).done == 1);
        CHECK(CodecOf(plan.toRepack[0].path) == Ba2::Codec::kZlib);
    }

    // ── MO2: copies go into a mod folder; originals are never touched ────
    {
        Game g("mo2");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const char* names[] = { "Mod - Main.ba2", "Mod - Textures.ba2" };
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 2 && plan.outputDir == modDir);
        CHECK(plan.NeededBytes(RepackJob::Mode::kMo2Mod) == plan.NeededBytes(RepackJob::Mode::kBackup));
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto* name : names) {
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
            CHECK(CodecOf(modDir / name) == Ba2::Codec::kLz4);
            CHECK(Contents(modDir / name) == Contents(g.root / "Originals" / name));
            CHECK(SameMetadata(modDir / name, g.root / "Originals" / name));
        }
        CHECK(fs::exists(modDir / "meta.ini") && fs::exists(modDir / "Faster Archives - sources.txt"));
        CHECK(!fs::exists(modDir / "Plain - Main.ba2") && !fs::exists(g.root / "Faster Archives"));
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kMo2Mod, "restore");
        CHECK(TextOf(modDir / "Faster Archives - How to restore.txt").find("BEFORE") != std::string::npos);

        // Mod not enabled yet: the game still sees the originals. Remind, don't repack again.
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.empty() && plan.awaitingEnable.size() == 2);

        // Enabled and last: MO2's virtual Data shows our copies (simulated with links).
        const auto vfs = g.root / "VirtualData";
        fs::create_directories(vfs);
        for (const auto* name : names) fs::create_hard_link(modDir / name, vfs / name);
        fs::create_hard_link(g.data / "Plain - Main.ba2", vfs / "Plain - Main.ba2");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.empty() && plan.awaitingEnable.empty() && plan.alreadyRepacked == 2);

        // A source re-dated without changing (as Vortex does to the base archives) is not an update.
        fs::last_write_time(g.data / "Mod - Textures.ba2", fs::file_time_type::clock::now() - std::chrono::hours(24 * 365));
        CHECK(RepackJob::BuildPlan(vfs, modDir).toRepack.empty());

        // The mod is updated: its real archive changes behind our copy. Repack from the new file.
        MakeArchive(g.data / "Mod - Main.ba2", false, { 33'000, 44'000, 55'000 }, { true, false, true }, 77);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, g.data / "Mod - Main.ba2"));
        r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 1);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(Contents(modDir / "Mod - Main.ba2") == Contents(g.data / "Mod - Main.ba2"));
        fs::remove(vfs / "Mod - Main.ba2");
        fs::create_hard_link(modDir / "Mod - Main.ba2", vfs / "Mod - Main.ba2");
        CHECK(RepackJob::BuildPlan(vfs, modDir).toRepack.empty());

        // Undo: only Faster Archives' files are removed, then the empty folder.
        WriteFile(modDir / "Someone else.ba2", Bytes(64, 3));
        r = RepackJob::RestoreMo2(modDir);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(fs::exists(modDir / "Someone else.ba2") && !fs::exists(modDir / "Mod - Main.ba2"));
        CHECK(!fs::exists(modDir / "meta.ini") && !fs::exists(modDir / "Faster Archives - sources.txt"));
    }

    // ── MO2: originals in the game's own Data folder (the base game's) ───
    // With our mod enabled, MO2 opens our copy at the original's own path, so
    // that path no longer leads to the original: not an update, no new offer.
    {
        Game g("mo2-data");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const char* names[] = { "Mod - Main.ba2", "Mod - Textures.ba2" };
        // Any executable with a version resource stands in for the game's.
        fs::copy_file("C:\\Windows\\System32\\notepad.exe", g.root / "Fallout4.exe");
        const auto gameVersion = RepackJob::GameVersionAt(g.data);
        CHECK(!gameVersion.empty() && std::count(gameVersion.begin(), gameVersion.end(), '.') == 3);
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 2 && plan.hiddenOriginals == 0);
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(RepackJob::RecordedGameVersion(modDir) == gameVersion);  // the game version the copies were made with

        // Enabled: Data's own paths now open our copies (simulated with links; the originals set aside).
        fs::create_directories(g.root / "Hidden");
        for (const auto* name : names) {
            fs::rename(g.data / name, g.root / "Hidden" / name);
            fs::create_hard_link(modDir / name, g.data / name);
        }
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.empty() && plan.awaitingEnable.empty() && plan.alreadyRepacked == 2);
        CHECK(plan.hiddenOriginals == 2 && plan.lz4InUse == 2);  // a game update shows through the recorded version

        // Disabled again after a game update changed one original: that one is offered, the other reminded.
        for (const auto* name : names) {
            fs::remove(g.data / name);
            fs::rename(g.root / "Hidden" / name, g.data / name);
        }
        MakeArchive(g.data / "Mod - Main.ba2", false, { 44'000, 55'000 }, { true, true }, 78);
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.ba2");
        CHECK(plan.awaitingEnable.size() == 1 && plan.awaitingEnable[0] == "Mod - Textures.ba2");
        CHECK(plan.hiddenOriginals == 0);

        // Removing the mod's files takes the recorded game version along.
        r = RepackJob::RestoreMo2(modDir);
        CHECK(r.done == 2 && !fs::exists(modDir));
    }

    // ── MO2: an update that cannot be repacked, or that the player ───────
    // ── declines, removes our older copy: it would keep overriding the ───
    // ── updated archive, and the offer would close the game every start ──
    {
        Game g("mo2-stale");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const char* names[] = { "Mod - Main.ba2", "Mod - Textures.ba2" };
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 2);
        const auto vfs = g.root / "VirtualData";  // our mod enabled and last
        fs::create_directories(vfs);
        for (const auto* name : names) fs::create_hard_link(modDir / name, vfs / name);
        auto showOriginal = [&](const char* a_name) {  // what MO2 shows once our copy is gone
            fs::remove(vfs / a_name);
            fs::create_hard_link(g.data / a_name, vfs / a_name);
        };

        // Updated, and the update cannot be repacked.
        MakeArchive(g.data / "Mod - Main.ba2", false, { 60'000, 70'000 }, { true, true }, 43);
        DamageEntry(g.data / "Mod - Main.ba2");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 0 && r.failed == 1 && !fs::exists(modDir / "Mod - Main.ba2"));
        showOriginal("Mod - Main.ba2");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.empty() && plan.notRepackable.size() == 1 && plan.awaitingEnable.empty());

        // Updated, and the player declines the offer.
        MakeArchive(g.data / "Mod - Textures.ba2", true, { 200'000, 90'000 }, { true, true }, 44);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Textures.ba2");
        RepackJob::RememberDeclined(plan);
        CHECK(!fs::exists(modDir / "Mod - Textures.ba2") && fs::exists(g.data / "Mod - Textures.ba2"));
        showOriginal("Mod - Textures.ba2");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.declined.size() == 1 && plan.notRepackable.size() == 1);
        CHECK(plan.awaitingEnable.empty() && plan.alreadyRepacked == 0);
    }

    // ── MO2: an archive in Overwrite, which outranks every mod, then moved ─
    // ── into a new mod with Create Mod: told apart, and still watched ──────
    {
        Game g("mo2-overwrite");
        const auto mods = g.root / "mods";
        const auto modDir = mods / "Faster Archives - Repacked";
        const auto overwrite = g.root / "overwrite";
        const auto vfs = g.root / "VirtualData";  // what the game opens, by file ID (hard links)
        const auto name = fs::path("Mod - Main.ba2");
        const auto created = mods / "From Overwrite" / name;
        fs::create_directories(overwrite);
        fs::create_directories(vfs);
        fs::create_directories(created.parent_path());
        fs::create_directories(modDir);
        fs::rename(g.data / name, overwrite / name);
        fs::create_hard_link(overwrite / name, vfs / name);
        Mo2Env::UseModsDir(mods, overwrite);

        // Repacked as a copy, and the game keeps reading the one in Overwrite.
        auto plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].fromMod && Mo2Env::InOverwrite(plan.toRepack[0].realSource));
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 1);
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.awaitingEnable.empty());
        CHECK(plan.inOverwrite.size() == 1 && plan.inOverwrite[0] == "Mod - Main.ba2");

        // Create Mod puts the new mod below ours: waiting for our mod to go last, not offered again.
        fs::rename(overwrite / name, created);
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.inOverwrite.empty() && plan.awaitingEnable.size() == 1);

        // Our mod dragged below it: the game reads our copy, and the moved original is found by its fingerprint.
        fs::remove(vfs / name);
        fs::create_hard_link(modDir / name, vfs / name);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.inOverwrite.empty() && plan.awaitingEnable.empty() && plan.alreadyRepacked == 1);

        // That mod is updated: noticed although the recorded path is gone, the copy is renewed from the new file.
        MakeArchive(created, false, { 33'000, 44'000 }, { true, true }, 91);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, created));
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 1);
        CHECK(Contents(modDir / name) == Contents(created));
        fs::remove(vfs / name);
        fs::create_hard_link(modDir / name, vfs / name);
        CHECK(RepackJob::BuildPlan(vfs, modDir).Count() == 0);

        // Its folder renamed: the same file, no offer. Updated after that: noticed.
        const auto renamed = mods / "Renamed" / name;
        fs::rename(created.parent_path(), renamed.parent_path());
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 1);
        MakeArchive(renamed, false, { 21'000, 22'000 }, { true, true }, 92);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, renamed));

        // The mod deleted: nothing offered, and the copy that would stay behind goes.
        fs::remove(renamed);
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 0 && plan.orphanedCopies.size() == 1);
        LoadOrder::Loaded listed;  // listed in the game's INI: the game may need it to start
        listed.names = { L"mod - main.ba2" };
        CHECK(RepackJob::BuildPlan(vfs, modDir, &listed).orphanedCopies.empty());
        Mo2Env::UseModsDir({});  // no mods folder known: nothing can be concluded
        CHECK(RepackJob::BuildPlan(vfs, modDir).orphanedCopies.empty());
        Mo2Env::UseModsDir(mods, overwrite);
        const auto notes = RepackJob::RemoveLeftoverCopies(plan);
        CHECK(notes.size() == 1 && notes[0].find("removed") != std::string::npos);
        CHECK(!fs::exists(modDir / name) && TextOf(modDir / "Faster Archives - sources.txt").find("Mod - Main") == std::string::npos);
        fs::remove(vfs / name);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.orphanedCopies.empty() && plan.alreadyRepacked == 0);
        Mo2Env::UseModsDir({});
        CHECK(!Mo2Env::InOverwrite(overwrite / name));
    }

    // ── MO2: a copy must not keep a disabled mod's archive in the game ─────
    {
        Game g("mo2-disabled");
        const auto mods = g.root / "mods";
        const auto modDir = mods / "Faster Archives - Repacked";
        const auto overwrite = g.root / "overwrite";
        const auto vfs = g.root / "VirtualData";  // what the game opens, by file ID (hard links)
        const auto name = fs::path("Mod - Main.ba2");
        const auto hi = mods / "Hi" / name;
        const auto lo = mods / "Lo" / name;
        const auto modList = g.root / "modlist.txt";
        for (const auto& d : { overwrite, vfs, hi.parent_path(), lo.parent_path(), modDir }) fs::create_directories(d);
        fs::rename(g.data / name, hi);
        MakeArchive(lo, false, { 21'000, 22'000 }, { true, true }, 94);
        LoadOrder::Loaded loaded;
        loaded.prefixes = { L"mod - " };
        const auto useList = [&](const char* a_lines) {
            std::ofstream(modList, std::ios::binary) << "# This file was automatically generated by Mod Organizer.\r\n" << a_lines;
            Mo2Env::UseModsDir(mods, overwrite);
            Mo2Env::UseModList(modList, vfs);
        };

        // Hi, the winner, is repacked; our mod goes last.
        fs::create_hard_link(hi, vfs / name);
        useList("+Hi\r\n+Lo\r\n");
        CHECK(Mo2Env::KnowsEnabledMods());
        auto plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].realSource, hi));
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 1);
        fs::remove(vfs / name);
        fs::create_hard_link(modDir / name, vfs / name);
        useList("+Faster Archives - Repacked\r\n+Hi\r\n+Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 1 && plan.disabledCopies.empty());

        // Hi disabled, Lo enabled: the game should read Lo's, so the copy is renewed from it.
        useList("+Faster Archives - Repacked\r\n-Hi\r\n+Lo\r\n");
        CHECK(Mo2Env::InInactiveMod(hi) && !Mo2Env::InInactiveMod(lo) && !Mo2Env::InInactiveMod(g.data / name));
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, lo) && plan.disabledCopies.empty());

        // Two others enabled: the winner by the mod list, whose first line wins.
        const auto mid = mods / "Mid" / name;
        fs::create_directories(mid.parent_path());
        MakeArchive(mid, false, { 25'000, 26'000 }, { true, true }, 95);
        useList("+Faster Archives - Repacked\r\n-Hi\r\n+Mid\r\n+Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, mid));
        fs::remove_all(mid.parent_path());

        // Only disabled mods hold it: the copy goes if the game loads it, and stays if it does not.
        useList("+Faster Archives - Repacked\r\n-Hi\r\n-Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.size() == 1 && plan.orphanedCopies.empty());
        LoadOrder::Loaded none;
        const auto unloaded = RepackJob::BuildPlan(vfs, modDir, &none);
        CHECK(unloaded.disabledCopies.empty() && unloaded.notLoaded == 1);
        LoadOrder::Loaded listed;  // listed in the game's INI: the game may need it to start
        listed.names = { L"mod - main.ba2" };
        CHECK(RepackJob::BuildPlan(vfs, modDir, &listed).disabledCopies.empty());
        CHECK(RepackJob::BuildPlan(vfs, modDir).disabledCopies.empty());  // the load order not known

        // A list for another profile: Data shows our copy, but it does not enable our mod. Ignored.
        useList("-Faster Archives - Repacked\r\n-Hi\r\n+Lo\r\n");
        CHECK(!Mo2Env::KnowsEnabledMods() && !Mo2Env::InInactiveMod(hi));
        const auto other = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(other.Count() == 0 && other.disabledCopies.empty() && other.alreadyRepacked == 1);
        // No list at all: as before.
        fs::remove(modList);
        Mo2Env::UseModsDir(mods, overwrite);
        Mo2Env::UseModList(modList, vfs);
        CHECK(!Mo2Env::KnowsEnabledMods() && RepackJob::BuildPlan(vfs, modDir, &loaded).Count() == 0);

        // Removed; Hi enabled again later: offered as any other archive.
        useList("+Faster Archives - Repacked\r\n-Hi\r\n-Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(RepackJob::RemoveLeftoverCopies(plan).size() == 1 && !fs::exists(modDir / name));
        fs::remove(vfs / name);
        fs::create_hard_link(hi, vfs / name);
        useList("+Faster Archives - Repacked\r\n+Hi\r\n-Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].realSource, hi) && plan.disabledCopies.empty());
        Mo2Env::UseModsDir({});
        CHECK(!Mo2Env::KnowsMods());
    }

    // ── MO2 in place: a restore finds an archive that moved since: its ─────
    // ── mod folder renamed, or moved out of Overwrite with Create Mod ──────
    {
        Game g("mo2-inplace-moved");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        g_modsRoot = g.root / "mods";
        const auto modFile = g_modsRoot / "ModA" / "Mod - Textures.ba2";
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / "Mod - Textures.ba2", modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(g.data, modDir), RepackJob::Mode::kMo2InPlace, 2).done == 2);
        CHECK(CodecOf(modFile) == Ba2::Codec::kLz4);
        const auto renamed = g_modsRoot / "Renamed" / modFile.filename();
        fs::rename(modFile.parent_path(), renamed.parent_path());
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.failed == 0 && CodecOf(renamed) == Ba2::Codec::kZlib);
        CHECK(Contents(renamed) == Contents(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 0);
        RepackJob::SetRealPathProbe(nullptr);
    }
    {
        Game g("mo2-inplace-overwrite");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        g_modsRoot = g.root;  // <root>\ModA stands for Overwrite, beside the mods folder
        const auto inOverwrite = g.root / "ModA" / "Mod - Textures.ba2";
        const auto created = g.root / "mods" / "From Overwrite" / inOverwrite.filename();
        fs::create_directories(inOverwrite.parent_path());
        fs::create_directories(created.parent_path());
        fs::copy_file(g.data / "Mod - Textures.ba2", inOverwrite);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(g.data, modDir), RepackJob::Mode::kMo2InPlace, 2).done == 2);
        CHECK(CodecOf(inOverwrite) == Ba2::Codec::kLz4);
        fs::rename(inOverwrite, created);
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.failed == 0 && CodecOf(created) == Ba2::Codec::kZlib);
        CHECK(Contents(created) == Contents(g.root / "Originals" / "Mod - Textures.ba2"));
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── A renewed copy stays a copy, whichever way the player picks: the ──
    // ── new original repacked in place would leave the old copy overriding ─
    // ── it, offered again on every start ─────────────────────────────────
    {
        Game g("mo2-refresh-inplace");
        const auto mods = g.root / "mods";
        const auto modDir = mods / "Faster Archives - Repacked";
        const auto overwrite = g.root / "overwrite";
        const auto vfs = g.root / "VirtualData";
        const auto name = fs::path("Mod - Main.ba2");
        const auto hi = mods / "Hi" / name;
        for (const auto& d : { vfs, hi.parent_path(), modDir, overwrite }) fs::create_directories(d);
        fs::rename(g.data / name, hi);
        fs::create_hard_link(hi, vfs / name);
        Mo2Env::UseModsDir(mods, overwrite);
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(vfs, modDir), RepackJob::Mode::kMo2Mod, 2).done == 1);
        std::uint32_t seed = 101;
        for (const auto mode : { RepackJob::Mode::kMo2InPlace, RepackJob::Mode::kMo2GameInPlace }) {
            fs::remove(vfs / name);  // our mod last: the game reads our copy
            fs::create_hard_link(modDir / name, vfs / name);
            MakeArchive(hi, false, { 30'000, 31'000 }, { true, true }, seed++);  // the mod is updated
            Mo2Env::UseModsDir(mods, overwrite);
            const auto plan = RepackJob::BuildPlan(vfs, modDir);
            CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].refresh);
            const auto r = RepackJob::Apply(plan, mode, 2);
            CHECK(r.done == 1 && r.failed == 0);
            CHECK(CodecOf(hi) == Ba2::Codec::kZlib);  // the mod's own file stays as it is
            CHECK(CodecOf(modDir / name) == Ba2::Codec::kLz4 && Contents(modDir / name) == Contents(hi));
            CHECK(RepackJob::RepackedInPlaceUnderMo2(vfs) == 0);  // nothing to convert back on a restore
            fs::remove(vfs / name);
            fs::create_hard_link(modDir / name, vfs / name);
            CHECK(RepackJob::BuildPlan(vfs, modDir).Count() == 0);  // settled, not offered on every start
        }

        // The same when our mod is below the updated one: the copy is renewed, the original stays.
        fs::remove(vfs / name);
        MakeArchive(hi, false, { 40'000, 41'000 }, { true, true }, seed++);
        fs::create_hard_link(hi, vfs / name);
        Mo2Env::UseModsDir(mods, overwrite);
        auto below = RepackJob::BuildPlan(vfs, modDir);
        CHECK(below.toRepack.size() == 1 && below.toRepack[0].refresh && below.toRepack[0].fromMod);
        CHECK(RepackJob::Apply(below, RepackJob::Mode::kMo2InPlace, 2).done == 1);
        CHECK(CodecOf(hi) == Ba2::Codec::kZlib && Contents(modDir / name) == Contents(hi));
        below = RepackJob::BuildPlan(vfs, modDir);
        CHECK(below.Count() == 0 && below.awaitingEnable.size() == 1);
        Mo2Env::UseModsDir({});
    }
    {
        Game g("vortex-refresh-inplace");
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.ba2");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            fs::remove(g.data / name);
            fs::create_hard_link(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            WriteFile(g.data / "vortex.deployment.json",
                Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                     "\"Mod - Textures.ba2\", \"source\": \"" + a_source + "\", \"time\": 1}]}"));
        };
        fs::remove(g.data / "Mod - Main.ba2");
        fs::create_directories(staging / "ModA");
        fs::copy_file(g.data / name, staging / "ModA" / name);
        deploy(staging / "ModA" / name, "ModA");
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(g.data), RepackJob::Mode::kBackup, 2).done == 1);
        deploy(modDir / name, "Faster Archives - Repacked");
        MakeArchive(staging / "ModA" / name, true, { 200'000, 100'000 }, { true, true }, 103);  // the mod is updated
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1 && plan.toVortexMod[0].refresh);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kVortexInPlace, 2);
        CHECK(r.done == 1 && r.failed == 0 && r.updatedInPlace == 1 && r.vortexDone == 0);  // written into the deployed copy
        CHECK(CodecOf(staging / "ModA" / name) == Ba2::Codec::kZlib);
        CHECK(Contents(modDir / name) == Contents(staging / "ModA" / name));
        CHECK(fs::equivalent(g.data / name, modDir / name));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 0);
        CHECK(RepackJob::BuildPlan(g.data).Count() == 0);
    }

    // ── A backup folder the player chose, on the same drive: renamed there, put back on restore ──
    RepackJob::SetVolumeProbe(TwoDrives);
    {
        Game g("backup-folder");
        g_otherDrive.clear();
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(!plan.CustomBackup() && plan.FolderNeeds(M::kBackup).empty() && plan.UsesBackupFolder(M::kBackup));
        CHECK(!plan.UsesBackupFolder(M::kReplace));
        CHECK(RepackJob::BackupFolderProblem(plan, g.root / "My Backups").empty());
        CHECK(!RepackJob::BackupFolderProblem(plan, g.data / "Backups").empty());  // the game would load them
        CHECK(!RepackJob::BackupFolderProblem(plan, plan.toolDir / "work").empty());
        CHECK(!RepackJob::BackupFolderProblem(plan, "relative").empty());
        plan.backupDir = g.root / "My Backups";
        CHECK(plan.CustomBackup() && plan.Fits(M::kBackup) && !plan.BackupElsewhere(M::kBackup));
        CHECK(plan.BackupBytes(M::kBackup) == plan.sourceBytes && plan.FolderNeeds(M::kBackup).size() == 1);
        const auto r = RepackJob::Apply(plan, M::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {
            CHECK(CodecOf(g.data / name) == Ba2::Codec::kLz4);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
            CHECK(ReadFile(plan.backupDir / name) == ReadFile(g.root / "Originals" / name));
        }
        CHECK(!fs::exists(RepackJob::BackupDirFor(g.data)) && RepackJob::KeptInBackupFolder(g.data) == 2);
        CHECK(!Leftovers(g.data) && !fs::exists(plan.toolDir / "in-progress"));
        CHECK(RepackJob::BuildPlan(g.data).Count() == 0);
        RepackJob::WriteRestoreInstructions(plan, M::kBackup, "restore");
        CHECK(TextOf(plan.toolDir / "How to restore.txt").find("backups.txt") != std::string::npos);
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2", "Plain - Main.ba2" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.backupDir) && RepackJob::KeptInBackupFolder(g.data) == 0);
        CHECK(!fs::exists(plan.toolDir / "repacked.txt"));
    }

    // ── A backup folder on another drive: copied there completely, copied back on restore; ──
    // ── a drive that is not connected leaves the archive for later, a lost original converts ──
    RepackJob::SetFreeSpaceProbe(PlentyOfRoom);
    {
        Game g("backup-other-drive");
        g_otherDrive = g.root / "X";
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data);
        plan.backupDir = g_otherDrive / "Fallout 4 Backup";
        CHECK(plan.BackupElsewhere(M::kBackup) && plan.BackupBytes(M::kBackup) == plan.sourceBytes);
        const auto needs = plan.FolderNeeds(M::kBackup);
        CHECK(needs.size() == 2 && needs.count(L"x:\\") && needs.at(L"x:\\") >= plan.sourceBytes + RepackJob::kReserveBytes);
        CHECK(plan.FinalGrowth(M::kBackup) - static_cast<std::int64_t>(plan.BackupBytes(M::kBackup)) <
              static_cast<std::int64_t>(plan.estimatedBytes));
        RepackJob::SetFreeSpaceProbe(LittleOnX);  // drive X too full for the originals
        CHECK(!plan.Fits(M::kBackup) && plan.FolderShortages(M::kBackup).size() == 1);
        CHECK(plan.FolderShortages(M::kBackup).count(L"x:\\") && plan.Fits(M::kReplace));
        RepackJob::SetFreeSpaceProbe(PlentyOfRoom);
        CHECK(plan.Fits(M::kBackup));
        auto r = RepackJob::Apply(plan, M::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" }) {
            CHECK(CodecOf(g.data / name) == Ba2::Codec::kLz4);
            CHECK(ReadFile(plan.backupDir / name) == ReadFile(g.root / "Originals" / name));
            CHECK(!fs::exists(plan.backupDir / (std::string(name) + ".lz4-part")));
        }

        // The backup drive is not connected: nothing is converted, the restore can be done again later.
        const auto list = plan.toolDir / "backups.txt";
        const auto recorded = TextOf(list);
        if (const auto missing = MissingDrive(); !missing.empty()) {
            const auto gone = fs::path(missing) / "Fallout 4 Backup";
            WriteFile(list, Text(Replaced(recorded, U8(plan.backupDir), U8(gone))));
            auto waiting = RepackJob::Restore(g.data, 2);
            CHECK(waiting.failed == 2 && waiting.done == 0 && waiting.converted == 0);
            CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && RepackJob::KeptInBackupFolder(g.data) == 2);
            WriteFile(list, Text(recorded));
        }
        auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        for (const auto* name : { "Mod - Main.ba2", "Mod - Textures.ba2" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.backupDir) && !fs::exists(plan.toolDir / "work"));

        // An original deleted from the backup folder: that archive is converted back instead.
        plan = RepackJob::BuildPlan(g.data);
        plan.backupDir = g_otherDrive / "Fallout 4 Backup";
        r = RepackJob::Apply(plan, M::kBackup, 2);
        CHECK(r.done == 2);
        fs::remove(plan.backupDir / "Mod - Main.ba2");
        back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 1);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(Contents(g.data / "Mod - Main.ba2") == Contents(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(ReadFile(g.data / "Mod - Textures.ba2") == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(!fs::exists(plan.backupDir) && RepackJob::KeptInBackupFolder(g.data) == 0);
    }
    RepackJob::SetFreeSpaceProbe(nullptr);
    g_otherDrive.clear();

    // ── Interrupted between the original's rename into the backup folder and the new copy's ──
    {
        Game g("backup-folder-crash");
        const auto name = fs::path("Mod - Main.ba2");
        const auto target = g.data / name;
        const auto backup = g.root / "My Backups" / name;
        const auto toolDir = RepackJob::ToolDirFor(g.data);
        const auto intent = "kept\t" + U8(target) + "\t" + U8(backup);
        fs::create_directories(backup.parent_path());
        fs::create_directories(toolDir);
        // The new copy was ready: the swap is finished.
        CHECK(Repack::Convert(target, fs::path(target.wstring() + L".lz4-new"), Repack::Target::kLz4, 2).empty());
        fs::rename(target, backup);
        WriteFile(toolDir / "in-progress", Text(intent));
        RepackJob::Recover(g.data);
        CHECK(CodecOf(target) == Ba2::Codec::kLz4 && ReadFile(backup) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(toolDir / "in-progress") && !Leftovers(g.data));
        // No new copy: the original goes back.
        fs::remove(target);
        WriteFile(toolDir / "in-progress", Text(intent));
        RepackJob::Recover(g.data);
        CHECK(ReadFile(target) == ReadFile(g.root / "Originals" / name) && !fs::exists(backup));
    }

    // ── MO2, every archive replaced in place, the originals in a backup folder: the game's own ──
    // ── copied there, a mod's renamed there; a restore under MO2 puts both back ────────────────
    {
        Game g("mo2-inplace-backup");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        g_modsRoot = g.root / "mods";
        const auto modFile = g_modsRoot / "ModA" / "Mod - Textures.ba2";
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / "Mod - Textures.ba2", modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        plan.backupDir = g.root / "Backups";
        const auto mode = M::kMo2InPlaceBackup;
        CHECK(RepackJob::IsMo2(mode) && RepackJob::KeepsInFolder(mode) && plan.UsesBackupFolder(mode));
        CHECK(!RepackJob::BackupFolderProblem(plan, g_modsRoot / "Backup").empty());  // MO2 would load them
        CHECK(!RepackJob::BackupFolderProblem(plan, g.root / "overwrite").empty());
        CHECK(plan.BackupBytes(mode) == plan.sourceBytes && !plan.BackupElsewhere(mode) && plan.Fits(mode));
        CHECK(plan.FinalGrowth(mode) - static_cast<std::int64_t>(plan.BackupBytes(mode)) == plan.FinalGrowth(M::kMo2InPlace));
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && CodecOf(modFile) == Ba2::Codec::kLz4);
        CHECK(Contents(modFile) == Contents(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(ReadFile(plan.backupDir / "Mod - Main.ba2") == ReadFile(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(ReadFile(plan.backupDir / "ModA" / "Mod - Textures.ba2") == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(!fs::exists(modDir / "Mod - Textures.ba2") && !fs::exists(plan.toolDir / "work"));
        CHECK(!Leftovers(modFile.parent_path()) && !fs::exists(plan.toolDir / "in-progress"));
        CHECK(RepackJob::KeptInBackupFolder(g.data) == 2 && RepackJob::RepackedInPlaceUnderMo2(g.data) == 4);
        RepackJob::WriteRestoreInstructions(plan, mode, "restore");
        CHECK(TextOf(plan.toolDir / "How to restore.txt").find("keeping the originals") != std::string::npos);
        fs::copy_file(modFile, g.data / "Mod - Textures.ba2", fs::copy_options::overwrite_existing);  // MO2's view
        CHECK(RepackJob::BuildPlan(g.data, modDir).Count() == 0);
        const auto back = RepackJob::Restore(g.data, 2, {}, nullptr, modDir);  // under MO2
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        CHECK(ReadFile(g.data / "Mod - Main.ba2") == ReadFile(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(ReadFile(modFile) == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(!fs::exists(plan.backupDir) && RepackJob::RepackedInPlaceUnderMo2(g.data) == 0);
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── Vortex, every archive replaced in place, the originals in the backup folder: the ───────
    // ── hard-linked staging file keeps its link and its times, both ways ───────────────────────
    {
        Game g("vortex-inplace-backup");
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.ba2");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        fs::remove(g.data / name);
        fs::create_hard_link(staged, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        WriteFile(g.data / "vortex.deployment.json",
            Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                 "\"Mod - Textures.ba2\", \"source\": \"ModA-1-0\", \"time\": 1}]}"));
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data);
        const auto mode = M::kVortexInPlaceBackup;
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.size() == 1);
        CHECK(!plan.CustomBackup() && plan.UsesBackupFolder(mode) && !plan.BackupElsewhere(mode) && plan.Fits(mode));
        CHECK(!RepackJob::BackupFolderProblem(plan, staging / "Backup").empty());  // Vortex would deploy them
        CHECK(plan.FinalGrowth(mode) - static_cast<std::int64_t>(plan.BackupBytes(mode)) == plan.FinalGrowth(M::kVortexInPlace));
        const auto timeBefore = fs::last_write_time(staged);
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0 && r.vortexDone == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && CodecOf(staged) == Ba2::Codec::kLz4);
        CHECK(RepackJob::LinkCount(staged) == 2 && fs::last_write_time(staged) == timeBefore);  // Vortex sees no change
        CHECK(ReadFile(plan.backupDir / "Mod - Main.ba2") == ReadFile(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(ReadFile(plan.backupDir / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(staging / "Faster Archives - Repacked") && !Leftovers(staged.parent_path()));
        CHECK(RepackJob::BuildPlan(g.data).Count() == 0);
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        CHECK(ReadFile(g.data / "Mod - Main.ba2") == ReadFile(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(ReadFile(staged) == ReadFile(g.root / "Originals" / name) && RepackJob::LinkCount(staged) == 2);
        CHECK(fs::last_write_time(staged) == timeBefore && !Leftovers(staged.parent_path()));
        CHECK(!fs::exists(plan.backupDir) && !fs::exists(plan.toolDir / "staging"));
        for (const auto& m : back.messages) CHECK(m.find("deploys it as a link") == std::string::npos);
    }

    // ── MO2, every archive replaced in place, only the mods' originals in the backup folder: ──────
    // ── a restore puts the mod's back and converts the game's own ─────────────────────────────────
    {
        Game g("mo2-mods-backup");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        g_modsRoot = g.root / "mods";
        const auto modFile = g_modsRoot / "ModA" / "Mod - Textures.ba2";
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / "Mod - Textures.ba2", modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        plan.backupDir = g.root / "Backups";
        const auto mode = M::kMo2ModsBackup;
        CHECK(RepackJob::IsMo2(mode) && RepackJob::KeepsInFolder(mode) && !RepackJob::KeepsGameInFolder(mode));
        CHECK(plan.BackupBytes(mode) == RepackJob::SizesOf(plan, true).source && plan.Fits(mode));
        CHECK(plan.FinalGrowth(mode) - static_cast<std::int64_t>(plan.BackupBytes(mode)) == plan.FinalGrowth(M::kMo2InPlace));
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && CodecOf(modFile) == Ba2::Codec::kLz4);
        CHECK(!fs::exists(plan.backupDir / "Mod - Main.ba2"));  // the game's own original is not kept
        CHECK(ReadFile(plan.backupDir / "ModA" / "Mod - Textures.ba2") == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(RepackJob::KeptInBackupFolder(g.data) == 1 && !Leftovers(modFile.parent_path()));
        RepackJob::WriteRestoreInstructions(plan, mode, "restore");
        CHECK(TextOf(plan.toolDir / "How to restore.txt").find("The originals of your mods' archives are in") != std::string::npos);
        fs::copy_file(modFile, g.data / "Mod - Textures.ba2", fs::copy_options::overwrite_existing);  // MO2's view
        const auto back = RepackJob::Restore(g.data, 2, {}, nullptr, modDir);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 1);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(Contents(g.data / "Mod - Main.ba2") == Contents(g.root / "Originals" / "Mod - Main.ba2"));
        CHECK(ReadFile(modFile) == ReadFile(g.root / "Originals" / "Mod - Textures.ba2"));
        CHECK(!fs::exists(plan.backupDir) && RepackJob::RepackedInPlaceUnderMo2(g.data) == 0);
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── Vortex, every archive replaced in place, only the Vortex mods' originals kept ────────────
    {
        Game g("vortex-mods-backup");
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.ba2");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        fs::remove(g.data / name);
        fs::create_hard_link(staged, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        WriteFile(g.data / "vortex.deployment.json",
            Text("{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                 "\"Mod - Textures.ba2\", \"source\": \"ModA-1-0\", \"time\": 1}]}"));
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data);
        const auto mode = M::kVortexModsBackup;
        CHECK(RepackJob::VortexInPlace(mode) && RepackJob::KeepsInFolder(mode) && !RepackJob::KeepsGameInFolder(mode));
        CHECK(plan.BackupBytes(mode) == plan.vortexSourceBytes && plan.Fits(mode));
        CHECK(plan.FinalGrowth(mode) - static_cast<std::int64_t>(plan.BackupBytes(mode)) == plan.FinalGrowth(M::kVortexInPlace));
        const auto timeBefore = fs::last_write_time(staged);
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kLz4 && CodecOf(staged) == Ba2::Codec::kLz4);
        CHECK(RepackJob::LinkCount(staged) == 2 && fs::last_write_time(staged) == timeBefore);
        CHECK(!fs::exists(plan.backupDir / "Mod - Main.ba2"));
        CHECK(ReadFile(plan.backupDir / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 1);
        CHECK(CodecOf(g.data / "Mod - Main.ba2") == Ba2::Codec::kZlib);
        CHECK(ReadFile(staged) == ReadFile(g.root / "Originals" / name) && RepackJob::LinkCount(staged) == 2);
        CHECK(fs::last_write_time(staged) == timeBefore && !fs::exists(plan.backupDir));
    }

    const auto lowerText = [](std::string a_s) {
        for (auto& c : a_s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return a_s;
    };

    // ── MO2: the Faster Archives folder beside the mods folder; nothing of ours stays in the game folder, ──
    // ── where Root Builder would move it into Overwrite when the game closes and copy it back on every start ──
    {
        Game g("mo2-tool-folder");
        g_otherDrive.clear();
        const auto mo2 = g.root / "MO2";
        g_modsRoot = mo2 / "mods";
        const auto modDir = g_modsRoot / "Faster Archives - Repacked";
        const auto folder = mo2 / "Faster Archives";
        const auto main = fs::path("Mod - Main.ba2"), tex = fs::path("Mod - Textures.ba2");
        const auto modFile = g_modsRoot / "ModA" / tex;
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / tex, modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);
        Settings::UseToolFolder(folder);
        CHECK(RepackJob::ToolDirFor(g.data) == folder && Settings::RememberedFor(g.data) == folder / "remembered.ini");
        CHECK(RepackJob::WorkDirFor(g.data) == g.root / "Faster Archives" / "work");  // on the game's drive, outside Data
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        const auto mode = RepackJob::Mode::kMo2InPlaceBackup;
        CHECK(plan.toolDir == folder && plan.backupDir == folder / "Backup" && !plan.CustomBackup());
        CHECK(!RepackJob::BackupFolderProblem(plan, g.root / "Backups").empty());  // the game folder: Root Builder
        CHECK(RepackJob::BackupFolderProblem(plan, folder / "Backup").empty());
        CHECK(RepackJob::BackupFolderProblem(plan, TestRoot() / "elsewhere" / "Backup").empty());
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / main) == Ba2::Codec::kLz4 && CodecOf(modFile) == Ba2::Codec::kLz4);
        CHECK(ReadFile(folder / "Backup" / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(folder / "Backup" / "ModA" / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(RepackJob::RepackedInPlaceUnderMo2(g.data) == 4);
        RepackJob::WriteRestoreInstructions(plan, mode, "restore");
        CHECK(!fs::exists(g.root / "Faster Archives") && fs::exists(folder / "How to restore.txt"));
        fs::copy_file(modFile, g.data / tex, fs::copy_options::overwrite_existing);  // MO2's view
        const auto back = RepackJob::Restore(g.data, 2, {}, nullptr, modDir);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        CHECK(ReadFile(g.data / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(modFile) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(g.root / "Faster Archives") && !fs::exists(folder / "Backup"));
        Settings::UseToolFolder({});
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── MO2: what 1.0.8 kept in the game folder, taken into Overwrite\Root by Root Builder, comes back ──
    {
        Game g("mo2-root-builder");
        g_otherDrive.clear();
        const auto mo2 = g.root / "MO2";
        g_modsRoot = mo2 / "mods";
        const auto modDir = g_modsRoot / "Faster Archives - Repacked";
        const auto folder = mo2 / "Faster Archives";
        const auto old = g.root / "Faster Archives";
        const auto swept = mo2 / "overwrite" / "Root" / "Faster Archives";
        const auto main = fs::path("Mod - Main.ba2"), tex = fs::path("Mod - Textures.ba2");
        const auto modFile = g_modsRoot / "ModA" / tex;
        fs::create_directories(modFile.parent_path());
        fs::copy_file(g.data / tex, modFile);
        RepackJob::SetRealPathProbe(ModArchiveRealPath);
        auto plan = RepackJob::BuildPlan(g.data, modDir);  // as 1.0.8: the Faster Archives folder in the game folder
        CHECK(plan.toolDir == old);
        const auto mode = RepackJob::Mode::kMo2InPlaceBackup;
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0 && fs::exists(old / "Backup" / main));
        RepackJob::WriteRestoreInstructions(plan, mode, "\"" + U8(old / "FasterArchivesTool.exe") + "\" --restore \"" + U8(g.data) + "\"");
        WriteFile(old / "remembered.ini", Text("[Repack]\r\niMode=7\r\n"));
        WriteFile(old / "Restore archives.cmd", Text("old"));
        // The game closed: Root Builder moved the new files into Overwrite\Root, also an unfinished copy in work.
        fs::create_directories(swept.parent_path());
        fs::copy(old, swept, fs::copy_options::recursive);
        fs::create_directories(swept / "work");
        WriteFile(swept / "work" / "Mod - Main.ba2.lz4-new", Bytes(64, 1));
        fs::remove_all(old);
        // The next start: Root Builder's copies are back in the game folder when the plugin looks.
        fs::copy(swept, old, fs::copy_options::recursive);
        const auto tool = mo2 / "plugin tool.exe";
        WriteFile(tool, Bytes(100, 7));
        Settings::UseToolFolder(folder);
        const auto notes = RepackJob::MoveToolFolder(g.data, folder, mo2 / "overwrite", tool, modDir);
        CHECK(!notes.empty());
        CHECK(!fs::exists(swept) && !fs::exists(mo2 / "overwrite" / "Root") && fs::is_directory(mo2 / "overwrite"));
        CHECK(ReadFile(folder / "Backup" / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(folder / "Backup" / "ModA" / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(fs::exists(folder / "remembered.ini") && !fs::exists(old / "Backup") && !fs::exists(old / "remembered.ini"));
        CHECK(fs::exists(old / "work" / "Mod - Main.ba2.lz4-new"));  // left for recovery, in the game folder
        const auto records = lowerText(TextOf(folder / "backups.txt"));
        CHECK(records.find(lowerText(U8(folder / "Backup"))) != std::string::npos);
        CHECK(records.find(lowerText(U8(old / "Backup"))) == std::string::npos);
        CHECK(ReadFile(folder / "FasterArchivesTool.exe") == Bytes(100, 7));
        const auto script = lowerText(TextOf(folder / "Restore archives.cmd"));
        CHECK(script.find(lowerText(U8(folder / "FasterArchivesTool.exe"))) != std::string::npos);
        CHECK(script.find("--mo2-mod") != std::string::npos);
        const auto help = lowerText(TextOf(folder / "How to restore.txt"));
        CHECK(help.find(lowerText(U8(folder / "FasterArchivesTool.exe"))) != std::string::npos);
        CHECK(help.find("--gui --mo2-mod") != std::string::npos);
        CHECK(help.find(lowerText(U8(folder / "Backup"))) != std::string::npos);
        CHECK(help.find(lowerText(U8(folder / "backups.txt"))) != std::string::npos);
        CHECK(help.find(lowerText(U8(old))) == std::string::npos);
        CHECK(RepackJob::MoveToolFolder(g.data, folder, mo2 / "overwrite", tool, modDir).empty());  // once only
        RepackJob::Recover(g.data);  // the unfinished copy goes, and with it the last of ours in the game folder
        CHECK(!fs::exists(old));
        fs::copy_file(modFile, g.data / tex, fs::copy_options::overwrite_existing);  // MO2's view
        const auto back = RepackJob::Restore(g.data, 2, {}, nullptr, modDir);
        CHECK(back.done == 2 && back.failed == 0 && back.converted == 0);
        CHECK(ReadFile(g.data / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(modFile) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(old) && !fs::exists(folder / "Backup"));
        Settings::UseToolFolder({});
        RepackJob::SetRealPathProbe(nullptr);
    }

    // ── MO2: 1.0.8's backups on another drive than the mods stay where their records lead ──
    {
        Game g("mo2-tool-folder-other-drive");
        const auto mo2 = g.root / "MO2";
        g_otherDrive = mo2;
        const auto folder = mo2 / "Faster Archives";
        const auto old = g.root / "Faster Archives";
        const auto record = "100\t00000000000000aa\t" + U8(g.data / "A.ba2") + "\t" + U8(old / "Backup" / "A.ba2") + "\r\n";
        fs::create_directories(mo2 / "mods");
        fs::create_directories(old / "Backup");
        WriteFile(old / "Backup" / "A.ba2", Bytes(100, 3));
        WriteFile(old / "backups.txt", Text(record));
        WriteFile(old / "remembered.ini", Text("[R]"));
        const auto notes = RepackJob::MoveToolFolder(g.data, folder, mo2 / "overwrite", {}, mo2 / "mods" / "Faster Archives - Repacked");
        CHECK(!notes.empty());
        CHECK(fs::exists(old / "Backup" / "A.ba2") && !fs::exists(folder / "Backup"));
        CHECK(fs::exists(folder / "remembered.ini") && !fs::exists(old / "remembered.ini"));
        CHECK(ReadFile(folder / "backups.txt") == Text(record));  // still leads there
        CHECK(RepackJob::MoveToolFolder(g.data, folder, mo2 / "overwrite", {}, {}).empty());
        g_otherDrive.clear();
    }
    RepackJob::SetVolumeProbe(nullptr);

    // ── Amethyst Mod Manager: every archive as a copy in a zip the player installs as a mod; nothing in the ──
    // ── game folder or in the manager's folders changes; the zip's archives wait until it is installed ─────
    {
        Game g("amethyst-zip");
        const auto core = g.root / "Data_Core", modA = g.root / "Amethyst" / "mods" / "ModA";
        const auto main = fs::path("Mod - Main.ba2"), tex = fs::path("Mod - Textures.ba2");
        fs::create_directories(core);
        fs::create_directories(modA);
        fs::rename(g.data / main, core / main);  // Amethyst's Data: links to Data_Core and to its mods
        fs::create_hard_link(core / main, g.data / main);
        fs::rename(g.data / tex, modA / tex);
        fs::create_hard_link(modA / tex, g.data / tex);
        WriteFile(g.data / ".mm_deployed", Bytes{});
        using M = RepackJob::Mode;
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.otherManager == L"Amethyst Mod Manager" && plan.Count() == 0 && plan.toCopy.size() == 2);
        CHECK(plan.OfferCount() == 2 && plan.hardLinked.empty() && plan.zipDir == plan.toolDir);
        const auto zp = plan.ForZip();
        CHECK(zp.Count() == 2 && zp.toCopy.empty() && zp.estimatedBytes > 0 && zp.Fits(M::kZipCopies));
        CHECK(zp.FinalGrowth(M::kZipCopies) == static_cast<std::int64_t>(zp.estimatedBytes));
        CHECK(RepackJob::ZipPathFor(zp.zipDir) == zp.toolDir / "Faster Archives - Repacked.zip");
        const auto r = RepackJob::Apply(zp, M::kZipCopies, 2);
        CHECK(r.done == 2 && r.failed == 0 && r.zipFile == zp.toolDir / "Faster Archives - Repacked.zip");
        CHECK(ReadFile(core / main) == ReadFile(g.root / "Originals" / main) && RepackJob::LinkCount(g.data / main) == 2);
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex) && RepackJob::LinkCount(g.data / tex) == 2);
        CHECK(!Leftovers(zp.toolDir));
        const auto unzipped = g.root / "unzipped";
        fs::create_directories(unzipped);
        const auto entries = ReadZip(r.zipFile);
        CHECK(entries.size() == 2);
        for (const auto& e : entries) {
            CHECK(e.crcOk && !e.zip64 && (e.name == "Mod - Main.ba2" || e.name == "Mod - Textures.ba2"));
            WriteFile(unzipped / e.name, e.data);
            CHECK(CodecOf(unzipped / e.name) == Ba2::Codec::kLz4);
            CHECK(Contents(unzipped / e.name) == Contents(g.root / "Originals" / e.name));
        }
        // Not installed yet: not offered again, the reminder names the zip.
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.OfferCount() == 0 && plan.awaitingInstall.size() == 2 && plan.waitingZip == r.zipFile);
        RepackJob::WriteRestoreInstructions(zp, M::kZipCopies, "restore");
        CHECK(TextOf(zp.toolDir / "How to restore.txt").find("Install the zip with Amethyst Mod Manager") != std::string::npos);
        CHECK(!fs::exists(zp.toolDir / "Restore archives.cmd"));
        // Installed: Amethyst deploys the copies from its new mod.
        const auto ours = g.root / "Amethyst" / "mods" / "Faster Archives - Repacked";
        fs::create_directories(ours);
        for (const auto& n : { main, tex }) {
            fs::copy_file(unzipped / n, ours / n);
            fs::remove(g.data / n);
            fs::create_hard_link(ours / n, g.data / n);
        }
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.OfferCount() == 0 && plan.awaitingInstall.empty() && plan.alreadyRepacked == 2);
        // A restore leaves the manager's links alone: undone in the manager.
        const auto back = RepackJob::Restore(g.data, 2);
        CHECK(back.failed == 0 && back.done == 0 && CodecOf(g.data / main) == Ba2::Codec::kLz4);
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));
        // The copy disabled and the zip deleted: offered again, into a new zip; ZIP64 records forced from 1 KB.
        fs::remove(g.data / tex);
        fs::create_hard_link(modA / tex, g.data / tex);
        CHECK(RepackJob::BuildPlan(g.data).awaitingInstall.size() == 1);  // the zip is still there
        fs::remove(r.zipFile);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toCopy.size() == 1 && plan.awaitingInstall.empty() && plan.alreadyRepacked == 1);
        WriteFile(zp.toolDir / "Faster Archives - Repacked.zip", Bytes{ 1 });  // an earlier zip: the name is taken
        RepackJob::SetZip64From(1024);
        const auto r2 = RepackJob::Apply(plan.ForZip(), M::kZipCopies, 2);
        RepackJob::SetZip64From(0xFFFFFFFFull);
        CHECK(r2.done == 1 && r2.zipFile == zp.toolDir / "Faster Archives - Repacked 2.zip");
        const auto e2 = ReadZip(r2.zipFile);
        CHECK(e2.size() == 1 && e2[0].zip64 && e2[0].crcOk && e2[0].name == "Mod - Textures.ba2");
        CHECK(e2.size() == 1 && e2[0].data == ReadFile(unzipped / tex));
    }

    // ── Restore instructions say that the archives need Faster Archives ──
    {
        Game g("instructions");
        const auto plan = RepackJob::BuildPlan(g.data);
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kBackup, "\"tool\" --restore \"Data\"");
        const auto backup = TextOf(plan.toolDir / "How to restore.txt");
        CHECK(backup.find("BEFORE you disable or uninstall Faster Archives") != std::string::npos);
        CHECK(backup.find("bRestoreArchives=1") != std::string::npos && backup.find("--restore") != std::string::npos);
        CHECK(backup.find("F4SE") != std::string::npos && backup.find("SKSE") == std::string::npos);
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kReplace, "restore");
        CHECK(TextOf(plan.toolDir / "How to restore.txt").find("converts the repacked") != std::string::npos);
        CHECK(!fs::exists(RepackJob::RestoreScriptFor(g.data)));  // only the repack tool writes it

        // The repack tool names itself: a double-click restore beside the backups,
        // with a copy of the tool, so it works after Faster Archives is removed.
        const auto tool = g.root / "plugin" / "FasterArchivesTool.exe";
        WriteFile(tool, Bytes(1234, 7));
        RepackJob::SetRestoreTool(tool);
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kBackup, "restore");
        const auto script = TextOf(RepackJob::RestoreScriptFor(g.data));
        CHECK(RepackJob::RestoreScriptFor(g.data) == plan.toolDir / "Restore archives.cmd");
        CHECK(ReadFile(RepackJob::RestoreToolFor(g.data)) == ReadFile(tool));
        CHECK(script.find("--restore \"" + g.data.string() + "\" --gui") != std::string::npos);
        CHECK(script.find(RepackJob::RestoreToolFor(g.data).string()) != std::string::npos);
        CHECK(script.find("--mo2-mod") == std::string::npos);
        CHECK(TextOf(plan.toolDir / "How to restore.txt").find("Restore archives.cmd") != std::string::npos);
        auto mo2 = plan;
        mo2.outputDir = g.root / "mods" / "Faster Archives - Repacked";
        RepackJob::WriteRestoreInstructions(mo2, RepackJob::Mode::kMo2InPlace, "restore");
        CHECK(TextOf(RepackJob::RestoreScriptFor(g.data)).find("--mo2-mod \"" + mo2.outputDir.string() + "\"") !=
              std::string::npos);
        RepackJob::SetRestoreTool({});
    }

    // ── The run log: the plugin copies the last tool run into its own log ─
    {
        Game g("runlog");
        CHECK(RepackJob::RunLogFor(g.data) == RepackJob::ToolDirFor(g.data) / "repack.log");
        CHECK(RepackJob::RunLogFor(g.data, g.root / "mod") == g.root / "mod" / "Faster Archives - repack.log");
        const auto log = RepackJob::RunLogFor(g.data);
        CHECK(RepackJob::LastRun(log).empty());
        RepackJob::AppendRunLog(log, "an older line without a run start");
        CHECK(RepackJob::LastRun(log).size() == 1);
        RepackJob::AppendRunLog(log, std::string(RepackJob::kRunStart) + "first run");
        RepackJob::AppendRunLog(log, "first run's result");
        RepackJob::AppendRunLog(log, std::string(RepackJob::kRunStart) + "second run");
        RepackJob::AppendRunLog(log, "second run's result");
        const auto last = RepackJob::LastRun(log);
        CHECK(last.size() == 2);
        CHECK(last.size() == 2 && last[0].ends_with("== second run") && last[1].ends_with("second run's result"));
        for (int i = 0; i < 50; ++i) RepackJob::AppendRunLog(log, "line " + std::to_string(i));
        const auto capped = RepackJob::LastRun(log, 10);
        CHECK(capped.size() == 10 && capped.back().ends_with("line 49"));
    }

    std::error_code ec;
    fs::remove_all(TestRoot(), ec);
    if (!g_failed) std::printf("RepackJob: all checks passed\n");
    return g_failed ? 1 : 0;
}
