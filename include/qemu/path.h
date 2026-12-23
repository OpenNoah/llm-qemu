#ifndef QEMU_PATH_H
#define QEMU_PATH_H

#include <stdbool.h>

void init_paths(const char *prefix);
const char *path(const char *pathname);
/* Strip the prefix installed by init_paths() from a host pathname.
 * Returns a newly allocated string, or NULL if no prefix is set or
 * the pathname is not under the prefix.
 */
char *path_unprefix(const char *pathname);
/* Resolve a pathname that is being created: like path(), but also
 * rewrites pathnames whose nearest existing ancestor directory is
 * under the prefix.
 */
const char *path_create(const char *name);
/* Resolve a pathname for readlink(): the parent components are
 * resolved like path(), but the final component is kept as-is so
 * readlink() sees the symlink itself (not its target).
 */
const char *path_readlink(const char *name);
/* True when init_paths() installed a prefix (-L). */
bool path_prefix_active(void);
/* The prefix itself (absolute, NULL when none). */
const char *path_base(void);
/* The prefix path for @name *without* resolving guest symlinks, or
 * NULL if no prefix is set or the path does not exist under it.
 * Unlike path(), a result keeps the guest-visible basename: multi-call
 * binaries (busybox) pick their applet from the basename of argv[0],
 * so a symlink-resolved name like ".../bin/busybox" would lose it.
 */
char *path_prefix_unresolved(const char *name);

/* Add a guest -> host path map "GUEST=HOST" (both absolute).  Mapped
 * guest prefixes redirect unconditionally, ahead of the -L prefix
 * logic (like a bind mount in the guest namespace); the longest
 * matching guest prefix wins.  Returns false on a malformed spec. */
bool path_add_map(const char *spec);
/* Add a colon-separated list of "GUEST=HOST" maps. */
void path_add_maps(const char *list);

#endif
