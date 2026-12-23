/*
 * Ingenic JZ4750 MC (motion compensation unit)
 *
 * Part of the JZ4750's video decoding hardware: copies a block of a
 * reference picture, interpolated to a sub-pixel position. It works on
 * physical memory and on the CPU's 16 KiB TCSM (at 0xf4000000), where
 * the decoders keep the current macroblock and the unit's descriptors.
 *
 * The unit is not described in the JZ4750 Programming Manual. The model
 * follows how the MPEG-4 decoder (Xvid) in the Noah NP6800+'s MPlayer
 * programs it, and the names and register contents of the later JZ4760
 * version in the MPlayer sources published by Ingenic (jz4760_mc_hw.h).
 *
 * Software writes the address of a descriptor chain to DHA, 1 to STAT and
 * 1 to DCS, and polls STAT until both end flags are set. A descriptor is
 * a header (bits 11:4: number of pairs, bit 0: another descriptor
 * follows it) and pairs of a register offset and its value. Writing STAT
 * from a descriptor runs the block described by the registers.
 *
 * The chain is processed synchronously. Only the MPEG half- and quarter-
 * pixel filters are implemented: the format numbers of the others (the
 * RealVideo decoder uses them) are not known.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/display/jz4750_mc.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/* register numbers (offset / 4) */
enum {
    MC_CTRL  = 0x00 / 4,
    MC_STAT  = 0x04 / 4,
    MC_REF   = 0x08 / 4,    /* reference block */
    MC_AVG   = 0x0c / 4,    /* block to average the result with */
    MC_CUR   = 0x10 / 4,    /* destination */
    MC_STRD  = 0x14 / 4,    /* 15:0 reference, 31:16 destination stride */
    MC_ASTRD = 0x18 / 4,    /* stride of MC_AVG */
    MC_BINFO = 0x1c / 4,
    MC_IINFO = 0x20 / 4,
    MC_TAP1L = 0x24 / 4,    /* first pass, taps 0-3, signed bytes */
    MC_TAP1M = 0x28 / 4,    /* first pass, taps 4-7 */
    MC_TAP2L = 0x2c / 4,    /* second pass */
    MC_TAP2M = 0x30 / 4,
    MC_DHA   = 0x34 / 4,
    MC_DCS   = 0x38 / 4,
};

#define STAT_BLK_END        0x1
#define STAT_LK_END         0x2

#define BINFO_H(v)          (2 << extract32(v, 0, 2))   /* 8: 2, 16: 3 */
#define BINFO_W(v)          (2 << extract32(v, 2, 2))
#define BINFO_FMT(v)        extract32(v, 8, 4)
#define BINFO_AVG           (1u << 12)
#define FMT_MPEG_HPEL       0
#define FMT_MPEG_QPEL       1

#define IINFO_RND1(v)       extract32(v, 0, 8)
#define IINFO_RND2(v)       extract32(v, 8, 8)
#define IINFO_X(v)          extract32(v, 16, 2)     /* quarter pixels */
#define IINFO_Y(v)          extract32(v, 18, 2)
#define IINFO_AVG_DOWN      (1u << 20)  /* quarter positions: round down */

#define DESC_LINK           0x1
#define DESC_PAIRS(v)       extract32(v, 4, 8)
#define DESC_MAX            4096        /* stop chains that loop */

#define BLK_MAX             16
#define BUF_STRIDE          (BLK_MAX + 1)

static uint8_t clip_u8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/*
 * One pass of the MPEG-4 quarter-pixel filter over a line of n pixels,
 * n + 1 of which are readable. The 8 taps give the half position; pixels
 * outside of the n + 1 are mirrored. For the quarter positions (frac 1
 * and 3) it is averaged with the nearer full pixel.
 */
