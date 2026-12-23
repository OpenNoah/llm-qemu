/*
 * sys/un.h for the Nintendo Switch (libnx) target
 *
 * Minimal AF_UNIX address type for the QEMU Switch build's socket type
 * users (see sys/socket.h). No networking happens.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_SYS_UN_H
#define _NX_COMPAT_SYS_UN_H

#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UNIX_PATH_MAX 108

struct sockaddr_un {
    sa_family_t sun_family;
    char        sun_path[UNIX_PATH_MAX];
};

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_SYS_UN_H */