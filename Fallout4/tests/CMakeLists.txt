function(fa_test NAME)
    add_executable(FasterArchives${NAME}Tests ${ARGN})
    target_compile_features(FasterArchives${NAME}Tests PRIVATE cxx_std_20)
    target_include_directories(FasterArchives${NAME}Tests PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
    target_link_libraries(FasterArchives${NAME}Tests PRIVATE lz4_static ZLIB::ZLIB version)
    if(MSVC)
        target_compile_options(FasterArchives${NAME}Tests PRIVATE /W4 /WX /permissive- /utf-8)
    endif()
    add_test(NAME FasterArchives.${NAME} COMMAND FasterArchives${NAME}Tests)
endfunction()

fa_test(RepackJob
    RepackJobTests.cpp
    "${SOURCE_DIR}/RepackEngine.cpp"
    "${SOURCE_DIR}/RepackJob.cpp"
    "${SOURCE_DIR}/Mo2Env.cpp")

fa_test(Lz4Inflate Lz4InflateTests.cpp)

fa_test(ArchiveReads ArchiveReadsTests.cpp "${SOURCE_DIR}/ArchiveReads.cpp")

fa_test(Lz4Hook Lz4HookTests.cpp "${SOURCE_DIR}/Lz4Hook.cpp")

fa_test(RuntimePolicy RuntimePolicyTests.cpp "${SOURCE_DIR}/Lz4Hook.cpp")

fa_test(Settings SettingsTests.cpp)

# The repack offer from a made-up load order, for screenshots: not a test, never packaged.
add_executable(FasterArchivesDialogDemo DialogDemo.cpp
    "${SOURCE_DIR}/RepackEngine.cpp"
    "${SOURCE_DIR}/RepackJob.cpp"
    "${SOURCE_DIR}/RepackDialog.cpp"
    "${SOURCE_DIR}/Mo2Env.cpp"
    "${FA_ART_RC}")
target_compile_features(FasterArchivesDialogDemo PRIVATE cxx_std_20)
target_compile_definitions(FasterArchivesDialogDemo PRIVATE FA_DIALOG_ART)
target_include_directories(FasterArchivesDialogDemo PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesDialogDemo PRIVATE lz4_static ZLIB::ZLIB version)
if(MSVC)
    target_compile_options(FasterArchivesDialogDemo PRIVATE /W4 /WX /permissive- /utf-8)
endif()
