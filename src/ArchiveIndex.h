#pragma once

// The plugin's view of the archives: one overlapped handle per archive and
// every compressed entry sorted by offset, so a stream that starts at a file
// offset can be matched to the entry it reads. A stream only tells where its
// entry starts, not which archive holds it, so archives that are not repacked
// are indexed too: an entry that another archive could equally be reading is
// left to the engine (variants of one mod share their layout). Game-independent
// and header-only, so the tests run exactly the lookup the plugin runs.

#include "BsaFormat.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace ArchiveIndex
{
struct Archive
{
    HANDLE handle;     // FILE_FLAG_OVERLAPPED: thread-safe positioned reads
    std::string name;
    bool embedNames;   // stored blobs start with the entry's full path
    bool repacked;     // large entries decode in parallel: the only ones served
};

struct Entry
{
    std::uint32_t offset;  // stored blob, as in the file record
    std::uint32_t size;
    std::uint32_t archive;
};

struct Index
{
    std::vector<Archive> archives;
    std::vector<Entry> entries;  // compressed entries of every archive, by offset
    std::size_t repacked{ 0 };   // archives served

    Index() = default;
    Index(const Index&) = delete;
    Index& operator=(const Index&) = delete;
    ~Index()
    {
        for (const auto& a : archives) CloseHandle(a.handle);
    }
};

// Positioned read on an overlapped handle; one RAII event per calling thread.
[[nodiscard]] inline bool ReadAt(HANDLE a_h, std::uint64_t a_offset, void* a_buf, std::uint32_t a_len)
{
    struct ThreadEvent
    {
        HANDLE h{ CreateEventW(nullptr, TRUE, FALSE, nullptr) };
        ~ThreadEvent()
        {
            if (h) CloseHandle(h);
        }
    };
    thread_local ThreadEvent event;
    if (!event.h) return false;
    ResetEvent(event.h);
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(a_offset);
    ov.OffsetHigh = static_cast<DWORD>(a_offset >> 32);
    ov.hEvent = event.h;
    DWORD read = 0;
    BOOL ok = ReadFile(a_h, a_buf, a_len, &read, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
        ok = GetOverlappedResult(a_h, &ov, &read, TRUE);
    return ok && read == a_len;
}

// Every *.bsa in a_dataDir with compressed entries. Only the repacked ones are
// served; the others (including non-LZ4 or non-sequential BSAs) are still
// indexed so look-alike offsets in them rule out serving the wrong archive.
[[nodiscard]] inline std::unique_ptr<Index> Build(const std::filesystem::path& a_dataDir)
{
    auto index = std::make_unique<Index>();
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(a_dataDir, ec)) {
        std::error_code typeEc;
        auto ext = e.path().extension().wstring();
        for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
        if (!e.is_regular_file(typeEc) || ext != L".bsa") continue;

        std::ifstream in(e.path(), std::ios::binary);
        Bsa::Table table;
        if (!in || !Bsa::ReadTable(in, table, false, false).empty()) continue;

        std::vector<const Bsa::Entry*> compressed;
        for (const auto& entry : table.entries)
            if (entry.compressed) compressed.push_back(&entry);
        if (compressed.empty()) continue;

        // Classify whether this archive's sampled large entries are parallel LZ4.
        // Any read/header failure leaves repacked=false while still indexing the
        // archive's entries for cross-archive collision protection.
        std::vector<std::uint32_t> sizes;
        sizes.reserve(compressed.size());
        for (const auto* entry : compressed) sizes.push_back(entry->size);
        bool serial = false, parallel = false, validLz4 = true;
        for (const auto pick : Bsa::SampleOf(sizes)) {
            const auto* entry = compressed[pick];
            std::uint8_t head[Bsa::kHeadBytes]{};
            const auto n = (std::min)(std::size_t{ entry->size }, sizeof(head));
            in.clear();
            in.seekg(static_cast<std::streamoff>(entry->offset));
            in.read(reinterpret_cast<char*>(head), static_cast<std::streamsize>(n));
            Bsa::Compressed c;
            Lz4Blocks::Header frame;
            if (static_cast<std::size_t>(in.gcount()) != n || !Bsa::SplitCompressed(head, n, table.EmbedNames(), c) ||
                !Lz4Blocks::ParseHeader(head + c.frame, n - c.frame, frame)) {
                validLz4 = false;
                break;
            }
            const auto form = Bsa::FormOf(c.original, frame);
            serial |= form == Bsa::Form::kSerial;
            parallel |= form == Bsa::Form::kParallel;
        }
        in.close();

        HANDLE h = CreateFileW(e.path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        const auto archive = static_cast<std::uint32_t>(index->archives.size());
        const auto name = e.path().filename().u8string();
        const bool repacked = validLz4 && !serial && parallel;
        index->archives.push_back({ h, std::string(name.begin(), name.end()), table.EmbedNames(), repacked });
        index->repacked += repacked;
        for (const auto* entry : compressed)
            if (entry->size >= 8)
                index->entries.push_back({ entry->offset, entry->size, archive });
    }
    std::sort(index->entries.begin(), index->entries.end(),
        [](const Entry& a, const Entry& b) { return a.offset < b.offset; });
    return index;
}

// Reads the [original size][LZ4 frame] part of the entry a stream starting at
// a_start reads. The stream may start at the entry's record offset or, in
// archives with embedded names, past the name. Served only when exactly one
// entry of all archives starts there with the expected original size, and it
// is in a repacked archive (any archive with a_anyArchive: small entries keep
// Bethesda's frames either way); the caller must still decode its frame to
// exactly that size before serving anything. a_from receives the archive read.
// If a_prefix is non-null, embedded-name bytes may be left at the start of
// a_buf and *a_prefix receives their length (avoiding a memmove on the single-
// candidate fast path).
template <class BytesBuf>
[[nodiscard]] inline bool ReadEntry(const Index& a_index, std::uint32_t a_start, std::uint32_t a_total,
    BytesBuf& a_buf, bool a_anyArchive = false, const Archive** a_from = nullptr, std::size_t* a_prefix = nullptr)
{
    if (a_prefix) *a_prefix = 0;
    const auto end = std::upper_bound(a_index.entries.begin(), a_index.entries.end(), a_start,
        [](std::uint32_t v, const Entry& e) { return v < e.offset; });
    auto first = end;
    while (first != a_index.entries.begin() && a_start - (first - 1)->offset <= 256)  // 1 + 255: the longest embedded name
        --first;

    const auto couldMatch = [&](const Entry& e) {
        return e.offset == a_start || a_index.archives[e.archive].embedNames;
    };

    const Entry* sole = nullptr;
    bool multiple = false;
    bool anyEligible = false;
    for (auto it = first; it != end; ++it) {
        if (!couldMatch(*it)) continue;
        if (a_anyArchive || a_index.archives[it->archive].repacked) anyEligible = true;
        if (!sole) {
            sole = &*it;
        } else if (sole->archive != it->archive || sole->offset != it->offset) {
            multiple = true;
        }
    }
    if (!sole || !anyEligible)
        return false;

    // Common fast path: exactly one candidate blob in the 256-byte window.
    // Read the whole blob in one syscall and validate embedded name + original size in memory.
    if (!multiple) {
        const auto& arc = a_index.archives[sole->archive];
        if (sole->size < 8) return false;
        a_buf.resize(sole->size);
        if (!ReadAt(arc.handle, sole->offset, a_buf.data(), sole->size)) return false;
        std::uint32_t skip = 0;
        if (arc.embedNames) {
            skip = 1u + a_buf[0];
        }
        const std::uint32_t delta = a_start - sole->offset;
        if ((delta != 0 && delta != skip) || skip + 8 > sole->size) return false;
        std::uint32_t original = 0;
        std::memcpy(&original, a_buf.data() + skip, 4);
        if (original != a_total) return false;
        if (a_from) *a_from = &arc;
        if (a_prefix) {
            *a_prefix = skip;
        } else if (skip) {
            const std::size_t payload = sole->size - skip;
            std::memmove(a_buf.data(), a_buf.data() + skip, payload);
            a_buf.resize(payload);
        }
        return true;
    }

    const Entry* match = nullptr;
    std::uint32_t skip = 0;
    for (auto it = first; it != end; ++it) {
        const auto& e = *it;
        if (!couldMatch(e)) continue;
        const auto& arc = a_index.archives[e.archive];
        std::uint32_t name = 0;
        std::uint32_t original = 0;
        if (arc.embedNames) {
            std::uint8_t head[260];
            const std::uint32_t want = (std::min)(e.size, std::uint32_t{ sizeof(head) });
            if (want < 5 || !ReadAt(arc.handle, e.offset, head, want)) return false;  // cannot be ruled out
            name = 1u + head[0];
            const std::uint32_t delta = a_start - e.offset;
            if ((delta != 0 && delta != name) || name + 8 > e.size) continue;
            if (name + 4 > want) return false;
            std::memcpy(&original, head + name, 4);
        } else {
            if (e.offset != a_start || e.size < 8) continue;
            if (!ReadAt(arc.handle, e.offset, &original, 4)) return false;
        }
        if (original != a_total) continue;
        // Records sharing one blob (identical files packed once) are one entry.
        if (match && (match->archive != e.archive || match->offset != e.offset)) return false;
        match = &e;
        skip = name;
    }
    if (!match || !(a_anyArchive || a_index.archives[match->archive].repacked)) return false;
    if (a_from) *a_from = &a_index.archives[match->archive];
    a_buf.resize(match->size - skip);
    return ReadAt(a_index.archives[match->archive].handle, std::uint64_t{ match->offset } + skip, a_buf.data(),
        match->size - skip);
}
}  // namespace ArchiveIndex
