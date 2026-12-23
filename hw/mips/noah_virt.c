/*
 * noah-virt: product machine for the Noah "QPE" devices. The model is
 * selected with -machine model=np1500 (default) | np6800 — per-model
 * parameters in the table below (PLAN.md §5.3).
 *
 * Runs the vendor QPE desktop directly on a minimal mainline kernel
 * (MIPS_GENERIC_KERNEL, UHI DTB handoff) under stock QEMU device models
 * only — see ~/qemu-virt/PLAN.md.
 *
 * Device set (stock models, plus the one SoC block vendor software drives
 * directly):
 *   - serial-mm 16550 console UART    (DT: ns16550a; guest: 8250/serial-of)
 *   - CPU pin interrupts              (DT: mti,cpu-interrupt-controller;
 *                                      guest: irq-mips-cpu / cpuintc)
 *   - CP0 compare timer               (no DT node; generic kernel derives
 *                                      mips_hpt_frequency from the CPU node
 *                                      clock — fixed-clock provider below)
 *   - goldfish RTC                    (DT: google,goldfish-rtc)
 *   - sysbus OHCI + 2x usb-kbd/tablet (DT: generic-ohci; keypad +
 *                                      USB keyboard, see below)
 *   - virtio-mmio x4: rootfs blk / udisk blk / audio / net
 *                                     (DT: virtio,mmio)
 *   - machine-owned framebuffer scanout over a carved-out RAM region
 *     (DT: simple-framebuffer + reserved-memory; guest: simplefb → /dev/fb0)
 *   - JZ4740 IPU at its SoC address 0x13080000 (DT: ingenic,jz4740-ipu;
 *     guest: jz4740-imem → /proc/jz/imem). The vendor MPlayer maps the
 *     registers and its frame buffers through /dev/mem and has the IPU
 *     convert/scale each frame into the framebuffer.
 *
 * Video note: the stock ramfb device cannot be used here — its display
 * surface is only created when firmware writes the "etc/ramfb" fw_cfg file
 * (no firmware-less in-tree user exists), and mainline has no fbdev pl111
 * driver any more (DRM-only). Instead the machine owns a QEMU console over
 * the framebuffer RAM with the PLAN.md §5.2 shadow-diff refresh (~30 Hz),
 * which is functionally the ramfb design with the refresh built in.
 *
 * Boot: UHI boot protocol (PLAN.md decision 4). On reset the CPU is started
 * with a0 = -2, a1 = DTB (KSEG0 virtual address), a2 = a3 = 0, PC = kernel
 * entry (loongson3_virt -kernel pattern). Kernel side: head.S saves
 * fw_arg0-3; get_fdt()/plat_get_fdt() pick the DTB up from fw_arg1.
 *
 * CPU: the vendor JZ4740 is a 4Kc-class core — MIPS32 R1, no FPU — and
 * the product kernel is built R1-baseline to match (CONFIG_CPU_MIPS32_R1).
 * The machine defaults to -cpu NoahVirt: a 4Kc-class core with the Ingenic
 * additions (ASE_MXU, 32-entry TLB) but carrying the 4Kc PRid, so mainline
 * kernels probe it via the CPU_4KC path where decode_configs() keeps
 * MIPS_CPU_COUNTER and the CP0 compare timer works. Ingenic PRids
 * (JZ4740/JZ4750/JZ4755/XBurstR1 defs) reach cpu_probe_ingenic(), which
 * unconditionally clears the counter (an XBurst-silicon assumption) and
 * leaves a mainline kernel without any timer there. o32 soft-float
 * userspace ABI is identical either way, and an R1 kernel also runs on
 * R2-class CPUs (-cpu 24Kc etc.).
 * QEMU counts CP0 Count at clock/CCRes (CCRes=2 for NoahVirt and 4Kc
 * alike) and the generic kernel divides the DT CPU-node clock by 2
 * (non-20KC/25KF) — both sides agree (250 MHz at the default 500 MHz
 * clock). The CP0 compare timer is raised on IP7 (IntCtl.IPTI resets to
 * 7), matching the kernel's R1 CP0_LEGACY_COMPARE_IRQ expectation.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/guest-random.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "target/mips/cpu.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/char/serial-mm.h"
#include "hw/display/jz4740_ipu.h"
#include "hw/display/jz4750_mc.h"
#include "hw/mips/mips.h"
#include "hw/misc/unimp.h"
#include "hw/rtc/goldfish_rtc.h"
#include "hw/usb/hcd-ohci.h"
#include "hw/usb/usb.h"
#include "monitor/qdev.h"
#include "qom/object.h"
#include "system/device_tree.h"
#include "system/physmem.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/system.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "elf.h"

#include <libfdt.h>

#define TYPE_NOAH_VIRT "noah-virt"
typedef struct NoahVirtState NoahVirtState;
DECLARE_INSTANCE_CHECKER(NoahVirtState, NOAH_VIRT, TYPE_NOAH_VIRT)

/*
 * Per-model parameters (PLAN.md §5.3), selected with -machine model=<name>.
 * NP1500/NP1501 share panel and RAM (NP1501 differs only in storage —
 * NAND, which the product path does not emulate). NP6800/NP6800+ share
 * the 800x480 RGB565 panel and 64 MiB SDRAM (OpenNoah wiki
 * NP6800+-Hardware.md; only the NP6800+ has a touch screen). NP2150 =
 * JZ4740 + 64 MiB + 480x272 panel at 32 bpp. Adding NP7000 etc. = new
 * table entries (panels per the OpenNoah wiki NP*-Hardware pages).
 */
typedef struct NoahVirtModel {
    const char *name;        /* -machine model= value */
    const char *compatible;
    const char *desc;
    uint32_t panel_width;
    uint32_t panel_height;
    pixman_format_code_t panel_format;  /* panel/LCDC pixel format */
    bool jz4750;             /* JZ4750 SoC: IPU register layout, TCSM, MC */
} NoahVirtModel;

