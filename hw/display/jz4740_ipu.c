/*
 * Ingenic JZ4740 / JZ4750 IPU (Image Process Unit)
 *
 * Post-processing engine of the JZ47xx SoCs: reads a planar YUV/YCbCr
 * frame from memory, optionally resizes it (separate horizontal and
 * vertical coefficient look-up tables), converts it to RGB555/565/888
 * and writes it back to memory, usually straight into the LCD
 * framebuffer. Software (e.g. the Noah vendor MPlayer, which maps the
 * registers through /dev/mem) programs the frame and starts the unit;
 * it then runs until it sets IPU_STATUS.OUT_END.
 *
 * References: JZ4740 Programming Manual, chapter 12 "Image Process
 * Unit"; JZ4750 Programming Manual, chapter 18 "Image Process Unit".
 *
 * Two register layouts, selected with the "jz4750" property:
 *
 * JZ4740: IPU_CONTROL has IPU_EN/RSZ_EN/FM_IRQ_EN/IPU_RST; the frame is
 * processed when IPU_EN goes from 0 to 1. D_FMT.IN_FMT is 3 bits (bit 2
 * selects YCbCr, luma offset X0 = 16), OUT_FMT is at 17:16. The LUTs are
 * register arrays (HRSZ at 0x48, VRSZ at 0x98) with 1/128 weights.
 *
 * JZ4750: IPU_CONTROL has CHIP_EN, IPU_RUN, HRSZ_EN, VRSZ_EN, CSC_EN,
 * FM_IRQ_EN and IPU_RST (bit 6, resets every register but CHIP_EN);
 * writing IPU_RUN with CHIP_EN set processes the frame. D_FMT has
 * IN_FMT at 1:0, OUT_FMT at 20:19 and the output component order
 * RGB_OUT_OFT at 23:21. Each LUT is a single write port (0x48, 0x4c):
 * START (bit 12) clears the table and each later write appends an entry
 * with a 10-bit, 1/512 weight. CSC is optional (CSC_EN); with it off
 * the three planes are taken as R, G, B. The luma/chroma offsets come
 * from CSC_OFSET_PARA (0x50).
 *
 * The model processes the frame synchronously. Resizing follows the LUT
 * semantics of both manuals: each entry k has a weight W_k, IN_EN
 * (advance the source by one pixel before this step) and OUT_EN (emit
 * W_k * P[i] + (1 - W_k) * P[i + 1]); the table is cycled until the
 * output line/column is complete. Chroma planes are upsampled to luma
 * resolution by replication before the resize.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/display/jz4740_ipu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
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
/* JZ4740 */
#define IPU_HRSZ_COEF_LUT   0x48
#define IPU_VRSZ_COEF_LUT   0x98
#define IPU_REG_END         0xe8
/* JZ4750 */
#define IPU50_HRSZ_LUT      0x48
#define IPU50_VRSZ_LUT      0x4c
#define IPU50_CSC_OFSET     0x50
#define IPU50_Y_PHY_T_ADDR  0x54
#define IPU50_OUT_PHY_T_ADDR 0x60

/* JZ4740 IPU_CONTROL */
#define CTRL_IPU_EN         (1u << 0)
#define CTRL_RSZ_EN         (1u << 1)
#define CTRL_FM_IRQ_EN      (1u << 2)
#define CTRL_IPU_RST        (1u << 3)
#define CTRL_H_SCALE        (1u << 8)
#define CTRL_V_SCALE        (1u << 9)
#define CTRL_RW_MASK        (CTRL_IPU_EN | CTRL_RSZ_EN | CTRL_FM_IRQ_EN | \
                             CTRL_H_SCALE | CTRL_V_SCALE)

/* JZ4750 IPU_CONTROL */
#define CTRL50_CHIP_EN      (1u << 0)
#define CTRL50_RUN          (1u << 1)
#define CTRL50_HRSZ_EN      (1u << 2)
#define CTRL50_VRSZ_EN      (1u << 3)
#define CTRL50_CSC_EN       (1u << 4)
#define CTRL50_FM_IRQ_EN    (1u << 5)
#define CTRL50_IPU_RST      (1u << 6)
#define CTRL50_LCDC_SEL     (1u << 11)
#define CTRL50_SPAGE_MAP    (1u << 12)
#define CTRL50_DPAGE_MAP    (1u << 13)
#define CTRL50_DISP_SEL     (1u << 14)
/* RW bits: 5:0 and 17:8; RUN self-clears (the frame completes at once) */
#define CTRL50_RW_MASK      (0x3ff3fu & ~CTRL50_RUN)

