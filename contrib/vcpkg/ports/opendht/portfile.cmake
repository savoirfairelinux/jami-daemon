vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO savoirfairelinux/opendht
    REF v4.5.0-rc.5
    SHA512 536ba40d8d187072eb29808f5a028b0b18e7956c98400ebaeb015f10615cedb058e18b661c662f6f4fcf236e74dd400d17534ef22edd5fc1dc0049575e96c6a3
    HEAD_REF master
)

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        proxy OPENDHT_PROXY_CLIENT
        proxy OPENDHT_PROXY_SERVER
        proxy OPENDHT_PUSH_NOTIFICATIONS
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        ${FEATURE_OPTIONS}
        -DCMAKE_CXX_STANDARD=20
        -DOPENDHT_DOWNLOAD_DEPS=OFF
        -DOPENDHT_USE_PKGCONFIG=OFF
        -DOPENDHT_TOOLS=OFF
        -DOPENDHT_PYTHON=OFF
        -DOPENDHT_C=OFF
        -DOPENDHT_DOCUMENTATION=OFF
        -DOPENDHT_IO_URING=OFF
        -DBUILD_TESTING=OFF
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/opendht)
vcpkg_fixup_pkgconfig()
vcpkg_copy_pdbs()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include" "${CURRENT_PACKAGES_DIR}/debug/share")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
