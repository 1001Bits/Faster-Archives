#pragma once

// Whole-archive conversion between the game's zlib entries and LZ4 frames.
// Game-independent; used by FasterArchivesTool.exe (repacking and restoring)
// and the tests.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace Repack
{
enum class Target
{
    kLz4,   // zlib entries -> LZ4 frames (LZ4 entries copied unchanged)
    kZlib,  // LZ4 entries -> zlib (zlib entries copied unchanged); restore without backups
};

struct Stats
{
    std::uint64_t entries{ 0 };
    std::uint64_t converted{ 0 };   // re-encoded to the target codec
    std::uint64_t storedRaw{ 0 };   // target codec could not shrink it: stored uncompressed
    std::uint64_t copied{ 0 };      // already in the target form, or never compressed
    std::uint64_t rawBytes{ 0 };    // unpacked size of every entry
    std::uint64_t inFileBytes{ 0 };
    std::uint64_t outFileBytes{ 0 };
    // Set with an error that lies in the archive itself (its tables or an
    // entry): every later try fails the same way until the archive changes.
    // Not set for I/O errors, a full disk or a cancellation.
    bool permanent{ false };
};

// a_done/a_total are unpacked bytes processed so far / in the archive.
using Progress = std::function<void(std::uint64_t a_done, std::uint64_t a_total)>;

// Writes the converted archive to a_dst (created or truncated) and flushes it
// to disk. a_src is only read. Every re-encoded entry is decoded again and
// compared before anything is written; LZ4 output is decoded through the
// plugin's own decoder in the archive reader's 64 KiB slices. On failure or
// cancellation a_dst is removed. An empty a_dst converts and verifies every
// entry without writing anything (Stats::outFileBytes is the would-be size).
// Returns an error message, empty on success.
std::string Convert(const std::filesystem::path& a_src, const std::filesystem::path& a_dst,
    Target a_target, unsigned a_threads, const Progress& a_progress = {},
    const std::atomic<bool>* a_cancel = nullptr, Stats* a_stats = nullptr);
}  // namespace Repack
