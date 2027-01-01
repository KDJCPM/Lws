# Lws build system: pure C, standard DRM/KMS + nested Wayland + headless.
# Copyright (C) 2026 KDJCPM and contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Targets:
#   make            Android 10 ARM64 package (NDK, bionic, dynamic chain)
#   make linux      Linux ARM64 package (aarch64-linux-gnu cross, glibc)
#   make host       host x86-64 package for tests
#   make dist       both Android + Linux tar.gz packages + SHA256SUMS
#   make check      host headless tests
#
# Every package is bin/lws + lib/ with RUNPATH $ORIGIN/../lib. Bundled libs:
# liblws.so, libdrm, libwayland-server, libwayland-client, libffi. Only the
# platform's system C runtime (bionic or glibc) is external; there is no
# Android SurfaceFlinger/libgui/libandroid dependency.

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

LINUX_CC ?= aarch64-linux-gnu-gcc
LINUX_AR ?= aarch64-linux-gnu-ar
LINUX_RANLIB ?= aarch64-linux-gnu-ranlib
LINUX_STRIP ?= aarch64-linux-gnu-strip

HOST_CC ?= cc
HOST_AR ?= ar
HOST_RANLIB ?= ranlib
HOST_STRIP ?= strip

WAYLAND_SCANNER ?= wayland-scanner
MESON ?= meson
NINJA ?= ninja
NPROC := $(shell nproc 2>/dev/null || echo 4)
GIT_REV := $(or $(shell git rev-parse --short=12 HEAD 2>/dev/null),unknown)
VERSION := $(shell sed -n 's/^#define LWS_VERSION "\(.*\)"/\1/p' src/lws.h)
WARN := -Wall -Wextra -Wno-unused-parameter

LIBDRM_SRC := third_party/libdrm
LIBDRM_OPTS := -Dtests=false -Dinstall-test-programs=false -Dudev=false \
	-Dfreedreno-kgsl=false -Dintel=disabled -Dradeon=disabled \
	-Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled \
	-Domap=disabled -Dexynos=disabled -Dfreedreno=disabled \
	-Dtegra=disabled -Dvc4=disabled -Detnaviv=disabled \
	-Dcairo-tests=disabled -Dman-pages=disabled -Dvalgrind=disabled

# Wayland 1.23.1 core, shared by the client and server libraries.
WAYLAND_COMMON_SRCS := \
	third_party/wayland/connection.c \
	third_party/wayland/wayland-os.c \
	third_party/wayland/wayland-util.c
WAYLAND_SERVER_SRCS := \
	third_party/wayland/event-loop.c \
	third_party/wayland/wayland-server.c \
	third_party/wayland/wayland-shm.c
WAYLAND_CLIENT_SRCS := third_party/wayland/wayland-client.c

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
	src/util.c \
	src/drm.c \
	src/wayland_backend.c \
	src/dmabuf.c \
	src/syncobj.c \
	src/extra_protocols.c \
	src/subcompositor.c \
	src/viewporter.c \
	src/data_device.c \
	src/pointer_ext.c \
	src/screencopy.c
BIN_SRCS := src/main.c src/entry.c src/probe.c

PROTO_SERVER_HEADS := \
	$(GEN)/wayland-server-protocol.h \
	$(GEN)/xdg-shell-server-protocol.h \
	$(GEN)/xdg-toplevel-icon-v1-server-protocol.h \
	$(GEN)/xdg-decoration-unstable-v1-server-protocol.h \
	$(GEN)/linux-dmabuf-v1-server-protocol.h \
	$(GEN)/linux-drm-syncobj-v1-server-protocol.h \
	$(GEN)/viewporter-server-protocol.h \
	$(GEN)/presentation-time-server-protocol.h \
	$(GEN)/fractional-scale-v1-server-protocol.h \
	$(GEN)/cursor-shape-v1-server-protocol.h \
	$(GEN)/single-pixel-buffer-v1-server-protocol.h \
	$(GEN)/content-type-v1-server-protocol.h \
	$(GEN)/tearing-control-v1-server-protocol.h \
	$(GEN)/xdg-output-unstable-v1-server-protocol.h \
	$(GEN)/xdg-activation-v1-server-protocol.h \
	$(GEN)/primary-selection-unstable-v1-server-protocol.h \
	$(GEN)/pointer-constraints-unstable-v1-server-protocol.h \
	$(GEN)/relative-pointer-unstable-v1-server-protocol.h \
	$(GEN)/keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h \
	$(GEN)/idle-inhibit-unstable-v1-server-protocol.h \
	$(GEN)/wlr-screencopy-unstable-v1-server-protocol.h
