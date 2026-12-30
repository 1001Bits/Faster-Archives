#pragma once

// Inline redirect of the game's zlib inflate entry so LZ4-framed archive
// entries are decoded by Lz4Inflate and everything else continues unchanged.
//
// The entry is overwritten with one 5-byte jump to a stub allocated within
// +-2 GiB. Recognised entries:
//   - zlib 1.2.x inflate's original prologue (the first two position-
//     independent instructions, 9 bytes, are relocated into the trampoline);
//   - a jump left by a hook installed earlier (Faster Decompression, Addictol):
//     5-byte E9 rel32, 14-byte FF 25 [rip], or 12-byte mov rax, imm64 / jmp rax.
//     The jump is relocated, so its owner keeps receiving every zlib stream.
// Anything else is refused. Game-independent, so the tests run the real code.

#include <cstdint>
#include <string>
#include <vector>

namespace Lz4Hook
{
struct Stats
{
    std::uint64_t streams{ 0 };    // LZ4 frames started
    std::uint64_t completed{ 0 };  // ... and decoded to the end
    std::uint64_t errors{ 0 };     // damaged frames reported to the game as Z_DATA_ERROR
    std::uint64_t bytesIn{ 0 };
    std::uint64_t bytesOut{ 0 };
    std::uint64_t decodeNs{ 0 };
    // Results a caller may take as a failed or short read:
    std::uint64_t bufErrors{ 0 };     // Z_BUF_ERROR for an LZ4 stream (the texture streamer fails the read)
    std::uint64_t emptyCalls{ 0 };    // Z_OK after taking input but producing no output
    std::uint64_t zlibFailures{ 0 };  // calls passed on to zlib that it answered with an error
    std::uint64_t zlibNoInput{ 0 };   // fresh zlib streams called without input (Z_BUF_ERROR)
    std::uint64_t zlibBytesOut{ 0 };  // output of the calls passed on to zlib: the share LZ4 does not cover
    std::uint64_t zlibCalls{ 0 };
    std::uint64_t batches{ 0 };     // calls that decoded several LZ4 blocks on several CPU threads
    std::uint64_t batchBytes{ 0 };  // ... and their output, part of bytesOut
    std::uint64_t lz4fCalls{ 0 };   // LZ4 calls that could not decode whole blocks directly
};

// zlib work passed on, by the game function that called inflate.
struct CallerStat
{
    std::string site;  // module+offset of the call's return address
    std::uint64_t bytes{ 0 };
    std::uint64_t calls{ 0 };
};
// The callers with the most zlib output, largest first.
[[nodiscard]] std::vector<CallerStat> TopZlibCallers(std::size_t a_max);

// Receives one line per unusual result, naming the game function that called
// inflate as module+offset; at most a few per kind and session.
using ReportFn = void (*)(const char* a_line);
void SetReporter(ReportFn a_fn) noexcept;

inline constexpr int kMaxHooks = 8;  // the game has one inflate; Reclaim takes another slot per takeover

// Returns an error message, empty on success. Several distinct entries may be
// hooked (up to kMaxHooks); hooking the same address twice is refused.
std::string Install(std::uintptr_t a_inflate);

// The same entry checks as Install(), without changing anything. Empty when
// Install() would accept the entry as it is now.
std::string CheckEntry(std::uintptr_t a_inflate);

[[nodiscard]] int InstalledCount() noexcept;

// For every installed entry another plugin has redirected since (its jump
// replaced ours), puts our hook in front of that jump again, so its code keeps
// receiving every zlib stream while LZ4 frames never reach it. Returns what
// was found and done; empty when nothing had changed.
[[nodiscard]] std::string Reclaim();

// Empty while every installed entry still jumps to our hook. Otherwise says
// where it leads now: a plugin that redirected inflate later, without passing
// calls on, would hand LZ4 frames to zlib.
[[nodiscard]] std::string VerifyEntries();
[[nodiscard]] Stats GetStats() noexcept;
}  // namespace Lz4Hook
