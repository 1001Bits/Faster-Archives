#include "ArchiveReads.h"

#include "Ba2Format.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ArchiveReads
{
namespace
{
constexpr std::uint64_t kPiece = 64 * 1024;
constexpr DWORD kMaxRead = 4u << 20;       // one read at most: a larger chunk takes several
constexpr std::size_t kMaxIndex = 64u << 20;
constexpr std::uint64_t kSaneEnd = 1ull << 48;  // no archive ends past this: a damaged index
constexpr DWORD kNoBuffering = FILE_FLAG_NO_BUFFERING;

using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using CloseHandleFn = BOOL(WINAPI*)(HANDLE);

CreateFileAFn g_createFileA = &::CreateFileA;
CreateFileWFn g_createFileW = &::CreateFileW;
ReadFileFn g_readFile = &::ReadFile;
CloseHandleFn g_closeHandle = &::CloseHandle;

std::atomic<bool> g_wholeChunks{ false };
std::atomic<bool> g_windowsCache{ false };

std::atomic<std::uint64_t> g_archives{ 0 }, g_cachedOpens{ 0 }, g_diskReads{ 0 }, g_diskBytes{ 0 }, g_piecesServed{ 0 }, g_passed{ 0 };

struct Extent
{
    std::uint64_t start;
    std::uint64_t end;
};

struct Archive
{
    std::uint64_t id{ 0 };  // never used twice, unlike a handle's value
    HANDLE handle{ nullptr };
    std::once_flag indexOnce;
    std::vector<Extent> extents;  // what the game reads whole, sorted by start
};

std::shared_mutex g_archivesMtx;
std::unordered_map<HANDLE, std::shared_ptr<Archive>> g_open;
std::atomic<std::uint64_t> g_nextId{ 1 };

std::shared_ptr<Archive> Find(HANDLE a_file) noexcept
{
    std::shared_lock lk(g_archivesMtx);
    const auto it = g_open.find(a_file);
    return it == g_open.end() ? nullptr : it->second;
}

// One read from the game's handle, without its event or its OVERLAPPED. Returns the bytes read.
DWORD ReadAt(HANDLE a_file, void* a_to, std::uint64_t a_at, DWORD a_size, HANDLE a_event) noexcept
{
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(a_at);
    o.OffsetHigh = static_cast<DWORD>(a_at >> 32);
    // The low bit: no completion packet, should the file ever be tied to a completion port.
    o.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(a_event) | 1);
    DWORD got = 0;
    if (!g_readFile(a_file, a_to, a_size, &got, &o)) {
        if (GetLastError() != ERROR_IO_PENDING)
            return 0;
        if (!GetOverlappedResult(a_file, &o, &got, TRUE) && GetLastError() != ERROR_HANDLE_EOF)
            return 0;
    }
    return got;
}

struct Pages
{
    void* p{ nullptr };
    explicit Pages(std::size_t a_size) noexcept : p(VirtualAlloc(nullptr, a_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {}
    ~Pages()
    {
        if (p) VirtualFree(p, 0, MEM_RELEASE);
    }
    Pages(const Pages&) = delete;
    Pages& operator=(const Pages&) = delete;
};

// The records sit right behind the header. Texture chunks are always read whole; of
// other archives only compressed files are: a stored file may be streamed a piece at
// a time over minutes (music, voices), and reading ahead would fetch it again and again.
// False when a_size bytes did not hold all the records.
bool ParseRecords(const std::uint8_t* a_data, std::size_t a_size, std::vector<Extent>& a_out)
{
    Ba2::Header header;
    std::memcpy(&header, a_data, sizeof(header));
    const auto add = [&](std::uint64_t a_offset, std::uint32_t a_bytes) {
        if (a_bytes && a_offset < kSaneEnd)
            a_out.push_back({ a_offset, a_offset + a_bytes });
    };
    a_out.clear();
    std::size_t at = sizeof(Ba2::Header);
    if (std::memcmp(header.type, "GNRL", 4) == 0) {
        for (std::uint32_t i = 0; i < header.fileCount; ++i, at += sizeof(Ba2::GnrlRecord)) {
            if (at + sizeof(Ba2::GnrlRecord) > a_size)
                return false;
            Ba2::GnrlRecord r;
            std::memcpy(&r, a_data + at, sizeof(r));
            add(r.offset, r.packedSize);
        }
        return true;
    }
    for (std::uint32_t i = 0; i < header.fileCount; ++i) {
        if (at + sizeof(Ba2::Dx10Record) > a_size)
            return false;
        Ba2::Dx10Record r;
        std::memcpy(&r, a_data + at, sizeof(r));
        at += sizeof(r);
        for (unsigned c = 0; c < r.numChunks; ++c, at += sizeof(Ba2::Dx10Chunk)) {
            if (at + sizeof(Ba2::Dx10Chunk) > a_size)
                return false;
            Ba2::Dx10Chunk ch;
            std::memcpy(&ch, a_data + at, sizeof(ch));
            add(ch.offset, ch.packedSize ? ch.packedSize : ch.unpackedSize);
        }
    }
    return true;
}

// Anything unexpected leaves no extents: every read of this archive stays as the game makes it.
void LoadIndex(Archive& a_archive) noexcept
{
    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event)
        return;
    try {
        std::vector<Extent> extents;
        for (std::size_t size = 1u << 20; size <= kMaxIndex; size *= 4) {
            Pages pages(size);
            if (!pages.p)
                break;
            const DWORD got = ReadAt(a_archive.handle, pages.p, 0, static_cast<DWORD>(size), event);
            const auto* data = static_cast<const std::uint8_t*>(pages.p);
            Ba2::Header header;
            if (got < sizeof(header))
                break;
            std::memcpy(&header, data, sizeof(header));
            const auto v = header.version;
            if (std::memcmp(header.magic, "BTDX", 4) != 0 || (v != 1 && v != 7 && v != 8) ||
                (std::memcmp(header.type, "GNRL", 4) != 0 && std::memcmp(header.type, "DX10", 4) != 0))
                break;
            if (ParseRecords(data, got, extents)) {
                std::sort(extents.begin(), extents.end(), [](const Extent& a, const Extent& b) { return a.start < b.start; });
                a_archive.extents = std::move(extents);
                break;
            }
            if (got < size)
                break;  // the file ended inside its records
        }
    } catch (...) {
        a_archive.extents.clear();
    }
    CloseHandle(event);
}

// Where a read starting at this piece should end: at the end of the chunk holding the piece's first byte,
// or if none does, of the first chunk starting inside it. Going by the piece's last byte instead guesses at
// a chunk the game may not want: on a replay of its real reads that fetched 45% more and took 12% longer than
// no reading ahead at all; this fetched 1% more and took 12% less.
std::uint64_t ReadEnd(const Archive& a_archive, std::uint64_t a_at) noexcept
{
    const auto single = a_at + kPiece;
    const auto& e = a_archive.extents;
    auto it = std::upper_bound(e.begin(), e.end(), a_at, [](std::uint64_t a_v, const Extent& a_x) { return a_v < a_x.start; });
    if (it != e.begin() && std::prev(it)->end > a_at)
        --it;
    if (it == e.end() || it->start >= single)
        return single;
    const auto end = (it->end + kPiece - 1) / kPiece * kPiece;
    return (std::min)((std::max)(end, single), a_at + kMaxRead);
}

// The last reads. Several, so that two threads reading at once do not take each other's away.
struct Slot
{
    std::mutex mtx;
    std::uint8_t* data{ nullptr };
    HANDLE event{ nullptr };
    std::uint64_t archive{ 0 };
    std::uint64_t start{ 0 };
    std::uint64_t end{ 0 };
};
Slot g_slots[4];
std::atomic<unsigned> g_nextSlot{ 0 };

BOOL Served(LPDWORD a_read, LPOVERLAPPED a_overlapped) noexcept
{
    // As Windows leaves them after a read that finished at once.
    a_overlapped->Internal = 0;
    a_overlapped->InternalHigh = kPiece;
    if (a_overlapped->hEvent)
        SetEvent(reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(a_overlapped->hEvent) & ~std::uintptr_t{ 1 }));
    *a_read = static_cast<DWORD>(kPiece);
    g_piecesServed.fetch_add(1, std::memory_order_relaxed);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

bool Ba2Name(std::string_view a_name) noexcept
{
    if (a_name.size() < 4)
        return false;
    const auto tail = a_name.substr(a_name.size() - 4);
    return tail[0] == '.' && std::tolower(static_cast<unsigned char>(tail[1])) == 'b' &&
           std::tolower(static_cast<unsigned char>(tail[2])) == 'a' && tail[3] == '2';
}

bool Ba2Name(std::wstring_view a_name) noexcept
{
    if (a_name.size() < 4)
        return false;
    const auto tail = a_name.substr(a_name.size() - 4);
    return tail[0] == L'.' && std::towlower(tail[1]) == L'b' && std::towlower(tail[2]) == L'a' && tail[3] == L'2';
}

// Only an archive opened to be read as it is.
bool Tracked(DWORD a_access, DWORD a_disposition) noexcept
{
    return (a_access & GENERIC_READ) && !(a_access & (GENERIC_WRITE | DELETE)) && a_disposition == OPEN_EXISTING;
}

// No buffering is the game's setting for archives. Windows' read-ahead serves a file read from start to end: the
// game jumps from chunk to chunk, and sequential mode even drops pages it has just read.
DWORD CacheFlags(DWORD a_flags) noexcept
{
    if (!g_windowsCache.load(std::memory_order_relaxed) || !(a_flags & kNoBuffering))
        return a_flags;
    g_cachedOpens.fetch_add(1, std::memory_order_relaxed);
    return (a_flags & ~(kNoBuffering | FILE_FLAG_SEQUENTIAL_SCAN)) | FILE_FLAG_RANDOM_ACCESS;
}

void Register(HANDLE a_file) noexcept
{
    const auto error = GetLastError();  // a successful open can still say something (ERROR_ALREADY_EXISTS)
    try {
        auto archive = std::make_shared<Archive>();
        archive->id = g_nextId.fetch_add(1, std::memory_order_relaxed);
        archive->handle = a_file;
        std::unique_lock lk(g_archivesMtx);
        g_open[a_file] = std::move(archive);
        g_archives.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
    }
    SetLastError(error);
}

// All the imports or none: without CloseHandle a reused handle could be taken for the old archive.
struct Import
{
    const char* name;
    void* hook;
    void** original;
    bool required;
    ULONGLONG* slot{ nullptr };
};

void FindImports(Import* a_imports, std::size_t a_count)
{
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return;
    const HMODULE modules[2] = { GetModuleHandleW(L"kernel32.dll"), GetModuleHandleW(L"kernelbase.dll") };
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        const auto* name = imp->OriginalFirstThunk ? reinterpret_cast<const IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk) : nullptr;
        for (; slot->u1.Function; ++slot, name = name ? name + 1 : nullptr) {
            for (std::size_t i = 0; i < a_count; ++i) {
                auto& wanted = a_imports[i];
                if (wanted.slot)
                    continue;
                bool same = false;
                if (name && !IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal))
                    same = std::strcmp(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name, wanted.name) == 0;
                else if (!name) {
                    // No names kept: recognised by address. Someone else's patch in this slot then goes unseen.
                    for (const auto module : modules)
                        same = same || (module && reinterpret_cast<ULONGLONG>(GetProcAddress(module, wanted.name)) == slot->u1.Function);
                }
                if (same)
                    wanted.slot = &slot->u1.Function;
            }
        }
    }
}
}  // namespace

