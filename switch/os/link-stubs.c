/*
 * link-stubs.c — link-time stubs for subsystems the Switch build does
 * not compile
 *
 * The curated source list (sources.mk) drops whole subsystems the
 * NP1501 app does not use (vhost-crypto, rocker, virtio-gpu udmabuf,
 * dmabuf display, file monitors, memfd RAM, SPICE/VNC bits, qtest,
 * tap/bridge netdevs, migration-vfio, TPM HMP...). A few retained
 * files still reference symbols from those subsystems, so this file
 * provides the minimal definitions to link. None of them is reachable
 * at runtime in this app (the guards that would call them are behind
 * the dropped subsystems or options the app never passes); the ones
 * that could be reached fail cleanly (NULL / false / -1).
 *
 * Signatures mirror the declarations in the retained headers.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"

#include "qapi/error.h"

/* virtio-crypto's vhost offload paths (backends/cryptodev-vhost.c is
 * not built) */
#include "system/cryptodev-vhost.h"

/* vhost-net (net/vhost_net.c is not built) */
#include "net/vhost_net.h"

/* netdev init table (net/tap.c is not built) */
#include "net/net.h"

/* file monitors (util/filemonitor-inotify.c is not built) */
#include "qemu/filemonitor.h"

/* memfd RAM (util/memfd.c is not built) */
#include "qemu/memfd.h"

/* SPICE (ui/spice-*.c is not built) */
#include "ui/qemu-spice-module.h"

/* VNC bits (ui/vnc*.c is not built) */
#include "ui/console.h"

/* virtio-net / virtio-gpu device paths */
#include "hw/virtio/virtio-net.h"
#include "hw/virtio/virtio-gpu.h"

/* rocker query commands (hw/net/rocker is not built) */
#include "qapi/qapi-types-rocker.h"

/* migration info type (migration/vfio.c is not built) */
#include "qapi/qapi-types-migration.h"

/* QEMU's own top-level stubs/*.c are meson's conditional-substitution
 * mechanism: the host qemu-system-mipsel link line contains NONE of
 * them. The curated list excludes them wholesale, so the handful of
 * symbols only the stubs provided (referenced by the generated QAPI
 * command tables and HMP command tables of other architectures) are
 * reproduced here, copied verbatim from the QEMU stub files. */

/* dump (stubs/dump.c) */
#include "system/dump-arch.h"

/* fw_cfg arch keys (stubs/fw_cfg.c) */
#include "hw/nvram/fw_cfg.h"

/* QAPI commands of other architectures (the generated qapi-commands-*
 * tables are linked for every target) */
#include "qapi/qapi-commands-machine.h"
#include "qapi/qapi-commands-machine-s390x.h"
#include "qapi/qapi-commands-misc-arm.h"
#include "qapi/qapi-commands-misc-i386.h"

/* qtest (stubs/qtest.c) */
#include "system/qtest.h"

/* HMP target definitions (stubs/target-monitor-defs.c) */
#include "monitor/hmp-target.h"

/* xen (stubs/xen-hw-stub.c) */
#include "hw/xen/xen.h"

/* ------------------------------------------------------------------ */
/* cryptodev vhost (virtio-crypto)                                      */

CryptoDevBackendVhost *
cryptodev_get_vhost(CryptoDevBackendClient *cc, CryptoDevBackend *b,
                    uint16_t queue)
{
    (void)cc; (void)b; (void)queue;
    return NULL;
}

int cryptodev_vhost_start(VirtIODevice *dev, int total_queues)
{
    (void)dev; (void)total_queues;
    return -1;
}

void cryptodev_vhost_stop(VirtIODevice *dev, int total_queues)
{
    (void)dev; (void)total_queues;
}

void cryptodev_vhost_virtqueue_mask(VirtIODevice *dev, int queue,
                                    int idx, bool mask)
{
    (void)dev; (void)queue; (void)idx; (void)mask;
}

bool cryptodev_vhost_virtqueue_pending(VirtIODevice *dev,
                                       int queue, int idx)
{
    (void)dev; (void)queue; (void)idx;
    return false;
}

/* ------------------------------------------------------------------ */
/* vhost-net                                                             */

