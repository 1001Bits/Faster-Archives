// Shows the real repack offer for screenshots, from a made-up load order held
// in memory: no archive exists on disk, so "Repack now" finds nothing to change.
// Built with the tests, never packaged.
//
//   FasterArchivesDialogDemo mo2      the Mod Organizer page (the base game and 18 mods)
//   FasterArchivesDialogDemo vortex   the Vortex page (the same, deployed by Vortex)
//   FasterArchivesDialogDemo game     the page without a mod manager (the base game)
//   ... <Data folder>                 the game's own archives as they are in that folder (read only): their
//                                     real sizes and the same estimates a real offer shows; mods stay made up
//                                     ("-": all made up)
//   ... <Data folder> <backup folder>  a backup folder the player chose earlier (sBackupFolder)
//   ... <Data folder> <backup folder> <mode>  the short "as you chose before" page for that --mode
//                                     (backup, mo2, mo2-inplace-backup, vortex-inplace-backup, ...)

#include "Mo2Env.h"
#include "RepackDialog.h"
#include "RepackJob.h"
#include "Settings.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace
{
constexpr std::uint64_t kMb = 1ull << 20;

struct Demo
{
    const wchar_t* name;
    std::uint64_t mb;
    const wchar_t* mod;  // nullptr: one of the game's own archives
};

// Sizes of the game's own archives as Steam installs them; the mods are typical of a large modlist.
constexpr Demo kArchives[] = {
    { L"Fallout4 - Animations.ba2", 343, nullptr },
    { L"Fallout4 - Interface.ba2", 466, nullptr },
    { L"Fallout4 - Materials.ba2", 2, nullptr },
    { L"Fallout4 - Meshes.ba2", 1422, nullptr },
    { L"Fallout4 - MeshesExtra.ba2", 1314, nullptr },
    { L"Fallout4 - Misc.ba2", 17, nullptr },
    { L"Fallout4 - Startup.ba2", 44, nullptr },
    { L"Fallout4 - Textures1.ba2", 2584, nullptr },
    { L"Fallout4 - Textures2.ba2", 2309, nullptr },
    { L"Fallout4 - Textures3.ba2", 1999, nullptr },
    { L"Fallout4 - Textures4.ba2", 1913, nullptr },
    { L"Fallout4 - Textures5.ba2", 1875, nullptr },
    { L"Fallout4 - Textures6.ba2", 1335, nullptr },
    { L"Fallout4 - Textures7.ba2", 522, nullptr },
    { L"Fallout4 - Textures8.ba2", 576, nullptr },
    { L"Fallout4 - Textures9.ba2", 827, nullptr },
    { L"DLCRobot - Main.ba2", 612, nullptr },
    { L"DLCRobot - Textures.ba2", 941, nullptr },
    { L"DLCCoast - Main.ba2", 1103, nullptr },
    { L"DLCCoast - Textures.ba2", 2287, nullptr },
    { L"DLCNukaWorld - Main.ba2", 1240, nullptr },
    { L"DLCNukaWorld - Textures.ba2", 2018, nullptr },
    { L"HD Landscapes - Textures.ba2", 6820, L"HD Landscapes" },
    { L"Urban Overhaul - Textures.ba2", 5310, L"Urban Overhaul" },
    { L"Urban Overhaul - Main.ba2", 1460, L"Urban Overhaul" },
    { L"Weapons Expansion - Main.ba2", 2240, L"Weapons Expansion" },
    { L"Weapons Expansion - Textures.ba2", 4180, L"Weapons Expansion" },
    { L"Armor Pack - Textures.ba2", 3650, L"Armor Pack" },
    { L"Armor Pack - Main.ba2", 980, L"Armor Pack" },
    { L"Settlement Objects - Main.ba2", 1870, L"Settlement Objects" },
    { L"Settlement Objects - Textures.ba2", 3120, L"Settlement Objects" },
    { L"Creature Variety - Main.ba2", 1150, L"Creature Variety" },
    { L"Creature Variety - Textures.ba2", 2760, L"Creature Variety" },
    { L"Interior Lighting - Main.ba2", 640, L"Interior Lighting" },
    { L"New Quests - Main.ba2", 2310, L"New Quests" },
    { L"New Quests - Textures.ba2", 3480, L"New Quests" },
    { L"Vegetation Overhaul - Textures.ba2", 4920, L"Vegetation Overhaul" },
    { L"Vegetation Overhaul - Main.ba2", 1330, L"Vegetation Overhaul" },
    { L"Character Overhaul - Textures.ba2", 2890, L"Character Overhaul" },
    { L"Precombines Fix - Main.ba2", 1720, L"Precombines Fix" },
};

enum class Setup
{
    kGame,
    kMo2,
    kVortex,
    kOther,  // another mod manager (Amethyst): every archive offered only as a copy in a zip
};

// The base game's and DLC's archives (and geometry files) in a_data that a real offer would list, in load order.
std::vector<std::pair<std::wstring, Ba2::Info>> RealGameArchives(const fs::path& a_data)
{
    static constexpr const wchar_t* kOrder[] = { L"fallout4 - ", L"dlcrobot", L"dlcworkshop01", L"dlccoast", L"dlcworkshop02",
        L"dlcworkshop03", L"dlcnukaworld" };
    std::vector<std::pair<std::wstring, Ba2::Info>> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(a_data, ec)) {
        auto name = e.path().filename().wstring();
        auto lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        const bool ba2 = lower.ends_with(L".ba2"), csg = lower.ends_with(L".csg");
        if (!ba2 && !csg) continue;
        if (std::none_of(std::begin(kOrder), std::end(kOrder), [&](const wchar_t* p) { return lower.starts_with(p); })) continue;
        const auto info = Ba2::Inspect(e.path());
        if (!info || !info->NeedsRepack()) continue;  // nothing compressed (sounds, voices, interface) or already repacked
        out.emplace_back(name, *info);
    }
    const auto rank = [&](const std::wstring& a_name) {
        auto lower = a_name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        for (std::size_t i = 0; i < std::size(kOrder); ++i)
            if (lower.starts_with(kOrder[i])) return i;
        return std::size(kOrder);
    };
    std::stable_sort(out.begin(), out.end(), [&](const auto& a, const auto& b) {
        return rank(a.first) != rank(b.first) ? rank(a.first) < rank(b.first) : a.first < b.first;
    });
    return out;
}