void Configure(bool a_wholeChunks, bool a_windowsCache) noexcept
{
    g_wholeChunks.store(a_wholeChunks, std::memory_order_relaxed);
    g_windowsCache.store(a_windowsCache, std::memory_order_relaxed);
}

std::string Install(bool a_wholeChunks, bool a_windowsCache)
{
    Configure(a_wholeChunks, a_windowsCache);
    if (!a_wholeChunks && !a_windowsCache)
        return {};
    Import imports[] = {
        { "CreateFileA", reinterpret_cast<void*>(&OnCreateFileA), reinterpret_cast<void**>(&g_createFileA), false },
        { "CreateFileW", reinterpret_cast<void*>(&OnCreateFileW), reinterpret_cast<void**>(&g_createFileW), false },
        { "ReadFile", reinterpret_cast<void*>(&OnReadFile), reinterpret_cast<void**>(&g_readFile), true },
        { "CloseHandle", reinterpret_cast<void*>(&OnCloseHandle), reinterpret_cast<void**>(&g_closeHandle), true },
    };
    FindImports(imports, std::size(imports));
    if (!imports[0].slot && !imports[1].slot) {
        Configure(false, false);
        return "the game does not import CreateFile";
    }
    for (const auto& i : imports) {
        if (i.required && !i.slot) {
            Configure(false, false);
            return std::format("the game does not import {}", i.name);
        }
    }
    // The originals first: the first call can come as soon as a slot changes.
    for (auto& i : imports) {
        if (!i.slot)
            continue;
        *i.original = reinterpret_cast<void*>(*i.slot);
    }
    for (auto& i : imports) {
        if (!i.slot)
            continue;
        DWORD old = 0;
        if (!VirtualProtect(i.slot, sizeof(*i.slot), PAGE_READWRITE, &old)) {
            Configure(false, false);  // whichever were patched pass everything on unchanged
            return std::format("the import of {} could not be changed", i.name);
        }
        *i.slot = reinterpret_cast<ULONGLONG>(i.hook);
        VirtualProtect(i.slot, sizeof(*i.slot), old, &old);
    }
    return {};
}

