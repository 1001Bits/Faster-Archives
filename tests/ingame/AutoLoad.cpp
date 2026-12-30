// In-game test harness, never shipped: at the main menu it opens each cell in
// turn with coc, waits after every load, then quits the game, so a run covers
// start-up and several world loads without anyone at the keyboard. coc from
// the main menu needs no save (loading one through BGSSaveLoadManager did
// nothing on AE 1.7.104). Each timing goes to the log as a BENCH line.
//
// FasterArchivesHarness.ini next to the DLL:
//   [Harness]
//   sCells=Riverwood,WhiterunBanneredMare   steps, in order: a cell to coc, save:<name>, load:<name>, or
//                                           continue (loads the newest save, as the main menu's Continue does)
//                                           (a save has no loading screen; the next step follows the settle wait)
//   iSettleSeconds=20                       wait after each load
//   iWatchdogSeconds=420                    the game is closed after this long whatever happens
//   bMute=1                                 mute the game's own audio session
//   sShotDir=                               if set, a PNG of each cell shortly before the next load
//   bCloseMessageBoxes=0                    close message boxes (Survival Mode's question), which block saving
//   bIoProbe=0                              log how the game opens and reads its archives (IoProbe.h)

#include "HarnessPCH.h"

#include "IoProbe.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <sstream>

namespace
{
    std::vector<std::string> s_cells{ "Riverwood", "WhiterunBanneredMare" };
    int s_settle = 20;
    int s_watchdog = 420;
    bool s_mute = true;
    bool s_closeBoxes = false;
    bool s_ioProbe = false;
    std::string s_shotDir;
    // A load that has not finished this long after its coc is given up on.
    constexpr int kLoadTimeout = 120;
    bool s_menuSeen = false;
    // Only loads the harness asked for count: the start-up loading screen
    // closes just as the main menu opens.
    std::atomic<bool> s_cocPending{ false };
    std::atomic<int> s_loadsDone{ 0 };
    std::atomic<int> s_step{ 0 };  // the step running now
    std::chrono::steady_clock::time_point s_cocAt;
    double s_totalLoadMs = 0;

