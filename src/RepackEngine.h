#pragma once

// Whole-archive conversion of a BSA's large LZ4 entries to independent 64 KiB
// blocks. Game-independent; used by the repack tool, its first-start dialog
// and the tests.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Repack
{
struct Stats
{
    std::uint64_t entries{ 0 };    // stored blobs (records sharing data counted once)
    std::uint64_t converted{ 0 };  // re-encoded in independent blocks
    std::uint64_t copied{ 0 };     // kept byte for byte: small, already parallel, or never compressed
    // Could be re-encoded but kept in Bethesda's form, so the archive stays
    // within the size Skyrim reads reliably (not counted in converted).
    std::uint64_t kept{ 0 };
    std::uint64_t inFileBytes{ 0 };
    std::uint64_t outFileBytes{ 0 };
    // Set with an error that lies in the archive itself (its contents, or the
    // size limit): every later try fails the same way until the archive
    // changes. Not set for I/O errors, a full disk or a cancellation.
    bool permanent{ false };
};

// a_done/a_total are stored bytes processed so far / in the archive.
using Progress = std::function<void(std::uint64_t a_done, std::uint64_t a_total)>;

// The repacker's frame for a_raw: independent 64 KiB blocks, LZ4 HC level 9,
// content checksum, no content size (FLG 0x64, BD 0x40). Bethesda's own
// archives use independent 64 KiB frames too, so the game reads it without
// the plugin as well. 64 KiB blocks split a texture into enough pieces to keep
// every core busy, for 2-3% more disk space than 256 KiB. Empty on failure.
std::vector<std::uint8_t> EncodeFrame(const std::uint8_t* a_raw, std::size_t a_size);

// Writes the converted archive to a_dst (created or truncated) and flushes it
// to disk. a_src is only read. Every re-encoded entry is decoded again, by the
// standard LZ4 frame decoder (what the game runs) and by the plugin's parallel
// block decoder, and compared before anything is written. On failure or
// cancellation a_dst is removed. An empty a_dst converts and verifies every
// entry without writing anything (Stats::outFileBytes is the would-be size).
// An archive the re-encoding would push past 2 GiB (and past its own size)
// keeps Bethesda's bytes for some entries instead: the ones Bsa::Inspect
// samples are re-encoded first, so the result still reads as repacked, then
// the largest. It fails only when that cannot fit either.
// Returns an error message, empty on success.
std::string Convert(const std::filesystem::path& a_src, const std::filesystem::path& a_dst, unsigned a_threads,
    const Progress& a_progress = {}, const std::atomic<bool>* a_cancel = nullptr, Stats* a_stats = nullptr);

// Tests: the archive size limit in place of 2 GiB (0 restores it).
void SetSizeLimitForTests(std::uint64_t a_bytes);
}  // namespace Repack