PROTO_CLIENT_HEADS := \
	$(GEN)/wayland-client-protocol.h \
	$(GEN_CLIENT)/xdg-shell-client-protocol.h \
	$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
	$(GEN_CLIENT)/linux-drm-syncobj-v1-client-protocol.h \
	$(GEN_CLIENT)/viewporter-client-protocol.h \
	$(GEN_CLIENT)/single-pixel-buffer-v1-client-protocol.h \
	$(GEN_CLIENT)/content-type-v1-client-protocol.h \
	$(GEN_CLIENT)/tearing-control-v1-client-protocol.h \
	$(GEN_CLIENT)/fractional-scale-v1-client-protocol.h \
	$(GEN_CLIENT)/cursor-shape-v1-client-protocol.h \
	$(GEN_CLIENT)/xdg-activation-v1-client-protocol.h \
	$(GEN_CLIENT)/presentation-time-client-protocol.h \
	$(GEN_CLIENT)/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h \
	$(GEN_CLIENT)/idle-inhibit-unstable-v1-client-protocol.h
PROTO_SERVER_NAMES := xdg-shell xdg-toplevel-icon-v1 xdg-decoration-unstable-v1 \
	linux-dmabuf-v1 viewporter presentation-time fractional-scale-v1 \
	cursor-shape-v1 single-pixel-buffer-v1 content-type-v1 \
	tearing-control-v1 xdg-output-unstable-v1 xdg-activation-v1
PROTO_ALL_HEADS := $(PROTO_SERVER_HEADS) $(PROTO_CLIENT_HEADS)

ANDROID_PKG := $(OUT)/android10-arm64
LINUX_PKG := $(OUT)/linux-arm64
HOST_PKG := $(OUT)/host/lws
ANDROID_TAR := $(DIST)/lws-v$(VERSION)-android10-arm64.tar.gz
LINUX_TAR := $(DIST)/lws-v$(VERSION)-linux-arm64.tar.gz

CFLAGS_COMMON := -O2 -g -fPIC $(WARN) -D_GNU_SOURCE -DLWS_GIT_REV='"$(GIT_REV)"'
LIBS_COMMON := -lm -ldl -pthread

.PHONY: all android linux host check check-arm64 check-nested test-client clean format dist

all: android

$(OUT):
	mkdir -p $@
$(BUILD):
	mkdir -p $@

# ---- generated protocol code ------------------------------------------------

$(GEN):
	mkdir -p $@
$(GEN_CLIENT):
	mkdir -p $@

$(GEN)/wayland-server-protocol.h: third_party/wayland/wayland.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/wayland-client-protocol.h: third_party/wayland/wayland.xml | $(GEN)
	$(WAYLAND_SCANNER) client-header $< $@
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