/*
 * simple-framebuffer binding name ("format" property) and bytes per
 * pixel for @fmt. The guest simplefb driver matches the DT string
 * against its SIMPLEFB_FORMATS table, and the scanout surface is
 * created with @fmt, so the two stay in sync from one place.
 */
static const char *noah_virt_dt_format(pixman_format_code_t fmt, int *bpp)
{
    switch (fmt) {
    case PIXMAN_x8r8g8b8:    /* RGB888 panel (NP1500/NP1501) */
        *bpp = 4;
        /*
         * The scanout ignores the top byte, but the guest is told
         * a8r8g8b8: the vendor jzlcd driver reports 32 bpp as 8/8/8 with
         * transp at offset 24, length 8, and the vendor MPlayer's fbdev
         * output sums the four lengths to pick its format. With
         * x8r8g8b8 (transp length 0) it saw depth 24, chose bgr24 and
         * drew 3-byte pixels into the 4-byte framebuffer.
         */
        return "a8r8g8b8";
    case PIXMAN_r5g6b5:      /* RGB565 panel (NP6800/NP1380) */
        *bpp = 2;
        return "r5g6b5";
    default:
        *bpp = 0;
        return NULL;
    }
}

static const NoahVirtModel noah_virt_models[] = {
    {
        .name         = "np1500",
        .compatible   = "noah,np1500",
        .desc         = "Noah NP1500/NP1501",
        .panel_width  = 320,   /* 3.5" panel, vendor native mode */
        .panel_height = 480,
        .panel_format = PIXMAN_x8r8g8b8, /* RGB888 panel */
    },
    {
        .name         = "np6800",
        .compatible   = "noah,np6800",
        .desc         = "Noah NP6800/NP6800+",
        .panel_width  = 800,   /* 800x480 panel, vendor native mode */
        .panel_height = 480,
        .panel_format = PIXMAN_r5g6b5, /* RGB565 per OpenNoah wiki */
        .jz4750       = true,  /* the vendor scaler (libAbstractLayer)
                                * programs its IPU, MPlayer also the MC */
    },
    {
        .name         = "np1380",
        .compatible   = "noah,np1380",
        .desc         = "Noah NP1380",
        .panel_width  = 320,   /* 320x240 panel (PT035TN01), vendor native
                                * mode - OpenNoah wiki NP1380-Hardware.md */
        .panel_height = 240,
        .panel_format = PIXMAN_r5g6b5, /* RGB565 until confirmed otherwise */
    },
    {
        .name         = "np1501",
        .compatible   = "noah,np1501",
        .desc         = "Noah NP1501",
        .panel_width  = 320,   /* the full-sim noah_np1501 machine and the
                                * vendor np1501 userspace both lay out at
                                * 320x240 (LCD select PT035TN01 family);
                                * the np1500 480-height panel does not fit
                                * this image */
        .panel_height = 240,
        .panel_format = PIXMAN_x8r8g8b8, /* RGB888 panel */
    },
    {
        .name         = "np2150",
        .compatible   = "noah,np2150",
        .desc         = "Noah NP2150",
        .panel_width  = 480,   /* 4.3" AT043TN24 (OpenNoah wiki
                                * NP2150-Hardware.md) */
        .panel_height = 272,
        /* the vendor 2.6.24 kernel's jzlcd panel entry for it is
         * 480x272 at 32 bpp (U-Boot also prints "The BPP is 32") */
        .panel_format = PIXMAN_x8r8g8b8,
    },
};

static const NoahVirtModel *noah_virt_model_lookup(const char *name)
{
    size_t i;

    for (i = 0; i < G_N_ELEMENTS(noah_virt_models); i++) {
        if (!strcmp(name, noah_virt_models[i].name)) {
            return &noah_virt_models[i];
        }
    }
    return NULL;
}

/*
 * Machine type with a -machine model= property (xilinx_zynq.c boot-mode
 * pattern): the setter validates the name against the table above and
 * stores it for noah_virt_mach_init(); the default keeps the previous
 * single-model behavior (np1500).
 */
#define TYPE_NOAH_VIRT_MACHINE MACHINE_TYPE_NAME("noah-virt")
typedef struct NoahVirtMachineState NoahVirtMachineState;
DECLARE_INSTANCE_CHECKER(NoahVirtMachineState, NOAH_VIRT_MACHINE,
                         TYPE_NOAH_VIRT_MACHINE)

struct NoahVirtMachineState {
    MachineState parent_obj;
    char *model_name;         /* -machine model=; NULL until set */
};

static void noah_virt_set_model(Object *obj, const char *name, Error **errp)
{
    NoahVirtMachineState *nm = NOAH_VIRT_MACHINE(obj);

    if (!noah_virt_model_lookup(name)) {
        error_setg(errp, "noah-virt: unknown model '%s'", name);
        return;
    }
    g_free(nm->model_name);
    nm->model_name = g_strdup(name);
}

/* CPU reference clock; see the CPU note in the file header. */
#define NOAH_VIRT_CLOCK_HZ 500000000

/*
 * 16550 clock the guest 8250 driver assumes (DT clock-frequency property;
 * without it 8250_of demands a clocks provider). QEMU serial timing is
 * baud-independent; both sides are kept consistent anyway.
 */
#define NOAH_VIRT_UART_BAUD_BASE 1843200
#define NOAH_VIRT_UART_BAUD      115200

/*
 * cpuintc pins (IP0-IP7), one device per pin. IP7 is reserved for the CP0
 * compare timer (the kernel's weak get_c0_compare_int() defaults to it).
 * IP0/IP1 are the software-interrupt pins and are safe as device IRQs on
 * this product kernel: UP, non-MT CPU (4Kc/24Kc class), and
 * CONFIG_GENERIC_IRQ_IPI disabled — the cpuintc driver maps IP0-7 uniformly
 * on non-MT CPUs and plat_irq_dispatch never diverts to a NULL IPI domain.
 */