RepackJob::Plan DemoPlan(Setup a_setup, const fs::path& a_realData)
{
    const bool a_mo2 = a_setup == Setup::kMo2;
    const bool vortex = a_setup == Setup::kVortex;
    RepackJob::Plan p;
    p.dataDir = LR"(C:\Games\SteamLibrary\steamapps\common\Fallout 4\Data)";
    const fs::path mods = LR"(C:\Games\Modding\MO2\mods)";
    if (a_mo2) Settings::UseToolFolder(mods.parent_path() / L"Faster Archives");  // as the plugin and tool do
    p.toolDir = RepackJob::ToolDirFor(p.dataDir);
    p.backupDir = RepackJob::BackupDirFor(p.dataDir);
    p.zipDir = p.toolDir;
    const bool other = a_setup == Setup::kOther;
    if (other) p.otherManager = L"Amethyst Mod Manager";
    if (a_mo2) p.outputDir = mods / Mo2Env::kModName;
    const fs::path staging = LR"(C:\Users\Player\AppData\Roaming\Vortex\fallout4\mods)";
    if (vortex) {
        p.vortexModDir = staging / Mo2Env::kModName;
        p.vortexMethod = L"hardlink_activator";
    }
    p.loadOrderKnown = true;
    p.freeBytes = p.gameFreeBytes = 500ull << 30;
    const auto add = [&](const std::wstring& a_name, const Ba2::Info& a_info, const wchar_t* a_mod) {
        RepackJob::Candidate c;
        c.path = p.dataDir / a_name;
        c.info = a_info;
        c.fromMod = a_mod != nullptr;
        c.realSource = c.fromMod ? (vortex ? staging / a_mod : mods / a_mod) / a_name : c.path;
        const auto est = a_info.EstimatedLz4Size();
        if (other) {  // links of the other mod manager: only a copy in the zip
            p.toCopy.push_back(c);
            return;
        }
        if (vortex && c.fromMod) {  // Vortex deploys it from its staging folder
            p.vortexSourceBytes += a_info.fileSize;
            p.vortexEstimatedBytes += est;
            p.toVortexMod.push_back(c);
            return;
        }
        p.sourceBytes += a_info.fileSize;
        p.estimatedBytes += est;
        p.largestEstimate = (std::max)(p.largestEstimate, est);
        p.toRepack.push_back(c);
    };
    if (!a_realData.empty())
        for (const auto& [name, info] : RealGameArchives(a_realData)) add(name, info, nullptr);
    for (const auto& a : kArchives) {
        if (a.mod && a_setup == Setup::kGame) continue;
        if (!a.mod && !a_realData.empty()) continue;  // the real ones instead
        Ba2::Info info;
        info.version = 1;
        info.dx10 = std::wstring(a.name).find(L"Textures") != std::wstring::npos;
        info.fileSize = a.mb * kMb;
        info.compressedEntries = 1000;
        info.packedBytes = info.fileSize * 97 / 100;
        info.rawBytes = info.packedBytes * 2;
        info.codec = Ba2::Codec::kZlib;
        add(a.name, info, a.mod);
    }
    return p;
}
}  // namespace