# Additional standard protocols: server headers + private protocol objects.
$(GEN)/linux-dmabuf-v1-server-protocol.h: protocols/linux-dmabuf-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/linux-dmabuf-v1-protocol.c: protocols/linux-dmabuf-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/linux-drm-syncobj-v1-server-protocol.h: protocols/linux-drm-syncobj-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/linux-drm-syncobj-v1-protocol.c: protocols/linux-drm-syncobj-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/viewporter-server-protocol.h: protocols/viewporter.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/viewporter-protocol.c: protocols/viewporter.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/presentation-time-server-protocol.h: protocols/presentation-time.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/presentation-time-protocol.c: protocols/presentation-time.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/fractional-scale-v1-server-protocol.h: protocols/fractional-scale-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/fractional-scale-v1-protocol.c: protocols/fractional-scale-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/cursor-shape-v1-server-protocol.h: protocols/cursor-shape-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/cursor-shape-v1-protocol.c: protocols/cursor-shape-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/single-pixel-buffer-v1-server-protocol.h: protocols/single-pixel-buffer-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/single-pixel-buffer-v1-protocol.c: protocols/single-pixel-buffer-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/content-type-v1-server-protocol.h: protocols/content-type-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/content-type-v1-protocol.c: protocols/content-type-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/tearing-control-v1-server-protocol.h: protocols/tearing-control-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/tearing-control-v1-protocol.c: protocols/tearing-control-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/xdg-output-unstable-v1-server-protocol.h: protocols/xdg-output-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/xdg-output-unstable-v1-protocol.c: protocols/xdg-output-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/xdg-activation-v1-server-protocol.h: protocols/xdg-activation-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/xdg-activation-v1-protocol.c: protocols/xdg-activation-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/primary-selection-unstable-v1-server-protocol.h: protocols/primary-selection-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/primary-selection-unstable-v1-protocol.c: protocols/primary-selection-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/pointer-constraints-unstable-v1-server-protocol.h: protocols/pointer-constraints-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/pointer-constraints-unstable-v1-protocol.c: protocols/pointer-constraints-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/relative-pointer-unstable-v1-server-protocol.h: protocols/relative-pointer-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/relative-pointer-unstable-v1-protocol.c: protocols/relative-pointer-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h: protocols/keyboard-shortcuts-inhibit-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/keyboard-shortcuts-inhibit-unstable-v1-protocol.c: protocols/keyboard-shortcuts-inhibit-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/idle-inhibit-unstable-v1-server-protocol.h: protocols/idle-inhibit-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/idle-inhibit-unstable-v1-protocol.c: protocols/idle-inhibit-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN)/wlr-screencopy-unstable-v1-server-protocol.h: protocols/wlr-screencopy-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/wlr-screencopy-unstable-v1-protocol.c: protocols/wlr-screencopy-unstable-v1.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@

$(GEN_CLIENT)/xdg-shell-client-protocol.h: protocols/xdg-shell.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/xdg-shell-client-protocol.c: protocols/xdg-shell.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.h: protocols/xdg-toplevel-icon-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c: protocols/xdg-toplevel-icon-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h: protocols/linux-dmabuf-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c: protocols/linux-dmabuf-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/linux-drm-syncobj-v1-client-protocol.h: protocols/linux-drm-syncobj-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/linux-drm-syncobj-v1-client-protocol.c: protocols/linux-drm-syncobj-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/wlr-screencopy-unstable-v1-client-protocol.h: protocols/wlr-screencopy-unstable-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/wlr-screencopy-unstable-v1-client-protocol.c: protocols/wlr-screencopy-unstable-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/viewporter-client-protocol.h: protocols/viewporter.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/viewporter-client-protocol.c: protocols/viewporter.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/single-pixel-buffer-v1-client-protocol.h: protocols/single-pixel-buffer-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/single-pixel-buffer-v1-client-protocol.c: protocols/single-pixel-buffer-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/content-type-v1-client-protocol.h: protocols/content-type-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/content-type-v1-client-protocol.c: protocols/content-type-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/tearing-control-v1-client-protocol.h: protocols/tearing-control-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/tearing-control-v1-client-protocol.c: protocols/tearing-control-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/fractional-scale-v1-client-protocol.h: protocols/fractional-scale-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/fractional-scale-v1-client-protocol.c: protocols/fractional-scale-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/cursor-shape-v1-client-protocol.h: protocols/cursor-shape-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/cursor-shape-v1-client-protocol.c: protocols/cursor-shape-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/xdg-activation-v1-client-protocol.h: protocols/xdg-activation-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/xdg-activation-v1-client-protocol.c: protocols/xdg-activation-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/presentation-time-client-protocol.h: protocols/presentation-time.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/presentation-time-client-protocol.c: protocols/presentation-time.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h: protocols/keyboard-shortcuts-inhibit-unstable-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.c: protocols/keyboard-shortcuts-inhibit-unstable-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@
$(GEN_CLIENT)/idle-inhibit-unstable-v1-client-protocol.h: protocols/idle-inhibit-unstable-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) client-header $< $@
$(GEN_CLIENT)/idle-inhibit-unstable-v1-client-protocol.c: protocols/idle-inhibit-unstable-v1.xml | $(GEN_CLIENT)
	$(WAYLAND_SCANNER) private-code $< $@

