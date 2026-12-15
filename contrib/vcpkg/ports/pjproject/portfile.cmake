vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO pjsip/pjproject
    REF bce9f5a79cd228101741559d1391748c0c5494aa
    SHA512 484652553d9d30e0c72d459e5c6f584db0777c636ab48ef5d0315f7b4e4b0f20ea6b1dc1810e8ff06953c16577c67ed85fec1108ca437e393acde31e632bd865
    PATCHES
        ../../../src/pjproject/0000-sfl-delta.patch
        ../../../src/pjproject/0005-sdp-limits.patch
        ../../../src/pjproject/0007-adaptive-ice-nomination.patch
        ../../../src/pjproject/0008-ice-tcp-passive.patch
        ../../../src/pjproject/0009-ice-tcp-paths.patch
        ../../../src/pjproject/0010-ice-tcp-deadlines.patch
        ../../../src/pjproject/0011-ice-tcp-framing.patch
        ../../../src/pjproject/0012-ice-tcp-mappings.patch
        ../../../src/pjproject/0013-ice-tcp-check-lifetime.patch
)

# Jami config_site.h settings for Windows (THIRD_PARTY_MEDIA left out, unused
# outside pjsip-apps). Include/lib dirs come from USE_VCPKG_INTEGRATION.
file(APPEND "${SOURCE_PATH}/pjlib/include/pj/config_site.h" [[

/*
 * WINDOWS settings (Jami).
 */
#define PJ_OS_HAS_CHECK_STACK                   0
#define PJ_HAS_SSL_SOCK                         1
#define PJ_SSL_SOCK_IMP                         PJ_SSL_SOCK_IMP_GNUTLS
/* vcpkg consumers link GnuTLS via libpjproject.pc, not libgnutls.lib. */
#define PJ_AUTO_LINK_SSL_LIBS                   0
]])

set(PJ_PROJECTS pjlib pjlib_util pjnath libsrtp pjmedia pjmedia_codec pjsip_core pjsip_simple pjsip_ua pjsua_lib pjsua2_lib)
list(JOIN PJ_PROJECTS "," PJ_TARGETS)

vcpkg_install_msbuild(
    USE_VCPKG_INTEGRATION
    SOURCE_PATH "${SOURCE_PATH}"
    PROJECT_SUBPATH pjproject-vs14.sln
    TARGET "${PJ_TARGETS}"
    PLATFORM ${TRIPLET_SYSTEM_ARCH}
    RELEASE_CONFIGURATION Release
    DEBUG_CONFIGURATION Debug
    LICENSE_SUBPATH COPYING
    SKIP_CLEAN
)

# pjlib-x86_64-x64-vc14-Release.lib -> pjlib.lib
file(GLOB libs "${CURRENT_PACKAGES_DIR}/lib/*.lib" "${CURRENT_PACKAGES_DIR}/debug/lib/*.lib")
foreach(lib IN LISTS libs)
    get_filename_component(dir "${lib}" DIRECTORY)
    get_filename_component(name "${lib}" NAME)
    string(REGEX REPLACE "-[^-]+-[^-]+-vc[0-9]+-[^-]+\\.lib$" ".lib" newname "${name}")
    if(NOT name STREQUAL newname)
        file(RENAME "${lib}" "${dir}/${newname}")
    endif()
endforeach()

foreach(mod IN ITEMS pjlib pjlib-util pjnath pjmedia pjsip)
    file(COPY "${SOURCE_PATH}/${mod}/include/" DESTINATION "${CURRENT_PACKAGES_DIR}/include")
endforeach()
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/include/pj/compat/os_auto.h.in")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/include/pj/config_site_sample.h.orig")

file(STRINGS "${SOURCE_PATH}/version.mak" ver_lines REGEX "^export PJ_VERSION_(MAJOR|MINOR|REV|SUFFIX)[ \t]*:=")
foreach(line IN LISTS ver_lines)
    string(REGEX MATCH "PJ_VERSION_([A-Z]+)[ \t]*:=[ \t]*([^ \t]*)" _ "${line}")
    set(PJ_VERSION_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
endforeach()
if(NOT PJ_VERSION_MAJOR MATCHES "^[0-9]+$" OR NOT PJ_VERSION_MINOR MATCHES "^[0-9]+$")
    message(FATAL_ERROR "Invalid pjproject version in ${SOURCE_PATH}/version.mak")
endif()
set(PJ_VERSION "${PJ_VERSION_MAJOR}.${PJ_VERSION_MINOR}")
if(NOT "${PJ_VERSION_REV}" STREQUAL "")
    string(APPEND PJ_VERSION ".${PJ_VERSION_REV}")
endif()
string(APPEND PJ_VERSION "${PJ_VERSION_SUFFIX}")

# pjmedia's transport_srtp.obj needs the bundled MSBuild output libsrtp.lib.
set(PJ_LIBS "-lpjsua2-lib -lpjsua-lib -lpjsip-ua -lpjsip-simple -lpjsip-core -lpjmedia-codec -lpjmedia -llibsrtp -lpjnath -lpjlib-util -lpjlib")
set(PJ_SYSLIBS "-lws2_32 -liphlpapi -lole32 -ldsound -ldxguid -lnetapi32 -lmswsock -lwinmm -lodbc32 -lodbccp32")
foreach(cfg IN ITEMS "" "/debug")
    if(cfg AND VCPKG_BUILD_TYPE STREQUAL "release")
        continue()
    endif()
    # debug/ has no include/: point at the release headers
    if(cfg)
        set(inc_up "../")
    else()
        set(inc_up "")
    endif()
    file(MAKE_DIRECTORY "${CURRENT_PACKAGES_DIR}${cfg}/lib/pkgconfig")
    file(WRITE "${CURRENT_PACKAGES_DIR}${cfg}/lib/pkgconfig/libpjproject.pc" "\
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/${inc_up}include

Name: libpjproject
Description: Multimedia communication library
URL: http://www.pjsip.org
Version: ${PJ_VERSION}
Requires.private: gnutls
Libs: -L\${libdir} ${PJ_LIBS}
Libs.private: ${PJ_SYSLIBS}
Cflags: -I\${includedir}
")
endforeach()
vcpkg_fixup_pkgconfig()