/* IPU_STATUS */
#define STATUS_OUT_END      (1u << 0)

/* LUT entry */
#define LUT_OUT_EN          (1u << 0)
#define LUT_IN_EN           (1u << 1)
#define LUT_MASK            0x3ff
#define LUT50_START         (1u << 12)
#define LUT50_MASK          0xfff

/* output formats (D_FMT.OUT_FMT) */
enum { OUT_RGB555, OUT_RGB565, OUT_RGB888, OUT_YUV422 };

/* tap weights are in 1/512 units (JZ4750 precision) */
#define W_ONE               512

/* source pixel position and weight of one output sample */
typedef struct IPUTap {
    int idx;
    int w;      /* weight of P[idx]; P[idx + 1] gets W_ONE - w */
} IPUTap;

/* one frame's parameters, decoded from either register layout */
typedef struct IPUFrame {
    int in_fmt;             /* 0 4:2:0, 1 4:2:2, 2 4:4:4, 3 4:1:1 */
    int out_fmt;
    int iw, ih, ys, us, vs;
    int ow, oh, os;         /* output width/height in pixels, stride */
    bool hrsz, vrsz;
    int hn, vn;             /* LUT lengths */
    bool w10;               /* 10-bit 1/512 LUT weights (else 8-bit 1/128) */
    bool csc;               /* YUV->RGB; off: planes are R, G, B */
    int luma_of, chroma_of;
    int rgb_oft;            /* output component order, D_FMT.RGB_OUT_OFT */
    bool rgb888_hi;         /* RGB888 pixel in the high 24 bits */
} IPUFrame;

static void jz4740_ipu_update_irq(JZ4740IPUState *s)
{
    uint32_t irq_en = s->jz4750 ? CTRL50_FM_IRQ_EN : CTRL_FM_IRQ_EN;

    qemu_set_irq(s->irq, (s->ctrl & irq_en) && (s->status & STATUS_OUT_END));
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
    s->hlut_pos = s->vlut_pos = 0;
    s->csc_ofset = 0;
    memset(s->phy_t_addr, 0, sizeof(s->phy_t_addr));
}

/*
 * Walk a resize LUT (@n entries, cycled) and record, for each of the
 * @out_len output samples, the source pair and weight. Returns false if
 * the table can never produce a sample.
 */
static bool jz4740_ipu_build_taps(const uint32_t *lut, int n, bool w10,
                                  int in_len, int out_len, IPUTap *taps)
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
            taps[o].w = w10 ? MIN((e >> 2) & 0x3ff, W_ONE)
                            : ((e >> 2) & 0xff) * (W_ONE / 128);
            o++;
        }
    }
    for (; o < out_len; o++) {
        taps[o] = o ? taps[o - 1] : (IPUTap){ 0, W_ONE };
    }
    return true;
}

static void jz4740_ipu_identity_taps(int in_len, int out_len, IPUTap *taps)
{
    for (int o = 0; o < out_len; o++) {
        taps[o].idx = MIN(o, in_len - 1);
        taps[o].w = W_ONE;
    }
}

static inline int jz4740_ipu_clamp8(int v)
{
    return MIN(MAX(v, 0), 255);
}

static inline uint8_t jz4740_ipu_blend(int a, int b, int w)
{
    /* w can exceed W_ONE with the JZ4740's 8-bit weights */
    return jz4740_ipu_clamp8((a * w + b * (W_ONE - w) + W_ONE / 2) >> 9);
}

/* horizontal pass over the lines of a plane subsampled by @sub */
static void jz4740_ipu_hscale(uint8_t *dst, const uint8_t *src, int in_len,
                              int sub, int rows, const IPUTap *taps,
                              int out_len)
{
    int width = DIV_ROUND_UP(in_len, sub);
    g_autofree int *a = g_new(int, out_len), *b = g_new(int, out_len);

    for (int x = 0; x < out_len; x++) {
        a[x] = MIN(taps[x].idx / sub, width - 1);
        b[x] = MIN(MIN(taps[x].idx + 1, in_len - 1) / sub, width - 1);
    }
    for (int y = 0; y < rows; y++, src += width, dst += out_len) {
        for (int x = 0; x < out_len; x++) {
            dst[x] = jz4740_ipu_blend(src[a[x]], src[b[x]], taps[x].w);
        }
    }
}

