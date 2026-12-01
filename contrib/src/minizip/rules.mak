# MINIZIP
LIBMINIZIP_VERSION := 4.0.7
PKG_CPE += cpe:2.3:a:minizip_project:minizip:$(LIBMINIZIP_VERSION):*:*:*:*:*:*:*
LIBMINIZIP_URL := https://github.com/zlib-ng/minizip-ng/archive/$(LIBMINIZIP_VERSION).tar.gz

ifdef HAVE_MACOSX
PKGS += minizip
ifeq ($(call need_pkg,"minizip >= 3.0.0"),)
PKGS_FOUND += minizip
endif
DEPS_minizip = zlib iconv
endif

# Plugin archives use stored or deflate entries. Disable unused codecs to
# avoid configure-time downloads and zstd 1.6's conflicting CMake exports.
MINIZIP_CONF := \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DMZ_LZMA=OFF \
		-DMZ_BZIP2=OFF \
		-DMZ_ZSTD=OFF \
		-DMZ_FORCE_FETCH_LIBS=ON \
		-DMZ_FETCH_LIBS=ON

$(TARBALLS)/minizip-ng-$(LIBMINIZIP_VERSION).tar.gz:
	$(call download,$(LIBMINIZIP_URL))

.sum-minizip: minizip-ng-$(LIBMINIZIP_VERSION).tar.gz

minizip: minizip-ng-$(LIBMINIZIP_VERSION).tar.gz
	$(UNPACK)
	$(MOVE)
ifdef HAVE_ANDROID
	cd $@ && cp -R contrib/android/include/* $(PREFIX)/include
endif

CMAKE_PKGS += minizip
