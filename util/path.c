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
static GHashTable *hash_readlink;
static QemuMutex lock;


/* Guest -> host path map (-path-map GUEST=HOST / QEMU_PATH_MAP).
 *
 * A mapped guest prefix is redirected to a host directory (or file)
 * unconditionally, ahead of the -L prefix logic, like a bind mount in
 * the guest namespace.  It lets a host-side service own part of the
 * guest's filesystem view: a native Qt/Embedded QWS server keeps its
 * socket in a runtime directory mapped at /tmp/qtembedded-0, so the
 * guest's connect() reaches it and the guest's ftok() of the socket
 * path (a stat()) sees the very same inode the server derived its
 * SysV IPC keys from.  Works with or without -L.
 */
struct path_map_entry {
    char *guest;   /* normalised, no trailing slash */
    size_t glen;
    char *host;
};

static struct path_map_entry *path_maps;
static size_t path_nmaps;
static GHashTable *hash_map;   /* guest name -> mapped host name */
static GMutex map_lock;

static char *path_map_norm(const char *s, size_t len)
{
    while (len > 1 && s[len - 1] == '/') {
        len--;
    }
    return g_strndup(s, len);
}

bool path_add_map(const char *spec)
{
    const char *eq = spec ? strchr(spec, '=') : NULL;

    if (!eq || spec[0] != '/' || eq[1] != '/') {
        return false;
    }
    g_mutex_lock(&map_lock);
    path_maps = g_renew(struct path_map_entry, path_maps, path_nmaps + 1);
    path_maps[path_nmaps].guest = path_map_norm(spec, eq - spec);
    path_maps[path_nmaps].glen = strlen(path_maps[path_nmaps].guest);
    path_maps[path_nmaps].host = path_map_norm(eq + 1, strlen(eq + 1));
    path_nmaps++;
    if (!hash_map) {
        hash_map = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, g_free);
    }
    g_mutex_unlock(&map_lock);
    return true;
}

void path_add_maps(const char *list)
{
    char **v;

    if (!list || !list[0]) {
        return;
    }
    v = g_strsplit(list, ":", -1);
    for (char **p = v; *p; p++) {
        if ((*p)[0] && !path_add_map(*p)) {
            fprintf(stderr, "qemu: ignoring malformed path map '%s' "
                    "(expected /GUEST=/HOST)\n", *p);
        }
    }
    g_strfreev(v);
}

/* Map an absolute guest pathname; NULL when no map covers it.  The
 * returned string lives for the life of the process.  The longest
 * matching guest prefix wins. */
static const char *path_map_lookup(const char *name)
{
    const struct path_map_entry *best = NULL;
    const char *ret;

    if (!path_nmaps || !name || name[0] != '/') {
        return NULL;
    }
    g_mutex_lock(&map_lock);
    ret = g_hash_table_lookup(hash_map, name);
    if (ret) {
        g_mutex_unlock(&map_lock);
        return ret;
    }
    for (size_t i = 0; i < path_nmaps; i++) {
        const struct path_map_entry *m = &path_maps[i];

        if (strncmp(name, m->guest, m->glen) == 0 &&
            (name[m->glen] == '\0' || name[m->glen] == '/') &&
            (!best || m->glen > best->glen)) {
            best = m;
        }
    }
    if (best) {
        char *mapped = g_strconcat(best->host, name + best->glen, NULL);

        g_hash_table_insert(hash_map, g_strdup(name), mapped);
        ret = mapped;
    }
    g_mutex_unlock(&map_lock);
    return ret;
}

/* Reverse map for getcwd(): host pathname under a mapped host prefix
 * back to the guest name (newly allocated), or NULL. */
static char *path_map_reverse(const char *host)
{
    const struct path_map_entry *best = NULL;
    size_t blen = 0;
    char *ret = NULL;

    g_mutex_lock(&map_lock);
    for (size_t i = 0; i < path_nmaps; i++) {
        const struct path_map_entry *m = &path_maps[i];
        size_t hlen = strlen(m->host);

        if (strncmp(host, m->host, hlen) == 0 &&
            (host[hlen] == '\0' || host[hlen] == '/') &&
            (!best || hlen > blen)) {
            best = m;
            blen = hlen;
        }
    }
    if (best) {
        ret = g_strconcat(best->guest, host + blen, NULL);
    }
    g_mutex_unlock(&map_lock);
    return ret;
}

/* Budget for symlink re-roots during one resolution; trips on loops. */
#define PATH_SYMLINK_DEPTH 8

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
    hash_readlink = g_hash_table_new(g_str_hash, g_str_equal);
    qemu_mutex_init(&lock);
}

