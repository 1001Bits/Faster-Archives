#pragma once

// Synthetic Fallout 4 archives for the tests, laid out like the game's own:
// header, record table, payloads in record order, name table.

#include "Ba2Format.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include <lz4frame.h>
#include <zlib.h>

namespace TestBa2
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
#define CHECK(expr) TestBa2::Check(static_cast<bool>(expr), #expr, __LINE__)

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

inline Bytes Zlib(const Bytes& a_raw)
{
    uLongf n = compressBound(static_cast<uLong>(a_raw.size()));
    Bytes out(n);
    compress2(out.data(), &n, a_raw.data(), static_cast<uLong>(a_raw.size()), 6);
    out.resize(n);
    return out;
}

inline Bytes Lz4(const Bytes& a_raw)  // the repacker's frame settings
{
    LZ4F_preferences_t prefs{};
    prefs.frameInfo.blockSizeID = LZ4F_max64KB;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    Bytes out(LZ4F_compressFrameBound(a_raw.size(), &prefs));
    out.resize(LZ4F_compressFrame(out.data(), out.size(), a_raw.data(), a_raw.size(), &prefs));
    return out;
}

inline Bytes ReadFile(const fs::path& a_p)
{
    std::ifstream in(a_p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

inline void WriteFile(const fs::path& a_p, const Bytes& a_b)
{
    std::ofstream out(a_p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(a_b.data()), static_cast<std::streamsize>(a_b.size()));
}

inline Bytes Text(const std::string& a_s) { return Bytes(a_s.begin(), a_s.end()); }

template <class T>
void Put(Bytes& a_b, const T& a_v)
{
    const auto* p = reinterpret_cast<const std::uint8_t*>(&a_v);
    a_b.insert(a_b.end(), p, p + sizeof(T));
}

// Synthetic archive from given payloads: a_compressed[i] stored zlib (LZ4 with
// a_lz4, like an earlier repack), otherwise raw. DX10: two chunks per texture.
inline void MakeArchiveFrom(const fs::path& a_p, bool a_dx10, const std::vector<Bytes>& a_raw,
    const std::vector<bool>& a_compressed, bool a_lz4 = false, std::size_t a_zlibPadding = 0)
{
    std::vector<Bytes> stored;
    for (std::size_t i = 0; i < a_raw.size(); ++i) {
        stored.push_back(a_compressed[i] ? (a_lz4 ? Lz4(a_raw[i]) : Zlib(a_raw[i])) : a_raw[i]);
        if (a_compressed[i] && !a_lz4) stored.back().resize(stored.back().size() + a_zlibPadding);  // a tool that pads its entries
    }
    const std::size_t files = a_dx10 ? (a_raw.size() + 1) / 2 : a_raw.size();
    const std::size_t tableSize = a_dx10 ? files * sizeof(Ba2::Dx10Record) + a_raw.size() * sizeof(Ba2::Dx10Chunk)
                                         : files * sizeof(Ba2::GnrlRecord);
    std::uint64_t cursor = sizeof(Ba2::Header) + tableSize;
    std::vector<std::uint64_t> offsets;
    for (const auto& s : stored) {
        offsets.push_back(cursor);
        cursor += s.size();
    }

    Bytes out;
    Ba2::Header h{};
    std::memcpy(h.magic, "BTDX", 4);
    h.version = a_dx10 ? 7 : 8;
    std::memcpy(h.type, a_dx10 ? "DX10" : "GNRL", 4);
    h.fileCount = static_cast<std::uint32_t>(files);
    h.nameTableOffset = cursor;
    Put(out, h);
    if (a_dx10) {
        std::size_t e = 0;
        for (std::size_t f = 0; f < files; ++f) {
            Ba2::Dx10Record r{};
            r.nameHash = 0x1000u + static_cast<std::uint32_t>(f);
            std::memcpy(r.ext, "dds\0", 4);
            r.numChunks = static_cast<std::uint8_t>((std::min)(std::size_t{ 2 }, a_raw.size() - e));
            r.chunkHeaderSize = 24;
            r.height = r.width = 256;
            r.numMips = 9;
            r.format = 0x47;
            Put(out, r);
            for (std::uint8_t c = 0; c < r.numChunks; ++c, ++e) {
                Ba2::Dx10Chunk ch{};
                ch.offset = offsets[e];
                ch.packedSize = a_compressed[e] ? static_cast<std::uint32_t>(stored[e].size()) : 0u;
                ch.unpackedSize = static_cast<std::uint32_t>(a_raw[e].size());
                ch.startMip = c;
                ch.endMip = static_cast<std::uint16_t>(c + 1);
                ch.align = 0xBAADF00Du;
                Put(out, ch);
            }
        }
    } else {
        for (std::size_t i = 0; i < files; ++i) {
            Ba2::GnrlRecord r{};
            r.nameHash = 0x2000u + static_cast<std::uint32_t>(i);
            std::memcpy(r.ext, "nif\0", 4);
            r.dirHash = 0xABCD;
            r.offset = offsets[i];
            r.packedSize = a_compressed[i] ? static_cast<std::uint32_t>(stored[i].size()) : 0u;
            r.unpackedSize = static_cast<std::uint32_t>(a_raw[i].size());
            r.align = 0xBAADF00Du;
            Put(out, r);
        }
    }
    for (const auto& s : stored) out.insert(out.end(), s.begin(), s.end());
    for (std::size_t f = 0; f < files; ++f) {
        const std::string name = "meshes\\test\\file" + std::to_string(f) + (a_dx10 ? ".dds" : ".nif");
        Put(out, static_cast<std::uint16_t>(name.size()));
        out.insert(out.end(), name.begin(), name.end());
    }
    WriteFile(a_p, out);
}

// Synthetic archive: entries with a_compressed[i] stored zlib, otherwise raw.
inline void MakeArchive(const fs::path& a_p, bool a_dx10, const std::vector<std::size_t>& a_sizes,
    const std::vector<bool>& a_compressed, unsigned a_seed)
{
    std::vector<Bytes> raw;
    for (std::size_t i = 0; i < a_sizes.size(); ++i) raw.push_back(Payload(a_sizes[i], a_seed + static_cast<unsigned>(i)));
    MakeArchiveFrom(a_p, a_dx10, raw, a_compressed);
}

// Synthetic .csg geometry archive: 64 KiB compressed pages (last page 1..64 KiB)
// preceded by the page table and 20-byte shape directory records.
inline void MakeCsgFrom(const fs::path& a_p, const std::vector<Bytes>& a_pages, std::uint32_t a_shapes = 3,
    bool a_lz4 = false)
{
    std::vector<Bytes> stored;
    for (const auto& p : a_pages) stored.push_back(a_lz4 ? Lz4(p) : Zlib(p));
    const Bytes shapes = Payload(std::size_t{ a_shapes } * Ba2::kCsgShapeRecordSize, 777);
    std::uint32_t cursor = static_cast<std::uint32_t>(
        sizeof(Ba2::CsgHeader) + a_pages.size() * sizeof(Ba2::CsgPage) + shapes.size());
    Bytes out;
    Ba2::CsgHeader h{};
    std::memcpy(h.magic, "bcsg", 4);
    h.shapeCount = a_shapes;
    h.pageCount = static_cast<std::uint32_t>(a_pages.size());
    Put(out, h);
    for (const auto& s : stored) {
        Ba2::CsgPage page{ static_cast<std::uint32_t>(s.size()), cursor };
        Put(out, page);
        cursor += static_cast<std::uint32_t>(s.size());
    }
    out.insert(out.end(), shapes.begin(), shapes.end());
    for (const auto& s : stored) out.insert(out.end(), s.begin(), s.end());
    WriteFile(a_p, out);
}

// Every entry's unpacked bytes, whatever codec it is stored with.
inline std::vector<Bytes> Contents(const fs::path& a_p)
{
    std::ifstream in(a_p, std::ios::binary);
    Ba2::Table t;
    if (!Ba2::ReadTable(in, t).empty()) return {};
    std::vector<Bytes> out;
    for (std::size_t idx = 0; idx < t.entries.size(); ++idx) {
        const auto& e = t.entries[idx];
        const bool upTo = t.csg && idx + 1 == t.entries.size();
        Bytes stored(e.packedSize ? e.packedSize : e.unpackedSize);
        in.seekg(static_cast<std::streamoff>(e.offset));
        in.read(reinterpret_cast<char*>(stored.data()), static_cast<std::streamsize>(stored.size()));
        Bytes raw(e.unpackedSize);
        if (!e.packedSize) {
            raw = stored;
        } else if (Ba2::IsLz4Frame(stored.data(), stored.size())) {
            LZ4F_dctx* ctx = nullptr;
            LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION);
            std::size_t o = 0, pos = 0, rc = 1;
            while (rc != 0 && pos < stored.size()) {
                std::size_t outRem = raw.size() - o, inRem = stored.size() - pos;
                rc = LZ4F_decompress(ctx, raw.data() + o, &outRem, stored.data() + pos, &inRem, nullptr);
                if (LZ4F_isError(rc) || (inRem == 0 && outRem == 0)) break;
                o += outRem;
                pos += inRem;
            }
            LZ4F_freeDecompressionContext(ctx);
            if (rc != 0 || pos != stored.size() || (upTo ? (o == 0 || o > raw.size()) : o != raw.size()))
                raw.clear();
            else
                raw.resize(o);
        } else {
            uLongf o = static_cast<uLongf>(raw.size());
            if (uncompress(raw.data(), &o, stored.data(), static_cast<uLong>(stored.size())) != Z_OK ||
                (upTo ? (o == 0 || o > raw.size()) : o != raw.size()))
                raw.clear();
            else
                raw.resize(o);
        }
        out.push_back(std::move(raw));
    }
    return out;
}

// Everything except payload offsets/sizes: header fields, record metadata, name table.
inline bool SameMetadata(const fs::path& a_a, const fs::path& a_b)
{
    std::ifstream ia(a_a, std::ios::binary), ib(a_b, std::ios::binary);
    Ba2::Table ta, tb;
    if (!Ba2::ReadTable(ia, ta).empty() || !Ba2::ReadTable(ib, tb).empty()) return false;
    if (ta.csg != tb.csg || ta.records.size() != tb.records.size()) return false;
    if (ta.csg) {
        if (std::memcmp(&ta.csgHeader, &tb.csgHeader, sizeof(Ba2::CsgHeader)) != 0) return false;
        for (std::size_t i = 0; i < ta.offsetFields.size(); ++i) {
            std::memset(ta.records.data() + ta.offsetFields[i], 0, sizeof(Ba2::CsgPage));
            std::memset(tb.records.data() + tb.offsetFields[i], 0, sizeof(Ba2::CsgPage));
        }
        return ta.records == tb.records;
    }
    if (ta.header.version != tb.header.version || ta.header.fileCount != tb.header.fileCount ||
        std::memcmp(ta.header.type, tb.header.type, 4) != 0)
        return false;
    for (std::size_t i = 0; i < ta.offsetFields.size(); ++i) {  // blank offset + packed size, compare the rest
        std::memset(ta.records.data() + ta.offsetFields[i], 0, 12);
        std::memset(tb.records.data() + tb.offsetFields[i], 0, 12);
    }
    if (ta.records != tb.records) return false;
    const auto ba = ReadFile(a_a), bb = ReadFile(a_b);
    return Bytes(ba.begin() + static_cast<std::ptrdiff_t>(ta.header.nameTableOffset), ba.end()) ==
           Bytes(bb.begin() + static_cast<std::ptrdiff_t>(tb.header.nameTableOffset), bb.end());
}

inline Ba2::Codec CodecOf(const fs::path& a_p)
{
    const auto i = Ba2::Inspect(a_p);
    return i ? i->codec : Ba2::Codec::kMixed;
}
}  // namespace TestBa2