/* vertical pass: the blend of lines @a and @b, in @buf if not just @a */
static const uint8_t *jz4740_ipu_vscale(uint8_t *buf, const uint8_t *a,
                                        const uint8_t *b, int w, int len)
{
    if (w == W_ONE || a == b) {
        return a;
    }
    for (int x = 0; x < len; x++) {
        buf[x] = jz4740_ipu_blend(a[x], b[x], w);
    }
    return buf;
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

static void jz4740_ipu_run(JZ4740IPUState *s, const IPUFrame *f)
{
    /* chroma subsampling (x, y) per IN_FMT: 4:2:0, 4:2:2, 4:4:4, 4:1:1 */
    static const int sub_x[4] = { 2, 2, 1, 4 };
    static const int sub_y[4] = { 2, 1, 1, 1 };
    /* component (0 R, 1 G, 2 B) in the high, middle, low field */
    static const uint8_t oft_order[6][3] = {
        { 0, 1, 2 }, { 0, 2, 1 }, { 1, 2, 0 },
        { 1, 0, 2 }, { 2, 0, 1 }, { 2, 1, 0 },
    };
    int iw = f->iw, ih = f->ih, ow = f->ow, oh = f->oh;
    int sx = sub_x[f->in_fmt], sy = sub_y[f->in_fmt];
    int cw = DIV_ROUND_UP(iw, sx), ch = DIV_ROUND_UP(ih, sy);
    int obpp = f->out_fmt == OUT_RGB888 ? 4 : 2;
    int c0 = s->csc_coef[0], c1 = s->csc_coef[1], c2 = s->csc_coef[2];
    int c3 = s->csc_coef[3], c4 = s->csc_coef[4];
    int ty[256], trv[256], tgu[256], tgv[256], tbu[256];
    const uint8_t *ord;
    uint8_t *py, *pu, *pv, *hy, *hu, *hv, *vbuf, *line;
    IPUTap *ht, *vt;

    if (f->out_fmt == OUT_YUV422) {
        qemu_log_mask(LOG_UNIMP, "jz4740-ipu: YUV422 output\n");
        return;
    }
    if (f->rgb_oft > 5) {
        qemu_log_mask(LOG_GUEST_ERROR, "jz4740-ipu: reserved RGB_OUT_OFT %d\n",
                      f->rgb_oft);
        return;
    }
    ord = oft_order[f->rgb_oft];
    if (!iw || !ih || !ow || !oh) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: empty frame (in %dx%d, out %dx%d)\n",
                      iw, ih, ow, oh);
        return;
    }

    ht = g_new(IPUTap, ow);
    vt = g_new(IPUTap, oh);
    if ((f->hrsz && (f->hn > JZ4750_IPU_LUT_SIZE ||
                     !jz4740_ipu_build_taps(s->hlut, f->hn, f->w10,
                                            iw, ow, ht))) ||
        (f->vrsz && (f->vn > JZ4750_IPU_LUT_SIZE ||
                     !jz4740_ipu_build_taps(s->vlut, f->vn, f->w10,
                                            ih, oh, vt)))) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: invalid resize LUT (index 0x%x)\n",
                      s->rsz_coef_index);
        g_free(ht);
        g_free(vt);
        return;
    }
    /* no resize in a direction: the output takes the input pixels 1:1 */
    if (!f->hrsz) {
        jz4740_ipu_identity_taps(iw, ow, ht);
    }
    if (!f->vrsz) {
        jz4740_ipu_identity_taps(ih, oh, vt);
    }

    py = jz4740_ipu_read_plane(s->y_addr, iw, ih, f->ys);
    pu = jz4740_ipu_read_plane(s->u_addr, cw, ch, f->us);
    pv = jz4740_ipu_read_plane(s->v_addr, cw, ch, f->vs);

    /* horizontal pass, for every source line of each plane */
    hy = g_malloc((size_t)ow * ih);
    hu = g_malloc((size_t)ow * ch);
    hv = g_malloc((size_t)ow * ch);
    jz4740_ipu_hscale(hy, py, iw, 1, ih, ht, ow);
    jz4740_ipu_hscale(hu, pu, iw, sx, ch, ht, ow);
    jz4740_ipu_hscale(hv, pv, iw, sx, ch, ht, ow);

    if (f->csc) {
        for (int i = 0; i < 256; i++) {
            ty[i] = c0 * (i - f->luma_of) + 512;
            trv[i] = c1 * (i - f->chroma_of);
            tgu[i] = c2 * (i - f->chroma_of);
            tgv[i] = c3 * (i - f->chroma_of);
            tbu[i] = c4 * (i - f->chroma_of);
        }
    }

    /* vertical pass, CSC and output */
    line = g_malloc((size_t)ow * obpp);
    vbuf = g_malloc((size_t)ow * 6);
    for (int y = 0; y < oh; y++) {
        int a = vt[y].idx, b = MIN(a + 1, ih - 1), w = vt[y].w;
        size_t ca = (size_t)MIN(a / sy, ch - 1) * ow;
        size_t cb = (size_t)MIN(b / sy, ch - 1) * ow;
        /* the output components, and those in the high, middle, low field */
        const uint8_t *c[3];
        const uint8_t *hi, *mid, *lo;

        c[0] = jz4740_ipu_vscale(vbuf, hy + (size_t)a * ow,
                                 hy + (size_t)b * ow, w, ow);
        c[1] = jz4740_ipu_vscale(vbuf + ow, hu + ca, hu + cb, w, ow);
        c[2] = jz4740_ipu_vscale(vbuf + ow * 2, hv + ca, hv + cb, w, ow);

        if (f->csc) {
            uint8_t *rr = vbuf + ow * 3, *rg = rr + ow, *rb = rg + ow;

            for (int x = 0; x < ow; x++) {
                int yy = ty[c[0][x]], u = c[1][x], v = c[2][x];

                rr[x] = jz4740_ipu_clamp8((yy + trv[v]) >> 10);
                rg[x] = jz4740_ipu_clamp8((yy - tgu[u] - tgv[v]) >> 10);
                rb[x] = jz4740_ipu_clamp8((yy + tbu[u]) >> 10);
            }
            c[0] = rr;
            c[1] = rg;
            c[2] = rb;
        }
        hi = c[ord[0]];
        mid = c[ord[1]];
        lo = c[ord[2]];

        switch (f->out_fmt) {
        case OUT_RGB888:
            for (int x = 0; x < ow; x++) {
                uint32_t rgb = (hi[x] << 16) | (mid[x] << 8) | lo[x];

                stl_le_p(line + x * 4, rgb << (f->rgb888_hi ? 8 : 0));
            }
            break;
        case OUT_RGB565:
            for (int x = 0; x < ow; x++) {
                stw_le_p(line + x * 2, ((hi[x] >> 3) << 11) |
                                       ((mid[x] >> 2) << 5) | (lo[x] >> 3));
            }
            break;
        default:
            for (int x = 0; x < ow; x++) {
                stw_le_p(line + x * 2, ((hi[x] >> 3) << 10) |
                                       ((mid[x] >> 3) << 5) | (lo[x] >> 3));
            }
            break;
        }
        address_space_write(&address_space_memory,
                            s->out_addr + (hwaddr)y * f->os,
                            MEMTXATTRS_UNSPECIFIED, line, (hwaddr)ow * obpp);
    }

    g_free(vbuf);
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

