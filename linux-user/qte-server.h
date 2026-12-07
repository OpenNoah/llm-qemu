/* Qt/Embedded (Qt2) QWS server and framebuffer emulation.
 *
 * Qt2 client/server windowing (QWS) talks to a screen server over a
 * pathname AF_UNIX socket (/tmp/qtembedded-<id>/QtEmbedded-<id>, see
 * QTE_PIPE in the Qt sources), plus a sound-server socket
 * (/tmp/.qt_soundserver-<id>).  When no server is reachable, a
 * connect() to such a path can be taken over by in-process
 * server that speaks just enough of the QWS protocol for the client
 * application to run: it identifies clients, pre-provisions object
 * ids, acks region updates, answers focus/property/QCop queries, and
 * advertises a display.
 *
 * The server's "display" is a 320x240x32 ARGB framebuffer (the real
 * device's format — Qt2's 16 bpp drawing paths mangle colors): while
 * a server connection is active, opens of /dev/fb<digits> are backed by
 * a regular file (so the client's mmap-based drawing lands somewhere
 * real) and the framebuffer ioctls are answered with fake geometry.
 *
 * The SysV shm segment and semaphore the real server would have
 * created (keyed by ftok() of the socket path) are created on demand
 * when the client's attach-form lookups fail with ENOENT.
 *
 * Every hook is a no-op unless a QTE socket connect has been taken
 * over in this process, so unrelated programs are unaffected.  Set
 * QEMU_QTE_SERVER=0 to disable the whole facility.
 */

#ifndef QEMU_QTE_SERVER_H
#define QEMU_QTE_SERVER_H

#include <stdbool.h>
#include <sys/types.h>

/* True if @path (NUL-terminated, at most @maxlen bytes readable)
 * names a Qt/Embedded socket file:
 *   /tmp/qtembedded-<digits>/QtEmbedded-<digits>   (QWS pipe)
 *   /tmp/.qt_soundserver-<digits>                  (sound pipe)
 */
bool qte_socket_path(const char *path, size_t maxlen);

/* True if @path names a framebuffer device: /dev/fb<digits>. */
bool qte_fb_path(const char *path);

/* True if this instance's QWS relay socket is listening (a server
 * owns the instance). */
bool qte_relay_available(void);

/* Environment for a guest child the execve trap is relaunching.
 * When this instance's QWS server is up, QWS_DISPLAY is stripped:
 * the vendor libqte reads it as "standalone direct-fb, no
 * window-server connection", which the main app needs for its
 * window-manager decoration but which would keep spawned GUI
 * children (the IDE's konsole) off the server's window stack.
 * Returns @envp unchanged when there is nothing to strip; otherwise
 * a newly allocated array (entries borrowed from @envp) that the
 * caller must g_free() when it differs from @envp. */
char **qte_child_envp(char **envp);

/* Full resolver for stat-family lookups (drop-in for path()).  For a
 * Qt/Embedded socket path: make sure the "pretend it exists" marker
 * file is in place (and pre-create the SysV objects the absent QWS
 * server would have keyed off it via ftok()), then return the path to
 * stat — bypassing path(), whose miss-cache would otherwise pin the
 * host path for the life of the process.  Every other name gets the
 * normal path() redirection. */
const char *qte_stat_resolve(const char *pathname);

/* Take over a failed connect() to a Qt/Embedded socket: replace the
 * endpoint behind @sockfd with an in-process server (socketpair
 * plus a detached serving thread).  Returns 0 on success; -1 if the
 * facility is disabled or the takeover failed (the caller then keeps
 * the original connect() error).  @pathlen bounds the readable bytes
 * of @sun_path.
 */
int qte_server_takeover_connect(int sockfd, const char *sun_path,
                               size_t pathlen);

/* True once this process has a QTE server connection: enables the
 * shm/sem create-on-demand fixups and the framebuffer emulation. */
bool qte_server_active(void);

/* Release the host resources the server owns (backing file,
 * SysV objects created on demand).  Called from preexit_cleanup() on
 * every guest-exit path; also installed for SIGTERM/SIGINT so a
 * timeout-killed run does not leak.  Idempotent. */
void qte_server_preexit(void);

/* Create-on-demand for the SysV objects the absent QWS server would
 * have created.  Called when an attach-form lookup (shmget(key,0,0) /
 * semget(key,0,0)) failed with ENOENT.  qte_server_create_shm() makes
 * the shared RAM segment (QTE_SHARED_RAM_SIZE), qte_server_create_sem()
 * the display-lock semaphore.  Return true if the object was created
 * and the caller should retry the lookup. */
