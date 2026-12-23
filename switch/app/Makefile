# switch/app/Makefile — curated cross-build of QEMU for the Nintendo
# Switch (libnx), producing qemu-switch.nro
#
# Prerequisites (see switch/README.md):
#   - switch/compat built (make -C switch/compat)
#   - glib installed:        switch/tools/build-glib.sh   (NXDEPS)
#   - zlib installed:        switch/tools/build-zlib.sh   (NXDEPS)
#   - pixman installed:      switch/tools/build-pixman.sh (NXDEPS)
#   - the host build tree's generated headers (build/qapi, build/trace,
#     build/*.h, decode-*.c.inc): run ./configure + ninja once in
#     OpenNoah-qemu (the normal host build) — they are target-independent
#     and reused here.
#
# Usage:
#   make            # build qemu-switch.nro
#   make V=1        # verbose
#   NXDEPS=/path    # override the dependency sysroot

DEVKITPRO ?= /opt/devkitpro
QEMU_ROOT := ../..
SWITCH_DIR := ..
NXDEPS ?= /tmp/opencode/nxdeps
HOST_BUILD ?= $(QEMU_ROOT)/build

CC := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
AR := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-ar
OBJCOPY := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-objcopy
ELF2NRO := $(DEVKITPRO)/tools/bin/elf2nro
NACP := $(DEVKITPRO)/tools/bin/nacptool

ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

# Real TLS: __thread variables are per-thread again (the vCPU thread
# runs the guest concurrently with the main loop).  The build uses
# -mtp=soft, so TLS accesses go through libnx's __aarch64_read_tp,
# which returns the pointer at [tpidrro_el0 + 504]; every thread
# points that slot at its own zeroed block via
# nx_tls_init_current_thread() (main() + the qemu_thread_start
# wrapper; see switch/os/os-switch.c).
# -DCONFIG_SOFTMMU -DCOMPILING_SYSTEM_VS_USER: mirror the host build's
# libsystem c_args — they keep exec/poison.h from poisoning
# CONFIG_USER_ONLY/CONFIG_SOFTMMU in target-independent code.
# -I tcg/aarch64: the HOST TCG backend (the code generator emits
# aarch64 on the Switch); include/tcg/tcg.h picks up tcg-target.h
# from there, exactly like the host build does with tcg/x86_64.
CFLAGS := -O2 -g $(ARCH) -std=gnu11 -D__SWITCH__ \
	  -DCONFIG_SOFTMMU -DCOMPILING_SYSTEM_VS_USER \
	  -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE \
	  -DSSIZE_MAX=0x7fffffffffffffff \
	  -fno-strict-aliasing -fwrapv -fno-common \
	  -I$(DEVKITPRO)/libnx/include \
	  -I$(SWITCH_DIR)/config \
	  -I$(QEMU_ROOT) -I$(QEMU_ROOT)/include \
	  -I$(QEMU_ROOT)/target/mips \
	  -I$(QEMU_ROOT)/tcg/aarch64 \
	  -I$(QEMU_ROOT)/host/include/aarch64 \
	  -I$(HOST_BUILD) -I$(HOST_BUILD)/libqemu-mipsel-softmmu.a.p \
	  -I$(HOST_BUILD)/qapi \
	  -I$(NXDEPS)/include/glib-2.0 \
	  -I$(NXDEPS)/lib/glib-2.0/include \
	  -I$(NXDEPS)/include \
	  -I$(NXDEPS)/include/pixman-1 \
	  -I$(SWITCH_DIR)/compat/include \
	  -Wno-unused-parameter -Wno-missing-field-initializers \
	  -Wno-sign-compare -Wno-pointer-sign

PER_TARGET_CFLAGS := -DCOMPILING_PER_TARGET \
		     -DCONFIG_TARGET='"mipsel-softmmu-config-target.h"' \
		     -DCONFIG_DEVICES='"mipsel-softmmu-config-devices.h"'

LDFLAGS := $(ARCH) -specs=$(DEVKITPRO)/libnx/switch.specs \
	   -L$(DEVKITPRO)/libnx/lib \
	   -L$(SWITCH_DIR)/compat \
	   -L$(NXDEPS)/lib

# Link order matters: compat shims first (they must win over libc's
# empty stubs), then the static libs QEMU/glib pull in, then libnx.
LIBS := -lnxcompat \
	$(NXDEPS)/lib/libglib-2.0.a \
	$(NXDEPS)/lib/libintl.a \
	$(NXDEPS)/lib/libpcre2-8.a \
	$(NXDEPS)/lib/libpixman-1.a \
	$(NXDEPS)/lib/libz.a \
	-lnx \
	-lm

include sources.mk

APP_TITLE ?= OpenNoah NP1501
APP_AUTHOR ?= OpenNoah
APP_VERSION ?= 0.1.0

OBJDIR := build-obj

