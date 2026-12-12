# leancrypto

LEANCRYPTO_VERSION := 1.9.1
LEANCRYPTO_URL := https://github.com/smuellerDD/leancrypto/archive/refs/tags/v$(LEANCRYPTO_VERSION).tar.gz

$(TARBALLS)/leancrypto-$(LEANCRYPTO_VERSION).tar.gz:
	$(call download,$(LEANCRYPTO_URL))

.sum-leancrypto: leancrypto-$(LEANCRYPTO_VERSION).tar.gz

leancrypto: leancrypto-$(LEANCRYPTO_VERSION).tar.gz .sum-leancrypto $(SRC)/leancrypto/android-getrandom.patch
	$(UNPACK)
	$(APPLY) $(SRC)/leancrypto/android-getrandom.patch
	$(MOVE)

LEANCRYPTO_CONF := --buildtype=release -Dtests=disabled
ifeq ($(ARCH),armv7a)
# The upstream ARMv7 assembly uses GCC flags unsupported by Android Clang.
LEANCRYPTO_CONF += -Ddisable-asm=true
endif

MESON_PKGS += leancrypto