VHostNetState *get_vhost_net(NetClientState *nc)
{
    (void)nc;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* netdev init (tap/bridge not built)                                    */

int net_init_tap(const Netdev *netdev, const char *name,
                 NetClientState *peer, Error **errp)
{
    (void)netdev; (void)name; (void)peer;
    error_setg(errp, "TAP netdevs are not supported on this target");
    return -1;
}

int net_init_bridge(const Netdev *netdev, const char *name,
                    NetClientState *peer, Error **errp)
{
    (void)netdev; (void)name; (void)peer;
    error_setg(errp, "bridge netdevs are not supported on this target");
    return -1;
}

/* ------------------------------------------------------------------ */
/* file monitors (not built)                                             */

QFileMonitor *qemu_file_monitor_new(Error **errp)
{
    (void)errp;
    return NULL;
}

void qemu_file_monitor_free(QFileMonitor *mon)
{
    (void)mon;
}

int64_t qemu_file_monitor_add_watch(QFileMonitor *mon,
                                    const char *dirpath,
                                    const char *filename,
                                    QFileMonitorHandler cb,
                                    void *opaque, Error **errp)
{
    (void)mon; (void)dirpath; (void)filename; (void)cb; (void)opaque;
    error_setg(errp, "file monitors are not supported on this target");
    return -1;
}

void qemu_file_monitor_remove_watch(QFileMonitor *mon,
                                    const char *dirpath, int64_t id)
{
    (void)mon; (void)dirpath; (void)id;
}

/* ------------------------------------------------------------------ */
/* memfd: Switch has no memfd_create(); emulate qemu_memfd_alloc() with */
/* an anonymous mmap.  Reachable users in this single-process build:    */
/*                                                                      */
/*  - ui/qemu-pixman.c display surfaces ("displaysurface"): the         */
/*    shareable fd is never consumed here (no VNC/SPICE/virtio-gpu      */
/*    sharing on Switch), so returning fd = -1 (SHAREABLE_NONE) is      */
/*    fine; qemu_memfd_free() munmaps the pointer exactly like          */
/*    util/memfd.c does.                                                */
/*  - tcg/region.c "tcg-jit": only reached with split-WX, which is off  */
/*    on this target; the second (MAP_SHARED) mmap then fails and TCG   */
/*    falls back to its anonymous allocation.                           */
/*                                                                      */
/* qemu_memfd_create() itself stays an error: physmem gates its shared  */
/* (CPR) RAM path on qemu_memfd_check(), which reports false, and CPR   */
/* restore is not used here.                                            */

bool qemu_memfd_check(unsigned int flags)
{
    (void)flags;
    return false;
}

int qemu_memfd_create(const char *name, size_t size, bool hugetlb,
                      uint64_t hugetlbsize, unsigned int seals,
                      Error **errp)
{
    (void)name; (void)size; (void)hugetlb; (void)hugetlbsize; (void)seals;
    error_setg(errp, "memfd is not supported on this target");
    return -1;
}

void *qemu_memfd_alloc(const char *name, size_t size, unsigned int seals,
                       int *fd, Error **errp)
{
    void *buf;

    (void)name;
    (void)seals;

    if (size == 0) {
        size = 1;
    }
    buf = mmap(NULL, size, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) {
        error_setg_errno(errp, errno,
                         "mmap %zu bytes for memfd-style alloc", size);
        return NULL;
    }
    if (fd) {
        *fd = -1;
    }
    return buf;
}

void qemu_memfd_free(void *ptr, size_t size, int fd)
{
    (void)fd;
    if (ptr) {
        munmap(ptr, size);
    }
}

/* ------------------------------------------------------------------ */
/* SPICE / VNC bits (not built)                                          */

int using_spice = 0;

/*
 * vl.c calls qemu_spice.init() UNCONDITIONALLY (no CONFIG_SPICE
 * guard) inside qemu_create_early_backends(), and
 * qemu_spice.display_init() behind using_spice. A zeroed struct would
 * branch to a NULL function pointer — silent prefetch abort. Give the
 * two entry points no-ops; the remaining members are only called from
 * the excluded ui/spice-*.c files.
 */
static void nx_spice_init_noop(void) { }
static void nx_spice_display_init_noop(void) { }

struct QemuSpiceOps qemu_spice = {
    .init           = nx_spice_init_noop,
    .display_init   = nx_spice_display_init_noop,
};

int vnc_display_password(const char *id, const char *password,
                         Error **errp)
{
    (void)id; (void)password;
    error_setg(errp, "VNC is not available on this target");
    return -1;
}

int vnc_display_pw_expire(const char *id, time_t expires)
{
    (void)id; (void)expires;
    return -1;
}

/* ------------------------------------------------------------------ */
/* dmabuf display (ui/dmabuf.c is not built)                             */

struct QemuDmaBuf;

uint32_t qemu_dmabuf_get_height(struct QemuDmaBuf *dmabuf)
{
    (void)dmabuf;
    return 0;
}

uint32_t qemu_dmabuf_get_width(struct QemuDmaBuf *dmabuf)
{
    (void)dmabuf;
    return 0;
}

/* ------------------------------------------------------------------ */
/* virtio-gpu udmabuf (hw/display/virtio-gpu-udmabuf.c is not built)    */

bool virtio_gpu_have_udmabuf(void)
{
    return false;
}

void virtio_gpu_init_udmabuf(struct virtio_gpu_simple_resource *res)
{
    (void)res;
}

void virtio_gpu_fini_udmabuf(VirtIOGPU *g,
                             struct virtio_gpu_simple_resource *res)
{
    (void)g; (void)res;
}

int virtio_gpu_update_dmabuf(VirtIOGPU *g, uint32_t scanout_id,
                             struct virtio_gpu_simple_resource *res,
                             struct virtio_gpu_framebuffer *fb,
                             struct virtio_gpu_rect *r)
{
    (void)g; (void)scanout_id; (void)res; (void)fb; (void)r;
    return -1;
}

/* ------------------------------------------------------------------ */
/* virtio-net (hw/net is not built)                                     */

void virtio_net_set_netclient_name(VirtIONet *n, const char *name,
                                   const char *type)
{
    (void)n; (void)name; (void)type;
}

/* ------------------------------------------------------------------ */
/* migration-vfio (migration/vfio.c is not built)                       */

void migration_populate_vfio_info(MigrationInfo *info)
{
    (void)info;
}

void migration_reset_vfio_bytes_transferred(void)
{
}

/* ------------------------------------------------------------------ */
/* qtest (accel/qtest is not built)                                     */

bool qtest_driver(void)
{
    return false;
}

void qtest_server_init(const char *qtest_chrdev, const char *qtest_log,
                       Error **errp)
{
    (void)qtest_chrdev; (void)qtest_log;
    error_setg(errp, "qtest is not available on this target");
}

/* ------------------------------------------------------------------ */
/* rocker (hw/net/rocker is not built)                                  */

RockerSwitch *qmp_query_rocker(const char *name, Error **errp)
{
    (void)name;
    error_setg(errp, "rocker devices are not supported on this target");
    return NULL;
}

RockerPortList *qmp_query_rocker_ports(const char *name, Error **errp)
{
    (void)name;
    error_setg(errp, "rocker devices are not supported on this target");
    return NULL;
}

RockerOfDpaFlowList *qmp_query_rocker_of_dpa_flows(const char *name,
                                                   bool has_tbl_id,
                                                   uint32_t tbl_id,
                                                   Error **errp)
{
    (void)name; (void)has_tbl_id; (void)tbl_id;
    error_setg(errp, "rocker devices are not supported on this target");
    return NULL;
}

RockerOfDpaGroupList *qmp_query_rocker_of_dpa_groups(const char *name,
                                                     bool has_type,
                                                     uint8_t type,
                                                     Error **errp)
{
    (void)name; (void)has_type; (void)type;
    error_setg(errp, "rocker devices are not supported on this target");
    return NULL;
}

/* ------------------------------------------------------------------ */
/* HMP commands of dropped subsystems (monitor/hmp-cmds.c references   */
/* them through the generated command table)                           */

void hmp_info_tpm(struct Monitor *mon, const struct QDict *qdict)
{
    (void)mon; (void)qdict;
    error_report("TPM is not available on this target");
}

void hmp_rocker(struct Monitor *mon, const struct QDict *qdict)
{
    (void)mon; (void)qdict;
    error_report("rocker devices are not supported on this target");
}

void hmp_rocker_ports(struct Monitor *mon, const struct QDict *qdict)
{
    (void)mon; (void)qdict;
    error_report("rocker devices are not supported on this target");
}

void hmp_rocker_of_dpa_flows(struct Monitor *mon, const struct QDict *qdict)
{
    (void)mon; (void)qdict;
    error_report("rocker devices are not supported on this target");
}

void hmp_rocker_of_dpa_groups(struct Monitor *mon,
                              const struct QDict *qdict)
{
    (void)mon; (void)qdict;
    error_report("rocker devices are not supported on this target");
}

/* ------------------------------------------------------------------ */
/* Symbols only the top-level stubs/*.c provided (excluded wholesale;  */
/* the host links none of them). Copied verbatim from the QEMU stub   */
/* files so signatures match exactly.                                  */
/* ------------------------------------------------------------------ */

/* stubs/dump.c — guest core dumps (system/dump.c is not built) */

int cpu_get_dump_info(ArchDumpInfo *info,
                      const struct GuestPhysBlockList *guest_phys_blocks)
{
    return -1;
}

ssize_t cpu_get_note_size(int class, int machine, int nr_cpus)
{
    return -1;
}

/* stubs/fw_cfg.c — firmware config arch key names */

const char *fw_cfg_arch_key_name(uint16_t key)
{
    return NULL;
}

/* stubs/monitor-cpu.c — CPU model queries (the mips target provides
 * qmp_query_cpu_model_expansion/qmp_query_cpu_definitions itself) */

CpuModelCompareInfo *
qmp_query_cpu_model_comparison(CpuModelInfo *infoa,
                               CpuModelInfo *infob,
                               Error **errp)
{
    error_setg(errp, "CPU model comparison is not supported on this target");
    return NULL;
}

CpuModelBaselineInfo *
qmp_query_cpu_model_baseline(CpuModelInfo *infoa,
                             CpuModelInfo *infob,
                             Error **errp)
{
    error_setg(errp, "CPU model baseline is not supported on this target");
    return NULL;
}

/* stubs/monitor-cpu-s390x-kvm.c — s390x CPU topology/polarization */

void qmp_set_cpu_topology(uint16_t core,
                          bool has_socket, uint16_t socket,
                          bool has_book, uint16_t book,
                          bool has_drawer, uint16_t drawer,
                          bool has_entitlement, S390CpuEntitlement entitlement,
                          bool has_dedicated, bool dedicated,
                          Error **errp)
{
    error_setg(errp, "CPU topology change is not supported on this target");
}

CpuPolarizationInfo *qmp_query_s390x_cpu_polarization(Error **errp)
{
    error_setg(errp, "CPU polarization is not supported on this target");
    return NULL;
}

/* stubs/monitor-arm-gic.c — ARM GIC capabilities */

GICCapabilityList *qmp_query_gic_capabilities(Error **errp)
{
    error_setg(errp, "GIC hardware is not available on this target");
    return NULL;
}

/* stubs/monitor-i386-sev.c — AMD SEV */

SevInfo *qmp_query_sev(Error **errp)
{
    error_setg(errp, "SEV is not available in this QEMU");
    return NULL;
}

SevLaunchMeasureInfo *qmp_query_sev_launch_measure(Error **errp)
{
    error_setg(errp, "SEV is not available in this QEMU");
    return NULL;
}

SevCapability *qmp_query_sev_capabilities(Error **errp)
{
    error_setg(errp, "SEV is not available in this QEMU");
    return NULL;
}

void qmp_sev_inject_launch_secret(const char *packet_header, const char *secret,
                                  bool has_gpa, uint64_t gpa, Error **errp)
{
    error_setg(errp, "SEV is not available in this QEMU");
}

SevAttestationReport *qmp_query_sev_attestation_report(const char *mnonce,
                                                       Error **errp)
{
    error_setg(errp, "SEV is not available in this QEMU");
    return NULL;
}

/* stubs/monitor-i386-sgx.c — Intel SGX */

SgxInfo *qmp_query_sgx(Error **errp)
{
    error_setg(errp, "SGX support is not compiled in");
    return NULL;
}

SgxInfo *qmp_query_sgx_capabilities(Error **errp)
{
    error_setg(errp, "SGX support is not compiled in");
    return NULL;
}

/* stubs/monitor-i386-rtc.c — RTC reinjection backlog reset */

void qmp_rtc_reset_reinjection(Error **errp)
{
    error_setg(errp,
               "RTC interrupt reinjection backlog reset is not available for"
               "this machine");
}

/* stubs/qtest.c — qtest support flag */

bool qtest_allowed;

/* stubs/target-get-monitor-def.c — TCG monitor register definitions */

int target_get_monitor_def(CPUState *cs, const char *name, uint64_t *pval)
{
    return -1;
}

/* stubs/target-monitor-defs.c — HMP register definitions */

const MonitorDef *target_monitor_defs(void)
{
    return NULL;
}

/* stubs/xen-hw-stub.c — xen helpers referenced by hw/pci paths */

int xen_is_pirq_msi(uint32_t msi_data)
{
    return 0;
}

void xen_register_framebuffer(MemoryRegion *mr)
{
}

/* stubs/monitor-i386-xen.c — Xen event channels (generated
 * qapi-commands-xen table references them) */

EvtchnInfoList *qmp_xen_event_list(Error **errp)
{
    error_setg(errp, "Xen event channel emulation not enabled");
    return NULL;
}

void qmp_xen_event_inject(uint32_t port, Error **errp)
{
    error_setg(errp, "Xen event channel emulation not enabled");
}