# ---- libffi shared for each platform ---------------------------------------
# Stable outputs: $(BUILD)/libffi-<p>/{include/ffi.h,lib?} and
# $(BUILD)/<p>/lib/libffi.so* (Android: unversioned; Linux: .so.8).

define build_libffi
$(BUILD)/libffi-$(1)/.stamp: | $(BUILD)
	mkdir -p $(BUILD)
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
	for f in $$$$ffi_so; do cp -a "$$$$f" $(BUILD)/$(1)/lib/; done; \
	touch $$@
endef
$(eval $(call build_libffi,android64,--host=aarch64-linux-android,$(ANDROID_CC),$(ANDROID_AR),$(ANDROID_RANLIB)))
$(eval $(call build_libffi,linux64,--host=aarch64-linux-gnu,$(LINUX_CC),$(LINUX_AR),$(LINUX_RANLIB)))
$(eval $(call build_libffi,host,,$(HOST_CC),$(HOST_AR),$(HOST_RANLIB)))

# ---- libdrm (meson) for each platform --------------------------------------
# $(BUILD)/<p>/lib/libdrm.so* is the bundled libdrm; Android builds an
# unversioned libdrm.so, Linux/host build libdrm.so.2*.

$(BUILD)/meson-android64.ini: | $(BUILD)
	{ echo "[binaries]"; \
	  echo "c = '$(ANDROID_CC)'"; \
	  echo "ar = '$(ANDROID_AR)'"; \
	  echo "strip = '$(ANDROID_STRIP)'"; \
	  echo "pkgconfig = 'pkg-config'"; \
	  echo "[host_machine]"; \
	  echo "system = 'linux'"; \
	  echo "cpu_family = 'aarch64'"; \
	  echo "cpu = 'aarch64'"; \
	  echo "endian = 'little'"; \
	  echo "[properties]"; \
	  echo "needs_exe_wrapper = true"; \
	} > $@

$(BUILD)/meson-linux64.ini: | $(BUILD)
	{ echo "[binaries]"; \
	  echo "c = '$(LINUX_CC)'"; \
	  echo "ar = '$(LINUX_AR)'"; \
	  echo "strip = '$(LINUX_STRIP)'"; \
	  echo "pkgconfig = 'pkg-config'"; \
	  echo "[host_machine]"; \
	  echo "system = 'linux'"; \
	  echo "cpu_family = 'aarch64'"; \
	  echo "cpu = 'aarch64'"; \
	  echo "endian = 'little'"; \
	  echo "[properties]"; \
	  echo "needs_exe_wrapper = true"; \
	} > $@

define build_libdrm
$(BUILD)/libdrm-$(1)/.stamp: $(2) | $(BUILD)
	mkdir -p $(BUILD)
	rm -rf $(BUILD)/libdrm-$(1)
	$(MESON) setup $(BUILD)/libdrm-$(1) $(LIBDRM_SRC) $(3) $(LIBDRM_OPTS) \
		--wrap-mode=nodownload >$(BUILD)/libdrm-$(1).setup.log 2>&1 || \
		{ tail -60 $(BUILD)/libdrm-$(1).setup.log; false; }
	$(NINJA) -C $(BUILD)/libdrm-$(1) >$(BUILD)/libdrm-$(1).build.log 2>&1 || \
		{ tail -60 $(BUILD)/libdrm-$(1).build.log; false; }
	rm -f $(BUILD)/$(1)/lib/libdrm.so*
	find $(BUILD)/libdrm-$(1) -maxdepth 1 -name 'libdrm.so*' ! -type d \
		-exec cp -a {} $(BUILD)/$(1)/lib/ \;
	ls -la $(BUILD)/$(1)/lib/libdrm.so*; \
	touch $$@
endef
$(eval $(call build_libdrm,android64,$(BUILD)/meson-android64.ini,--cross-file $(BUILD)/meson-android64.ini))
$(eval $(call build_libdrm,linux64,$(BUILD)/meson-linux64.ini,--cross-file $(BUILD)/meson-linux64.ini))
$(eval $(call build_libdrm,host,,))

