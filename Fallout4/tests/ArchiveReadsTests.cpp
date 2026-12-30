// The game's archive reads through ArchiveReads, on real files: the bytes must always be what the file holds.
#include "ArchiveReads.h"
#include "Ba2Format.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

namespace
{
int g_failed = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        if (!(c)) {                                               \
            std::printf("%s(%d): %s\n", __FILE__, __LINE__, #c);  \
            ++g_failed;                                           \
        }                                                         \
    } while (0)

constexpr DWORD kGameFlags = 0x68000000;  // OVERLAPPED | NO_BUFFERING | SEQUENTIAL_SCAN, as the game opens archives
constexpr std::uint64_t kPiece = 64 * 1024;
constexpr DWORD kBad = 0xFFFFFFFF;

namespace fs = std::filesystem;

fs::path Dir()
{
    static const fs::path dir = [] {
        auto d = fs::temp_directory_path() / L"FasterArchivesReadsTest";
        fs::create_directories(d);
        return d;
    }();
    return dir;
}

std::vector<std::uint8_t> Noise(std::size_t a_size, unsigned a_seed)
{
    std::vector<std::uint8_t> v(a_size);
    std::mt19937 rng(a_seed);
    for (std::size_t i = 0; i < a_size; i += 4) {
        const auto r = rng();
        std::memcpy(v.data() + i, &r, (std::min)(a_size - i, std::size_t{ 4 }));
    }
    return v;
}

void Put(std::vector<std::uint8_t>& a_v, const void* a_p, std::size_t a_n)
{
    const auto* p = static_cast<const std::uint8_t*>(a_p);
    a_v.insert(a_v.end(), p, p + a_n);
}

// A DX10 archive: one texture per chunk, chunks one after the other right behind the records, then names.
std::vector<std::uint8_t> MakeDx10(const std::vector<std::uint32_t>& a_chunks, unsigned a_seed)
{
    std::vector<std::uint8_t> out;
    Ba2::Header h{};
    std::memcpy(h.magic, "BTDX", 4);
    h.version = 1;
    std::memcpy(h.type, "DX10", 4);
    h.fileCount = static_cast<std::uint32_t>(a_chunks.size());
    std::uint64_t data = sizeof(h) + a_chunks.size() * (sizeof(Ba2::Dx10Record) + sizeof(Ba2::Dx10Chunk));
    std::uint64_t total = 0;
    for (const auto c : a_chunks) total += c;
    h.nameTableOffset = data + total;
    Put(out, &h, sizeof(h));
    std::uint64_t at = data;
    for (const auto c : a_chunks) {
        Ba2::Dx10Record r{};
        r.numChunks = 1;
        r.chunkHeaderSize = 24;
        Put(out, &r, sizeof(r));
        Ba2::Dx10Chunk ch{};
        ch.offset = at;
        ch.packedSize = c;
        ch.unpackedSize = c * 2;
        ch.align = 0xBAADF00D;
        Put(out, &ch, sizeof(ch));
        at += c;
    }
    const auto body = Noise(total + 1000, a_seed);
    Put(out, body.data(), body.size());
    return out;
}

struct GnrlFile
{
    std::uint32_t size;
    bool compressed;
};

std::vector<std::uint8_t> MakeGnrl(const std::vector<GnrlFile>& a_files, unsigned a_seed)
{
    std::vector<std::uint8_t> out;
    Ba2::Header h{};
    std::memcpy(h.magic, "BTDX", 4);
    h.version = 8;
    std::memcpy(h.type, "GNRL", 4);
    h.fileCount = static_cast<std::uint32_t>(a_files.size());
    std::uint64_t at = sizeof(h) + a_files.size() * sizeof(Ba2::GnrlRecord);
    const auto first = at;
    Put(out, &h, sizeof(h));
    std::uint64_t total = 0;
    for (const auto& f : a_files) {
        Ba2::GnrlRecord r{};
        r.offset = at;
        r.packedSize = f.compressed ? f.size : 0;
        r.unpackedSize = f.compressed ? f.size * 2 : f.size;
        Put(out, &r, sizeof(r));
        at += f.size;
        total += f.size;
    }
    const auto body = Noise(total, a_seed);
    Put(out, body.data(), body.size());
    (void)first;
    return out;
}

fs::path Write(const wchar_t* a_name, const std::vector<std::uint8_t>& a_bytes)
{
    const auto path = Dir() / a_name;
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(a_bytes.data()), static_cast<std::streamsize>(a_bytes.size()));
    return path;
}