#define NOAH_VIRT_IRQ_UART    2
#define NOAH_VIRT_IRQ_RTC     3
#define NOAH_VIRT_IRQ_OHCI    4
/*
 * virtio-mmio slots. -device virtio-*-device options fill them in command
 * line order (rootfs blk, udisk blk, sound, net in the launch scripts);
 * the guest probes them in the same order, so the first blk is vda.
 */
#define NOAH_VIRT_IRQ_VIRTIO0 5
#define NOAH_VIRT_IRQ_VIRTIO1 6
#define NOAH_VIRT_IRQ_VIRTIO2 0   /* SW0 pin */
#define NOAH_VIRT_IRQ_VIRTIO3 1   /* SW1 pin */

/* qdev id of the machine device that owns the framebuffer console */
#define NOAH_VIRT_CONSOLE_ID  "noah-virt"

#define NOAH_VIRT_VIRTIO_SLOTS 4
#define NOAH_VIRT_VIRTIO_SIZE  0x200   /* per-slot MMIO window (arm/virt) */
#define NOAH_VIRT_FB_ALIGN     (64 * KiB)
#define NOAH_VIRT_DTB_ALIGN    (64 * KiB)
#define NOAH_VIRT_FB_REFRESH_MS 33     /* ~30 Hz shadow-diff refresh */

enum {
    NOAH_VIRT_RAM,
    NOAH_VIRT_UART,
    NOAH_VIRT_RTC,
    NOAH_VIRT_OHCI,
    NOAH_VIRT_VIRTIO,
    NOAH_VIRT_IPU,
    NOAH_VIRT_VIDEO,
    NOAH_VIRT_TCSM,
};

/*
 * RAM lives at physical 0x0 (classic MIPS layout): the kernel runs in
 * KSEG0, where 0x80000000+x maps to physical x. The relocatable kernel
 * ELF carries KSEG0-style paddrs (0x80100000); load_elf() translates
 * them with cpu_mips_kseg0_to_phys() into this window.
 *
 * The MMIO device window sits at NOAH_VIRT_MMIO_BASE, above the maximum
 * supported RAM size: RAM occupies physical 0x0..ram_size, so a device
 * address inside the RAM range is shadowed by the RAM subregion (the old
 * 0x10000000 window only worked for -m <= 256M; from -m 384M up the guest
 * lost its console entirely). -m values reaching the window are rejected
 * in noah_virt_mach_init().
 */
#define NOAH_VIRT_MMIO_BASE 0x40000000   /* 1 GiB = maximum -m */

static const MemMapEntry noah_virt_memmap[] = {
    [NOAH_VIRT_RAM]    = { 0x00000000,          0 }, /* size = ram_size */
    /* serial-mm region is 8 << regshift = 0x20 bytes with regshift 2 */
    [NOAH_VIRT_UART]   = { NOAH_VIRT_MMIO_BASE,           0x20 },
    [NOAH_VIRT_RTC]    = { NOAH_VIRT_MMIO_BASE + 0x1000, 0x1000 },
    [NOAH_VIRT_OHCI]   = { NOAH_VIRT_MMIO_BASE + 0x2000, 0x1000 },
    [NOAH_VIRT_VIRTIO] = { NOAH_VIRT_MMIO_BASE + 0x10000,
                           0x200 * NOAH_VIRT_VIRTIO_SLOTS },
    /*
     * JZ4740 IPU at its SoC address: the vendor MPlayer maps physical
     * 0x13080000 through /dev/mem itself. It overlays RAM when -m is
     * larger than that; the page is then left out of the DT memory node.
     */
    [NOAH_VIRT_IPU]    = { 0x13080000, JZ4740_IPU_MMIO_SIZE },
    /*
     * JZ4750 only: the video decoding units, which MPlayer maps the same
     * way (MC, ME, DBLK, IDCT, 64 KiB each), and the TCSM. The TCSM is
     * accessed at this virtual address; its physical one is our choice.
     */
    [NOAH_VIRT_VIDEO]  = { 0x13090000, 0x40000 },
    [NOAH_VIRT_TCSM]   = { JZ_TCSM_BASE, JZ_TCSM_SIZE },
};

/* end of the SoC device addresses that start at the IPU and overlay RAM */
static hwaddr noah_virt_soc_hole_end(const NoahVirtModel *model)
{
    const MemMapEntry *last =
        &noah_virt_memmap[model->jz4750 ? NOAH_VIRT_VIDEO : NOAH_VIRT_IPU];

    return last->base + last->size;
}

struct NoahVirtState {
    SysBusDevice parent_obj;

    MachineState *mach;
    MIPSCPU *cpu;
    const NoahVirtModel *model;

    bool kernel_loaded;
    hwaddr kernel_entry;
    hwaddr fdt_vaddr;   /* KSEG0 virtual address handed over via UHI a1 */

    /* machine-owned framebuffer scanout (ramfb equivalent) */
    QemuConsole *fb_con;
    hwaddr fb_paddr;
    hwaddr fb_size;       /* reserved carve-out (aligned) */
    hwaddr fb_scan_size;  /* stride * (height - 1) + width * bpp */
    uint32_t fb_width, fb_height, fb_stride;
    uint32_t fb_bpp;             /* bytes per pixel (panel format) */
    const char *fb_dt_format;    /* simple-framebuffer "format" string */
    void *fb_mapped;      /* host mapping of the guest framebuffer RAM */
    uint8_t *fb_shadow;
    QEMUTimer *fb_timer;
};

/* ------------------------------------------------------------------ */
/* Framebuffer scanout: shadow-diff refresh (PLAN.md §5.2)             */