# ---- object compilation ----------------------------------------------------
# $(1)=platform, $(2)=compiler, $(3)=liblws extra sources

define platform_rules
$(BUILD)/$(1)/our/%.o: %.c $(PROTO_ALL_HEADS) | $(BUILD)/libffi-$(1)/.stamp $(BUILD)/libdrm-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(INCLUDES_$(1)) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/wl/%.o: %.c $(PROTO_ALL_HEADS) | $(BUILD)/libffi-$(1)/.stamp $(BUILD)/libdrm-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(INCLUDES_$(1)) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/gen/%.o: $(GEN)/%.c $(PROTO_ALL_HEADS) $(GEN)/wayland-protocol.c | $(BUILD)/libffi-$(1)/.stamp $(BUILD)/libdrm-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(INCLUDES_$(1)) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/gen/wayland-protocol-client.o: $(GEN)/wayland-protocol.c $(PROTO_ALL_HEADS) | $(BUILD)/libffi-$(1)/.stamp $(BUILD)/libdrm-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(INCLUDES_$(1)) -MMD -MP -c $$< -o $$@
endef

INCLUDES := -I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland -Isrc \
	-Ithird_party/libdrm -Ithird_party/libdrm/include/drm
INCLUDES_android64 := $(INCLUDES) -I$(BUILD)/libffi-android64/include -I$(BUILD)/libffi-android64
INCLUDES_linux64 := $(INCLUDES) -I$(BUILD)/libffi-linux64/include -I$(BUILD)/libffi-linux64
INCLUDES_host := $(INCLUDES) -I$(BUILD)/libffi-host/include -I$(BUILD)/libffi-host
$(eval $(call platform_rules,android64,$(ANDROID_CC)))
$(eval $(call platform_rules,linux64,$(LINUX_CC)))
$(eval $(call platform_rules,host,$(HOST_CC)))

# ---- platform build rules --------------------------------------------------

define platform_build
$(BUILD)/$(1)/lib/libwayland-server.so: \
		$$(addprefix $(BUILD)/$(1)/wl/,$$(patsubst %.c,%.o,$(WAYLAND_COMMON_SRCS) $(WAYLAND_SERVER_SRCS))) \
		$(BUILD)/$(1)/gen/wayland-protocol.o | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) -shared -Wl,-soname,libwayland-server.so -Wl,-rpath,'$$$$ORIGIN' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/wl/,$$(patsubst %.c,%.o,$(WAYLAND_COMMON_SRCS) $(WAYLAND_SERVER_SRCS))) \
		$(BUILD)/$(1)/gen/wayland-protocol.o \
		-L$(BUILD)/$(1)/lib -lffi $$(LIBS_COMMON) -Wl,--no-undefined -o $$@

$(BUILD)/$(1)/lib/libwayland-client.so: \
		$$(addprefix $(BUILD)/$(1)/wl/,$$(patsubst %.c,%.o,$(WAYLAND_COMMON_SRCS) $(WAYLAND_CLIENT_SRCS))) \
		$(BUILD)/$(1)/gen/wayland-protocol-client.o | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) -shared -Wl,-soname,libwayland-client.so -Wl,-rpath,'$$$$ORIGIN' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/wl/,$$(patsubst %.c,%.o,$(WAYLAND_COMMON_SRCS) $(WAYLAND_CLIENT_SRCS))) \
		$(BUILD)/$(1)/gen/wayland-protocol-client.o \
		-L$(BUILD)/$(1)/lib -lffi $$(LIBS_COMMON) -Wl,--no-undefined -o $$@

