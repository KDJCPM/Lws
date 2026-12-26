# Lws build system (pure C, dynamic dependency chain)
# Copyright (C) 2026 KDJCPM and contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `make` builds the Android 10 ARM64 package:
#   output/lws/bin/lws
#   output/lws/lib/liblws.so
#   output/lws/lib/libwayland-server.so
#   output/lws/lib/libffi.so*
# and dist/lws-v<version>-android10-arm64.tar.gz. The executable has
# RUNPATH $ORIGIN/../lib; every non-Android-system dependency is bundled there.
#
# `make host` builds the same chain for the host (x86-64) and is used by the
# CI test job; it is not a release artifact. Android builds use the NDK
# (API 29, aarch64) and bionic; Android system libraries (libc/libm/libdl and,
# at runtime via dlopen, libandroid/libgui/libutils/libbinder_ndk) are not
# bundled.

OUT := output
BUILD := build
GEN := $(BUILD)/gen
GEN_CLIENT := $(BUILD)/gen-client
DIST := dist

ANDROID_HOME ?= $(firstword $(wildcard $(HOME)/Android/Sdk /opt/android-sdk))
NDK ?= $(lastword $(sort $(wildcard $(ANDROID_HOME)/ndk/*)))
NDK_BIN := $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin
ANDROID_CC := $(NDK_BIN)/aarch64-linux-android29-clang
ANDROID_AR := $(NDK_BIN)/llvm-ar
ANDROID_RANLIB := $(NDK_BIN)/llvm-ranlib
ANDROID_STRIP := $(NDK_BIN)/llvm-strip
HOST_CC ?= cc
HOST_AR ?= ar
HOST_RANLIB ?= ranlib
HOST_STRIP ?= strip

WAYLAND_SCANNER ?= wayland-scanner
NPROC := $(shell nproc 2>/dev/null || echo 4)
GIT_REV := $(or $(shell git rev-parse --short=12 HEAD 2>/dev/null),unknown)
VERSION := $(shell sed -n 's/^#define LWS_VERSION "\(.*\)"/\1/p' src/lws.h)
WARN := -Wall -Wextra -Wno-unused-parameter

WAYLAND_SRCS := \
	third_party/wayland/connection.c \
	third_party/wayland/event-loop.c \
	third_party/wayland/wayland-os.c \
	third_party/wayland/wayland-server.c \
	third_party/wayland/wayland-shm.c \
	third_party/wayland/wayland-util.c

PROTO_NAMES := wayland-protocol xdg-shell-protocol xdg-toplevel-icon-v1-protocol xdg-decoration-unstable-v1-protocol
XDG_PROTO_NAMES := xdg-shell-protocol xdg-toplevel-icon-v1-protocol xdg-decoration-unstable-v1-protocol

CORE_SRCS := \
	src/compositor.c \
	src/output.c \
	src/surface.c \
	src/xdg.c \
	src/seat.c \
	src/overview.c \
	src/render.c \
	src/text.c \
	src/input.c \
	src/util.c
BIN_SRCS := src/main.c src/entry.c src/probe.c

ANDROID_PKG := $(OUT)/lws
ANDROID_TAR := $(DIST)/lws-v$(VERSION)-android10-arm64.tar.gz
HOST_PKG := $(OUT)/host/lws

CFLAGS_COMMON := -O2 -g -fPIC $(WARN) -D_GNU_SOURCE -DLWS_GIT_REV='"$(GIT_REV)"'
LIBS_COMMON := -lm -ldl -pthread

.PHONY: all android host check check-arm64 test-client clean format dist
all: android

$(OUT):
	mkdir -p $@

# ---- generated protocol code ------------------------------------------------

$(GEN):
	mkdir -p $@
$(GEN_CLIENT):
	mkdir -p $@

$(GEN)/wayland-server-protocol.h: third_party/wayland/wayland.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/wayland-protocol.c: third_party/wayland/wayland.xml | $(GEN)
	$(WAYLAND_SCANNER) public-code $< $@
$(GEN)/xdg-shell-server-protocol.h: protocols/xdg-shell.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/xdg-shell-protocol.c: protocols/xdg-shell.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/xdg-toplevel-icon-v1-server-protocol.h: protocols/xdg-toplevel-icon-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/xdg-toplevel-icon-v1-protocol.c: protocols/xdg-toplevel-icon-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/xdg-decoration-unstable-v1-server-protocol.h: protocols/xdg-decoration-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/xdg-decoration-unstable-v1-protocol.c: protocols/xdg-decoration-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@

$(GEN_CLIENT)/xdg-shell-client-protocol.h: protocols/xdg-shell.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/xdg-shell-client-protocol.c: protocols/xdg-shell.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.h: protocols/xdg-toplevel-icon-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c: protocols/xdg-toplevel-icon-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@

# ---- libffi shared for each platform ---------------------------------------
# libffi's multilib layout puts generated headers and libffi.so* under a host
# triplet subdirectory. Copy them to stable places:
#   $(BUILD)/libffi-<p>/include/{ffi.h,ffitarget.h}
#   $(BUILD)/<p>/lib/libffi.so*

define build_libffi
$(BUILD)/libffi-$(1)/.stamp:
	rm -rf $(BUILD)/libffi-$(1) $(BUILD)/$(1)/lib
	cp -r third_party/libffi $(BUILD)/libffi-$(1)
	mkdir -p $(BUILD)/$(1)/lib
	cd $(BUILD)/libffi-$(1) && ./configure $(2) \
		--enable-shared --disable-static --disable-docs \
		--disable-multi-os-directory CC="$(3)" AR="$(4)" \
		RANLIB="$(5)" CFLAGS="-O2 -fPIC" >configure.log 2>&1 || \
		{ tail -40 configure.log; false; }
	$(MAKE) -C $(BUILD)/libffi-$(1) -j$(NPROC) libffi.la >$(BUILD)/libffi-$(1)/make.log 2>&1 || \
		{ tail -40 $(BUILD)/libffi-$(1)/make.log; false; }
	ffi_inc=$$$$(dirname $$$$(find $(BUILD)/libffi-$(1) -name ffi.h | head -n 1)); \
	[ -n "$$$$ffi_inc" ] || { echo "libffi: no ffi.h under $(BUILD)/libffi-$(1)"; exit 1; }; \
	cp "$$$$ffi_inc/ffi.h" "$$$$ffi_inc/ffitarget.h" $(BUILD)/libffi-$(1)/include/; \
	ffi_so=$$$$(find $(BUILD)/libffi-$(1) -path '*/.libs/libffi.so*' -print); \
	[ -n "$$$$ffi_so" ] || { echo "libffi: no shared library under $(BUILD)/libffi-$(1)"; exit 1; }; \
	echo "libffi shared files: $$$$ffi_so"; \
	for f in $$$$ffi_so; do cp -a "$$$$f" $(BUILD)/$(1)/lib/; done; \
	ls -la $(BUILD)/$(1)/lib; \
	touch $$@
endef
$(eval $(call build_libffi,android64,--host=aarch64-linux-android,$(ANDROID_CC),$(ANDROID_AR),$(ANDROID_RANLIB)))
$(eval $(call build_libffi,host,,$(HOST_CC),$(HOST_AR),$(HOST_RANLIB)))

# ---- object compilation ----------------------------------------------------

# $(1)=platform, $(2)=compiler, $(3)=extra cflags, $(4)=include dirs
define platform_rules
$(BUILD)/$(1)/our/%.o: %.c $(GEN)/wayland-server-protocol.h $(GEN)/xdg-shell-server-protocol.h \
		$(GEN)/xdg-toplevel-icon-v1-server-protocol.h $(GEN)/xdg-decoration-unstable-v1-server-protocol.h \
		| $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(3) $(4) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/wl/%.o: %.c $(GEN)/wayland-server-protocol.h | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(3) $(4) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/gen/%.o: $(GEN)/%.c | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(3) $(4) -MMD -MP -c $$< -o $$@
endef

INCLUDES := -I$(GEN) -Ithird_party/wayland -Isrc
ANDROID_INCLUDES := $(INCLUDES) -I$(BUILD)/libffi-android64/include -I$(BUILD)/libffi-android64
HOST_INCLUDES := $(INCLUDES) -I$(BUILD)/libffi-host/include -I$(BUILD)/libffi-host
$(eval $(call platform_rules,android64,$(ANDROID_CC),,$(ANDROID_INCLUDES)))
$(eval $(call platform_rules,host,$(HOST_CC),,$(HOST_INCLUDES)))

# ---- platform build definitions -------------------------------------------

# $(1)=platform, $(2)=cc, $(3)=strip, $(4)=liblws extra sources
define platform_build
$(BUILD)/$(1)/lib/libwayland-server.so: $$(addprefix $(BUILD)/$(1)/wl/,$$(patsubst %.c,%.o,$(WAYLAND_SRCS))) $(BUILD)/$(1)/gen/wayland-protocol.o | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) -shared -Wl,-soname,libwayland-server.so -Wl,-rpath,'$$$$ORIGIN' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/wl/,$$(patsubst %.c,%.o,$(WAYLAND_SRCS))) $(BUILD)/$(1)/gen/wayland-protocol.o \
		-L$(BUILD)/$(1)/lib -lffi $$(LIBS_COMMON) -Wl,--no-undefined -o $$@

$(BUILD)/$(1)/lib/liblws.so: $$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(CORE_SRCS) $(4))) $$(addprefix $(BUILD)/$(1)/gen/,$$(addsuffix .o,$(XDG_PROTO_NAMES))) $(BUILD)/$(1)/lib/libwayland-server.so
	@mkdir -p $$(dir $$@)
	$(2) -shared -Wl,-soname,liblws.so -Wl,-rpath,'$$$$ORIGIN' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(CORE_SRCS) $(4))) $$(addprefix $(BUILD)/$(1)/gen/,$$(addsuffix .o,$(XDG_PROTO_NAMES))) \
		-L$(BUILD)/$(1)/lib -lwayland-server -lffi $$(LIBS_COMMON) -Wl,--no-undefined -o $$@

