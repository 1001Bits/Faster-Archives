// The plugin's lookup and decode path, outside the game: a stream starting at
// an entry's offset (or past its embedded name) must be served exactly the
// entry's bytes, and nothing else may be served.
//
//   Faster ArchivesArchiveIndexTests [Data folder]
// With a folder, every large entry of every repacked archive in it is checked
// as well (read only).

#include "TestBsa.h"

#include "ArchiveIndex.h"
#include "Lz4Blocks.h"
#include "RepackEngine.h"

#include <cstdio>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

using namespace TestBsa;

namespace
{
// Hook_DoRead's full-read path: look the entry up, split its frame into
// blocks (at least two), decode every block on its own.
bool Serve(const ArchiveIndex::Index& a_index, std::uint32_t a_start, std::uint32_t a_total, Bytes& a_out)
{
    Bytes raw;
    if (!ArchiveIndex::ReadEntry(a_index, a_start, a_total, raw))
        return false;
    std::vector<Lz4Blocks::Block> blocks;
    if (!Lz4Blocks::Parse(raw.data() + 4, raw.size() - 4, a_total, blocks) || blocks.size() < 2)
        return false;
    a_out.assign(a_total, 0xCD);
    for (const auto& b : blocks)
        if (!Lz4Blocks::DecodeBlock(raw.data() + 4, b, a_out.data()))
            return false;
    return true;
}

struct Large
{
    std::uint32_t offset;     // record offset
    std::uint32_t nameBytes;  // embedded name in front of the size prefix
    std::uint32_t original;
    Bytes raw;                // standard LZ4F decode of the stored frame
};

// Every compressed entry larger than one repacker block, decoded the standard way.
std::vector<Large> LargeEntries(const fs::path& a_archive)
{
    std::vector<Large> out;
    std::ifstream in(a_archive, std::ios::binary);
    Bsa::Table t;
    if (!Bsa::ReadTable(in, t).empty()) return out;
    for (const auto& e : t.entries) {
        if (!e.compressed) continue;
        Bytes blob(e.size);
        in.seekg(static_cast<std::streamoff>(e.offset));
        in.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
        Bsa::Compressed c;
        if (!Bsa::SplitCompressed(blob.data(), blob.size(), t.EmbedNames(), c) || c.original <= Lz4Blocks::kParallelBlockMax)
            continue;
        Large l{ e.offset, static_cast<std::uint32_t>(c.nameBytes), c.original, Bytes(c.original) };
        LZ4F_dctx* ctx = nullptr;
        LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION);
        std::size_t o = l.raw.size(), i = blob.size() - c.frame;
        const auto rc = LZ4F_decompress(ctx, l.raw.data(), &o, blob.data() + c.frame, &i, nullptr);
        LZ4F_freeDecompressionContext(ctx);
        if (rc != 0 || o != l.raw.size()) l.raw.clear();
        out.push_back(std::move(l));
    }
    return out;
}

// Every large entry is served exactly, from wherever the stream may start.
// With a_unserved, entries another archive could also be read for are
// counted there instead (a real Data folder may hold look-alikes).
std::size_t CheckArchive(const ArchiveIndex::Index& a_index, const fs::path& a_archive, std::size_t* a_unserved = nullptr)
{
    std::size_t served = 0;
    for (const auto& l : LargeEntries(a_archive)) {
        CHECK(!l.raw.empty());
        Bytes out;
        const bool atRecord = Serve(a_index, l.offset, l.original, out);
        if (!atRecord && a_unserved) {
            ++*a_unserved;
            continue;
        }
        CHECK(atRecord && out == l.raw);
        if (l.nameBytes) {
            CHECK(Serve(a_index, l.offset + l.nameBytes, l.original, out) && out == l.raw);
        }
        // The wrong size is never served.
        CHECK(!Serve(a_index, l.offset, l.original + 1, out));
        served += atRecord;
    }
    return served;
}
}  // namespace

