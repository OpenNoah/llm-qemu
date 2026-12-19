# OpenNoah on the Nintendo Switch — QEMU/libnx port

A Nintendo Switch homebrew app that runs the **NP1501** (Noah tablet,
JZ4740/OPie guest) emulation **on the Switch itself**: the QEMU tree in
`OpenNoah-qemu` cross-compiled for `aarch64-none-elf` (devkitA64) and
linked against libnx. The guest screen is the only UI — the framebuffer
fills the Switch display, letterboxed; the home button exits.

Remote debugging is built in (fixed ports, see below): serial console
and QMP over telnet, gdbserver over TCP — all reachable from the LAN
while the app runs.

```
sdmc:/noah/
    jz4740.bin          <- bootrom   (copy from np1501/)
    nand_base.qcow2     <- NAND base (compressed vendor image)
    nand_overlay.qcow2  <- NAND overlay, backing = nand_base.qcow2
    mmc_base.qcow2      <- SD-card base
    mmc_overlay.qcow2   <- SD-card overlay, backing = mmc_base.qcow2
    keymap.yaml         <- GPIO matrix keypad map
```

libnx exposes the SD card as the filesystem root, so the app uses the
`/noah/...` form. Two traps to avoid: `/sdmc/noah/...` is *wrong* (it
looks for a `sdmc` subdirectory on the card), and `sdmc:/noah/...` —
while valid for `fopen` — must not be used for QEMU blockdev filenames:
the block layer parses `X:` prefixes as protocols, so resolving the
qcow2 overlay's relative backing file fails with "Unknown protocol
'sdmc'". `/noah/...` works for both fopen and the block layer.

