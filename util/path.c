/* Code to mangle pathnames into those matching a given prefix.
   eg. open("/lib/foo.so") => open("/usr/gnemul/i386-linux/lib/foo.so");

   The assumption is that this area does not change.
*/
#include "qemu/osdep.h"
#include <sys/param.h>
#include <sys/stat.h>
#include <dirent.h>
#include "qemu/cutils.h"
#include "qemu/path.h"
#include "qemu/thread.h"

static char *base;
static GHashTable *hash;
static GHashTable *hash_create;
static QemuMutex lock;

void init_paths(const char *prefix)
{
    if (prefix[0] == '\0' || !strcmp(prefix, "/")) {
        return;
    }

    if (prefix[0] == '/') {
        base = g_strdup(prefix);
    } else {
        char *cwd = g_get_current_dir();
        base = g_build_filename(cwd, prefix, NULL);
        g_free(cwd);
    }

    /* Strip trailing slashes so that path_unprefix() can match exactly. */
    {
        size_t len = strlen(base);
        while (len > 1 && base[len - 1] == '/') {
            base[--len] = '\0';
        }
        if (len <= 1 && base[0] == '/') {
            /* A "/" prefix would be a no-op; treat it as unset. */
            g_free(base);
            base = NULL;
            return;
        }
    }

    hash = g_hash_table_new(g_str_hash, g_str_equal);
    hash_create = g_hash_table_new(g_str_hash, g_str_equal);
    qemu_mutex_init(&lock);
}

char *path_unprefix(const char *pathname)
{
    size_t baselen;

    if (!base || !pathname) {
        return NULL;
    }

    baselen = strlen(base);
    if (strncmp(pathname, base, baselen) != 0) {
        return NULL;
    }
    if (pathname[baselen] != '\0' && pathname[baselen] != '/') {
        return NULL;
    }
    if (pathname[baselen] == '\0') {
        /* The pathname is the prefix itself; report it as the root. */
        return g_strdup("/");
    }
    return g_strdup(pathname + baselen);
}

/* Resolve a pathname that is being created (mkdir, open() with O_CREAT,
 * link(), symlink(), the new name of rename(), ...).  Unlike path(),
 * which only rewrites pathnames that already exist under the prefix,
 * this also rewrites a pathname whose nearest existing ancestor
 * directory is under the prefix, so that creations land inside the
 * emulated root even though the pathname itself does not exist there
 * yet.  The root "/" does not count as an ancestor, so a partial
 * prefix never swallows creations that have no counterpart in it.
 */
const char *path_create(const char *name)
{
    gpointer key, value;
    const char *ret;

    if (!base || !name || name[0] != '/') {
        return name;
    }

    qemu_mutex_lock(&lock);

    /* Have we looked up this file before? */
    if (g_hash_table_lookup_extended(hash_create, name, &key, &value)) {
        ret = value ? value : name;
    } else {
        char *save = g_strdup(name);
        char *full = g_build_filename(base, name, NULL);
        struct stat fst;
        /* lstat(): see path() — dangling-from-host symlinks still count. */
        bool in_prefix = lstat(full, &fst) == 0;

        if (!in_prefix) {
            /* Walk up the ancestor directories of @name, stopping
             * before the root. */
            char *anc = g_strdup(name);
            char *slash;
            while (!in_prefix &&
                   (slash = strrchr(anc, '/')) != NULL && slash != anc) {
                *slash = '\0';
                char *dir = g_build_filename(base, anc, NULL);
                struct stat dst;
                in_prefix = lstat(dir, &dst) == 0;
                g_free(dir);
            }
            g_free(anc);
        }

        if (in_prefix) {
            g_hash_table_insert(hash_create, save, full);
            ret = full;
        } else {
            g_free(full);
            g_hash_table_insert(hash_create, save, NULL);
            ret = name;
        }
    }

    qemu_mutex_unlock(&lock);
    return ret;
}

/* Look for path in emulation dir, otherwise return name. */
const char *path(const char *name)
{
    gpointer key, value;
    const char *ret;

    /* Only do absolute paths: quick and dirty, but should mostly be OK.  */
    if (!base || !name || name[0] != '/') {
        return name;
    }

    qemu_mutex_lock(&lock);

    /* Have we looked up this file before?  */
    if (g_hash_table_lookup_extended(hash, name, &key, &value)) {
        ret = value ? value : name;
    } else {
        char *save = g_strdup(name);
        char *full = g_build_filename(base, name, NULL);

        /* Look for the path; record the result, pass or fail.
         * Use lstat() rather than access() so that symlinks count as
         * existing under the prefix even when their target does not
         * resolve from the host's point of view (target paths belong
         * to the guest's namespace).
         */
        struct stat st;
        if (lstat(full, &st) == 0) {
            /* Exists.  */
            g_hash_table_insert(hash, save, full);
            ret = full;
        } else {
            /* Does not exist.  */
            g_free(full);
            g_hash_table_insert(hash, save, NULL);
            ret = name;
        }
    }

    qemu_mutex_unlock(&lock);
    return ret;
}
