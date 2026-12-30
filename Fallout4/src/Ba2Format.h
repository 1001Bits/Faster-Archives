#pragma once

// Fallout 4 BA2 (BTDX) and geometry (.csg, bcsg) container layouts and a cheap
// inspection pass. Game-independent: shared by the plugin, the repack tool and
// the tests.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace Ba2
{
#pragma pack(push, 1)
struct Header
{
    char magic[4];  // "BTDX"
    std::uint32_t version;
    char type[4];   // "GNRL" / "DX10"
    std::uint32_t fileCount;
    std::uint64_t nameTableOffset;
};
struct GnrlRecord
{
    std::uint32_t nameHash;
    char ext[4];
    std::uint32_t dirHash;
    std::uint32_t flags;
    std::uint64_t offset;
    std::uint32_t packedSize;  // 0 = stored uncompressed
    std::uint32_t unpackedSize;
    std::uint32_t align;
};
struct Dx10Record
{
    std::uint32_t nameHash;
    char ext[4];
    std::uint32_t dirHash;
    std::uint8_t unk8;
    std::uint8_t numChunks;
    std::uint16_t chunkHeaderSize;
    std::uint16_t height;
    std::uint16_t width;
    std::uint8_t numMips;
    std::uint8_t format;
    std::uint8_t isCubemap;
    std::uint8_t tileMode;
};
struct Dx10Chunk
{
    std::uint64_t offset;
    std::uint32_t packedSize;  // 0 = stored uncompressed
    std::uint32_t unpackedSize;
    std::uint16_t startMip;
    std::uint16_t endMip;
    std::uint32_t align;
};
struct CsgHeader
{
    char magic[4];            // "bcsg"
    std::uint32_t shapeCount; // 20-byte shape records after the page table
    std::uint32_t pageCount;  // compressed 64 KiB pages
};
struct CsgPage
{
    std::uint32_t packedSize;
    std::uint32_t offset;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 24 && sizeof(GnrlRecord) == 36 &&
              sizeof(Dx10Record) == 24 && sizeof(Dx10Chunk) == 24 &&
              sizeof(CsgHeader) == 12 && sizeof(CsgPage) == 8);

inline constexpr std::uint32_t kCsgPageRawBytes = 0x10000u;
inline constexpr std::size_t kCsgShapeRecordSize = 20;

// LZ4 frame magic 0x184D2204, little-endian on disk.
[[nodiscard]] inline bool IsLz4Frame(const std::uint8_t* a_p, std::size_t a_n) noexcept
{
    return a_n >= 4 && a_p[0] == 0x04 && a_p[1] == 0x22 && a_p[2] == 0x4D && a_p[3] == 0x18;
}

enum class Codec
{
    kNone,   // no compressed entries: nothing to repack, nothing to decode
    kZlib,   // the game's own format
    kLz4,    // repacked
    kMixed,  // sampled entries disagree
};

// One stored payload as it appears in the record table.
struct Entry
{
    std::uint64_t offset;
    std::uint32_t packedSize;
    std::uint32_t unpackedSize;
};

// Header, record table (verbatim bytes, for rewriting) and every payload.
struct Table
{
    Header header{};
    CsgHeader csgHeader{};
    std::vector<std::uint8_t> records;
    std::vector<Entry> entries;
    std::vector<std::size_t> offsetFields;  // byte position of each entry's offset field in records (or CsgPage start for .csg)
    bool dx10{ false };
    bool csg{ false };
};

// Reads header and record table. Returns an error message, empty on success.
inline std::string ReadTable(std::ifstream& a_in, Table& a_t)
{
    a_t = {};
    a_in.seekg(0);
    a_in.read(reinterpret_cast<char*>(&a_t.csgHeader), sizeof(CsgHeader));
    if (a_in.gcount() == sizeof(CsgHeader) && std::memcmp(a_t.csgHeader.magic, "bcsg", 4) == 0) {
        a_t.csg = true;
        if (a_t.csgHeader.pageCount == 0 || a_t.csgHeader.pageCount > (1u << 24) ||
            a_t.csgHeader.shapeCount > (1u << 26))
            return "invalid CSG header";
        const std::size_t pageBytes = std::size_t{ a_t.csgHeader.pageCount } * sizeof(CsgPage);
        const std::size_t shapeBytes = std::size_t{ a_t.csgHeader.shapeCount } * kCsgShapeRecordSize;
        a_t.records.resize(pageBytes + shapeBytes);
        a_in.read(reinterpret_cast<char*>(a_t.records.data()), static_cast<std::streamsize>(a_t.records.size()));
        if (static_cast<std::size_t>(a_in.gcount()) != a_t.records.size())
            return "truncated CSG table";
        a_t.entries.reserve(a_t.csgHeader.pageCount);
        a_t.offsetFields.reserve(a_t.csgHeader.pageCount);
        for (std::uint32_t i = 0; i < a_t.csgHeader.pageCount; ++i) {
            CsgPage p;
            std::memcpy(&p, a_t.records.data() + i * sizeof(CsgPage), sizeof(p));
            if (p.packedSize == 0 || p.packedSize > 2 * kCsgPageRawBytes)
                return "invalid CSG page size";
            a_t.entries.push_back({ p.offset, p.packedSize, kCsgPageRawBytes });
            a_t.offsetFields.push_back(i * sizeof(CsgPage));
        }
        if (a_t.entries.front().offset != sizeof(CsgHeader) + a_t.records.size())
            return "unexpected CSG data offset";
        return {};
    }
    a_in.clear();
    a_in.seekg(0);
    a_in.read(reinterpret_cast<char*>(&a_t.header), sizeof(Header));
    if (a_in.gcount() != sizeof(Header) || std::memcmp(a_t.header.magic, "BTDX", 4) != 0)
        return "not a BA2 or CSG archive";
    const auto v = a_t.header.version;
    if (v != 1 && v != 7 && v != 8)
        return "unsupported BA2 version " + std::to_string(v);
    const bool gnrl = std::memcmp(a_t.header.type, "GNRL", 4) == 0;
    a_t.dx10 = std::memcmp(a_t.header.type, "DX10", 4) == 0;
    if (!gnrl && !a_t.dx10)
        return "unsupported archive type";

    if (gnrl) {
        a_t.records.resize(std::size_t{ a_t.header.fileCount } * sizeof(GnrlRecord));
        a_in.read(reinterpret_cast<char*>(a_t.records.data()), static_cast<std::streamsize>(a_t.records.size()));
        if (static_cast<std::size_t>(a_in.gcount()) != a_t.records.size())
            return "truncated record table";
        for (std::uint32_t i = 0; i < a_t.header.fileCount; ++i) {
            GnrlRecord r;
            std::memcpy(&r, a_t.records.data() + i * sizeof(GnrlRecord), sizeof(r));
            a_t.entries.push_back({ r.offset, r.packedSize, r.unpackedSize });
            a_t.offsetFields.push_back(i * sizeof(GnrlRecord) + offsetof(GnrlRecord, offset));
        }
        return {};
    }
    for (std::uint32_t i = 0; i < a_t.header.fileCount; ++i) {
        Dx10Record r;
        a_in.read(reinterpret_cast<char*>(&r), sizeof(r));
        if (a_in.gcount() != sizeof(r))
            return "truncated DX10 record table";
        const auto base = a_t.records.size();
        a_t.records.resize(base + sizeof(r) + std::size_t{ r.numChunks } * sizeof(Dx10Chunk));
        std::memcpy(a_t.records.data() + base, &r, sizeof(r));
        for (std::uint8_t c = 0; c < r.numChunks; ++c) {
            Dx10Chunk ch;
            a_in.read(reinterpret_cast<char*>(&ch), sizeof(ch));
            if (a_in.gcount() != sizeof(ch))
                return "truncated DX10 chunk table";
            const auto at = base + sizeof(r) + c * sizeof(Dx10Chunk);
            std::memcpy(a_t.records.data() + at, &ch, sizeof(ch));
            a_t.entries.push_back({ ch.offset, ch.packedSize, ch.unpackedSize });
            a_t.offsetFields.push_back(at + offsetof(Dx10Chunk, offset));
        }
    }
    return {};
}

// Identifies one version of an archive: its size and a hash (FNV-1a) of its
// header and record table, which change with every added, removed or resized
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
    const auto mix = [&h](const std::uint8_t* a_p, std::size_t a_n) {
        for (std::size_t i = 0; i < a_n; ++i) {
            h ^= a_p[i];
            h *= 0x100000001b3ull;
        }
    };
    if (a_t.csg)
        mix(reinterpret_cast<const std::uint8_t*>(&a_t.csgHeader), sizeof(a_t.csgHeader));
    else
        mix(reinterpret_cast<const std::uint8_t*>(&a_t.header), sizeof(a_t.header));
    mix(a_t.records.data(), a_t.records.size());
    return h;
}

