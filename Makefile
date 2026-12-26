# Lws build system
# Copyright (C) 2026 KDJCPM and contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `make` builds output/lws: the single Android 10 ARM64 executable. Everything
# Android-side (the screen helper jar and its native library) is packed into
# that file. `make host` and `make check` build x86-64 test binaries in CI;
# they are not release artifacts.

OUT := output
BUILD := build
GEN := $(BUILD)/gen
GEN_CLIENT := $(BUILD)/gen-client

ANDROID_HOME ?= $(firstword $(wildcard $(HOME)/Android/Sdk /opt/android-sdk))
NDK ?= $(lastword $(sort $(wildcard $(ANDROID_HOME)/ndk/*)))
NDK_BIN := $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin
ANDROID_CC := $(NDK_BIN)/aarch64-linux-android29-clang
ANDROID_AR := $(NDK_BIN)/llvm-ar
ANDROID_RANLIB := $(NDK_BIN)/llvm-ranlib
ANDROID_STRIP := $(NDK_BIN)/llvm-strip
ANDROID_JAR := $(ANDROID_HOME)/platforms/android-36/android.jar
BUILD_TOOLS := $(lastword $(sort $(wildcard $(ANDROID_HOME)/build-tools/*)))

MUSL_CC ?= aarch64-linux-musl-gcc
MUSL_AR ?= $(patsubst %gcc,%ar,$(MUSL_CC))
MUSL_RANLIB ?= $(patsubst %gcc,%ranlib,$(MUSL_CC))
MUSL_STRIP ?= $(patsubst %gcc,%strip,$(MUSL_CC))
HOST_CC ?= cc

WAYLAND_SCANNER ?= wayland-scanner
NPROC := $(shell nproc 2>/dev/null || echo 4)
GIT_REV := $(or $(shell git rev-parse --short=12 HEAD 2>/dev/null),unknown)
WARN := -Wall -Wextra -Wno-unused-parameter

WAYLAND_SRCS := \
	third_party/wayland/connection.c \
	third_party/wayland/event-loop.c \
	third_party/wayland/wayland-os.c \
	third_party/wayland/wayland-server.c \
	third_party/wayland/wayland-shm.c \
	third_party/wayland/wayland-util.c
PROTO_NAMES := wayland-protocol xdg-shell-protocol xdg-toplevel-icon-v1-protocol xdg-decoration-unstable-v1-protocol
PROTO_SRCS := $(addprefix $(GEN)/,$(addsuffix .c,$(PROTO_NAMES)))
CORE_SRCS := \
	src/compositor.c \
	src/output.c \
	src/surface.c \
	src/xdg.c \
	src/seat.c \
	src/overview.c \
	src/render.c \
	src/text.c \
	src/input.c
STATIC_SRCS := $(CORE_SRCS) src/util.c src/main.c src/probe.c src/launcher.c src/payload.c
HOST_SRCS := $(CORE_SRCS) src/util.c src/main.c src/probe.c
LIB_SRCS := $(CORE_SRCS) src/util.c src/android.c

INCLUDES := -I$(GEN) -Ithird_party/wayland -Isrc
CFLAGS_COMMON := -O2 -g $(WARN) -D_GNU_SOURCE -DLWS_GIT_REV='"$(GIT_REV)"'
WAYLAND_CFLAGS := -O2 -g -D_GNU_SOURCE -I$(GEN) -Ithird_party/wayland
LIBS_COMMON := -lm -pthread

.PHONY: all android host check check-arm64 test-client clean format dist
all: android

# ---- generated protocol code ------------------------------------------------

$(GEN):
	mkdir -p $@
$(GEN_CLIENT):
	mkdir -p $@

$(GEN)/wayland-server-protocol.h: third_party/wayland/wayland.xml | $(GEN)
	$(WAYLAND_SCANNER) server-header $< $@
$(GEN)/wayland-protocol.c: third_party/wayland/wayland.xml | $(GEN)
	$(WAYLAND_SCANNER) private-code $< $@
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

# ---- libffi for the two cross targets --------------------------------------
# Wayland's connection code uses libffi closures. The host test build uses the
# system libffi; the phone builds compile it from the vendored tarball.

# libffi's multilib layout puts the generated headers and libffi.a under a
# host triplet subdirectory, e.g. aarch64-unknown-linux-android/. Find them and
# copy them to a stable path: include/ + libffi.a in the build directory.
define build_libffi
$(BUILD)/libffi-$(1)/.stamp:
	rm -rf $(BUILD)/libffi-$(1)
	cp -r third_party/libffi $(BUILD)/libffi-$(1)
	cd $(BUILD)/libffi-$(1) && ./configure --host=$(2) \
		--disable-shared --enable-static --disable-docs \
		--disable-multi-os-directory CC="$(3)" AR="$(4)" \
		RANLIB="$(5)" CFLAGS="-O2 -fPIC" >configure.log 2>&1 || \
		{ tail -40 configure.log; false; }
	$(MAKE) -C $(BUILD)/libffi-$(1) -j$(NPROC) libffi.la >$(BUILD)/libffi-$(1)/make.log 2>&1 || \
		{ tail -40 $(BUILD)/libffi-$(1)/make.log; false; }
	ffi_inc=$$$$(dirname $$$$(find $(BUILD)/libffi-$(1) -name ffi.h | head -n 1)); \
	[ -n "$$$$ffi_inc" ] || { echo "libffi: no ffi.h under $(BUILD)/libffi-$(1)"; exit 1; }; \
	cp "$$$$ffi_inc/ffi.h" "$$$$ffi_inc/ffitarget.h" $(BUILD)/libffi-$(1)/include/; \
	ffi_lib=$$$$(find $(BUILD)/libffi-$(1) -name libffi.a | head -n 1); \
	[ -n "$$$$ffi_lib" ] || { echo "libffi: no libffi.a under $(BUILD)/libffi-$(1)"; exit 1; }; \
	cp "$$$$ffi_lib" $(BUILD)/libffi-$(1)/libffi.a; \
	touch $$@
endef
$(eval $(call build_libffi,android64,aarch64-linux-android,$(ANDROID_CC),$(ANDROID_AR),$(ANDROID_RANLIB)))
$(eval $(call build_libffi,static64,aarch64-linux-musl,$(MUSL_CC),$(MUSL_AR),$(MUSL_RANLIB)))

# ---- object compilation ----------------------------------------------------

# $(1)=platform, $(2)=compiler, $(3)=extra cflags, $(4)=include dirs
# Force dependencies before compiling anything that includes ffi.h.
$(BUILD)/libffi-host/.stamp:
	mkdir -p $(dir $@)
	touch $@

define platform_rules
$(BUILD)/$(1)/our/%.o: %.c $(GEN)/wayland-server-protocol.h $(GEN)/xdg-shell-server-protocol.h \
		$(GEN)/xdg-toplevel-icon-v1-server-protocol.h $(GEN)/xdg-decoration-unstable-v1-server-protocol.h | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(CFLAGS_COMMON) $(3) $(4) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/wl/%.o: %.c $(GEN)/wayland-server-protocol.h | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(WAYLAND_CFLAGS) $(3) $(4) -MMD -MP -c $$< -o $$@

$(BUILD)/$(1)/gen/%.o: $(GEN)/%.c | $(BUILD)/libffi-$(1)/.stamp
	@mkdir -p $$(dir $$@)
	$(2) $(WAYLAND_CFLAGS) $(3) $(4) -MMD -MP -c $$< -o $$@
endef
$(eval $(call platform_rules,android64,$(ANDROID_CC),-fPIC,$(INCLUDES) -I$(BUILD)/libffi-android64/include -I$(BUILD)/libffi-android64))
$(eval $(call platform_rules,static64,$(MUSL_CC),-DLWS_ANDROID=1,$(INCLUDES) -I$(BUILD)/libffi-static64/include -I$(BUILD)/libffi-static64))
$(eval $(call platform_rules,host,$(HOST_CC),,$(INCLUDES)))

# ---- Android screen payload: liblws.so + lws.jar ---------------------------

$(OUT)/lws.jar: java/lws/Screen.java | $(OUT)
	mkdir -p $(BUILD)/classes
	javac -source 8 -target 8 -Xlint:-options -cp "$(ANDROID_JAR)" -d $(BUILD)/classes java/lws/Screen.java
	$(BUILD_TOOLS)/d8 --release --min-api 29 --lib "$(ANDROID_JAR)" --output $@ $(BUILD)/classes/lws/*.class

$(OUT)/android64/liblws.so: $(addprefix $(BUILD)/android64/our/,$(patsubst %.c,%.o,$(LIB_SRCS))) \
		$(addprefix $(BUILD)/android64/wl/,$(patsubst %.c,%.o,$(WAYLAND_SRCS))) \
		$(addprefix $(BUILD)/android64/gen/,$(addsuffix .o,$(PROTO_NAMES))) | $(OUT) $(BUILD)/libffi-android64/.stamp
	@mkdir -p $(dir $@)
	$(ANDROID_CC) -O2 -shared $^ $(BUILD)/libffi-android64/libffi.a \
		-landroid -lnativewindow -llog $(LIBS_COMMON) -Wl,--no-undefined -o $@
	$(ANDROID_STRIP) --strip-unneeded $@

# ---- single executable: static musl ARM64 + packed payload ------------------
# payload.c .incbin's these two files, so both must exist before it compiles.

$(BUILD)/static64/our/src/payload.o: src/payload.c $(OUT)/lws.jar $(OUT)/android64/liblws.so \
		$(GEN)/wayland-server-protocol.h
	@mkdir -p $(dir $@)
	$(MUSL_CC) $(CFLAGS_COMMON) $(INCLUDES) -DLWS_ANDROID=1 \
		-DLWS_JAR='"$(OUT)/lws.jar"' -DLWS_LIB='"$(OUT)/android64/liblws.so"' \
		-MMD -MP -c $< -o $@

$(OUT)/lws: $(addprefix $(BUILD)/static64/our/,$(patsubst %.c,%.o,$(STATIC_SRCS))) \
		$(addprefix $(BUILD)/static64/wl/,$(patsubst %.c,%.o,$(WAYLAND_SRCS))) \
		$(addprefix $(BUILD)/static64/gen/,$(addsuffix .o,$(PROTO_NAMES))) | $(OUT) $(BUILD)/libffi-static64/.stamp
	$(MUSL_CC) -O2 -static $^ $(BUILD)/libffi-static64/libffi.a \
		$(LIBS_COMMON) -o $@
	$(MUSL_STRIP) --strip-all $@ || true
	@echo "Built $$(ls -lh $@ | awk '{print $$5}') $@"

$(OUT):
	mkdir -p $@

android: $(OUT)/lws

# ---- host test build --------------------------------------------------------

$(OUT)/host/lws: $(addprefix $(BUILD)/host/our/,$(patsubst %.c,%.o,$(HOST_SRCS))) \
		$(addprefix $(BUILD)/host/wl/,$(patsubst %.c,%.o,$(WAYLAND_SRCS))) \
		$(addprefix $(BUILD)/host/gen/,$(addsuffix .o,$(PROTO_NAMES))) | $(OUT)
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g $^ -lffi $(LIBS_COMMON) -o $@

$(OUT)/host/test-window: tests/test_window.c \
		$(GEN_CLIENT)/xdg-shell-client-protocol.h $(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.h \
		$(GEN_CLIENT)/xdg-shell-client-protocol.c $(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c | $(OUT)
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -Wall -Wextra -Wno-unused-parameter -I$(GEN_CLIENT) $(INCLUDES) \
		tests/test_window.c $(GEN_CLIENT)/xdg-shell-client-protocol.c \
		$(GEN_CLIENT)/xdg-toplevel-icon-v1-client-protocol.c \
		-lwayland-client $(LIBS_COMMON) -o $@

host: $(OUT)/host/lws $(OUT)/host/test-window
test-client: $(OUT)/host/test-window

check: host
	tests/run-tests.sh host $(OUT)/host/lws

check-arm64: test-client
	tests/run-tests.sh qemu $(OUT)/lws

dist: android
	mkdir -p dist
	cp $(OUT)/lws dist/lws
	(cd dist && sha256sum lws > SHA256SUMS)

format:
	clang-format -i src/*.c src/*.h src/android/*.c tests/*.c 2>/dev/null || true

clean:
	rm -rf $(BUILD) $(OUT) dist

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