$(BUILD)/$(1)/lib/liblws.so: \
		$$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(CORE_SRCS))) \
		$(BUILD)/$(1)/gen/xdg-shell-protocol.o \
		$(BUILD)/$(1)/gen/xdg-toplevel-icon-v1-protocol.o \
		$(BUILD)/$(1)/gen/xdg-decoration-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/linux-dmabuf-v1-protocol.o \
		$(BUILD)/$(1)/gen/linux-drm-syncobj-v1-protocol.o \
		$(BUILD)/$(1)/gen/viewporter-protocol.o \
		$(BUILD)/$(1)/gen/presentation-time-protocol.o \
		$(BUILD)/$(1)/gen/fractional-scale-v1-protocol.o \
		$(BUILD)/$(1)/gen/cursor-shape-v1-protocol.o \
		$(BUILD)/$(1)/gen/single-pixel-buffer-v1-protocol.o \
		$(BUILD)/$(1)/gen/content-type-v1-protocol.o \
		$(BUILD)/$(1)/gen/tearing-control-v1-protocol.o \
		$(BUILD)/$(1)/gen/xdg-output-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/xdg-activation-v1-protocol.o \
		$(BUILD)/$(1)/gen/primary-selection-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/pointer-constraints-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/relative-pointer-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/keyboard-shortcuts-inhibit-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/idle-inhibit-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/wlr-screencopy-unstable-v1-protocol.o \
		$(BUILD)/$(1)/lib/libwayland-server.so $(BUILD)/$(1)/lib/libwayland-client.so \
		| $(BUILD)/libdrm-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) -shared -Wl,-soname,liblws.so -Wl,-rpath,'$$$$ORIGIN' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(CORE_SRCS))) \
		$(BUILD)/$(1)/gen/xdg-shell-protocol.o \
		$(BUILD)/$(1)/gen/xdg-toplevel-icon-v1-protocol.o \
		$(BUILD)/$(1)/gen/xdg-decoration-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/linux-dmabuf-v1-protocol.o \
		$(BUILD)/$(1)/gen/linux-drm-syncobj-v1-protocol.o \
		$(BUILD)/$(1)/gen/viewporter-protocol.o \
		$(BUILD)/$(1)/gen/presentation-time-protocol.o \
		$(BUILD)/$(1)/gen/fractional-scale-v1-protocol.o \
		$(BUILD)/$(1)/gen/cursor-shape-v1-protocol.o \
		$(BUILD)/$(1)/gen/single-pixel-buffer-v1-protocol.o \
		$(BUILD)/$(1)/gen/content-type-v1-protocol.o \
		$(BUILD)/$(1)/gen/tearing-control-v1-protocol.o \
		$(BUILD)/$(1)/gen/xdg-output-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/xdg-activation-v1-protocol.o \
		$(BUILD)/$(1)/gen/primary-selection-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/pointer-constraints-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/relative-pointer-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/keyboard-shortcuts-inhibit-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/idle-inhibit-unstable-v1-protocol.o \
		$(BUILD)/$(1)/gen/wlr-screencopy-unstable-v1-protocol.o \
		-L$(BUILD)/$(1)/lib -lwayland-server -lwayland-client -lffi -ldrm \
		$$(LIBS_COMMON) -Wl,--no-undefined -o $$@

$(BUILD)/$(1)/bin/lws: \
		$$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(BIN_SRCS))) \
		$(BUILD)/$(1)/lib/liblws.so $(BUILD)/$(1)/lib/libwayland-server.so \
		$(BUILD)/$(1)/lib/libwayland-client.so | $(BUILD)/libdrm-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) -Wl,-rpath,'$$$$ORIGIN/../lib' -Wl,--enable-new-dtags \
		$$(addprefix $(BUILD)/$(1)/our/,$$(patsubst %.c,%.o,$(BIN_SRCS))) -Wl,--no-as-needed \
		-L$(BUILD)/$(1)/lib -llws -lwayland-server -lwayland-client -lffi -ldrm \
		-Wl,--as-needed $$(LIBS_COMMON) -o $$@
endef

$(eval $(call platform_build,android64,$(ANDROID_CC)))
$(eval $(call platform_build,linux64,$(LINUX_CC)))
$(eval $(call platform_build,host,$(HOST_CC)))

# ---- packages --------------------------------------------------------------

