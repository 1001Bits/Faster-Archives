#pragma once

// The LZ4 decoder over the game's zlib inflate (Lz4Hook), found through RTTI
// (GameInflate). Repacked archives store each compressed entry as an LZ4
// frame; the game keeps calling inflate exactly as before and every LZ4 frame
// is decoded by Faster Archives, everything else by zlib (or whichever plugin
// replaced it).

#include <cstddef>
#include <string>

namespace Decoder
{
inline constexpr const char* kVersion = FA_VERSION;

// F4SEPlugin_Load: finds inflate and checks that the decoder can be installed
// on it as it is now. Empty when it can; otherwise why not.
[[nodiscard]] std::string Prepare();

// kPostLoad, after every plugin's Load: installs the decoder over the final
// inflate entry, in front of any plugin that hooked it while loading.
// a_repackedArchives: repacked archives in the load order; when the decoder
// cannot be installed and there are any, the player is told and offered to
// quit (the game cannot read them).
void Install(std::size_t a_repackedArchives);

// kPostPostLoad / kGameDataReady / kPreLoadGame: a plugin that redirected
// inflate after us gets our hook put in front of it again; anything we cannot
// follow is reported.
void Check(const char* a_when);

// One log line with what the decoder did so far (and at exit the zlib callers).
void LogSummary(const char* a_when);

// kPreLoadGame / kPostLoadGame: times each save load and logs what the decoder
// did during it.
void OnPreLoadGame();
void OnPostLoadGame();

// With bEnableLogging: a summary every 10 s while the decoder is busy.
void StartProgressLog();
}  // namespace Decoder