static void jz4740_ipu_run_jz4740(JZ4740IPUState *s)
{
    IPUFrame f = {
        .in_fmt = s->d_fmt & 3,
        .out_fmt = (s->d_fmt >> 16) & 3,
        .iw = (s->in_fm_gs >> 16) & 0x7ff,
        .ih = s->in_fm_gs & 0x7ff,
        .ys = s->y_stride & 0xfff,
        .us = (s->uv_stride >> 16) & 0xfff,
        .vs = s->uv_stride & 0xfff,
        .oh = s->out_gs & 0x3fff,
        .os = s->out_stride & 0xffff,
        .hrsz = s->ctrl & CTRL_RSZ_EN,
        .vrsz = s->ctrl & CTRL_RSZ_EN,
        .hn = ((s->rsz_coef_index >> 16) & 0x1f) + 1,
        .vn = (s->rsz_coef_index & 0x1f) + 1,
        .w10 = false,
        .csc = true,
        .luma_of = (s->d_fmt & 4) ? 16 : 0,     /* YCbCr: X0 = 16 */
        .chroma_of = 128,
    };

    if (f.out_fmt == OUT_YUV422) {
        qemu_log_mask(LOG_GUEST_ERROR, "jz4740-ipu: reserved OUT_FMT 3\n");
        return;
    }
    if (f.hrsz && (f.hn > JZ4740_IPU_LUT_SIZE || f.vn > JZ4740_IPU_LUT_SIZE)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: invalid resize LUT (index 0x%x)\n",
                      s->rsz_coef_index);
        return;
    }
    f.ow = ((s->out_gs >> 16) & 0x3fff) / (f.out_fmt == OUT_RGB888 ? 4 : 2);
    jz4740_ipu_run(s, &f);
}

