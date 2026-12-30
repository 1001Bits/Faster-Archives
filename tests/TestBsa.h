#pragma once

// Synthetic Skyrim SE archives for the tests, laid out like Bethesda's
// (folder records, file record blocks, file names, then data in record order).

#include "BsaFormat.h"
#include "RepackEngine.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include <lz4frame.h>

namespace TestBsa
{
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

inline bool g_failed = false;
inline void Check(bool a_ok, const char* a_expr, int a_line)
{
    if (a_ok) return;
    g_failed = true;
    std::fprintf(stderr, "CHECK failed at line %d: %s\n", a_line, a_expr);
}
#define CHECK(expr) TestBsa::Check(static_cast<bool>(expr), #expr, __LINE__)

inline Bytes Payload(std::size_t a_n, unsigned a_seed)  // compressible
{
    std::mt19937 rng(a_seed);
    Bytes v(a_n);
    for (std::size_t i = 0; i < a_n; ++i)
        v[i] = static_cast<std::uint8_t>((i / 5) % 31 + ((rng() & 0x0F) == 0 ? rng() : 0));
    return v;
}

inline Bytes Noise(std::size_t a_n, unsigned a_seed)  // nothing to compress
{
    std::mt19937 rng(a_seed);
    Bytes v(a_n);
    for (auto& b : v) b = static_cast<std::uint8_t>(rng());
    return v;
}

enum class Store
{
    kRaw,       // uncompressed
    kLinked,    // linked 64 KiB blocks, like many of Bethesda's frames
    kBig,       // independent 4 MiB blocks, like Bethesda's large textures
    kParallel,  // the repacker's frame
    kLegacy,    // the Python prototype's frame: independent 256 KiB blocks
};

inline Bytes Frame(const Bytes& a_raw, Store a_store)
{
    if (a_store == Store::kParallel)
        return Repack::EncodeFrame(a_raw.data(), a_raw.size());
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = a_store == Store::kBig ? LZ4F_max4MB : a_store == Store::kLegacy ? LZ4F_max256KB : LZ4F_max64KB;
    prefs.frameInfo.blockMode = a_store == Store::kLinked ? LZ4F_blockLinked : LZ4F_blockIndependent;
    if (a_store == Store::kLegacy) prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
    Bytes out(LZ4F_compressFrameBound(a_raw.size(), &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), a_raw.data(), a_raw.size(), &prefs);
    CHECK(!LZ4F_isError(n));
    out.resize(LZ4F_isError(n) ? 0 : n);
    return out;
}

struct File
{
    std::string folder;
    std::string name;
    Bytes raw;
    Store store{ Store::kLinked };
};

template <class T>
void Put(Bytes& a_b, const T& a_v)
{
    const auto* p = reinterpret_cast<const std::uint8_t*>(&a_v);
    a_b.insert(a_b.end(), p, p + sizeof(T));
}

inline void WriteFile(const fs::path& a_p, const Bytes& a_b)
{
    std::ofstream out(a_p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(a_b.data()), static_cast<std::streamsize>(a_b.size()));
}

inline Bytes ReadFile(const fs::path& a_p)
{
    std::ifstream in(a_p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Files sharing a folder must be adjacent. With a_shareFirstTwo the second
// file's record points at the first file's data (identical files packed once).
inline void Make(const fs::path& a_p, const std::vector<File>& a_files, bool a_embedNames = false,
    std::uint32_t a_version = Bsa::kVersion, bool a_shareFirstTwo = false)
{
    std::vector<std::pair<std::string, std::vector<std::size_t>>> folders;
    for (std::size_t i = 0; i < a_files.size(); ++i) {
        if (folders.empty() || folders.back().first != a_files[i].folder)
            folders.push_back({ a_files[i].folder, {} });
        folders.back().second.push_back(i);
    }
    bool anyCompressed = false;
    for (const auto& f : a_files) anyCompressed |= f.store != Store::kRaw;

    std::vector<Bytes> blobs;
    for (const auto& f : a_files) {
        Bytes blob;
        if (a_embedNames) {
            const auto path = f.folder + "\\" + f.name;
            blob.push_back(static_cast<std::uint8_t>(path.size()));
            blob.insert(blob.end(), path.begin(), path.end());
        }
        if (f.store == Store::kRaw) {
            blob.insert(blob.end(), f.raw.begin(), f.raw.end());
        } else {
            Put(blob, static_cast<std::uint32_t>(f.raw.size()));
            const auto frame = Frame(f.raw, f.store);
            blob.insert(blob.end(), frame.begin(), frame.end());
        }
        blobs.push_back(std::move(blob));
    }

    std::uint32_t folderNames = 0, fileNames = 0;
    for (const auto& [name, files] : folders) folderNames += static_cast<std::uint32_t>(name.size() + 1);
    for (const auto& f : a_files) fileNames += static_cast<std::uint32_t>(f.name.size() + 1);

    Bsa::Header h{};
    std::memcpy(h.magic, "BSA\0", 4);
    h.version = a_version;
    h.folderOffset = sizeof(Bsa::Header);
    h.archiveFlags = Bsa::kDirectoryStrings | Bsa::kFileStrings | (anyCompressed ? Bsa::kCompressed : 0u) |
                     (a_embedNames ? Bsa::kEmbeddedNames : 0u);
    h.folderCount = static_cast<std::uint32_t>(folders.size());
    h.fileCount = static_cast<std::uint32_t>(a_files.size());
    h.totalFolderNameLength = folderNames;
    h.totalFileNameLength = fileNames;

    std::size_t meta = sizeof(Bsa::Header) + folders.size() * sizeof(Bsa::FolderRecord);
    for (const auto& [name, files] : folders) meta += 1 + name.size() + 1 + files.size() * sizeof(Bsa::FileRecord);
    meta += fileNames;
    std::vector<std::uint32_t> offsets;
    std::uint64_t cursor = meta;
    for (std::size_t i = 0; i < blobs.size(); ++i) {
        if (a_shareFirstTwo && i == 1) {
            offsets.push_back(offsets[0]);
            continue;
        }
        offsets.push_back(static_cast<std::uint32_t>(cursor));
        cursor += blobs[i].size();
    }

    Bytes out;
    Put(out, h);
    std::uint64_t block = sizeof(Bsa::Header) + folders.size() * sizeof(Bsa::FolderRecord);
    for (std::size_t f = 0; f < folders.size(); ++f) {
        Bsa::FolderRecord r{};
        r.nameHash = 0x1000 + f;
        r.count = static_cast<std::uint32_t>(folders[f].second.size());
        r.offset = block + fileNames;
        Put(out, r);
        block += 1 + folders[f].first.size() + 1 + folders[f].second.size() * sizeof(Bsa::FileRecord);
    }
    for (const auto& [name, files] : folders) {
        out.push_back(static_cast<std::uint8_t>(name.size() + 1));
        out.insert(out.end(), name.begin(), name.end());
        out.push_back(0);
        for (const auto i : files) {
            const auto& blob = blobs[a_shareFirstTwo && i == 1 ? 0 : i];
            Bsa::FileRecord r{};
            r.nameHash = 0x2000 + i;
            const bool compressed = a_files[i].store != Store::kRaw;
            r.size = static_cast<std::uint32_t>(blob.size()) | (compressed != anyCompressed ? Bsa::kInvertCompression : 0u);
            r.offset = offsets[i];
            Put(out, r);
        }
    }
    for (const auto& f : a_files) {
        out.insert(out.end(), f.name.begin(), f.name.end());
        out.push_back(0);
    }
    for (std::size_t i = 0; i < blobs.size(); ++i)
        if (!(a_shareFirstTwo && i == 1)) out.insert(out.end(), blobs[i].begin(), blobs[i].end());
    WriteFile(a_p, out);
}

// Every entry's unpacked bytes (embedded names dropped), whatever its frame layout.
inline std::vector<Bytes> Contents(const fs::path& a_p)
{
    std::ifstream in(a_p, std::ios::binary);
    Bsa::Table t;
    if (!Bsa::ReadTable(in, t).empty()) return {};
    std::vector<Bytes> out;
    for (const auto& e : t.entries) {
        Bytes blob(e.size);
        in.seekg(static_cast<std::streamoff>(e.offset));
        in.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
        const std::size_t name = t.EmbedNames() ? (blob.empty() ? 0 : std::size_t{ 1 } + blob[0]) : 0;
        CHECK(name <= blob.size());
        if (!e.compressed) {
            out.emplace_back(blob.begin() + static_cast<std::ptrdiff_t>((std::min)(name, blob.size())), blob.end());
            continue;
        }
        Bsa::Compressed c;
        Bytes raw;
        bool ok = false;
        if (Bsa::SplitCompressed(blob.data(), blob.size(), t.EmbedNames(), c)) {
            raw.resize(c.original);
            LZ4F_dctx* ctx = nullptr;
            LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION);
            std::size_t o = raw.size(), i = blob.size() - c.frame;
            const auto rc = LZ4F_decompress(ctx, raw.data(), &o, blob.data() + c.frame, &i, nullptr);
            LZ4F_freeDecompressionContext(ctx);
            ok = rc == 0 && o == raw.size();
            if (!ok) raw.clear();
        }
        CHECK(ok);
        out.push_back(std::move(raw));
    }
    return out;
}

// The stored blob of entry a_index, byte for byte.
inline Bytes Blob(const fs::path& a_p, std::size_t a_index)
{
    std::ifstream in(a_p, std::ios::binary);
    Bsa::Table t;
    if (!Bsa::ReadTable(in, t).empty() || a_index >= t.entries.size()) return {};
    Bytes blob(t.entries[a_index].size);
    in.seekg(static_cast<std::streamoff>(t.entries[a_index].offset));
    in.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    return blob;
}

// Everything except entry offsets and sizes: header, folder records, names, hashes, flags.
inline bool SameMetadata(const fs::path& a_a, const fs::path& a_b)
{
    std::ifstream ia(a_a, std::ios::binary), ib(a_b, std::ios::binary);
    Bsa::Table ta, tb;
    if (!Bsa::ReadTable(ia, ta).empty() || !Bsa::ReadTable(ib, tb).empty()) return false;
    if (ta.meta.size() != tb.meta.size() || ta.entries.size() != tb.entries.size()) return false;
    for (std::size_t i = 0; i < ta.entries.size(); ++i) {
        // keep the flag bits of the size field, blank the size and offset
        for (auto* t : { &ta, &tb }) {
            auto* field = t->meta.data() + t->entries[i].record;
            std::uint32_t size = 0;
            std::memcpy(&size, field, 4);
            size &= ~Bsa::kSizeMask;
            std::memcpy(field, &size, 4);
            std::memset(field + 4, 0, 4);
        }
    }
    return ta.meta == tb.meta;
}

inline Bsa::Codec CodecOf(const fs::path& a_p)
{
    const auto i = Bsa::Inspect(a_p);
    return i ? i->codec : Bsa::Codec::kNone;
}
}  // namespace TestBsa
