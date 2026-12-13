# Makefile for morpthis_player

# Target executables
HOST_BIN = morpthis_player_host
TARGET_BIN = morpthis_player
# Built from launcher/, see "morpthis_launch" below.
LAUNCH_BIN = morpthis_launch

# The unstripped copy of the target binary, kept beside the stripped one.
#
# It is what a backtrace, addr2line or gdb need: the stripped binary that goes
# on the device carries no symbol table and no DWARF, so an address out of a
# crash log means nothing without this file. The two are the same build, so an
# address from one resolves in the other.
TARGET_DEBUG_BIN = morpthis_player_debug

LVGL_DIR = $(CURDIR)/lvgl
ROCKBOX_TOOLCHAIN_DIR = $(CURDIR)/rockbox-toolchain

# The app SDK's public headers. The player implements that API, so it needs the
# declarations even though the apps are built in another repository. Clone
# morpthis-sdk beside this checkout (the default) or set MORPTHIS_SDK.
MORPTHIS_SDK ?= ../../morpthis-sdk
MORPTHIS_SDK_INCLUDE := $(MORPTHIS_SDK)/include
MORPTHIS_APP_API_MAP := $(CURDIR)/src/system/apps/morpthis.ld

CC = gcc
CROSS_CC ?= $(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-gcc

# Optional launcher in front of the target compiler, e.g. CROSS_CC_LAUNCH=ccache
# in CI. It is kept out of CROSS_CC on purpose: that path is a prerequisite that
# builds the toolchain when it is missing, and a launcher always exists, so
# folding it in would hide a missing toolchain instead of triggering the build.
CROSS_CC_LAUNCH ?=

# The interface uses the per-flag object API (lv_obj_set_hidden() and the
# rest) and lv_text_ap_strlen(), neither of which exists before 9.6. It also
# includes some of LVGL's private headers (lv_timer_private.h,
# lv_event_private.h, lv_roller_private.h and others) from src/.
LVGL_VER = 9.6.0

# Self-bootstrap: clone LVGL if its sources aren't there yet, before evaluating
# variables. Checking for lvgl/src rather than lvgl/ matters on a fresh checkout:
# an empty lvgl/ directory (for example a stale submodule entry) would otherwise
# suppress the clone and leave LVGL_SRCS empty.
ifeq ($(wildcard $(LVGL_DIR)/src),)
$(info Cloning LVGL v$(LVGL_VER)...)
$(shell git clone --depth 1 -b v$(LVGL_VER) https://github.com/lvgl/lvgl.git)
endif

# Read out of the headers, so a checkout with no git history still answers.
# All three places are tried: the macros sit in lvgl.h up to 9.1, in
# lv_version.h from 9.2 and in include/lvgl/lv_version.h from 9.6.
LVGL_VER_FOUND := $(shell sed -n 's/^\#define LVGL_VERSION_\(MAJOR\|MINOR\|PATCH\) *\([0-9]*\).*/\2/p' \
					$(LVGL_DIR)/include/lvgl/lv_version.h $(LVGL_DIR)/lv_version.h $(LVGL_DIR)/lvgl.h \
					2>/dev/null | head -3 | paste -sd. -)
ifneq ($(LVGL_VER_FOUND),)
ifneq ($(LVGL_VER_FOUND),$(LVGL_VER))
$(warning lvgl/ holds $(LVGL_VER_FOUND) and this player needs $(LVGL_VER).)
$(warning Remove the lvgl directory and run make again to fetch the right one.)
$(error wrong LVGL version)
endif
endif

# Compile flags.
#
#   -DLV_CONF_INCLUDE_SIMPLE=1  lets lv_conf.h be included as "lv_conf.h".
#   -MMD -MP                    write a .d per object, pulled back in at the
#                               bottom of this file so a header edit rebuilds.
#   -D_FILE_OFFSET_BITS=64      required on the 32-bit target: without it
#                               readdir()/stat() fail with EOVERFLOW on an inode
#                               or offset wider than 32 bits, which an exFAT
#                               card produces routinely.
CFLAGS = -O3 -g -Wall -MMD -MP -D_FILE_OFFSET_BITS=64 -I. -I$(LVGL_DIR) -I$(MORPTHIS_SDK_INCLUDE) -DLV_CONF_INCLUDE_SIMPLE=1
# On the host the audio libraries are the system ones (libopusfile-dev,
# libwavpack-dev); on the target they are the ones this Makefile builds below.
# opusfile.h includes <opus_multistream.h> unprefixed, so the opus/ directory
# has to be among the -I in both cases.
HOST_CFLAGS = $(CFLAGS) -DHOST_BUILD=1 $(shell sdl2-config --cflags) $(shell pkg-config --cflags freetype2) \
			  $(shell pkg-config --cflags opusfile wavpack)
# -include glibc_compat.h must enter EVERY translation unit of the target
# build: it carries the .symver lines that keep five maths functions on the
# names the device's glibc 2.22 knows, and a .symver applies only to its own
# unit. Target only.
#
# -march=mips32r2: the toolchain is configured without --with-arch, and for the
# o32 ABI GCC then defaults to MIPS I. The X1600's core runs MIPS32r2 (the
# device's kernel modules and bluealsa are built for it), which gives mul, madd,
# conditional moves and no load delay slots.
#
# -mno-madd4: no madd.s/msub.s. Every float multiply and add stays a separate,
# separately rounded instruction, as in a MIPS I build.
#
# -mplt: the player is an executable at a fixed address, so its code need not
# be position-independent. Without this GCC compiles it as if it were a shared
# library: every function that calls another sets up $gp, every call loads its
# target from the GOT and jumps through a register, $gp is reloaded after each
# call, and every global is two loads. With it a call is a plain jal and a
# global is lui+lw; calls into the shared libraries go through a PLT the linker
# builds, and their data (stdout, stderr) is copied into the executable. The
# arithmetic is untouched: only how code and data are reached. Needs a dynamic
# linker with MIPS PLT support, which glibc has had since 2.9 (the device has
# 2.22). Ignored for anything built with -fPIC.
# This fork's target package is for the TempoTec V1. The runtime BOARD value
# still wins (BOARD=tempotec_v1, or MORPTHIS_PANEL on the simulator), while host
# builds stay regular unless either is supplied.
# -DNDEBUG is the release switch for debugging: it removes LVGL's per-call
# argument checks, its assertions and its log (lv_conf.h keys off it), and the
# C library assertions in the vendored decoders. The host build deliberately
# does not set it. -g stays: the unstripped morpthis_player_debug is what a
# crash address is resolved against, and it costs no run time.
TARGET_CFLAGS = $(CFLAGS) -DNDEBUG -DBOARD_DEFAULT_TEMPOTEC_V1=1 -march=mips32r2 -mno-madd4 -mplt -I$(LVGL_DIR)/src -I$(FREETYPE_PREFIX)/include/freetype2 \
				-I$(AUDIO_PREFIX)/include -I$(AUDIO_PREFIX)/include/opus \
				-include src/system/core/glibc_compat.h

# Link flags
HOST_LDFLAGS = $(shell sdl2-config --libs) -lpthread -lm -ldl -lasound $(shell pkg-config --libs freetype2) \
					   $(shell pkg-config --libs opusfile wavpack)
TARGET_LDFLAGS = $(FREETYPE_PREFIX)/lib/libfreetype.a $(AUDIO_LIBS) -lpthread -lm -ldl -lasound

# Only the SDK is exported from the player. -rdynamic puts the API in the
# dynamic symbol table; the version script keeps every other internal symbol
# out of it. The version script is the same contract the app SDK publishes in
# abi/morpthis-api-3.txt.
HOST_LDFLAGS += -rdynamic -Wl,--version-script=$(MORPTHIS_APP_API_MAP)
TARGET_LDFLAGS += -rdynamic -Wl,--version-script=$(MORPTHIS_APP_API_MAP)

# FreeType for the target, built static: the rootfs has no libfreetype.so. The
# host uses the system one. The device's fonts are plain OTF/TTF, so zlib,
# bzip2, png, harfbuzz and brotli are all off.
FREETYPE_VER = 2.13.3
FREETYPE_TARBALL = freetype-$(FREETYPE_VER).tar.xz
FREETYPE_URL = https://download.savannah.gnu.org/releases/freetype/$(FREETYPE_TARBALL)
FREETYPE_URL_MIRROR = https://downloads.sourceforge.net/project/freetype/freetype2/$(FREETYPE_VER)/$(FREETYPE_TARBALL)
FREETYPE_SRC = $(CURDIR)/freetype-$(FREETYPE_VER)
FREETYPE_PREFIX = $(CURDIR)/freetype-target

# The audio libraries carried inside the binary, static like FreeType. The
# firmware's /usr/lib holds a libopus.so, but it is the raw codec with no Ogg
# demuxer, so linking against it is not an option.
#
#   libogg + libopus + opusfile -> .opus (src/system/decode/opusdec.c)
#   libwavpack                  -> .wv   (src/system/decode/wavpackdec.c)
#
# The configure options below were settled against these versions.
# ALAC is not here: its decoder is a single file under src/system/decode/alac/.
AUDIO_PREFIX = $(CURDIR)/audio-target

OGG_VER = 1.3.5
OGG_TARBALL = libogg-$(OGG_VER).tar.gz
OGG_URL = https://downloads.xiph.org/releases/ogg/$(OGG_TARBALL)
OGG_URL_MIRROR = https://ftp.osuosl.org/pub/xiph/releases/ogg/$(OGG_TARBALL)
OGG_SRC = $(CURDIR)/libogg-$(OGG_VER)
OGG_LIB = $(AUDIO_PREFIX)/lib/libogg.a

OPUS_VER = 1.4
OPUS_TARBALL = opus-$(OPUS_VER).tar.gz
OPUS_URL = https://downloads.xiph.org/releases/opus/$(OPUS_TARBALL)
OPUS_URL_MIRROR = https://ftp.osuosl.org/pub/xiph/releases/opus/$(OPUS_TARBALL)
OPUS_SRC = $(CURDIR)/opus-$(OPUS_VER)
OPUS_LIB = $(AUDIO_PREFIX)/lib/libopus.a

OPUSFILE_VER = 0.12
OPUSFILE_TARBALL = opusfile-$(OPUSFILE_VER).tar.gz
OPUSFILE_URL = https://downloads.xiph.org/releases/opus/$(OPUSFILE_TARBALL)
OPUSFILE_URL_MIRROR = https://ftp.osuosl.org/pub/xiph/releases/opus/$(OPUSFILE_TARBALL)
OPUSFILE_SRC = $(CURDIR)/opusfile-$(OPUSFILE_VER)
OPUSFILE_LIB = $(AUDIO_PREFIX)/lib/libopusfile.a

WAVPACK_VER = 5.6.0
WAVPACK_TARBALL = wavpack-$(WAVPACK_VER).tar.bz2
# The upstream release assets have gone from wavpack.com and the GitHub
# release; Debian's orig tarball is the same 5.6.0 source, unpacked into
# wavpack-5.6.0/ with its configure script. The official URL stays as the
# fallback for the day the site is back.
WAVPACK_URL = https://deb.debian.org/debian/pool/main/w/wavpack/wavpack_$(WAVPACK_VER).orig.tar.bz2
WAVPACK_URL_MIRROR = https://www.wavpack.com/$(WAVPACK_TARBALL)
WAVPACK_SRC = $(CURDIR)/wavpack-$(WAVPACK_VER)
WAVPACK_LIB = $(AUDIO_PREFIX)/lib/libwavpack.a

# The order matters: with static libraries the linker resolves left to right,
# and opusfile calls opus which calls ogg.
AUDIO_LIBS = $(OPUSFILE_LIB) $(OPUS_LIB) $(OGG_LIB) $(WAVPACK_LIB)


# Source files.
APP_SRCS := $(shell find src -name '*.c')
LVGL_SRCS = $(shell find $(LVGL_DIR)/src -type f -name '*.c')

HOST_LD = $(CC)
TARGET_LD = $(CROSS_CC)

# Object files
HOST_OBJS = $(APP_SRCS:src/%.c=build_host/%.o) \
			$(LVGL_SRCS:$(LVGL_DIR)/%.c=build_host/lvgl/%.o)
APP_TARGET_OBJS = $(APP_SRCS:src/%.c=build_target/%.o)
LVGL_TARGET_OBJS = $(LVGL_SRCS:$(LVGL_DIR)/%.c=build_target/lvgl/%.o)
TARGET_OBJS = $(APP_TARGET_OBJS)

# LVGL as one archive. 483 of the target translation units are LVGL, and every
# one of them is a function of pinned inputs: the LVGL tag, the flags, lv_conf.h,
# the compat header that is force-included into every unit, and FreeType (LVGL's
# font integration includes <ft2build.h>). Packing them into a single archive
# lets CI cache one file instead of 483 objects, and lets make skip the whole
# subtree on a hit.
#
# The file name carries a digest of those inputs, so a changed input is a
# different name rather than a stale archive that still looks current. The
# archive rule has no object prerequisites on purpose: if it depended on them,
# make would build all 483 before deciding the archive was current, which is
# exactly the work a cache hit is meant to avoid.
SHA256 ?= $(shell command -v sha256sum >/dev/null 2>&1 && echo sha256sum || echo 'shasum -a 256')
LVGL_COMMIT := $(shell git -C $(LVGL_DIR) rev-parse HEAD 2>/dev/null)
LVGL_KEY := $(shell { printf '%s\n' '$(LVGL_VER)' '$(LVGL_COMMIT)' '$(FREETYPE_VER)' '$(TARGET_CFLAGS)'; cat lv_conf.h src/system/core/glibc_compat.h 2>/dev/null; } | $(SHA256) | cut -c1-16)
TARGET_LVGL_LIB = build_target/liblvgl-$(LVGL_KEY).a
CROSS_AR ?= $(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-ar

.PHONY: all host target clean compile_commands.json sdk-check lvgl-objects

all: host compile_commands.json

host: $(HOST_BIN) compile_commands.json

# The app SDK's headers are a build input, not a runtime dependency. Checked
# once per build rather than when this file is parsed, so 'make clean' still
# works in a checkout that has not fetched the sibling repository yet.
sdk-check:
	@if [ ! -f "$(MORPTHIS_SDK_INCLUDE)/morpthis/app.h" ]; then \
		echo "morpthis-sdk headers not found at $(MORPTHIS_SDK_INCLUDE)" >&2; \
		echo "Clone morpthis-sdk beside this checkout or set MORPTHIS_SDK." >&2; \
		exit 1; \
	fi

$(HOST_OBJS) $(TARGET_OBJS): | sdk-check

$(HOST_BIN): $(HOST_OBJS)
	$(HOST_LD) -o $@ $(HOST_OBJS) $(HOST_LDFLAGS)
	@echo "Host build complete: Run './$(HOST_BIN)' to start the simulator."

# The key that opens streaming-keys.bin (src/system/core/streamkeys.h), kept
# outside git and compiled into streamkeys.c. The file now carries Last.fm's
# API credentials. The header is rewritten only when the key changes. Without
# the key file the build still works and the player reads only a plain
# streaming-keys.ini.
STREAMKEYS_KEY ?= streaming-keys.key
STREAMKEYS_KEY_H = build_gen/streamkeys_key.h
$(STREAMKEYS_KEY_H): FORCE
	@mkdir -p $(dir $@)
	@{ echo '// Generated by the Makefile from $(STREAMKEYS_KEY). Not in git.'; \
	  if [ -f "$(STREAMKEYS_KEY)" ]; then \
		hex=$$(tr -dc '0-9a-fA-F' < "$(STREAMKEYS_KEY)"); \
		[ $${#hex} -eq 64 ] || { echo "$(STREAMKEYS_KEY) is not 32 bytes of hex" >&2; exit 1; }; \
		echo '#define STREAMKEYS_KEY_LEN 32'; \
		echo "static const unsigned char streamkeys_key[STREAMKEYS_KEY_LEN] = {$$(echo $$hex | sed 's/../0x&,/g')};"; \
	  else \
		echo '#define STREAMKEYS_KEY_LEN 0'; \
	  fi; } > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; \
		if [ -f "$(STREAMKEYS_KEY)" ]; then echo "streamkeys: key from $(STREAMKEYS_KEY)"; \
		else echo "streamkeys: no $(STREAMKEYS_KEY), this build reads only a plain streaming-keys.ini"; fi; fi
build_host/system/core/streamkeys.o build_target/system/core/streamkeys.o: $(STREAMKEYS_KEY_H)

build_host/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

build_host/lvgl/%.o: $(LVGL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

target: $(TARGET_BIN) $(LAUNCH_BIN) compile_commands.json

$(TARGET_BIN): $(TARGET_OBJS) $(TARGET_LVGL_LIB)
	$(TARGET_LD) -o $@ $(TARGET_OBJS) $(TARGET_LVGL_LIB) $(TARGET_LDFLAGS)
	@$(MAKE) --no-print-directory check-abi
	@$(MAKE) --no-print-directory strip-target
	@echo "Target build complete: File ready at '$(TARGET_BIN)'"

# ---------------------------------------------------------------------------
# morpthis_launch
#
# The process morpthis_player.sh hands itself over to: it starts the player and
# reboots the device when the player exits (launcher/morpthis_launch.c). No libc
# and no loader, so it is built on its own: static, freestanding, non-PIC, and
# with the loop idioms GCC would turn into memset or strlen calls left as loops.
# The packer takes it from next to itself, like morpthis_player.
# ---------------------------------------------------------------------------

LAUNCH_CFLAGS = -Os -Wall -Wextra -march=mips32r2 -mno-abicalls -fno-pic -G0 -static -nostdlib \
				-ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
				-fno-asynchronous-unwind-tables -Wl,-e,__start

$(LAUNCH_BIN): launcher/morpthis_launch.c $(CROSS_CC)
	$(CROSS_CC) $(LAUNCH_CFLAGS) -o $@ $<
	@if [ -x "$(CROSS_STRIP)" ]; then $(CROSS_STRIP) $@; fi
	@echo "morpthis_launch: $$(wc -c < $@) bytes"

# ---------------------------------------------------------------------------
# Splitting the link output in two
#
# Runs after check-abi, which deletes both files when it fails: there is then
# nothing to copy, and no debug binary left claiming to match a build that was
# refused.
#
# The cross strip and not the host one. /usr/bin/strip is built for x86-64 and
# answers "file format not recognized" on a MIPS binary -- and it says so on
# stderr while exiting non-zero, which would take the whole build down.
# ---------------------------------------------------------------------------

CROSS_STRIP ?= $(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-strip

.PHONY: strip-target
strip-target:
	@if [ ! -f "$(TARGET_BIN)" ]; then \
		exit 0; \
	fi; \
	if [ ! -x "$(CROSS_STRIP)" ]; then \
		echo "strip-target: $(CROSS_STRIP) is not there, '$(TARGET_BIN)' left unstripped"; \
		exit 0; \
	fi; \
	cp -f $(TARGET_BIN) $(TARGET_DEBUG_BIN); \
	$(CROSS_STRIP) $(TARGET_BIN); \
	echo "strip-target: symbols in '$(TARGET_DEBUG_BIN)' ($$(du -h $(TARGET_DEBUG_BIN) | cut -f1)), stripped '$(TARGET_BIN)' ($$(du -h $(TARGET_BIN) | cut -f1))"

# ---------------------------------------------------------------------------
# The check the linker does not do
#
# The toolchain compiles against glibc 2.27, the device has 2.22. A binary
# asking for a newer versioned symbol links without a word and then refuses to
# start, and on this device that means a boot loop: morpthis_launch runs
# `sleep 1; reboot` as soon as the player exits.
#
# glibc_compat.h holds the known functions down; this catches the next ones.
# ---------------------------------------------------------------------------

CROSS_READELF ?= $(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-readelf

# The device's glibc, as major.minor.
DEVICE_GLIBC_MAJOR = 2
DEVICE_GLIBC_MINOR = 22

.PHONY: check-abi
check-abi:
	@if [ ! -x "$(CROSS_READELF)" ]; then \
		echo "check-abi: $(CROSS_READELF) is not there, check skipped"; \
		exit 0; \
	fi; \
	bad=$$($(CROSS_READELF) --dyn-syms -W $(TARGET_BIN) 2>/dev/null \
		| awk '{ for (i = 1; i <= NF; i++) if (match($$i, /@GLIBC_[0-9.]+$$/)) { \
			ver = substr($$i, RSTART + 7); n = split(ver, v, "."); \
			if (v[1] > $(DEVICE_GLIBC_MAJOR) || (v[1] == $(DEVICE_GLIBC_MAJOR) && v[2] > $(DEVICE_GLIBC_MINOR))) print "  " $$i; \
		} }' | sort -u); \
	if [ -n "$$bad" ]; then \
		echo ""; \
		echo "*** ERROR: the binary asks for symbols the device does not have."; \
		echo "*** The device has glibc $(DEVICE_GLIBC_MAJOR).$(DEVICE_GLIBC_MINOR); these want more:"; \
		echo "$$bad"; \
		echo ""; \
		echo "*** As it stands the binary DOES NOT START, and the device boot loops."; \
		echo "*** Add a .symver in src/system/core/glibc_compat.h, which explains how."; \
		echo ""; \
		rm -f $(TARGET_BIN) $(TARGET_DEBUG_BIN); \
		exit 1; \
	fi; \
	echo "check-abi: no symbol beyond glibc $(DEVICE_GLIBC_MAJOR).$(DEVICE_GLIBC_MINOR)."

# The flags every target object was compiled with. Rewritten only when they
# differ, so a change of flags rebuilds everything and nothing else does.
TARGET_FLAGS_STAMP = build_target/.flags
$(TARGET_FLAGS_STAMP): FORCE
	@mkdir -p $(dir $@)
	@echo '$(TARGET_CFLAGS)' | cmp -s - $@ || \
		echo '$(TARGET_CFLAGS)' > $@
FORCE:

build_target/%.o: src/%.c $(TARGET_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC_LAUNCH) $(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

build_target/lvgl/%.o: $(LVGL_DIR)/%.c $(TARGET_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC_LAUNCH) $(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

# The sub-make exists so the archive can be considered current without the
# objects being reachable from its prerequisites: on a cache hit the restored
# archive is newer than the compiler, the recipe does not run, and none of the
# 483 compiles is even asked for.
lvgl-objects: $(LVGL_TARGET_OBJS)

# The libraries are prerequisites, not object prerequisites: LVGL's font code
# includes <ft2build.h>, so a rebuilt FreeType has to rebuild the archive. In
# CI both come from caches, where the archive was written after the libraries
# and therefore stays the newer of the two.
$(TARGET_LVGL_LIB): $(CROSS_CC) $(FREETYPE_PREFIX)/lib/libfreetype.a $(AUDIO_LIBS)
	@mkdir -p $(dir $@)
	@$(MAKE) --no-print-directory lvgl-objects
	@rm -f $@.tmp
	$(CROSS_AR) rcs $@.tmp $(LVGL_TARGET_OBJS)
	@mv -f $@.tmp $@
	@echo "lvgl: $(notdir $@) ($$(du -h $@ | cut -f1))"

# For the Zed/clangd LSP: autofill and hover popups.
compile_commands.json:
	@python3 generate_compile_commands.py

clean:
	rm -rf build_host build_target build_gen $(HOST_BIN) $(TARGET_BIN) $(TARGET_DEBUG_BIN) $(LAUNCH_BIN) compile_commands.json compile_flags.txt

# The bundled libraries and their extracted sources. The downloaded tarballs stay.
.PHONY: libs-clean
libs-clean:
	rm -rf $(FREETYPE_PREFIX) $(AUDIO_PREFIX) $(FREETYPE_SRC) $(OGG_SRC) $(OPUS_SRC) $(OPUSFILE_SRC) $(WAVPACK_SRC)

# Make sure the cross compiler is built before trying to make any of the target
# objects with it.
$(TARGET_OBJS) $(LVGL_TARGET_OBJS): $(CROSS_CC) $(FREETYPE_PREFIX)/lib/libfreetype.a $(AUDIO_LIBS)
$(TARGET_BIN): $(FREETYPE_PREFIX)/lib/libfreetype.a $(AUDIO_LIBS)

$(CROSS_CC):
	@echo "Building Rockbox toolchain..."
	RBDEV_MORPTHIS_MINIMAL=1 bash ./rockboxdev/rockboxdev.sh

# The flags FreeType and the audio libraries are built with. -march and -mplt as
# in TARGET_CFLAGS: they are static, so they end up in the same executable. They
# are built once: `make libs-clean` removes them, with their extracted sources,
# so the next `make target` builds them again.
LIB_CFLAGS = -O2 -march=mips32r2 -mplt

# Cross-build FreeType, once. configure needs the toolchain on PATH for
# ranlib/ar to be found under their host-triplet names.
$(FREETYPE_PREFIX)/lib/libfreetype.a: $(CROSS_CC)
	@echo "Building static FreeType $(FREETYPE_VER) for the target..."
	@if [ ! -f $(FREETYPE_TARBALL) ]; then \
		wget -O $(FREETYPE_TARBALL) $(FREETYPE_URL) || \
		wget -O $(FREETYPE_TARBALL) $(FREETYPE_URL_MIRROR); \
	fi
	rm -rf $(FREETYPE_SRC) && tar xf $(FREETYPE_TARBALL)
	cd $(FREETYPE_SRC) && PATH="$(ROCKBOX_TOOLCHAIN_DIR)/bin:$$PATH" ./configure \
		--host=mipsel-rockbox-linux-gnu \
		--prefix=$(FREETYPE_PREFIX) \
		--disable-shared --enable-static \
		--with-zlib=no --with-bzip2=no --with-png=no \
		--with-harfbuzz=no --with-brotli=no \
		CC=$(CROSS_CC) CFLAGS="$(LIB_CFLAGS)" \
		AR=$(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-ar \
		RANLIB=$(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-ranlib
	PATH="$(ROCKBOX_TOOLCHAIN_DIR)/bin:$$PATH" $(MAKE) -C $(FREETYPE_SRC)
	PATH="$(ROCKBOX_TOOLCHAIN_DIR)/bin:$$PATH" $(MAKE) -C $(FREETYPE_SRC) install

# ---------------------------------------------------------------------------
# Downloaded, configured with the toolchain on PATH (configure looks for ar and
# ranlib under the triplet name) and installed into AUDIO_PREFIX. The .a is the
# make target, so each is built once.
# ---------------------------------------------------------------------------

CROSS_PATH = PATH="$(ROCKBOX_TOOLCHAIN_DIR)/bin:$$PATH"
CROSS_TOOLS = CC=$(CROSS_CC) CFLAGS="$(LIB_CFLAGS)" \
			  AR=$(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-ar \
			  RANLIB=$(ROCKBOX_TOOLCHAIN_DIR)/bin/mipsel-rockbox-linux-gnu-ranlib
CROSS_COMMON = --host=mipsel-rockbox-linux-gnu --prefix=$(AUDIO_PREFIX) --disable-shared --enable-static

$(OGG_LIB): $(CROSS_CC)
	@echo "Building static libogg $(OGG_VER) for the target..."
	@if [ ! -f $(OGG_TARBALL) ]; then \
		wget -O $(OGG_TARBALL) $(OGG_URL) || wget -O $(OGG_TARBALL) $(OGG_URL_MIRROR); \
	fi
	rm -rf $(OGG_SRC) && tar xf $(OGG_TARBALL)
	cd $(OGG_SRC) && $(CROSS_PATH) ./configure $(CROSS_COMMON) $(CROSS_TOOLS)
	$(CROSS_PATH) $(MAKE) -C $(OGG_SRC)
	$(CROSS_PATH) $(MAKE) -C $(OGG_SRC) install

# --enable-fixed-point: integer decoder, bit-exact across platforms. The float
# API stays compiled in -- removing it would take --disable-float-api.
$(OPUS_LIB): $(CROSS_CC)
	@echo "Building static libopus $(OPUS_VER) for the target..."
	@if [ ! -f $(OPUS_TARBALL) ]; then \
		wget -O $(OPUS_TARBALL) $(OPUS_URL) || wget -O $(OPUS_TARBALL) $(OPUS_URL_MIRROR); \
	fi
	rm -rf $(OPUS_SRC) && tar xf $(OPUS_TARBALL)
	cd $(OPUS_SRC) && $(CROSS_PATH) ./configure $(CROSS_COMMON) \
		--enable-fixed-point --disable-doc --disable-extra-programs \
		$(CROSS_TOOLS)
	$(CROSS_PATH) $(MAKE) -C $(OPUS_SRC)
	$(CROSS_PATH) $(MAKE) -C $(OPUS_SRC) install

# DEPS_CFLAGS/DEPS_LIBS by hand: opusfile's configure finds ogg and opus with
# PKG_CHECK_MODULES, and no pkg-config here knows the cross sysroot. Passing
# them skips the search. --disable-http drops the stream support that would
# pull in OpenSSL.
$(OPUSFILE_LIB): $(CROSS_CC) $(OGG_LIB) $(OPUS_LIB)
	@echo "Building static opusfile $(OPUSFILE_VER) for the target..."
	@if [ ! -f $(OPUSFILE_TARBALL) ]; then \
		wget -O $(OPUSFILE_TARBALL) $(OPUSFILE_URL) || wget -O $(OPUSFILE_TARBALL) $(OPUSFILE_URL_MIRROR); \
	fi
	rm -rf $(OPUSFILE_SRC) && tar xf $(OPUSFILE_TARBALL)
	cd $(OPUSFILE_SRC) && $(CROSS_PATH) ./configure $(CROSS_COMMON) \
		--disable-http --disable-examples --disable-doc \
		DEPS_CFLAGS="-I$(AUDIO_PREFIX)/include -I$(AUDIO_PREFIX)/include/opus" \
		DEPS_LIBS="-L$(AUDIO_PREFIX)/lib -lopus -logg" \
		$(CROSS_TOOLS)
	$(CROSS_PATH) $(MAKE) -C $(OPUSFILE_SRC)
	$(CROSS_PATH) $(MAKE) -C $(OPUSFILE_SRC) install

# --enable-legacy: also reads the .wv written by WavPack 4.0 and earlier, which
# costs a few kilobytes. --enable-dsd keeps DSD inside WavPack, which the
# wrapper opens with OPEN_DSD_AS_PCM. --disable-asm because the assembly wavpack
# ships is for x86 and ARM.
$(WAVPACK_LIB): $(CROSS_CC)
	@echo "Building static libwavpack $(WAVPACK_VER) for the target..."
	@if [ ! -f $(WAVPACK_TARBALL) ]; then \
		wget -O $(WAVPACK_TARBALL) $(WAVPACK_URL) || wget -O $(WAVPACK_TARBALL) $(WAVPACK_URL_MIRROR); \
	fi
	rm -rf $(WAVPACK_SRC) && tar xf $(WAVPACK_TARBALL)
	cd $(WAVPACK_SRC) && $(CROSS_PATH) ./configure $(CROSS_COMMON) \
		--disable-apps --disable-man --disable-asm \
		--enable-dsd --enable-legacy --without-libiconv-prefix \
		$(CROSS_TOOLS)
	$(CROSS_PATH) $(MAKE) -C $(WAVPACK_SRC)
	$(CROSS_PATH) $(MAKE) -C $(WAVPACK_SRC) install

# Header dependencies recorded by -MMD (see CFLAGS). The dashes keep make quiet
# on the first build, when no .d files exist yet.
-include $(patsubst %.o,%.d,$(HOST_OBJS))
-include $(patsubst %.o,%.d,$(TARGET_OBJS))
-include $(patsubst %.o,%.d,$(LVGL_TARGET_OBJS))