$(BUILD)/$(1)/bin/lws: $$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(BIN_SRCS))) $(BUILD)/$(1)/lib/liblws.so $(BUILD)/$(1)/lib/libwayland-server.so | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) -Wl,-rpath,'$$$$ORIGIN/../lib' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(BIN_SRCS))) -Wl,--no-as-needed \
		-L$(BUILD)/$(1)/lib -llws -lwayland-server -lffi -Wl,--as-needed \
		$$(LIBS_COMMON) -o $$@
endef

EXE_android64 := $(BUILD)/android64/bin/lws
SO_LIBLWS_android64 := $(BUILD)/android64/lib/liblws.so
SO_WL_android64 := $(BUILD)/android64/lib/libwayland-server.so
EXE_host := $(BUILD)/host/bin/lws
SO_LIBLWS_host := $(BUILD)/host/lib/liblws.so
SO_WL_host := $(BUILD)/host/lib/libwayland-server.so

$(eval $(call platform_build,android64,$(ANDROID_CC),$(ANDROID_STRIP),src/android_display.c))
$(eval $(call platform_build,host,$(HOST_CC),$(HOST_STRIP),))

# ---- Android package: bin/ + lib/ with RUNPATH $ORIGIN/../lib ---------------

$(BUILD)/android64/package.stamp: $(EXE_android64) $(SO_LIBLWS_android64) $(SO_WL_android64) | $(BUILD)/libffi-android64/.stamp
	rm -rf $(ANDROID_PKG)
	mkdir -p $(ANDROID_PKG)/bin $(ANDROID_PKG)/lib
	cp $(EXE_android64) $(ANDROID_PKG)/bin/lws
	cp $(SO_LIBLWS_android64) $(SO_WL_android64) $(ANDROID_PKG)/lib/
	cp -a $(BUILD)/android64/lib/libffi.so* $(ANDROID_PKG)/lib/
	$(ANDROID_STRIP) --strip-all $(ANDROID_PKG)/bin/lws
	$(ANDROID_STRIP) --strip-unneeded $(ANDROID_PKG)/lib/liblws.so $(ANDROID_PKG)/lib/libwayland-server.so
	touch $@