static bool noah_virt_fb_update(NoahVirtState *s)
{
    if (memcmp(s->fb_mapped, s->fb_shadow, s->fb_scan_size) == 0) {
        return true; /* unchanged: skip the display update */
    }
    memcpy(s->fb_shadow, s->fb_mapped, s->fb_scan_size);
    qemu_console_update_full(s->fb_con);
    return true;
}

static bool noah_virt_fb_gfx_update(void *opaque)
{
    return noah_virt_fb_update(opaque);
}

static const GraphicHwOps noah_virt_fb_ops = {
    .gfx_update = noah_virt_fb_gfx_update,
};

static void noah_virt_fb_timer(void *opaque)
{
    NoahVirtState *s = opaque;

    noah_virt_fb_update(s);
    timer_mod(s->fb_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + NOAH_VIRT_FB_REFRESH_MS);
}

static void noah_virt_fb_init(NoahVirtState *s, DeviceState *owner)
{
    hwaddr mapsize = s->fb_size;
    DisplaySurface *surface;

    s->fb_mapped = physical_memory_map(s->fb_paddr, &mapsize, false);
    if (!s->fb_mapped) {
        error_report("noah-virt: unable to map framebuffer at 0x%" HWADDR_PRIx,
                     s->fb_paddr);
        exit(1);
    }

    s->fb_con = qemu_graphic_console_create(owner, 0, &noah_virt_fb_ops, s);
    surface = qemu_create_displaysurface_from(s->fb_width, s->fb_height,
                                              s->model->panel_format,
                                              s->fb_stride, s->fb_mapped);
    qemu_console_set_surface(s->fb_con, surface);

    s->fb_shadow = g_malloc0(s->fb_scan_size);
    memcpy(s->fb_shadow, s->fb_mapped, s->fb_scan_size);

    s->fb_timer = timer_new_ms(QEMU_CLOCK_REALTIME, noah_virt_fb_timer, s);
    timer_mod(s->fb_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + NOAH_VIRT_FB_REFRESH_MS);
}

/* ------------------------------------------------------------------ */
/* Reset: UHI kernel entry (loongson3_virt -kernel pattern)            */

static void noah_virt_cpu_reset(void *opaque)
{
    NoahVirtState *s = opaque;
    MIPSCPU *cpu = s->cpu;
    CPUMIPSState *env = &cpu->env;

    cpu_reset(CPU(cpu));

    if (s->kernel_loaded) {
        /*
         * UHI boot protocol: a0/$4 = -2, a1/$5 = DTB virtual address,
         * a2/$6 = a3/$7 = 0 (hw/mips/boston.c gen_firmware() equivalent).
         */
        env->CP0_Status &= ~((1 << CP0St_BEV) | (1 << CP0St_ERL));
        env->active_tc.gpr[4] = (target_ulong)(int32_t)-2;
        env->active_tc.gpr[5] = (target_ulong)s->fdt_vaddr;
        env->active_tc.gpr[6] = 0;
        env->active_tc.gpr[7] = 0;
        env->active_tc.PC = (target_ulong)s->kernel_entry;
    }
}

/* ------------------------------------------------------------------ */
/* Device tree (boston.c / riscv virt.c / arm virt.c patterns)         */