int main(int argc, char** argv)
{
    const auto root = fs::temp_directory_path() / ("fasterarchives-index-tests-" + std::to_string(GetCurrentProcessId()));
    {
        std::error_code ec;
        fs::remove_all(root, ec);
        const auto data = root / "Data";
        fs::create_directories(data);
        const std::vector<File> mainFiles = {
            { "meshes\\a", "big.nif", Payload(900'000, 1), Store::kLinked },
            { "meshes\\a", "small.nif", Payload(90'000, 2), Store::kLinked },
            { "textures\\a", "big.dds", Payload(1'300'000, 3), Store::kBig },
        };
        const std::vector<File> textureFiles = {
            { "textures\\b", "one.dds", Payload(700'000, 4), Store::kBig },
            { "textures\\b", "two.dds", Noise(600'000, 5), Store::kBig },
        };
        Make(root / "Main.bsa", mainFiles);
        Make(root / "Textures.bsa", textureFiles, true);
        CHECK(Repack::Convert(root / "Main.bsa", data / "Main.bsa", 2).empty());
        CHECK(Repack::Convert(root / "Textures.bsa", data / "Textures.bsa", 2).empty());
        auto otherFiles = mainFiles;  // serial frames, its own layout
        otherFiles.insert(otherFiles.begin(), { "meshes\\0", "first.nif", Payload(400'000, 6), Store::kLinked });
        Make(data / "Unrepacked.bsa", otherFiles);

        const auto index = ArchiveIndex::Build(data);
        CHECK(index->archives.size() == 3 && index->repacked == 2);
        CHECK(CheckArchive(*index, data / "Main.bsa") == 2);
        CHECK(CheckArchive(*index, data / "Textures.bsa") == 2);
        // Entries of an archive that is not repacked are not served.
        for (const auto& l : LargeEntries(data / "Unrepacked.bsa")) {
            Bytes out;
            CHECK(!Serve(*index, l.offset, l.original, out));
        }
        // An offset no entry starts at is not served.
        Bytes out;
        CHECK(!Serve(*index, 3, 900'000, out));

        // bServeSmallEntries asks for any archive: every entry of the one that
        // is not repacked is then read as stored, small ones included.
        std::ifstream in(data / "Unrepacked.bsa", std::ios::binary);
        Bsa::Table t;
        CHECK(Bsa::ReadTable(in, t).empty());
        std::size_t read = 0;
        for (const auto& e : t.entries) {
            if (!e.compressed) continue;
            Bytes blob(e.size);
            in.clear();
            in.seekg(static_cast<std::streamoff>(e.offset));
            in.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
            Bsa::Compressed c;
            CHECK(Bsa::SplitCompressed(blob.data(), blob.size(), t.EmbedNames(), c));
            Bytes raw;
            CHECK(!ArchiveIndex::ReadEntry(*index, e.offset, c.original, raw));
            CHECK(ArchiveIndex::ReadEntry(*index, e.offset, c.original, raw, true));
            CHECK(raw.size() == blob.size() - c.nameBytes && std::equal(raw.begin(), raw.end(), blob.begin() + c.nameBytes));
            CHECK(!ArchiveIndex::ReadEntry(*index, e.offset, c.original + 1, raw, true));
            ++read;
        }
        CHECK(read == 4);
    }
    {
        // Variants of one mod share their layout: the first entries of Red and
        // Blue (repacked) and Green (not) start at the same offset with the same
        // size, so a stream there could be reading any of them and none is
        // served. Their second entries start at different offsets.
        const auto data = root / "Variants";
        fs::create_directories(data);
        const std::vector<File> red = {
            { "textures\\v", "body.dds", Payload(800'000, 7), Store::kBig },
            { "textures\\v", "hair.dds", Payload(500'000, 8), Store::kBig },
        };
        auto blue = red;
        blue[0].raw = Payload(800'000, 9);
        blue[1].raw = Payload(500'000, 10);
        Make(root / "Red.bsa", red);
        Make(root / "Blue.bsa", blue);
        CHECK(Repack::Convert(root / "Red.bsa", data / "Red.bsa", 2).empty());
        CHECK(Repack::Convert(root / "Blue.bsa", data / "Blue.bsa", 2).empty());

        auto both = ArchiveIndex::Build(data);
        CHECK(both->repacked == 2);
        for (const auto* name : { "Red.bsa", "Blue.bsa" }) {
            const auto large = LargeEntries(data / name);
            CHECK(large.size() == 2);
            Bytes out;
            CHECK(!Serve(*both, large[0].offset, large[0].original, out));
            CHECK(Serve(*both, large[1].offset, large[1].original, out) && out == large[1].raw);
        }

        // One repacked variant next to one that is not: still unknown.
        both.reset();  // the index keeps its archives open
        fs::remove(data / "Blue.bsa");
        Make(data / "Green.bsa", blue);
        auto mixed = ArchiveIndex::Build(data);
        CHECK(mixed->archives.size() == 2 && mixed->repacked == 1);
        const auto large = LargeEntries(data / "Red.bsa");
        Bytes out;
        CHECK(!Serve(*mixed, large[0].offset, large[0].original, out));
        CHECK(!ArchiveIndex::ReadEntry(*mixed, large[0].offset, large[0].original, out, true));  // any archive: still ambiguous
        CHECK(Serve(*mixed, large[1].offset, large[1].original, out) && out == large[1].raw);

        // Alone, Red's first entry is served.
        mixed.reset();
        fs::remove(data / "Green.bsa");
        const auto alone = ArchiveIndex::Build(data);
        CHECK(Serve(*alone, large[0].offset, large[0].original, out) && out == large[0].raw);
    }
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    if (argc > 1) {
        const auto index = ArchiveIndex::Build(argv[1]);
        std::size_t served = 0;
        for (const auto& a : index->archives) {
            if (!a.repacked) continue;
            std::size_t unserved = 0;
            const auto n = CheckArchive(*index, fs::path(argv[1]) / fs::path(std::u8string(a.name.begin(), a.name.end())), &unserved);
            std::printf("  %s: %zu large entries served in parallel, all identical; %zu look-alikes left to the engine\n",
                a.name.c_str(), n, unserved);
            served += n;
        }
        std::printf("%zu repacked archives in %s, %zu large entries checked\n", index->repacked, argv[1], served);
    }

    if (!g_failed) std::printf("ArchiveIndex: all checks passed\n");
    return g_failed ? 1 : 0;
}
