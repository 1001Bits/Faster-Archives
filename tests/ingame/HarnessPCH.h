#pragma once

// The in-game test harness is built on CommonLibSSE NG; the plugin is not.

#define NOMMNOSOUND
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

#include <Windows.h>

using namespace std::literals;

namespace logger = SKSE::log;

#include <cstdint>
#include <mutex>
#include <atomic>
#include <thread>
#include <vector>
#include <algorithm>
