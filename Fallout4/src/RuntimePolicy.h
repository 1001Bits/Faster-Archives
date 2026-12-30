#pragma once

// The Fallout 4 runtimes Faster Archives offers repacking on. Game-independent
// for the tests.
//
// The decoder itself needs no per-runtime address: it finds inflate through
// RTTI (GameInflate.h) and checks every byte it patches. What can differ
// between builds is how the game drives inflate. For each runtime listed here
// the Ghidra Combined project shows the same two callers that read archive
// data (ReaderStream::StandardRead for general archives and the texture
// streamer's zlibStreamDetail::Inflate wrapper) and the same inflate entry.
//
// On a runtime that is not listed, archives already repacked are still
// decoded when those checks pass (otherwise the game could not read them),
// but nothing new is offered.

#include <cstdint>

namespace RuntimePolicy
{
[[nodiscard]] constexpr bool Verified(bool a_isVr, std::uint16_t a_major, std::uint16_t a_minor, std::uint16_t a_patch,
    std::uint16_t a_build = 0) noexcept
{
    const auto is = [&](std::uint16_t major, std::uint16_t minor, std::uint16_t patch) {
        return a_major == major && a_minor == minor && a_patch == patch && a_build == 0;
    };
    if (a_isVr)
        return is(1, 2, 72);
    return is(1, 10, 163) ||  // "Old Gen"
           is(1, 10, 984) ||  // "Next Gen"
           is(1, 11, 191) ||  // Anniversary Edition
           is(1, 11, 221) || is(1, 11, 240);
}
}  // namespace RuntimePolicy