Stats GetStats() noexcept
{
    Stats s;
    s.archives = g_archives.load(std::memory_order_relaxed);
    s.cachedOpens = g_cachedOpens.load(std::memory_order_relaxed);
    s.diskReads = g_diskReads.load(std::memory_order_relaxed);
    s.diskBytes = g_diskBytes.load(std::memory_order_relaxed);
    s.piecesServed = g_piecesServed.load(std::memory_order_relaxed);
    s.passed = g_passed.load(std::memory_order_relaxed);
    return s;
}

HANDLE WINAPI OnCreateFileA(LPCSTR a_name, DWORD a_access, DWORD a_share, LPSECURITY_ATTRIBUTES a_security, DWORD a_disposition, DWORD a_flags, HANDLE a_template)
{
    const bool archive = a_name && Ba2Name(std::string_view(a_name)) && Tracked(a_access, a_disposition) &&
                         (g_wholeChunks.load(std::memory_order_relaxed) || g_windowsCache.load(std::memory_order_relaxed));
    const HANDLE file = g_createFileA(a_name, a_access, a_share, a_security, a_disposition, archive ? CacheFlags(a_flags) : a_flags, a_template);
    if (archive && file != INVALID_HANDLE_VALUE)
        Register(file);
    return file;
}

HANDLE WINAPI OnCreateFileW(LPCWSTR a_name, DWORD a_access, DWORD a_share, LPSECURITY_ATTRIBUTES a_security, DWORD a_disposition, DWORD a_flags, HANDLE a_template)
{
    const bool archive = a_name && Ba2Name(std::wstring_view(a_name)) && Tracked(a_access, a_disposition) &&
                         (g_wholeChunks.load(std::memory_order_relaxed) || g_windowsCache.load(std::memory_order_relaxed));
    const HANDLE file = g_createFileW(a_name, a_access, a_share, a_security, a_disposition, archive ? CacheFlags(a_flags) : a_flags, a_template);
    if (archive && file != INVALID_HANDLE_VALUE)
        Register(file);
    return file;
}

