#ifndef QEMU_PATH_H
#define QEMU_PATH_H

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

#endif