static void noah_virt_create_fdt(NoahVirtState *s, void *fdt)
{
    static const int virtio_irqs[NOAH_VIRT_VIRTIO_SLOTS] = {
        NOAH_VIRT_IRQ_VIRTIO0, NOAH_VIRT_IRQ_VIRTIO1, NOAH_VIRT_IRQ_VIRTIO2,
        NOAH_VIRT_IRQ_VIRTIO3,
    };
    const MemMapEntry *memmap = noah_virt_memmap;
    MachineState *ms = s->mach;
    const NoahVirtModel *model = s->model;
    hwaddr ram_base = memmap[NOAH_VIRT_RAM].base;
    uint32_t intc_ph, uart_ph, clkc_ph, fb_res_ph;
    char *name;
    int i;

    intc_ph = qemu_fdt_alloc_phandle(fdt);
    uart_ph = qemu_fdt_alloc_phandle(fdt);
    clkc_ph = qemu_fdt_alloc_phandle(fdt);
    fb_res_ph = qemu_fdt_alloc_phandle(fdt);

    qemu_fdt_setprop_string(fdt, "/", "model", model->desc);
    qemu_fdt_setprop_string(fdt, "/", "compatible", model->compatible);
    qemu_fdt_setprop_cell(fdt, "/", "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, "/", "#size-cells", 1);

    /* cpus: the generic kernel's plat_time_init() reads the CPU-node clock
     * to derive mips_hpt_frequency (CP0 compare timer). */
    qemu_fdt_add_subnode(fdt, "/cpus");
    qemu_fdt_setprop_cell(fdt, "/cpus", "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, "/cpus", "#size-cells", 0);
    name = g_strdup_printf("/cpus/cpu@0");
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "device_type", "cpu");
    qemu_fdt_setprop_cell(fdt, name, "reg", 0);
    qemu_fdt_setprop_cell(fdt, name, "clocks", clkc_ph);
    g_free(name);

    /* fixed-clock provider for the CPU node */
    qemu_fdt_add_subnode(fdt, "/clkc");
    qemu_fdt_setprop_string(fdt, "/clkc", "compatible", "fixed-clock");
    qemu_fdt_setprop_cell(fdt, "/clkc", "#clock-cells", 0);
    qemu_fdt_setprop_cell(fdt, "/clkc", "clock-frequency", NOAH_VIRT_CLOCK_HZ);
    qemu_fdt_setprop_string(fdt, "/clkc", "clock-output-names", "cpu-clock");
    qemu_fdt_setprop_cell(fdt, "/clkc", "phandle", clkc_ph);

    /* CPU interrupt controller: CP0 Cause IP0-IP7 pins via mips_int.c */
    qemu_fdt_add_subnode(fdt, "/interrupt-controller");
    qemu_fdt_setprop(fdt, "/interrupt-controller", "interrupt-controller",
                     NULL, 0);
    qemu_fdt_setprop_cell(fdt, "/interrupt-controller", "#address-cells", 0);
    qemu_fdt_setprop_cell(fdt, "/interrupt-controller", "#interrupt-cells", 1);
    qemu_fdt_setprop_string(fdt, "/interrupt-controller", "compatible",
                            "mti,cpu-interrupt-controller");
    qemu_fdt_setprop_cell(fdt, "/interrupt-controller", "phandle", intc_ph);

    /* memory: full RAM, minus the IPU (and video units) in it; the
     * framebuffer carve-out is reserved below */
    name = g_strdup_printf("/memory@%" HWADDR_PRIx, ram_base);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "device_type", "memory");
    if (memmap[NOAH_VIRT_IPU].base < ram_base + ms->ram_size) {
        hwaddr ipu_end = noah_virt_soc_hole_end(s->model);

        if (ipu_end < ram_base + ms->ram_size) {
            qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                    1, ram_base, 1, memmap[NOAH_VIRT_IPU].base - ram_base,
                    1, ipu_end, 1, ram_base + ms->ram_size - ipu_end);
        } else {
            qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                    1, ram_base, 1, memmap[NOAH_VIRT_IPU].base - ram_base);
        }
    } else {
        qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                     1, ram_base, 1, ms->ram_size);
    }
    g_free(name);

    /* reserved-memory: framebuffer carve-out at the top of RAM. The OF
     * core reserves it (early_init_fdt_scan_reserved_mem) and simplefb
     * binds it via the memory-region property. */
    qemu_fdt_add_subnode(fdt, "/reserved-memory");
    qemu_fdt_setprop_cell(fdt, "/reserved-memory", "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, "/reserved-memory", "#size-cells", 1);
    qemu_fdt_setprop(fdt, "/reserved-memory", "ranges", NULL, 0);
    name = g_strdup_printf("/reserved-memory/framebuffer@%" HWADDR_PRIx,
                           s->fb_paddr);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                 1, s->fb_paddr, 1, s->fb_size);
    qemu_fdt_setprop_cell(fdt, name, "phandle", fb_res_ph);
    g_free(name);

    /* chosen: stdout + simple-framebuffer node (binding: subnode of
     * /chosen, named framebuffer@<address>) */
    qemu_fdt_add_subnode(fdt, "/chosen");
    qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path",
                            "serial0:115200");
    name = g_strdup_printf("/chosen/framebuffer@%" HWADDR_PRIx, s->fb_paddr);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "compatible", "simple-framebuffer");
    qemu_fdt_setprop_cell(fdt, name, "width", s->fb_width);
    qemu_fdt_setprop_cell(fdt, name, "height", s->fb_height);
    qemu_fdt_setprop_cell(fdt, name, "stride", s->fb_stride);
    qemu_fdt_setprop_string(fdt, name, "format", s->fb_dt_format);
    qemu_fdt_setprop_cell(fdt, name, "memory-region", fb_res_ph);
    g_free(name);

    /* aliases */
    qemu_fdt_add_subnode(fdt, "/aliases");
    qemu_fdt_setprop_cell(fdt, "/aliases", "serial0", uart_ph);

    /* soc: simple-bus with identity ranges (boston pattern) */
    qemu_fdt_add_subnode(fdt, "/soc");
    qemu_fdt_setprop_string(fdt, "/soc", "compatible", "simple-bus");
    qemu_fdt_setprop_cell(fdt, "/soc", "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, "/soc", "#size-cells", 1);
    qemu_fdt_setprop(fdt, "/soc", "ranges", NULL, 0);

    /* console UART (serial-mm 16550) */
    name = g_strdup_printf("/soc/uart@%" HWADDR_PRIx, memmap[NOAH_VIRT_UART].base);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "compatible", "ns16550a");
    qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                 1, memmap[NOAH_VIRT_UART].base,
                                 1, memmap[NOAH_VIRT_UART].size);
    qemu_fdt_setprop_cell(fdt, name, "reg-shift", 2);
    qemu_fdt_setprop_cell(fdt, name, "clock-frequency", NOAH_VIRT_UART_BAUD_BASE);
    qemu_fdt_setprop_cell(fdt, name, "interrupt-parent", intc_ph);
    qemu_fdt_setprop_cell(fdt, name, "interrupts", NOAH_VIRT_IRQ_UART);
    qemu_fdt_setprop_cell(fdt, name, "phandle", uart_ph);
    g_free(name);

    /* goldfish RTC */
    name = g_strdup_printf("/soc/rtc@%" HWADDR_PRIx, memmap[NOAH_VIRT_RTC].base);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "compatible", "google,goldfish-rtc");
    qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                 1, memmap[NOAH_VIRT_RTC].base,
                                 1, memmap[NOAH_VIRT_RTC].size);
    qemu_fdt_setprop_cell(fdt, name, "interrupt-parent", intc_ph);
    qemu_fdt_setprop_cell(fdt, name, "interrupts", NOAH_VIRT_IRQ_RTC);
    g_free(name);

    /* sysbus OHCI (usb-kbd/usb-tablet are created by the machine) */
    name = g_strdup_printf("/soc/usb@%" HWADDR_PRIx, memmap[NOAH_VIRT_OHCI].base);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "compatible", "generic-ohci");
    qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                 1, memmap[NOAH_VIRT_OHCI].base,
                                 1, memmap[NOAH_VIRT_OHCI].size);
    qemu_fdt_setprop_cell(fdt, name, "interrupt-parent", intc_ph);
    qemu_fdt_setprop_cell(fdt, name, "interrupts", NOAH_VIRT_IRQ_OHCI);
    g_free(name);

    /* JZ4740 IPU (no interrupt line: its user polls IPU_STATUS) */
    name = g_strdup_printf("/soc/ipu@%" HWADDR_PRIx, memmap[NOAH_VIRT_IPU].base);
    qemu_fdt_add_subnode(fdt, name);
    if (s->model->jz4750) {
        const char compat[] = "ingenic,jz4750-ipu\0ingenic,jz4740-ipu";

        qemu_fdt_setprop(fdt, name, "compatible", compat, sizeof(compat));
    } else {
        qemu_fdt_setprop_string(fdt, name, "compatible",
                                "ingenic,jz4740-ipu");
    }
    qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                 1, memmap[NOAH_VIRT_IPU].base,
                                 1, memmap[NOAH_VIRT_IPU].size);
    g_free(name);

    /* tells the guest's /init to provide /dev/tcsm */
    if (s->model->jz4750) {
        name = g_strdup_printf("/soc/tcsm@%" HWADDR_PRIx,
                               memmap[NOAH_VIRT_TCSM].base);
        qemu_fdt_add_subnode(fdt, name);
        qemu_fdt_setprop_string(fdt, name, "compatible",
                                "ingenic,jz4750-tcsm");
        qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                     1, memmap[NOAH_VIRT_TCSM].base,
                                     1, memmap[NOAH_VIRT_TCSM].size);
        g_free(name);
    }

    /* virtio-mmio transports: attach guest devices with
     * -device virtio-blk-device / virtio-snd-device / virtio-net-device */
    for (i = 0; i < NOAH_VIRT_VIRTIO_SLOTS; i++) {
        hwaddr addr = memmap[NOAH_VIRT_VIRTIO].base
                    + i * NOAH_VIRT_VIRTIO_SIZE;

        name = g_strdup_printf("/soc/virtio_mmio@%" HWADDR_PRIx, addr);
        qemu_fdt_add_subnode(fdt, name);
        qemu_fdt_setprop_string(fdt, name, "compatible", "virtio,mmio");
        qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                     1, addr, 1, NOAH_VIRT_VIRTIO_SIZE);
        qemu_fdt_setprop_cell(fdt, name, "interrupt-parent", intc_ph);
        qemu_fdt_setprop_cell(fdt, name, "interrupts", virtio_irqs[i]);
        g_free(name);
    }
}

