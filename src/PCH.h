#pragma once

#define NOMMNOSOUND
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <Windows.h>

#include <spdlog/spdlog.h>

using namespace std::literals;

// The plugin's log (FasterArchives.log, see main.cpp).
namespace logger
{
using spdlog::critical;
using spdlog::error;
using spdlog::info;
using spdlog::warn;
}

#define DLLEXPORT __declspec(dllexport)

#include <cstdint>
#include <mutex>
#include <atomic>
#include <thread>
#include <vector>
#include <algorithm>