static void mc_qpel_line(uint8_t *dst, const uint8_t *src, int step, int n,
                         int frac, int rnd, bool avg_down, const int8_t *tap)
{
    uint8_t out[BLK_MAX];
    int i, k;

    for (i = 0; i < n; i++) {
        int sum = rnd, v;

        for (k = 0; k < 8; k++) {
            int p = i + k - 3;

            if (p < 0) {
                p = -1 - p;
            } else if (p > n) {
                p = 2 * n + 1 - p;
            }
            sum += tap[k] * src[p * step];
        }
        v = clip_u8(sum >> 5);
        if (frac != 2) {
            v = (v + src[(i + (frac == 3)) * step] + !avg_down) >> 1;
        }
        out[i] = v;
    }
    for (i = 0; i < n; i++) {
        dst[i * step] = out[i];
    }
}

static void mc_qpel(JZ4750MCState *s, uint8_t *buf, int w, int h)
{
    uint32_t info = s->regs[MC_IINFO];
    int x = IINFO_X(info), y = IINFO_Y(info), i;
    bool avg_down = info & IINFO_AVG_DOWN;
    int8_t tap[2][8];

    stl_le_p(&tap[0][0], s->regs[MC_TAP1L]);
    stl_le_p(&tap[0][4], s->regs[MC_TAP1M]);
    stl_le_p(&tap[1][0], s->regs[MC_TAP2L]);
    stl_le_p(&tap[1][4], s->regs[MC_TAP2M]);

    if (x) {
        for (i = 0; i < h + !!y; i++) {
            mc_qpel_line(buf + i * BUF_STRIDE, buf + i * BUF_STRIDE, 1, w,
                         x, IINFO_RND1(info), avg_down, tap[0]);
        }
    }
    if (y) {
        for (i = 0; i < w; i++) {
            mc_qpel_line(buf + i, buf + i, BUF_STRIDE, h, y,
                         x ? IINFO_RND2(info) : IINFO_RND1(info), avg_down,
                         tap[!!x]);
        }
    }
}

static void mc_hpel(JZ4750MCState *s, uint8_t *buf, int w, int h)
{
    uint32_t info = s->regs[MC_IINFO];
    bool x = IINFO_X(info), y = IINFO_Y(info);
    int i, j;

    if (!x && !y) {
        return;
    }
    for (j = 0; j < h; j++) {
        uint8_t *p = buf + j * BUF_STRIDE;

        for (i = 0; i < w; i++) {
            if (x && y) {
                p[i] = (p[i] + p[i + 1] + p[i + BUF_STRIDE] +
                        p[i + BUF_STRIDE + 1] + IINFO_RND2(info)) >> 2;
            } else {
                p[i] = (p[i] + p[i + (x ? 1 : BUF_STRIDE)] +
                        IINFO_RND1(info)) >> 1;
            }
        }
    }
}

static void mc_run_block(JZ4750MCState *s)
{
    uint32_t info = s->regs[MC_BINFO];
    int w = BINFO_W(info), h = BINFO_H(info);
    uint32_t ref_stride = extract32(s->regs[MC_STRD], 0, 16);
    uint32_t cur_stride = extract32(s->regs[MC_STRD], 16, 16);
    int extra_w = !!IINFO_X(s->regs[MC_IINFO]);
    int extra_h = !!IINFO_Y(s->regs[MC_IINFO]);
    uint8_t buf[(BLK_MAX + 1) * BUF_STRIDE] = { 0 };
    int i, j;

    for (j = 0; j < h + extra_h; j++) {
        address_space_read(&address_space_memory,
                           s->regs[MC_REF] + (hwaddr)j * ref_stride,
                           MEMTXATTRS_UNSPECIFIED, buf + j * BUF_STRIDE,
                           w + extra_w);
    }

    switch (BINFO_FMT(info)) {
    case FMT_MPEG_HPEL:
        mc_hpel(s, buf, w, h);
        break;
    case FMT_MPEG_QPEL:
        mc_qpel(s, buf, w, h);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "jz4750-mc: block info 0x%x\n", info);
        break;
    }

    for (j = 0; j < h; j++) {
        uint8_t *p = buf + j * BUF_STRIDE;

        if (info & BINFO_AVG) {
            uint8_t line[BLK_MAX];

            address_space_read(&address_space_memory, s->regs[MC_AVG] +
                               (hwaddr)j * extract32(s->regs[MC_ASTRD], 0, 16),
                               MEMTXATTRS_UNSPECIFIED, line, w);
            for (i = 0; i < w; i++) {
                p[i] = (p[i] + line[i] + 1) >> 1;
            }
        }
        address_space_write(&address_space_memory,
                            s->regs[MC_CUR] + (hwaddr)j * cur_stride,
                            MEMTXATTRS_UNSPECIFIED, p, w);
    }
}

