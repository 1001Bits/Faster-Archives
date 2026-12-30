#pragma once

// Faster disk reads for archives.
//
// The game reads an archive 64 KiB at a time, one read after the other, with
// Windows' file cache turned off, even when it wants a whole texture chunk of many
// pieces. Here the first piece's read asks for the rest of that chunk as well (the
// archive's own index says where it ends), and the next pieces come from memory, and
// the game's archive files can go through Windows' file cache, so what was read
// once is in memory the next time. The game sees the same bytes either way.
//
// Everything works on the game's imports of CreateFile, ReadFile and CloseHandle.
// Only files named .ba2 opened for reading are touched, and only reads of one aligned
// 64 KiB piece; any other call and anything unexpected goes to Windows unchanged.
// Game-independent: the tests run the same code.

#include <cstdint>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <Windows.h>

namespace ArchiveReads
{
struct Stats
{
    std::uint64_t archives{ 0 };      // archive files opened
    std::uint64_t cachedOpens{ 0 };   // ... of them switched from no Windows cache to the Windows cache
    std::uint64_t diskReads{ 0 };     // reads that fetched several pieces at once
    std::uint64_t diskBytes{ 0 };     // ... and what they fetched
    std::uint64_t piecesServed{ 0 };  // pieces the game asked for, answered from such a read
    std::uint64_t passed{ 0 };        // 64 KiB reads of an archive that went to Windows unchanged
};

// Which of the two ways is on. Either can be off; both off leaves every call unchanged.
void Configure(bool a_wholeChunks, bool a_windowsCache) noexcept;

// Patches the running executable's imports: call before the game opens archives.
// Empty on success, else why nothing was changed.
[[nodiscard]] std::string Install(bool a_wholeChunks, bool a_windowsCache);

[[nodiscard]] Stats GetStats() noexcept;

// What the imports are replaced with (exposed for the tests).
HANDLE WINAPI OnCreateFileA(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
HANDLE WINAPI OnCreateFileW(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
BOOL WINAPI OnReadFile(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
BOOL WINAPI OnCloseHandle(HANDLE);
}  // namespace ArchiveReads