static void jz4740_ipu_run_jz4750(JZ4740IPUState *s)
{
    IPUFrame f = {
        .in_fmt = s->d_fmt & 3,
        .out_fmt = (s->d_fmt >> 19) & 3,
        .iw = (s->in_fm_gs >> 16) & 0xfff,
        .ih = s->in_fm_gs & 0xfff,
        .ys = s->y_stride & 0x3fff,
        .us = (s->uv_stride >> 16) & 0x1fff,
        .vs = s->uv_stride & 0x1fff,
        .oh = s->out_gs & 0x1fff,
        .os = s->out_stride & 0xffff,
        .hrsz = s->ctrl & CTRL50_HRSZ_EN,
        .vrsz = s->ctrl & CTRL50_VRSZ_EN,
        .hn = ((s->rsz_coef_index >> 16) & 0x1f) + 1,
        .vn = (s->rsz_coef_index & 0x1f) + 1,
        .w10 = true,
        .csc = s->ctrl & CTRL50_CSC_EN,
        .luma_of = s->csc_ofset & 0xff,
        .chroma_of = (s->csc_ofset >> 16) & 0xff,
        .rgb_oft = (s->d_fmt >> 21) & 7,
        .rgb888_hi = s->d_fmt & (1u << 24),
    };

    if (s->ctrl & (CTRL50_LCDC_SEL | CTRL50_SPAGE_MAP | CTRL50_DPAGE_MAP |
                   CTRL50_DISP_SEL)) {
        qemu_log_mask(LOG_UNIMP,
                      "jz4740-ipu: JZ4750 LCDC output / page mapping / field "
                      "display (IPU_CONTROL 0x%x)\n", s->ctrl);
    }
    f.ow = ((s->out_gs >> 16) & 0x7fff) / (f.out_fmt == OUT_RGB888 ? 4 : 2);
    jz4740_ipu_run(s, &f);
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
    }

    if (s->jz4750) {
        switch (addr) {
        case IPU50_HRSZ_LUT:
        case IPU50_VRSZ_LUT:
            return 0;   /* write-only ports */
        case IPU50_CSC_OFSET:
            return s->csc_ofset;
        case IPU50_Y_PHY_T_ADDR ... IPU50_OUT_PHY_T_ADDR:
            return s->phy_t_addr[(addr - IPU50_Y_PHY_T_ADDR) / 4];
        }
    } else {
        switch (addr) {
        case IPU_HRSZ_COEF_LUT ... IPU_VRSZ_COEF_LUT - 4:
            return s->hlut[(addr - IPU_HRSZ_COEF_LUT) / 4];
        case IPU_VRSZ_COEF_LUT ... IPU_REG_END - 4:
            return s->vlut[(addr - IPU_VRSZ_COEF_LUT) / 4];
        }
    }

    qemu_log_mask(LOG_GUEST_ERROR,
                  "jz4740-ipu: read from unknown offset 0x%" HWADDR_PRIx "\n",
                  addr);
    return 0;
}

static void jz4740_ipu_write_ctrl(JZ4740IPUState *s, uint32_t val)
{
    uint32_t old = s->ctrl;

    if (!s->jz4750) {
        if (val & CTRL_IPU_RST) {
            /* resets every software visible register at once */
            jz4740_ipu_reset_regs(s);
            return;
        }
        s->ctrl = val & CTRL_RW_MASK;
        if (!(old & CTRL_IPU_EN) && (s->ctrl & CTRL_IPU_EN) &&
            !(s->status & STATUS_OUT_END)) {
            jz4740_ipu_run_jz4740(s);
            s->status |= STATUS_OUT_END;
        }
        return;
    }

    if (val & CTRL50_IPU_RST) {
        /* resets every software visible register except CHIP_EN */
        jz4740_ipu_reset_regs(s);
        s->ctrl = val & CTRL50_CHIP_EN;
        return;
    }
    s->ctrl = val & CTRL50_RW_MASK;
    if (val & CTRL50_RUN) {
        if (!(s->ctrl & CTRL50_CHIP_EN)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "jz4740-ipu: IPU_RUN with CHIP_EN clear\n");
            return;
        }
        jz4740_ipu_run_jz4750(s);
        s->status |= STATUS_OUT_END;
    }
}

