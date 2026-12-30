#include "F4se.h"
#include "GameInflate.h"
#include "Lz4Hook.h"
#include "RuntimePolicy.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace
{
bool g_failed = false;
void Check(bool a_ok, const char* a_expr, int a_line)
{
    if (a_ok) return;
    g_failed = true;
    std::fprintf(stderr, "CHECK failed at line %d: %s\n", a_line, a_expr);
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

std::vector<std::wstring> Split(const std::wstring& a_list)
{
    std::vector<std::wstring> out;
    for (std::size_t at = 0; at <= a_list.size();) {
        auto end = a_list.find(L';', at);
        if (end == std::wstring::npos) end = a_list.size();
        if (end > at) out.push_back(a_list.substr(at, end - at));
        at = end + 1;
    }
    return out;
}
}  // namespace

int main()
{
    using RuntimePolicy::Verified;
    // Every runtime checked in the Ghidra Combined project.
    CHECK(Verified(false, 1, 10, 163));
    CHECK(Verified(false, 1, 10, 984));
    CHECK(Verified(false, 1, 11, 191));
    CHECK(Verified(false, 1, 11, 221));
    CHECK(Verified(false, 1, 11, 240));
    CHECK(Verified(true, 1, 2, 72));
    // Nothing else: older or newer builds, VR numbers on the flat game, a fourth version part.
    CHECK(!Verified(false, 1, 10, 162));
    CHECK(!Verified(false, 1, 10, 980));
    CHECK(!Verified(false, 1, 11, 241));
    CHECK(!Verified(false, 1, 12, 0));
    CHECK(!Verified(false, 1, 2, 72));
    CHECK(!Verified(true, 1, 10, 163));
    CHECK(!Verified(false, 1, 10, 163, 1));

    // F4SE's packed versions.
    CHECK(F4se::Pack(1, 10, 163) == 0x010A0A30u);
    const auto v = F4se::Unpack(F4se::Pack(0, 7, 9));
    CHECK(v.major == 0 && v.minor == 7 && v.build == 9 && v.sub == 0);
    CHECK(F4se::AtLeast(v, 0, 7, 1) && !F4se::AtLeast(F4se::Unpack(F4se::Pack(0, 6, 23)), 0, 7, 1));
    CHECK(F4se::AtLeast(F4se::Unpack(F4se::Pack(1, 0, 0)), 0, 7, 1));

    // Our own executable has no zlibStreamDetail: found nothing, and says why.
    {
        const auto r = GameInflate::Locate(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
        CHECK(!r.inflate && !r.problem.empty());
    }

    // The game executables named in FA_TEST_GAME_EXES (';'-separated): inflate is
    // found the way the plugin finds it, and the hook accepts its entry.
    if (const wchar_t* list = _wgetenv(L"FA_TEST_GAME_EXES")) {
        for (const auto& exe : Split(list)) {
            const auto module = LoadLibraryExW(exe.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
            CHECK(module != nullptr);
            if (!module) continue;
            const auto r = GameInflate::Locate(reinterpret_cast<std::uintptr_t>(module));
            CHECK(r.inflate != 0);
            CHECK(r.inflate && Lz4Hook::CheckEntry(r.inflate).empty());
            std::wprintf(L"  %ls: vtable +%llX, Inflate +%llX, inflate +%llX%ls\n", exe.c_str(),
                static_cast<unsigned long long>(r.vtable ? r.vtable - reinterpret_cast<std::uintptr_t>(module) : 0),
                static_cast<unsigned long long>(r.wrapper ? r.wrapper - reinterpret_cast<std::uintptr_t>(module) : 0),
                static_cast<unsigned long long>(r.inflate ? r.inflate - reinterpret_cast<std::uintptr_t>(module) : 0),
                r.problem.empty() ? L"" : (L" (" + std::wstring(r.problem.begin(), r.problem.end()) + L")").c_str());
            FreeLibrary(module);
        }
    } else {
        std::printf("  FA_TEST_GAME_EXES not set: the game executables were not checked\n");
    }

    if (!g_failed) std::printf("RuntimePolicy: all checks passed\n");
    return g_failed ? 1 : 0;
}
