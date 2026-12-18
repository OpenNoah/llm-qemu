/*
 * Ingenic JZ4740 IPU (Image Process Unit)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_JZ4740_IPU_H
#define HW_DISPLAY_JZ4740_IPU_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_JZ4740_IPU "jz4740-ipu"
OBJECT_DECLARE_SIMPLE_TYPE(JZ4740IPUState, JZ4740_IPU)

#define JZ4740_IPU_MMIO_SIZE  0x1000
#define JZ4740_IPU_LUT_SIZE   20

struct JZ4740IPUState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;

    uint32_t ctrl;
    uint32_t status;
    uint32_t d_fmt;
    uint32_t y_addr, u_addr, v_addr;
    uint32_t in_fm_gs;
    uint32_t y_stride, uv_stride;
    uint32_t out_addr, out_gs, out_stride;
    uint32_t rsz_coef_index;
    uint32_t csc_coef[5];
    uint32_t hlut[JZ4740_IPU_LUT_SIZE];
    uint32_t vlut[JZ4740_IPU_LUT_SIZE];
};

#endif