Full test procedure for real hardware (launch, endpoints, checking
boot, troubleshooting): `../../doc/switch-nro-test.md` (in the
workspace's `doc/` directory).

Hardware-debug running record — every crash, experiment, probe build,
and finding (crashes #1–#7, TLS shim design, current investigation):
`DEBUG-NOTES.md` in this directory.

## Remote debug endpoints

| what | endpoint | connect from your PC |
|---|---|---|
| serial console | telnet `0.0.0.0:4444` | `telnet <switch-ip> 4444` |
| QMP | telnet `0.0.0.0:4445` | `telnet <switch-ip> 4445` |
| gdbserver | tcp `::1234` | `target remote <switch-ip>:1234` |

The ports are fixed in `app/nx/qemu-side.c` (`nx_qemu_init`'s argv) —
change them there and rebuild. The BSD socket stack
(`socketInitializeDefault()`) is initialized in `main()` *before*
`qemu_init()`, because the chardevs open their sockets during init.

## Layout

| path | what |
|---|---|
| `compat/` | `libnxcompat.a` — POSIX shims newlib/devkitA64 lacks: mmap family, sysconf/getpagesize, uname, ucontext (aarch64 asm, coroutines), iconv (identity), termios stubs, **pipe()/pipe2() emulated with a TCP loopback pair** (real libnx socket fds, so libnx's poll sees them), readv/writev/preadv/pwritev/pread/pwrite, process/user stubs, sigaction/nftw/creat/shm_*, dirfd/fdopendir/getrusage/daemon, pthread_kill/sigmask/getname_np, major/minor. `gethostname` comes from libnx's resolver — not re-implemented here. Built first; linked into everything. |
| `tools/` | dependency cross-builds: `aarch64-switch.ini` (meson cross file), `build-glib.sh`, `build-zlib.sh`, `build-pixman.sh`, `pkg-config-nxfind` + `nx-pc/` (the iconv.pc shim). |
| `config/` | `config-host.h` (hand-written for this target: CONFIG_POSIX/PIXMAN/REPLICATION/SWITCH/TCG/IOVEC/...) + `mipsel-softmmu-config-target.h` (copied from the host build). |
| `os/os-switch.c` | the `CONFIG_SWITCH` osdep implementation (`system/os-switch.h`, forked from os-posix.h without the socket headers newlib lacks). |
| `os/link-stubs.c` | link-time stubs for subsystems the curated source list drops (vhost-crypto, rocker, virtio-gpu udmabuf, dmabuf display, file monitors, memfd RAM, SPICE/VNC bits, qtest, tap/bridge netdevs, migration-vfio, TPM HMP, other-arch QAPI/HMP tables). |
| `audio/` | the audren-backed audio backend: `nx-audio-qemu.c` (the "audio-none" `AudioMixengBackend`, replaces the excluded `audio/noaudio.c`), `nx-audio-nx.c` (the libnx `AudioDriver`/audren wrapper), `nx-audio-bridge.h` (plain-C bridge between the two TUs). |
| `app/` | the app: `nx/qemu-side.c` (QEMU headers only: display listener, fixed `qemu_init` argv, input poll source), `nx/nx-libnx.c` (`<switch.h>` only: framebuffer, hid/applet, error screen, `main()`), `nx/nx-bridge.h` (plain-C bridge between the two TUs — QEMU and libnx collide on type names), `sources.mk` (the curated QEMU source list), `Makefile`, `srcs-full.txt`/`srcs-per-target.txt` (derived from the host's `qemu-system-mipsel` link line). |

QEMU-tree changes (additive, host build unaffected):
`include/qemu/osdep.h` (a `__SWITCH__` compat-include branch and a
`CONFIG_SWITCH` osdep branch) and the new `include/system/os-switch.h`.

**Include order matters:** `/opt/devkitpro/libnx/include` goes FIRST on
the command line — libnx provides the real BSD socket stack,
poll/select, netdb, arpa/inet, netinet, sys/ioctl. The compat include
dir comes after and supplies only what libnx/newlib lack (Linux
`_IOC_READ/_WRITE/_NONE`, BLK*/TIOCM*/FIO* constants, uio.h prototypes,
...). `struct iovec` comes from libnx's `sys/_iovec.h`.

## Building

Prerequisites: devkitpro at `/opt/devkitpro` (devkitA64 + libnx),
host meson/ninja, and **the host QEMU build tree** (`OpenNoah-qemu/build/`
from a normal `./configure` + `ninja`) — the Switch build reuses its
generated headers (`build/qapi/*.h`, `build/trace/*.h`, `build/*.h`,
`decode-*.c.inc`, `build/block/block-gen.c`); they are target-independent.

```sh
# 1. dependency sysroot (default /tmp/opencode/nxdeps; NXDEPS=... to change)
switch/tools/build-zlib.sh                 # zlib  (qcow2 compression)
switch/tools/build-pixman.sh               # pixman (QEMU display core)
switch/tools/build-glib.sh                 # glib  (patches: skips
                                           #  gobject/gio/gmodule)

# 2. the compat shim
make -C switch/compat                      # -> libnxcompat.a (59 symbols)

# 3. the app
make -C switch/app                         # -> switch/app/qemu-switch.nro
```

Notes:

- Real TLS per thread via the `nx_tls_init_current_thread()` shim (see
  Design notes) and `-DCONFIG_SOFTMMU
  -DCOMPILING_SYSTEM_VS_USER`; per-target files
  (target/mips, hw/mips, ingenic devices, accel-target, hmp-target)
  additionally get `-DCOMPILING_PER_TARGET` + the CONFIG_TARGET /
  CONFIG_DEVICES defines.
- The source list is derived from the host's `qemu-system-mipsel` link
  line (`build/build.ninja`) — the ground truth for what a system
  emulator needs. Subsystems the NP1501 app does not use are pruned via
  `EXCLUDE_SRCS`; the few symbols they leave behind are provided by
  `os/link-stubs.c` (+ `scsi/pr-manager-stub.c` via `EXTRA_SRCS`).
- Top-level `stubs/*.c` are meson's conditional-substitution mechanism
  (the host links **none** of them); they are excluded wholesale. The
  same goes for the eight subdirectory stubs whose real
  implementations are compiled here.

## Design notes

- **Real threads, hand-rolled TLS.** `-accel tcg,thread=single` does
  *not* mean single-threaded: the round-robin TCG accelerator ops
  create an "ALL CPUs/TCG" vCPU thread at `vm_start`, and it runs the
  guest concurrently with the main loop (BQL-synchronized) — exactly
  like a POSIX host. QEMU's per-thread variables (`bql_locked`, the
  coroutine `current`/`leader` contexts, `tcg_ctx`, `current_cpu`, ...)
  therefore need real per-thread TLS. The toolchain builds with
  `-mtp=soft`: every `__thread` access compiles to
  `bl __aarch64_read_tp` + a tprel offset, and libnx's
  `__aarch64_read_tp` (readtp.o) returns the pointer stored at
  `[tpidrro_el0 + 504]` — the kernel sets `tpidrro_el0` to each
  thread's scratch area, and libnx's `_EntryWrap` maintains that
  per-thread struct. The shim `nx_tls_init_current_thread()`
  (switch/os/os-switch.c) points that slot at a fresh zeroed block
  per thread — called at the top of `main()` and from
  `qemu_thread_start()` before any start routine runs (the
  kernel-created entry path contains no TLS accesses of its own), so
  `block + tprel_offset` lands on the thread's own copy of every
  variable. The block is sized generously over the `.tbss` layout
  (~1.7 KB); no `__thread` variable in the tree has an initializer, so
  zeroing is the correct per-thread initialization. An earlier build
  collapsed `__thread` with `-D__thread=` instead; that made every
  thread share one copy and corrupted the vCPU thread's
  coroutine/BQL bookkeeping against the main thread's (the "first
  poll" crash), which is why real TLS is used now.
- **Sockets and wakeups.** libnx provides a real BSD socket stack,
  poll/select and netdb, so the telnet/gdb chardevs, QMP and QEMU's
  event notifiers work as on any POSIX host. The one missing primitive
  is `pipe()`: it is emulated with a TCP loopback pair of real socket
  fds, so libnx's poll sees them — glib's main-loop wakeup pipe and
  QEMU's notifier pipe both work through it. glib itself uses pipe
  (not eventfd; there is no `sys/eventfd.h` anywhere).
- **Display.** `qemu-side.c` registers a `DisplayChangeListener`
  after `qemu_init` (`-display none`; `register_displaychangelistener`
  needs no QemuDisplay/qapi change). The guest surface is the Ingenic
  LCD's `PIXMAN_x8r8g8b8` (320x240); it is integer-scaled (3x) into the
  1280x720 libnx framebuffer (`PIXEL_FORMAT_RGBA_8888`, double-
  buffered, linear), letterboxed, dirty-rect blits only, BGRX→RGBX on
  the blit. The framebuffer lives in the libnx TU (`nx_fb_begin` /
  `nx_fb_end`) — see the two-TU split below.
- **Two-TU split.** QEMU and libnx both define type names
  (`ThreadContext`, `MemoryRegion`, ...) that collide in one
  translation unit, so the app is `nx/qemu-side.c` (QEMU headers only)
  + `nx/nx-libnx.c` (`<switch.h>` only), bridged by `nx/nx-bridge.h`
  (plain C types only).
- **Input (npad → matrix keypad).** The guest sees the NP1501's
  physical matrix keypad: `hw/input/gpio_matrix_keypad.c` emulates the
  electrical scan matrix and its `QemuInputHandler` maps QKeyCode input
  events to matrix positions via `/sdmc/noah/keymap.yaml`. The app's
  16 ms poll source edge-detects the controller (bridged as plain
  `NXBTN_*` bits — no libnx types cross the TU boundary) and injects
  key events with `qemu_input_event_send_key_qcode()`, the same path
  VNC/SDL/QMP use. v1 mapping: D-pad→arrows, A→Enter (`ret`),
  B→Back (`esc`), X→Menu, Y→Space, L/R→PgUp/PgDown, Plus/Minus→
  Shift/Caps (table in `qemu-side.c`). QMP's `input-send-event`
  injects the same events from a PC — the quickest way to test the
  path. The Switch screen has no digitizer, but the JZ4740 ADC
  touchscreen is an absolute pointer handler, so QMP `abs`+`btn`
  events inject taps from the PC (same path as the host's VNC touch
  client; recipe in `doc/switch-nro-test.md`).
- **Audio (libnx audren).** `switch/audio/` holds an NX-native audio
  backend: `nx-audio-qemu.c` is an `AudioMixengBackend` that registers
  as **"audio-none"** — the stock noaudio backend (`audio/noaudio.c`)
  is excluded from the Switch build, and `audio/audio.c`'s driver
  priority list always ends with "none", so the AIC's default
  `audio_be_check()` lands on it with no QEMU-tree or QAPI change.
  Samples flow: mix engine → `nx_write()` (rate-limited) → wavebuf
  slots in a 0x1000-aligned mempool → libnx `audren` (`AudioDriver`
  wrapper, `nx-audio-nx.c` — the two-TU split again, bridged by
  `nx-audio-bridge.h`). A 5 ms `QEMU_CLOCK_HOST` timer drives
  `audrvUpdate()` (renderer state + wavebuf recycle); `enable_out()`
  is the play/stop signal (the AIC's FIFO flush / VM pause discard
  queued audio). The AIC's left-justified S32 stream is correctly
  scaled Int32 at any bit width, so it goes to the renderer as
  `PcmFormat_Int32` as-is; rates the renderer rejects get a silent
  (logged) voice — no pitch-shifting fallback.
- **Disks from the SD card.** The fixed argv loads the NAND overlay and
  the SD-card (mmc) overlay from `/sdmc/noah/` through the normal
  blockdev stack (qcow2 → file → libnx fs via newlib's retarget).
  Overlays keep their relative backing-file references, so copying the
  whole `np1501/` directory works as-is.

## Known limitations (v1)

- Audio: the audren backend runs voices at the guest-selected rate;
  rates the Switch renderer rejects are silent (logged, no
  pitch-shifting fallback). Volume comes from the QEMU mixer (the AIC
  sets it); no per-app volume control yet.
- No touch input on the Switch itself (no digitizer): the guest's
  touchscreen is driven from the PC via QMP `input-send-event`
  (`abs`+`btn` events — works today, same path as the host's VNC
  touch client). The keypad mapping (D-pad/arrows, A/B/X/Y, L/R,
  Plus/Minus) covers the keys the guest UI supports.
- Controller mapping is v1: sticks/ZL/ZR unmapped; the table lives in
  `app/nx/qemu-side.c` (`nx_key_map`) — edit and rebuild.
- The on-screen error screen catches startup failures before
  `qemu_init` (socket init, SD asset checks); a fatal error inside
  `qemu_init` goes to stderr (logonly) and exits.
- Fixed remote-debug ports (4444/4445/1234) — change in `qemu-side.c`.
- `qemu-switch.elf` carries debug info (~60 MB); the packaged `.nro`
  is ~10 MB. `make -C switch/app clean` then rebuild for a smaller
  intermediate.