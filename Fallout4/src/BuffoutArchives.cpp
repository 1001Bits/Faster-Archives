#include "PCH.h"

#include "BuffoutArchives.h"

#include "RepackStartup.h"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace BuffoutArchives
{
namespace
{
// Buffout4.dll 1.28.6 (Nexus mod 47359, file 284106), image offsets.
constexpr std::uintptr_t kCallSite = 0xD8778;    // bsa chunk::decompress_into_zlib: call uncompress
constexpr std::uintptr_t kCallBytesAt = 0xD8771;
// mov rcx,[rbx]; mov [rsp+20h],eax; call uncompress; test eax,eax; jnz (throw compression_error)
constexpr std::uint8_t kCallBytes[] = { 0x48, 0x8B, 0x0B, 0x89, 0x44, 0x24, 0x20, 0xE8, 0xA3, 0xE5, 0x07, 0x00, 0x85, 0xC0,
    0x75, 0x2B };
constexpr std::uintptr_t kUncompress = 0x156D20;  // zlib 1.2.13 uncompress
constexpr std::uint8_t kUncompressBytes[] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00 };

using UncompressFn = int (*)(unsigned char*, unsigned long*, const unsigned char*, unsigned long);
UncompressFn g_uncompress = nullptr;
std::atomic<std::size_t> g_decoded{ 0 };
std::atomic<std::size_t> g_failed{ 0 };
bool g_done = false;

// Stands in for zlib's uncompress at Buffout's one call: LZ4 frames are
// decoded here, everything else goes to Buffout's own zlib as before.
int Uncompress(unsigned char* a_dest, unsigned long* a_destLen, const unsigned char* a_source, unsigned long a_sourceLen)
{
    if (!IsFrame(a_source, a_sourceLen))
        return g_uncompress(a_dest, a_destLen, a_source, a_sourceLen);
    const int result = DecodeFrame(a_dest, a_destLen, a_source, a_sourceLen);
    (result == 0 ? g_decoded : g_failed).fetch_add(1, std::memory_order_relaxed);
    return result;
}

// Executable memory within reach of a rel32 call from a_near.
std::uint8_t* AllocNear(std::uintptr_t a_near, std::size_t a_size)
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity;
    constexpr std::uintptr_t kRange = 0x7FF00000;
    const std::uintptr_t lo = a_near > kRange ? a_near - kRange : gran;
    const std::uintptr_t hi = a_near + kRange;
    for (int dir = 0; dir < 2; ++dir) {
        for (std::uintptr_t addr = (a_near / gran) * gran; dir == 0 ? addr > lo : addr < hi;
             addr = dir == 0 ? addr - gran : addr + gran) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) || mbi.State != MEM_FREE)
                continue;
            if (auto* p = static_cast<std::uint8_t*>(
                    VirtualAlloc(reinterpret_cast<void*>(addr), a_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
                return p;
        }
    }
    return nullptr;
}

// Buffout 1.28.x keeps its settings in Buffout4\config.toml beside its DLL.
bool ArchiveLimitOn(HMODULE a_module)
{
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(a_module, path, MAX_PATH))
        return false;
    std::ifstream in(std::filesystem::path(path).parent_path() / L"Buffout4" / L"config.toml");
    for (std::string line; std::getline(in, line);) {
        const auto key = line.find_first_not_of(" \t");
        if (key == std::string::npos || line.compare(key, 12, "ArchiveLimit") != 0)
            continue;
        const auto eq = line.find('=', key);
        return eq != std::string::npos && line.find("true", eq) != std::string::npos &&
               line.find("true", eq) < line.find('#', eq);
    }
    return false;
}
}  // namespace

std::size_t Decoded() noexcept { return g_decoded.load(std::memory_order_relaxed); }
std::size_t Failed() noexcept { return g_failed.load(std::memory_order_relaxed); }

void Install(std::size_t a_repacked)
{
    if (g_done)
        return;
    const HMODULE module = GetModuleHandleW(L"Buffout4.dll");
    if (!module)
        return;
    g_done = true;
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const std::uintptr_t size = nt->OptionalHeader.SizeOfImage;
    const bool known = size > kUncompress + sizeof(kUncompressBytes) &&
                       std::memcmp(reinterpret_cast<const void*>(base + kCallBytesAt), kCallBytes, sizeof(kCallBytes)) == 0 &&
                       std::memcmp(reinterpret_cast<const void*>(base + kUncompress), kUncompressBytes, sizeof(kUncompressBytes)) == 0;
    const bool limitOn = ArchiveLimitOn(module);
    if (!known) {
        // Buffout 4 NG and later builds have no archive reader of their own.
        if (!limitOn)
            return;
        logger::warn("Buffout 4 reads archives itself (ArchiveLimit = true), and this build of it is not the 1.28.6 that "
                     "Faster Archives can teach LZ4; it cannot read repacked archives");
        if (a_repacked)
            RepackStartup::NoticeOnce(L"BuffoutArchiveLimit",
                L"Buffout 4's ArchiveLimit setting is on. With it, Buffout 4 reads the game's archives itself, and this "
                L"build of Buffout 4 cannot read repacked archives: the game may crash at startup.\n\nSet ArchiveLimit = "
                L"false in Data\\F4SE\\Plugins\\Buffout4\\config.toml (its default), or use Buffout 4 1.28.6.\n\n" +
                    RepackStartup::LogHint());
        return;
    }

    auto* stub = AllocNear(base + kCallSite, 16);
    if (!stub) {
        logger::error("Buffout 4 1.28.6 found, but no memory near it for the redirect; its archive reader (ArchiveLimit) "
                      "cannot read repacked archives");
        return;
    }
    stub[0] = 0xFF;  // jmp qword ptr [rip+0]
    stub[1] = 0x25;
    std::memset(stub + 2, 0, 4);
    const auto target = reinterpret_cast<std::uintptr_t>(&Uncompress);
    std::memcpy(stub + 6, &target, sizeof(target));
    DWORD old = 0;
    VirtualProtect(stub, 16, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stub, 16);

    g_uncompress = reinterpret_cast<UncompressFn>(base + kUncompress);
    const auto rel = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(stub)) -
                     static_cast<std::int64_t>(base + kCallSite + 5);
    const auto rel32 = static_cast<std::int32_t>(rel);
    auto* call = reinterpret_cast<std::uint8_t*>(base + kCallSite);
    if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old)) {
        logger::error("Buffout 4 1.28.6 found, but its code could not be changed; its archive reader (ArchiveLimit) "
                      "cannot read repacked archives");
        return;
    }
    std::memcpy(call + 1, &rel32, sizeof(rel32));
    DWORD ignored = 0;
    VirtualProtect(call + 1, 4, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
}
}  // namespace BuffoutArchives