/* JZ4750 LUT write port: START clears the table, then entries append */
static void jz4740_ipu_write_lut50(uint32_t *lut, uint32_t *pos, uint32_t val)
{
    if (val & LUT50_START) {
        memset(lut, 0, JZ4750_IPU_LUT_SIZE * sizeof(*lut));
        *pos = 0;
        return;
    }
    if (*pos >= JZ4750_IPU_LUT_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "jz4740-ipu: resize LUT overflow\n");
        return;
    }
    lut[(*pos)++] = val & LUT50_MASK;
}

static void jz4740_ipu_write(void *opaque, hwaddr addr, uint64_t val64,
                             unsigned size)
{
    JZ4740IPUState *s = opaque;
    uint32_t val = val64;

    switch (addr) {
    case IPU_CONTROL:
        jz4740_ipu_write_ctrl(s, val);
        break;
    case IPU_STATUS:
        /* software can only clear OUT_END */
        s->status &= val | ~STATUS_OUT_END;
        break;
    case IPU_D_FMT:
        s->d_fmt = val & (s->jz4750 ? 0x01ff000f : 0x30007);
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
        s->in_fm_gs = val & (s->jz4750 ? 0x0fff0fff : 0x07ff07ff);
        break;
    case IPU_Y_STRIDE:
        s->y_stride = val & (s->jz4750 ? 0x3fff : 0xfff);
        break;
    case IPU_UV_STRIDE:
        s->uv_stride = val & (s->jz4750 ? 0x1fff1fff : 0x0fff0fff);
        break;
    case IPU_OUT_ADDR:
        s->out_addr = val;
        break;
    case IPU_OUT_GS:
        s->out_gs = val & (s->jz4750 ? 0x7fff1fff : 0x3fff3fff);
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
    default:
        if (s->jz4750) {
            switch (addr) {
            case IPU50_HRSZ_LUT:
                jz4740_ipu_write_lut50(s->hlut, &s->hlut_pos, val);
                goto done;
            case IPU50_VRSZ_LUT:
                jz4740_ipu_write_lut50(s->vlut, &s->vlut_pos, val);
                goto done;
            case IPU50_CSC_OFSET:
                s->csc_ofset = val & 0x00ff00ff;
                goto done;
            case IPU50_Y_PHY_T_ADDR ... IPU50_OUT_PHY_T_ADDR:
                s->phy_t_addr[(addr - IPU50_Y_PHY_T_ADDR) / 4] = val;
                goto done;
            }
        } else {
            switch (addr) {
            case IPU_HRSZ_COEF_LUT ... IPU_VRSZ_COEF_LUT - 4:
                s->hlut[(addr - IPU_HRSZ_COEF_LUT) / 4] = val & LUT_MASK;
                goto done;
            case IPU_VRSZ_COEF_LUT ... IPU_REG_END - 4:
                s->vlut[(addr - IPU_VRSZ_COEF_LUT) / 4] = val & LUT_MASK;
                goto done;
            }
        }
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jz4740-ipu: write to unknown offset 0x%" HWADDR_PRIx
                      "\n", addr);
        return;
    }
done:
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

static const Property jz4740_ipu_properties[] = {
    DEFINE_PROP_BOOL("jz4750", JZ4740IPUState, jz4750, false),
};

static const VMStateDescription vmstate_jz4740_ipu = {
    .name = TYPE_JZ4740_IPU,
    .version_id = 2,
    .minimum_version_id = 2,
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
        VMSTATE_UINT32_ARRAY(hlut, JZ4740IPUState, JZ4750_IPU_LUT_SIZE),
        VMSTATE_UINT32_ARRAY(vlut, JZ4740IPUState, JZ4750_IPU_LUT_SIZE),
        VMSTATE_UINT32(hlut_pos, JZ4740IPUState),
        VMSTATE_UINT32(vlut_pos, JZ4740IPUState),
        VMSTATE_UINT32(csc_ofset, JZ4740IPUState),
        VMSTATE_UINT32_ARRAY(phy_t_addr, JZ4740IPUState, 4),
        VMSTATE_END_OF_LIST()
    },
};

static void jz4740_ipu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Ingenic JZ4740/JZ4750 Image Process Unit";
    dc->vmsd = &vmstate_jz4740_ipu;
    device_class_set_props(dc, jz4740_ipu_properties);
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
