#include "TestBsa.h"

#include "BsaFormat.h"
#include "FasterFileCopy.h"
#include "LoadOrder.h"
#include "Mo2Env.h"
#include "RepackEngine.h"
#include "RepackJob.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cwctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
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

using namespace TestBsa;

namespace
{
std::uint64_t g_fakeFree = 0;  // free space reported to RepackJob in the low-space test

fs::path TestRoot() { return fs::temp_directory_path() / ("fasterarchives-tests-" + std::to_string(GetCurrentProcessId())); }

// Large entries in Bethesda's serial layouts, a small one and an uncompressed one.
std::vector<File> MainFiles(unsigned a_seed)
{
    return {
        { "meshes\\test", "big.nif", Payload(900'000, a_seed), Store::kLinked },
        { "meshes\\test", "small.nif", Payload(90'000, a_seed + 1), Store::kLinked },
        { "meshes\\test", "stored.nif", Payload(5'000, a_seed + 2), Store::kRaw },
        { "textures\\test", "big.dds", Payload(1'300'000, a_seed + 3), Store::kBig },
    };
}

std::vector<File> TextureFiles(unsigned a_seed)
{
    return {
        { "textures\\a", "one.dds", Payload(700'000, a_seed), Store::kBig },
        { "textures\\a", "two.dds", Noise(600'000, a_seed + 1), Store::kBig },  // incompressible blocks
        { "textures\\b", "three.dds", Payload(300'000, a_seed + 2), Store::kParallel },
    };
}

// An archive every large entry of which grows when repacked: linked frames of
// a repeating 32 KiB pattern store almost nothing past the first 32 KiB (LZ4
// matches reach back 65,535 bytes), while in independent blocks each 64 KiB
// block costs 32 KiB again. 20 entries with a noise tail are the largest
// stored (Inspect samples 16 of them); a_small more are small stored but
// large decoded. The entry sizes do not depend on a_seed, so an "update" for
// the fingerprint needs another a_small.
std::vector<File> NearFiles(unsigned a_seed, unsigned a_small = 10)
{
    auto repeating = [](unsigned a_s, std::size_t a_repeats, std::size_t a_tail) {
        const auto block = Noise(32 * 1024, a_s);
        Bytes v;
        for (std::size_t i = 0; i < a_repeats; ++i) v.insert(v.end(), block.begin(), block.end());
        const auto tail = Noise(a_tail, a_s + 1000);
        v.insert(v.end(), tail.begin(), tail.end());
        return v;
    };
    std::vector<File> files;
    for (unsigned i = 0; i < 20; ++i)
        files.push_back({ "meshes\\big", "b" + std::to_string(i) + ".nif", repeating(a_seed + i, 8, 200'000), Store::kLinked });
    for (unsigned i = 0; i < a_small; ++i)
        files.push_back({ "meshes\\rep", "r" + std::to_string(i) + ".nif", repeating(a_seed + 100 + i, 10, 0), Store::kLinked });
    return files;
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
        Make(data / "Mod - Main.bsa", MainFiles(10));
        Make(data / "Mod - Textures.bsa", TextureFiles(20), true);
        Make(data / "Plain.bsa", { { "sound", "a.wav", Payload(400'000, 30), Store::kRaw } });  // nothing compressed
        Make(data / "Small.bsa", { { "scripts", "a.pex", Payload(60'000, 31), Store::kLinked } });  // only small entries
        fs::copy(data, root / "Originals");
    }
};
}  // namespace

// Tests never depend on how full this machine's disk is: plenty of room, except where a test says otherwise.
std::uint64_t PlentyOfRoom(const fs::path&) { return 1ull << 40; }

// MO2's virtual Data folder, simulated: a Data path and the real file it opens.
std::map<std::wstring, fs::path> g_realOf;
std::wstring LowerPath(const fs::path& a_p)
{
    auto s = a_p.lexically_normal().wstring();
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}
fs::path RealProbe(const fs::path& a_p)
{
    const auto it = g_realOf.find(LowerPath(a_p));
    return it == g_realOf.end() ? a_p : it->second;
}
void Relink(const fs::path& a_target, const fs::path& a_link)
{
    std::error_code ec;
    fs::remove(a_link, ec);
    fs::create_hard_link(a_target, a_link);
}

// A second drive, simulated: folders under g_otherDrive count as drive X (copied to, never renamed into).
fs::path g_otherDrive;
std::wstring TwoDrives(const fs::path& a_p)
{
    const auto other = g_otherDrive.empty() ? std::wstring() : LowerPath(g_otherDrive);
    return !other.empty() && LowerPath(a_p).rfind(other, 0) == 0 ? L"x:\\" : L"c:\\";
}
std::uint64_t LittleOnX(const fs::path& a_p) { return LowerPath(a_p).rfind(L"x:", 0) == 0 ? (1ull << 30) : (1ull << 40); }

int main()
{
    RepackJob::SetFreeSpaceProbe(PlentyOfRoom);
    // ── Format: real archives' quirks ─────────────────────────────────────
    {
        Game g("format");
        CHECK(CodecOf(g.data / "Mod - Main.bsa") == Bsa::Codec::kSerial);
        CHECK(CodecOf(g.data / "Mod - Textures.bsa") == Bsa::Codec::kSerial);
        CHECK(CodecOf(g.data / "Plain.bsa") == Bsa::Codec::kNone);
        CHECK(CodecOf(g.data / "Small.bsa") == Bsa::Codec::kSmall);
        Make(g.root / "Old.bsa", MainFiles(40), false, 104);
        std::string why;
        CHECK(!Bsa::Inspect(g.root / "Old.bsa", &why) && why.find("104") != std::string::npos);
        WriteFile(g.root / "junk.bsa", Bytes(100, 7));
        CHECK(!Bsa::Inspect(g.root / "junk.bsa"));
        // The Python prototype's output (every frame independent 256 KiB blocks) counts as repacked.
        Make(g.root / "Python.bsa", { { "m", "a.nif", Payload(800'000, 41), Store::kLegacy },
                                        { "m", "b.nif", Payload(1'000, 42), Store::kLegacy } });
        CHECK(CodecOf(g.root / "Python.bsa") == Bsa::Codec::kParallel);
    }

    // ── Conversion engine ────────────────────────────────────────────────
    {
        Game g("engine");
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" }) {
            const auto src = g.data / name, lz = g.root / (std::string(name) + ".lz4");
            const auto want = Contents(src);
            CHECK(!want.empty());
            Repack::Stats st;
            CHECK(Repack::Convert(src, lz, 3, {}, nullptr, &st).empty());
            CHECK(CodecOf(lz) == Bsa::Codec::kParallel);
            CHECK(Contents(lz) == want);
            CHECK(SameMetadata(src, lz));
            CHECK(st.converted == 2 && st.entries == want.size() && st.converted + st.copied == st.entries);
            // Converting again changes nothing.
            const auto again = g.root / (std::string(name) + ".again");
            Repack::Stats st2;
            CHECK(Repack::Convert(lz, again, 2, {}, nullptr, &st2).empty());
            CHECK(st2.converted == 0 && ReadFile(again) == ReadFile(lz));
        }
        // Small, stored and already-parallel entries keep Bethesda's bytes.
        const auto lzMain = g.root / "Mod - Main.bsa.lz4", lzTex = g.root / "Mod - Textures.bsa.lz4";
        CHECK(Blob(lzMain, 1) == Blob(g.data / "Mod - Main.bsa", 1));
        CHECK(Blob(lzMain, 2) == Blob(g.data / "Mod - Main.bsa", 2));
        CHECK(Blob(lzTex, 2) == Blob(g.data / "Mod - Textures.bsa", 2));
        // Re-encoded entries keep their embedded name and size prefix, and use the repacker's frame.
        const auto blob = Blob(lzTex, 0);
        const std::string path = "textures\\a\\one.dds";
        CHECK(blob.size() > 1 + path.size() + 4 + 7 && blob[0] == path.size() &&
              std::string(blob.begin() + 1, blob.begin() + 1 + static_cast<std::ptrdiff_t>(path.size())) == path);
        if (blob.size() > 1 + path.size() + 4 + 7) {
            const auto* frame = blob.data() + 1 + path.size() + 4;
            CHECK(frame[4] == 0x64 && frame[5] == 0x40);  // independent 64 KiB blocks + content checksum
        }

        // Records sharing data keep sharing it.
        const auto shared = g.root / "Shared.bsa", sharedOut = g.root / "Shared.lz4.bsa";
        const auto same = Payload(500'000, 50);
        Make(shared, { { "m", "a.nif", same, Store::kLinked }, { "m", "b.nif", same, Store::kLinked },
                       { "m", "c.nif", Payload(400'000, 51), Store::kLinked } }, false, Bsa::kVersion, true);
        Repack::Stats st;
        CHECK(Repack::Convert(shared, sharedOut, 2, {}, nullptr, &st).empty());
        CHECK(st.entries == 2 && st.converted == 2);
        CHECK(Contents(sharedOut) == Contents(shared) && SameMetadata(shared, sharedOut));
        {
            std::ifstream in(sharedOut, std::ios::binary);
            Bsa::Table t;
            CHECK(Bsa::ReadTable(in, t).empty() && t.entries.size() == 3 && t.entries[0].offset == t.entries[1].offset);
        }

        // Verify-only writes nothing and reports the would-be size.
        Repack::Stats dry;
        CHECK(Repack::Convert(g.data / "Mod - Main.bsa", {}, 2, {}, nullptr, &dry).empty());
        CHECK(dry.outFileBytes > 0 && dry.converted == 2);

        // Cancelled conversion leaves no output behind.
        std::atomic<bool> cancel{ true };
        const auto out = g.root / "cancelled.bsa";
        CHECK(Repack::Convert(g.data / "Mod - Main.bsa", out, 1, {}, &cancel) == "cancelled");
        CHECK(!fs::exists(out));
        // A non-archive is rejected without output.
        WriteFile(g.root / "junk.bsa", Bytes(100, 7));
        CHECK(!Repack::Convert(g.root / "junk.bsa", g.root / "junk-out.bsa", 1).empty());
        CHECK(!fs::exists(g.root / "junk-out.bsa"));
        // A damaged frame fails the archive; nothing is written.
        auto damaged = ReadFile(g.data / "Mod - Main.bsa");
        {
            std::ifstream in(g.data / "Mod - Main.bsa", std::ios::binary);
            Bsa::Table t;
            CHECK(Bsa::ReadTable(in, t).empty());
            const auto word = t.entries[0].offset + 4 + 7;  // big.nif's first block size: past any block maximum
            damaged[word] = damaged[word + 1] = damaged[word + 2] = 0xFF;
            damaged[word + 3] = 0x7F;
        }
        WriteFile(g.root / "damaged.bsa", damaged);
        Repack::Stats bad;
        CHECK(!Repack::Convert(g.root / "damaged.bsa", g.root / "damaged-out.bsa", 2, {}, nullptr, &bad).empty());
        CHECK(!fs::exists(g.root / "damaged-out.bsa") && bad.permanent);
        // A file that cannot be opened is no fault of the archive's.
        Repack::Stats missing;
        CHECK(!Repack::Convert(g.root / "missing.bsa", g.root / "missing-out.bsa", 1, {}, nullptr, &missing).empty());
        CHECK(!missing.permanent);
    }

    // ── Size limit: an archive near 2 GB is repacked in part, or not at all ──
    {
        Game g("limit");
        const auto src = g.root / "Near.bsa";
        Make(src, NearFiles(100));
        Repack::Stats full;
        CHECK(Repack::Convert(src, {}, 2, {}, nullptr, &full).empty());
        const auto original = fs::file_size(src);
        CHECK(full.kept == 0 && full.outFileBytes > original + 2'000'000);

        // One byte short of the full repack: some entries keep Bethesda's bytes.
        Repack::SetSizeLimitForTests(full.outFileBytes - 1);
        const auto part = g.root / "Near.part.bsa";
        Repack::Stats st;
        CHECK(Repack::Convert(src, part, 3, {}, nullptr, &st).empty());
        CHECK(st.kept >= 1 && st.converted >= 16 && st.converted + st.kept == 30);
        CHECK(st.outFileBytes <= full.outFileBytes - 1 && fs::file_size(part) == st.outFileBytes);
        CHECK(CodecOf(part) == Bsa::Codec::kParallel);  // still read as repacked: never offered again
        CHECK(Contents(part) == Contents(src) && SameMetadata(src, part));
        Repack::Stats dry;  // verify-only gives the same result
        CHECK(Repack::Convert(src, {}, 2, {}, nullptr, &dry).empty());
        CHECK(dry.outFileBytes == st.outFileBytes && dry.kept == st.kept);

        // No room at all (the limit is then the archive's own size): fails for good, nothing written.
        Repack::SetSizeLimitForTests(1);
        Repack::Stats none;
        const auto failed = g.root / "Near.failed.bsa";
        CHECK(!Repack::Convert(src, failed, 2, {}, nullptr, &none).empty() && none.permanent && !fs::exists(failed));

        // In place: the failure is recorded, and the archive is not offered again until it changes.
        fs::remove(g.data / "Mod - Main.bsa");
        fs::remove(g.data / "Mod - Textures.bsa");
        fs::copy_file(src, g.data / "Near.bsa");
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 0 && r.failed == 1);
        CHECK(ReadFile(g.data / "Near.bsa") == ReadFile(src));  // untouched
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.empty() && plan.notRepackable.size() == 1 && plan.declined.empty());
        CHECK(!plan.notRepackable.empty() && plan.notRepackable[0].rfind("Near.bsa: too close to 2 GB", 0) == 0);
        Repack::SetSizeLimitForTests(0);
        Make(g.data / "Near.bsa", NearFiles(300, 11));  // a mod update
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.notRepackable.empty());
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
        Make(g.data / "Mod - Main.bsa", MainFiles(11));  // a mod update
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.declined.size() == 1);
        CHECK(!plan.toRepack.empty() && plan.toRepack[0].path.filename() == "Mod - Main.bsa");
        fs::remove(RepackJob::NotRepackedListFor(g.data));  // deleting the list brings every offer back
        CHECK(RepackJob::BuildPlan(g.data).toRepack.size() == 2);
    }

    // ── Plan ─────────────────────────────────────────────────────────────
    {
        Game g("plan");
        Make(g.data / "Old.bsa", MainFiles(40), false, 104);
        Make(g.data / "Repacked.bsa", { { "m", "a.nif", Payload(800'000, 41), Store::kParallel } });
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 2);
        CHECK(plan.nothingToRepack == 2 && plan.alreadyRepacked == 1 && plan.unreadable.size() == 1);
        CHECK(plan.estimatedBytes >= plan.sourceBytes);
        CHECK(plan.NeededBytes(RepackJob::Mode::kBackup) > plan.NeededBytes(RepackJob::Mode::kReplace));
        CHECK(plan.backupDir == g.root / "Faster Archives" / "Backup");
    }

    // ── Backup mode: apply, then restore gives the original bytes back ───
    {
        Game g("backup");
        const auto plan = RepackJob::BuildPlan(g.data);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0 && !r.cancelled);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" }) {
            CHECK(CodecOf(g.data / name) == Bsa::Codec::kParallel);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
            CHECK(ReadFile(plan.backupDir / name) == ReadFile(g.root / "Originals" / name));
        }
        for (const auto* name : { "Plain.bsa", "Small.bsa" }) {
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
            CHECK(!fs::exists(plan.backupDir / name));
        }
        CHECK(RepackJob::BuildPlan(g.data).toRepack.empty());  // nothing left to offer
        CHECK(fs::exists(plan.toolDir / "repack.log"));

        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 2 && back.failed == 0);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa", "Plain.bsa", "Small.bsa" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.backupDir));
    }

    // ── Replace mode: no backups; restore leaves the readable archives ───
    {
        Game g("replace");
        const auto plan = RepackJob::BuildPlan(g.data);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(!fs::exists(plan.backupDir));
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" }) {
            CHECK(CodecOf(g.data / name) == Bsa::Codec::kParallel);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
            CHECK(SameMetadata(g.data / name, g.root / "Originals" / name));
        }
        const auto repacked = ReadFile(g.data / "Mod - Main.bsa");
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 0 && back.failed == 0 && !back.messages.empty());
        CHECK(ReadFile(g.data / "Mod - Main.bsa") == repacked);
    }

    // ── The Python prototype's X.bsa.bak backups are restored too ────────────
    {
        Game g("legacy-backup");
        const auto arc = g.data / "Mod - Main.bsa";
        CHECK(Repack::Convert(arc, g.root / "repacked.bsa", 1).empty());
        fs::rename(arc, fs::path(arc.wstring() + L".bak"));
        fs::rename(g.root / "repacked.bsa", arc);
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 1 && back.failed == 0);
        CHECK(ReadFile(arc) == ReadFile(g.root / "Originals" / "Mod - Main.bsa"));
        CHECK(!fs::exists(fs::path(arc.wstring() + L".bak")));
    }

    // ── A mod updated after repacking (backup mode) ──────────────────────
    {
        Game g("updated");
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 2);
        CHECK(fs::exists(plan.toolDir / "repacked.txt") && RepackJob::BuildPlan(g.data).replaced.empty());
        // The mod manager installs a new version: a serial archive replaces the repacked one.
        Make(g.data / "Mod - Main.bsa", MainFiles(99));
        const auto updated = ReadFile(g.data / "Mod - Main.bsa");
        const auto again = RepackJob::BuildPlan(g.data);
        CHECK(again.toRepack.size() == 1 && again.toRepack[0].path.filename() == "Mod - Main.bsa");
        CHECK(again.replaced.size() == 1 && again.replaced[0] == "Mod - Main.bsa");
        // Restore must not put the outdated backup over the newer archive.
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 1 && back.failed == 0);  // only the textures archive was still repacked
        CHECK(ReadFile(g.data / "Mod - Main.bsa") == updated);
        CHECK(fs::exists(plan.backupDir / "Mod - Main.bsa"));
        // A restored archive is offered as new, not as replaced.
        const auto restored = RepackJob::BuildPlan(g.data);
        CHECK(restored.toRepack.size() == 2 && restored.replaced.size() == 1 && restored.replaced[0] == "Mod - Main.bsa");
        // Repacking again (the update plus the restored textures archive) replaces the
        // outdated backup with the current original.
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(g.data), RepackJob::Mode::kBackup, 1).done == 2);
        CHECK(ReadFile(plan.backupDir / "Mod - Main.bsa") == updated);
    }

    // ── Crash recovery ───────────────────────────────────────────────────
    {
        Game g("recover");
        const auto tool = g.root / "Faster Archives", backup = tool / "Backup";
        fs::create_directories(backup);
        const auto mainArc = g.data / "Mod - Main.bsa", texArc = g.data / "Mod - Textures.bsa";
        const auto original = ReadFile(mainArc);

        // a) A half-written output is always removed.
        WriteFile(fs::path(mainArc.wstring() + L".lz4-part"), Bytes(1000, 1));
        // b) Interrupted between "original to backup" and "install": finish the install.
        CHECK(Repack::Convert(mainArc, fs::path(mainArc.wstring() + L".lz4-new"), 1).empty());
        fs::rename(mainArc, backup / "Mod - Main.bsa");
        { std::ofstream(tool / "in-progress", std::ios::binary) << "Mod - Main.bsa"; }
        RepackJob::Recover(g.data);
        CHECK(!fs::exists(fs::path(mainArc.wstring() + L".lz4-part")));
        CHECK(fs::exists(mainArc) && CodecOf(mainArc) == Bsa::Codec::kParallel);
        CHECK(!fs::exists(fs::path(mainArc.wstring() + L".lz4-new")) && !fs::exists(tool / "in-progress"));
        CHECK(ReadFile(backup / "Mod - Main.bsa") == original);

        // c) Original moved to backup, new copy lost: put the original back.
        const auto texOriginal = ReadFile(texArc);
        fs::rename(texArc, backup / "Mod - Textures.bsa");
        { std::ofstream(tool / "in-progress", std::ios::binary) << "Mod - Textures.bsa"; }
        RepackJob::Recover(g.data);
        CHECK(ReadFile(texArc) == texOriginal && !fs::exists(backup / "Mod - Textures.bsa"));

        // d) No intent marker: a missing archive was uninstalled; never resurrect it.
        fs::remove(mainArc);
        RepackJob::Recover(g.data);
        CHECK(!fs::exists(mainArc) && fs::exists(backup / "Mod - Main.bsa"));

        // e) A finished new copy next to an existing archive is discarded (redone later).
        CHECK(Repack::Convert(texArc, fs::path(texArc.wstring() + L".lz4-new"), 1).empty());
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
        CHECK(CodecOf(plan.toRepack[0].path) == Bsa::Codec::kParallel);
        CHECK(CodecOf(plan.toRepack[1].path) == Bsa::Codec::kSerial);
        CHECK(Contents(plan.toRepack[0].path) == Contents(g.root / "Originals" / plan.toRepack[0].path.filename()));
        bool leftovers = false;
        for (const auto& e : fs::directory_iterator(g.data))
            leftovers |= e.path().extension() == ".lz4-part" || e.path().extension() == ".lz4-new";
        CHECK(!leftovers);
    }

    // ── Hard links (a Vortex deployment, a test copy) are left as they are ─
    {
        Game g("hard-links");
        const auto shared = g.root / "Staging";
        fs::create_directories(shared);
        const auto linked = g.data / "Mod - Textures.bsa";
        CHECK(CreateHardLinkW((shared / "Mod - Textures.bsa").c_str(), linked.c_str(), nullptr) != FALSE);
        CHECK(RepackJob::LinkCount(linked) == 2 && RepackJob::LinkCount(g.data / "Mod - Main.bsa") == 1);
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.bsa");
        CHECK(plan.hardLinked.size() == 1 && plan.hardLinked[0] == "Mod - Textures.bsa");
        const auto before = ReadFile(linked);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 1);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(ReadFile(linked) == before && ReadFile(shared / "Mod - Textures.bsa") == before && RepackJob::LinkCount(linked) == 2);
        CHECK(CodecOf(g.data / "Mod - Main.bsa") == Bsa::Codec::kParallel);
    }

    // ── Only archives the game loads are offered ─────────────────────────
    {
        Game g("load-order");  // Mod - Main.bsa and Mod - Textures.bsa need repacking; Plain.bsa, Small.bsa do not
        const auto text = [](const std::string& a_s) { return Bytes(a_s.begin(), a_s.end()); };
        WriteFile(g.root / "Skyrim.ini", text("[Archive]\r\nsResourceArchiveList=Plain.bsa, Skyrim - Misc.bsa\r\n"
                                              "sResourceArchiveList2=\r\n"));
        WriteFile(g.root / "SkyrimCustom.ini", text("[Archive]\r\nsResourceArchiveList2=Small.bsa\r\n"));
        WriteFile(g.root / "Skyrim.ccc", text("ccFoo.esl\r\n"));
        WriteFile(g.root / "plugins.txt", text("\xEF\xBB\xBF# comment\r\n*Mod.esp\r\nInactive.esp\r\n"));
        LoadOrder::Sources s;
        s.pluginsTxt = g.root / "plugins.txt";
        s.inis = { g.root / "Skyrim.ini", g.root / "SkyrimCustom.ini" };
        s.ccc = g.root / "Skyrim.ccc";
        s.masters = { L"Skyrim.esm" };
        const auto loaded = LoadOrder::Archives(s);
        const auto has = [&](const wchar_t* a_name) { return std::binary_search(loaded.begin(), loaded.end(), std::wstring(a_name)); };
        CHECK(has(L"plain.bsa") && has(L"skyrim - misc.bsa") && has(L"small.bsa"));  // INI lists, the custom one wins
        CHECK(has(L"mod.bsa") && has(L"mod - textures.bsa") && has(L"skyrim - textures.bsa") && has(L"ccfoo.bsa"));
        CHECK(!has(L"inactive.bsa") && !has(L"mod - main.bsa"));  // a plugin loads <name>.bsa and <name> - Textures.bsa only
        const auto plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.loadOrderKnown && plan.notLoaded == 1);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Textures.bsa");
        CHECK(!LoadOrder::Locate(g.data));  // no game executable: not a Skyrim install, every archive counts

        // Plugin names beyond ASCII: the game, LOOT and Mod Organizer write plugins.txt in the ANSI
        // code page, other tools in UTF-8. Both are read, and neither stops the load-order check.
        const auto acp = [](const std::string& a_bytes) {
            std::wstring w(a_bytes.size(), L'\0');
            w.resize(MultiByteToWideChar(CP_ACP, 0, a_bytes.data(), static_cast<int>(a_bytes.size()), w.data(),
                static_cast<int>(w.size())));
            return w;
        };
        const auto has2 = [](const std::vector<std::wstring>& a_list, const std::wstring& a_name) {
            return std::binary_search(a_list.begin(), a_list.end(), a_name);
        };
        WriteFile(g.root / "plugins.txt", text("# ANSI\r\n*Caf\xE9.esp\r\n*Mod.esp\r\n"));
        bool threw = false;
        std::vector<std::wstring> ansi;
        try {
            ansi = LoadOrder::Archives(s);
        } catch (...) {
            threw = true;
        }
        CHECK(!threw && has2(ansi, acp("caf\xE9.bsa")) && has2(ansi, L"mod.bsa"));
        WriteFile(g.root / "plugins.txt", text("*\xC3\xA9t\xC3\xA9.esp\r\n"));
        const auto utf8 = LoadOrder::Archives(s);
        CHECK(has2(utf8, L"été.bsa") && has2(utf8, L"été - textures.bsa"));

        // Archive Name Extender: its extra names per plugin load too, and the ones its INI adds.
        CHECK(LoadOrder::ExtenderSuffixes(g.data).empty());
        fs::create_directories(g.data / "SKSE" / "Plugins");
        WriteFile(g.data / "SKSE" / "Plugins" / "ArchiveNameExtender.dll", Bytes(16, 1));
        WriteFile(g.data / "SKSE" / "Plugins" / "ArchiveNameExtender.ini",
            text("[General]\r\nsAdditionalArchivePrefix=\" - Extra1, - Extra2\"\r\n"));
        s.extraSuffixes = LoadOrder::ExtenderSuffixes(g.data);
        WriteFile(g.root / "Skyrim.ini", text("[Archive]\r\nsResourceArchiveList=Skyrim - Voices_fr0.bsa\r\n"));
        WriteFile(g.root / "plugins.txt", text("*Mod.esp\r\n"));
        const auto extended = LoadOrder::Archives(s);
        CHECK(has2(extended, L"mod - textures0.bsa") && has2(extended, L"mod - textures8.bsa"));
        CHECK(has2(extended, L"mod - meshes3.bsa") && has2(extended, L"mod - sounds9.bsa") && has2(extended, L"mod - patch.bsa"));
        CHECK(has2(extended, L"mod - voices_fr11.bsa") && !has2(extended, L"mod - voices_en0.bsa"));  // the game's language
        CHECK(has2(extended, L"mod - extra1.bsa") && has2(extended, L"mod - extra2.bsa"));
        CHECK(!has2(extended, L"mod - textures9.bsa") && !has2(extended, L"inactive - textures0.bsa"));
        s.extraSuffixes.clear();

        // Skyrim VR without Skyrim_Default.ini or [Archive] INI keys: built-in engine defaults supply all 19 base BSAs.
        WriteFile(g.root / "SkyrimVR.exe", Bytes(16, 0));
        auto vrSources = LoadOrder::Locate(g.data);
        CHECK(vrSources.has_value());
        if (vrSources) {
            // Isolate from the host machine's Documents\My Games\Skyrim VR folder.
            vrSources->inis = { g.root / "Skyrim_Default.ini", g.root / "SkyrimVR.ini" };
            WriteFile(g.root / "SkyrimVR.ini", text("[VR]\r\nfVrScale=70.0\r\n"));
            const auto vrIni = LoadOrder::IniArchives(*vrSources);
            CHECK(vrIni.size() == 19);
            CHECK(has2(vrIni, L"skyrim - misc.bsa") && has2(vrIni, L"skyrim - meshes0.bsa") &&
                  has2(vrIni, L"skyrim - textures0.bsa") && has2(vrIni, L"skyrim - textures8.bsa") &&
                  has2(vrIni, L"skyrim - patch.bsa") && has2(vrIni, L"skyrim_vr - main.bsa"));
            // An explicit [Archive] override in SkyrimVR.ini still wins over the built-in default.
            WriteFile(g.root / "SkyrimVR.ini", text("[Archive]\r\nsResourceArchiveList2=Custom.bsa\r\n"));
            const auto vrOverride = LoadOrder::IniArchives(*vrSources);
            CHECK(has2(vrOverride, L"custom.bsa") && !has2(vrOverride, L"skyrim - textures0.bsa") &&
                  has2(vrOverride, L"skyrim - meshes0.bsa") && has2(vrOverride, L"skyrim_vr - main.bsa"));
        }
    }

    // ── Faster File Copy is switched off in its INI, other settings kept ─
    {
        const auto dir = TestRoot() / "ffc";
        fs::create_directories(dir);
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kNotInstalled);
        WriteFile(dir / "FasterFileCopy.dll", Bytes(16, 0));
        const std::string ini = "[General]\r\nbEnabled=1\r\nbEnableMmap=1\r\n";
        WriteFile(dir / "FasterFileCopy.ini", Bytes(ini.begin(), ini.end()));
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kTurnedOff);
        CHECK(GetPrivateProfileIntW(L"General", L"bEnabled", 1, (dir / "FasterFileCopy.ini").c_str()) == 0);
        CHECK(GetPrivateProfileIntW(L"General", L"bEnableMmap", 0, (dir / "FasterFileCopy.ini").c_str()) == 1);
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kAlreadyOff);
        fs::remove(dir / "FasterFileCopy.ini");  // no INI yet: Faster File Copy's defaults, enabled
        CHECK(FasterFileCopy::TurnOff(dir) == FasterFileCopy::Result::kTurnedOff);
        CHECK(GetPrivateProfileIntW(L"General", L"bEnabled", 1, (dir / "FasterFileCopy.ini").c_str()) == 0);
    }

    // ── Archives a Vortex deployment manifest lists are left as they are ─
    {
        Game g("vortex");
        // Vortex's format, with an escaped character and a file in a subfolder.
        WriteFile(g.data / "vortex.deployment.json",
            [] {
                const std::string json = "{\r\n  \"version\": 2,\r\n  \"deploymentMethod\": \"move\",\r\n  \"files\": [\r\n"
                                         "    {\"relPath\": \"Mod - Te\\u0078tures.bsa\", \"source\": \"Mod-1\", \"time\": 1},\r\n"
                                         "    {\"relPath\" : \"textures\\\\a\\\\one.dds\", \"source\": \"Mod-1\", \"time\": 1}\r\n"
                                         "  ]\r\n}\r\n";
                return Bytes(json.begin(), json.end());
            }());
        const auto listed = RepackJob::VortexDeployed(g.data);
        CHECK(listed.size() == 2 && listed[0] == L"mod - textures.bsa" && listed[1] == L"textures\\a\\one.dds");

        // A character outside the BMP (a surrogate pair) and an unpaired surrogate never throw.
        fs::create_directories(g.root / "Odd");
        WriteFile(g.root / "Odd" / "vortex.deployment.json", [] {
            const std::string json = "{\"deploymentMethod\": \"move\", \"files\": [{\"relPath\": \"A \\ud83d\\ude00.bsa\", "
                                     "\"source\": \"x\"}, {\"relPath\": \"B \\ud800.bsa\", \"source\": \"y\"}]}";
            return Bytes(json.begin(), json.end());
        }());
        const auto odd = RepackJob::VortexDeployed(g.root / "Odd");
        CHECK(odd.size() == 2 && odd[0] == L"a \U0001F600.bsa" && odd[1] == L"b \uFFFD.bsa");
        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.bsa");
        CHECK(plan.vortexDeployed.size() == 1 && plan.vortexDeployed[0] == "Mod - Textures.bsa");
    }

    // ── Vortex hard-link deployment: copies go into our own Vortex mod ───
    {
        Game g("vortex-staged");  // Mod - Main.bsa stays a real file in Data (a base game archive)
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.bsa");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            fs::remove(g.data / name);
            fs::create_hard_link(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                     "\"Mod - Textures.bsa\", \"source\": \"" + a_source + "\", \"time\": 1}]}";
            WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        };
        fs::create_directories(staging / "ModA-1-0");
        fs::copy_file(g.data / name, staging / "ModA-1-0" / name);
        deploy(staging / "ModA-1-0" / name, "ModA-1-0");

        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.bsa");
        CHECK(plan.toVortexMod.size() == 1 && plan.toVortexMod[0].path.filename() == name);
        CHECK(plan.vortexModDir == modDir && plan.hardLinked.empty() && plan.Count() == 2);
        CHECK(plan.NeededBytes(RepackJob::Mode::kReplace) > plan.vortexEstimatedBytes);
        std::size_t lastIndex = 0, lastCount = 0;
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kReplace, 2,
            [&](std::size_t i, std::size_t n, const std::string&, std::uint64_t, std::uint64_t) { lastIndex = i, lastCount = n; });
        CHECK(r.done == 2 && r.failed == 0 && lastIndex == 1 && lastCount == 2);
        CHECK(CodecOf(g.data / "Mod - Main.bsa") == Bsa::Codec::kParallel);  // in place
        CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));  // the mod's own file untouched
        CHECK(ReadFile(staging / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        CHECK(RepackJob::LinkCount(g.data / name) == 2);
        CHECK(CodecOf(modDir / name) == Bsa::Codec::kParallel && Contents(modDir / name) == Contents(g.root / "Originals" / name));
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
        Make(staging / "ModA-1-1" / name, TextureFiles(55), true);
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
        Make(staging / "ModA-1-1" / name, TextureFiles(56), true);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        CHECK(RepackJob::RememberDeclined(plan) == 1);
        CHECK(ReadFile(g.data / name) == ReadFile(staging / "ModA-1-1" / name));
        CHECK(fs::equivalent(g.data / name, modDir / name) && RepackJob::LinkCount(modDir / name) == 2);
        CHECK(!fs::exists(modDir / (name.wstring() + L".lz4-new")));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty());
        // The next update is offered again; repacked, it is written into that same file.
        Make(staging / "ModA-1-1" / name, TextureFiles(55), true);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 1);
        CHECK(r.done == 1 && r.updatedInPlace == 1 && CodecOf(g.data / name) == Bsa::Codec::kParallel);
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
        // keeps what they say about the archives repacked in place (backed up here).
        const auto howTo = plan.toolDir / "How to restore.txt";
        const auto text = [&] {
            const auto b = ReadFile(howTo);
            return std::string(b.begin(), b.end());
        };
        RepackJob::WriteRestoreInstructions(RepackJob::BuildPlan(g.data), RepackJob::Mode::kBackup, "restore");
        CHECK(text().find("Backup") == std::string::npos);  // nothing to repack in place: no backup claims
        CHECK(text().find("Vortex") != std::string::npos);
        auto vortexOnly = RepackJob::BuildPlan(g.data);
        vortexOnly.toVortexMod.emplace_back();
        const auto before = text();
        RepackJob::WriteRestoreInstructions(vortexOnly, RepackJob::Mode::kBackup, "restore");
        CHECK(text() == before);  // already there: unchanged, no backup claims added

        // The mod is updated to a version that needs no repacking: our old copy
        // would keep overriding it, so it is replaced by a copy of the new one.
        Make(staging / "ModA-1-1" / name, { { "textures\\a", "one.dds", Payload(5'000, 90), Store::kRaw } });
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1 && CodecOf(staging / "ModA-1-1" / name) == Bsa::Codec::kNone);
        r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 1);
        CHECK(r.done == 1 && r.updatedInPlace == 1 && Contents(modDir / name) == Contents(staging / "ModA-1-1" / name));
        // That plain copy is still recognised as ours, so a later update is seen too.
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty() && plan.alreadyRepacked == 2);
        Make(staging / "ModA-1-1" / name, TextureFiles(66), true);
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1 && plan.toVortexMod[0].info.NeedsRepack());

        // Restore puts back the in-place backup only, and names the Vortex mod.
        r = RepackJob::Restore(g.data);
        bool named = false;
        for (const auto& m : r.messages) named |= m.find("Vortex mod") != std::string::npos;
        CHECK(named && fs::exists(modDir / name));
    }

    // ── Vortex, "in a separate mod, keep original files" (backup mode with the mods' archives): the game's own
    //    archive is replaced in place with its original in the backup folder, the mod's is copied into our
    //    Vortex mod and its own file (and Data's link to it) stays as it is ───
    {
        Game g("vortex-separate");  // Mod - Main.bsa stays a real file in Data (a base game archive)
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.bsa");
        fs::create_directories(staging / "ModA-1-0");
        fs::copy_file(g.data / name, staging / "ModA-1-0" / name);
        fs::remove(g.data / name);
        fs::create_hard_link(staging / "ModA-1-0" / name, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                 "\"Mod - Textures.bsa\", \"source\": \"ModA-1-0\", \"time\": 1}]}";
        WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));

        const auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.size() == 1 && plan.Count() == 2);
        // Only the game's own original is kept in the backup folder; the mod's goes nowhere.
        CHECK(plan.UsesBackupFolder(RepackJob::Mode::kBackup));
        CHECK(plan.BackupBytes(RepackJob::Mode::kBackup) == plan.toRepack[0].info.fileSize);
        CHECK(plan.Fits(RepackJob::Mode::kBackup));
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0 && r.vortexDone == 1);
        CHECK(CodecOf(g.data / "Mod - Main.bsa") == Bsa::Codec::kParallel);
        CHECK(ReadFile(plan.backupDir / "Mod - Main.bsa") == ReadFile(g.root / "Originals" / "Mod - Main.bsa"));
        CHECK(ReadFile(staging / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));  // the mod untouched
        CHECK(RepackJob::LinkCount(g.data / name) == 2 && fs::equivalent(g.data / name, staging / "ModA-1-0" / name));
        CHECK(!fs::exists(plan.backupDir / name) && !fs::exists(plan.backupDir / "Vortex"));
        CHECK(CodecOf(modDir / name) == Bsa::Codec::kParallel && Contents(modDir / name) == Contents(g.root / "Originals" / name));
        // Until the player enables and deploys our mod: a reminder, not a new offer.
        const auto after = RepackJob::BuildPlan(g.data);
        CHECK(after.Count() == 0 && after.awaitingVortex.size() == 1);

        // Restore brings back the game's own original and leaves our Vortex mod to the player.
        const auto back = RepackJob::Restore(g.data);
        bool named = false;
        for (const auto& m : back.messages) named |= m.find("Vortex mod") != std::string::npos;
        CHECK(named && fs::exists(modDir / name));
        CHECK(ReadFile(g.data / "Mod - Main.bsa") == ReadFile(g.root / "Originals" / "Mod - Main.bsa"));
        CHECK(ReadFile(staging / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
    }

    // ── Vortex: an update that cannot be repacked replaces our older copy's bytes ──
    {
        Game g("vortex-stale");
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Near.bsa");
        fs::remove(g.data / "Mod - Main.bsa");
        fs::remove(g.data / "Mod - Textures.bsa");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            fs::remove(g.data / name);
            fs::create_hard_link(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                     "\"Near.bsa\", \"source\": \"" + a_source + "\", \"time\": 1}]}";
            WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        };
        fs::create_directories(staging / "ModB");
        Make(staging / "ModB" / name, NearFiles(700));
        deploy(staging / "ModB" / name, "ModB");
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 1);
        deploy(modDir / name, "Faster Archives - Repacked");  // ours wins the conflict

        Make(staging / "ModB" / name, NearFiles(800, 11));  // the mod is updated
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        Repack::SetSizeLimitForTests(1);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        Repack::SetSizeLimitForTests(0);
        CHECK(r.done == 0 && r.failed == 1);
        CHECK(ReadFile(g.data / name) == ReadFile(staging / "ModB" / name));  // the game has the update
        CHECK(fs::equivalent(g.data / name, modDir / name));                  // Vortex keeps its link
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty());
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
        CHECK(CodecOf(plan.toRepack[0].path) == Bsa::Codec::kParallel);
        CHECK(Contents(plan.toRepack[0].path) == Contents(g.root / "Originals" / plan.toRepack[0].path.filename()));
        CHECK(ReadFile(plan.toRepack[1].path) == ReadFile(g.root / "Originals" / plan.toRepack[1].path.filename()));
        bool leftovers = false;
        for (const auto& e : fs::directory_iterator(g.data))
            leftovers |= e.path().extension() == ".lz4-part" || e.path().extension() == ".lz4-new";
        CHECK(!leftovers);
        const auto log = ReadFile(plan.toolDir / "repack.log");
        CHECK(std::string(log.begin(), log.end()).find("stopped: ") != std::string::npos);
        RepackJob::SetFreeSpaceProbe(PlentyOfRoom);
    }

    // ── MO2: copies go into a mod folder; originals are never touched ────
    {
        Game g("mo2");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const char* names[] = { "Mod - Main.bsa", "Mod - Textures.bsa" };
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 2 && plan.outputDir == modDir);
        CHECK(plan.NeededBytes(RepackJob::Mode::kMo2Mod) == plan.NeededBytes(RepackJob::Mode::kBackup));
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto* name : names) {
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
            CHECK(CodecOf(modDir / name) == Bsa::Codec::kParallel);
            CHECK(Contents(modDir / name) == Contents(g.root / "Originals" / name));
            CHECK(SameMetadata(modDir / name, g.root / "Originals" / name));
        }
        CHECK(fs::exists(modDir / "meta.ini") && fs::exists(modDir / "Faster Archives - sources.txt"));
        CHECK(!fs::exists(modDir / "Plain.bsa") && !fs::exists(g.root / "Faster Archives"));

        // Mod not enabled yet: the game still sees the originals. Remind, don't repack again.
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.empty() && plan.awaitingEnable.size() == 2);

        // Enabled and last: MO2's virtual Data shows our copies (simulated with links).
        const auto vfs = g.root / "VirtualData";
        fs::create_directories(vfs);
        for (const auto* name : names) fs::create_hard_link(modDir / name, vfs / name);
        fs::create_hard_link(g.data / "Plain.bsa", vfs / "Plain.bsa");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.empty() && plan.awaitingEnable.empty() && plan.alreadyRepacked == 2);

        // A source re-dated without changing (as Vortex does to the base archives) is not an update.
        fs::last_write_time(g.data / "Mod - Textures.bsa", fs::file_time_type::clock::now() - std::chrono::hours(24 * 365));
        CHECK(RepackJob::BuildPlan(vfs, modDir).toRepack.empty());

        // The mod is updated: its real archive changes behind our copy. Repack from the new file.
        Make(g.data / "Mod - Main.bsa", MainFiles(77));
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, g.data / "Mod - Main.bsa"));
        r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 1);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(Contents(modDir / "Mod - Main.bsa") == Contents(g.data / "Mod - Main.bsa"));
        fs::remove(vfs / "Mod - Main.bsa");
        fs::create_hard_link(modDir / "Mod - Main.bsa", vfs / "Mod - Main.bsa");
        CHECK(RepackJob::BuildPlan(vfs, modDir).toRepack.empty());

        // Undo: only Faster Archives' files are removed, then the empty folder.
        WriteFile(modDir / "Someone else.bsa", Bytes(64, 3));
        r = RepackJob::RestoreMo2(modDir);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(fs::exists(modDir / "Someone else.bsa") && !fs::exists(modDir / "Mod - Main.bsa"));
        CHECK(!fs::exists(modDir / "meta.ini") && !fs::exists(modDir / "Faster Archives - sources.txt"));
    }

    // ── MO2: declining the refresh of an updated archive removes our older copy ──
    // Refreshes ignore the declined list (the older copy would keep overriding
    // the update), so the offer would otherwise return on every start.
    {
        Game g("mo2-declined");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 2);
        const auto vfs = g.root / "VirtualData";  // our mod enabled and last
        fs::create_directories(vfs);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" }) fs::create_hard_link(modDir / name, vfs / name);
        Make(g.data / "Mod - Main.bsa", MainFiles(77));  // the mod is updated
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1);
        CHECK(RepackJob::RememberDeclined(plan) == 1);
        CHECK(!fs::exists(modDir / "Mod - Main.bsa") && fs::exists(modDir / "Mod - Textures.bsa"));
        fs::remove(vfs / "Mod - Main.bsa");  // MO2 now shows the updated original
        fs::create_hard_link(g.data / "Mod - Main.bsa", vfs / "Mod - Main.bsa");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.empty() && plan.declined.size() == 1 && plan.alreadyRepacked == 1);
    }

