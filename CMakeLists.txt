cmake_minimum_required(VERSION 3.23)

set(NAME "FasterArchives")
set(VERSION 1.1.4)

message(">>> Start build for '${NAME}' v${VERSION}")

set(ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(SOURCE_DIR "${ROOT_DIR}/src")
set(BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}")

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR ">> In-source builds not allowed.")
endif()

# Setup vcpkg BEFORE project()
macro(set_from_environment VARIABLE)
  if(NOT DEFINED ${VARIABLE} AND DEFINED ENV{${VARIABLE}})
    set(${VARIABLE} $ENV{${VARIABLE}})
  endif()
endmacro()

set_from_environment(VCPKG_ROOT)
# The in-game test harness is the only part built on CommonLibSSE NG (GPL-3.0);
# the plugin itself declares SKSE's interface on its own (src/Skse.h).
option(FA_BUILD_INGAME_HARNESS "Build the in-game test harness plugin" OFF)
if(FA_BUILD_INGAME_HARNESS)
  set(VCPKG_MANIFEST_FEATURES "ingame-harness" CACHE STRING "" FORCE)
else()
  set(VCPKG_MANIFEST_FEATURES "" CACHE STRING "" FORCE)
endif()
if(DEFINED VCPKG_ROOT)
  set(CMAKE_TOOLCHAIN_FILE "${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
  set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "")
  set(VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_SOURCE_DIR}/cmake" CACHE STRING "")
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "")
else()
  message(FATAL_ERROR ">> Variable VCPKG_ROOT is not set!")
endif()

project(${NAME} VERSION ${VERSION} LANGUAGES CXX C)
message(">>> Building project '${PROJECT_NAME}' v${PROJECT_VERSION}")

add_compile_definitions(
    _CRT_SECURE_NO_WARNINGS
    SKYRIMSE
)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)

find_package(spdlog CONFIG REQUIRED)

