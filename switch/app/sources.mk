# sources.mk — curated QEMU source list for the Switch (libnx) target
#
# Strategy: start from the host build's COMPLETE link list
# (srcs-full.txt — every .c the host's qemu-system-mipsel links, with
# the generated build/qapi/*.c runtime removed because the Makefile
# compiles those straight from build/qapi/ via GEN_OBJS), and exclude
# only what cannot be built for this target:
#
#   - the host display/audio backends (the NX-native ones in nx/ are
#     the only ones here)
#   - Linux-only files (epoll/inotify/memfd/userfaultfd/tap-linux/...)
#   - vfio (Linux-only), qtest, system/main.c (the app has its own
#     main in nx/nx-libnx.c), system/os-posix.c (os-switch.c replaces
#     it — newlib lacks the socket headers it includes)
#
# Per-target compilation (COMPILING_PER_TARGET + CONFIG_TARGET):
# srcs-per-target.txt — the host build's 63 per-target files, minus
# the excluded ones.
#
# Regenerating the lists (from OpenNoah-qemu/):
#   srcs-full.txt      — parse build/build.ninja: every .c/.cpp linked
#                        into qemu-system-mipsel (direct objects +
#                        libqemuutil.a members), minus build/qapi/*.c
#   srcs-per-target.txt — the same parse, keeping only the compile
#                        edges whose ARGS contain COMPILING_PER_TARGET
# See switch/README.md.

SWITCH_APP_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))

ALL_SRCS := $(shell cat $(SWITCH_APP_DIR)/srcs-full.txt)
PER_TARGET_ALL := $(shell cat $(SWITCH_APP_DIR)/srcs-per-target.txt)

# audio/noaudio.c is excluded from the big list below: the Switch build
# replaces it with switch/audio/nx-audio-qemu.c, which registers as
# "audio-none" (the audren-backed backend). See switch/README.md.
EXCLUDE_SRCS := \
	system/main.c \
	os-posix.c \
	system/qtest.c \
	system/async-teardown.c \
	system/exit-with-parent.c \
	scsi/pr-manager.c \
	scsi/pr-manager-helper.c \
	stubs/is-daemonized.c \
	ui/qt-display.c \
	ui/qt-guest-frame.cpp \
	ui/qt-gui.cpp \
	ui/qt-keymap-shim.c \
	ui/qt-keypad.cpp \
	ui/vnc.c \
	ui/vnc-auth-vencrypt.c \
	ui/vnc-clipboard.c \
	ui/vnc-enc-hextile.c \
	ui/vnc-enc-tight.c \
	ui/vnc-enc-zlib.c \
	ui/vnc-enc-zrle.c \
	ui/vnc-jobs.c \
	ui/vnc-palette.c \
	ui/vnc-ws.c \
	ui/spice-app.c \
	ui/spice-core.c \
	ui/spice-display.c \
	ui/spice-input.c \
	ui/spice-module.c \
	ui/dbus.c \
	ui/dbus-chardev.c \
	ui/dbus-clipboard.c \
	ui/dbus-console.c \
	ui/dbus-display1.c \
	ui/dbus-error.c \
	ui/dbus-listener.c \
	ui/dbus-module.c \
	ui/dmabuf.c \
	ui/udmabuf.c \
	ui/input-linux.c \
	ui/vdagent.c \
	audio/dbusaudio.c \
	audio/ossaudio.c \
	audio/paaudio.c \
	audio/pwaudio.c \
	audio/spiceaudio.c \
	audio/noaudio.c \
	chardev/spice.c \
	accel/qtest/qtest.c \
	migration/vfio.c \
	net/tap-linux.c \
	util/fdmon-epoll.c \
	util/filemonitor-inotify.c \
	util/memfd.c \
	util/userfaultfd.c \
	util/getauxval.c \
	backends/hostmem-memfd.c \
	backends/dbus-vmstate.c \
	semihosting/stubs-all.c \
	semihosting/user.c \
	accel/tcg/plugin-gen.c \
	plugins/api-system.c \
	plugins/api.c \
	plugins/core.c \
	plugins/loader.c \
	plugins/system.c \
	net/slirp.c \
	net/passt.c \
	net/vhost-user.c \
	net/vhost-vdpa.c \
	backends/vhost-user.c \
	backends/cryptodev-vhost-user.c \
	backends/cryptodev-vhost.c \
	block/export/vhost-user-blk-server.c \
	block/nvme.c \
	hw/block/vhost-user-blk.c \
	hw/display/vhost-user-gpu-pci.c \
	hw/display/vhost-user-gpu.c \
	hw/net/vhost_net.c \
	hw/s390x/s390-pci-vfio-stubs.c \
	hw/scsi/vhost-scsi-common.c \
	hw/scsi/vhost-scsi-pci.c \
	util/vfio-helpers.c \
	tcg/perf.c \
	backends/tpm/tpm_backend.c \
	backends/tpm/tpm_emulator.c \
	backends/tpm/tpm_passthrough.c \
	backends/tpm/tpm_util.c \
	chardev/char-pty.c \
	util/dbus.c \
	util/vhost-user-server.c \
	ui/dbus-display1.c \
	block/block-gen.c \
	hw/scsi/vhost-scsi.c \
	hw/scsi/vhost-user-scsi.c \
	hw/usb/u2f-passthru.c \
	hw/display/virtio-gpu-udmabuf.c \
	hw/acpi/tpm.c \
	crypto/secret_keyring.c \
	hw/misc/ivshmem-flat.c \
	system/tpm.c \
	system/tpm-hmp-cmds.c

