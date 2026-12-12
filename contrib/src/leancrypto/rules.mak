# leancrypto

LEANCRYPTO_VERSION := 1.9.1
PKG_CPE += cpe:2.3:a:leancrypto:leancrypto:$(LEANCRYPTO_VERSION):*:*:*:*:*:*:*
LEANCRYPTO_URL := https://github.com/smuellerDD/leancrypto/archive/refs/tags/v$(LEANCRYPTO_VERSION).tar.gz

ifeq ($(call need_pkg,"leancrypto >= 1.2.0"),)
PKGS_FOUND += leancrypto
endif

$(TARBALLS)/leancrypto-$(LEANCRYPTO_VERSION).tar.gz:
	$(call download,$(LEANCRYPTO_URL))

.sum-leancrypto: leancrypto-$(LEANCRYPTO_VERSION).tar.gz

leancrypto: leancrypto-$(LEANCRYPTO_VERSION).tar.gz .sum-leancrypto
	$(UNPACK)
	$(APPLY) $(SRC)/leancrypto/android-getrandom.patch
	$(APPLY) $(SRC)/leancrypto/ios-random.patch
	$(APPLY) $(SRC)/leancrypto/noexecstack.patch
	$(APPLY) $(SRC)/leancrypto/windows-install-header.patch
	$(MOVE)

LEANCRYPTO_CONF := --buildtype=release -Dtests=disabled -Dapps=disabled
ifdef HAVE_ANDROID
ifeq ($(ARCH),armv7a)
# The upstream ARMv7 assembly uses GCC flags unsupported by Android Clang.
LEANCRYPTO_CONF += -Ddisable-asm=true
endif
endif

MESON_PKGS += leancrypto
