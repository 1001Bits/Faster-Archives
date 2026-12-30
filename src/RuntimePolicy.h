#pragma once

// One DLL for every Skyrim runtime whose CompressedArchiveStream layout and
// vtable have been checked in the disassembly. An unknown runtime gets no
// hooks and no repack offer: repacked archives still load there, decoded by
// the game on one core. Game-independent for the tests.

#include <cstddef>
#include <cstdint>
#include <optional>

namespace RuntimePolicy
{
// BSResource::CompressedArchiveStream members the hooks read or write.
// totalSize is at +0x08 on every runtime.
struct Layout
{
    std::size_t flags;        // StreamBase flags; kDecoding (0x10) while open
    std::size_t startOffset;  // entry offset in the archive
    std::size_t served;       // decoded bytes handed out so far
};

inline constexpr Layout kSE{ 0x0C, 0x18, 0x30 };  // SE 1.5.97, AE 1.6.640, VR 1.4.15
inline constexpr Layout kAE{ 0x10, 0x20, 0x38 };  // AE 1.6.1170, 1.6.1179 (GOG), 1.7.104

// The hooked slots (0, 1, 2, 5, 6, 8) of every listed runtime were compared
// instruction by instruction in the Ghidra Combined project. 1.6.1170, GOG
// 1.6.1179 and 1.7.104 are identical; VR matches SE. 1.6.640 was compiled
// differently but still uses the SE offsets, so "1.6 means AE" is wrong here.
[[nodiscard]] constexpr std::optional<Layout> Verified(
    bool a_isVr,
    std::uint16_t a_major,
    std::uint16_t a_minor,
    std::uint16_t a_patch,
    std::uint16_t a_build = 0) noexcept
{
    const auto is = [&](std::uint16_t major, std::uint16_t minor, std::uint16_t patch) {
        return a_major == major && a_minor == minor && a_patch == patch && a_build == 0;
    };
    if (a_isVr)
        return is(1, 4, 15) ? std::optional{ kSE } : std::nullopt;
    if (is(1, 5, 97) || is(1, 6, 640))
        return kSE;
    if (is(1, 6, 1170) || is(1, 6, 1179) || is(1, 7, 104))
        return kAE;
    return std::nullopt;
}

// RVAs of the vtables of BSResource::CompressedArchiveStream (hooked) and
// ArchiveStream (watched for Faster File Copy) in each runtime's executable,
// found in the Ghidra Combined project through their RTTI type descriptors.
// The plugin checks those RTTI names again before it touches anything.
struct Vtables
{
    std::uint32_t compressed;
    std::uint32_t archive;
};

[[nodiscard]] constexpr std::optional<Vtables> VtablesOf(
    bool a_isVr,
    std::uint16_t a_major,
    std::uint16_t a_minor,
    std::uint16_t a_patch,
    std::uint16_t a_build = 0) noexcept
{
    const auto is = [&](std::uint16_t major, std::uint16_t minor, std::uint16_t patch) {
        return a_major == major && a_minor == minor && a_patch == patch && a_build == 0;
    };
    if (a_isVr)
        return is(1, 4, 15) ? std::optional<Vtables>{ { 0x17EC388, 0x17EC318 } } : std::nullopt;
    if (is(1, 5, 97)) return Vtables{ 0x17624D0, 0x1762460 };
    if (is(1, 6, 640)) return Vtables{ 0x18539A8, 0x1853938 };
    if (is(1, 6, 1170)) return Vtables{ 0x19A8958, 0x19A88E8 };
    if (is(1, 6, 1179)) return Vtables{ 0x19A9BF8, 0x19A9B88 };  // GOG
    if (is(1, 7, 104)) return Vtables{ 0x1A43CF8, 0x1A43C88 };
    return std::nullopt;
}
}  // namespace RuntimePolicy