char *path_unprefix(const char *pathname)
{
    size_t baselen;
    char *mapped = pathname ? path_map_reverse(pathname) : NULL;

    if (mapped) {
        return mapped;
    }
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

/* Resolve a guest pathname to the host path syscalls should use.
 *
 * Walks the components; at each symlink, decides how to follow its
 * target:
 *
 *  - absolute target with a counterpart under the prefix (a *guest*
 *    link, e.g. the rootfs's /opt/QtPalmtop/Settings -> /Settings):
 *    re-root the target under the prefix and resolve it there.  Without
 *    this the host kernel would resolve the absolute target against
 *    the host root — the wrong file, or nowhere — and everything
 *    "under" the link (e.g. the Settings config directory) would be
 *    unreachable.
 *  - absolute target with no counterpart under the prefix (*prefix
 *    infrastructure* links, e.g. a scratch root whose top-level dirs
 *    are symlinks into the host-side rootfs): use the host target
 *    as-is; the host kernel resolves it correctly.
 *  - relative target: join onto the link's directory; the kernel
 *    resolves "."/".." and any further links.
 *
 * Returns a newly allocated host path (which may still not exist; the
 * caller probes), or NULL if @name is not absolute, a readlink fails,
 * or the symlink budget runs out (loops).
 */
static char *resolve_host_path(const char *name, int depth)
{
    char *cur;
    const char *p;

    if (!base || !name || name[0] != '/') {
        return NULL;
    }
    cur = g_strdup(base);
    p = name;

    while (*p) {
        const char *start;
        size_t len;
        char *comp, *cand;
        struct stat st;

        while (*p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        start = p;
        while (*p && *p != '/') {
            p++;
        }
        len = p - start;
        comp = g_strndup(start, len);

        cand = g_build_filename(cur, comp, NULL);
        if (lstat(cand, &st) == 0 && S_ISLNK(st.st_mode)) {
            char *tbuf = g_malloc(PATH_MAX);
            ssize_t tlen = readlink(cand, tbuf, PATH_MAX - 1);

            g_free(cand);
            g_free(comp);
            if (tlen < 0) {
                g_free(tbuf);
                g_free(cur);
                return NULL;
            }
            tbuf[tlen] = '\0';

            if (tbuf[0] == '/') {
                char *probe = g_build_filename(base, tbuf, NULL);
                struct stat tst;
                bool guest_has = (lstat(probe, &tst) == 0);
                char *sub = NULL;

                g_free(probe);
                if (guest_has && depth > 0) {
                    sub = resolve_host_path(tbuf, depth - 1);
                }
                if (sub) {
                    g_free(cur);
                    cur = sub;
                } else {
                    /* Infrastructure target (or a guest target with
                     * no counterpart under the prefix): use it as-is. */
                    g_free(cur);
                    cur = g_strdup(tbuf);
                }
                g_free(tbuf);
            } else {
                /* Relative target: join onto the link's directory. */
                char *joined = g_build_filename(cur, tbuf, NULL);

                g_free(tbuf);
                g_free(cur);
                cur = joined;
            }
            continue;
        }

        g_free(comp);
        g_free(cur);
        cur = cand;
    }

    return cur;
}

/* Nearest existing ancestor of the host path @anc (modified in place:
 * components are stripped), stopping before @stop (which does not
 * count as an ancestor).  Returns true if such an ancestor was found. */
static bool path_ancestor_exists(char *anc, const char *stop)
{
    while (true) {
        char *slash = strrchr(anc, '/');
        struct stat st;

        if (!slash || slash == anc) {
            return false; /* reached "" or the stop component */
        }
        *slash = '\0';
        if (g_strcmp0(anc, stop) == 0) {
            return false;
        }
        if (lstat(anc, &st) == 0) {
            return true;
        }
    }
}

/* Resolve a pathname that is being created (mkdir, open() with O_CREAT,
 * link(), symlink(), the new name of rename(), ...).  Unlike path(),
 * which only rewrites pathnames that already exist under the prefix,
 * this also rewrites a pathname whose nearest existing ancestor
 * directory is under the prefix, so that creations land inside the
 * emulated root even though the pathname itself does not exist there
 * yet.  The root "/" does not count as an ancestor, so a partial
 * prefix never swallows creations that have no counterpart in it.
 *
 * The guest namespace is resolved first (see resolve_guest_path()),
 * so creations under guest-absolute symlinks land at the re-rooted
 * target instead of failing on the host.
 */
const char *path_create(const char *name)
{
    const char *mapped = path_map_lookup(name);

    if (mapped) {
        return mapped;
    }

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
        /* Resolve symlinks in the guest namespace first (see
         * resolve_host_path()), so creations under guest-absolute
         * symlinks land at the re-rooted target. */
        char *resolved = resolve_host_path(name, PATH_SYMLINK_DEPTH);
        bool redirect = false;
        char *target = NULL;

        if (resolved) {
            struct stat fst;

            if (lstat(resolved, &fst) == 0) {
                /* The target exists: create/rewrite it there. */
                redirect = true;
                target = resolved;
                resolved = NULL;
            } else if (strncmp(resolved, base, strlen(base)) == 0) {
                /* Under the prefix: the nearest existing ancestor
                 * below the prefix root counts (the root itself does
                 * not, so a partial prefix never swallows creations
                 * that have no counterpart in it). */
                char *anc = g_strdup(resolved);

                redirect = path_ancestor_exists(anc, base);
                g_free(anc);
                if (redirect) {
                    target = resolved;
                }
            } else {
                /* Resolved outside the prefix (infrastructure link):
                 * any existing host ancestor counts. */
                char *anc = g_strdup(resolved);

                redirect = path_ancestor_exists(anc, "/");
                g_free(anc);
                if (redirect) {
                    target = resolved;
                }
            }
        }
        if (!redirect && !resolved) {
            /* Unresolvable (loop, or no prefix): legacy behaviour —
             * probe the raw name. */
            char *cand = g_build_filename(base, name, NULL);
            struct stat fst;

            if (lstat(cand, &fst) == 0) {
                redirect = true;
                target = cand;
            } else {
                g_free(cand);
            }
        }

        if (redirect) {
            g_hash_table_insert(hash_create, save, target);
            ret = target;
        } else {
            g_free(resolved);
            g_hash_table_insert(hash_create, save, NULL);
            ret = name;
        }
    }

    /* A creation redirected into the prefix makes the file exist there:
     * path() may have cached a negative lookup of the same name (e.g.
     * access() before fopen(..., "a")), after which plain opens of the
     * new file would keep going to the host path.  Point it here. */
    if (ret != name &&
        (!g_hash_table_lookup_extended(hash, name, &key, &value) || !value)) {
        g_hash_table_insert(hash, g_strdup(name), g_strdup(ret));
    }

    qemu_mutex_unlock(&lock);
    return ret;
}

/* Resolve a pathname for readlink(): parent components are resolved
 * in the guest namespace, the final component is kept as-is so
 * readlink() sees the symlink itself rather than its target. */
const char *path_readlink(const char *name)
{
    const char *mapped = path_map_lookup(name);

    if (mapped) {
        return mapped;
    }

    gpointer key, value;
    const char *ret;

    if (!base || !name || name[0] != '/') {
        return name;
    }

    qemu_mutex_lock(&lock);

    if (g_hash_table_lookup_extended(hash_readlink, name, &key, &value)) {
        ret = value ? value : name;
        goto out;
    }

    {
        const char *slash = strrchr(name, '/');
        char *resolved = NULL;

        if (slash && slash[1] != '\0') {
            /* Has a final component to keep raw. */
            char *parent = g_strndup(name, slash - name);

            if (parent[0] == '\0') {
                resolved = g_strdup(base);
            } else {
                resolved = resolve_host_path(parent,
                                             PATH_SYMLINK_DEPTH);
            }
            g_free(parent);

            if (resolved) {
                const char *last = slash + 1;
                char *cand = g_build_filename(resolved, last, NULL);
                struct stat st;

                if (lstat(cand, &st) == 0) {
                    g_hash_table_insert(hash_readlink,
                                        g_strdup(name), cand);
                    ret = cand;
                    g_free(resolved);
                    goto out;
                }
                g_free(cand);
            }
        }
        g_free(resolved);
    }

    /* Legacy: existence probe on the raw name. */
    {
        char *full = g_build_filename(base, name, NULL);
        struct stat st;

        if (lstat(full, &st) == 0) {
            g_hash_table_insert(hash_readlink, g_strdup(name), full);
            ret = full;
        } else {
            g_free(full);
            g_hash_table_insert(hash_readlink, g_strdup(name), NULL);
            ret = name;
        }
    }

out:
    qemu_mutex_unlock(&lock);
    return ret;
}

bool path_prefix_active(void)
{
    return base != NULL;
}

const char *path_base(void)
{
    return base;
}

char *path_prefix_unresolved(const char *name)
{
    const char *mapped = path_map_lookup(name);

    if (mapped) {
        return g_strdup(mapped);
    }

    char *full;
    struct stat st;

    if (!base || !name || name[0] != '/') {
        return NULL;
    }
    full = g_build_filename(base, name, NULL);
    if (lstat(full, &st) == 0) {
        return full;
    }
    g_free(full);
    return NULL;
}

/* Look for path in emulation dir, otherwise return name. */
const char *path(const char *name)
{
    const char *mapped = path_map_lookup(name);

    if (mapped) {
        return mapped;
    }

    gpointer key, value;
    const char *ret;

    /* Only do absolute paths: quick and dirty, but should mostly be OK.  */
    if (!base || !name || name[0] != '/') {
        return name;
    }

    /* Two families of paths must never fall back to the host:
     *
     * - Locale and character-set data is architecture-specific: a
     *   host fallback would hand the guest's old glibc modern x86
     *   locale data (abort in _nl_intern_locale_data) or let it
     *   dlopen() host gconv modules.
     * - System binary directories: the host's /usr/bin/ls & friends
     *   are same-named but wrong-architecture.  A fallback makes
     *   them visible to guest stat()/open()/execve() (a shell PATH
     *   search then "finds" and tries to run the host binary), so
     *   these prefixes redirect unconditionally as well.
     *
     * In both families a file missing from the rootfs is then a
     * plain ENOENT for the guest, which is the correct device
     * semantics (glibc stays in the C locale, a shell moves on to
     * its next PATH entry).  Host-only trees (/opt SDK, /proc,
     * /etc, ...) keep the lenient fallback. */
    {
        bool force = !strncmp(name, "/usr/lib/locale", 15) ||
                     !strncmp(name, "/usr/share/locale", 17) ||
                     !strncmp(name, "/usr/lib/gconv", 13) ||
                     !strncmp(name, "/bin/", 5) ||
                     !strncmp(name, "/sbin/", 6) ||
                     !strncmp(name, "/usr/bin/", 9) ||
                     !strncmp(name, "/usr/sbin/", 10) ||
                     !strncmp(name, "/usr/local/bin/", 15);

        if (force) {
            char *forced = g_build_filename(base, name, NULL);

            qemu_mutex_lock(&lock);
            g_hash_table_insert(hash, g_strdup(name), forced);
            qemu_mutex_unlock(&lock);
            return forced;
        }
    }

    /* Pseudo-terminals stay on the host's /dev: the rootfs /dev is a
     * stub image whose empty /dev/pts directory answers statfs with
     * the wrong magic, making apps fall back to obsolete /dev/pty*
     * naming that exists on neither side (embeddedkonsole then forks
     * its shell with fd -1).  Never redirect these into the prefix. */
    if (!strncmp(name, "/dev/", 5) &&
        (!strncmp(name + 5, "ptmx", 4) ||
         !strncmp(name + 5, "pts", 3) ||
         !strncmp(name + 5, "pty", 3) ||
         !strncmp(name + 5, "tty", 3))) {
        return name;
    }

    qemu_mutex_lock(&lock);

    /* Have we looked up this file before?  */
    if (g_hash_table_lookup_extended(hash, name, &key, &value)) {
        ret = value ? value : name;
    } else {
        char *save = g_strdup(name);
        char *full = NULL;
        struct stat st;

        /* Resolve symlinks in the guest namespace first (see
         * resolve_host_path()): a guest-absolute symlink in the path
         * must have its target re-rooted under the prefix, otherwise
         * the host kernel would resolve it against the host root and
         * the operation would land on the wrong file (or nowhere).
         * Use lstat() rather than access() so that symlinks count as
         * existing even when their target does not resolve from the
         * host's point of view.  */
        char *resolved = resolve_host_path(name, PATH_SYMLINK_DEPTH);

        if (resolved) {
            if (lstat(resolved, &st) == 0) {
                full = resolved;
                resolved = NULL;
            } else {
                g_free(resolved);
            }
        }

        if (!full) {
            /* Legacy probe on the raw name (lenient: keeps /proc,
             * /dev, ... working from the host when the prefix lacks
             * them, and handles links whose re-rooted target is
             * missing under the prefix).  */
            char *cand = g_build_filename(base, name, NULL);

            if (lstat(cand, &st) == 0) {
                full = cand;
            } else {
                g_free(cand);
            }
        }

        if (full) {
            g_hash_table_insert(hash, save, full);
            ret = full;
        } else {
            g_hash_table_insert(hash, save, NULL);
            ret = name;
        }
    }

    qemu_mutex_unlock(&lock);
    return ret;
}
