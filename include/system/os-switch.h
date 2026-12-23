/*
 * Nintendo Switch homebrew (libnx) hooks, implemented by the application.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QEMU_OS_SWITCH_H
#define QEMU_OS_SWITCH_H

/*
 * Allocate @size bytes of code memory. *@rw and *@rx receive its writable
 * and its executable mapping. Returns false and sets @errp on failure.
 */
bool nx_jit_alloc(size_t size, void **rw, void **rx, Error **errp);

/* Called on every new QEMU thread, to place it on a CPU core. */
void nx_thread_started(const char *name);

#endif