$(ANDROID_TAR): $(BUILD)/android64/package.stamp
	mkdir -p $(DIST)
	tar -C $(OUT) -czf $@ lws

android: $(ANDROID_TAR)
	@echo "Android package: $(ANDROID_TAR)"
	@ls -lh $(ANDROID_TAR)

# ---- host package (CI tests only) ------------------------------------------

$(BUILD)/host/package.stamp: $(EXE_host) $(SO_LIBLWS_host) $(SO_WL_host) | $(BUILD)/libffi-host/.stamp
	rm -rf $(HOST_PKG)
	mkdir -p $(HOST_PKG)/bin $(HOST_PKG)/lib
	cp $(EXE_host) $(HOST_PKG)/bin/lws
	cp $(SO_LIBLWS_host) $(SO_WL_host) $(HOST_PKG)/lib/
	cp -a $(BUILD)/host/lib/libffi.so* $(HOST_PKG)/lib/
	touch $@

$(OUT)/host/test-window: tests/test_window.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h $(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c $(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c | $(OUT)
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -Wall -Wextra -Wno-unused-parameter -I$(GEN_CLIENT) $(INCLUDES) \
		tests/test_window.c $(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c \
		-lwayland-client $(LIBS_COMMON) -o $@

host: $(BUILD)/host/package.stamp $(OUT)/host/test-window
test-client: $(OUT)/host/test-window

check: host
	tests/run-tests.sh host $(HOST_PKG)/bin/lws

check-arm64: test-client
	tests/run-tests.sh qemu $(ANDROID_PKG)/bin/lws

dist: android
	(cd $(DIST) && sha256sum lws-v$(VERSION)-android10-arm64.tar.gz > SHA256SUMS)

format:
	clang-format -i src/*.c src/*.h tests/*.c 2>/dev/null || true

clean:
	rm -rf $(BUILD) $(OUT) $(DIST)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
