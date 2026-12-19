/*
 * Ingenic JZ4740 IPU (Image Process Unit)
 *
 * Post-processing engine of the JZ4740 SoC: reads a planar YUV/YCbCr
 * frame from memory, optionally resizes it (separate horizontal and
 * vertical coefficient look-up tables), converts it to RGB555/565/888
 * and writes it back to memory, usually straight into the LCD
 * framebuffer. Software (e.g. the Noah vendor MPlayer, which maps the
 * registers through /dev/mem) programs the frame and sets IPU_EN; the
 * unit then runs until it sets IPU_STATUS.OUT_END.
 *
 * Reference: JZ4740 Programming Manual, chapter 12 "Image Process Unit".
 *
 * The model processes the frame synchronously when IPU_EN goes from 0 to
 * 1. Resizing follows the LUT semantics of the manual: each entry k has a
 * weight W_k (1/128 units), IN_EN (advance the source by one pixel before
 * this step) and OUT_EN (emit W_k * P[i] + (1 - W_k) * P[i + 1]); the
 * table is cycled until the output line/column is complete. Chroma
 * planes are upsampled to luma resolution by replication before the
 * resize; CSC uses the C0..C4 coefficients and the X0 offset (0 for YUV,
 * 16 for YCbCr) of the manual's equations.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/display/jz4740_ipu.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/* register offsets */
#define IPU_CONTROL         0x00
#define IPU_STATUS          0x04
#define IPU_D_FMT           0x08
#define IPU_Y_ADDR          0x0c
#define IPU_U_ADDR          0x10
#define IPU_V_ADDR          0x14
#define IPU_IN_FM_GS        0x18
#define IPU_Y_STRIDE        0x1c
#define IPU_UV_STRIDE       0x20
#define IPU_OUT_ADDR        0x24
#define IPU_OUT_GS          0x28
#define IPU_OUT_STRIDE      0x2c
#define IPU_RSZ_COEF_INDEX  0x30
#define IPU_CSC_C0_COEF     0x34
#define IPU_CSC_C4_COEF     0x44
#define IPU_HRSZ_COEF_LUT   0x48
#define IPU_VRSZ_COEF_LUT   0x98
#define IPU_REG_END         0xe8

/* IPU_CONTROL */
#define CTRL_IPU_EN         (1u << 0)
#define CTRL_RSZ_EN         (1u << 1)
#define CTRL_FM_IRQ_EN      (1u << 2)
#define CTRL_IPU_RST        (1u << 3)
#define CTRL_H_SCALE        (1u << 8)
#define CTRL_V_SCALE        (1u << 9)
#define CTRL_RW_MASK        (CTRL_IPU_EN | CTRL_RSZ_EN | CTRL_FM_IRQ_EN | \
                             CTRL_H_SCALE | CTRL_V_SCALE)

/* IPU_STATUS */
#define STATUS_OUT_END      (1u << 0)

/* LUT entry */
#define LUT_OUT_EN          (1u << 0)
#define LUT_IN_EN           (1u << 1)
#define LUT_W_COEF(e)       (((e) >> 2) & 0xff)
#define LUT_MASK            0x3ff

/* output formats (D_FMT.OUT_FMT) */
enum { OUT_RGB555, OUT_RGB565, OUT_RGB888 };

/* source pixel position and weight of one output sample */
typedef struct IPUTap {
    int idx;
    int w;      /* weight of P[idx], 1/128 units; P[idx + 1] gets 128 - w */
} IPUTap;

static void jz4740_ipu_update_irq(JZ4740IPUState *s)
{
    qemu_set_irq(s->irq, (s->ctrl & CTRL_FM_IRQ_EN) &&
                         (s->status & STATUS_OUT_END));
}

static void jz4740_ipu_reset_regs(JZ4740IPUState *s)
{
    s->ctrl = 0;
    s->status = 0;
    s->d_fmt = 0;
    s->y_addr = s->u_addr = s->v_addr = 0;
    s->in_fm_gs = 0;
    s->y_stride = s->uv_stride = 0;
    s->out_addr = s->out_gs = s->out_stride = 0;
    s->rsz_coef_index = 0;
    memset(s->csc_coef, 0, sizeof(s->csc_coef));
    memset(s->hlut, 0, sizeof(s->hlut));
    memset(s->vlut, 0, sizeof(s->vlut));
}