# LZ4 v1.10.0 (built from source via FetchContent)
include(FetchContent)
FetchContent_Declare(
    lz4
    GIT_REPOSITORY https://github.com/lz4/lz4.git
    GIT_TAG        v1.10.0
    SOURCE_SUBDIR  build/cmake
)
set(LZ4_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LZ4_BUILD_LEGACY_LZ4C OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(lz4)
# Optimize LZ4: direct memory access (safe on x86). No /arch:AVX2: CPUs without
# AVX2 (Intel before 2013, AMD FX) would fail to run the plugin at all.
target_compile_definitions(lz4_static PRIVATE LZ4_FORCE_MEMORY_ACCESS=2)
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    target_compile_options(lz4_static PRIVATE /O2 /Oi /GL)
endif()
message(">>> LZ4 v1.10.0 built from source (direct memory access)")

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${SOURCE_DIR}/*.cpp"
    "${SOURCE_DIR}/*.h"
)

# The DLL's version resource (shown in Explorer's file properties).
set(VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
file(WRITE "${VERSION_RC}" "#include <winres.h>
1 VERSIONINFO
FILEVERSION ${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0
PRODUCTVERSION ${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0
FILEOS VOS__WINDOWS32
FILETYPE VFT_DLL
BEGIN
    BLOCK \"StringFileInfo\"
    BEGIN
        BLOCK \"040904B0\"
        BEGIN
            VALUE \"FileDescription\", \"Faster Archives SKSE plugin\"
            VALUE \"FileVersion\", \"${PROJECT_VERSION}\"
            VALUE \"InternalName\", \"${PROJECT_NAME}\"
            VALUE \"OriginalFilename\", \"${PROJECT_NAME}.dll\"
            VALUE \"ProductName\", \"Faster Archives\"
            VALUE \"ProductVersion\", \"${PROJECT_VERSION}\"
        END
    END
    BLOCK \"VarFileInfo\"
    BEGIN
        VALUE \"Translation\", 0x409, 1200
    END
END
")

add_library(${PROJECT_NAME} SHARED ${SOURCES} "${VERSION_RC}")

target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)
target_precompile_headers(${PROJECT_NAME} PRIVATE "${SOURCE_DIR}/PCH.h")

target_include_directories(${PROJECT_NAME} PRIVATE
    "${SOURCE_DIR}"
    "${lz4_SOURCE_DIR}/lib"   # for lz4.h
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    lz4_static
    spdlog::spdlog
    version  # GetFileVersionInfo: the game's version
    shell32  # SHGetKnownFolderPath: the log folder
    ole32
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(CMAKE_GENERATOR MATCHES "Visual Studio")
    target_compile_options(${PROJECT_NAME} PRIVATE
        /MP4
        /W3
        /permissive-
        /Zc:preprocessor
        /Zc:__cplusplus
        /Zi
        /utf-8
    )
    target_link_options(${PROJECT_NAME} PRIVATE
        /DEBUG
        /OPT:REF
        /OPT:ICF
    )
endif()

# ── Repack tool and tests (game-independent: no CommonLib) ──────────────────
option(FA_BUILD_TOOLS "Build FasterArchivesTool.exe, the repack tool and first-start dialog" ON)
option(FA_BUILD_TESTS "Build the repack and decoder regression tests" ON)
if(FA_BUILD_TOOLS)
    add_subdirectory(tools/repack)
endif()
if(FA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# In-game test harness (loads a save, changes cell, quits); never packaged.
# The only target built on CommonLibSSE NG (option FA_BUILD_INGAME_HARNESS, above).
if(FA_BUILD_INGAME_HARNESS)
    find_package(CommonLibSSE CONFIG REQUIRED)
    add_commonlibsse_plugin(FasterArchivesHarness SOURCES "${ROOT_DIR}/tests/ingame/AutoLoad.cpp")
    target_compile_features(FasterArchivesHarness PRIVATE cxx_std_23)
    target_include_directories(FasterArchivesHarness PRIVATE "${SOURCE_DIR}" "${ROOT_DIR}/tests/ingame")
    target_precompile_headers(FasterArchivesHarness PRIVATE "${ROOT_DIR}/tests/ingame/HarnessPCH.h")
    target_compile_definitions(FasterArchivesHarness PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    if(MSVC)
        target_compile_options(FasterArchivesHarness PRIVATE /permissive- /Zc:preprocessor /utf-8)
    endif()
endif()

# ── Third-party licenses: the notices of the code built into the plugin and tool,
# assembled from the license files of the libraries as downloaded. Shipped in the package.
set(THIRD_PARTY_LICENSES "${CMAKE_CURRENT_BINARY_DIR}/Third-party licenses.txt")
set(VCPKG_SHARE "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share")
file(WRITE "${THIRD_PARTY_LICENSES}"
    "Faster Archives contains code from the projects below, used under their licenses.\n")
foreach(ENTRY
        "LZ4 library|https://github.com/lz4/lz4|${lz4_SOURCE_DIR}/lib/LICENSE"
        "spdlog|https://github.com/gabime/spdlog|${VCPKG_SHARE}/spdlog/copyright"
        "fmt|https://github.com/fmtlib/fmt|${VCPKG_SHARE}/fmt/copyright")
    string(REPLACE "|" ";" PARTS "${ENTRY}")
    list(GET PARTS 0 NAME)
    list(GET PARTS 1 URL)
    list(GET PARTS 2 LICENSE_FILE)
    if(NOT EXISTS "${LICENSE_FILE}")
        message(FATAL_ERROR "license text of ${NAME} not found: ${LICENSE_FILE}")
    endif()
    file(READ "${LICENSE_FILE}" TEXT)
    file(APPEND "${THIRD_PARTY_LICENSES}" "\n\n==== ${NAME} (${URL}) ====\n\n${TEXT}")
endforeach()

# ── Package: Data/SKSE/Plugins as it installs ───────────────────────────────
set(PACKAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/package")
set(PLUGINS_DIR "${PACKAGE_DIR}/SKSE/Plugins")
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PLUGINS_DIR}/FasterArchives"
    COMMAND ${CMAKE_COMMAND} -E copy "${THIRD_PARTY_LICENSES}" "${PLUGINS_DIR}/FasterArchives/"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}> "${PLUGINS_DIR}/"
    # Crash Logger reads the PDB beside the DLL and names our functions in its crash logs.
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_PDB_FILE:${PROJECT_NAME}> "${PLUGINS_DIR}/"
    COMMAND ${CMAKE_COMMAND} -E copy "${ROOT_DIR}/FasterArchives.ini" "${PLUGINS_DIR}/")
if(FA_BUILD_TOOLS)
    # The archive is assembled after the plugin links; build the tool first.
    add_dependencies(${PROJECT_NAME} FasterArchivesTool)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PLUGINS_DIR}/FasterArchives"
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:FasterArchivesTool> "${PLUGINS_DIR}/FasterArchives/")
endif()
set(TARGET_ZIP "${PROJECT_NAME}-${PROJECT_VERSION}.7z")
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E tar cf "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_ZIP}" --format=7zip -- SKSE
    WORKING_DIRECTORY "${PACKAGE_DIR}")

message(">>> ${PROJECT_NAME} configured successfully")
