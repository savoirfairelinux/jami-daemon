vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO savoirfairelinux/pjproject
    REF fa88a885b8f46233ce0b74c50f9d7886ca30aebf
    SHA512 9e105fb822ac16a263ef9f28ec2cf0d714a292d10ed774b9372e128c3395a88545c10480f01c050181afddf649039ca085a1a65d0eb02b2f854b1b15cee77cf4
    HEAD_REF master
)

# Jami config_site.h settings for Windows (THIRD_PARTY_MEDIA left out, unused
# outside pjsip-apps). Include/lib dirs come from USE_VCPKG_INTEGRATION.
# pjmedia's SRTP is off: Jami has its own and libsrtp is not built here.
file(APPEND "${SOURCE_PATH}/pjlib/include/pj/config_site.h" [[

/*
 * WINDOWS settings (Jami).
 */
#define PJ_OS_HAS_CHECK_STACK                   0
#define PJMEDIA_HAS_SRTP                        0
#define PJ_HAS_SSL_SOCK                         1
#define PJ_SSL_SOCK_IMP                         PJ_SSL_SOCK_IMP_GNUTLS
]])

# The autolink pragma names libgnutls.lib; vcpkg's is gnutls.lib and
# consumers get it from pkg-config (libpjproject.pc Requires.private: gnutls).
vcpkg_replace_string("${SOURCE_PATH}/pjlib/src/pj/ssl_sock_gtls.c"
    [[#  pragma comment( lib, "libgnutls")]] "")

set(PJ_PROJECTS pjlib pjlib_util pjnath pjmedia pjmedia_codec pjsip_core pjsip_simple pjsip_ua pjsua_lib pjsua2_lib)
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

file(STRINGS "${SOURCE_PATH}/version.mak" ver_lines REGEX "^export PJ_VERSION_(MAJOR|MINOR|REV) *:=")
foreach(line IN LISTS ver_lines)
    string(REGEX MATCH "PJ_VERSION_([A-Z]+) *:= *([0-9]+)" _ "${line}")
    set(PJ_VERSION_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
endforeach()

set(PJ_LIBS "-lpjsua2-lib -lpjsua-lib -lpjsip-ua -lpjsip-simple -lpjsip-core -lpjmedia-codec -lpjmedia -lpjnath -lpjlib-util -lpjlib")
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
Version: ${PJ_VERSION_MAJOR}.${PJ_VERSION_MINOR}.${PJ_VERSION_REV}
Requires.private: gnutls
Libs: -L\${libdir} ${PJ_LIBS}
Libs.private: ${PJ_SYSLIBS}
Cflags: -I\${includedir}
")
endforeach()
vcpkg_fixup_pkgconfig()