int wmain(int argc, wchar_t** argv)
{
    const std::wstring what = argc < 2 ? L"mo2" : argv[1];
    const fs::path realData = argc >= 3 && std::wstring(argv[2]) != L"-" ? fs::path(argv[2]) : fs::path();
    auto plan = DemoPlan(what == L"game"     ? Setup::kGame
                         : what == L"vortex" ? Setup::kVortex
                         : what == L"other"  ? Setup::kOther
                                             : Setup::kMo2,
        realData);
    if (argc >= 4) plan.backupDir = fs::path(argv[3]);
    // The made-up drives have room: the free space the plan states, not this machine's.
    RepackJob::SetFreeSpaceProbe([](const fs::path&) { return std::uint64_t{ 500 } << 30; });
    const auto game = RepackJob::SizesOf(plan, false), mods = RepackJob::SizesOf(plan, true);
    const auto vortexMods = RepackJob::VortexSizesOf(plan);
    std::printf("demo load order: %zu game archives (%.1f GB), %zu mod archives (%.1f GB)\n", game.count,
        game.source / 1073741824.0, mods.count + vortexMods.count, (mods.source + vortexMods.source) / 1073741824.0);
    const std::wstring restore = L"\"" + (plan.dataDir / L"F4SE" / L"Plugins" / L"FasterArchives" /
                                             L"FasterArchivesTool.exe").wstring() +
                                 L"\" --restore \"" + plan.dataDir.wstring() + L"\"";
    RepackDialog::SetCancelNote(L"Cancel leaves them as they are for now; Faster Archives asks again the next time "
                                L"you start the game.");
    std::optional<RepackJob::Mode> remembered;
    if (argc >= 5) {
        const std::wstring m = argv[4];
        using M = RepackJob::Mode;
        for (const auto& [name, mode] : { std::pair{ L"backup", M::kBackup }, std::pair{ L"replace", M::kReplace },
                 std::pair{ L"mo2", M::kMo2Mod }, std::pair{ L"mo2-game-inplace", M::kMo2GameInPlace },
                 std::pair{ L"mo2-inplace", M::kMo2InPlace }, std::pair{ L"vortex-inplace", M::kVortexInPlace },
                 std::pair{ L"mo2-inplace-backup", M::kMo2InPlaceBackup },
                 std::pair{ L"vortex-inplace-backup", M::kVortexInPlaceBackup }, std::pair{ L"zip", M::kZipCopies } })
            if (m == name) remembered = mode;
    }
    const auto r =
        RepackDialog::RunFirstStart(plan, (std::max)(1u, std::thread::hardware_concurrency()), restore, remembered);
    std::printf("closed (%s)\n", r.action == RepackDialog::Action::kRepacked ? "Repack now: nothing on disk to repack"
                                                                             : "nothing changed");
    return 0;
}