static void noah_virt_fdt_fixups(NoahVirtState *s, void *fdt)
{
    const char *cmdline;
    uint8_t rng_seed[32];
    int err;

    /* bootargs: -append wins; default gives the kernel its console */
    cmdline = (s->mach->kernel_cmdline && s->mach->kernel_cmdline[0])
            ? s->mach->kernel_cmdline
            : "console=ttyS0,115200";
    err = qemu_fdt_setprop_string(fdt, "/chosen", "bootargs", cmdline);
    if (err < 0) {
        error_report("noah-virt: couldn't set /chosen/bootargs");
        exit(1);
    }

    /* boot entropy (boston pattern) */
    qemu_guest_getrandom_nofail(rng_seed, sizeof(rng_seed));
    qemu_fdt_setprop(fdt, "/chosen", "rng-seed", rng_seed, sizeof(rng_seed));
}

/* ------------------------------------------------------------------ */
/* Kernel + DTB loading (boston.c pattern)                             */

static void noah_virt_load_kernel(NoahVirtState *s, MachineState *machine)
{
    uint64_t kernel_entry, kernel_high;
    ssize_t kernel_size;
    const void *fdt_orig;
    void *fdt;
    hwaddr dtb_paddr, dtb_vaddr;
    int fdt_orig_size, err;
    size_t fdt_sz;

    kernel_size = load_elf(machine->kernel_filename, NULL,
                           cpu_mips_kseg0_to_phys, NULL,
                           &kernel_entry, NULL, &kernel_high,
                           NULL, ELFDATA2LSB, EM_MIPS, 1, 0);
    if (kernel_size < 0) {
        error_report("noah-virt: unable to load kernel image '%s'",
                     machine->kernel_filename);
        exit(1);
    }
    s->kernel_entry = kernel_entry;
    s->kernel_loaded = true;

    /* DTB just above the kernel; the OF core reserves it at boot
     * (early_init_dt... memblock_reserve(initial_boot_params)). */
    dtb_paddr = QEMU_ALIGN_UP(kernel_high, NOAH_VIRT_DTB_ALIGN);
    dtb_vaddr = cpu_mips_phys_to_kseg0(NULL, dtb_paddr);
    s->fdt_vaddr = dtb_vaddr;

    fdt_orig = create_device_tree(&fdt_orig_size);
    if (!fdt_orig) {
        error_report("noah-virt: create_device_tree() failed");
        exit(1);
    }

    fdt_sz = fdt_totalsize(fdt_orig) * 2;
    fdt = g_malloc0(fdt_sz);
    err = fdt_open_into(fdt_orig, fdt, fdt_sz);
    if (err) {
        error_report("noah-virt: unable to open FDT");
        exit(1);
    }

    noah_virt_create_fdt(s, fdt);
    noah_virt_fdt_fixups(s, fdt);

    /* optional initrd, placed after the DTB, below the framebuffer */
    if (machine->initrd_filename) {
        hwaddr initrd_paddr = QEMU_ALIGN_UP(dtb_paddr + fdt_totalsize(fdt),
                                       INITRD_PAGE_SIZE);
        hwaddr initrd_max = s->fb_paddr - initrd_paddr;
        long initrd_size;

        if (initrd_max <= 0) {
            error_report("noah-virt: no room for initrd below the framebuffer");
            exit(1);
        }
        initrd_size = load_image_targphys(machine->initrd_filename,
                                          initrd_paddr, initrd_max, NULL);
        if (initrd_size < 0) {
            error_report("noah-virt: unable to load initrd '%s'",
                         machine->initrd_filename);
            exit(1);
        }
        /* the generic OF core reads linux,initrd-start/end from /chosen */
        qemu_fdt_setprop_cell(fdt, "/chosen", "linux,initrd-start",
                              initrd_paddr);
        qemu_fdt_setprop_cell(fdt, "/chosen", "linux,initrd-end",
                              initrd_paddr + initrd_size);
    }

    if (dtb_paddr + fdt_totalsize(fdt) > s->fb_paddr) {
        error_report("noah-virt: kernel + DTB do not fit below the framebuffer"
                     " (use a larger -m)");
        exit(1);
    }

    fdt = g_realloc(fdt, fdt_totalsize(fdt));
    rom_add_blob_fixed("dtb", fdt, fdt_totalsize(fdt), dtb_paddr);
    qemu_register_reset_nosnapshotload(qemu_fdt_randomize_seeds,
                                       rom_ptr(dtb_paddr, fdt_totalsize(fdt)));
    machine->fdt = fdt;
}