static void mc_run_chain(JZ4750MCState *s)
{
    hwaddr addr = s->regs[MC_DHA];
    uint32_t desc[1 + 2 * 0xff];
    int n, i, pairs;

    for (n = 0; n < DESC_MAX; n++) {
        address_space_read(&address_space_memory, addr,
                           MEMTXATTRS_UNSPECIFIED, desc, 4);
        pairs = DESC_PAIRS(le32_to_cpu(desc[0]));
        address_space_read(&address_space_memory, addr + 4,
                           MEMTXATTRS_UNSPECIFIED, &desc[1], pairs * 8);
        for (i = 0; i < pairs; i++) {
            uint32_t reg = le32_to_cpu(desc[1 + 2 * i]) / 4;
            uint32_t val = le32_to_cpu(desc[2 + 2 * i]);

            if (reg == MC_STAT) {
                mc_run_block(s);
            } else if (reg < MC_DHA) {
                s->regs[reg] = val;
            } else {
                qemu_log_mask(LOG_GUEST_ERROR, "jz4750-mc: descriptor writes "
                              "register 0x%x\n", reg * 4);
            }
        }
        if (!(le32_to_cpu(desc[0]) & DESC_LINK)) {
            return;
        }
        addr += 4 + pairs * 8;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "jz4750-mc: endless descriptor chain\n");
}

static uint64_t jz4750_mc_read(void *opaque, hwaddr addr, unsigned size)
{
    JZ4750MCState *s = opaque;

    if (addr / 4 >= JZ4750_MC_NREGS) {
        qemu_log_mask(LOG_GUEST_ERROR, "jz4750-mc: read from unknown offset "
                      "0x%" HWADDR_PRIx "\n", addr);
        return 0;
    }
    return s->regs[addr / 4];
}

static void jz4750_mc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    JZ4750MCState *s = opaque;

    switch (addr / 4) {
    case MC_DCS:
        if (val & 1) {
            mc_run_chain(s);
            s->regs[MC_STAT] = STAT_BLK_END | STAT_LK_END;
        }
        break;
    case MC_CTRL ... MC_DHA:
        s->regs[addr / 4] = val;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "jz4750-mc: write to unknown offset "
                      "0x%" HWADDR_PRIx "\n", addr);
        break;
    }
}

static const MemoryRegionOps jz4750_mc_ops = {
    .read = jz4750_mc_read,
    .write = jz4750_mc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void jz4750_mc_reset(DeviceState *dev)
{
    JZ4750MCState *s = JZ4750_MC(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void jz4750_mc_init(Object *obj)
{
    JZ4750MCState *s = JZ4750_MC(obj);

    memory_region_init_io(&s->iomem, obj, &jz4750_mc_ops, s, TYPE_JZ4750_MC,
                          JZ4750_MC_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_jz4750_mc = {
    .name = TYPE_JZ4750_MC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, JZ4750MCState, JZ4750_MC_NREGS),
        VMSTATE_END_OF_LIST()
    }
};

static void jz4750_mc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Ingenic JZ4750 motion compensation unit";
    dc->vmsd = &vmstate_jz4750_mc;
    device_class_set_legacy_reset(dc, jz4750_mc_reset);
}

static const TypeInfo jz4750_mc_info = {
    .name = TYPE_JZ4750_MC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(JZ4750MCState),
    .instance_init = jz4750_mc_init,
    .class_init = jz4750_mc_class_init,
};

static void jz4750_mc_register_types(void)
{
    type_register_static(&jz4750_mc_info);
}

type_init(jz4750_mc_register_types)