# The generated trace event definitions (trace/trace-*.c in the link
# list) live in build/trace/ and are compiled by the GEN_TRACE_OBJS
# rule; exclude them from the core list. trace/trace-hmp-cmds.c is
# hand-written (trace/ source) and stays.
EXCLUDE_SRCS += $(filter-out trace/trace-hmp-cmds.c,$(filter trace/trace-%.c,$(ALL_SRCS)))

# Excluded wholesale: hw/vfio (Linux-only), hw/vfio-user, hw/9pfs,
# fsdev, hw/net (network devices — the NP1501 has none), hw/virtio/
# vhost* + vdpa* (vhost/vDPA need linux/vhost.h + gmodule +
# libvhost-user). The stub files inside those trees that the rest of
# the build links against (vhost-stub.c, iommufd-stubs.c) are pulled
# back out below.
EXCLUDE_SRCS += $(patsubst %/,%,$(filter hw/vfio/% hw/vfio-user/% hw/9pfs/% fsdev/% hw/net/%,$(ALL_SRCS)))
EXCLUDE_SRCS += $(patsubst %/,%,$(filter hw/virtio/vhost% hw/virtio/vdpa%,$(ALL_SRCS)))

# net/: kept (libnx provides the real BSD socket stack), minus the
# Linux-only / external-dependency files. block/export/: kept minus
# the vhost-user/vduse exports.
EXCLUDE_SRCS += net/tap.c net/tap-linux.c net/l2tpv3.c \
	net/slirp.c net/passt.c net/vhost-user.c net/vhost-vdpa.c
EXCLUDE_SRCS += $(patsubst %/,%,$(filter net/can/%,$(ALL_SRCS)))
EXCLUDE_SRCS += block/export/vduse-blk.c block/export/vhost-user-blk-server.c

# Stub files the build links against, pulled back out of the wholesale
# exclusions above:
#   hw/virtio/vhost-stub.c  — vhost_user_* stubs (vhost.c is excluded)
#   hw/vfio/iommufd-stubs.c — vmstate_cpr_vfio_devices
EXCLUDE_SRCS := $(filter-out hw/virtio/vhost-stub.c hw/vfio/iommufd-stubs.c,$(EXCLUDE_SRCS))

# Top-level stubs/*.c are meson's conditional-substitution mechanism:
# they are only compiled+linked when the real implementation is absent.
# The host's qemu-system-mipsel link line contains NONE of them (the
# real impls are always linked), so compiling both the stub and the
# real impl gives multiple-definition errors. Exclude them wholesale;
# the few symbols only the stubs provided that are still referenced
# (generated QAPI/HMP tables of other architectures) live in
# switch/os/link-stubs.c.
EXCLUDE_SRCS += $(filter stubs/%,$(ALL_SRCS))

# Subdirectory stubs with the same conditional-substitution mechanism.
# Unlike the top-level stubs/, the host DOES link some subdirectory
# stubs (hw/vfio/iommufd-stubs.c, hw/xen/xen_stubs.c, system/
# device_tree-stub.c, ...) — those stay compiled. The eight below are
# the ones the host's mipsel link line does NOT link because their
# real implementations are always compiled here; keeping both sides
# gives multiple-definition errors.
EXCLUDE_SRCS += accel/stubs/tcg-stub.c \
	hw/acpi/aml-build-stub.c \
	hw/acpi/acpi-stub.c \
	hw/display/acpi-vga-stub.c \
	hw/pci/pci-stub.c \
	hw/usb/bus-stub.c \
	hw/virtio/virtio-stub.c \
	semihosting/stubs-system.c

QEMU_CORE_SRCS := $(filter-out $(EXCLUDE_SRCS),$(ALL_SRCS))

# Extra QEMU sources not in the host's link list (the host builds the
# real subsystem instead):
#   scsi/pr-manager-stub.c — pr_manager_lookup + qmp_query_pr_managers
#                            (the host builds scsi/pr-manager.c)
EXTRA_SRCS := scsi/pr-manager-stub.c

# Per-target subset of the core list (the host's per-target files that
# survived the exclusions; system/main.c and the vfio ones are gone).
PER_TARGET_SRCS := $(filter $(PER_TARGET_ALL),$(QEMU_CORE_SRCS))

# Everything compiled for the Switch target, in Makefile order.
QEMU_ALL_SRCS := $(QEMU_CORE_SRCS) $(EXTRA_SRCS)

# NX app sources (switch/app/nx/) — two translation units bridged by
# nx-bridge.h (QEMU headers and <switch.h> collide on type names; see
# the file header comments).
NX_APP_SRCS := \
	qemu-side.c \
	nx-libnx.c