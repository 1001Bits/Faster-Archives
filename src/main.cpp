#include "PCH.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/null_sink.h>

#include <format>
#include <optional>

#include "DecompressHooks.h"
#include "FasterFileCopy.h"
#include "Game.h"
#include "RepackStartup.h"
#include "RuntimePolicy.h"
#include "Settings.h"
#include "Skse.h"

namespace
{
    // Faster File Copy loads after this plugin (alphabetical order), so its
    // INI is switched off before it reads it.
    void TurnOffFasterFileCopy()
    {
        switch (FasterFileCopy::TurnOff(Settings::IniPath().parent_path())) {
        case FasterFileCopy::Result::kTurnedOff:
            logger::info("Faster File Copy found: turned it off (bEnabled=0 in FasterFileCopy.ini)");
            break;
        case FasterFileCopy::Result::kAlreadyOff:
            logger::info("Faster File Copy found; it is turned off");
            break;
        case FasterFileCopy::Result::kFailed:
            logger::warn("Faster File Copy found, but FasterFileCopy.ini could not be changed; its archive hooks are "
                         "put back once every plugin has loaded");
            break;
        case FasterFileCopy::Result::kNotInstalled:
            break;
        }
    }

    // The previous start's log is kept as FasterArchives-previous.log: the repack
    // tool starts the game again, and players often do before sending a log.
    // Returns when that log was last written.
    std::optional<std::filesystem::file_time_type> InitializeLog()
    {
        std::filesystem::path logPath;
        std::error_code ec;
        if (auto dir = Game::LogDirectory()) {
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
        try {
            // Convert via u8string / short path fallback so non-ANSI usernames never throw std::system_error.
            std::string sinkPath;
            try {
                sinkPath = logPath.string();
            } catch (...) {
                wchar_t shortBuf[32768]{};
                const auto parent = logPath.parent_path();
                const DWORD n = GetShortPathNameW(parent.c_str(), shortBuf, static_cast<DWORD>(std::size(shortBuf)));
                if (n > 0 && n < std::size(shortBuf)) {
                    const auto shortLog = std::filesystem::path(std::wstring(shortBuf, n)) / logPath.filename();
                    sinkPath = shortLog.string();
                } else {
                    const auto u8 = logPath.u8string();
                    sinkPath.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
                }
            }
            auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(sinkPath, true);
            auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
            log->set_level(spdlog::level::info);
            log->flush_on(spdlog::level::info);
            spdlog::set_default_logger(std::move(log));
            spdlog::set_pattern("[%H:%M:%S.%e] [%t] [%l] %v");
        } catch (...) {
            auto sink = std::make_shared<spdlog::sinks::null_sink_mt>();
            auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
            spdlog::set_default_logger(std::move(log));
        }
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

    void MessageHandler(Skse::Message* a_message)
    {
        if (!a_message) return;
        switch (a_message->type) {
        case Skse::MessagingInterface::kPostLoad:
            RepackStartup::OnPostLoad();
            break;
        case Skse::MessagingInterface::kPostPostLoad:
            RepackStartup::OnPostPostLoad();
            break;
        case Skse::MessagingInterface::kDataLoaded:
            RepackStartup::OnDataLoaded();
            break;
        case Skse::MessagingInterface::kPreLoadGame:
            RepackStartup::OnPreLoadGame();
            break;
        case Skse::MessagingInterface::kPostLoadGame:
            RepackStartup::OnPostLoadGame();
            break;
        default:
            break;
        }
    }

    constexpr std::uint32_t kPluginVersion = Skse::Pack(1, 1, 4);
    constexpr const char* kPluginName = "FasterArchives";
}

// SKSE64 2.2 (AE) reads this to decide whether to load the plugin.
extern "C" DLLEXPORT constinit Skse::PluginVersionData SKSEPlugin_Version{
    .dataVersion = 1,
    .pluginVersion = kPluginVersion,
    .name = "FasterArchives",
    .author = "",
    .supportEmail = "",
    .versionIndependenceEx = Skse::kVersionIndependentExNoStructUse,
    .versionIndependence = Skse::kVersionIndependentSignatures,
    .compatibleVersions = {},
    .seVersionRequired = 0,
};

// SKSE64 2.0 (SE 1.5.97) and SKSEVR ask before loading the plugin.
extern "C" DLLEXPORT bool SKSEPlugin_Query(const Skse::Interface* a_skse, Skse::PluginInfo* a_info)
{
    a_info->infoVersion = 1;
    a_info->name = kPluginName;
    a_info->version = kPluginVersion;
    return a_skse && !a_skse->isEditor;
}

extern "C" DLLEXPORT bool SKSEPlugin_Load(const Skse::Interface* a_skse)
{
    // The remembered choices follow in RepackStartup::OnLoad, once it knows where the Faster Archives folder is.
    Settings::LoadIniOnly();
    const auto previousLog = InitializeLog();

    const char* runtime = Game::IsVR() ? "VR" : "SE/AE";
    const auto skse = Skse::Unpack(a_skse->skseVersion);
    logger::info("Faster Archives v{} (runtime={}, game={}, SKSE {}-{}-{}-{}), started {}",
        FasterArchives::kVersion, runtime, Game::ExeVersion().String(), skse.major, skse.minor, skse.build, skse.sub,
        LocalTime());

    const auto dataDir = Game::ExePath().parent_path() / L"Data";
    LogEnvironment(dataDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(dataDir, ec)) {
        const auto u8 = dataDir.u8string();
        logger::error("Data directory not found: {}", std::string(u8.begin(), u8.end()));
        return true;
    }

    // A runtime without a checked layout still gets restores, never hooks or offers.
    const bool supported = FasterArchives::Supported();
    // May close the game and hand over to the repack tool, which starts it again.
    // Never lets an exception end the game: the offer is skipped instead.
    try {
        RepackStartup::OnLoad(dataDir, supported, previousLog);
    } catch (const std::exception& e) {
        logger::error("repack check skipped: {}", e.what());
    } catch (...) {
        logger::error("repack check skipped: unknown error");
    }
    if (!supported) {
        const auto v = Game::ExeVersion();
        const bool vr = Game::IsVR();
        const auto game = std::format(L"Skyrim{} {}.{}.{}", vr ? L" VR" : L"", v.major, v.minor, v.patch);
        const bool known = RuntimePolicy::VtablesOf(vr, v.major, v.minor, v.patch, v.build).has_value();
        const auto id = v.String();
        RepackStartup::NoticeOnce(L"Unsupported-" + std::wstring(id.begin(), id.end()),
            (known ? L"This copy of " + game + L" differs from the release Faster Archives was checked against (for "
                     L"example a patched executable), so Faster Archives stays off."
                   : L"Faster Archives does not support " + game + L", so it stays off.") +
                L" Repacked archives still load normally.\n\nSupported: Skyrim SE 1.5.97, AE 1.6.640, 1.6.1170, "
                L"1.6.1179 (GOG), 1.7.104 and Skyrim VR 1.4.15.\n\nThis message is shown once.");
        return true;
    }
    TurnOffFasterFileCopy();
    FasterArchives::Install(dataDir);

    const auto* messaging = static_cast<const Skse::MessagingInterface*>(a_skse->QueryInterface(Skse::kMessagingInterface));
    if (!messaging || !messaging->RegisterListener(a_skse->GetPluginHandle(), "SKSE", MessageHandler))
        logger::warn("messaging interface unavailable; no load summaries");

    std::atexit([]() noexcept {
        // CRT exit callbacks must never leak an exception.
        try { RepackStartup::LogSummary("exit"); } catch (...) {}
    });
    return true;
}