/* ------------------------------------------------------------------ */
/* Machine                                                             */

static void noah_virt_mach_init(MachineState *machine)
{
    static const int virtio_irqs[NOAH_VIRT_VIRTIO_SLOTS] = {
        NOAH_VIRT_IRQ_VIRTIO0, NOAH_VIRT_IRQ_VIRTIO1, NOAH_VIRT_IRQ_VIRTIO2,
        NOAH_VIRT_IRQ_VIRTIO3,
    };
    const MemMapEntry *memmap = noah_virt_memmap;
    MemoryRegion *sys_mem = get_system_memory();
    USBBus *usb_bus;
    DeviceState *dev;
    NoahVirtState *s;
    NoahVirtMachineState *nm;
    const NoahVirtModel *model;
    Clock *cpuclk;
    MIPSCPU *cpu;
    int i;

    dev = qdev_new(TYPE_NOAH_VIRT);
    /* the id lets the USB keyboard bind to the console it owns (below) */
    qdev_set_id(dev, g_strdup(NOAH_VIRT_CONSOLE_ID), &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);

    s = NOAH_VIRT(dev);
    s->mach = machine;
    nm = NOAH_VIRT_MACHINE(machine);
    model = noah_virt_model_lookup(nm->model_name ? : "np1500");
    if (!model) {
        /* unreachable: the property setter validates user input */
        error_report("noah-virt: unknown model '%s'", nm->model_name);
        exit(1);
    }
    s->model = model;

    if (machine->ram_size < 32 * MiB) {
        error_report("noah-virt: -m too small (minimum 32M)");
        exit(1);
    }
    if (machine->ram_size > NOAH_VIRT_MMIO_BASE) {
        error_report("noah-virt: -m too large (device MMIO window starts at "
                     "0x%x; maximum -m is 1G)", NOAH_VIRT_MMIO_BASE);
        exit(1);
    }

    /* RAM at physical 0x0 (KSEG0 0x80000000+x aliases it) */
    memory_region_add_subregion(sys_mem, memmap[NOAH_VIRT_RAM].base,
                                machine->ram);

    /* CPU: single core, no CPS (cpuintc machine) */
    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, NOAH_VIRT_CLOCK_HZ);
    cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk, false);
    cpu_mips_irq_init_cpu(cpu);
    cpu_mips_clock_init(cpu);
    s->cpu = cpu;
    qemu_register_reset(noah_virt_cpu_reset, s);

    /* framebuffer carve-out at the top of RAM (PLAN.md §5.1) */
    s->fb_width = s->model->panel_width;
    s->fb_height = s->model->panel_height;
    {
        int bpp;
        s->fb_dt_format = noah_virt_dt_format(s->model->panel_format, &bpp);
        if (!s->fb_dt_format) {
            error_report("noah-virt: model %s: unsupported panel format",
                         s->model->name);
            exit(1);
        }
        s->fb_bpp = bpp;
    }
    s->fb_stride = s->fb_width * s->fb_bpp;
    s->fb_scan_size = (hwaddr)s->fb_stride * (s->fb_height - 1)
                    + (hwaddr)s->fb_width * s->fb_bpp;
    s->fb_size = QEMU_ALIGN_UP(s->fb_scan_size, NOAH_VIRT_FB_ALIGN);
    if (s->fb_size > machine->ram_size / 4) {
        error_report("noah-virt: framebuffer carve-out too large for -m");
        exit(1);
    }
    s->fb_paddr = memmap[NOAH_VIRT_RAM].base + machine->ram_size - s->fb_size;
    if (s->fb_paddr < noah_virt_soc_hole_end(s->model) &&
        memmap[NOAH_VIRT_IPU].base < s->fb_paddr + s->fb_size) {
        error_report("noah-virt: framebuffer carve-out overlaps the IPU at "
                     "0x%" HWADDR_PRIx " (use a different -m)",
                     memmap[NOAH_VIRT_IPU].base);
        exit(1);
    }

    /* console UART */
    serial_mm_init(sys_mem, memmap[NOAH_VIRT_UART].base, 2,
                   cpu->env.irq[NOAH_VIRT_IRQ_UART], NOAH_VIRT_UART_BAUD_BASE,
                   serial_hd(0), DEVICE_LITTLE_ENDIAN);

    /* goldfish RTC */
    sysbus_create_simple(TYPE_GOLDFISH_RTC, memmap[NOAH_VIRT_RTC].base,
                         cpu->env.irq[NOAH_VIRT_IRQ_RTC]);

    /* sysbus OHCI (auto-attach point for extra USB devices, e.g.
     * -device usb-storage); the keyboards/tablet attach after the
     * framebuffer console exists */
    sysbus_create_simple(TYPE_SYSBUS_OHCI, memmap[NOAH_VIRT_OHCI].base,
                         cpu->env.irq[NOAH_VIRT_IRQ_OHCI]);

    /* virtio-mmio transports (arm/virt pattern): guest devices attach via
     * -device virtio-blk-device / virtio-snd-device / virtio-net-device */
    for (i = 0; i < NOAH_VIRT_VIRTIO_SLOTS; i++) {
        DeviceState *vmio;

        /* force-legacy=false: expose the modern (virtio 1.x) mmio layout.
         * The proxy defaults to force-legacy=true; the guest's modern
         * virtio_snd driver refuses legacy devices ("device does not
         * comply with spec version 1.x", probe -22) while virtio_blk
         * accepts both. */
        vmio = qdev_new("virtio-mmio");
        object_property_set_bool(OBJECT(vmio), "force-legacy", false,
                                 &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(vmio), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(vmio), 0,
                        memmap[NOAH_VIRT_VIRTIO].base
                            + i * NOAH_VIRT_VIRTIO_SIZE);
        sysbus_connect_irq(SYS_BUS_DEVICE(vmio), 0,
                           cpu->env.irq[virtio_irqs[i]]);
    }

    /* JZ4740/JZ4750 IPU, above RAM where -m reaches its address */
    {
        DeviceState *ipu = qdev_new(TYPE_JZ4740_IPU);

        qdev_prop_set_bit(ipu, "jz4750", s->model->jz4750);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ipu), &error_fatal);
        memory_region_add_subregion_overlap(sys_mem,
                memmap[NOAH_VIRT_IPU].base,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(ipu), 0), 1);
    }
    if (s->model->jz4750) {
        const MemMapEntry *video = &memmap[NOAH_VIRT_VIDEO];
        const MemMapEntry *tcsm = &memmap[NOAH_VIRT_TCSM];
        MemoryRegion *tcsm_mem = g_new(MemoryRegion, 1);
        DeviceState *dev_mc = qdev_new(TYPE_JZ4750_MC);
        DeviceState *unimp = qdev_new(TYPE_UNIMPLEMENTED_DEVICE);

        /* the video units over RAM, the MC over the others */
        qdev_prop_set_string(unimp, "name", "jz4750-video");
        qdev_prop_set_uint64(unimp, "size", video->size);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(unimp), &error_fatal);
        memory_region_add_subregion_overlap(sys_mem, video->base,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(unimp), 0), 1);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev_mc), &error_fatal);
        memory_region_add_subregion_overlap(sys_mem,
                video->base,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(dev_mc), 0), 2);

        memory_region_init_ram(tcsm_mem, NULL, "jz4750.tcsm", tcsm->size,
                               &error_fatal);
        memory_region_add_subregion(sys_mem, tcsm->base, tcsm_mem);
        cpu->env.jz_user_tcsm = true;
    }

    /* framebuffer console (must come after the RAM mapping) */
    noah_virt_fb_init(s, dev);

    /*
     * Two keyboards, like a device with a USB keyboard plugged in. The
     * vendor runOpie hands /dev/input/event0 to qte as the device
     * keypad (QWS_KEYBOARD "TTY:", whose handler applies the keypad's
     * Shift symbol layer: Shift+Q = 1, Shift+C = /) and the second
     * "Handlers=kbd" device to its plain USB keyboard handler ("USB:",
     * no remapping).
     *  - the first usb-kbd is the keypad (event0). It is not bound to
     *    a console, so it gets the input sent without one: the Qt
     *    window's keypad buttons (qt_bridge_keypad_key()) and the
     *    monitor's sendkey;
     *  - the second is the USB keyboard (event1), bound to the
     *    framebuffer console: the host keyboard of the Qt window and
     *    VNC, which send with that console.
     * The tablet follows (event2); it takes any console's pointer.
     */
    usb_bus = USB_BUS(object_resolve_type_unambiguous(TYPE_USB_BUS,
                                                      &error_fatal));
    usb_create_simple(usb_bus, "usb-kbd");
    {
        USBDevice *kbd = USB_DEVICE(qdev_new("usb-kbd"));

        qdev_prop_set_string(DEVICE(kbd), "display", NOAH_VIRT_CONSOLE_ID);
        usb_realize_and_unref(kbd, usb_bus, &error_fatal);
    }
    usb_create_simple(usb_bus, "usb-tablet");

    /* kernel + QEMU-generated DTB (+ optional initrd), UHI handoff */
    if (machine->kernel_filename) {
        noah_virt_load_kernel(s, machine);
    } else if (!qtest_enabled()) {
        error_report("noah-virt: please provide a -kernel argument");
        exit(1);
    }
}