/*
 * Walk a resize LUT (@n entries, cycled) and record, for each of the
 * @out_len output samples, the source pair and weight. Returns false if
 * the table can never produce a sample.
 */
static bool jz4740_ipu_build_taps(const uint32_t *lut, int n, int in_len,
                                  int out_len, IPUTap *taps)
{
    int i = -1, k = 0, o = 0;
    long steps = 0, max_steps = (long)(in_len + out_len + 1) * n;
    bool any_out = false;

    for (k = 0; k < n; k++) {
        any_out |= lut[k] & LUT_OUT_EN;
    }
    if (!any_out) {
        return false;
    }

    k = 0;
    while (o < out_len && steps++ < max_steps) {
        uint32_t e = lut[k];

        k = (k + 1) % n;
        if (e & LUT_IN_EN) {
            i++;
        }
        if (e & LUT_OUT_EN) {
            taps[o].idx = MIN(MAX(i, 0), in_len - 1);
            taps[o].w = LUT_W_COEF(e);
            o++;
        }
    }
    for (; o < out_len; o++) {
        taps[o] = o ? taps[o - 1] : (IPUTap){ 0, 128 };
    }
    return true;
}

static void jz4740_ipu_identity_taps(int in_len, int out_len, IPUTap *taps)
{
    for (int o = 0; o < out_len; o++) {
        taps[o].idx = MIN(o, in_len - 1);
        taps[o].w = 128;
    }
}

static inline uint8_t jz4740_ipu_blend(int a, int b, int w)
{
    int v = (a * w + b * (128 - w) + 64) >> 7;

    return MIN(MAX(v, 0), 255);
}

static inline int jz4740_ipu_clamp8(int v)
{
    return MIN(MAX(v, 0), 255);
}

/* read @rows lines of @width bytes, @stride apart, from guest memory */
static uint8_t *jz4740_ipu_read_plane(hwaddr addr, int width, int rows,
                                      int stride)
{
    uint8_t *buf = g_malloc((size_t)width * rows);

    for (int y = 0; y < rows; y++) {
        address_space_read(&address_space_memory, addr + (hwaddr)y * stride,
                           MEMTXATTRS_UNSPECIFIED, buf + (size_t)y * width,
                           width);
    }
    return buf;
}

