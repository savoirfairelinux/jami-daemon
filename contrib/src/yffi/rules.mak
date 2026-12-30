# YFFI (Y-CRDT "libyrs") — Rust CRDT engine used for real-time collaborative editing.
# Provides the C FFI (libyrs.a + libyrs.h) consumed by the daemon collaborative module.
PKGS += yffi
YFFI_VERSION := 03e14a0232903498299a9e717c7ee8001e40e5db
YFFI_URL := https://github.com/y-crdt/y-crdt/archive/$(YFFI_VERSION).tar.gz

ifeq ($(call need_pkg,'yrs >= 0.27'),)
PKGS_FOUND += yffi
endif

# Cross-compilation: map the contrib host triple to the matching Rust target
# triple, so cargo builds for the architecture the contrib tree is for instead
# of the one running the build. Android additionally needs cargo pointed at the
# NDK clang as linker. The contrib host triple uses "armv7a" while Rust uses
# "armv7"; everything else matches.
ifdef HAVE_ANDROID
YFFI_RUST_TARGET := $(patsubst armv7a-%,armv7-%,$(HOST))
YFFI_NDK_API := $(patsubst android-%,%,$(ANDROID_API))
# An NDK ships exactly one prebuilt toolchain, named after the machine that runs
# it (linux-x86_64, darwin-x86_64, darwin-arm64...). Read it rather than assume,
# so a build host that is not Linux/x86_64 is not left with a missing compiler.
YFFI_NDK_PREBUILT := $(firstword $(notdir $(wildcard $(ANDROID_NDK)/toolchains/llvm/prebuilt/*)))
YFFI_NDK_BIN := $(ANDROID_NDK)/toolchains/llvm/prebuilt/$(YFFI_NDK_PREBUILT)/bin
YFFI_NDK_CLANG := $(YFFI_NDK_BIN)/$(HOST)$(YFFI_NDK_API)-clang
YFFI_CARGO_LINKER_VAR := CARGO_TARGET_$(shell echo $(YFFI_RUST_TARGET) | tr 'a-z-' 'A-Z_')_LINKER
YFFI_CARGO_ENV := $(YFFI_CARGO_LINKER_VAR)="$(YFFI_NDK_CLANG)" \
	CC="$(YFFI_NDK_CLANG)" AR="$(YFFI_NDK_BIN)/llvm-ar"
YFFI_CARGO_TARGET_ARG := --target $(YFFI_RUST_TARGET)
YFFI_LIB_SUBDIR := $(YFFI_RUST_TARGET)/release
# Android's libc provides pthread; there is no separate -lpthread to link.
YFFI_PRIVATE_LIBS := -ldl -lm
else ifdef HAVE_MACOSX
# macOS packages are universal: one contrib tree is built per architecture and
# lipo(1) merges them. Cargo, left to itself, builds for the machine running the
# build, so both trees would hold the same slice and the merge fails with
# "have the same architectures (x86_64) and can't be in the same fat output
# file". Follow the contrib host triple instead. Rust spells arm64 "aarch64".
YFFI_RUST_TARGET := $(patsubst arm64,aarch64,$(ARCH))-apple-darwin
YFFI_CARGO_ENV :=
YFFI_CARGO_TARGET_ARG := --target $(YFFI_RUST_TARGET)
YFFI_LIB_SUBDIR := $(YFFI_RUST_TARGET)/release
YFFI_PRIVATE_LIBS := -lpthread -ldl -lm
else ifdef HAVE_IOS
# Same reasoning, with the added twist that the build machine is a Mac: without
# an explicit target an iOS tree would quietly receive a macOS library. The
# arm64 simulator has a triple of its own; the x86_64 one shares the device
# triple.
YFFI_RUST_ARCH := $(patsubst arm64,aarch64,$(ARCH))
ifeq ($(IOS_TARGET_PLATFORM),iPhoneOS)
YFFI_RUST_TARGET := $(YFFI_RUST_ARCH)-apple-ios
else ifeq ($(YFFI_RUST_ARCH),aarch64)
YFFI_RUST_TARGET := aarch64-apple-ios-sim
else
YFFI_RUST_TARGET := $(YFFI_RUST_ARCH)-apple-ios
endif
YFFI_CARGO_ENV :=
YFFI_CARGO_TARGET_ARG := --target $(YFFI_RUST_TARGET)
YFFI_LIB_SUBDIR := $(YFFI_RUST_TARGET)/release
YFFI_PRIVATE_LIBS := -lpthread -ldl -lm
else
YFFI_CARGO_ENV :=
YFFI_CARGO_TARGET_ARG :=
YFFI_LIB_SUBDIR := release
YFFI_PRIVATE_LIBS := -lpthread -ldl -lm
endif

$(TARBALLS)/yffi-$(YFFI_VERSION).tar.gz:
	$(call download,$(YFFI_URL))

.sum-yffi: yffi-$(YFFI_VERSION).tar.gz

yffi: yffi-$(YFFI_VERSION).tar.gz
	$(UNPACK)
	mv y-crdt-$(YFFI_VERSION) yffi-$(YFFI_VERSION)
	$(APPLY) $(SRC)/yffi/0001-avoid-if-let-guard.patch
	$(MOVE)

# Builds the static library for the active (native or Android cross) target. Only
# the static lib (libyrs.a) is installed; the C header is shipped with the source.
# --locked builds exactly what the upstream Cargo.lock pins: two builds of the same
# contrib revision then produce the same library, and a dependency published after
# ours cannot silently enter the build.
.yffi: yffi .sum-yffi
	@# Resolve both tools through rustup so standalone Rust binaries on PATH cannot
	@# end up using a different sysroot from the one rustup installs targets into.
	cd "$<" || exit 1; \
	rustup=; \
	cargo="$(CARGO)"; rustc="$(RUSTC)"; \
	if [ -z "$$cargo" ] && [ -z "$$rustc" ]; then \
		rustup=$$(command -v rustup || command -v "$(HOME)/.cargo/bin/rustup"); \
	fi; \
	if [ -n "$$rustup" ]; then \
		cargo=$$("$$rustup" which cargo) && rustc=$$("$$rustup" which rustc) || exit 1; \
	else \
		cargo=$${cargo:-cargo}; rustc=$${rustc:-rustc}; \
	fi; \
	for tool in "$$cargo" "$$rustc"; do \
		command -v "$$tool" >/dev/null 2>&1 || { \
			echo "yffi: $$tool not found. Install Rust or set CARGO and RUSTC." >&2; \
			exit 1; \
		}; \
	done; \
	if [ -n "$(YFFI_RUST_TARGET)" ]; then \
		libdir=$$("$$rustc" --print target-libdir --target=$(YFFI_RUST_TARGET)) || exit 1; \
		if [ ! -d "$$libdir" ] && [ -n "$$rustup" ]; then \
			echo "yffi: installing the Rust standard library for $(YFFI_RUST_TARGET)"; \
			"$$rustup" target add $(YFFI_RUST_TARGET) || exit 1; \
		fi; \
		if [ ! -d "$$libdir" ]; then \
			echo "yffi: install the Rust standard library for $(YFFI_RUST_TARGET) for $$rustc." >&2; \
			exit 1; \
		fi; \
	fi; \
	$(YFFI_CARGO_ENV) RUSTC="$$rustc" "$$cargo" build --release --locked --manifest-path yffi/Cargo.toml \
		--target-dir target $(YFFI_CARGO_TARGET_ARG)
	mkdir -p "$(PREFIX)/lib/pkgconfig" "$(PREFIX)/include"
	install -m644 $</target/$(YFFI_LIB_SUBDIR)/libyrs.a "$(PREFIX)/lib/libyrs.a"
	install -m644 $</tests-ffi/include/libyrs.h "$(PREFIX)/include/libyrs.h"
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@VERSION@|0.27.2|g' -e 's|@PRIVATE_LIBS@|$(YFFI_PRIVATE_LIBS)|g' \
		$(SRC)/yffi/yrs.pc.in > "$(PREFIX)/lib/pkgconfig/yrs.pc"
	touch $@
