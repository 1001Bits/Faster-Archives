#pragma once

// Skyrim SE/AE/VR BSA (version 105) layout and a cheap inspection pass.
// Game-independent: shared by the plugin, the repack tool and the tests.
//
// A compressed entry's stored blob is
//   [bstring full path]   only when the archive sets kEmbeddedNames
//   [u32 original size]
//   [LZ4 frame]
// Bethesda's archives mix frame layouts per entry: linked or independent
// blocks of 64 KiB to 4 MiB. Only independent blocks of at most 256 KiB can be
// decoded in parallel; the repacker rewrites the large entries that use
// anything else and keeps every other entry byte for byte.

#include "Lz4Blocks.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace Bsa
{
#pragma pack(push, 1)
struct Header
{
    char magic[4];  // "BSA\0"
    std::uint32_t version;
    std::uint32_t folderOffset;  // size of this header
    std::uint32_t archiveFlags;
    std::uint32_t folderCount;
    std::uint32_t fileCount;
    std::uint32_t totalFolderNameLength;
    std::uint32_t totalFileNameLength;
    std::uint32_t fileFlags;
};
struct FolderRecord
{
    std::uint64_t nameHash;
    std::uint32_t count;
    std::uint32_t padding;
    std::uint64_t offset;  // this folder's file records + totalFileNameLength
};
struct FileRecord
{
    std::uint64_t nameHash;
    std::uint32_t size;  // stored size; kInvertCompression flips the archive's default
    std::uint32_t offset;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 36 && sizeof(FolderRecord) == 24 && sizeof(FileRecord) == 16);

inline constexpr std::uint32_t kVersion = 105;  // Skyrim SE, AE and VR
inline constexpr std::uint32_t kDirectoryStrings = 0x001;
inline constexpr std::uint32_t kFileStrings = 0x002;
inline constexpr std::uint32_t kCompressed = 0x004;
inline constexpr std::uint32_t kXbox360 = 0x040;
inline constexpr std::uint32_t kEmbeddedNames = 0x100;
inline constexpr std::uint32_t kSizeMask = 0x3FFFFFFF;
inline constexpr std::uint32_t kInvertCompression = 0x40000000;

// The longest head of a compressed blob needed to read its frame header:
// bstring, original size and the largest LZ4 frame header.
inline constexpr std::size_t kHeadBytes = 1 + 255 + 4 + 19;

struct Entry
{
    std::uint32_t offset{ 0 };  // absolute offset of the stored blob
    std::uint32_t size{ 0 };    // stored blob size
    bool compressed{ false };
    std::size_t record{ 0 };    // byte position of the file record's size field in Table::meta
};

// Header, folder and file records (verbatim, for rewriting) and every entry.
struct Table
{
    Header header{};
    std::vector<std::uint8_t> meta;  // everything before the file data
    std::vector<Entry> entries;      // in file record order
    std::uint64_t fileSize{ 0 };

    [[nodiscard]] bool EmbedNames() const noexcept { return (header.archiveFlags & kEmbeddedNames) != 0; }
};

// Reads the header and record tables. Without a_withNames the file name table
// is skipped (Table::meta then ends after the file records). With
// a_strictLayout=false (used by ArchiveIndex to index non-repacked archives
// for ambiguity checks), non-sequential folder layouts are still parsed by
// seeking to each folder's recorded offset. Returns an error message, empty on success.
inline std::string ReadTable(std::ifstream& a_in, Table& a_t, bool a_withNames = true, bool a_strictLayout = true)
{
    a_t = {};
    a_in.clear();
    a_in.seekg(0, std::ios::end);
    const auto end = static_cast<std::streamoff>(a_in.tellg());
    if (end < 0)
        return "cannot read";
    a_t.fileSize = static_cast<std::uint64_t>(end);
    a_in.seekg(0);
    const auto append = [&](std::size_t a_n) {
        if (a_t.meta.size() + a_n > a_t.fileSize)
            return false;
        const auto at = a_t.meta.size();
        a_t.meta.resize(at + a_n);
        a_in.read(reinterpret_cast<char*>(a_t.meta.data() + at), static_cast<std::streamsize>(a_n));
        return static_cast<std::size_t>(a_in.gcount()) == a_n;
    };

    if (!append(sizeof(Header)))
        return "not a BSA archive";
    std::memcpy(&a_t.header, a_t.meta.data(), sizeof(Header));
    const auto& h = a_t.header;
    if (std::memcmp(h.magic, "BSA\0", 4) != 0)
        return "not a BSA archive";
    if (h.version != kVersion)
        return "BSA version " + std::to_string(h.version) + " (only Skyrim SE, AE and VR archives, version 105, are repacked)";
    if (h.archiveFlags & kXbox360)
        return "Xbox 360 archive";
    if (h.folderOffset != sizeof(Header))
        return "unexpected header size";
    if (std::uint64_t{ h.folderCount } * sizeof(FolderRecord) > a_t.fileSize ||
        std::uint64_t{ h.fileCount } * sizeof(FileRecord) > a_t.fileSize)
        return "corrupt record counts";
    if (!append(std::size_t{ h.folderCount } * sizeof(FolderRecord)))
        return "truncated folder records";

    const bool defaultCompressed = (h.archiveFlags & kCompressed) != 0;
    std::uint64_t files = 0;
    a_t.entries.reserve(h.fileCount);
    for (std::uint32_t f = 0; f < h.folderCount; ++f) {
        FolderRecord folder;
        std::memcpy(&folder, a_t.meta.data() + sizeof(Header) + std::size_t{ f } * sizeof(FolderRecord), sizeof(folder));
        // Each folder's file records follow the previous folder's; the record
        // says where, plus the file name table's length. Anything else is a
        // layout this tool does not rewrite, though indexing can still seek.
        const std::uint64_t expectedOffset = a_t.meta.size() + std::uint64_t{ h.totalFileNameLength };
        if (folder.offset != expectedOffset) {
            if (a_strictLayout)
                return "unexpected folder layout";
            if (folder.offset < h.totalFileNameLength)
                return "unexpected folder layout";
            const std::uint64_t filePos = folder.offset - h.totalFileNameLength;
            if (filePos >= a_t.fileSize)
                return "unexpected folder layout";
            a_in.clear();
            a_in.seekg(static_cast<std::streamoff>(filePos));
            if (h.archiveFlags & kDirectoryStrings) {
                std::uint8_t length = 0;
                a_in.read(reinterpret_cast<char*>(&length), 1);
                if (a_in.gcount() != 1)
                    return "truncated folder names";
                a_in.seekg(static_cast<std::streamoff>(length), std::ios::cur);
            }
            files += folder.count;
            if (files > h.fileCount)
                return "corrupt file counts";
            std::vector<FileRecord> recs(folder.count);
            const auto bytes = std::size_t{ folder.count } * sizeof(FileRecord);
            a_in.read(reinterpret_cast<char*>(recs.data()), static_cast<std::streamsize>(bytes));
            if (static_cast<std::size_t>(a_in.gcount()) != bytes)
                return "truncated file records";
            for (const auto& r : recs) {
                Entry e;
                e.offset = r.offset;
                e.size = r.size & kSizeMask;
                e.compressed = defaultCompressed != ((r.size & kInvertCompression) != 0);
                a_t.entries.push_back(e);
            }
            continue;
        }
        if (h.archiveFlags & kDirectoryStrings) {
            if (!append(1))
                return "truncated folder names";
            const std::size_t length = a_t.meta.back();
            if (!append(length))
                return "truncated folder names";
        }
        files += folder.count;
        if (files > h.fileCount)
            return "corrupt file counts";
        const auto first = a_t.meta.size();
        if (!append(std::size_t{ folder.count } * sizeof(FileRecord)))
            return "truncated file records";
        for (std::uint32_t i = 0; i < folder.count; ++i) {
            const auto at = first + std::size_t{ i } * sizeof(FileRecord);
            FileRecord r;
            std::memcpy(&r, a_t.meta.data() + at, sizeof(r));
            Entry e;
            e.offset = r.offset;
            e.size = r.size & kSizeMask;
            e.compressed = defaultCompressed != ((r.size & kInvertCompression) != 0);
            e.record = at + offsetof(FileRecord, size);
            a_t.entries.push_back(e);
        }
    }
    if (files != h.fileCount)
        return "corrupt file counts";
    const std::uint64_t namesEnd = a_t.meta.size() + ((h.archiveFlags & kFileStrings) ? h.totalFileNameLength : 0u);
    if (a_withNames && !append(static_cast<std::size_t>(namesEnd - a_t.meta.size())))
        return "truncated file names";
    for (const auto& e : a_t.entries) {
        if ((a_strictLayout && e.offset < namesEnd) || std::uint64_t{ e.offset } + e.size > a_t.fileSize)
            return "entry data outside the archive";
    }
    return {};
}

// Identifies one version of an archive: its size and a hash (FNV-1a) of its
// header and record tables, which change with every added, removed or resized
// file. Never the file time: Vortex re-dates the base game archives.
struct Fingerprint
{
    std::uint64_t size{ 0 };
    std::uint64_t tableHash{ 0 };

    [[nodiscard]] bool operator==(const Fingerprint&) const noexcept = default;
};

[[nodiscard]] inline std::uint64_t TableHash(const Table& a_t) noexcept
{
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (const auto b : a_t.meta) {
        h ^= b;
        h *= 0x100000001b3ull;
    }
    return h;
}

[[nodiscard]] inline std::optional<Fingerprint> Identify(const std::filesystem::path& a_path)
{
    std::ifstream in(a_path, std::ios::binary);
    Table t;
    if (!in || !ReadTable(in, t, false).empty())
        return std::nullopt;
    return Fingerprint{ t.fileSize, TableHash(t) };
}

// The parts of a compressed entry's blob.
struct Compressed
{
    std::size_t nameBytes{ 0 };     // embedded bstring, kept verbatim
    std::uint32_t original{ 0 };    // decoded size
    std::size_t frame{ 0 };         // offset of the LZ4 frame within the blob
};

[[nodiscard]] inline bool SplitCompressed(const std::uint8_t* a_blob, std::size_t a_size, bool a_embedNames,
    Compressed& a_c) noexcept
{
    std::size_t at = 0;
    if (a_embedNames) {
        if (a_size < 1)
            return false;
        at = std::size_t{ 1 } + a_blob[0];
    }
    if (at + 4 > a_size)
        return false;
    a_c.nameBytes = at;
    std::memcpy(&a_c.original, a_blob + at, 4);
    a_c.frame = at + 4;
    return true;
}

// How the game decodes one compressed entry.
enum class Form
{
    kSmall,     // 256 KiB or less: decodes fast on one core, kept as it is
    kSerial,    // one core: linked blocks, or blocks larger than 256 KiB
    kParallel,  // independent blocks of at most 256 KiB
};

[[nodiscard]] inline Form FormOf(std::uint32_t a_original, const Lz4Blocks::Header& a_frame) noexcept
{
    if (a_original <= Lz4Blocks::kParallelBlockMax)
        return Form::kSmall;
    return a_frame.Parallel() ? Form::kParallel : Form::kSerial;
}

enum class Codec
{
    kNone,      // no compressed entries
    kSmall,     // only small compressed entries: nothing to gain
    kSerial,    // large entries decoded on one core: repacking makes them parallel
    kParallel,  // large entries decodable in parallel (repacked)
};

struct Info
{
    std::uint64_t fileSize{ 0 };
    std::uint64_t tableHash{ 0 };  // see Fingerprint
    std::uint64_t compressedEntries{ 0 };
    std::uint64_t packedBytes{ 0 };   // stored size of compressed entries
    std::uint64_t storedEntries{ 0 };  // stored uncompressed
    std::uint64_t storedBytes{ 0 };
    Codec codec{ Codec::kNone };

    [[nodiscard]] bool NeedsRepack() const noexcept { return codec == Codec::kSerial; }
    [[nodiscard]] Fingerprint Identity() const noexcept { return { fileSize, tableHash }; }

    // Conservative size after repacking. LZ4 HC in 64 KiB independent blocks
    // measured 1-3% larger than Bethesda's frames; round up so the space check
    // errs on the safe side.
    [[nodiscard]] std::uint64_t EstimatedLz4Size() const noexcept
    {
        return fileSize + packedBytes / 10 + (64u << 10);
    }
};

// The compressed entries Inspect reads, from their stored sizes in table order
// (indices into a_sizes). The repacker rewrites whole archives, and the large
// entries are the ones that matter: 8 spread over the table plus the 16
// largest decide. A partial repack (Repack::Convert) re-encodes these first.
[[nodiscard]] inline std::vector<std::size_t> SampleOf(const std::vector<std::uint32_t>& a_sizes)
{
    std::vector<std::size_t> picks;
    if (a_sizes.empty())
        return picks;
    for (std::size_t i = 0; i < 8; ++i)
        picks.push_back(i * (a_sizes.size() - 1) / 7);
    std::vector<std::size_t> bySize(a_sizes.size());
    for (std::size_t i = 0; i < bySize.size(); ++i) bySize[i] = i;
    const auto top = (std::min)(bySize.size(), std::size_t{ 16 });
    std::partial_sort(bySize.begin(), bySize.begin() + static_cast<std::ptrdiff_t>(top), bySize.end(),
        [&](std::size_t a, std::size_t b) { return a_sizes[a] > a_sizes[b]; });
    picks.insert(picks.end(), bySize.begin(), bySize.begin() + static_cast<std::ptrdiff_t>(top));
    return picks;
}

// Header, record tables and the first bytes of the largest and a spread of
// other compressed entries.
inline std::optional<Info> Inspect(const std::filesystem::path& a_path, std::string* a_error = nullptr)
{
    std::ifstream in(a_path, std::ios::binary);
    if (!in) {
        if (a_error) *a_error = "cannot open";
        return std::nullopt;
    }
    Table t;
    if (auto err = ReadTable(in, t, false); !err.empty()) {
        if (a_error) *a_error = err;
        return std::nullopt;
    }
    Info info;
    info.fileSize = t.fileSize;
    info.tableHash = TableHash(t);
    std::vector<const Entry*> compressed;
    for (const auto& e : t.entries) {
        if (!e.compressed) {
            ++info.storedEntries;
            info.storedBytes += e.size;
            continue;
        }
        ++info.compressedEntries;
        info.packedBytes += e.size;
        compressed.push_back(&e);
    }
    if (compressed.empty())
        return info;

    std::vector<std::uint32_t> sizes;
    sizes.reserve(compressed.size());
    for (const auto* e : compressed) sizes.push_back(e->size);

    bool serial = false, parallel = false;
    for (const auto pick : SampleOf(sizes)) {
        const auto* e = compressed[pick];
        std::uint8_t head[kHeadBytes]{};
        const auto n = (std::min)(std::size_t{ e->size }, sizeof(head));
        in.clear();
        in.seekg(static_cast<std::streamoff>(e->offset));
        in.read(reinterpret_cast<char*>(head), static_cast<std::streamsize>(n));
        Compressed c;
        Lz4Blocks::Header frame;
        if (static_cast<std::size_t>(in.gcount()) != n || !SplitCompressed(head, n, t.EmbedNames(), c) ||
            !Lz4Blocks::ParseHeader(head + c.frame, n - c.frame, frame)) {
            if (a_error) *a_error = "compressed entries are not LZ4 frames";
            return std::nullopt;
        }
        const auto form = FormOf(c.original, frame);
        serial |= form == Form::kSerial;
        parallel |= form == Form::kParallel;
    }
    info.codec = serial ? Codec::kSerial : parallel ? Codec::kParallel : Codec::kSmall;
    return info;
}
}  // namespace Bsa