static void jz4740_ipu_run(JZ4740IPUState *s)
{
    /* chroma subsampling (x, y) per IN_FMT: 4:2:0, 4:2:2, 4:4:4, 4:1:1 */
    static const int sub_x[4] = { 2, 2, 1, 4 };
    static const int sub_y[4] = { 2, 1, 1, 1 };
    int in_fmt = s->d_fmt & 7;
    int out_fmt = (s->d_fmt >> 16) & 3;
    int iw = (s->in_fm_gs >> 16) & 0x7ff;
    int ih = s->in_fm_gs & 0x7ff;
    int sx = sub_x[in_fmt & 3], sy = sub_y[in_fmt & 3];
    int cw = DIV_ROUND_UP(iw, sx), ch = DIV_ROUND_UP(ih, sy);
    int ys = s->y_stride & 0xfff;
    int us = (s->uv_stride >> 16) & 0xfff;
    int vs = s->uv_stride & 0xfff;
    int obpp = out_fmt == OUT_RGB888 ? 4 : 2;
    int ow = ((s->out_gs >> 16) & 0x3fff) / obpp;
    int oh = s->out_gs & 0x3fff;
    int os = s->out_stride & 0xffff;
    int x0 = in_fmt >= 4 ? 16 : 0;
    int c0 = s->csc_coef[0], c1 = s->csc_coef[1], c2 = s->csc_coef[2];
    int c3 = s->csc_coef[3], c4 = s->csc_coef[4];
    uint8_t *py, *pu, *pv, *hy, *hu, *hv, *line;
    IPUTap *ht, *vt;

    if (out_fmt > OUT_RGB888) {
        qemu_log_mask(LOG_GUEST_ERROR, "jz4740-ipu: reserved OUT_FMT 3\n");
        return;
    }
    if (!iw || !ih || !ow || !oh) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: empty frame (in %dx%d, out %dx%d)\n",
                      iw, ih, ow, oh);
        return;
    }

    ht = g_new(IPUTap, ow);
    vt = g_new(IPUTap, oh);
    if (s->ctrl & CTRL_RSZ_EN) {
        int hn = ((s->rsz_coef_index >> 16) & 0x1f) + 1;
        int vn = (s->rsz_coef_index & 0x1f) + 1;

        if (hn > JZ4740_IPU_LUT_SIZE || vn > JZ4740_IPU_LUT_SIZE ||
            !jz4740_ipu_build_taps(s->hlut, hn, iw, ow, ht) ||
            !jz4740_ipu_build_taps(s->vlut, vn, ih, oh, vt)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "jz4740-ipu: invalid resize LUT (index 0x%x)\n",
                          s->rsz_coef_index);
            g_free(ht);
            g_free(vt);
            return;
        }
    } else {
        /* no resize: the output frame takes the input pixels 1:1 */
        jz4740_ipu_identity_taps(iw, ow, ht);
        jz4740_ipu_identity_taps(ih, oh, vt);
    }

    py = jz4740_ipu_read_plane(s->y_addr, iw, ih, ys);
    pu = jz4740_ipu_read_plane(s->u_addr, cw, ch, us);
    pv = jz4740_ipu_read_plane(s->v_addr, cw, ch, vs);

    /* horizontal pass at luma resolution, for every source line */
    hy = g_malloc((size_t)ow * ih);
    hu = g_malloc((size_t)ow * ih);
    hv = g_malloc((size_t)ow * ih);
    for (int y = 0; y < ih; y++) {
        const uint8_t *ry = py + (size_t)y * iw;
        const uint8_t *ru = pu + (size_t)MIN(y / sy, ch - 1) * cw;
        const uint8_t *rv = pv + (size_t)MIN(y / sy, ch - 1) * cw;

        for (int x = 0; x < ow; x++) {
            int a = ht[x].idx, b = MIN(a + 1, iw - 1), w = ht[x].w;
            int ca = MIN(a / sx, cw - 1), cb = MIN(b / sx, cw - 1);
            size_t o = (size_t)y * ow + x;

            hy[o] = jz4740_ipu_blend(ry[a], ry[b], w);
            hu[o] = jz4740_ipu_blend(ru[ca], ru[cb], w);
            hv[o] = jz4740_ipu_blend(rv[ca], rv[cb], w);
        }
    }

    /* vertical pass, CSC and output */
    line = g_malloc((size_t)ow * obpp);
    for (int y = 0; y < oh; y++) {
        int a = vt[y].idx, b = MIN(a + 1, ih - 1), w = vt[y].w;
        const uint8_t *ya = hy + (size_t)a * ow, *yb = hy + (size_t)b * ow;
        const uint8_t *ua = hu + (size_t)a * ow, *ub = hu + (size_t)b * ow;
        const uint8_t *va = hv + (size_t)a * ow, *vb = hv + (size_t)b * ow;

        for (int x = 0; x < ow; x++) {
            int yy = jz4740_ipu_blend(ya[x], yb[x], w) - x0;
            int u = jz4740_ipu_blend(ua[x], ub[x], w) - 128;
            int v = jz4740_ipu_blend(va[x], vb[x], w) - 128;
            int r = jz4740_ipu_clamp8((c0 * yy + c1 * v + 512) >> 10);
            int g = jz4740_ipu_clamp8((c0 * yy - c2 * u - c3 * v + 512) >> 10);
            int bl = jz4740_ipu_clamp8((c0 * yy + c4 * u + 512) >> 10);

            switch (out_fmt) {
            case OUT_RGB888:
                stl_le_p(line + x * 4, (r << 16) | (g << 8) | bl);
                break;
            case OUT_RGB565:
                stw_le_p(line + x * 2,
                         ((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3));
                break;
            default:
                stw_le_p(line + x * 2,
                         ((r >> 3) << 10) | ((g >> 3) << 5) | (bl >> 3));
                break;
            }
        }
        address_space_write(&address_space_memory,
                            s->out_addr + (hwaddr)y * os,
                            MEMTXATTRS_UNSPECIFIED, line, (hwaddr)ow * obpp);
    }

    g_free(line);
    g_free(hy);
    g_free(hu);
    g_free(hv);
    g_free(py);
    g_free(pu);
    g_free(pv);
    g_free(ht);
    g_free(vt);
}

