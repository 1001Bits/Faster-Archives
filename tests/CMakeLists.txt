add_executable(FasterArchivesRepackJobTests
    RepackJobTests.cpp
    "${SOURCE_DIR}/RepackEngine.cpp"
    "${SOURCE_DIR}/RepackJob.cpp"
    "${SOURCE_DIR}/Mo2Env.cpp")
target_compile_features(FasterArchivesRepackJobTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesRepackJobTests PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesRepackJobTests PRIVATE lz4_static version)
if(MSVC)
    target_compile_options(FasterArchivesRepackJobTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.RepackJob COMMAND FasterArchivesRepackJobTests)

add_executable(FasterArchivesLz4BlocksTests
    Lz4BlocksTests.cpp
    "${SOURCE_DIR}/RepackEngine.cpp")
target_compile_features(FasterArchivesLz4BlocksTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesLz4BlocksTests PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesLz4BlocksTests PRIVATE lz4_static)
if(MSVC)
    target_compile_options(FasterArchivesLz4BlocksTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.Lz4Blocks COMMAND FasterArchivesLz4BlocksTests)

add_executable(FasterArchivesArchiveIndexTests
    ArchiveIndexTests.cpp
    "${SOURCE_DIR}/RepackEngine.cpp")
target_compile_features(FasterArchivesArchiveIndexTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesArchiveIndexTests PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesArchiveIndexTests PRIVATE lz4_static)
if(MSVC)
    target_compile_options(FasterArchivesArchiveIndexTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.ArchiveIndex COMMAND FasterArchivesArchiveIndexTests)

add_executable(FasterArchivesBlockPoolTests
    BlockPoolTests.cpp
    "${SOURCE_DIR}/RepackEngine.cpp")
target_compile_features(FasterArchivesBlockPoolTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesBlockPoolTests PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesBlockPoolTests PRIVATE lz4_static)
if(MSVC)
    target_compile_options(FasterArchivesBlockPoolTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.BlockPool COMMAND FasterArchivesBlockPoolTests)

add_executable(FasterArchivesServedStreamsTests
    ServedStreamsTests.cpp
    "${SOURCE_DIR}/RepackEngine.cpp")
target_compile_features(FasterArchivesServedStreamsTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesServedStreamsTests PRIVATE "${SOURCE_DIR}" "${lz4_SOURCE_DIR}/lib")
target_link_libraries(FasterArchivesServedStreamsTests PRIVATE lz4_static)
if(MSVC)
    target_compile_options(FasterArchivesServedStreamsTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.ServedStreams COMMAND FasterArchivesServedStreamsTests)

add_executable(FasterArchivesRuntimePolicyTests RuntimePolicyTests.cpp)
target_compile_features(FasterArchivesRuntimePolicyTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesRuntimePolicyTests PRIVATE "${SOURCE_DIR}")
if(MSVC)
    target_compile_options(FasterArchivesRuntimePolicyTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.RuntimePolicy COMMAND FasterArchivesRuntimePolicyTests)

add_executable(FasterArchivesSettingsTests SettingsTests.cpp)
target_compile_features(FasterArchivesSettingsTests PRIVATE cxx_std_20)
target_include_directories(FasterArchivesSettingsTests PRIVATE "${SOURCE_DIR}")
if(MSVC)
    target_compile_options(FasterArchivesSettingsTests PRIVATE /W4 /WX /permissive- /utf-8)
endif()
add_test(NAME FasterArchives.Settings COMMAND FasterArchivesSettingsTests)