BOOL WINAPI OnCloseHandle(HANDLE a_handle)
{
    // Forgotten first: as soon as it is closed, its value can be another file's.
    bool known = false;
    {
        std::shared_lock lk(g_archivesMtx);
        known = g_open.find(a_handle) != g_open.end();
    }
    if (known) {
        std::unique_lock lk(g_archivesMtx);
        g_open.erase(a_handle);
    }
    return g_closeHandle(a_handle);
}

BOOL WINAPI OnReadFile(HANDLE a_file, LPVOID a_buffer, DWORD a_size, LPDWORD a_read, LPOVERLAPPED a_overlapped)
{
    if (a_size != kPiece || !a_overlapped || !a_read || !a_buffer || !g_wholeChunks.load(std::memory_order_relaxed))
        return g_readFile(a_file, a_buffer, a_size, a_read, a_overlapped);
    const auto archive = Find(a_file);
    if (!archive)
        return g_readFile(a_file, a_buffer, a_size, a_read, a_overlapped);
    const std::uint64_t at = (static_cast<std::uint64_t>(a_overlapped->OffsetHigh) << 32) | a_overlapped->Offset;
    if (at % kPiece) {
        g_passed.fetch_add(1, std::memory_order_relaxed);
        return g_readFile(a_file, a_buffer, a_size, a_read, a_overlapped);
    }

    for (auto& slot : g_slots) {
        std::unique_lock lk(slot.mtx, std::try_to_lock);
        if (lk && slot.archive == archive->id && at >= slot.start && at + kPiece <= slot.end) {
            std::memcpy(a_buffer, slot.data + (at - slot.start), kPiece);
            return Served(a_read, a_overlapped);
        }
    }

    std::call_once(archive->indexOnce, [&] { LoadIndex(*archive); });
    const auto end = ReadEnd(*archive, at);
    if (end - at > kPiece) {
        const auto first = g_nextSlot.fetch_add(1, std::memory_order_relaxed);
        for (unsigned i = 0; i < std::size(g_slots); ++i) {
            auto& slot = g_slots[(first + i) % std::size(g_slots)];
            std::unique_lock lk(slot.mtx, std::try_to_lock);
            if (!lk)
                continue;
            if (!slot.data) {
                slot.data = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kMaxRead, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                slot.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (!slot.data || !slot.event)
                    break;
            }
            slot.archive = 0;
            const DWORD got = ReadAt(a_file, slot.data, at, static_cast<DWORD>(end - at), slot.event);
            if (got < kPiece)
                break;  // the game's own read below meets the same problem and reports it
            slot.archive = archive->id;
            slot.start = at;
            slot.end = at + got / kPiece * kPiece;
            g_diskReads.fetch_add(1, std::memory_order_relaxed);
            g_diskBytes.fetch_add(got, std::memory_order_relaxed);
            std::memcpy(a_buffer, slot.data, kPiece);
            return Served(a_read, a_overlapped);
        }
    }
    g_passed.fetch_add(1, std::memory_order_relaxed);
    return g_readFile(a_file, a_buffer, a_size, a_read, a_overlapped);
}
}  // namespace ArchiveReads