static uint64_t jz4740_ipu_read(void *opaque, hwaddr addr, unsigned size)
{
    JZ4740IPUState *s = opaque;

    switch (addr) {
    case IPU_CONTROL:
        return s->ctrl;
    case IPU_STATUS:
        return s->status;
    case IPU_D_FMT:
        return s->d_fmt;
    case IPU_Y_ADDR:
        return s->y_addr;
    case IPU_U_ADDR:
        return s->u_addr;
    case IPU_V_ADDR:
        return s->v_addr;
    case IPU_IN_FM_GS:
        return s->in_fm_gs;
    case IPU_Y_STRIDE:
        return s->y_stride;
    case IPU_UV_STRIDE:
        return s->uv_stride;
    case IPU_OUT_ADDR:
        return s->out_addr;
    case IPU_OUT_GS:
        return s->out_gs;
    case IPU_OUT_STRIDE:
        return s->out_stride;
    case IPU_RSZ_COEF_INDEX:
        return s->rsz_coef_index;
    case IPU_CSC_C0_COEF ... IPU_CSC_C4_COEF:
        return s->csc_coef[(addr - IPU_CSC_C0_COEF) / 4];
    case IPU_HRSZ_COEF_LUT ... IPU_VRSZ_COEF_LUT - 4:
        return s->hlut[(addr - IPU_HRSZ_COEF_LUT) / 4];
    case IPU_VRSZ_COEF_LUT ... IPU_REG_END - 4:
        return s->vlut[(addr - IPU_VRSZ_COEF_LUT) / 4];
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: read from unknown offset 0x%" HWADDR_PRIx
                      "\n", addr);
        return 0;
    }
}

static void jz4740_ipu_write(void *opaque, hwaddr addr, uint64_t val64,
                             unsigned size)
{
    JZ4740IPUState *s = opaque;
    uint32_t val = val64;

    switch (addr) {
    case IPU_CONTROL: {
        uint32_t old = s->ctrl;

        if (val & CTRL_IPU_RST) {
            /*
             * IPU_RST resets the unit's internal state (control and
             * status); the frame, format, LUT and CSC registers keep the
             * values software programmed. The vendor libAbstractLayer
             * scaler (NP6800 eye-exercise movies) writes Y/U/V and then
             * issues IPU_RST before the rest of its setup, and a full
             * register reset here left the source planes at address 0.
             */
            s->ctrl = 0;
            s->status = 0;
            break;
        }
        s->ctrl = val & CTRL_RW_MASK;
        if (!(old & CTRL_IPU_EN) && (s->ctrl & CTRL_IPU_EN) &&
            !(s->status & STATUS_OUT_END)) {
            jz4740_ipu_run(s);
            s->status |= STATUS_OUT_END;
        }
        break;
    }
    case IPU_STATUS:
        /* software can only clear OUT_END */
        s->status &= val | ~STATUS_OUT_END;
        break;
    case IPU_D_FMT:
        s->d_fmt = val & 0x30007;
        break;
    case IPU_Y_ADDR:
        s->y_addr = val;
        break;
    case IPU_U_ADDR:
        s->u_addr = val;
        break;
    case IPU_V_ADDR:
        s->v_addr = val;
        break;
    case IPU_IN_FM_GS:
        s->in_fm_gs = val & 0x07ff07ff;
        break;
    case IPU_Y_STRIDE:
        s->y_stride = val & 0xfff;
        break;
    case IPU_UV_STRIDE:
        s->uv_stride = val & 0x0fff0fff;
        break;
    case IPU_OUT_ADDR:
        s->out_addr = val;
        break;
    case IPU_OUT_GS:
        s->out_gs = val & 0x3fff3fff;
        break;
    case IPU_OUT_STRIDE:
        s->out_stride = val & 0xffff;
        break;
    case IPU_RSZ_COEF_INDEX:
        s->rsz_coef_index = val & 0x001f001f;
        break;
    case IPU_CSC_C0_COEF ... IPU_CSC_C4_COEF:
        s->csc_coef[(addr - IPU_CSC_C0_COEF) / 4] = val & 0xfff;
        break;
    case IPU_HRSZ_COEF_LUT ... IPU_VRSZ_COEF_LUT - 4:
        s->hlut[(addr - IPU_HRSZ_COEF_LUT) / 4] = val & LUT_MASK;
        break;
    case IPU_VRSZ_COEF_LUT ... IPU_REG_END - 4:
        s->vlut[(addr - IPU_VRSZ_COEF_LUT) / 4] = val & LUT_MASK;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: write to unknown offset 0x%" HWADDR_PRIx
                      "\n", addr);
        return;
    }
    jz4740_ipu_update_irq(s);
}