# $(1)=platform, $(2)=package dir, $(3)=strip command
define package_rules
$(2)/.stamp: $(BUILD)/$(1)/bin/lws $(BUILD)/$(1)/lib/liblws.so \
		$(BUILD)/$(1)/lib/libwayland-server.so $(BUILD)/$(1)/lib/libwayland-client.so \
		| $(BUILD)/libffi-$(1)/.stamp $(BUILD)/libdrm-$(1)/.stamp
	rm -rf $(2)
	mkdir -p $(2)/bin $(2)/lib
	cp $(BUILD)/$(1)/bin/lws $(2)/bin/lws
	cp $(BUILD)/$(1)/lib/liblws.so $(BUILD)/$(1)/lib/libwayland-server.so \
		$(BUILD)/$(1)/lib/libwayland-client.so $(2)/lib/
	cp -a $(BUILD)/$(1)/lib/libffi.so* $(2)/lib/
	cp -a $(BUILD)/$(1)/lib/libdrm.so* $(2)/lib/
	$(3) --strip-all $(2)/bin/lws
	$(3) --strip-unneeded $(2)/lib/liblws.so $(2)/lib/libwayland-server.so \
		$(2)/lib/libwayland-client.so
	touch $$@
endef

$(eval $(call package_rules,android64,$(OUT)/android10-arm64,$(ANDROID_STRIP)))
$(eval $(call package_rules,linux64,$(OUT)/linux-arm64,$(LINUX_STRIP)))
$(eval $(call package_rules,host,$(OUT)/host/lws,$(HOST_STRIP)))

$(ANDROID_TAR): $(OUT)/android10-arm64/.stamp
	mkdir -p $(DIST)
	rm -rf $(BUILD)/tar-android && mkdir -p $(BUILD)/tar-android
	cp -a $(OUT)/android10-arm64 $(BUILD)/tar-android/lws
	rm -f $(BUILD)/tar-android/lws/.stamp
	tar -C $(BUILD)/tar-android -czf $@ lws

$(LINUX_TAR): $(OUT)/linux-arm64/.stamp
	mkdir -p $(DIST)
	rm -rf $(BUILD)/tar-linux && mkdir -p $(BUILD)/tar-linux
	cp -a $(OUT)/linux-arm64 $(BUILD)/tar-linux/lws
	rm -f $(BUILD)/tar-linux/lws/.stamp
	tar -C $(BUILD)/tar-linux -czf $@ lws

android: $(ANDROID_TAR)
	@echo "Android package: $(ANDROID_TAR)"
linux: $(LINUX_TAR)
	@echo "Linux package: $(LINUX_TAR)"
dist: $(ANDROID_TAR) $(LINUX_TAR)
	(cd $(DIST) && sha256sum lws-v$(VERSION)-android10-arm64.tar.gz \
		lws-v$(VERSION)-linux-arm64.tar.gz > SHA256SUMS)

# ---- test client / checks --------------------------------------------------

