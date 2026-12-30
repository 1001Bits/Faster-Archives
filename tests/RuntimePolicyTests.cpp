// The runtimes the hooks may touch and the member offsets each one gets.
// Everything else, including near misses, must stay off.

#include "RuntimePolicy.h"

#include <cstdio>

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

bool Same(const RuntimePolicy::Layout& a, const RuntimePolicy::Layout& b)
{
    return a.flags == b.flags && a.startOffset == b.startOffset && a.served == b.served;
}

bool Gets(bool a_vr, unsigned a_major, unsigned a_minor, unsigned a_patch, const RuntimePolicy::Layout& a_layout)
{
    const auto l = RuntimePolicy::Verified(a_vr, static_cast<std::uint16_t>(a_major), static_cast<std::uint16_t>(a_minor),
        static_cast<std::uint16_t>(a_patch));
    return l && Same(*l, a_layout);
}

bool Off(bool a_vr, unsigned a_major, unsigned a_minor, unsigned a_patch, unsigned a_build = 0)
{
    const auto major = static_cast<std::uint16_t>(a_major), minor = static_cast<std::uint16_t>(a_minor),
               patch = static_cast<std::uint16_t>(a_patch), build = static_cast<std::uint16_t>(a_build);
    return !RuntimePolicy::Verified(a_vr, major, minor, patch, build) &&
           !RuntimePolicy::VtablesOf(a_vr, major, minor, patch, build);
}

// The vtable RVAs found in the Ghidra Combined project; ArchiveStream's vtable
// sits 0x70 before CompressedArchiveStream's in every build.
bool Vtables(bool a_vr, unsigned a_major, unsigned a_minor, unsigned a_patch, std::uint32_t a_compressed)
{
    const auto v = RuntimePolicy::VtablesOf(a_vr, static_cast<std::uint16_t>(a_major),
        static_cast<std::uint16_t>(a_minor), static_cast<std::uint16_t>(a_patch));
    return v && v->compressed == a_compressed && v->archive == a_compressed - 0x70;
}
}  // namespace

static_assert(RuntimePolicy::Verified(false, 1, 7, 104)->served == 0x38);
static_assert(RuntimePolicy::Verified(false, 1, 6, 640)->served == 0x30);
static_assert(!RuntimePolicy::Verified(false, 1, 7, 105));

int main()
{
    using RuntimePolicy::kAE;
    using RuntimePolicy::kSE;

    CHECK(Gets(false, 1, 5, 97, kSE));
    CHECK(Gets(false, 1, 6, 640, kSE));  // still the SE layout
    CHECK(Gets(false, 1, 6, 1170, kAE));
    CHECK(Gets(false, 1, 6, 1179, kAE));  // GOG
    CHECK(Gets(false, 1, 7, 104, kAE));
    CHECK(Gets(true, 1, 4, 15, kSE));

    CHECK(Vtables(false, 1, 5, 97, 0x17624D0));
    CHECK(Vtables(false, 1, 6, 640, 0x18539A8));
    CHECK(Vtables(false, 1, 6, 1170, 0x19A8958));
    CHECK(Vtables(false, 1, 6, 1179, 0x19A9BF8));
    CHECK(Vtables(false, 1, 7, 104, 0x1A43CF8));
    CHECK(Vtables(true, 1, 4, 15, 0x17EC388));

    // Not checked: older and in-between AE builds, later 1.7 builds, other VR.
    CHECK(Off(false, 1, 5, 80));
    CHECK(Off(false, 1, 6, 353));
    CHECK(Off(false, 1, 6, 659));
    CHECK(Off(false, 1, 6, 1130));
    CHECK(Off(false, 1, 7, 99));
    CHECK(Off(false, 1, 7, 105));
    CHECK(Off(false, 1, 8, 0));
    CHECK(Off(true, 1, 4, 14));
    CHECK(Off(true, 1, 5, 97));   // VR flag with an SE version number
    CHECK(Off(false, 1, 4, 15));  // VR version number without the VR flag
    CHECK(Off(false, 1, 7, 104, 1));  // the build number counts too

    if (!g_failed) std::printf("RuntimePolicy: all checks passed\n");
    return g_failed ? 1 : 0;
}