static const MemoryRegionOps jz4740_ipu_ops = {
    .read = jz4740_ipu_read,
    .write = jz4740_ipu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void jz4740_ipu_reset(DeviceState *dev)
{
    JZ4740IPUState *s = JZ4740_IPU(dev);

    jz4740_ipu_reset_regs(s);
    jz4740_ipu_update_irq(s);
}

static void jz4740_ipu_init(Object *obj)
{
    JZ4740IPUState *s = JZ4740_IPU(obj);

    memory_region_init_io(&s->iomem, obj, &jz4740_ipu_ops, s,
                          TYPE_JZ4740_IPU, JZ4740_IPU_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_jz4740_ipu = {
    .name = TYPE_JZ4740_IPU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, JZ4740IPUState),
        VMSTATE_UINT32(status, JZ4740IPUState),
        VMSTATE_UINT32(d_fmt, JZ4740IPUState),
        VMSTATE_UINT32(y_addr, JZ4740IPUState),
        VMSTATE_UINT32(u_addr, JZ4740IPUState),
        VMSTATE_UINT32(v_addr, JZ4740IPUState),
        VMSTATE_UINT32(in_fm_gs, JZ4740IPUState),
        VMSTATE_UINT32(y_stride, JZ4740IPUState),
        VMSTATE_UINT32(uv_stride, JZ4740IPUState),
        VMSTATE_UINT32(out_addr, JZ4740IPUState),
        VMSTATE_UINT32(out_gs, JZ4740IPUState),
        VMSTATE_UINT32(out_stride, JZ4740IPUState),
        VMSTATE_UINT32(rsz_coef_index, JZ4740IPUState),
        VMSTATE_UINT32_ARRAY(csc_coef, JZ4740IPUState, 5),
        VMSTATE_UINT32_ARRAY(hlut, JZ4740IPUState, JZ4740_IPU_LUT_SIZE),
        VMSTATE_UINT32_ARRAY(vlut, JZ4740IPUState, JZ4740_IPU_LUT_SIZE),
        VMSTATE_END_OF_LIST()
    },
};

static void jz4740_ipu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Ingenic JZ4740 Image Process Unit";
    dc->vmsd = &vmstate_jz4740_ipu;
    device_class_set_legacy_reset(dc, jz4740_ipu_reset);
}

static const TypeInfo jz4740_ipu_info = {
    .name          = TYPE_JZ4740_IPU,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(JZ4740IPUState),
    .instance_init = jz4740_ipu_init,
    .class_init    = jz4740_ipu_class_init,
};

static void jz4740_ipu_register_types(void)
{
    type_register_static(&jz4740_ipu_info);
}

type_init(jz4740_ipu_register_types)
