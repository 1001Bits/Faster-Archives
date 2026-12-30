#include "PCH.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <format>
#include <optional>

#include "BuffoutArchives.h"
#include "ArchiveReads.h"
#include "Decoder.h"
#include "F4se.h"
#include "FasterFileCopy.h"
#include "Game.h"
#include "RepackStartup.h"
#include "RuntimePolicy.h"
#include "Settings.h"

namespace
{
    // Faster File Copy loads after this plugin (alphabetical order), so its
    // INI is switched off before it reads it. Not needed next to Faster
    // Archives: it is off whenever Faster Archives is installed.
    void TurnOffFasterFileCopy()
    {
        switch (FasterFileCopy::TurnOff(Settings::IniPath().parent_path())) {
        case FasterFileCopy::Result::kTurnedOff:
            logger::info("Faster File Copy found: turned it off (bEnabled = false in FasterFileCopyFO4.ini)");
            break;
        case FasterFileCopy::Result::kAlreadyOff:
            logger::info("Faster File Copy found; it is turned off");
            break;
        case FasterFileCopy::Result::kFailed:
            logger::warn("Faster File Copy found, but FasterFileCopyFO4.ini could not be changed; it keeps running "
                         "next to Faster Archives");
            break;
        case FasterFileCopy::Result::kNotInstalled:
            break;
        }
    }

    // The previous start's log is kept as FasterArchives-previous.log: the repack
    // tool starts the game again, and players often do before sending a log.
    // Returns when that log was last written.
    std::optional<std::filesystem::file_time_type> InitializeLog(const std::string& a_saveFolder)
    {
        std::filesystem::path logPath;
        std::error_code ec;
        if (auto dir = Game::LogDirectory(a_saveFolder)) {
            std::filesystem::create_directories(*dir, ec);
            logPath = *dir / "FasterArchives.log";
        } else {
            logPath = Settings::IniPath().replace_extension(".log");
        }
        std::optional<std::filesystem::file_time_type> previous;
        const auto previousPath = logPath.parent_path() / "FasterArchives-previous.log";
        if (std::filesystem::exists(logPath, ec)) {
            std::filesystem::rename(logPath, previousPath, ec);
            if (const auto written = std::filesystem::last_write_time(previousPath, ec); !ec)
                previous = written;
        }
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath.string(), true);
        auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);

        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S.%e] [%t] [%l] %v");
        return previous;
    }

    std::string LocalTime()
    {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    }

    // The real version (GetVersionEx answers with the manifest's), and Wine's
    // under Proton (Steam Deck, Linux).
    std::string WindowsVersion()
    {
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return "unknown";
        std::string v = "unknown";
        using GetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        OSVERSIONINFOW info{ sizeof(info) };
        if (const auto get = reinterpret_cast<GetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")); get && get(&info) == 0)
            v = std::format("{}.{}.{}", info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber);
        using WineFn = const char*(__cdecl*)();
        if (const auto wine = reinterpret_cast<WineFn>(GetProcAddress(ntdll, "wine_get_version")))
            v += std::format(" (Wine {})", wine());
        return v;
    }

    // The machine and folder a log came from, for support.
    void LogEnvironment(const std::filesystem::path& a_dataDir)
    {
        MEMORYSTATUSEX memory{ sizeof(memory) };
        GlobalMemoryStatusEx(&memory);
        std::error_code ec;
        const auto space = std::filesystem::space(a_dataDir, ec);
        const auto u8 = a_dataDir.parent_path().u8string();
        logger::info("game folder {}; Windows {}; {} CPU threads, {:.1f} GB RAM; {:.1f} GB free on the game drive",
            std::string(u8.begin(), u8.end()), WindowsVersion(), std::thread::hardware_concurrency(),
            memory.ullTotalPhys / 1073741824.0, ec ? 0.0 : space.available / 1073741824.0);
        logger::info("settings from {}", Settings::Describe());
    }

    // Other plugins that speed up the game's zlib: they keep doing that for
    // the archives that are not repacked.
    void LogOtherDecompressors()
    {
        for (const auto* name : { L"0FastDecompress.dll", L"FastDecompress.dll" })
            if (GetModuleHandleW(name))
                logger::info("Faster Decompression found; it keeps speeding up the zlib reads that are left");
        if (GetModuleHandleW(L"Addictol.dll"))
            logger::info("Addictol found; its zlib replacement keeps the reads that are left, LZ4 frames never reach it");
    }

    // Repacked files Buffout 4's own archive reader (ArchiveLimit) read through us.
    void LogBuffoutSummary(const char* a_when)
    {
        if (BuffoutArchives::Decoded() || BuffoutArchives::Failed())
            logger::info("SUMMARY ({}): Buffout 4's archive reader: {} LZ4 files decoded, {} failed", a_when,
                BuffoutArchives::Decoded(), BuffoutArchives::Failed());
    }

    void MessageHandler(F4se::Message* a_message)
    {
        if (!a_message) return;
        switch (a_message->type) {
        case F4se::MessagingInterface::kPostLoad:
            LogOtherDecompressors();
            Decoder::Install(RepackStartup::RepackedInUse());
            BuffoutArchives::Install(RepackStartup::RepackedInUse());  // every plugin is loaded now
            if (Settings::bEnableLogging)
                Decoder::StartProgressLog();
            break;
        case F4se::MessagingInterface::kPostPostLoad:
            Decoder::Check("after every plugin loaded");
            break;
        case F4se::MessagingInterface::kGameDataReady:
            Decoder::Check("game data loaded");
            Decoder::LogSummary("game data loaded");
            LogBuffoutSummary("game data loaded");
            break;
        case F4se::MessagingInterface::kPreLoadGame:
            Decoder::Check("before save load");
            Decoder::OnPreLoadGame();
            break;
        case F4se::MessagingInterface::kPostLoadGame:
            Decoder::OnPostLoadGame();
            break;
        default:
            break;
        }
    }

    constexpr std::uint32_t kPluginVersion = F4se::Pack(FA_VERSION_MAJOR, FA_VERSION_MINOR, FA_VERSION_PATCH);
    constexpr const char* kPluginName = "FasterArchives";
}