bool qte_server_create_shm(key_t key);
bool qte_server_create_sem(key_t key);
/* Initialise the guest's shared pixmap-cache block (hash buckets -1,
 * allocator nodes linked) in the just-attached segment at `base`, the
 * address the guest client will use.  No-op for foreign, too-small or
 * already-initialised segments.  Without it every QWS client spins
 * forever in QSharedMemoryCache::findItem(). */
void qte_shm_cache_init_at(void *base, int shmid);

/* Framebuffer emulation for /dev/fb<digits> opens while
 * qte_server_active(): the device is backed by a regular file.
 * qte_server_fb_open() returns the backing fd, or -1 to fall through
 * to the real open.  qte_server_fb_is() recognizes such fds (by
 * identity, so it stays correct across fd reuse); qte_server_fb_ioctl()
 * answers framebuffer ioctls, writing the (little-endian, 32-bit
 * target) guest-layout geometry into @buf (at least 160 bytes).
 * Returns true when the ioctl was handled here.
 */
int  qte_server_fb_open(int flags, mode_t mode);
bool qte_server_fb_is(int fd);

/* Emulated OSS audio device: /dev/dsp and /dev/dsp<digits> opens
 * become a silent sink (the host's /dev/null) while
 * qte_server_active().  The guest's media libraries (libplayer,
 * librecorder, libTTS, ...) otherwise fail their open retries and
 * spam "/dev/dsp: No such file or directory".  qte_dsp_open()
 * returns the sink fd, or -1 to fall through to the real open.
 * qte_dsp_is() recognizes such fds by identity (host /dev/null's
 * st_dev/st_ino); qte_dsp_ioctl() answers the SNDCTL_DSP_* family
 * with plausible values (accept any format/rate, report a full
 * silent buffer) and returns false for commands it does not know,
 * which the caller passes on as ENOTTY. */
bool qte_dsp_path(const char *path);
int  qte_dsp_open(int flags, mode_t mode);
bool qte_dsp_is(int fd);
size_t qte_dsp_ioctl_bufsize(unsigned long cmd);
bool qte_dsp_ioctl(unsigned long cmd, void *buf);

/* Input injection for the QWS client, from the Qt GUI (qte-gui.cpp):
 * key and mouse events are queued and delivered by the serving thread
 * to the client's registered top-level window.  @mods/@state carry
 * Qt2 ButtonState bits (qnamespace.h: ShiftButton 0x0008,
 * ControlButton 0x0010, AltButton 0x0020, Keypad 0x4000, mouse
 * buttons 0x0001/0x0002/0x0004), which is also what QWSKeyEvent and
 * QWSMouseEvent put on the wire (the client stores state in a
 * ushort). */
void qte_input_key(uint16_t unicode, uint16_t keycode, uint16_t mods,
                   bool is_press, bool auto_repeat);
void qte_input_mouse(int x, int y, uint16_t state, int time_ms);

/* Resolved host path for the emulated /dev/jz_ts device node (the
 * rootfs-relative name when running with -L); process-lifetime
 * cache.  The Qt GUI's jz_ts feed daemon uses it to find the FIFO. */
const char *qte_jz_ts_path(void);

/* Host-side Qt GUI for the emulated framebuffer (qte-gui.cpp): a
 * window showing the backing file plus input forwarding.  A weak
 * no-op lives here when the build does not link Qt; qte-gui.cpp
 * overrides it.  qte_gui_start() is called once the backing file
 * exists (QEMU_QTE_GUI=1); qte_gui_stop() from preexit cleanup. */
void qte_gui_start(const char *fb_path, int width, int height);
void qte_gui_stop(void);
/* Bytes of guest buffer qte_server_fb_ioctl() writes for @cmd, or 0
 * if the ioctl needs no buffer (the caller locks/unlocks that many
 * bytes at the ioctl argument address). */
size_t qte_server_fb_ioctl_bufsize(unsigned long cmd);
bool qte_server_fb_ioctl(unsigned long cmd, void *buf);

/* Runtime framebuffer geometry (the host Qt GUI window is resizable):
 * qte_server_fb_resize() switches the active geometry and makes the
 * serving thread announce the new size with a MaxWindowRect event;
 * qte_server_fb_geometry() reads it back for display/input mapping.
 * The backing file only ever grows (the guest's mmap of the old
 * geometry must stay valid). */
void qte_server_fb_resize(int width, int height);
bool qte_server_fb_geometry(int *width, int *height, int *line_len);

#endif /* QEMU_QTE_SERVER_H */