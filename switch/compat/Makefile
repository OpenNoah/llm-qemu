# compat/Makefile — libnxcompat.a: the POSIX shims QEMU/glib need on
# the Switch target (poll, mmap family, sysconf, ucontext).
#
# Build:  make -C switch/compat
#
# The archive is linked into every Switch-target binary (glib, the
# curated QEMU build, the app), so it must come first on the link line
# for the shims to win over any empty libc stubs.

DEVKITPRO ?= /opt/devkitpro
CC        := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
AR        := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-ar

ARCH      := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
# libnx's include/ first: its sys/socket.h, poll.h, netdb.h, arpa/,
# netinet/, sys/ioctl.h are the real BSD-socket stack; this directory
# supplies only what libnx/newlib lack (ucontext, mman, uio, termios,
# sysmacros, un, utsname, nx-compat).
CFLAGS    := -O2 -g $(ARCH) -D__SWITCH__ -Wall -Wextra -Wno-unused-parameter \
             -I$(DEVKITPRO)/libnx/include -Iinclude
ASFLAGS   := -g $(ARCH)

SRC_C := src/compat.c
SRC_S := src/ucontext.S
OBJ   := $(SRC_C:.c=.o) $(SRC_S:.S=.o)

all: libnxcompat.a

libnxcompat.a: $(OBJ)
	$(AR) rcs $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.S
	$(CC) $(ASFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) libnxcompat.a

.PHONY: all clean