    std::filesystem::path HarnessIni()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&HarnessIni), &self);
        wchar_t dll[MAX_PATH]{};
        GetModuleFileNameW(self, dll, MAX_PATH);
        return std::filesystem::path(dll).replace_extension(L".ini");
    }

    void LoadSettings()
    {
        const auto ini = HarnessIni().string();
        char cells[16384]{};
        GetPrivateProfileStringA("Harness", "sCells", "", cells, sizeof(cells), ini.c_str());
        if (cells[0]) {
            std::vector<std::string> parsed;
            std::stringstream list(cells);
            for (std::string cell; std::getline(list, cell, ',');)
                if (!cell.empty()) parsed.push_back(cell);
            if (!parsed.empty()) s_cells = std::move(parsed);
        }
        s_settle = static_cast<int>(GetPrivateProfileIntA("Harness", "iSettleSeconds", s_settle, ini.c_str()));
        s_watchdog = static_cast<int>(GetPrivateProfileIntA("Harness", "iWatchdogSeconds", s_watchdog, ini.c_str()));
        s_mute = GetPrivateProfileIntA("Harness", "bMute", 1, ini.c_str()) != 0;
        s_closeBoxes = GetPrivateProfileIntA("Harness", "bCloseMessageBoxes", 0, ini.c_str()) != 0;
        s_ioProbe = GetPrivateProfileIntA("Harness", "bIoProbe", 0, ini.c_str()) != 0;
        char dir[MAX_PATH]{};
        GetPrivateProfileStringA("Harness", "sShotDir", "", dir, sizeof(dir), ini.c_str());
        s_shotDir = dir;
    }

    void InitLog()
    {
        auto dir = SKSE::log::log_directory();
        if (!dir) return;
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "FasterArchivesHarness.log").string(), true);
        auto log = std::make_shared<spdlog::logger>("harness"s, std::move(sink));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S.%e] %v");
    }

    // Mutes this process's default audio session, which the game's audio
    // joins when it starts. Windows keeps the setting per executable path.
    // Never waited for: SKSE VR loads plugins under the loader lock, so a new
    // thread only starts once loading is done.
    void MuteSelf()
    {
        std::thread([] {
            if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
            IMMDeviceEnumerator* devices = nullptr;
            IMMDevice* device = nullptr;
            IAudioSessionManager* sessions = nullptr;
            ISimpleAudioVolume* volume = nullptr;
            bool muted = false;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))) &&
                SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
                SUCCEEDED(device->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&sessions))) &&
                SUCCEEDED(sessions->GetSimpleAudioVolume(nullptr, FALSE, &volume)))
                muted = SUCCEEDED(volume->SetMute(TRUE, nullptr));
            if (volume) volume->Release();
            if (sessions) sessions->Release();
            if (device) device->Release();
            if (devices) devices->Release();
            CoUninitialize();
            logger::info("{}", muted ? "audio muted" : "could not mute the audio");
        }).detach();
    }

    // Milliseconds since this process was created.
    double SinceProcessStart()
    {
        FILETIME created{}, exited{}, kernel{}, user{}, now{};
        GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
        GetSystemTimeAsFileTime(&now);
        const auto ticks = [](const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        const auto tNow = ticks(now), tCreated = ticks(created);
        return tNow >= tCreated ? static_cast<double>(tNow - tCreated) / 10'000.0 : 0.0;
    }

    // Saves the frame buffer with the engine's own screenshot code.
    void Screenshot(const std::string& a_cell)
    {
        std::error_code ec;
        std::filesystem::create_directories(s_shotDir, ec);
        const auto path = (std::filesystem::path(s_shotDir) / (a_cell + ".png")).string();
        RE::BSGraphics::Renderer::GetSingleton()->SaveRenderTargetToFile(
            RE::RENDER_TARGETS::kFRAMEBUFFER, path.c_str(), RE::BSGraphics::TextureFileFormat::kPNG);
        logger::info("screenshot {}", path);
    }

    // Runs a_task on the game's main thread after a_seconds.
    void Later(int a_seconds, std::function<void()> a_task)
    {
        std::thread([a_seconds, task = std::move(a_task)] {
            std::this_thread::sleep_for(std::chrono::seconds(a_seconds));
            SKSE::GetTaskInterface()->AddTask(task);
        }).detach();
    }

    void RunConsole(const std::string& a_command)
    {
        const auto factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
        auto* script = factory ? factory->Create() : nullptr;
        if (!script) {
            logger::error("no script factory; cannot run '{}'", a_command);
            return;
        }
        script->SetCommand(a_command);
        script->CompileAndRun(nullptr);
        delete script;
    }

    void Quit()
    {
        if (s_ioProbe) IoProbe::Log("at_quit");
        logger::info("quitting the game");
        RE::Main::GetSingleton()->GetRuntimeData().quitGame = true;
        std::thread([] {  // if a clean quit hangs, end it
            std::this_thread::sleep_for(std::chrono::seconds(60));
            spdlog::default_logger()->flush();
            TerminateProcess(GetCurrentProcess(), 0);
        }).detach();
    }

    // The game's committed private memory, MB.
    std::uint64_t PrivateMb()
    {
        PROCESS_MEMORY_COUNTERS_EX m{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof(m));
        return m.PrivateUsage >> 20;
    }

    void Step(int a_index);

    // After step a_index: the next one once the settle wait is over, or quit.
    void Next(int a_index)
    {
        if (a_index + 1 < static_cast<int>(s_cells.size())) {
            Later(s_settle, [a_index] { Step(a_index + 1); });
        } else {
            logger::info("BENCH total_load_ms={:.0f} loads={}", s_totalLoadMs, s_loadsDone.load());
            Later(s_settle, Quit);
        }
    }

    // Runs step a_index: save:<name>, load:<name>, or a cell to coc. A load
    // that has not finished in time ends the run.
    void Step(int a_index)
    {
        s_step = a_index;
        const auto& step = s_cells[a_index];
        // Saves and loads go straight to the save manager: the console refuses
        // to save while a message box (Survival Mode's question) is open.
        auto* saves = RE::BGSSaveLoadManager::GetSingleton();
        if (step.rfind("save:", 0) == 0) {
            if (saves) saves->Save(step.substr(5).c_str());
            logger::info("save {} requested", step.substr(5));
            Next(a_index);
            return;
        }
        const bool load = step.rfind("load:", 0) == 0;
        const bool resume = step == "continue";
        logger::info("{} {}", resume ? "continue" : load ? "load" : "coc", load ? step.substr(5) : resume ? "" : step);
        const int before = s_loadsDone.load();  // a quick load can finish inside the call below
        s_cocPending = true;
        s_cocAt = std::chrono::steady_clock::now();
        if (resume) {
            // The newest save, the way the main menu's Continue loads it.
            const bool listed = saves && saves->PopulateSaveList();
            const bool started = saves && saves->LoadMostRecentSaveGame();
            logger::info("save list {}, newest save load {}", listed ? "read" : "not read", started ? "started" : "refused");
        } else {
            // Named loads go through the console: BGSSaveLoadManager::Load did nothing on AE 1.7.104.
            RunConsole(load ? "load " + step.substr(5) : "coc " + step);
        }
        Later(kLoadTimeout, [step, before] {
            if (s_loadsDone.load() > before) return;
            logger::error("{} did not finish loading in {} s", step, kLoadTimeout);
            Quit();
        });
    }

    void Coc(int a_index) { Step(a_index); }

    struct MenuWatcher : RE::BSTEventSink<RE::MenuOpenCloseEvent>
    {
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event,
            RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
        {
            if (!a_event)
                return RE::BSEventNotifyControl::kContinue;
            if (static int logged = 0; logged++ < 40)
                logger::info("menu {} {}", a_event->menuName.c_str(), a_event->opening ? "opens" : "closes");
            if (s_closeBoxes && a_event->opening && a_event->menuName == RE::MessageBoxMenu::MENU_NAME) {
                RE::UIMessageQueue::GetSingleton()->AddMessage(RE::MessageBoxMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                logger::info("message box closed");
            }
            if (a_event->opening && a_event->menuName == RE::MainMenu::MENU_NAME && !s_menuSeen) {
                s_menuSeen = true;
                logger::info("main menu open");
                logger::info("BENCH startup_ms={:.0f}", SinceProcessStart());
                if (s_ioProbe) IoProbe::Log("main_menu");
                Later(4, [] { Coc(0); });
            } else if (!a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME && s_cocPending.exchange(false)) {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s_cocAt).count();
                const int done = ++s_loadsDone;
                const int step = s_step.load();
                s_totalLoadMs += ms;
                logger::info("load {} finished", done);
                logger::info("BENCH load cell={} ms={:.0f}", s_cells[step], ms);
                logger::info("BENCH mem step={} private_mb={}", step, PrivateMb());
                if (s_ioProbe) IoProbe::Log(std::format("after_load_{}", done));
                if (!s_shotDir.empty()) {
                    auto name = s_cells[step];
                    std::replace(name.begin(), name.end(), ':', '_');
                    const int shotDelay = s_settle > 2 ? s_settle - 2 : 0;
                    if (shotDelay == 0) Screenshot(name);
                    else Later(shotDelay, [name] { Screenshot(name); });
                }
                Next(step);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
    MenuWatcher s_watcher;

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        switch (a_msg->type) {
        case SKSE::MessagingInterface::kDataLoaded:
            logger::info("data loaded");
            logger::info("BENCH data_loaded_ms={:.0f}", SinceProcessStart());
            if (s_ioProbe) IoProbe::Log("data_loaded");
            RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(&s_watcher);
            // Skyrim VR without a worn headset may never report its main menu.
            Later(20, [] {
                if (s_menuSeen) return;
                s_menuSeen = true;
                logger::info("no main menu 20 s after the data loaded; opening the first cell anyway");
                Coc(0);
            });
            break;
        default:
            break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    InitLog();
    LoadSettings();
    std::string cells;
    for (const auto& c : s_cells) cells += (cells.empty() ? "" : ", ") + c;
    logger::info("harness: cells {}, settle {} s, watchdog {} s", cells, s_settle, s_watchdog);
    if (s_ioProbe)
        IoProbe::Install();
    if (s_mute)
        MuteSelf();
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(s_watchdog));
        logger::error("watchdog: closing the game");
        spdlog::default_logger()->flush();
        TerminateProcess(GetCurrentProcess(), 1);
    }).detach();
    return true;
}
