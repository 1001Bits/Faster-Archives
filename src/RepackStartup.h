#pragma once

// Start-up flow around repacked archives: offer the repack, keep track of
// what the parallel decoder does.

#include <filesystem>
#include <optional>
#include <string>

namespace RepackStartup
{
// SKSEPluginLoad, before the game opens any archive: restore when asked to,
// finish an interrupted repack, offer to repack what still decodes on one
// core. Offering closes the game and hands over to the repack tool, which
// starts the game again when it is done. a_offer is false on a runtime the
// decoder does not support: restores still run, nothing is offered.
// a_previousLog: when the previous start's log was last written; a tool run
// after it is copied into this log.
void OnLoad(const std::filesystem::path& a_dataDir, bool a_offer,
    std::optional<std::filesystem::file_time_type> a_previousLog);

// A message shown once per a_id (remembered in FasterArchives.ini, [Notices]),
// for setups where Faster Archives would otherwise do nothing without a word.
// Shown on top of the game while it starts; the game does not wait for it.
void NoticeOnce(const std::wstring& a_id, const std::wstring& a_text);

// kPostLoad, after every plugin's Load: note how other decompression plugins
// share the work.
void OnPostLoad();

// One log line with what the decoder did so far.
void LogSummary(const char* a_when);

// kPostPostLoad / kDataLoaded: check that DoRead still leads to the decoder
// after every plugin had its turn.
void OnPostPostLoad();
void OnDataLoaded();

// kPreLoadGame / kPostLoadGame: time each save load and log what the decoder
// did during it.
void OnPreLoadGame();
void OnPostLoadGame();
}  // namespace RepackStartup
