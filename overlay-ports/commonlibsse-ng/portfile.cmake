vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO alandtse/CommonLibSSE-NG
    REF v6.6.3
    SHA512 02d9060bb2022bdcb55059a54a636a70e40eac0f0d13a03e4d5cd66450aaec6ddc600008559f00b4eaf890d4733d4e0dacb749ee3c369ff5d3a840b80ede0a48
    HEAD_REF ng
    PATCHES
        fix-exported-dependencies.patch
)

vcpkg_from_github(
    OUT_SOURCE_PATH OPENVR_SOURCE_PATH
    REPO ValveSoftware/openvr
    REF 60eb187801956ad277f1cae6680e3a410ee0873b
    SHA512 bb85b4705e7095ac65df9969112b2df8930cee7917cc5f14231c5a0ffeed7a73ffa60727fd32f8786a403656f95a3ec0f80bf3ceabc5b8ede964aefb920bc718
    HEAD_REF master
)

file(REMOVE_RECURSE "${SOURCE_PATH}/extern/openvr")
file(COPY "${OPENVR_SOURCE_PATH}/" DESTINATION "${SOURCE_PATH}/extern/openvr")

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DBUILD_TESTS=OFF
        -DSKSE_SUPPORT_XBYAK=OFF
        -DSKSE_SUPPORT_PATCH_SAFETY=OFF
        -DCOMMONLIB_ENABLE_IPO=OFF
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME CommonLibSSE CONFIG_PATH lib/cmake/CommonLibSSE)
vcpkg_copy_pdbs()

file(INSTALL
    "${SOURCE_PATH}/cmake/CommonLibSSE.cmake"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/CommonLibSSE"
)
file(INSTALL
    "${OPENVR_SOURCE_PATH}/headers/openvr.h"
    DESTINATION "${CURRENT_PACKAGES_DIR}/include"
)
file(INSTALL
    "${OPENVR_SOURCE_PATH}/lib/win64/openvr_api.lib"
    DESTINATION "${CURRENT_PACKAGES_DIR}/lib"
)
file(INSTALL
    "${OPENVR_SOURCE_PATH}/lib/win64/openvr_api.lib"
    DESTINATION "${CURRENT_PACKAGES_DIR}/debug/lib"
)
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

vcpkg_install_copyright(
    FILE_LIST
        "${SOURCE_PATH}/COPYING"
        "${SOURCE_PATH}/EXCEPTIONS.md"
        "${OPENVR_SOURCE_PATH}/LICENSE"
)