static void noah_virt_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    ObjectProperty *prop;

    mc->desc = "Noah QPE device (noah-virt product machine)";
    mc->init = noah_virt_mach_init;
    mc->default_ram_size = 64 * MiB;
    mc->default_ram_id = "noah_virt.ram";
    mc->max_cpus = 1;
    /*
     * NoahVirt: 4Kc-class MIPS32 R1 + Ingenic MXU (no FPU, 32-entry TLB),
     * carrying the 4Kc PRid so mainline kernels probe it via the
     * CPU_4KC path with a working CP0 counter (see target/mips/cpu-defs).
     * The product kernel is built R1-baseline to match.
     */
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("NoahVirt");

    prop = object_class_property_add_str(oc, "model", NULL,
                                         noah_virt_set_model);
    object_class_property_set_description(oc, "model",
                                          "Noah model (default np1500)");
    object_property_set_default_str(prop, "np1500");
}

static const TypeInfo noah_virt_info = {
    .name          = TYPE_NOAH_VIRT,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NoahVirtState),
};

static const TypeInfo noah_virt_machine_info = {
    .name          = TYPE_NOAH_VIRT_MACHINE,
    .parent        = TYPE_MACHINE,
    .class_init    = noah_virt_machine_class_init,
    .instance_size = sizeof(NoahVirtMachineState),
};

static void noah_virt_register_types(void)
{
    type_register_static(&noah_virt_info);
    type_register_static(&noah_virt_machine_info);
}
type_init(noah_virt_register_types)