// F4SE 0.7 (1.10.980 and later) reads this to decide whether to load the plugin.
extern "C" DLLEXPORT constinit F4se::PluginVersionData F4SEPlugin_Version{
    .dataVersion = 1,
    .pluginVersion = kPluginVersion,
    .name = "FasterArchives",
    .author = "",
    .addressIndependence = F4se::kAddressIndependentSignatures,
    .structureIndependence = F4se::kStructureIndependentNoStructs,
    .compatibleVersions = {},
    .f4seMinimum = 0,
    .reservedNonBreaking = 0,
    .reservedBreaking = 0,
    .reserved = {},
};

// F4SE 0.6 (1.10.163) and F4SEVR ask before loading the plugin.
extern "C" DLLEXPORT bool F4SEPlugin_Query(const F4se::Interface* a_f4se, F4se::PluginInfo* a_info)
{
    a_info->infoVersion = 1;
    a_info->name = kPluginName;
    a_info->version = kPluginVersion;
    return a_f4se && !a_f4se->isEditor;
}

extern "C" DLLEXPORT bool F4SEPlugin_Load(const F4se::Interface* a_f4se)
{
    if (!a_f4se || a_f4se->isEditor)
        return false;
    const auto f4se = F4se::Unpack(a_f4se->f4seVersion);
    // F4SE 0.7.1 and later name the My Games folder (the GOG release and VR differ).
    std::string saveFolder;
    if (F4se::AtLeast(f4se, 0, 7, 1) && a_f4se->GetSaveFolderName)
        if (const char* name = a_f4se->GetSaveFolderName(); name && *name)
            saveFolder = name;

    Settings::LoadIniOnly();  // the remembered choices once the Faster Archives folder is known (OnLoad)
    const auto previousLog = InitializeLog(saveFolder);

    const bool vr = Game::IsVR();
    const auto version = Game::ExeVersion();
    logger::info("Faster Archives v{} (Fallout 4{} {}, F4SE {}.{}.{}), started {}", Decoder::kVersion, vr ? " VR" : "",
        version.String(), f4se.major, f4se.minor, f4se.build, LocalTime());

    // Before the game opens any archive.
    if (const auto problem = ArchiveReads::Install(Settings::bWholeChunkReads, Settings::bWindowsFileCache); !problem.empty())
        logger::warn("archives are read as the game does: {}", problem);

    const auto dataDir = Game::ExePath().parent_path() / L"Data";
    LogEnvironment(dataDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(dataDir, ec)) {
        logger::error("Data directory not found: {}", dataDir.string());
        return true;
    }

    // New repacks are offered only where the decoder can be installed and the
    // game's use of inflate was checked. Archives repacked before are decoded
    // whenever the decoder can be installed, verified runtime or not.
    const auto decoderProblem = Decoder::Prepare();
    if (!decoderProblem.empty())
        logger::error("the LZ4 decoder cannot be installed on this game: {}", decoderProblem);
    const bool verified = RuntimePolicy::Verified(vr, version.major, version.minor, version.patch, version.build);
    const auto game = std::format(L"Fallout 4{} {}.{}.{}", vr ? L" VR" : L"", version.major, version.minor, version.patch);
    const auto versionId = version.String();
    if (!verified)
        logger::warn("Fallout 4{} {} is not a runtime Faster Archives was checked against: archives repacked before are "
                     "still decoded, nothing new is offered",
            vr ? " VR" : "", versionId);

    // May close the game and hand over to the repack tool, which starts it again.
    // Never lets an exception end the game: the offer is skipped instead.
    try {
        RepackStartup::OnLoad(dataDir, verified && decoderProblem.empty(), previousLog);
    } catch (const std::exception& e) {
        logger::error("repack check skipped: {}", e.what());
    } catch (...) {
        logger::error("repack check skipped: unknown error");
    }
    TurnOffFasterFileCopy();

    // Never silent: a setup where Faster Archives can do nothing says so once.
    if (!decoderProblem.empty() && RepackStartup::RepackedInUse() == 0) {
        RepackStartup::NoticeOnce(L"NoDecoder-" + std::wstring(versionId.begin(), versionId.end()),
            L"Faster Archives cannot work with this copy of " + game + L": the game's decompression code is not the "
            L"one it knows (a modified executable, or another mod changed it). It stays off and offers nothing.\n\n" +
                RepackStartup::LogHint());
    } else if (!verified) {
        RepackStartup::NoticeOnce(L"Unsupported-" + std::wstring(versionId.begin(), versionId.end()),
            L"Faster Archives was not checked on " + game + L", so it offers nothing new there. Archives you already "
            L"repacked keep working.\n\nSupported: Fallout 4 1.10.163, 1.10.984, 1.11.191, 1.11.221 and 1.11.240, and "
            L"Fallout 4 VR 1.2.72.\n\nThis message is shown once.");
    }

    const auto* messaging = static_cast<const F4se::MessagingInterface*>(a_f4se->QueryInterface(F4se::kMessagingInterface));
    if (!messaging || !messaging->RegisterListener(a_f4se->GetPluginHandle(), "F4SE", MessageHandler)) {
        // Without kPostLoad the decoder would never be installed: install it now.
        logger::warn("messaging interface unavailable; the decoder is installed right away, without load summaries");
        Decoder::Install(RepackStartup::RepackedInUse());
        BuffoutArchives::Install(RepackStartup::RepackedInUse());
    }

    std::atexit([]() noexcept {
        // CRT exit callbacks must never leak an exception.
        try {
            Decoder::LogSummary("exit");
            LogBuffoutSummary("exit");
        } catch (...) {}
    });
    return true;
}
