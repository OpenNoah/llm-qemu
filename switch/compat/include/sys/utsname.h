/*
 * sys/utsname.h for the Nintendo Switch (libnx) target
 *
 * newlib ships no sys/utsname.h and no uname()/gethostname(); glib's
 * gutils.c needs them. The shim reports a fixed identity (the app is a
 * single-purpose emulator frontend on a device with no hostname
 * service).
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_SYS_UTSNAME_H
#define _NX_COMPAT_SYS_UTSNAME_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define _UTSNAME_LENGTH 65

struct utsname {
    char sysname[_UTSNAME_LENGTH];
    char nodename[_UTSNAME_LENGTH];
    char release[_UTSNAME_LENGTH];
    char version[_UTSNAME_LENGTH];
    char machine[_UTSNAME_LENGTH];
    char domainname[_UTSNAME_LENGTH];
};

int uname(struct utsname *buf);

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_SYS_UTSNAME_H */