    // ── MO2: an update that cannot be repacked removes our older copy ─────
    // The old copy would otherwise keep overriding the updated archive.
    {
        Game g("mo2-stale");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        fs::remove(g.data / "Mod - Main.bsa");
        fs::remove(g.data / "Mod - Textures.bsa");
        Make(g.data / "Near.bsa", NearFiles(500));
        auto plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 1);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 1);
        const auto vfs = g.root / "VirtualData";  // our mod enabled and last
        fs::create_directories(vfs);
        fs::create_hard_link(modDir / "Near.bsa", vfs / "Near.bsa");

        Make(g.data / "Near.bsa", NearFiles(600, 11));  // the mod is updated
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1);
        Repack::SetSizeLimitForTests(1);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        Repack::SetSizeLimitForTests(0);
        CHECK(r.done == 0 && r.failed == 1 && !fs::exists(modDir / "Near.bsa"));
        // MO2 now shows the updated original, which is not offered again.
        fs::remove(vfs / "Near.bsa");
        fs::create_hard_link(g.data / "Near.bsa", vfs / "Near.bsa");
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.empty() && plan.notRepackable.size() == 1 && plan.awaitingEnable.empty());
    }

    // ── MO2: originals in the game's own Data folder (the base game's) ───
    // With our mod enabled, MO2 opens our copy at the original's own path, so
    // that path no longer leads to the original: not an update, no new offer.
    {
        Game g("mo2-data");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const char* names[] = { "Mod - Main.bsa", "Mod - Textures.bsa" };
        // Any executable with a version resource stands in for the game's.
        fs::copy_file("C:\\Windows\\System32\\notepad.exe", g.root / "SkyrimSE.exe");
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
        CHECK(plan.hiddenOriginals == 2);  // a game update to them shows through the recorded game version
        // Should the virtual path report another file than our copy, its fingerprint still tells it is ours.
        fs::remove(g.data / names[0]);
        fs::copy_file(modDir / names[0], g.data / names[0]);
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.empty() && plan.hiddenOriginals == 2);
        fs::remove(g.data / names[0]);
        fs::create_hard_link(modDir / names[0], g.data / names[0]);

        // Disabled again after a game update changed one original: that one is offered, the other reminded.
        for (const auto* name : names) {
            fs::remove(g.data / name);
            fs::rename(g.root / "Hidden" / name, g.data / name);
        }
        Make(g.data / "Mod - Main.bsa", MainFiles(78));
        plan = RepackJob::BuildPlan(g.data, modDir);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == "Mod - Main.bsa");
        CHECK(plan.awaitingEnable.size() == 1 && plan.awaitingEnable[0] == "Mod - Textures.bsa");
        CHECK(plan.hiddenOriginals == 0);

        // Removing the mod's files takes the recorded game version along.
        r = RepackJob::RestoreMo2(modDir);
        CHECK(r.done == 2 && !fs::exists(modDir));
    }

    // ── A double-click restore beside the backups, with a copy of the tool ──
    // It works after Faster Archives is removed. Only runs that keep originals
    // write it; later runs refresh it once it exists.
    {
        Game g("restore-script");
        const auto text = [](const fs::path& a_p) {
            const auto b = ReadFile(a_p);
            return std::string(b.begin(), b.end());
        };
        auto plan = RepackJob::BuildPlan(g.data);
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kBackup, "restore");
        CHECK(!fs::exists(RepackJob::RestoreScriptFor(g.data)));  // only the repack tool writes it

        const auto tool = g.root / "plugin" / "FasterArchivesTool.exe";
        WriteFile(tool, Bytes(1234, 7));
        RepackJob::SetRestoreTool(tool);
        CHECK(!RepackJob::KeepsRestorableOriginals(plan, RepackJob::Mode::kReplace));
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kReplace, "restore");
        CHECK(!fs::exists(RepackJob::RestoreScriptFor(g.data)));  // nothing kept to put back
        CHECK(RepackJob::KeepsRestorableOriginals(plan, RepackJob::Mode::kBackup));
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kBackup, "restore");
        const auto script = text(RepackJob::RestoreScriptFor(g.data));
        CHECK(RepackJob::RestoreScriptFor(g.data) == plan.toolDir / "Restore archives.cmd");
        CHECK(ReadFile(RepackJob::RestoreToolFor(g.data)) == ReadFile(tool));
        CHECK(script.find("--restore \"" + g.data.string() + "\" --gui") != std::string::npos);
        CHECK(script.find(RepackJob::RestoreToolFor(g.data).string()) != std::string::npos);
        CHECK(script.find("--mo2-mod") == std::string::npos);
        CHECK(text(plan.toolDir / "How to restore.txt").find("Restore archives.cmd") != std::string::npos);

        // A later run without backups refreshes the copy (the newest tool restores everything).
        WriteFile(tool, Bytes(2345, 8));
        RepackJob::WriteRestoreInstructions(plan, RepackJob::Mode::kReplace, "restore");
        CHECK(ReadFile(RepackJob::RestoreToolFor(g.data)) == ReadFile(tool));

        // The script restores with the copy, also after Faster Archives is removed.
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 2);
        CHECK(RepackJob::Restore(g.data).done == 2);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));

        // MO2 with archives repacked inside their mods: the script names the mod folder.
        auto mo2 = plan;
        mo2.outputDir = g.root / "mods" / "Faster Archives - Repacked";
        mo2.toRepackInside.push_back(plan.toRepack[0]);
        CHECK(RepackJob::KeepsRestorableOriginals(mo2, RepackJob::Mode::kMo2Mod));
        CHECK(!RepackJob::KeepsRestorableOriginals(mo2, RepackJob::Mode::kMo2InPlace));
        RepackJob::WriteRestoreInstructions(mo2, RepackJob::Mode::kMo2Mod, "restore");
        CHECK(text(RepackJob::RestoreScriptFor(g.data)).find("--mo2-mod \"" + mo2.outputDir.string() + "\"") !=
              std::string::npos);
        RepackJob::SetRestoreTool({});
    }

    // ── The run log: the plugin copies the last tool run into its own log ─
    {
        Game g("runlog");
        CHECK(RepackJob::RunLogFor(g.data) == RepackJob::ToolDirFor(g.data) / "repack.log");
        CHECK(RepackJob::RunLogFor(g.data, g.root / "mod") == RepackJob::ToolDirFor(g.data) / "repack.log");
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

    // ── MO2's mods folder, read from what the game sees ──────────────────
    // A mod's file in the virtual Data folder opens <mods>\<mod>\<file>; MO2's
    // settings (instances, portable.txt) are not needed to find the mods folder.
    {
        Game g("mo2-modsdir");
        const auto mods = g.root / "My Mods";
        const auto vfs = g.root / "VirtualData";
        fs::create_directories(mods / "Some Mod");
        WriteFile(mods / "Some Mod" / "meta.ini", Bytes(8, 'x'));
        WriteFile(mods / "Some Mod" / "Some Mod.esp", Bytes(16, 1));
        fs::create_directories(g.root / "overwrite");
        WriteFile(g.root / "overwrite" / "Generated.esp", Bytes(16, 2));
        fs::create_directories(vfs);
        Relink(g.data / "Mod - Main.bsa", vfs / "Mod - Main.bsa");  // the game's own file
        Relink(g.root / "overwrite" / "Generated.esp", vfs / "Generated.esp");  // overwrite: no meta.ini
        CHECK(Mo2Env::ModsDirSeenFrom(vfs, RealProbe).empty());
        g_realOf[LowerPath(vfs / "Generated.esp")] = g.root / "overwrite" / "Generated.esp";
        CHECK(Mo2Env::ModsDirSeenFrom(vfs, RealProbe).empty());
        Relink(mods / "Some Mod" / "Some Mod.esp", vfs / "Some Mod.esp");
        g_realOf[LowerPath(vfs / "Some Mod.esp")] = mods / "Some Mod" / "Some Mod.esp";
        CHECK(Mo2Env::ModsDirSeenFrom(vfs, RealProbe) == mods);

        // Current USVFS reports a mod's file by its Data path; its file ID finds it in the mods folder.
        Mo2Env::UseModsDir(mods);
        CHECK(Mo2Env::RealPath(vfs / "Some Mod.esp") == mods / "Some Mod" / "Some Mod.esp");
        Mo2Env::UseModsDir({});

        // A portable instance's relative paths ("..\" is the folder above Mod Organizer's) come from its folder.
        const auto mo2 = g.root / "[STB] Mod Organizer";
        fs::create_directories(mo2 / "mods");
        const std::string ini = "[General]\r\ngamePath=@ByteArray(..\\\\)\r\n[Settings]\r\nlanguage=en\r\n";
        WriteFile(mo2 / "ModOrganizer.ini", Bytes(ini.begin(), ini.end()));
        const auto instance = Mo2Env::ReadInstance(mo2);
        CHECK(instance && fs::equivalent(instance->gameDir, g.root) && instance->modsDir == mo2 / "mods");
        CHECK(instance && instance->overwriteDir == mo2 / "overwrite");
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

    // ── Inside the mods: why (PGLite, PGPatcher, the setting) ─────────────
    {
        Game g("inside-reason");
        CHECK(RepackJob::InsideModsReason(g.data, false).empty());
        CHECK(RepackJob::InsideModsReason(g.data, true) == L"bRepackInsideMods=1 is set");
        fs::create_directories(g.data / "SKSE" / "Plugins");
        WriteFile(g.data / "SKSE" / "Plugins" / "PGLite.dll", Bytes(16, 1));
        CHECK(RepackJob::InsideModsReason(g.data, false) == L"PGLite is installed");
        fs::remove(g.data / "SKSE" / "Plugins" / "PGLite.dll");
        WriteFile(g.data / "PGPatcher.esp", Bytes(16, 1));
        CHECK(RepackJob::InsideModsReason(g.data, false) == L"PGPatcher's output is installed");
    }

    // ── MO2 inside the mods: a mod's archive is repacked in its own folder ─
    // PGLite and PGPatcher tell files apart by the mod they come from; a copy in
    // our mod would make every archive look like ours. The base game's archive
    // (in the game's own Data folder) still goes into our mod.
    RepackJob::SetRealPathProbe(RealProbe);
    {
        Game g("mo2-inside");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);  // the game's own archive: its real path is the Data path
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;

        auto plan = RepackJob::BuildPlan(vfs, modDir, nullptr, true);
        CHECK(plan.toRepack.size() == 1 && plan.toRepack[0].path.filename() == main);
        CHECK(plan.toRepackInside.size() == 1 && plan.toMoveInside.empty() && plan.Count() == 2);
        CHECK(!plan.toRepackInside.empty() && plan.toRepackInside[0].realSource == modA / tex);
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(modDir / main) == Bsa::Codec::kParallel);              // our mod: the base game's archive
        CHECK(!fs::exists(modDir / tex));
        CHECK(CodecOf(modA / tex) == Bsa::Codec::kParallel);                 // inside its own mod
        CHECK(Contents(modA / tex) == Contents(g.root / "Originals" / tex));
        CHECK(ReadFile(modA / (tex.wstring() + L".mohidden")) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(modA / (tex.wstring() + L".lz4-part")) && !fs::exists(modA / (tex.wstring() + L".lz4-new")));
        CHECK(RepackJob::HasInsideRepacks(vfs));

        // MO2 shows the repacked file at its path, and our mod's copy of the base game's archive.
        Relink(modA / tex, vfs / tex);
        Relink(modDir / main, vfs / main);
        plan = RepackJob::BuildPlan(vfs, modDir, nullptr, true);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);

        // Undo: the hidden original takes its place again.
        r = RepackJob::Restore(vfs, {}, nullptr, true);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(modA / (tex.wstring() + L".mohidden")) && !RepackJob::HasInsideRepacks(vfs));
        CHECK(fs::exists(modDir / main));  // our own mod is undone in MO2
    }

    // ── MO2: inside the mods switched on later moves our copies into their mods ──
    {
        Game g("mo2-switch");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        auto plan = RepackJob::BuildPlan(vfs, modDir);  // not inside yet: both into our mod
        CHECK(plan.toRepack.size() == 2 && plan.InsideCount() == 0);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 2);
        Relink(modDir / main, vfs / main);  // our mod enabled and last
        Relink(modDir / tex, vfs / tex);

        plan = RepackJob::BuildPlan(vfs, modDir, nullptr, true);  // PGLite installed since
        CHECK(plan.toMoveInside.size() == 1 && plan.toRepack.empty() && plan.toRepackInside.empty());
        CHECK(!plan.toMoveInside.empty() && plan.toMoveInside[0].realSource == modA / tex);
        // "Don't offer these again" holds for a move too; deleting the list brings it back.
        RepackJob::RememberDeclined(plan);
        CHECK(RepackJob::BuildPlan(vfs, modDir, nullptr, true).Count() == 0);
        fs::remove(RepackJob::NotRepackedListFor(vfs));
        plan = RepackJob::BuildPlan(vfs, modDir, nullptr, true);
        CHECK(plan.toMoveInside.size() == 1 && fs::exists(modDir / tex));
        const auto ours = ReadFile(modDir / tex);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(!fs::exists(modDir / tex) && ReadFile(modA / tex) == ours);  // moved, not converted again
        CHECK(ReadFile(modA / (tex.wstring() + L".mohidden")) == ReadFile(g.root / "Originals" / tex));
        CHECK(fs::exists(modDir / main));  // the base game's archive stays in our mod
        Relink(modA / tex, vfs / tex);
        plan = RepackJob::BuildPlan(vfs, modDir, nullptr, true);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);
    }

    // ── MO2 inside: an interrupted swap is finished on the next start ─────
    {
        Game g("mo2-inside-recover");
        const auto modA = g.root / "mods" / "ModA";
        const auto tex = fs::path("Mod - Textures.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        // Stopped after hiding the original, before the new copy took its place.
        fs::rename(modA / tex, modA / (tex.wstring() + L".mohidden"));
        WriteFile(modA / (tex.wstring() + L".lz4-new"), ReadFile(g.root / "Originals" / tex));
        const auto toolDir = RepackJob::ToolDirFor(g.data);
        fs::create_directories(toolDir);
        const auto intent = "inside\t" + (modA / tex).string() + "\t" + (modA / (tex.string() + ".mohidden")).string();
        WriteFile(toolDir / "in-progress", Bytes(intent.begin(), intent.end()));
        const auto notes = RepackJob::Recover(g.data);
        CHECK(fs::exists(modA / tex) && !fs::exists(modA / (tex.wstring() + L".lz4-new")));
        CHECK(!notes.empty() && notes[0].find("finished repacking") != std::string::npos);
        CHECK(!fs::exists(toolDir / "in-progress"));
    }
    // ── Only the game's own archives (bRepackModArchives=0) ───────────────
    // The archives of the player's mods stay as they are; a refresh of a copy we
    // made earlier is still offered, or the old copy would override the update.
    {
        Game g("mo2-game-only");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);  // the game's own
        Relink(modA / tex, vfs / tex);      // a mod's
        g_realOf[LowerPath(vfs / tex)] = modA / tex;

        auto plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 2 && plan.ModArchiveCount() == 1);
        const auto gameOnly = plan.WithoutModArchives();
        CHECK(gameOnly.toRepack.size() == 1 && gameOnly.toRepack[0].path.filename() == main);
        CHECK(gameOnly.modsLeftOut.size() == 1 && gameOnly.ModArchiveCount() == 0);
        CHECK(gameOnly.estimatedBytes < plan.estimatedBytes && gameOnly.FinalGrowth(RepackJob::Mode::kMo2Mod) > 0);
        plan = RepackJob::BuildPlan(vfs, modDir, nullptr, false, false);  // the setting: the same plan
        CHECK(plan.toRepack.size() == 1 && plan.modsLeftOut.size() == 1 && plan.toRepack[0].path.filename() == main);

        // Repacked earlier with the mods' archives; the mod is updated since: the refresh is offered anyway.
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 2);
        Relink(modDir / main, vfs / main);
        Relink(modDir / tex, vfs / tex);
        Make(modA / tex, TextureFiles(77), true);
        plan = RepackJob::BuildPlan(vfs, modDir, nullptr, false, false);
        CHECK(plan.toRepack.size() == 1 && plan.modsLeftOut.empty() && !plan.toRepack[0].fromMod);
    }

    // ── MO2, no originals kept: every archive replaced where it is ───────
    // The game's own archive is made in <root>\Faster Archives\work and renamed
    // onto its Data path (MO2's virtual file system takes that to the real file;
    // simulated: the virtual path itself is replaced). A mod's is replaced in its
    // own folder, with no hidden original.
    {
        Game g("mo2-in-place");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);  // the game's own
        Relink(modA / tex, vfs / tex);      // a mod's
        g_realOf[LowerPath(vfs / tex)] = modA / tex;

        auto plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 2 && plan.SizesOf(true).count == 1 && plan.SizesOf(false).count == 1);
        CHECK(plan.FinalGrowth(RepackJob::Mode::kMo2InPlace) < plan.FinalGrowth(RepackJob::Mode::kMo2GameInPlace));
        CHECK(plan.FinalGrowth(RepackJob::Mode::kMo2GameInPlace) < plan.FinalGrowth(RepackJob::Mode::kMo2Mod));
        CHECK(!plan.CopiesIntoOurMod(RepackJob::Mode::kMo2InPlace) && plan.CopiesIntoOurMod(RepackJob::Mode::kMo2GameInPlace));
        CHECK(!plan.WithoutModArchives().CopiesIntoOurMod(RepackJob::Mode::kMo2GameInPlace));
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2InPlace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto& [file, name] : { std::pair{ vfs / main, main }, std::pair{ modA / tex, tex } }) {
            CHECK(CodecOf(file) == Bsa::Codec::kParallel);
            CHECK(Contents(file) == Contents(g.root / "Originals" / name));
        }
        bool leftovers = false;
        for (const auto& dir : { modA, vfs })
            for (const auto& e : fs::directory_iterator(dir))
                leftovers |= e.path().extension() != ".bsa";
        CHECK(!leftovers);  // no hidden original, no part files
        CHECK(!fs::exists(modDir / main) && !fs::exists(modDir / tex) && !fs::exists(modDir / "meta.ini"));
        CHECK(!fs::exists(plan.toolDir / "work"));
        CHECK(fs::exists(plan.toolDir / "repacked.txt") && !RepackJob::HasInsideRepacks(vfs));
        Relink(modA / tex, vfs / tex);  // MO2 shows the replaced file
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);
    }

    // ── MO2, the game's own originals replaced, the mods' kept as copies ──
    {
        Game g("mo2-game-in-place");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;

        auto plan = RepackJob::BuildPlan(vfs, modDir);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2GameInPlace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(vfs / main) == Bsa::Codec::kParallel && !fs::exists(modDir / main));  // replaced
        CHECK(Contents(vfs / main) == Contents(g.root / "Originals" / main));
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));                 // kept
        CHECK(CodecOf(modDir / tex) == Bsa::Codec::kParallel && fs::exists(modDir / "meta.ini"));
        Relink(modDir / tex, vfs / tex);  // our mod enabled and last
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);
    }

    // ── MO2, no originals kept, with PGLite: the mod's archive has no hidden original ──
    {
        Game g("mo2-in-place-inside");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;

        auto plan = RepackJob::BuildPlan(vfs, modDir, nullptr, true);
        CHECK(plan.toRepack.size() == 1 && plan.toRepackInside.size() == 1);
        CHECK(plan.NeededBytes(RepackJob::Mode::kMo2InPlace) < plan.NeededBytes(RepackJob::Mode::kMo2Mod));
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2InPlace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(modA / tex) == Bsa::Codec::kParallel && CodecOf(vfs / main) == Bsa::Codec::kParallel);
        CHECK(!fs::exists(modA / (tex.wstring() + L".mohidden")) && !RepackJob::HasInsideRepacks(vfs));
        CHECK(!fs::exists(modDir / main) && !fs::exists(modDir / "meta.ini"));
    }

    // ── MO2: a mod updated after it was copied into our mod, refreshed with ──
    // ── an in-place way: the game must end up with the update, settled ─────
    for (const auto mode : { RepackJob::Mode::kMo2InPlace, RepackJob::Mode::kMo2GameInPlace }) {
        Game g("mo2-refresh-inplace-" + std::to_string(int(mode)));
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa");
        fs::create_directories(modA);
        fs::create_directories(vfs);
        fs::remove(g.data / "Mod - Main.bsa");
        fs::rename(g.data / tex, modA / tex);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(vfs, modDir), RepackJob::Mode::kMo2Mod, 2).done == 1);
        const unsigned seed = 101 + int(mode);
        {
            g_realOf.erase(LowerPath(vfs / tex));
            Relink(modDir / tex, vfs / tex);  // our mod last: the game reads our copy
            Make(modA / tex, TextureFiles(seed), true);  // the mod is updated
            const auto updated = Contents(modA / tex);
            const auto plan = RepackJob::BuildPlan(vfs, modDir);
            CHECK(plan.toRepack.size() == 1 && plan.Count() == 1);
            const auto r = RepackJob::Apply(plan, mode, 2);
            CHECK(r.done == 1 && r.failed == 0);
            // What MO2 shows next: our copy if it is still there, else the mod's own file.
            const bool copyKept = fs::exists(modDir / tex);
            Relink(copyKept ? modDir / tex : modA / tex, vfs / tex);
            if (!copyKept) g_realOf[LowerPath(vfs / tex)] = modA / tex;
            CHECK(CodecOf(vfs / tex) == Bsa::Codec::kParallel && Contents(vfs / tex) == updated);  // the update, repacked
            const auto next = RepackJob::BuildPlan(vfs, modDir);
            CHECK(next.Count() == 0 && next.awaitingEnable.empty());  // settled, not offered on every start
        }
    }
    RepackJob::SetRealPathProbe(nullptr);


    // ── Vortex, no originals kept: Data and the staging folder replaced ──
    {
        Game g("vortex-in-place");
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        Relink(staged, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                 "\"Mod - Textures.bsa\", \"source\": \"ModA-1-0\", \"time\": 1}]}";
        WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));

        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.size() == 1);
        CHECK(!plan.toVortexMod.empty() && plan.toVortexMod[0].realSource == staged);
        CHECK(plan.FinalGrowth(RepackJob::Mode::kVortexInPlace) < plan.FinalGrowth(RepackJob::Mode::kReplace));
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kVortexInPlace, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / main) == Bsa::Codec::kParallel);
        CHECK(Contents(g.data / main) == Contents(g.root / "Originals" / main));
        CHECK(CodecOf(staged) == Bsa::Codec::kParallel && Contents(staged) == Contents(g.root / "Originals" / name));
        CHECK(fs::equivalent(g.data / name, staged) && RepackJob::LinkCount(staged) == 2);  // Vortex keeps its link
        CHECK(!fs::exists(plan.backupDir) && !fs::exists(plan.vortexModDir / name));          // nothing kept, no copy
        CHECK(!RepackJob::HasInsideRepacks(g.data));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);

        // Space: Vortex's staging folder on another drive needs no room for copies.
        RepackJob::Plan p;
        p.toVortexMod.emplace_back();
        p.vortexEstimatedBytes = 22ull << 30;
        p.freeBytes = 10ull << 30;
        p.vortexOtherDrive = true;
        p.vortexFreeBytes = 0;
        CHECK(!p.Fits(RepackJob::Mode::kBackup) && p.Fits(RepackJob::Mode::kVortexInPlace));
        // Real in-place growth on the other drive still requires growth + reserve on vortexFreeBytes.
        p.toVortexMod[0].info.fileSize = 2ull << 30;
        p.toVortexMod[0].info.packedBytes = 2ull << 30;
        CHECK(!p.Fits(RepackJob::Mode::kVortexInPlace));
        p.vortexFreeBytes = 3ull << 30;
        CHECK(!p.Fits(RepackJob::Mode::kBackup) && p.Fits(RepackJob::Mode::kVortexInPlace));
    }

    // ── Vortex inside the mods: the staging file is written in place ──────
    {
        Game g("vortex-inside");
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.bsa");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            Relink(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                     "\"Mod - Textures.bsa\", \"source\": \"" + a_source + "\", \"time\": 1}]}";
            WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        };
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        deploy(staged, "ModA-1-0");

        auto plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.empty() && plan.toRepackInside.size() == 1);
        CHECK(!plan.toRepackInside.empty() && plan.toRepackInside[0].realSource == staged);
        auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(staged) == Bsa::Codec::kParallel && Contents(staged) == Contents(g.root / "Originals" / name));
        CHECK(fs::equivalent(g.data / name, staged) && RepackJob::LinkCount(staged) == 2);  // Vortex keeps its link
        const auto backup = plan.backupDir / "Vortex" / "ModA-1-0" / name;
        CHECK(ReadFile(backup) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.vortexModDir / name));  // no copy in our Vortex mod
        plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);

        // Undo: the original's bytes go back into the deployed file.
        r = RepackJob::Restore(g.data);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(ReadFile(staged) == ReadFile(g.root / "Originals" / name) && fs::equivalent(g.data / name, staged));
        CHECK(!fs::exists(backup) && !RepackJob::HasInsideRepacks(g.data));
    }

    // ── Vortex: inside the mods switched on later moves our copy into the mod ──
    {
        Game g("vortex-switch");
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.bsa");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            Relink(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                     "\"Mod - Textures.bsa\", \"source\": \"" + a_source + "\", \"time\": 1}]}";
            WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        };
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        deploy(staged, "ModA-1-0");
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 2);
        deploy(modDir / name, "Faster Archives - Repacked");  // ours wins the conflict

        plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.toMoveInside.size() == 1 && plan.toVortexMod.empty() && plan.toRepackInside.empty());
        const auto ours = ReadFile(modDir / name);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(ReadFile(staged) == ours && !fs::exists(modDir / name));
        CHECK(ReadFile(plan.backupDir / "Vortex" / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        CHECK(RepackJob::BuildPlan(g.data, {}, nullptr, true).Count() == 0);  // Data still links our old copy's bytes
        deploy(staged, "ModA-1-0");                                            // Vortex's next deploy
        plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 2);
    }

    // ── Vortex: a mod updated after it was copied into our Vortex mod, ──
    // ── refreshed with "keep nothing": the copy the game reads is renewed ─
    {
        Game g("vortex-refresh-inplace");
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.bsa");
        const auto deploy = [&](const fs::path& a_from, const char* a_source) {
            Relink(a_from, g.data / name);
            std::string path = staging.string(), escaped;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                     "\"Mod - Textures.bsa\", \"source\": \"" + a_source + "\", \"time\": 1}]}";
            WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        };
        fs::remove(g.data / "Mod - Main.bsa");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        deploy(staged, "ModA-1-0");
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(g.data), RepackJob::Mode::kBackup, 2).done == 1);
        deploy(modDir / name, "Faster Archives - Repacked");  // ours wins the conflict
        fs::remove(staged);
        Make(staged, TextureFiles(103), true);  // the mod is updated in its staging folder
        const auto updated = Contents(staged);
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.toVortexMod.size() == 1 && plan.Count() == 1 && plan.toVortexMod[0].refresh);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kVortexInPlace, 2);
        CHECK(r.done == 1 && r.failed == 0 && r.updatedInPlace == 1 && r.vortexDone == 0);  // written into the deployed copy
        CHECK(Contents(g.data / name) == updated && fs::equivalent(g.data / name, modDir / name));  // seen without a deploy
        CHECK(CodecOf(staged) != Bsa::Codec::kParallel);  // the mod's own file stays as it is
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty() && plan.alreadyRepacked == 1);

        // Repacked inside the mod since (PGLite): Data keeps our removed copy's bytes until Vortex deploys: told.
        Make(staged, TextureFiles(104), true);  // updated again
        plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.toRepackInside.size() == 1 && plan.toRepackInside[0].refresh);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 1);
        CHECK(!fs::exists(modDir / name));  // our copy gave way to the mod's own, repacked inside it
        plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.size() == 1);  // the deploy reminder
        deploy(staged, "ModA-1-0");                                   // Vortex's next deploy
        plan = RepackJob::BuildPlan(g.data, {}, nullptr, true);
        CHECK(plan.Count() == 0 && plan.awaitingVortex.empty());
    }

    // ── MO2: an archive in Overwrite, which outranks every mod, then moved ─
    // ── into a new mod with Create Mod: told apart, and still watched ──────
    {
        Game g("mo2-overwrite");
        const auto mods = g.root / "mods";
        const auto modDir = mods / "Faster Archives - Repacked";
        const auto overwrite = g.root / "overwrite";
        const auto vfs = g.root / "VirtualData";  // what the game opens, by file ID (hard links)
        const auto name = fs::path("Mod - Main.bsa");
        const auto created = mods / "From Overwrite" / name;
        for (const auto& d : { overwrite, vfs, created.parent_path(), modDir }) fs::create_directories(d);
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
        CHECK(plan.inOverwrite.size() == 1 && plan.inOverwrite[0] == "Mod - Main.bsa");

        // Create Mod puts the new mod below ours: waiting for our mod to go last, not offered again.
        fs::rename(overwrite / name, created);
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.inOverwrite.empty() && plan.awaitingEnable.size() == 1);

        // Our mod dragged below it: the game reads our copy, and the moved original is found by its fingerprint.
        Relink(modDir / name, vfs / name);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.inOverwrite.empty() && plan.awaitingEnable.empty() && plan.alreadyRepacked == 1);

        // That mod is updated: noticed although the recorded path is gone, the copy is renewed from the new file.
        Make(created, MainFiles(91));
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, created));
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kMo2Mod, 2).done == 1);
        CHECK(Contents(modDir / name) == Contents(created));
        Relink(modDir / name, vfs / name);
        CHECK(RepackJob::BuildPlan(vfs, modDir).Count() == 0);

        // Its folder renamed: the same file, no offer. Updated after that: noticed.
        const auto renamed = mods / "Renamed" / name;
        fs::rename(created.parent_path(), renamed.parent_path());
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 1);
        Make(renamed, MainFiles(92));
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, renamed));

        // The mod deleted: nothing offered, and the copy that would stay behind goes.
        fs::remove(renamed);
        Mo2Env::UseModsDir(mods, overwrite);
        plan = RepackJob::BuildPlan(vfs, modDir);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 0 && plan.orphanedCopies.size() == 1);
        const std::vector<std::wstring> listed{ L"mod - main.bsa" };  // in the game's INI: the game may need it to start
        CHECK(RepackJob::BuildPlan(vfs, modDir, nullptr, false, true, &listed).orphanedCopies.empty());
        Mo2Env::UseModsDir({});  // no mods folder known: nothing can be concluded
        CHECK(RepackJob::BuildPlan(vfs, modDir).orphanedCopies.empty());
        Mo2Env::UseModsDir(mods, overwrite);
        const auto notes = RepackJob::RemoveLeftoverCopies(plan);
        CHECK(notes.size() == 1 && notes[0].find("removed") != std::string::npos);
        const auto sources = ReadFile(modDir / "Faster Archives - sources.txt");
        CHECK(!fs::exists(modDir / name) &&
              std::string(sources.begin(), sources.end()).find("Mod - Main") == std::string::npos);
        CHECK(!fs::exists(vfs / name));  // removed where the game sees it too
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
        const auto name = fs::path("Mod - Main.bsa");
        const auto hi = mods / "Hi" / name;
        const auto lo = mods / "Lo" / name;
        const auto modList = g.root / "modlist.txt";
        for (const auto& d : { overwrite, vfs, hi.parent_path(), lo.parent_path(), modDir }) fs::create_directories(d);
        fs::rename(g.data / name, hi);
        Make(lo, MainFiles(94));
        const std::vector<std::wstring> loaded{ L"mod - main.bsa" };
        const auto useList = [&](const char* a_lines) {
            const std::string text = std::string("# This file was automatically generated by Mod Organizer.\r\n") + a_lines;
            WriteFile(modList, Bytes(text.begin(), text.end()));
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
        Relink(modDir / name, vfs / name);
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
        Make(mid, MainFiles(95));
        useList("+Faster Archives - Repacked\r\n-Hi\r\n+Mid\r\n+Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].path, mid));
        fs::remove_all(mid.parent_path());

        // Only disabled mods hold it: the copy goes if the game loads it, and stays if it does not.
        useList("+Faster Archives - Repacked\r\n-Hi\r\n-Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.size() == 1 && plan.orphanedCopies.empty());
        const std::vector<std::wstring> none;
        const auto unloaded = RepackJob::BuildPlan(vfs, modDir, &none);
        CHECK(unloaded.disabledCopies.empty() && unloaded.notLoaded == 1);
        const std::vector<std::wstring> listed{ L"mod - main.bsa" };  // in the game's INI: the game may need it to start
        CHECK(RepackJob::BuildPlan(vfs, modDir, &loaded, false, true, &listed).disabledCopies.empty());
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
        Relink(hi, vfs / name);
        useList("+Faster Archives - Repacked\r\n+Hi\r\n-Lo\r\n");
        plan = RepackJob::BuildPlan(vfs, modDir, &loaded);
        CHECK(plan.toRepack.size() == 1 && fs::equivalent(plan.toRepack[0].realSource, hi) && plan.disabledCopies.empty());
        Mo2Env::UseModsDir({});
        CHECK(!Mo2Env::KnowsMods());
    }

    // ── MO2 inside the mods: a restore finds an archive whose mod folder ──
    // ── was renamed since, with its hidden original ─────────────────────
    {
        Game g("mo2-inside-moved");
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa");
        fs::create_directories(modA);
        fs::create_directories(vfs);
        fs::remove(g.data / "Mod - Main.bsa");
        fs::rename(g.data / tex, modA / tex);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        RepackJob::SetRealPathProbe(RealProbe);
        CHECK(RepackJob::Apply(RepackJob::BuildPlan(vfs, modDir, nullptr, true), RepackJob::Mode::kMo2Mod, 2).done == 1);
        RepackJob::SetRealPathProbe(nullptr);
        const auto renamed = g.root / "mods" / "Renamed";
        fs::rename(modA, renamed);
        const auto r = RepackJob::Restore(vfs, {}, nullptr, true);
        CHECK(r.done == 1 && r.failed == 0);
        CHECK(ReadFile(renamed / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(renamed / (tex.wstring() + L".mohidden")) && !RepackJob::HasInsideRepacks(vfs));
    }

    // ── Vortex: a copy must not outlive its mod, or keep a mod that is off ─
    {
        Game g("vortex-leftovers");
        const auto staging = g.root / "Vortex Mods";
        const auto modDir = staging / "Faster Archives - Repacked";
        const auto name = fs::path("Mod - Textures.bsa");
        const auto hi = staging / "Hi" / name;
        const auto lo = staging / "Lo" / name;
        const std::vector<std::wstring> loaded{ L"mod - textures.bsa" };
        const std::vector<std::wstring> listed{ L"mod - textures.bsa" };
        // Vortex's manifest: file, mod, file, mod... Only winners are listed.
        const auto manifest = [&](const std::vector<std::pair<std::string, std::string>>& a_files) {
            std::string path = staging.string(), escaped, files;
            for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
            for (const auto& [rel, source] : a_files)
                files += (files.empty() ? "" : ", ") + ("{\"relPath\": \"" + rel + "\", \"source\": \"" + source + "\", \"time\": 1}");
            const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                     "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [" + files + "]}";
            WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        };
        fs::remove(g.data / "Mod - Main.bsa");  // only the mod's archive here
        fs::create_directories(hi.parent_path());
        fs::copy_file(g.data / name, hi);
        WriteFile(hi.parent_path() / "hi.esp", Bytes(16, 1));

        // Repacked from Hi, then our mod deployed over it. Hi's plugin is deployed: Hi is on.
        Relink(hi, g.data / name);
        manifest({ { "Mod - Textures.bsa", "Hi" }, { "hi.esp", "Hi" } });
        auto plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.toVortexMod.size() == 1);
        CHECK(RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 1);
        Relink(modDir / name, g.data / name);
        manifest({ { "Mod - Textures.bsa", "Faster Archives - Repacked" }, { "hi.esp", "Hi" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.alreadyRepacked == 1 && plan.disabledCopies.empty() && plan.orphanedCopies.empty());
        CHECK(RepackJob::ReadVortexDeployment(g.data).deployedMods.count(L"hi") == 1);  // any case

        // Hi off: its plugin is deployed by nobody. The game loads the archive and nothing else holds it.
        manifest({ { "Mod - Textures.bsa", "Faster Archives - Repacked" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.size() == 1 && plan.alreadyRepacked == 0);
        CHECK(RepackJob::BuildPlan(g.data, {}, &loaded, false, true, &listed).disabledCopies.empty());  // the game may need it
        CHECK(RepackJob::BuildPlan(g.data).disabledCopies.empty());                                    // the load order not known
        const std::vector<std::wstring> none;
        CHECK(RepackJob::BuildPlan(g.data, {}, &none).disabledCopies.empty());                         // the game does not load it

        // Hi off, a deployed mod holds another version: renewed from that one.
        fs::create_directories(lo.parent_path());
        Make(lo, TextureFiles(96), true);
        WriteFile(lo.parent_path() / "lo.esp", Bytes(16, 2));
        manifest({ { "Mod - Textures.bsa", "Faster Archives - Repacked" }, { "lo.esp", "Lo" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.toVortexMod.size() == 1 && fs::equivalent(plan.toVortexMod[0].path, lo) && plan.disabledCopies.empty());
        // That mod is off as well, its own plugin deployed by nobody: nothing else holds it.
        manifest({ { "Mod - Textures.bsa", "Faster Archives - Repacked" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.size() == 1);
        // That mod holds only this archive: whether it is on cannot be told. Left as it is.
        fs::remove(lo.parent_path() / "lo.esp");
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.empty() && plan.alreadyRepacked == 1);
        fs::remove_all(lo.parent_path());

        // Hi holds only this archive plus non-game docs/metadata (e.g. disabled after Vortex flagged it "Redundant"):
        // counts as on so our repacked copy is not deleted out from under the game.
        fs::remove(hi.parent_path() / "hi.esp");
        WriteFile(hi.parent_path() / "readme.txt", Bytes(16, 1));
        WriteFile(hi.parent_path() / "meta.ini", Bytes(16, 1));
        fs::create_directories(hi.parent_path() / "docs");
        WriteFile(hi.parent_path() / "docs" / "notes.md", Bytes(16, 1));
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.Count() == 0 && plan.disabledCopies.empty() && plan.alreadyRepacked == 1);
        fs::remove(hi.parent_path() / "readme.txt");
        fs::remove(hi.parent_path() / "meta.ini");
        fs::remove_all(hi.parent_path() / "docs");

        // Hi off again: removed from Data and from the staging folder, and its record.
        WriteFile(hi.parent_path() / "hi.esp", Bytes(16, 1));
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(RepackJob::RemoveLeftoverCopies(plan).size() == 1);
        CHECK(!fs::exists(g.data / name) && !fs::exists(modDir / name) && fs::exists(hi));
        const auto records = ReadFile(plan.toolDir / "vortex-sources.txt");
        CHECK(std::string(records.begin(), records.end()).find("Mod - Textures") == std::string::npos);

        // Made again, then the mod deleted: no mod folder holds it any more.
        Relink(hi, g.data / name);
        manifest({ { "Mod - Textures.bsa", "Hi" }, { "hi.esp", "Hi" } });
        plan = RepackJob::BuildPlan(g.data, {}, &loaded);
        CHECK(plan.toVortexMod.size() == 1 && RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2).done == 1);
        Relink(modDir / name, g.data / name);
        manifest({ { "Mod - Textures.bsa", "Faster Archives - Repacked" } });
        fs::remove_all(hi.parent_path());
        plan = RepackJob::BuildPlan(g.data);  // found without the load order: the plugin went with the mod
        CHECK(plan.Count() == 0 && plan.orphanedCopies.size() == 1 && plan.alreadyRepacked == 0);
        CHECK(RepackJob::BuildPlan(g.data, {}, nullptr, false, true, &listed).orphanedCopies.empty());
        CHECK(RepackJob::RemoveLeftoverCopies(plan).size() == 1);
        CHECK(!fs::exists(g.data / name) && !fs::exists(modDir / name));
        plan = RepackJob::BuildPlan(g.data);
        CHECK(plan.orphanedCopies.empty() && plan.disabledCopies.empty());
    }

    // ── A backup folder the player chose, on the same drive: renamed there, put back on restore ──
    RepackJob::SetVolumeProbe(TwoDrives);
    {
        Game g("backup-folder");
        g_otherDrive.clear();
        auto plan = RepackJob::BuildPlan(g.data);
        CHECK(!plan.CustomBackup() && plan.FolderNeeds(RepackJob::Mode::kBackup).empty());
        plan.backupDir = g.root / "My Backups";
        CHECK(plan.CustomBackup() && plan.UsesBackupFolder(RepackJob::Mode::kBackup));
        CHECK(RepackJob::BackupFolderProblem(plan, plan.backupDir).empty());
        CHECK(!RepackJob::BackupFolderProblem(plan, g.data / "Backups").empty());  // the game would load them
        CHECK(!RepackJob::BackupFolderProblem(plan, plan.toolDir / "work").empty());
        CHECK(plan.Fits(RepackJob::Mode::kBackup) && !plan.BackupElsewhere(RepackJob::Mode::kBackup));
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kBackup, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" }) {
            CHECK(CodecOf(g.data / name) == Bsa::Codec::kParallel);
            CHECK(Contents(g.data / name) == Contents(g.root / "Originals" / name));
            CHECK(ReadFile(plan.backupDir / name) == ReadFile(g.root / "Originals" / name));
        }
        CHECK(!fs::exists(RepackJob::BackupDirFor(g.data)) && RepackJob::HasInsideRepacks(g.data));
        CHECK(RepackJob::BuildPlan(g.data).toRepack.empty());
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 2 && back.failed == 0);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa", "Plain.bsa", "Small.bsa" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.backupDir) && !RepackJob::HasInsideRepacks(g.data));
    }

    // ── A backup folder on another drive: copied there completely, copied back on restore ──
    {
        Game g("backup-other-drive");
        g_otherDrive = g.root / "X";
        auto plan = RepackJob::BuildPlan(g.data);
        plan.backupDir = g_otherDrive / "Backups" / "Skyrim Backup";  // the player's own Backups folder holds only it
        const auto mode = RepackJob::Mode::kBackup;
        CHECK(plan.BackupElsewhere(mode) && plan.BackupBytes(mode) == plan.sourceBytes);
        const auto needs = plan.FolderNeeds(mode);
        CHECK(needs.size() == 2 && needs.count(L"x:\\") && needs.at(L"x:\\") >= plan.sourceBytes + RepackJob::kReserveBytes);
        CHECK(plan.FinalGrowth(mode) - static_cast<std::int64_t>(plan.BackupBytes(mode)) < static_cast<std::int64_t>(plan.sourceBytes));
        RepackJob::SetFreeSpaceProbe(LittleOnX);  // drive X too full for the originals
        CHECK(!plan.Fits(mode) && plan.FolderShortages(mode).size() == 1 && plan.FolderShortages(mode).count(L"x:\\"));
        CHECK(plan.Fits(RepackJob::Mode::kReplace));
        RepackJob::SetFreeSpaceProbe(PlentyOfRoom);
        CHECK(plan.Fits(mode));
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" }) {
            CHECK(CodecOf(g.data / name) == Bsa::Codec::kParallel);
            CHECK(ReadFile(plan.backupDir / name) == ReadFile(g.root / "Originals" / name));
            CHECK(!fs::exists(plan.backupDir / (std::string(name) + ".lz4-part")));
        }
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 2 && back.failed == 0);
        for (const auto* name : { "Mod - Main.bsa", "Mod - Textures.bsa" })
            CHECK(ReadFile(g.data / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.backupDir) && !fs::exists(plan.toolDir / "work"));
        CHECK(fs::is_directory(g_otherDrive / "Backups"));  // never a folder above the backup folder
    }

    // ── MO2, every archive replaced in place, the originals in a backup folder on another drive ──
    RepackJob::SetRealPathProbe(RealProbe);
    {
        Game g("mo2-in-place-backup");
        g_otherDrive = g.root / "X";
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);  // the game's own
        Relink(modA / tex, vfs / tex);      // a mod's
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        auto plan = RepackJob::BuildPlan(vfs, modDir);
        plan.backupDir = g_otherDrive / "Backup";
        fs::create_directories(g_otherDrive / "Backup");
        const auto mode = RepackJob::Mode::kMo2InPlaceBackup;
        CHECK(RepackJob::IsMo2(mode) && RepackJob::KeepsRestorableOriginals(plan, mode) && plan.UsesBackupFolder(mode));
        CHECK(!RepackJob::BackupFolderProblem(plan, g.root / "mods" / "Backup").empty());  // MO2 would load them
        CHECK(plan.BackupElsewhere(mode) && plan.BackupBytes(mode) == plan.sourceBytes);
        CHECK(plan.FinalGrowth(mode) - static_cast<std::int64_t>(plan.BackupBytes(mode)) ==
              plan.FinalGrowth(RepackJob::Mode::kMo2InPlace));
        CHECK(plan.Fits(mode) && !plan.CopiesIntoOurMod(mode));
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(vfs / main) == Bsa::Codec::kParallel && CodecOf(modA / tex) == Bsa::Codec::kParallel);
        CHECK(Contents(modA / tex) == Contents(g.root / "Originals" / tex));
        CHECK(ReadFile(plan.backupDir / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(plan.backupDir / "ModA" / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(modDir / tex) && !fs::exists(plan.toolDir / "work") && RepackJob::HasInsideRepacks(vfs));
        bool leftovers = false;
        for (const auto& e : fs::directory_iterator(modA)) leftovers |= e.path().extension() != ".bsa";
        CHECK(!leftovers);  // no hidden original, no part files
        Relink(modA / tex, vfs / tex);  // MO2 shows the replaced file
        CHECK(RepackJob::BuildPlan(vfs, modDir).Count() == 0);
        const auto back = RepackJob::Restore(vfs, {}, nullptr, true);  // under MO2: the kept originals
        CHECK(back.done == 2 && back.failed == 0);
        CHECK(ReadFile(vfs / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(plan.backupDir) && !RepackJob::HasInsideRepacks(vfs));  // its ModA folder too
        CHECK(fs::is_directory(g_otherDrive));
    }
    RepackJob::SetRealPathProbe(nullptr);

    // ── Vortex, every archive replaced in place, the originals in the backup folder ──
    {
        Game g("vortex-in-place-backup");
        g_otherDrive.clear();
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        Relink(staged, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                 "\"Mod - Textures.bsa\", \"source\": \"ModA-1-0\", \"time\": 1}]}";
        WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        auto plan = RepackJob::BuildPlan(g.data);
        const auto mode = RepackJob::Mode::kVortexInPlaceBackup;
        CHECK(plan.toRepack.size() == 1 && plan.toVortexMod.size() == 1);
        CHECK(!plan.CustomBackup() && plan.UsesBackupFolder(mode) && !plan.BackupElsewhere(mode) && plan.Fits(mode));
        CHECK(!RepackJob::BackupFolderProblem(plan, staging / "Backup").empty());  // Vortex would deploy them
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / main) == Bsa::Codec::kParallel && CodecOf(staged) == Bsa::Codec::kParallel);
        CHECK(fs::equivalent(g.data / name, staged) && RepackJob::LinkCount(staged) == 2);  // Vortex keeps its link
        CHECK(ReadFile(plan.backupDir / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(plan.backupDir / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        CHECK(!fs::exists(plan.vortexModDir / name));  // no copy into our Vortex mod
        CHECK(RepackJob::BuildPlan(g.data).Count() == 0);
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 2 && back.failed == 0);
        CHECK(ReadFile(g.data / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(staged) == ReadFile(g.root / "Originals" / name) && fs::equivalent(g.data / name, staged));
        CHECK(!fs::exists(plan.backupDir));
    }
    // ── MO2: the game's own replaced, only the mods' originals in the backup folder ──
    RepackJob::SetRealPathProbe(RealProbe);
    {
        Game g("mo2-mods-backup");
        g_otherDrive.clear();
        const auto modDir = g.root / "mods" / "Faster Archives - Repacked";
        const auto modA = g.root / "mods" / "ModA";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        auto plan = RepackJob::BuildPlan(vfs, modDir);
        plan.backupDir = g.root / "Backups";
        const auto mode = RepackJob::Mode::kMo2ModsBackup;
        CHECK(RepackJob::IsMo2(mode) && RepackJob::KeepsInFolder(mode) && !RepackJob::KeepsGameOriginals(mode));
        CHECK(plan.BackupBytes(mode) == plan.SizesOf(false).source);
        CHECK(plan.BackupBytes(mode) < plan.BackupBytes(RepackJob::Mode::kMo2InPlaceBackup));
        CHECK(plan.Fits(mode) && RepackJob::KeepsRestorableOriginals(plan, mode));
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(vfs / main) == Bsa::Codec::kParallel && CodecOf(modA / tex) == Bsa::Codec::kParallel);
        CHECK(!fs::exists(plan.backupDir / main));  // the game's own: no original kept
        CHECK(ReadFile(plan.backupDir / "ModA" / tex) == ReadFile(g.root / "Originals" / tex));
        Relink(modA / tex, vfs / tex);
        const auto back = RepackJob::Restore(vfs, {}, nullptr, true);
        CHECK(back.done == 1 && back.failed == 0);
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(CodecOf(vfs / main) == Bsa::Codec::kParallel);  // stays repacked: the game reads it either way
        CHECK(!fs::exists(plan.backupDir));
    }
    RepackJob::SetRealPathProbe(nullptr);

    // ── Vortex: the game's own replaced, only the mods' originals in the backup folder ──
    {
        Game g("vortex-mods-backup");
        const auto staging = g.root / "Vortex Mods";
        const auto name = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        const auto staged = staging / "ModA-1-0" / name;
        fs::create_directories(staged.parent_path());
        fs::copy_file(g.data / name, staged);
        Relink(staged, g.data / name);
        std::string path = staging.string(), escaped;
        for (const char c : path) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        const std::string json = "{\"version\": 2, \"instance\": \"x\", \"stagingPath\": \"" + escaped +
                                 "\", \"deploymentMethod\": \"hardlink_activator\", \"files\": [{\"relPath\": "
                                 "\"Mod - Textures.bsa\", \"source\": \"ModA-1-0\", \"time\": 1}]}";
        WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        auto plan = RepackJob::BuildPlan(g.data);
        const auto mode = RepackJob::Mode::kVortexModsBackup;
        CHECK(!RepackJob::IsMo2(mode) && plan.UsesBackupFolder(mode) && plan.Fits(mode));
        CHECK(plan.BackupBytes(mode) == plan.toVortexMod[0].info.fileSize);
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(g.data / main) == Bsa::Codec::kParallel && CodecOf(staged) == Bsa::Codec::kParallel);
        CHECK(fs::equivalent(g.data / name, staged) && RepackJob::LinkCount(staged) == 2);  // Vortex keeps its link
        CHECK(!fs::exists(plan.backupDir / main));  // the game's own: no original kept
        CHECK(ReadFile(plan.backupDir / "ModA-1-0" / name) == ReadFile(g.root / "Originals" / name));
        const auto back = RepackJob::Restore(g.data);
        CHECK(back.done == 1 && back.failed == 0);
        CHECK(ReadFile(staged) == ReadFile(g.root / "Originals" / name) && fs::equivalent(g.data / name, staged));
        CHECK(CodecOf(g.data / main) == Bsa::Codec::kParallel);
        CHECK(!fs::exists(plan.backupDir));
    }

    // ── MO2: the Faster Archives folder beside the mods folder; nothing of ours stays in the game folder, where
    //    Root Builder would move it into Overwrite when the game closes and copy it back on every start ──
    RepackJob::SetRealPathProbe(RealProbe);
    {
        Game g("mo2-tool-folder");
        g_otherDrive.clear();
        const auto mo2 = g.root / "MO2";
        const auto modDir = mo2 / "mods" / "Faster Archives - Repacked";
        const auto modA = mo2 / "mods" / "ModA";
        const auto folder = mo2 / "Faster Archives";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        Settings::UseToolFolder(folder);
        CHECK(RepackJob::ToolDirFor(vfs) == folder && Settings::RememberedFor(vfs) == folder / "remembered.ini");
        CHECK(RepackJob::WorkDirFor(vfs) == g.root / "Faster Archives" / "work");  // on the game's drive, outside Data
        auto plan = RepackJob::BuildPlan(vfs, modDir);
        const auto mode = RepackJob::Mode::kMo2InPlaceBackup;
        CHECK(plan.toolDir == folder && plan.backupDir == folder / "Backup" && !plan.CustomBackup());
        CHECK(!RepackJob::BackupFolderProblem(plan, g.root / "Backups").empty());  // the game folder: Root Builder
        CHECK(RepackJob::BackupFolderProblem(plan, folder / "Backup").empty());
        CHECK(RepackJob::BackupFolderProblem(plan, TestRoot() / "elsewhere" / "Backup").empty());
        const auto r = RepackJob::Apply(plan, mode, 2);
        CHECK(r.done == 2 && r.failed == 0);
        CHECK(CodecOf(vfs / main) == Bsa::Codec::kParallel && CodecOf(modA / tex) == Bsa::Codec::kParallel);
        CHECK(ReadFile(folder / "Backup" / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(folder / "Backup" / "ModA" / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(g.root / "Faster Archives") && RepackJob::HasInsideRepacks(vfs));
        Relink(modA / tex, vfs / tex);
        const auto back = RepackJob::Restore(vfs, {}, nullptr, true);
        CHECK(back.done == 2 && back.failed == 0);
        CHECK(ReadFile(vfs / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(!fs::exists(g.root / "Faster Archives") && !fs::exists(folder / "Backup"));
        Settings::UseToolFolder({});
    }

    // ── MO2: what 1.1.1 kept in the game folder, taken into Overwrite\Root by Root Builder, comes back ──
    {
        Game g("mo2-root-builder");
        g_otherDrive.clear();
        const auto mo2 = g.root / "MO2";
        const auto modDir = mo2 / "mods" / "Faster Archives - Repacked";
        const auto modA = mo2 / "mods" / "ModA";
        const auto folder = mo2 / "Faster Archives";
        const auto old = g.root / "Faster Archives";
        const auto swept = mo2 / "overwrite" / "Root" / "Faster Archives";
        const auto vfs = g.root / "VirtualData";
        const auto tex = fs::path("Mod - Textures.bsa"), main = fs::path("Mod - Main.bsa");
        fs::create_directories(modA);
        fs::rename(g.data / tex, modA / tex);
        fs::create_directories(vfs);
        Relink(g.data / main, vfs / main);
        Relink(modA / tex, vfs / tex);
        g_realOf[LowerPath(vfs / tex)] = modA / tex;
        auto plan = RepackJob::BuildPlan(vfs, modDir);  // as 1.1.1: the Faster Archives folder in the game folder
        CHECK(plan.toolDir == old);
        const auto r = RepackJob::Apply(plan, RepackJob::Mode::kMo2InPlaceBackup, 2);
        CHECK(r.done == 2 && r.failed == 0 && fs::exists(old / "Backup" / main));
        WriteFile(old / "remembered.ini", Bytes{ '[', 'R', ']' });
        const std::string howTo = "Run:\r\n     \"" + (old / "FasterArchivesTool.exe").string() + "\" --restore \"" +
                                  vfs.string() + "\"\r\nkept in\r\n  " + (old / "Backup").string() + "\r\n";
        WriteFile(old / "How to restore.txt", Bytes(howTo.begin(), howTo.end()));
        WriteFile(old / "Restore archives.cmd", Bytes{ 'o', 'l', 'd' });
        // The game closed: Root Builder moved the new files into Overwrite\Root, also an unfinished copy in work.
        fs::create_directories(swept.parent_path());
        fs::copy(old, swept, fs::copy_options::recursive);
        fs::create_directories(swept / "work");
        WriteFile(swept / "work" / "Mod - Main.bsa.lz4-new", Bytes(64, 1));
        fs::remove_all(old);
        // The next start: Root Builder's copies are back in the game folder when the plugin looks.
        fs::copy(swept, old, fs::copy_options::recursive);
        const auto tool = mo2 / "plugin tool.exe";
        WriteFile(tool, Bytes(100, 7));
        Settings::UseToolFolder(folder);
        const auto notes = RepackJob::MoveToolFolder(vfs, folder, mo2 / "overwrite", tool, modDir);
        CHECK(!notes.empty());
        CHECK(!fs::exists(swept) && !fs::exists(mo2 / "overwrite" / "Root") && fs::is_directory(mo2 / "overwrite"));
        CHECK(ReadFile(folder / "Backup" / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(folder / "Backup" / "ModA" / tex) == ReadFile(g.root / "Originals" / tex));
        CHECK(fs::exists(folder / "remembered.ini") && !fs::exists(old / "Backup") && !fs::exists(old / "remembered.ini"));
        CHECK(fs::exists(old / "work" / "Mod - Main.bsa.lz4-new"));  // left for recovery, in the game folder
        const auto text = [](const fs::path& a_file) {
            const auto b = ReadFile(a_file);
            std::string s(b.begin(), b.end());
            for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        };
        const auto lower = [](const fs::path& a_p) {
            auto s = a_p.string();
            for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        };
        const auto records = text(folder / "repacked-in-mods.txt");
        CHECK(records.find(lower(folder / "Backup")) != std::string::npos && records.find(lower(old / "Backup")) == std::string::npos);
        CHECK(ReadFile(folder / "FasterArchivesTool.exe") == Bytes(100, 7));
        const auto script = text(folder / "Restore archives.cmd");
        CHECK(script.find(lower(folder / "FasterArchivesTool.exe")) != std::string::npos && script.find("--mo2-mod") != std::string::npos);
        const auto help = text(folder / "How to restore.txt");
        CHECK(help.find(lower(folder / "FasterArchivesTool.exe")) != std::string::npos && help.find("--gui --mo2-mod") != std::string::npos);
        CHECK(help.find(lower(folder / "Backup")) != std::string::npos && help.find(lower(old)) == std::string::npos);
        CHECK(RepackJob::MoveToolFolder(vfs, folder, mo2 / "overwrite", tool, modDir).empty());  // once only
        RepackJob::Recover(vfs);  // the unfinished copy goes, and with it the last of ours in the game folder
        CHECK(!fs::exists(old));
        Relink(modA / tex, vfs / tex);
        const auto back = RepackJob::Restore(vfs, {}, nullptr, true);
        CHECK(back.done == 2 && back.failed == 0);
        CHECK(ReadFile(vfs / main) == ReadFile(g.root / "Originals" / main));
        CHECK(ReadFile(modA / tex) == ReadFile(g.root / "Originals" / tex));
        Settings::UseToolFolder({});
    }

    // ── MO2: 1.1.1's backups on another drive than the mods stay where their records lead ──
    {
        Game g("mo2-tool-folder-other-drive");
        const auto mo2 = g.root / "MO2";
        g_otherDrive = mo2;
        const auto folder = mo2 / "Faster Archives";
        const auto old = g.root / "Faster Archives";
        const auto record = "100\t00000000000000aa\t" + (g.data / "A.bsa").string() + "\t" + (old / "Backup" / "A.bsa").string() + "\r\n";
        fs::create_directories(mo2 / "mods");
        fs::create_directories(old / "Backup");
        WriteFile(old / "Backup" / "A.bsa", Bytes(100, 3));
        WriteFile(old / "repacked-in-mods.txt", Bytes(record.begin(), record.end()));
        WriteFile(old / "remembered.ini", Bytes{ '[', 'R', ']' });
        const auto notes = RepackJob::MoveToolFolder(g.data, folder, mo2 / "overwrite", {}, mo2 / "mods" / "Faster Archives - Repacked");
        CHECK(fs::exists(old / "Backup" / "A.bsa") && !fs::exists(folder / "Backup"));
        CHECK(fs::exists(folder / "remembered.ini") && !fs::exists(old / "remembered.ini"));
        CHECK(ReadFile(folder / "repacked-in-mods.txt") == Bytes(record.begin(), record.end()));  // still leads there
        CHECK(RepackJob::MoveToolFolder(g.data, folder, mo2 / "overwrite", {}, {}).empty());
        g_otherDrive.clear();
    }
    RepackJob::SetRealPathProbe(nullptr);
    RepackJob::SetVolumeProbe(nullptr);

    // ── Regression: 0-byte uncompressed file sharing its offset with the next entry ──
    {
        Game g("zero-byte-offset-share");
        const auto zeroBsa = g.root / "ZeroShare.bsa";
        const auto zeroOut = g.root / "ZeroShare-out.bsa";
        const std::vector<File> files = {
            { "meshes\\z", "empty.nif", {}, Store::kRaw },
            { "meshes\\z", "big.nif", Payload(400'000, 42), Store::kLinked },
        };
        Make(zeroBsa, files);
        Repack::Stats st;
        const auto err = Repack::Convert(zeroBsa, zeroOut, 2, {}, nullptr, &st);
        CHECK(err.empty() && st.converted == 1 && !st.permanent);
        CHECK(Contents(zeroOut) == Contents(zeroBsa));
    }

    // ── Regression: ReadVortexDeployment handles reversed key order, empty relPath, and '}' in mod names ──
    {
        Game g("vortex-json-edge");
        const std::string json =
            "\xEF\xBB\xBF{\"version\": 2, \"stagingPath\": \"D:\\\\Vortex\\\\Mods\", \"deploymentMethod\": \"hardlink_activator\", "
            "\"files\": ["
            "{\"relPath\": \"\", \"source\": \"Ignored\"},"
            "{\"source\": \"Mod {v2}\", \"relPath\": \"A.bsa\", \"merged\": [{\"x\": 1}]},"
            "{\"relPath\": \"B.bsa\", \"source\": \"ModB\"}"
            "]}";
        WriteFile(g.data / "vortex.deployment.json", Bytes(json.begin(), json.end()));
        const auto v = RepackJob::ReadVortexDeployment(g.data);
        CHECK(v.Staged() && v.sources.size() == 2);
        CHECK(v.sources.at(L"a.bsa") == L"Mod {v2}" && v.sources.at(L"b.bsa") == L"ModB");
    }

    // ── Regression: BackupFolderProblem does not create non-existent folders on disk ──
    {
        Game g("backup-probe-no-mkdir");
        const auto plan = RepackJob::BuildPlan(g.data);
        const auto probeDir = g.root / "NeverCreated" / "Nested";
        CHECK(RepackJob::BackupFolderProblem(plan, probeDir).empty());
        CHECK(!fs::exists(g.root / "NeverCreated"));
    }

    // ── Regression: Recover preserves in-progress & .lz4-new if move fails transiently ──
    {
        Game g("recover-preserves-intent-on-lock");
        const auto tool = RepackJob::ToolDirFor(g.data);
        const auto mainArc = g.data / "Mod - Main.bsa";
        const auto next = fs::path(mainArc.wstring() + L".lz4-new");
        fs::create_directories(tool);
        fs::rename(mainArc, next);
        { std::ofstream(tool / "in-progress", std::ios::binary) << "Mod - Main.bsa"; }
        // Lock .lz4-new exclusively without FILE_SHARE_DELETE so MoveFileExW fails with ERROR_SHARING_VIOLATION.
        HANDLE lock = CreateFileW(next.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(lock != INVALID_HANDLE_VALUE);
        (void)RepackJob::Recover(g.data);
        CHECK(fs::exists(tool / "in-progress") && fs::exists(next));  // kept for retry!
        CloseHandle(lock);
        (void)RepackJob::Recover(g.data);
        CHECK(!fs::exists(tool / "in-progress") && !fs::exists(next) && fs::exists(mainArc));
    }

    std::error_code ec;
    fs::remove_all(TestRoot(), ec);
    if (!g_failed) std::printf("RepackJob: all checks passed\n");
    return g_failed ? 1 : 0;
}
