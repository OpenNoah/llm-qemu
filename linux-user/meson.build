if not have_linux_user
   subdir_done()
endif

linux_user_ss = ss.source_set()

common_user_inc += include_directories('include/host/' / host_arch)
common_user_inc += include_directories('include')

linux_user_ss.add(files(
  'elfload.c',
  'exit.c',
  'fd-trans.c',
  'linuxload.c',
  'main.c',
  'mmap.c',
  'qte-server.c',
  'signal.c',
  'strace.c',
  'syscall.c',
  'thunk.c',
  'uaccess.c',
  'uname.c',
))
linux_user_ss.add(rt)
linux_user_ss.add(libdw)

# Optional Qt6 host GUI for the emulated framebuffer (qte-gui.cpp):
# a window showing the guest screen plus input forwarding.  The SDK is
# named by PKG_CONFIG_PATH at configure time, e.g.:
#   PKG_CONFIG_PATH=/opt/Qt/6.12.1/gcc_64/lib/pkgconfig ninja -C build ...
# Without Qt the qte_gui_* hooks fall back to weak no-ops in
# qte-server.c, so the facility stays optional.
#
# Flags are taken straight from pkg-config rather than
# dependency('Qt6...'): meson's Qt/pkg-config lookup caches and
# re-paths detections (picking a system Qt6 over the SDK), while
# run_command() below honours PKG_CONFIG_PATH exactly.
qte_gui_pc = find_program('pkg-config', required: false)
if qte_gui_pc.found()
  pc_cflags = run_command(qte_gui_pc, '--cflags', 'Qt6Widgets', check: false)
  pc_libs   = run_command(qte_gui_pc, '--libs', 'Qt6Widgets', check: false)
  pc_libdir = run_command(qte_gui_pc, '--variable=libdir', 'Qt6Core',
                          check: false)
  if pc_cflags.returncode() == 0 and pc_libs.returncode() == 0
    qte_gui_args = pc_cflags.stdout().split() + pc_libs.stdout().split()
    # The SDK lives outside the system library path: bake an rpath in
    # so the binary finds its Qt at run time.
    if pc_libdir.returncode() == 0 and pc_libdir.stdout().strip() != ''
      qte_gui_args += ['-Wl,-rpath,' + pc_libdir.stdout().strip()]
    endif
    message('QTE GUI: Qt6 found (' +
            pc_libdir.stdout().strip() + '), enabling qte-gui.cpp')
    linux_user_ss.add(files('qte-gui.cpp'))
    linux_user_ss.add(declare_dependency(compile_args: qte_gui_args,
                                         link_args: qte_gui_args))
  else
    message('QTE GUI: Qt6 not found, qte-gui.cpp disabled (no-op hooks)')
  endif

alsa_dep = dependency('alsa', required: false)
if alsa_dep.found()
  linux_user_ss.add(files('qte-dsp-alsa.c'))
  linux_user_ss.add(declare_dependency(dependencies: alsa_dep,
                                       compile_args: ['-DHAVE_ALSA=1']))
  message('QTE DSP: ALSA headers found, /dev/dsp emulation enabled')
endif
pw_dep = dependency('libpipewire-0.3', required: false)
if pw_dep.found()
  linux_user_ss.add(files('qte-dsp-pw.c'))
  linux_user_ss.add(declare_dependency(dependencies: pw_dep,
                                       compile_args: ['-DHAVE_PW=1']))
  message('QTE DSP: PipeWire backend enabled')
endif
else
  message('QTE GUI: pkg-config missing, qte-gui.cpp disabled')
endif

linux_user_ss.add(when: 'TARGET_HAS_BFLT', if_true: files('flatload.c'))
linux_user_ss.add(when: 'TARGET_I386', if_true: files('vm86.c'))
linux_user_ss.add(when: 'CONFIG_ARM_COMPATIBLE_SEMIHOSTING', if_true: files('semihost.c'))

if get_option('plugins')
  linux_user_ss.add(files('plugin-api.c'))
endif

syscall_nr_generators = {}

gen_vdso_exe = executable('gen-vdso', 'gen-vdso.c',
                          native: true, build_by_default: false)
gen_vdso = generator(gen_vdso_exe, output: '@BASENAME@.c.inc',
                     arguments: ['-o', '@OUTPUT@', '@EXTRA_ARGS@', '@INPUT@'])

subdir('aarch64')
subdir('alpha')
subdir('arm')
subdir('hexagon')
subdir('hppa')
subdir('i386')
subdir('loongarch64')
subdir('m68k')
subdir('microblaze')
subdir('mips64')
subdir('mips')
subdir('or1k')
subdir('ppc')
subdir('riscv')
subdir('s390x')
subdir('sh4')
subdir('sparc')
subdir('x86_64')
subdir('xtensa')

specific_ss.add_all(when: 'CONFIG_LINUX_USER', if_true: linux_user_ss)