# Objects mirror their source paths under $(OBJDIR):
#   hw/core/qdev.c        -> build-obj/hw/core/qdev.o
#   build/qapi/qapi-*.c   -> build-obj/gen/qapi/qapi-*.o   (generated)
#   build/trace/*.c       -> build-obj/gen/trace/*.o       (generated)
#   nx/nx-main.c          -> build-obj/app/nx-main.o       (app)
GEN_OBJS := $(patsubst $(HOST_BUILD)/qapi/%.c,$(OBJDIR)/gen/qapi/%.o,$(wildcard $(HOST_BUILD)/qapi/*.c))
GEN_TRACE_OBJS := $(patsubst $(HOST_BUILD)/trace/%.c,$(OBJDIR)/gen/trace/%.o,$(wildcard $(HOST_BUILD)/trace/*.c))
# block/block-gen.c: generated coroutine wrappers (scripts/block-
# coroutine-wrapper.py), built by the host build into build/block/.
GEN_BLOCK_OBJS := $(OBJDIR)/gen/block-gen.o
APP_OBJS := $(addprefix $(OBJDIR)/app/,$(notdir $(NX_APP_SRCS:.c=.o)))
OS_SWITCH_OBJ := $(OBJDIR)/os/os-switch.o
# Link stubs for subsystems the curated list drops (switch/os/link-stubs.c)
LINK_STUBS_OBJ := $(OBJDIR)/os/link-stubs.o

# QEMU core objects: everything in QEMU_ALL_SRCS except the per-target
# ones; per-target objects get COMPILING_PER_TARGET + CONFIG_TARGET.
core_srcs := $(filter-out $(PER_TARGET_SRCS),$(QEMU_ALL_SRCS))
core_objs := $(foreach s,$(core_srcs),$(OBJDIR)/$(s:.c=.o))
per_target_objs := $(foreach s,$(PER_TARGET_SRCS),$(OBJDIR)/$(s:.c=.o))

all: qemu-switch.nro

# --- QEMU core objects (non per-target) --------------------------------
$(core_objs): $(OBJDIR)/%.o: $(QEMU_ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# --- per-target objects (target config via CONFIG_TARGET) --------------
$(per_target_objs): $(OBJDIR)/%.o: $(QEMU_ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(PER_TARGET_CFLAGS) -c $< -o $@

# --- generated QAPI runtime (from the host build tree) -----------------
# All of build/qapi/*.c: the QAPI type/visit/marshaling runtime and
# the per-schema command/event files (the host build links them all).
$(GEN_OBJS): $(OBJDIR)/gen/qapi/%.o: $(HOST_BUILD)/qapi/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(HOST_BUILD)/qapi -c $< -o $@

# --- generated block coroutine wrappers (from the host build tree) ----
$(GEN_BLOCK_OBJS): $(HOST_BUILD)/block/block-gen.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# --- generated trace event definitions (from the host build tree) -----
# Each build/trace/*.c defines the _TRACE_*_DSTATE variables and
# TraceEvent objects that the inline trace functions in the generated
# trace-*.h headers reference (trace/control.c registers the groups).
$(GEN_TRACE_OBJS): $(OBJDIR)/gen/trace/%.o: $(HOST_BUILD)/trace/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# --- NX app objects ----------------------------------------------------
$(APP_OBJS): $(OBJDIR)/app/%.o: nx/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(SWITCH_DIR)/app -I$(QEMU_ROOT)/ui \
	      -I$(DEVKITPRO)/libnx/include -c $< -o $@

# --- Switch osdep implementation ---------------------------------------
$(OS_SWITCH_OBJ): $(SWITCH_DIR)/os/os-switch.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# --- link stubs for dropped subsystems ---------------------------------
$(LINK_STUBS_OBJ): $(SWITCH_DIR)/os/link-stubs.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# --- Switch audio backend (switch/audio/) -------------------------------
# nx-audio-qemu.c: the "audio-none" AudioMixengBackend (QEMU headers
# only; needs -I../../audio for audio_int.h/mixeng.h).
# nx-audio-nx.c:   the libnx audren wrapper (<switch.h> only).
AUDIO_NX_OBJS := $(OBJDIR)/switch-audio/nx-audio-qemu.o \
	$(OBJDIR)/switch-audio/nx-audio-nx.o

$(OBJDIR)/switch-audio/nx-audio-qemu.o: $(SWITCH_DIR)/audio/nx-audio-qemu.c \
		$(SWITCH_DIR)/audio/nx-audio-bridge.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I../../audio -c $< -o $@

$(OBJDIR)/switch-audio/nx-audio-nx.o: $(SWITCH_DIR)/audio/nx-audio-nx.c \
		$(SWITCH_DIR)/audio/nx-audio-bridge.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# --- link + package ----------------------------------------------------
qemu-switch.elf: $(core_objs) $(per_target_objs) $(GEN_OBJS) $(GEN_TRACE_OBJS) $(GEN_BLOCK_OBJS) $(APP_OBJS) $(OS_SWITCH_OBJ) $(LINK_STUBS_OBJ) $(AUDIO_NX_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

qemu-switch.nacp:
	$(NACP) --create "$(APP_TITLE)" "$(APP_AUTHOR)" "$(APP_VERSION)" $@

qemu-switch.nro: qemu-switch.elf qemu-switch.nacp
	$(ELF2NRO) qemu-switch.elf qemu-switch.nro \
		--icon=$(DEVKITPRO)/libnx/default_icon.jpg \
		--nacp=qemu-switch.nacp
	@echo "built qemu-switch.elf -> $@"

clean:
	rm -rf $(OBJDIR) qemu-switch.elf qemu-switch.nro qemu-switch.nacp

.PHONY: all clean