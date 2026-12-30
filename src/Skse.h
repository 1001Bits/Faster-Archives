#pragma once

// The parts of SKSE's plugin interface Faster Archives uses, declared with the
// layout SKSE64 and SKSEVR pass to plugins (their PluginAPI.h).
//
// SKSE64 2.2 (AE) reads SKSEPlugin_Version and calls SKSEPlugin_Load; SKSE64
// 2.0 (SE 1.5.97) and SKSEVR call SKSEPlugin_Query first. One DLL exports all three.

#include <cstdint>

namespace Skse
{
using PluginHandle = std::uint32_t;

// SKSEInterface: later SKSE builds append members, none of which are used.
struct Interface
{
    std::uint32_t skseVersion;     // packed, see Unpack
    std::uint32_t runtimeVersion;  // packed
    std::uint32_t editorVersion;
    std::uint32_t isEditor;
    void* (*QueryInterface)(std::uint32_t a_id);
    PluginHandle (*GetPluginHandle)();
    std::uint32_t (*GetReleaseIndex)();
};

inline constexpr std::uint32_t kMessagingInterface = 5;

struct Message
{
    const char* sender;
    std::uint32_t type;
    std::uint32_t dataLen;
    void* data;
};

// SKSEMessagingInterface: Dispatch and GetEventDispatcher follow; not used.
struct MessagingInterface
{
    enum : std::uint32_t
    {
        kPostLoad = 0,
        kPostPostLoad = 1,
        kPreLoadGame = 2,
        kPostLoadGame = 3,
        kSaveGame = 4,
        kDeleteGame = 5,
        kInputLoaded = 6,
        kNewGame = 7,
        kDataLoaded = 8,
    };

    std::uint32_t interfaceVersion;
    bool (*RegisterListener)(PluginHandle a_listener, const char* a_sender, void (*a_handler)(Message*));
};

// Filled in by SKSEPlugin_Query (SE 1.5.97 and VR).
struct PluginInfo
{
    std::uint32_t infoVersion;  // 1
    const char* name;
    std::uint32_t version;
};

// Exported as SKSEPlugin_Version (AE).
struct PluginVersionData
{
    std::uint32_t dataVersion;  // 1
    std::uint32_t pluginVersion;
    char name[256];
    char author[256];
    char supportEmail[252];
    std::uint32_t versionIndependenceEx;
    std::uint32_t versionIndependence;
    std::uint32_t compatibleVersions[16];  // zero-terminated; ignored with a versionIndependence flag
    std::uint32_t seVersionRequired;
};
static_assert(sizeof(PluginVersionData) == 0x350);

// versionIndependence: Signatures means "finds its addresses itself and runs on
// any runtime"; Faster Archives checks the runtime and the vtable's RTTI name
// itself and stays off on any it was not checked against.
inline constexpr std::uint32_t kVersionIndependentSignatures = 1u << 1;
// versionIndependenceEx: uses none of the structs SKSE changed in 1.6.629.
inline constexpr std::uint32_t kVersionIndependentExNoStructUse = 1u << 0;

[[nodiscard]] constexpr std::uint32_t Pack(std::uint32_t a_major, std::uint32_t a_minor, std::uint32_t a_build,
    std::uint32_t a_sub = 0) noexcept
{
    return (a_major << 24) | ((a_minor & 0xFF) << 16) | ((a_build & 0xFFF) << 4) | (a_sub & 0xF);
}

struct Version
{
    std::uint32_t major, minor, build, sub;
};

[[nodiscard]] constexpr Version Unpack(std::uint32_t a_packed) noexcept
{
    return { a_packed >> 24, (a_packed >> 16) & 0xFF, (a_packed >> 4) & 0xFFF, a_packed & 0xF };
}
}  // namespace Skse
