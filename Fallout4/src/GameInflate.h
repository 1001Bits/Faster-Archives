#pragma once

// Finds the game's zlib inflate without the Address Library or a per-runtime
// address: through the RTTI of BSTextureStreamer::zlibStreamDetail, whose
// Inflate method (vtable slot 12) is, on every Fallout 4 runtime, the same
// small wrapper around the call:
//
//   sub rsp, 28h; add rcx, 10h; mov edx, 2 (Z_SYNC_FLUSH); call inflate;
//   cmp eax, 2; setb al; add rsp, 28h; ret
//
// RTTI name -> type descriptor -> complete object locator -> vtable -> slot
// 12 -> call target. Every step is checked; anything unexpected gives 0.
// Works on any mapped PE image, so the tests run it on the game executables.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace GameInflate
{
inline constexpr std::string_view kDetailRtti = ".?AVzlibStreamDetail@BSTextureStreamer@@";
inline constexpr std::size_t kInflateSlot = 12;
inline constexpr std::size_t kWrapperBytes = 29;

struct Section
{
    std::uintptr_t begin{ 0 }, end{ 0 };
    bool code{ false };
};

struct Image
{
    std::uintptr_t base{ 0 }, end{ 0 };
    Section sections[32]{};
    std::size_t count{ 0 };

    [[nodiscard]] const Section* SectionOf(std::uintptr_t a_address, std::size_t a_bytes) const noexcept
    {
        for (std::size_t i = 0; i < count; ++i)
            if (a_address >= sections[i].begin && a_address <= sections[i].end && a_bytes <= sections[i].end - a_address)
                return &sections[i];
        return nullptr;
    }
};

// The readable sections of the image mapped at a_base.
[[nodiscard]] inline Image Map(std::uintptr_t a_base) noexcept
{
    Image img;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
    if (!a_base || dos->e_magic != IMAGE_DOS_SIGNATURE)
        return img;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return img;
    img.base = a_base;
    img.end = a_base + nt->OptionalHeader.SizeOfImage;
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && img.count < std::size(img.sections); ++i, ++section) {
        if (!(section->Characteristics & IMAGE_SCN_MEM_READ) || section->Misc.VirtualSize == 0)
            continue;
        // Only the bytes the file provides: the rest of a section (the game's
        // large zero-filled .data tail) holds nothing to find, and reading it
        // would commit that memory.
        const DWORD size = (std::min)(section->Misc.VirtualSize, section->SizeOfRawData);
        if (size == 0)
            continue;
        auto& s = img.sections[img.count++];
        s.begin = a_base + section->VirtualAddress;
        s.end = s.begin + size;
        s.code = (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    }
    return img;
}

namespace detail
{
template <class T>
[[nodiscard]] T Read(std::uintptr_t a_at) noexcept
{
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a_at), sizeof(T));
    return v;
}

// Positions of a_needle in the image's data sections, stepping by a_align.
template <class Fn>
void Find(const Image& a_img, const void* a_needle, std::size_t a_size, std::size_t a_align, Fn&& a_fn)
{
    for (std::size_t i = 0; i < a_img.count; ++i) {
        const auto& s = a_img.sections[i];
        if (s.code || s.end - s.begin < a_size)
            continue;
        const auto first = (s.begin + a_align - 1) / a_align * a_align;
        for (std::uintptr_t at = first; at + a_size <= s.end; at += a_align) {
            if (std::memcmp(reinterpret_cast<const void*>(at), a_needle, a_size) == 0 && !a_fn(at))
                return;
        }
    }
}
}  // namespace detail

