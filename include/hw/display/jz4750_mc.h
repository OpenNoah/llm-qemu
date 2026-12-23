/*
 * Ingenic JZ4750 MC (motion compensation unit)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_JZ4750_MC_H
#define HW_DISPLAY_JZ4750_MC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_JZ4750_MC "jz4750-mc"
OBJECT_DECLARE_SIMPLE_TYPE(JZ4750MCState, JZ4750_MC)

#define JZ4750_MC_MMIO_SIZE  0x1000
#define JZ4750_MC_NREGS      15     /* 0x00-0x38 */

struct JZ4750MCState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[JZ4750_MC_NREGS];
};

#endif