[[nodiscard]] inline std::optional<Fingerprint> Identify(const std::filesystem::path& a_path)
{
    std::ifstream in(a_path, std::ios::binary);
    Table t;
    if (!in || !ReadTable(in, t).empty())
        return std::nullopt;
    std::error_code ec;
    const auto size = std::filesystem::file_size(a_path, ec);
    if (ec)
        return std::nullopt;
    return Fingerprint{ size, TableHash(t) };
}

struct Info
{
    std::uint32_t version{ 0 };
    bool dx10{ false };
    bool csg{ false };
    std::uint64_t fileSize{ 0 };
    std::uint64_t tableHash{ 0 };  // see Fingerprint
    std::uint64_t compressedEntries{ 0 };
    std::uint64_t packedBytes{ 0 };  // stored size of compressed entries
    std::uint64_t rawBytes{ 0 };     // their unpacked size
    std::uint64_t storedEntries{ 0 };  // stored uncompressed (packed size 0)
    std::uint64_t storedBytes{ 0 };    // their size
    Codec codec{ Codec::kNone };

    [[nodiscard]] Fingerprint Identity() const noexcept { return { fileSize, tableHash }; }

    // Every chunk of a compressed DX10 archive must stay compressed: the
    // texture streamer fails a stored chunk there and the texture never
    // finishes loading (the game's own archives never contain one). Early
    // LZ4 repacks of the prototype stored the chunks LZ4 could not shrink.
    [[nodiscard]] bool HasStoredTextureChunks() const noexcept
    {
        return dx10 && compressedEntries != 0 && storedEntries != 0;
    }

