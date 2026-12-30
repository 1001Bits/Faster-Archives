#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace FasterArchives
{
    // Hooks BSResource::CompressedArchiveStream::DoRead (vtable[6]). For a full
    // read of a large entry stored in independent LZ4 blocks (archives the
    // repack tool wrote), it reads the compressed bytes itself and decodes all
    // blocks in parallel across a worker pool, then serves the result directly
    // to the engine WITHOUT running the engine's own decompressor
    // (bFullReplace=1) — that bypass is the speedup.
    //
    // Everything else (small entries, partial reads, archives that are not
    // repacked) passes through to the original unchanged.
    //
    // One DLL for the runtimes RuntimePolicy lists: SE 1.5.97, AE 1.6.640,
    // 1.6.1170, 1.6.1179 (GOG), 1.7.104 and VR 1.4.15.
    inline constexpr const char* kVersion = "1.1.4";

    // Whether this runtime is one RuntimePolicy lists and the vtable slots
    // to hook lead to code. False leaves the game alone: no hooks, and no
    // repack offer, since repacked archives would decode on one core anyway.
    [[nodiscard]] bool Supported();

    // Installs the hooks (only once Supported() said yes) and starts indexing
    // the repacked archives in a_dataDir in the background; until that is
    // done every read passes through.
    void Install(const std::filesystem::path& a_dataDir);

    struct Stats
    {
        std::uint64_t parallel{ 0 };     // entries decoded in parallel
        std::uint64_t blocks{ 0 };       // ... in this many blocks
        std::uint64_t bytesIn{ 0 };
        std::uint64_t bytesOut{ 0 };
        std::uint64_t decodeNs{ 0 };     // wall time of those decodes
        std::uint64_t sequential{ 0 };   // parallel decode failed, the standard decoder succeeded
        std::uint64_t engine{ 0 };       // our decode failed: handed to the engine
        std::uint64_t notRepacked{ 0 };  // large full reads of entries not in a repacked archive
        std::uint64_t passthrough{ 0 };  // small entries, or streams the engine had started, left to it
        std::uint64_t pieceStreams{ 0 };  // ... of the parallel entries, read by the game in pieces
        std::uint64_t pieceReads{ 0 };    // reads answered from those decoded entries
        std::uint64_t smallEntries{ 0 };  // bServeSmallEntries: small entries decoded by the plugin
        std::uint64_t smallPieces{ 0 };   // ... of them read by the game in pieces
        std::uint64_t smallBytes{ 0 };    // ... their decoded size
        std::uint64_t heldBytes{ 0 };     // now: decoded entries kept for streams still reading them
        std::uint64_t heldStreams{ 0 };   // now: streams served from those entries
        std::uint64_t archives{ 0 };     // repacked archives indexed (0 until the index is ready)
    };
    [[nodiscard]] Stats GetStats() noexcept;

    // How the game reads compressed entries, whatever the archive: the first
    // read of each stream (whole entry in one call, or a piece), by entry size
    // ([0] up to 256 KiB, [1] larger), follow-up reads, and the reading threads.
    struct ReadPatterns
    {
        static constexpr int kSizeBuckets = 6;  // first partial reads of large entries: <=16 B, <=256 B, <=4 KiB, <=64 KiB, <=1 MiB, more
        static constexpr int kThreads = 32;
        std::uint64_t firstWhole[2]{}, firstPartial[2]{};
        std::uint64_t wholeBytes[2]{}, partialBytes[2]{};  // entry sizes
        std::uint64_t continued{ 0 };
        std::uint64_t firstPartialSize[kSizeBuckets]{};
        std::uint32_t threadId[kThreads]{};
        std::uint64_t threadStreams[kThreads]{}, threadBytes[kThreads]{};
    };
    [[nodiscard]] ReadPatterns GetReadPatterns() noexcept;

    // bVerify: reads of large repacked entries the engine answered, compared
    // with the plugin's own decode of the entry.
    struct VerifyStats
    {
        std::uint64_t entries{ 0 };     // entries decoded by the plugin for comparison
        std::uint64_t reads{ 0 };
        std::uint64_t bytes{ 0 };
        std::uint64_t mismatches{ 0 };  // reads whose bytes differed (or entries the plugin failed to decode)
        std::uint64_t unfollowed{ 0 };  // streams compared on their first read only (decoded-bytes budget full)
    };
    [[nodiscard]] VerifyStats GetVerifyStats() noexcept;

    // Empty while every hooked slot still leads to our hook. Otherwise says
    // where they lead now: a plugin that took DoRead over later without
    // passing calls on turns the parallel decoder off (the archives still
    // load, slower).
    [[nodiscard]] std::string VerifyHook();

    // Puts back every archive stream vtable slot (CompressedArchiveStream, and
    // ArchiveStream::DoRead) that now leads into the module at a_module, as it
    // was when this plugin loaded: our hook, or the game's own function.
    // Returns how many slots were put back.
    [[nodiscard]] std::size_t UndoHooksOf(const void* a_module) noexcept;
}
