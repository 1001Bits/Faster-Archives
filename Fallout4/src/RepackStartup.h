#pragma once

// Start-up flow around repacked archives: restore when asked to, finish an
// interrupted repack, offer to repack what is still in zlib form.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace RepackStartup
{
// F4SEPlugin_Load, before the game opens any archive. Offering closes the
// game and hands over to the repack tool, which starts the game again when
// it is done (F4SE's loader gives plugin loading only about 90 seconds, so no
// dialog may run here). a_offer is false when this runtime is not one the
// decoder was checked on, or the decoder cannot be installed: restores still
// run, nothing is offered.
// a_previousLog: when the previous start's log was last written; a tool run
// after it is copied into this log.
void OnLoad(const std::filesystem::path& a_dataDir, bool a_offer,
    std::optional<std::filesystem::file_time_type> a_previousLog);

// Repacked archives OnLoad found in the load order (in Data, the MO2 mod or
// the Vortex mod): the game needs the decoder for them.
[[nodiscard]] std::size_t RepackedInUse();

// A message shown once per a_id (remembered in FasterArchives.ini, [Notices]),
// for setups where Faster Archives would otherwise do nothing without a word.
// Shown on top of the game while it starts; the game does not wait for it.
void NoticeOnce(const std::wstring& a_id, const std::wstring& a_text);

// Where the player finds the log, for the one-time messages.
[[nodiscard]] std::wstring LogHint();
}  // namespace RepackStartup