HANDLE Open(const fs::path& a_path, DWORD a_flags = kGameFlags)
{
    return ArchiveReads::OnCreateFileA(a_path.string().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, a_flags, nullptr);
}

// BSSystemFile::DoReadAt: an overlapped ReadFile, then GetOverlappedResult if it is still pending. End of file is no error.
DWORD GameRead(HANDLE a_file, void* a_buffer, DWORD a_size, std::uint64_t a_at, HANDLE a_event = nullptr)
{
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(a_at);
    o.OffsetHigh = static_cast<DWORD>(a_at >> 32);
    o.hEvent = a_event;
    DWORD got = 0;
    if (!ArchiveReads::OnReadFile(a_file, a_buffer, a_size, &got, &o)) {
        const auto err = GetLastError();
        if (err == ERROR_HANDLE_EOF) return 0;
        if (err != ERROR_IO_PENDING) return kBad;
        if (!GetOverlappedResult(a_file, &o, &got, TRUE)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : kBad;
    }
    return got;
}

struct Pages
{
    std::uint8_t* p;
    explicit Pages(std::size_t a_n) : p(static_cast<std::uint8_t*>(VirtualAlloc(nullptr, a_n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {}
    ~Pages() { VirtualFree(p, 0, MEM_RELEASE); }
};

// What the game gets for a piece equals the file, also at its end.
bool PieceRight(HANDLE a_file, const std::vector<std::uint8_t>& a_bytes, std::uint64_t a_at, std::uint8_t* a_buffer)
{
    std::memset(a_buffer, 0xCD, kPiece);
    const DWORD got = GameRead(a_file, a_buffer, kPiece, a_at);
    const std::size_t want = a_at >= a_bytes.size() ? 0 : (std::min)(a_bytes.size() - static_cast<std::size_t>(a_at), std::size_t{ kPiece });
    if (got != want) {
        std::printf("at %llu got %lu, not %zu\n", a_at, got, want);
        return false;
    }
    return want == 0 || std::memcmp(a_buffer, a_bytes.data() + a_at, want) == 0;
}

void Everywhere(const fs::path& a_path, const std::vector<std::uint8_t>& a_bytes, unsigned a_seed)
{
    const HANDLE file = Open(a_path);
    CHECK(file != INVALID_HANDLE_VALUE);
    Pages buffer(kPiece);
    const auto pieces = (a_bytes.size() + kPiece - 1) / kPiece;
    for (std::uint64_t p = 0; p <= pieces; ++p) CHECK(PieceRight(file, a_bytes, p * kPiece, buffer.p));  // in order, and past the end
    for (std::uint64_t p = pieces + 1; p-- > 0;) CHECK(PieceRight(file, a_bytes, p * kPiece, buffer.p));  // backwards
    std::mt19937_64 rng(a_seed);
    for (int i = 0; i < 400; ++i) CHECK(PieceRight(file, a_bytes, rng() % (pieces + 1) * kPiece, buffer.p));
    CHECK(ArchiveReads::OnCloseHandle(file));
}
}  // namespace

int main()
{
    ArchiveReads::Configure(true, false);

    // A DX10 archive of chunks of every shape.
    std::vector<std::uint32_t> shapes;
    std::mt19937 rng(7);
    for (int i = 0; i < 40; ++i) {
        const std::uint32_t sizes[] = { 3000, 60'000, 64 * 1024, 90'000, 130'000, 200'000, 500'000, 900'000, 2'000'000 };
        shapes.push_back(sizes[rng() % std::size(sizes)]);
    }
    shapes.push_back(9'000'000);  // larger than one read
    const auto dx10 = MakeDx10(shapes, 11);
    const auto dx10Path = Write(L"Test - Textures.ba2", dx10);
    Everywhere(dx10Path, dx10, 1);

    // A chunk read in order takes one read for its pieces, and the game gets them from it.
    {
        const auto before = ArchiveReads::GetStats();
        const HANDLE file = Open(dx10Path);
        CHECK(ArchiveReads::GetStats().archives == before.archives + 1);
        Pages buffer(kPiece);
        std::uint64_t start = sizeof(Ba2::Header) + shapes.size() * 48;
        for (std::size_t i = 0; i < 20; ++i) start += shapes[i];
        const auto size = shapes[20];
        for (auto at = start / kPiece * kPiece; at < start + size; at += kPiece) CHECK(PieceRight(file, dx10, at, buffer.p));
        const auto after = ArchiveReads::GetStats();
        if (size > 2 * kPiece) {
            CHECK(after.diskReads - before.diskReads <= 2);
            CHECK(after.piecesServed - before.piecesServed >= size / kPiece);
        }
        // A served read leaves the OVERLAPPED and the event as Windows would.
        const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED o{};
        const auto at = start / kPiece * kPiece;
        o.Offset = static_cast<DWORD>(at);
        o.OffsetHigh = static_cast<DWORD>(at >> 32);
        o.hEvent = event;
        DWORD got = 0;
        if (ArchiveReads::OnReadFile(file, buffer.p, kPiece, &got, &o)) {
            CHECK(got == kPiece);
            CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
            DWORD again = 0;
            CHECK(GetOverlappedResult(file, &o, &again, FALSE) && again == kPiece);
        } else {
            CHECK(GetLastError() == ERROR_IO_PENDING);
            CHECK(GetOverlappedResult(file, &o, &got, TRUE) && got == kPiece);
        }
        CloseHandle(event);
        CHECK(ArchiveReads::OnCloseHandle(file));
    }

    // Reads that are not one aligned piece go to Windows as they are, and fail as they would.
    {
        const HANDLE file = Open(dx10Path);
        Pages buffer(1 << 20);
        CHECK(GameRead(file, buffer.p, 4096, 0) == 4096 && std::memcmp(buffer.p, dx10.data(), 4096) == 0);
        CHECK(GameRead(file, buffer.p, 128 * 1024, 65536) == 128 * 1024 && std::memcmp(buffer.p, dx10.data() + 65536, 128 * 1024) == 0);
        CHECK(GameRead(file, buffer.p, kPiece, 4096) == kPiece && std::memcmp(buffer.p, dx10.data() + 4096, kPiece) == 0);
        CHECK(GameRead(file, buffer.p, kPiece, 17) == kBad);  // unbuffered and unaligned
        DWORD got = 0;
        CHECK(!ArchiveReads::OnReadFile(file, buffer.p, static_cast<DWORD>(kPiece), &got, nullptr));  // an overlapped handle needs its OVERLAPPED
        CHECK(ArchiveReads::OnCloseHandle(file));
    }

    // A general archive: compressed files are read whole, stored ones as the game asks.
    {
        std::vector<GnrlFile> files;
        for (int i = 0; i < 30; ++i) files.push_back({ 300'000u + i * 7000u, i % 2 == 0 });
        const auto gnrl = MakeGnrl(files, 12);
        const auto path = Write(L"Test - Main.BA2", gnrl);  // the extension in any case
        Everywhere(path, gnrl, 2);
        const HANDLE file = Open(path);
        Pages buffer(kPiece);
        std::uint64_t at = sizeof(Ba2::Header) + files.size() * sizeof(Ba2::GnrlRecord);
        const auto first = at;
        at += files[0].size;  // into file 1, stored
        auto stats = ArchiveReads::GetStats();
        const auto piece = (at + kPiece) / kPiece * kPiece;
        CHECK(PieceRight(file, gnrl, piece, buffer.p));
        CHECK(ArchiveReads::GetStats().diskReads == stats.diskReads);
        stats = ArchiveReads::GetStats();
        CHECK(PieceRight(file, gnrl, first / kPiece * kPiece, buffer.p));  // file 0, compressed
        CHECK(ArchiveReads::GetStats().diskReads == stats.diskReads + 1);
        CHECK(ArchiveReads::OnCloseHandle(file));
    }

    // Other files are never touched.
    {
        const auto bytes = Noise(1 << 20, 13);
        const auto path = Write(L"Test.bin", bytes);
        const auto before = ArchiveReads::GetStats();
        const HANDLE file = Open(path);
        Pages buffer(kPiece);
        CHECK(PieceRight(file, bytes, 0, buffer.p));
        CHECK(ArchiveReads::OnCloseHandle(file));
        const auto after = ArchiveReads::GetStats();
        CHECK(after.archives == before.archives && after.diskReads == before.diskReads && after.piecesServed == before.piecesServed && after.passed == before.passed);
    }

    // An archive opened for writing is not followed either.
    {
        const auto before = ArchiveReads::GetStats();
        const auto path = Dir() / L"Writable.ba2";
        const HANDLE file = ArchiveReads::OnCreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        CHECK(file != INVALID_HANDLE_VALUE);
        CHECK(ArchiveReads::GetStats().archives == before.archives);
        CHECK(CloseHandle(file));
    }

    // Damaged indexes: never wrong bytes, never a crash.
    {
        const auto base = MakeDx10({ 200'000, 300'000, 400'000 }, 14);
        const auto damage = [&](const wchar_t* a_name, std::size_t a_at, std::uint64_t a_value, std::size_t a_width) {
            auto bytes = base;
            std::memcpy(bytes.data() + a_at, &a_value, a_width);
            Everywhere(Write(a_name, bytes), bytes, 3);
        };
        const std::size_t firstChunk = sizeof(Ba2::Header) + sizeof(Ba2::Dx10Record);
        damage(L"Damaged1.ba2", 0, 0x58585858, 4);                       // magic
        damage(L"Damaged2.ba2", 4, 99, 4);                               // version
        damage(L"Damaged3.ba2", 8, 0x58585858, 4);                       // type
        damage(L"Damaged4.ba2", 12, 0xFFFFFFFF, 4);                      // file count: the records never end
        damage(L"Damaged5.ba2", firstChunk, 0xFFFFFFFFFFFF0000ull, 8);   // an offset past anything
        damage(L"Damaged6.ba2", firstChunk, 0xFFFFFFF0, 8);              // past the file's end
        damage(L"Damaged7.ba2", firstChunk + 8, 0xFFFFFFFF, 4);          // a size past the file's end
        damage(L"Damaged8.ba2", firstChunk + 8, 0, 8);                   // no size at all
        const std::vector<std::uint8_t> tiny(10, 0x41);
        Everywhere(Write(L"Damaged9.ba2", tiny), tiny, 4);
        const std::vector<std::uint8_t> empty;
        Everywhere(Write(L"Damaged10.ba2", empty), empty, 5);
    }

    // A handle's value used again by another archive: nothing of the old one comes back.
    {
        const auto a = MakeDx10({ 800'000, 800'000 }, 15), b = MakeDx10({ 800'000, 800'000 }, 16);
        const auto pathA = Write(L"Reuse A.ba2", a), pathB = Write(L"Reuse B.ba2", b);
        Pages buffer(kPiece);
        int reused = 0;
        for (int i = 0; i < 200; ++i) {
            const HANDLE first = Open(pathA);
            CHECK(PieceRight(first, a, 0, buffer.p));
            CHECK(ArchiveReads::OnCloseHandle(first));
            const HANDLE second = Open(pathB);
            reused += second == first;
            CHECK(PieceRight(second, b, 0, buffer.p));
            CHECK(PieceRight(second, b, kPiece, buffer.p));
            CHECK(ArchiveReads::OnCloseHandle(second));
        }
        std::printf("a handle's value came back %d times of 200\n", reused);
    }

    // Several of the game's threads at once, while archives open and close.
    {
        const auto path = dx10Path;
        const auto pieces = (dx10.size() + kPiece - 1) / kPiece;
        std::atomic<int> bad{ 0 };
        std::vector<std::thread> threads;
        for (unsigned id = 0; id < 8; ++id) {
            threads.emplace_back([&, id] {
                std::mt19937_64 r(100 + id);
                Pages buffer(kPiece);
                HANDLE file = Open(path);
                for (int i = 0; i < 2000; ++i) {
                    const auto at = r() % pieces * kPiece;
                    for (std::uint64_t p = 0; p < 4 && at + p * kPiece < dx10.size(); ++p)
                        if (!PieceRight(file, dx10, at + p * kPiece, buffer.p)) ++bad;
                    if (i % 97 == 0) {
                        ArchiveReads::OnCloseHandle(file);
                        file = Open(path);
                    }
                }
                ArchiveReads::OnCloseHandle(file);
            });
        }
        for (auto& t : threads) t.join();
        CHECK(bad.load() == 0);
    }

    // Through the Windows cache: the archive is no longer unbuffered, and the bytes are the same.
    {
        ArchiveReads::Configure(true, true);
        const auto before = ArchiveReads::GetStats();
        Everywhere(dx10Path, dx10, 6);
        CHECK(ArchiveReads::GetStats().cachedOpens == before.cachedOpens + 1);
        const HANDLE file = Open(dx10Path);
        Pages buffer(kPiece);
        CHECK(GameRead(file, buffer.p, kPiece, 17) == kPiece && std::memcmp(buffer.p, dx10.data() + 17, kPiece) == 0);  // only buffered handles can do this
        CHECK(ArchiveReads::OnCloseHandle(file));
        // Only the cache, no reading ahead.
        ArchiveReads::Configure(false, true);
        const auto cacheOnly = ArchiveReads::GetStats();
        Everywhere(dx10Path, dx10, 7);
        const auto after = ArchiveReads::GetStats();
        CHECK(after.diskReads == cacheOnly.diskReads && after.piecesServed == cacheOnly.piecesServed);
        // A file that was not unbuffered stays as it was opened.
        const auto plain = ArchiveReads::GetStats();
        const HANDLE keep = Open(dx10Path, FILE_FLAG_OVERLAPPED);
        CHECK(ArchiveReads::GetStats().cachedOpens == plain.cachedOpens);
        CHECK(ArchiveReads::OnCloseHandle(keep));
    }

    // Both off: everything passes.
    {
        ArchiveReads::Configure(false, false);
        const auto before = ArchiveReads::GetStats();
        Everywhere(dx10Path, dx10, 8);
        const auto after = ArchiveReads::GetStats();
        CHECK(after.archives == before.archives && after.diskReads == before.diskReads && after.piecesServed == before.piecesServed);
    }

    // The imports of the running executable (this test's) are replaced, and the plain calls go through them.
    {
        CHECK(ArchiveReads::Install(true, false).empty());
        const auto before = ArchiveReads::GetStats();
        const HANDLE file = CreateFileW(dx10Path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, kGameFlags, nullptr);
        CHECK(file != INVALID_HANDLE_VALUE);
        CHECK(ArchiveReads::GetStats().archives == before.archives + 1);
        Pages buffer(kPiece);
        OVERLAPPED o{};
        o.Offset = static_cast<DWORD>(sizeof(Ba2::Header) + shapes.size() * 48) / kPiece * kPiece;
        DWORD got = 0;
        if (!ReadFile(file, buffer.p, static_cast<DWORD>(kPiece), &got, &o)) {
            CHECK(GetLastError() == ERROR_IO_PENDING);
            CHECK(GetOverlappedResult(file, &o, &got, TRUE));
        }
        CHECK(got == kPiece && std::memcmp(buffer.p, dx10.data() + o.Offset, kPiece) == 0);
        const auto mid = ArchiveReads::GetStats();
        CHECK(mid.diskReads + mid.passed > before.diskReads + before.passed);
        CHECK(CloseHandle(file));
        ArchiveReads::Configure(false, false);
    }

    std::error_code ec;
    fs::remove_all(Dir(), ec);
    if (!g_failed) std::printf("ArchiveReads: all checks passed\n");
    return g_failed ? 1 : 0;
}
