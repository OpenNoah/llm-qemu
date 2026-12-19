/*
 * sys/sysmacros.h for the Nintendo Switch (libnx) target
 *
 * newlib ships no sys/sysmacros.h. QEMU's util/chardev_open.c uses
 * major()/minor() (device-number parts) via osdep's CONFIG_SYSMACROS
 * include on posix hosts; the Switch osdep (os-switch.h) pulls this
 * header in through nx-compat.h instead.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_SYS_SYSMACROS_H
#define _NX_COMPAT_SYS_SYSMACROS_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* glibc-style dev-number decomposition (the values only matter for
 * /dev/char path naming, which this build never exercises). */
#define major(dev) (((unsigned)(dev) >> 8) & 0xfff | \
                    ((unsigned)(dev) & 0xffff0000u) >> 8)
#define minor(dev) (((unsigned)(dev) & 0xff) | \
                    ((unsigned)(dev) & 0xfffff000u) >> 12)

#define makedev(ma, mi) (((unsigned)(ma) << 8) | (unsigned)(mi))

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_SYS_SYSMACROS_H */