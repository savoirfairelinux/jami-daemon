vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

set(DHTNET_REF 3cc824821bdc0da06e25500e3b4155ab07abfe72)
vcpkg_download_distfile(ARCHIVE
    URLS "https://git.jami.net/savoirfairelinux/dhtnet/-/archive/${DHTNET_REF}/dhtnet-${DHTNET_REF}.tar.gz"
    FILENAME "dhtnet-${DHTNET_REF}.tar.gz"
    SHA512 0c5ce22e36c23c9d87b57c40ae0f4f955c2c6fdf6b9bd65743d7cf285b91137b5d3d1067ca75257f238bf0ab69c5dff1e35a49e232be38ef935403ec93c25592
)
vcpkg_extract_source_archive(SOURCE_PATH
    ARCHIVE "${ARCHIVE}"
    PATCHES
        use-pkgconfig-with-vcpkg.patch
        msvc-no-unistd.patch
)

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        natpmp DHTNET_NATPMP
        upnp   DHTNET_PUPNP
)

vcpkg_find_acquire_program(PKGCONFIG)
vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        ${FEATURE_OPTIONS}
        "-DPKG_CONFIG_EXECUTABLE=${PKGCONFIG}"
        -DBUILD_DEPENDENCIES=OFF
        -DBUILD_TOOLS=OFF
        -DBUILD_TESTING=OFF
        -DBUILD_BENCHMARKS=OFF
        -DBUILD_EXAMPLE=OFF
        -DDNC_SYSTEMD=OFF
)
vcpkg_cmake_install()
vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")
