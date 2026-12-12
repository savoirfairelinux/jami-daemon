# GNU Libtasn1

LIBTASN1_VERSION := 4.21.0
PKG_CPE += cpe:2.3:a:gnu:libtasn1:$(LIBTASN1_VERSION):*:*:*:*:*:*:*
LIBTASN1_URL := $(GNU)/libtasn1/libtasn1-$(LIBTASN1_VERSION).tar.gz

ifeq ($(call need_pkg,"libtasn1 >= 4.9"),)
PKGS_FOUND += libtasn1
endif

$(TARBALLS)/libtasn1-$(LIBTASN1_VERSION).tar.gz:
	$(call download,$(LIBTASN1_URL))

.sum-libtasn1: libtasn1-$(LIBTASN1_VERSION).tar.gz

libtasn1: libtasn1-$(LIBTASN1_VERSION).tar.gz .sum-libtasn1
	$(UNPACK)
	$(MOVE)

.libtasn1: libtasn1
	cd $< && $(HOSTVARS) ./configure $(HOSTCONF) --enable-static --disable-shared --disable-doc
	$(MAKE) -C $</lib install
	touch $@
