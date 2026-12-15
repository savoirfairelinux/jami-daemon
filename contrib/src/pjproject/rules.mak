# PJPROJECT
PJPROJECT_VERSION := bce9f5a79cd228101741559d1391748c0c5494aa
PJPROJECT_URL := https://github.com/pjsip/pjproject/archive/${PJPROJECT_VERSION}.tar.gz

# pjproject's aconfigure locates the GnuTLS *library* through pkg-config, but it
# probes the GnuTLS *header* under "<prefix>/include", where <prefix> is the value
# passed to --with-gnutls (it adds -I<prefix>/include unconditionally).
# Resolve the real GnuTLS prefix via pkg-config so both the header and library checks succeed;
# fall back to the contrib prefix for cross builds where GnuTLS is built into contrib.
# PKG_CONFIG stays the host tool when cross-compiling (see main.mak), so querying it
# would report the host prefix and place -I/usr/include ahead of the sysroot on the
# cross compiler's command line. GnuTLS is always built into contrib in that case.
ifndef IGNORE_SYSTEM_LIBS
ifndef HAVE_CROSS_COMPILE
PJPROJECT_GNUTLS_PREFIX := $(shell $(PKG_CONFIG) --variable=prefix gnutls 2>/dev/null)
endif
endif
ifeq ($(PJPROJECT_GNUTLS_PREFIX),)
PJPROJECT_GNUTLS_PREFIX := $(PREFIX)
endif

PJPROJECT_OPTIONS := --disable-sound        \
                     --enable-video         \
                     --enable-ext-sound     \
                     --disable-android-mediacodec \
                     --disable-speex-aec    \
                     --disable-g711-codec   \
                     --disable-l16-codec    \
                     --disable-gsm-codec    \
                     --disable-g722-codec   \
                     --disable-g7221-codec  \
                     --disable-speex-codec  \
                     --disable-ilbc-codec   \
                     --disable-opencore-amr \
                     --disable-silk         \
                     --disable-sdl          \
                     --disable-ffmpeg       \
                     --disable-v4l2         \
                     --disable-openh264     \
                     --disable-resample     \
                     --disable-libwebrtc    \
                     --with-gnutls=$(PJPROJECT_GNUTLS_PREFIX)

PKGS += pjproject

DEPS_pjproject += gnutls upnp

ifdef HAVE_LINUX
PJPROJECT_OPTIONS += --enable-epoll
ifdef IGNORE_SYSTEM_LIBS
# aconfigure probes both codecs; do not let an installed host copy win.
DEPS_pjproject += opus vpx
endif
endif

$(TARBALLS)/pjproject-$(PJPROJECT_VERSION).tar.gz:
	$(call download,$(PJPROJECT_URL))

.sum-pjproject: pjproject-$(PJPROJECT_VERSION).tar.gz

pjproject: pjproject-$(PJPROJECT_VERSION).tar.gz .sum-pjproject $(wildcard $(SRC)/pjproject/*.patch)
	$(UNPACK)
	$(APPLY) $(SRC)/pjproject/0000-sfl-delta.patch
	$(APPLY) $(SRC)/pjproject/0005-sdp-limits.patch
	$(APPLY) $(SRC)/pjproject/0007-adaptive-ice-nomination.patch
	$(APPLY) $(SRC)/pjproject/0008-ice-tcp-passive.patch
	$(APPLY) $(SRC)/pjproject/0009-ice-tcp-paths.patch
	$(APPLY) $(SRC)/pjproject/0010-ice-tcp-deadlines.patch
	$(APPLY) $(SRC)/pjproject/0011-ice-tcp-framing.patch
	$(APPLY) $(SRC)/pjproject/0012-ice-tcp-mappings.patch
	$(APPLY) $(SRC)/pjproject/0013-ice-tcp-check-lifetime.patch
ifdef HAVE_ANDROID
	$(APPLY) $(SRC)/pjproject/0001-android.patch
	$(APPLY) $(SRC)/pjproject/0006-android-gnutls-transport-callbacks.patch
endif
ifdef HAVE_IOS
	$(APPLY) $(SRC)/pjproject/0003-disable-ios-pointtopoint.patch
	$(APPLY) $(SRC)/pjproject/0004-ios-16.patch
endif
	$(UPDATE_AUTOCONFIG)
	$(MOVE)

.pjproject: pjproject
ifdef HAVE_IOS
    # provide DEVPATH and MIN_IOS to build arm64 simulator
	cd $< && ARCH="-arch $(ARCH)" IPHONESDK=$(IOS_SDK) $(HOSTVARS) EXCLUDE_APP=1 DEVPATH="$(DEVPATH)" MIN_IOS="$(MIN_IOS)" ./configure-iphone $(HOSTCONF) $(PJPROJECT_OPTIONS)
else ifdef HAVE_MACOSX
	cd $< && ARCH="-arch $(ARCH)" $(HOSTVARS) EXCLUDE_APP=1 ./aconfigure $(HOSTCONF) $(PJPROJECT_OPTIONS)
else
	cd $< && $(HOSTVARS) EXCLUDE_APP=1 ./aconfigure $(HOSTCONF) $(PJPROJECT_OPTIONS)
endif
	cd $< && EXCLUDE_APP=1 $(MAKE) && $(MAKE) install
	touch $@