$(OUT)/host/test-window: tests/test_window.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN_CLIENT) -Ithird_party/wayland $(INCLUDES) \
		tests/test_window.c $(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client $(LIBS_COMMON) -o $@

$(OUT)/host/test-protocols: tests/test_protocols.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/single-pixel-buffer-v1-client-protocol.h \
		$(GEN_CLIENT)/content-type-v1-client-protocol.h \
		$(GEN_CLIENT)/tearing-control-v1-client-protocol.h \
		$(GEN_CLIENT)/fractional-scale-v1-client-protocol.h \
		$(GEN_CLIENT)/cursor-shape-v1-client-protocol.h \
		$(GEN_CLIENT)/xdg-activation-v1-client-protocol.h \
		$(GEN_CLIENT)/presentation-time-client-protocol.h \
		$(GEN_CLIENT)/viewporter-client-protocol.h \
		$(GEN_CLIENT)/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h \
		$(GEN_CLIENT)/idle-inhibit-unstable-v1-client-protocol.h \
		$(GEN_CLIENT)/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.c \
		$(GEN_CLIENT)/idle-inhibit-unstable-v1-client-protocol.c \
		$(GEN_CLIENT)/viewporter-client-protocol.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/single-pixel-buffer-v1-client-protocol.c \
		$(GEN_CLIENT)/content-type-v1-client-protocol.c \
		$(GEN_CLIENT)/tearing-control-v1-client-protocol.c \
		$(GEN_CLIENT)/fractional-scale-v1-client-protocol.c \
		$(GEN_CLIENT)/cursor-shape-v1-client-protocol.c \
		$(GEN_CLIENT)/xdg-activation-v1-client-protocol.c \
		$(GEN_CLIENT)/presentation-time-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		tests/test_protocols.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/single-pixel-buffer-v1-client-protocol.c \
		$(GEN_CLIENT)/content-type-v1-client-protocol.c \
		$(GEN_CLIENT)/tearing-control-v1-client-protocol.c \
		$(GEN_CLIENT)/fractional-scale-v1-client-protocol.c \
		$(GEN_CLIENT)/cursor-shape-v1-client-protocol.c \
		$(GEN_CLIENT)/xdg-activation-v1-client-protocol.c \
		$(GEN_CLIENT)/presentation-time-client-protocol.c \
		$(GEN_CLIENT)/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.c \
		$(GEN_CLIENT)/idle-inhibit-unstable-v1-client-protocol.c \
		$(GEN_CLIENT)/viewporter-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client $(LIBS_COMMON) -o $@

$(OUT)/host/test-dmabuf-feedback: tests/test_dmabuf_feedback.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		tests/test_dmabuf_feedback.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client $(LIBS_COMMON) -o $@

$(OUT)/host/test-dmabuf-sw: tests/test_dmabuf_sw.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		-Ithird_party/libdrm/include/drm \
		tests/test_dmabuf_sw.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client $(LIBS_COMMON) -o $@

$(OUT)/host/test-drm-syncobj: tests/test_drm_syncobj.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		$(GEN_CLIENT)/linux-drm-syncobj-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-drm-syncobj-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		-Ithird_party/libdrm -Ithird_party/libdrm/include/drm \
		tests/test_drm_syncobj.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		$(GEN_CLIENT)/linux-drm-syncobj-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client -ldrm $(LIBS_COMMON) -o $@

$(OUT)/host/test-dmabuf-direct: tests/test_dmabuf_direct.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		$(GEN_CLIENT)/wlr-screencopy-unstable-v1-client-protocol.h \
		$(GEN_CLIENT)/wlr-screencopy-unstable-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		-Ithird_party/libdrm -Ithird_party/libdrm/include/drm \
		tests/test_dmabuf_direct.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		$(GEN_CLIENT)/wlr-screencopy-unstable-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client -ldrm $(LIBS_COMMON) -o $@

$(OUT)/host/test-dmabuf-yuv: tests/test_dmabuf_yuv.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		-Ithird_party/libdrm/include/drm \
		tests/test_dmabuf_yuv.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client $(LIBS_COMMON) -o $@

$(OUT)/host/test-zorder: tests/test_zorder.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.h \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		| $(OUT) $(BUILD)/host/lib/libwayland-client.so
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
		-I$(GEN) -I$(GEN_CLIENT) -Ithird_party/wayland \
		-Ithird_party/libdrm/include/drm \
		tests/test_zorder.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/linux-dmabuf-v1-client-protocol.c \
		-L$(BUILD)/host/lib -Wl,-rpath,$(abspath $(BUILD)/host/lib) \
		-lwayland-client $(LIBS_COMMON) -o $@

host: $(OUT)/host/lws/.stamp $(OUT)/host/test-window $(OUT)/host/test-protocols $(OUT)/host/test-dmabuf-feedback $(OUT)/host/test-dmabuf-sw $(OUT)/host/test-drm-syncobj $(OUT)/host/test-dmabuf-direct $(OUT)/host/test-dmabuf-yuv $(OUT)/host/test-zorder
test-client: $(OUT)/host/test-window $(OUT)/host/test-protocols $(OUT)/host/test-dmabuf-feedback $(OUT)/host/test-dmabuf-sw $(OUT)/host/test-drm-syncobj $(OUT)/host/test-dmabuf-direct $(OUT)/host/test-dmabuf-yuv $(OUT)/host/test-zorder

check: host
	tests/run-tests.sh host $(OUT)/host/lws/bin/lws

check-arm64: test-client
	LWS_ANDROID_SYSROOT=$${LWS_ANDROID_SYSROOT:-build/android10-sysroot} \
		tests/run-tests.sh qemu $(OUT)/android10-arm64/bin/lws

format:
	clang-format -i src/*.c src/*.h tests/*.c 2>/dev/null || true

clean:
	rm -rf $(BUILD) $(OUT) $(DIST)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
