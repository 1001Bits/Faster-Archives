# The picture in the top right of the repack offer (RepackDialog with FA_DIALOG_ART): resource 101, a PNG.
set(FA_ART_RC "${CMAKE_CURRENT_BINARY_DIR}/art.rc")
file(WRITE "${FA_ART_RC}" "101 RCDATA \"${CMAKE_CURRENT_SOURCE_DIR}/vaultboy.png\"\n")
set(FA_ART_RC "${FA_ART_RC}" PARENT_SCOPE)

add_executable(FasterArchivesTool
    main.cpp
    "${SOURCE_DIR}/RepackEngine.cpp"
    "${SOURCE_DIR}/RepackJob.cpp"
    "${SOURCE_DIR}/RepackDialog.cpp"
    "${SOURCE_DIR}/Mo2Env.cpp"
    "${FA_ART_RC}")
target_compile_features(FasterArchivesTool PRIVATE cxx_std_20)
target_compile_definitions(FasterArchivesTool PRIVATE FA_DIALOG_ART)
target_include_directories(FasterArchivesTool PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesTool PRIVATE lz4_static ZLIB::ZLIB version)  # version: the game executable's version
if(MSVC)
    target_compile_options(FasterArchivesTool PRIVATE /W4 /WX /permissive- /utf-8)
    target_link_options(FasterArchivesTool PRIVATE /SUBSYSTEM:CONSOLE)
endif()