// The vtable of the class with RTTI name a_name; 0 when there is not exactly one.
[[nodiscard]] inline std::uintptr_t VtableOf(const Image& a_img, std::string_view a_name)
{
    std::uintptr_t vtable = 0;
    int vtables = 0;
    const std::string needle = std::string(a_name) + '\0';  // the whole name, not a longer one starting with it
    detail::Find(a_img, needle.data(), needle.size(), 1, [&](std::uintptr_t a_text) {
        const auto descriptor = a_text - 0x10;  // the name follows the vtable pointer and spare pointer
        if (descriptor < a_img.base)
            return true;
        const auto descriptorRva = static_cast<std::uint32_t>(descriptor - a_img.base);
        // Complete object locator (x64): signature 1, offset 0, cd offset,
        // type descriptor RVA at +0x0C, hierarchy RVA, its own RVA at +0x14.
        detail::Find(a_img, &descriptorRva, sizeof(descriptorRva), 4, [&](std::uintptr_t a_field) {
            const auto locator = a_field - 0x0C;
            if (!a_img.SectionOf(locator, 0x18) || detail::Read<std::uint32_t>(locator) != 1 ||
                detail::Read<std::uint32_t>(locator + 4) != 0 ||
                detail::Read<std::uint32_t>(locator + 0x14) != static_cast<std::uint32_t>(locator - a_img.base))
                return true;
            const std::uint64_t locatorVa = locator;
            detail::Find(a_img, &locatorVa, sizeof(locatorVa), 8, [&](std::uintptr_t a_meta) {
                vtable = a_meta + 8;
                ++vtables;
                return true;
            });
            return true;
        });
        return true;
    });
    return vtables == 1 ? vtable : 0;
}

// The call target of zlibStreamDetail::Inflate's wrapper at a_wrapper; 0 when
// the bytes are not that wrapper.
[[nodiscard]] inline std::uintptr_t TargetOfWrapper(const Image& a_img, std::uintptr_t a_wrapper)
{
    static constexpr std::uint8_t prefix[] = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xC1, 0x10, 0xBA, 0x02, 0x00, 0x00, 0x00, 0xE8 };
    static constexpr std::uint8_t suffix[] = { 0x83, 0xF8, 0x02, 0x0F, 0x92, 0xC0, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
    static_assert(sizeof(prefix) + 4 + sizeof(suffix) == kWrapperBytes);
    const auto* code = a_img.SectionOf(a_wrapper, kWrapperBytes);
    if (!code || !code->code)
        return 0;
    const auto* p = reinterpret_cast<const std::uint8_t*>(a_wrapper);
    if (std::memcmp(p, prefix, sizeof(prefix)) != 0 || std::memcmp(p + sizeof(prefix) + 4, suffix, sizeof(suffix)) != 0)
        return 0;
    const auto rel = detail::Read<std::int32_t>(a_wrapper + sizeof(prefix));
    const auto target = a_wrapper + sizeof(prefix) + 4 + static_cast<std::intptr_t>(rel);
    const auto* targetSection = a_img.SectionOf(target, 16);
    if (!targetSection || !targetSection->code || (target & 0xF) != 0)
        return 0;
    return target;
}

struct Result
{
    std::uintptr_t inflate{ 0 };  // 0 when not found
    std::uintptr_t vtable{ 0 };
    std::uintptr_t wrapper{ 0 };
    std::string problem;          // why, when not found
};

[[nodiscard]] inline Result Locate(std::uintptr_t a_imageBase)
{
    Result r;
    const auto img = Map(a_imageBase);
    if (!img.base) {
        r.problem = "the game executable's headers could not be read";
        return r;
    }
    r.vtable = VtableOf(img, kDetailRtti);
    if (!r.vtable) {
        r.problem = "BSTextureStreamer::zlibStreamDetail was not found through its RTTI";
        return r;
    }
    if (!img.SectionOf(r.vtable, (kInflateSlot + 1) * sizeof(std::uintptr_t))) {
        r.problem = "the zlibStreamDetail vtable lies outside the executable";
        return r;
    }
    r.wrapper = detail::Read<std::uintptr_t>(r.vtable + kInflateSlot * sizeof(std::uintptr_t));
    r.inflate = TargetOfWrapper(img, r.wrapper);
    if (!r.inflate)
        r.problem = "zlibStreamDetail::Inflate is not the expected call to zlib's inflate (a different game build, or "
                    "another mod replaced it)";
    return r;
}
}  // namespace GameInflate