    [[nodiscard]] bool IsRepacked() const noexcept { return codec == Codec::kLz4; }

    // Archives the repacker (re)writes: zlib ones, and LZ4 ones with stored texture chunks.
    [[nodiscard]] bool NeedsRepack() const noexcept
    {
        return codec == Codec::kZlib || codec == Codec::kMixed || (codec == Codec::kLz4 && HasStoredTextureChunks());
    }

    // Conservative size after repacking. Measured on the game's archives LZ4
    // frames are 7-12% larger than zlib for textures and 21-23% for general
    // archives and .csg geometry; round up so the space check errs on the
    // safe side.
    // Texture chunks that cannot shrink become LZ4 frames: under 1% larger.
    [[nodiscard]] std::uint64_t EstimatedLz4Size() const noexcept
    {
        const std::uint64_t stored = dx10 && storedBytes ? storedBytes / 100 + (64u << 10) : 0;
        if (codec == Codec::kLz4)  // only its stored texture chunks change
            return fileSize + stored;
        const std::uint64_t growth = dx10 ? packedBytes * 15 / 100 : packedBytes * 30 / 100;
        return fileSize + growth + stored;
    }
};

// Header + record table + the first bytes of a few compressed payloads.
inline std::optional<Info> Inspect(const std::filesystem::path& a_path, std::string* a_error = nullptr)
{
    std::ifstream in(a_path, std::ios::binary);
    if (!in) {
        if (a_error) *a_error = "cannot open";
        return std::nullopt;
    }
    Table t;
    if (auto err = ReadTable(in, t); !err.empty()) {
        if (a_error) *a_error = err;
        return std::nullopt;
    }
    Info info;
    info.version = t.header.version;
    info.dx10 = t.dx10;
    info.csg = t.csg;
    info.tableHash = TableHash(t);
    std::error_code ec;
    info.fileSize = std::filesystem::file_size(a_path, ec);
    std::vector<const Entry*> compressed;
    for (const auto& e : t.entries) {
        if (e.packedSize == 0) {
            ++info.storedEntries;
            info.storedBytes += e.unpackedSize;
            continue;
        }
        ++info.compressedEntries;
        info.packedBytes += e.packedSize;
        info.rawBytes += e.unpackedSize;
        compressed.push_back(&e);
    }
    if (compressed.empty())
        return info;

    // The repacker converts whole archives, so sampling a spread of entries
    // is enough to classify one; a disagreement is reported as mixed.
    bool sawZlib = false, sawLz4 = false;
    const std::size_t picks[] = { 0, compressed.size() / 2, compressed.size() - 1 };
    for (const auto idx : picks) {
        std::uint8_t head[4]{};
        in.seekg(static_cast<std::streamoff>(compressed[idx]->offset));
        in.read(reinterpret_cast<char*>(head), sizeof(head));
        if (in.gcount() != sizeof(head)) {
            if (a_error) *a_error = "truncated entry data";
            return std::nullopt;
        }
        (IsLz4Frame(head, sizeof(head)) ? sawLz4 : sawZlib) = true;
    }
    info.codec = sawZlib && sawLz4 ? Codec::kMixed : (sawLz4 ? Codec::kLz4 : Codec::kZlib);
    return info;
}
}  // namespace Ba2
