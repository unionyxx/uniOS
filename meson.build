project(
  'uniOS',
  ['c', 'cpp', 'nasm'],
  version : '0.1.0',
  meson_version : '>=1.4.0',
  default_options : [
    'buildtype=release',
    'cpp_std=c++20',
    'warning_level=3',
  ],
)

py = import('python').find_installation('python3')
# The wallpaper packager requires cairosvg, which the default 'python3' may
# lack (e.g. msys2's python3 on Windows has no cairosvg/pip). Probe 'python'
# and prefer it when it can import cairosvg, so the SVG art is rasterized
# instead of silently falling back to a gradient. CI's python3 already has it.
if run_command(py, '-c', 'import cairosvg', check : false).returncode() != 0
  py_alt = import('python').find_installation('python', required : false)
  if py_alt.found() and run_command(py_alt, '-c', 'import cairosvg', check : false).returncode() == 0
    py = py_alt
  endif
endif
fs = import('fs')
cpp = meson.get_compiler('cpp')
ld_lld = find_program('ld.lld', required : true)
lld_link = find_program('lld-link', required : true)
llvm_ar = find_program('llvm-ar', required : true)
clangxx_bin = find_program('clang++', required : true)

build_root = meson.project_build_root()
if cpp.get_id() != 'clang'
  error('uniOS requires the LLVM toolchain. Configure with `meson setup builddir --cross-file toolchains/llvm.ini`.')
endif
if not meson.is_cross_build()
  error('uniOS must be configured as a cross build. Use `meson setup builddir --cross-file toolchains/llvm.ini`.')
endif

list_sources = files('tools/meson_list_sources.py')[0]
stage_rootfs_script = files('tools/stage_rootfs.py')[0]
stage_sysroot_script = files('tools/stage_sysroot.py')[0]
check_cross_script = files('tools/check_cross.py')[0]
port_zlib_script = files('tools/port_zlib.py')[0]
zlib_recipe = files('ports/zlib/recipe.json')[0]
port_dash_script = files('tools/port_dash.py')[0]
dash_recipe = files('ports/dash/recipe.json')[0]
dash_runtime_script = files('ports/dash/runtime.sh')[0]
port_make_script = files('tools/port_make.py')[0]
make_recipe = files('ports/make/recipe.json')[0]
make_runtime_script = files('ports/make/runtime.mk')[0]
port_curl_script = files('tools/port_curl.py')[0]
curl_recipe = files('ports/curl/recipe.json')[0]
unios_cc_script = files('tools/unios_cc.py')[0]
mkunifs = files('tools/mkunifs.py')[0]
create_iso = files('tools/create_iso.py')[0]
build_efi_image = files('tools/build_efi_image.py')[0]
qemu_smoke = files('tools/qemu_smoke.py')[0]
wallpaper_package = files('tools/wallpaper_package.py')[0]
demo_track_script = files('tools/gen_demo_track.py')[0]
docs_site = files('tools/docs_site.py')[0]
linker_script = files('linker.ld')[0]
user_linker_script = files('src/usr/user.ld')[0]
sysroot_header_paths = run_command(
  py,
  stage_sysroot_script,
  '--list-headers',
  check : true,
).stdout().strip().split('\n')
sysroot_headers = files(sysroot_header_paths)
sysroot_dir = meson.project_build_root() / 'sysroot'

kernel_source_output = run_command(
  py,
  list_sources,
  'src',
  '--glob', '*.cpp',
  '--glob', '*.asm',
  '--exclude-prefix', 'src/usr',
  '--exclude-prefix', 'src/bootloader',
  check : true,
).stdout().strip()
kernel_source_paths = []
if kernel_source_output != ''
  kernel_source_paths = kernel_source_output.split('\n')
endif
#Existing build directories do not rerun the directory scan just because a new source
#file appears, so keep newly added kernel translation units visible to Meson regeneration.
if not kernel_source_paths.contains('src/drivers/storage/usb_msc.cpp')
  kernel_source_paths += ['src/drivers/storage/usb_msc.cpp']
endif
if not kernel_source_paths.contains('src/kernel/sync/epoll.cpp')
  kernel_source_paths += ['src/kernel/sync/epoll.cpp']
endif
if not kernel_source_paths.contains('src/kernel/tests/extended_syscall_tests.cpp')
  kernel_source_paths += ['src/kernel/tests/extended_syscall_tests.cpp']
endif
if not kernel_source_paths.contains('src/kernel/fs/memfd.cpp')
  kernel_source_paths += ['src/kernel/fs/memfd.cpp']
endif
if not kernel_source_paths.contains('src/kernel/fs/console.cpp')
  kernel_source_paths += ['src/kernel/fs/console.cpp']
endif
if not kernel_source_paths.contains('src/kernel/tests/exec_stack_tests.cpp')
  kernel_source_paths += ['src/kernel/tests/exec_stack_tests.cpp']
endif
if not kernel_source_paths.contains('src/kernel/tests/process_group_tests.cpp')
  kernel_source_paths += ['src/kernel/tests/process_group_tests.cpp']
endif
if not kernel_source_paths.contains('src/net/sockfd.cpp')
  kernel_source_paths += ['src/net/sockfd.cpp']
endif
if not kernel_source_paths.contains('src/kernel/sched/signal.cpp')
  kernel_source_paths += ['src/kernel/sched/signal.cpp']
endif
# The framebuffer glyph/blit/scroll path is the boot-log hot loop. It is split
# into its own archive below so it can be compiled at -O2 even in debug builds,
# where the rest of the kernel stays -O0 for debuggability.
kernel_video_source = 'src/drivers/video/framebuffer.cpp'
kernel_source_paths_nonvideo = []
foreach p : kernel_source_paths
  if p != kernel_video_source
    kernel_source_paths_nonvideo += p
  endif
endforeach
kernel_sources = files(kernel_source_paths_nonvideo)

kernel_inc = include_directories('include', 'src')
user_inc = include_directories('include', 'src/usr/libc')

git_commit = run_command(
  'git',
  'rev-parse',
  '--short',
  'HEAD',
  check : false,
).stdout().strip()
if git_commit == ''
  git_commit = 'unknown'
endif

buildtype = get_option('buildtype')
build_is_debug = buildtype == 'debug' or buildtype == 'debugoptimized'

kernel_common_args = [
  '-ffreestanding',
  '-fno-exceptions',
  '-fno-rtti',
  '-fno-stack-protector',
  '-fcf-protection=none',
  '-mcmodel=kernel',
  '-mno-red-zone',
  # Interrupt/exception handlers run with the interrupted context's FPU/SSE
  # state live and unsaved. The kernel must never touch vector registers, or
  # every IRQ would silently corrupt user (and kernel) xmm state.
  '-mgeneral-regs-only',
  '-march=x86-64',
  '-mtune=generic',
  '-fno-strict-aliasing',
  '-fno-delete-null-pointer-checks',
  '-fno-common',
  '-fno-omit-frame-pointer',
  '-fno-pie',
  '-ffunction-sections',
  '-fdata-sections',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Wconversion',
  '-Wsign-conversion',
  '-Wformat=2',
  '-Wshadow',
]

freestanding_warning_args = [
  '-Wno-address-of-packed-member',
  '-Wno-comment',
  '-Wno-conversion',
  '-Wno-deprecated-volatile',
  '-Wno-missing-field-initializers',
  '-Wno-sign-conversion',
  '-Wno-unused-const-variable',
  '-Wno-unused-function',
  '-Wno-unused-variable',
]

kernel_common_args += freestanding_warning_args + [
  '-DGIT_COMMIT="@0@"'.format(git_commit),
  '-DUNIOS_VERSION="@0@"'.format(meson.project_version()),
]

kernel_build_args = ['-O2']
if buildtype == 'debug'
  kernel_build_args = ['-g', '-O0']
elif buildtype == 'debugoptimized'
  kernel_build_args = ['-g', '-O2']
endif
if build_is_debug
  kernel_build_args += ['-DDEBUG']
else
  kernel_build_args += ['-DNDEBUG']
endif

user_build_args = ['-O2']
if buildtype == 'debug'
  user_build_args = ['-g', '-O0']
elif buildtype == 'debugoptimized'
  user_build_args = ['-g', '-O2']
endif
if build_is_debug
  user_build_args += ['-DDEBUG']
else
  user_build_args += ['-DNDEBUG']
endif

boot_nasm_args = ['-f', 'bin']
if build_is_debug
  boot_nasm_args += ['-DDEBUG']
endif

kernel_archive = static_library(
  'kernel_objs',
  kernel_sources,
  include_directories : kernel_inc,
  cpp_args : kernel_common_args + kernel_build_args,
  nasm_args : ['-f', 'elf64'],
)

# Framebuffer hot path at -O2 in every buildtype (debug keeps -g and -DDEBUG).
kernel_video_args = ['-O2']
if build_is_debug
  kernel_video_args += ['-g', '-DDEBUG']
else
  kernel_video_args += ['-DNDEBUG']
endif
kernel_video_objs = static_library(
  'kernel_video_objs',
  [kernel_video_source],
  include_directories : kernel_inc,
  cpp_args : kernel_common_args + kernel_video_args,
)

kernel = custom_target(
  'kernel',
  input : [kernel_archive, kernel_video_objs, linker_script],
  output : 'kernel.elf',
  command : [
    ld_lld,
    '-m',
    'elf_x86_64',
    '-o',
    '@OUTPUT@',
    '-T',
    linker_script,
    '-z',
    'max-page-size=0x1000',
    '-z',
    'noexecstack',
    '-z',
    'relro',
    '-z',
    'now',
    '--gc-sections',
    '--whole-archive',
    kernel_archive,
    kernel_video_objs,
    '--no-whole-archive',
  ],
)

user_c_args = [
  '-std=c11',
  '-ffreestanding',
  '-fno-stack-protector',
  '-fno-pie',
  '-mno-red-zone',
  '-fcf-protection=none',
  '-Wall',
  '-Wextra',
  '-DGIT_COMMIT="@0@"'.format(git_commit),
] + freestanding_warning_args + user_build_args

user_cpp_args = [
  '-ffreestanding',
  '-fno-exceptions',
  '-fno-rtti',
  '-fno-stack-protector',
  '-fno-pie',
  '-fcf-protection=none',
  '-mno-red-zone',
  '-Wall',
  '-Wextra',
  '-DGIT_COMMIT="@0@"'.format(git_commit),
] + freestanding_warning_args + user_build_args

crt0 = static_library(
  'crt0',
  'src/usr/libc/crt0.asm',
  nasm_args : ['-f', 'elf64'],
)

libc = static_library(
  'uni_libc',
  [
    'src/usr/libc/cxx.cpp',
    'src/usr/libc/setjmp.asm',
    'src/usr/libc/ctype.c',
    'src/usr/libc/errno.c',
    'src/usr/libc/fileattrs.c',
    'src/usr/libc/statfs.c',
    'src/usr/libc/links.c',
    'src/usr/libc/getopt.c',
    'src/usr/libc/unistd.c',
    'src/usr/libc/signal.c',
    'src/usr/libc/ioctl.c',
    'src/usr/libc/termios.c',
    'src/usr/libc/pty.c',
    'src/usr/libc/dirent.c',
    'src/usr/libc/netdb.c',
    'src/usr/libc/start.c',
    'src/usr/libc/stdlib.c',
    'src/usr/libc/string.c',
    'src/usr/libc/stdio.c',
    'src/usr/libc/file.c',
    'src/usr/libc/dir.c',
    'src/usr/libc/path.c',
    'src/usr/libc/passwd.c',
    'src/usr/libc/textedit.c',
    'src/usr/libc/socket.c',
    'src/usr/libc/log.c',
    'src/usr/libc/math.c',
    'src/usr/libc/pthread.c',
    'src/usr/libc/time_unios.c',
    'src/usr/libc/time_clock.c',
    'src/usr/libc/time_calendar.c',
    'src/usr/libc/ntp.c',
  ],
  include_directories : user_inc,
  c_args : user_c_args,
  cpp_args : user_cpp_args,
  nasm_args : ['-f', 'elf64'],
)

sysroot = custom_target(
  'sysroot',
  input : [
    crt0,
    libc,
    stage_sysroot_script,
    unios_cc_script,
    user_linker_script,
    files('toolchains/unios.ini.in', 'toolchains/unios.cmake', 'toolchains/unios.site'),
  ] + sysroot_headers,
  output : 'sysroot.stamp',
  command : [
    py,
    stage_sysroot_script,
    '--source-root',
    meson.project_source_root(),
    '--output',
    sysroot_dir,
    '--stamp',
    '@OUTPUT@',
    '--crt0',
    crt0,
    '--libc',
    libc,
    '--ar',
    llvm_ar,
  ],
)

run_target(
  'check-cross',
  command : [py, check_cross_script, '--sysroot', sysroot_dir],
  depends : sysroot,
)

zlib_port = custom_target(
  'ports-zlib',
  input : [sysroot, port_zlib_script, zlib_recipe],
  output : [
    'zlib-example.elf',
    'minigzip.elf',
    'libz.a',
    'zlib-host-fixture.gz',
    'zlib-host-fixture.expected',
    'zlib-LICENSE',
  ],
  command : [
    py,
    port_zlib_script,
    '--recipe', zlib_recipe,
    '--sysroot', sysroot_dir,
    '--work-dir', build_root / 'ports/zlib',
    '--backend', 'both',
    '--example', '@OUTPUT0@',
    '--minigzip', '@OUTPUT1@',
    '--library', '@OUTPUT2@',
    '--fixture', '@OUTPUT3@',
    '--fixture-expected', '@OUTPUT4@',
    '--license', '@OUTPUT5@',
  ],
)
dash_port = custom_target(
  'ports-dash',
  input : [sysroot, port_dash_script, dash_recipe, dash_runtime_script],
  output : ['dash.elf', 'dash-COPYING'],
  command : [
    py,
    port_dash_script,
    '--recipe', dash_recipe,
    '--sysroot', sysroot_dir,
    '--work-dir', build_root / 'ports/dash',
    '--executable', '@OUTPUT0@',
    '--license', '@OUTPUT1@',
  ],
)
make_port = custom_target(
  'ports-make',
  input : [sysroot, port_make_script, make_recipe, make_runtime_script],
  output : ['make.elf', 'make-COPYING'],
  command : [
    py,
    port_make_script,
    '--recipe', make_recipe,
    '--sysroot', sysroot_dir,
    '--work-dir', build_root / 'ports/make',
    '--executable', '@OUTPUT0@',
    '--license', '@OUTPUT1@',
  ],
)
curl_port = custom_target(
  'ports-curl',
  input : [sysroot, port_curl_script, curl_recipe],
  output : ['curl.elf', 'curl-COPYING'],
  command : [
    py,
    port_curl_script,
    '--recipe', curl_recipe,
    '--sysroot', sysroot_dir,
    '--work-dir', build_root / 'ports/curl',
    '--executable', '@OUTPUT0@',
    '--license', '@OUTPUT1@',
  ],
)
alias_target('ports', zlib_port, dash_port, make_port, curl_port)

# The image packer stores identical contents once.
test('mkunifs', py, args: [mkunifs, '--self-test'], suite: 'tools')
test('build-efi-image', py, args: [files('tools/test_build_efi_image.py')], suite: 'tools')

libgui = static_library(
  'uni_libgui',
  [
    'src/usr/libgui/gui.cpp',
    'src/usr/libgui/gui_fd_transfer.cpp',
    'src/usr/libgui/gui_textedit.cpp',
    'src/usr/libgui/font.cpp',
    'src/usr/libgui/image.cpp',
    'src/usr/libgui/gui_pixops.cpp',
    'src/usr/libgui/gui_shape.cpp',
  ],
  include_directories : [kernel_inc, user_inc],
  cpp_args : user_cpp_args,
)

libopticalglass = static_library(
  'uni_libopticalglass',
  ['src/usr/libgui/optical_glass.cpp'],
  include_directories : [kernel_inc, user_inc],
  cpp_args : user_cpp_args,
)

libapp = static_library(
  'uni_libapp',
  [
    'src/usr/libapp/app.cpp',
    'src/usr/libapp/widgets.cpp',
  ],
  include_directories : [kernel_inc, user_inc],
  cpp_args : user_cpp_args,
)

libmedia = static_library(
  'uni_libmedia',
  [
    'src/usr/libmedia/media_audio.c',
    'src/usr/libmedia/media_player.c',
    'src/usr/libmedia/media_image.cpp',
    'src/usr/libmedia/png_codec.cpp',
    'src/usr/libmedia/jpeg_codec.cpp',
    'src/usr/libmedia/bmp_codec.cpp',
    'src/usr/libmedia/gif_codec.cpp',
    'src/usr/libmedia/qoi_codec.cpp',
  ],
  include_directories : [kernel_inc, user_inc],
  c_args : user_c_args,
  cpp_args : user_cpp_args,
)

# Wallpaper decoding is needed only by Settings and the WM. Keeping it out of
# libgui avoids pulling every image codec into every graphical application.
libwallpaper = static_library(
  'uni_libwallpaper',
  ['src/usr/libgui/wallpaper.cpp'],
  include_directories : [kernel_inc, user_inc],
  cpp_args : user_cpp_args,
)

app_sources = {
  'uosh' : ['src/usr/uosh'],
  'init' : ['src/usr/init'],
  'wm' : ['src/usr/wm'],
  'menubar' : ['src/usr/menubar'],
  'dock' : ['src/usr/dock'],
  'files' : ['src/usr/apps/files'],
  'terminal' : ['src/usr/apps/terminal'],
  'latitude' : ['src/usr/apps/latitude'],
  'preferences' : ['src/usr/apps/preferences'],
  'clock' : ['src/usr/apps/clock'],
  'calendar' : ['src/usr/apps/calendar'],
  'calculator' : ['src/usr/apps/calculator'],
  'imageviewer' : ['src/usr/apps/imageviewer'],
  'musicplayer' : ['src/usr/apps/musicplayer'],
  'timesync' : ['src/usr/timesync'],
  'threadtest' : ['src/usr/threadtest'],
  'posixtest' : ['src/usr/posixtest'],
  'jobtest' : ['src/usr/jobtest'],
  'poweroff-smoke' : ['src/usr/poweroff_smoke'],
}

user_apps = {}
user_app_targets = []
foreach app_name, search_roots : app_sources
  output = run_command(
    py,
    list_sources,
    search_roots[0],
    '--glob', '*.cpp',
    '--glob', '*.c',
    '--glob', '*.asm',
    check : true,
  ).stdout().strip()
  source_paths = []
  if output != ''
    source_paths = output.split('\n')
  endif
  app_files = files(source_paths)
  app_link_with = [crt0, libc]
  # Boot self-tests, the shell, and headless services use only crt0 + libc.
  libc_only_apps = ['uosh', 'init', 'threadtest', 'timesync', 'posixtest', 'jobtest', 'poweroff-smoke']
  if not libc_only_apps.contains(app_name)
    app_link_with += [libapp, libgui]
  endif
  # Heavy libraries linked without --whole-archive: only translation units
  # that resolve undefined symbols are pulled into the final binary.
  app_link_with_lazy = []
  if app_name == 'preferences' or app_name == 'wm'
    app_link_with_lazy += [libwallpaper, libmedia]
  elif app_name == 'imageviewer' or app_name == 'files' or app_name == 'threadtest' or app_name == 'musicplayer'
    app_link_with_lazy += [libmedia]
  endif
  if app_name == 'wm' or app_name == 'files'
    app_link_with_lazy += [libopticalglass]
  endif
  app_archive = static_library(
    '@0@_objs'.format(app_name),
    app_files,
    include_directories : [kernel_inc, user_inc],
    c_args : user_c_args,
    cpp_args : user_cpp_args,
    nasm_args : ['-f', 'elf64'],
  )

  app_link_command = [
    ld_lld,
    '-m',
    'elf_x86_64',
    '-o',
    '@OUTPUT@',
    '-T',
    user_linker_script,
    '--whole-archive',
  ]
  foreach link_input : app_link_with
    app_link_command += [link_input]
  endforeach
  app_link_command += [
    app_archive,
    '--no-whole-archive',
  ]
  foreach lazy_lib : app_link_with_lazy
    app_link_command += [lazy_lib]
  endforeach

  app_target = custom_target(
    app_name,
    input : [user_linker_script, app_archive] + app_link_with + app_link_with_lazy,
    output : '@0@.elf'.format(app_name),
    command : app_link_command,
  )
  user_apps += {app_name : app_target}
  user_app_targets += [app_target]
endforeach

# The native core utilities: one multi-call program, staged under every
# command name so shells and scripts find /bin/cat and friends. The boot image
# stores the shared program once.
coreutils_sources = run_command(
  py,
  list_sources,
  'src/usr/coreutils',
  '--glob', '*.c',
  check : true,
).stdout().strip().split('\n')
coreutils_archive = static_library(
  'coreutils_objs',
  files(coreutils_sources),
  include_directories : [kernel_inc, user_inc],
  c_args : user_c_args,
)
coreutils_program = custom_target(
  'coreutils',
  input : [user_linker_script, coreutils_archive, crt0, libc],
  output : 'coreutils.elf',
  command : [
    ld_lld,
    '-m', 'elf_x86_64',
    '-o', '@OUTPUT@',
    '-T', user_linker_script,
    '--whole-archive',
    crt0,
    libc,
    coreutils_archive,
    '--no-whole-archive',
  ],
)
# The command names come from the dispatch table itself.
coreutils_commands = run_command(
  py,
  files('tools/coreutils_commands.py'),
  'src/usr/coreutils/coreutils.c',
  check : true,
).stdout().strip().split('\n')

stage_overlays = []

foreach app_name, app_target : user_apps
  stage_overlays += ['--overlay', 'bin/@0@.elf'.format(app_name), app_target]
  # PATH executables also have a conventional extensionless name. UNIFS
  # deduplicates the contents, so both spellings cost one program in the image.
  stage_overlays += ['--overlay', 'bin/@0@'.format(app_name), app_target]
endforeach

stage_overlays += [
  # The conventional shell name selects the same uosh program, not a second shell.
  '--overlay', 'bin/sh', user_apps['uosh'],
  '--overlay', 'bin/zlib-example.elf', zlib_port[0],
  '--overlay', 'bin/minigzip.elf', zlib_port[1],
  '--overlay', 'usr/share/zlib/host-fixture.gz', zlib_port[3],
  '--overlay', 'usr/share/zlib/host-fixture.expected', zlib_port[4],
  '--overlay', 'usr/share/licenses/zlib/LICENSE', zlib_port[5],
  '--overlay', 'bin/dash.elf', dash_port[0],
  '--overlay', 'bin/dash', dash_port[0],
  '--overlay', 'usr/share/licenses/dash/COPYING', dash_port[1],
  '--overlay', 'usr/share/dash/runtime.sh', dash_runtime_script,
  '--overlay', 'bin/make.elf', make_port[0],
  '--overlay', 'bin/make', make_port[0],
  '--overlay', 'usr/share/licenses/make/COPYING', make_port[1],
  '--overlay', 'usr/share/make/runtime.mk', make_runtime_script,
  '--overlay', 'bin/curl.elf', curl_port[0],
  '--overlay', 'bin/curl', curl_port[0],
  '--overlay', 'usr/share/licenses/curl/COPYING', curl_port[1],
  '--overlay', 'bin/coreutils', coreutils_program,
]
foreach command : coreutils_commands
  stage_overlays += ['--overlay', 'bin/@0@'.format(command), coreutils_program]
endforeach

default_wallpaper = custom_target(
  'default-wallpaper',
  input : [
    wallpaper_package,
    files('assets/wallpapers/wp_light.JPG')[0],
    files('assets/wallpapers/wp_dark.JPG')[0],
  ],
  output : 'default.uowp',
  command : [
    py,
    wallpaper_package,
    '--light',
    files('assets/wallpapers/wp_light.JPG')[0],
    '--dark',
    files('assets/wallpapers/wp_dark.JPG')[0],
    '--output',
    '@OUTPUT@',
  ],
)

stage_overlays += ['--overlay', 'usr/share/wallpapers/default.uowp', default_wallpaper]

demo_track = custom_target(
  'demo-track',
  input : [demo_track_script],
  output : 'demo.wav',
  command : [
    py,
    demo_track_script,
    '--output',
    '@OUTPUT@',
  ],
)

stage_overlays += ['--overlay', 'usr/share/music/demo.wav', demo_track]

# Keep runtime icon silhouettes in sync with their SVG sources. The source
# rootfs carries prebuilt snapshots for convenience, but every build stages the
# freshly generated assets over them so icon fixes reach the boot image.
appicon_sources = run_command(
  py,
  list_sources,
  'appicons',
  '--glob', '*.svg',
  check : true,
).stdout().strip().split('\n')
appicon_assets = custom_target(
  'appicon-assets',
  input : [files('tools/appicon_rasterize.py')[0]] + files(appicon_sources),
  output : 'appicons.stamp',
  command : [
    py,
    files('tools/appicon_rasterize.py')[0],
    '--source-root', meson.project_source_root() / 'appicons',
    '--output-root', build_root / 'generated/appicons',
    '--sizes', '16', '20', '24', '32', '48', '64', '128', '256', '512',
    '--stamp', '@OUTPUT@',
  ],
)
stage_overlays += ['--overlay-tree', 'usr/share/appicons', build_root / 'generated/appicons']

rootfs_stamp = custom_target(
  'stage-rootfs',
  input : user_app_targets + [
    zlib_port,
    dash_port,
    make_port,
    curl_port,
    coreutils_program,
    default_wallpaper,
    demo_track,
    appicon_assets,
  ],
  output : 'rootfs.stamp',
  command : [
    py,
    stage_rootfs_script,
    '--source-rootfs',
    meson.project_source_root() / 'rootfs',
    '--build-rootfs',
    build_root / 'rootfs',
    '--stamp',
    '@OUTPUT@',
  ] + stage_overlays,
  build_always_stale : true,
)

unifs = custom_target(
  'unifs',
  input : [mkunifs, rootfs_stamp],
  output : 'unifs.img',
  command : [py, mkunifs, build_root / 'rootfs', '@OUTPUT@'],
)

nasm_bin = find_program('nasm', required : true)
uefi_build_args = [
  '-target', 'x86_64-pc-windows-msvc',
  '-std=c++20',
  '-ffreestanding',
  '-fshort-wchar',
  '-fno-exceptions',
  '-fno-rtti',
  '-fno-stack-protector',
  '-fno-builtin',
  '-fcf-protection=none',
  '-mno-red-zone',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Wconversion',
  '-Wsign-conversion',
  '-DGIT_COMMIT="@0@"'.format(git_commit),
]
if buildtype == 'debug'
  uefi_build_args += ['-g', '-O0']
elif buildtype == 'debugoptimized'
  uefi_build_args += ['-g', '-O2']
else
  uefi_build_args += ['-O2']
endif
if build_is_debug
  uefi_build_args += ['-DDEBUG']
else
  uefi_build_args += ['-DNDEBUG']
endif

uefi_main_obj = custom_target(
  'uefi-main-obj',
  input : files('src/bootloader/uefi/main.cpp'),
  output : 'uefi_main.obj',
  command : [
    clangxx_bin,
  ] + uefi_build_args + [
    '-I', meson.project_source_root() / 'include',
    '-I', meson.project_source_root() / 'src',
    '-c',
    '@INPUT@',
    '-o',
    '@OUTPUT@',
  ],
)

uefi_handoff_obj = custom_target(
  'uefi-handoff-obj',
  input : files('src/bootloader/uefi/handoff.asm'),
  output : 'uefi_handoff.obj',
  command : [nasm_bin, '-f', 'win64', '@INPUT@', '-o', '@OUTPUT@'],
)

uefi_bootloader = custom_target(
  'uefi-bootloader',
  input : [uefi_main_obj, uefi_handoff_obj],
  output : 'BOOTX64.EFI',
  command : [
    lld_link,
    '/subsystem:efi_application',
    '/entry:efi_main',
    '/machine:x64',
    '/nodefaultlib',
    '/opt:ref',
    '/opt:icf',
    '/out:@OUTPUT@',
    '@INPUT@',
  ],
)

efi_system_image = custom_target(
  'efi-system-image',
  input : [build_efi_image, uefi_bootloader, kernel, unifs],
  output : 'efi.img',
  command : [
    py,
    build_efi_image,
    '--mode',
    'fat',
    '--bootloader',
    uefi_bootloader,
    '--kernel',
    kernel,
    '--unifs',
    unifs,
    '@OUTPUT@',
  ],
)

efi_live_image = custom_target(
  'efi-live-image',
  input : [build_efi_image, uefi_bootloader, kernel, unifs, rootfs_stamp],
  output : 'efi-live.img',
  command : [
    py,
    build_efi_image,
    '--mode', 'fat',
    '--bootloader', uefi_bootloader,
    '--kernel', kernel,
    '--unifs', unifs,
    '--rootfs', build_root / 'rootfs',
    '@OUTPUT@',
  ],
)

boot_disk = custom_target(
  'boot-disk',
  input : [build_efi_image, efi_system_image],
  output : 'boot.img',
  command : [
    py,
    build_efi_image,
    '--mode',
    'disk',
    '--efi-image',
    efi_system_image,
    '@OUTPUT@',
  ],
)

boot_live_disk = custom_target(
  'boot-live-disk',
  input : [build_efi_image, efi_live_image],
  output : 'boot-live.img',
  command : [
    py,
    build_efi_image,
    '--mode', 'disk',
    '--efi-image', efi_live_image,
    '--no-data-partition',
    '@OUTPUT@',
  ],
)

# A sentinel in this alternate rootfs launches the poweroff helper while other
# tasks are live. Normal images never contain the sentinel.
poweroff_smoke_rootfs = custom_target(
  'poweroff-smoke-rootfs',
  input : [stage_rootfs_script, rootfs_stamp, files('tools/qemu_poweroff.marker')],
  output : 'poweroff-rootfs.stamp',
  command : [
    py,
    stage_rootfs_script,
    '--source-rootfs', build_root / 'rootfs',
    '--build-rootfs', build_root / 'poweroff-rootfs',
    '--stamp', '@OUTPUT@',
    '--overlay', 'poweroff-smoke-request', files('tools/qemu_poweroff.marker'),
  ],
)
poweroff_smoke_unifs = custom_target(
  'poweroff-smoke-unifs',
  input : [mkunifs, poweroff_smoke_rootfs],
  output : 'poweroff-smoke-unifs.img',
  command : [py, mkunifs, build_root / 'poweroff-rootfs', '@OUTPUT@'],
)
poweroff_smoke_efi = custom_target(
  'poweroff-smoke-efi',
  input : [build_efi_image, uefi_bootloader, kernel, poweroff_smoke_unifs],
  output : 'poweroff-smoke-efi.img',
  command : [
    py, build_efi_image,
    '--mode', 'fat',
    '--bootloader', uefi_bootloader,
    '--kernel', kernel,
    '--unifs', poweroff_smoke_unifs,
    '@OUTPUT@',
  ],
)
poweroff_smoke_disk = custom_target(
  'poweroff-smoke-disk',
  input : [build_efi_image, poweroff_smoke_efi],
  output : 'poweroff-smoke.img',
  command : [py, build_efi_image, '--mode', 'disk', '--efi-image', poweroff_smoke_efi, '@OUTPUT@'],
)

iso_image = custom_target(
  'iso-image',
  input : [create_iso, efi_system_image, uefi_bootloader, kernel, unifs],
  output : 'uniOS.iso',
  command : [
    py,
    create_iso,
    '--efi-image',
    efi_system_image,
    '--bootloader',
    uefi_bootloader,
    '--kernel',
    kernel,
    '--unifs',
    unifs,
    '@OUTPUT@',
  ],
)

alias_target('iso', iso_image)
alias_target('image', boot_disk)
alias_target('disk-image', boot_disk)
alias_target('usb-image', boot_disk)
alias_target('efi-image', efi_system_image)
alias_target('efi-live', efi_live_image)
alias_target('boot-live', boot_live_disk)
alias_target('live-usb-image', boot_live_disk)

qemu = find_program('qemu-system-x86_64', required : false)
ovmf_code_candidates = [
  'C:\\Program Files\\qemu\\share\\edk2-x86_64-code.fd',
  '/usr/share/OVMF/OVMF_CODE.fd',
  '/usr/share/OVMF/OVMF_CODE_4M.fd',
  '/usr/share/edk2/ovmf/OVMF_CODE.fd',
  '/usr/share/edk2/x64/OVMF_CODE.fd',
  '/usr/share/edk2/x64/OVMF_CODE.4m.fd',
]
ovmf_code = ''
foreach candidate : ovmf_code_candidates
  if ovmf_code == '' and fs.exists(candidate)
    ovmf_code = candidate
  endif
endforeach
if qemu.found() and ovmf_code != '' and fs.exists(ovmf_code)
  qemu_path = qemu.full_path()
  qemu_machine = 'q35'
  if build_machine.system() == 'windows'
    qemu_machine = 'pc'
  endif

  qemu_base_command = [
    qemu_path,
    '-machine',
    qemu_machine,
    '-drive',
    'if=pflash,format=raw,readonly=on,file=@0@'.format(ovmf_code),
    '-m',
    '512M',
    '-device', 'virtio-vga,xres=1920,yres=1080',
    # No implicit QEMU NIC. Networked targets add an explicit e1000 below.
    '-nic', 'none',
  ]
  qemu_kvm = false
  if build_machine.system() == 'linux'
    # /dev/kvm can exist but be inaccessible to the current user (e.g. CI runners); fall back to TCG.
    qemu_kvm = run_command('test', '-r', '/dev/kvm', '-a', '-w', '/dev/kvm', check : false).returncode() == 0
    if qemu_kvm
      qemu_base_command += ['-accel', 'kvm', '-cpu', 'host']
    else
      qemu_base_command += ['-accel', 'tcg', '-cpu', 'max']
    endif
  endif

  smoke_qemu_timeout = '30'
  smoke_qemu_test_timeout = 45
  smoke_smp_qemu_timeout = '45'
  smoke_smp_test_timeout = 60
  smoke_smp4_qemu_timeout = '180'
  smoke_smp4_test_timeout = 195
  smoke_smp8_qemu_timeout = '240'
  smoke_smp8_test_timeout = 255
  if build_machine.system() == 'linux' and not qemu_kvm
    smoke_qemu_timeout = '240'
    smoke_qemu_test_timeout = 270
    smoke_smp_qemu_timeout = '120'
    smoke_smp_test_timeout = 150
    smoke_smp4_qemu_timeout = '480'
    smoke_smp4_test_timeout = 510
    smoke_smp8_qemu_timeout = '600'
    smoke_smp8_test_timeout = 630
  endif
  live_qemu_timeout = smoke_smp4_qemu_timeout
  live_qemu_test_timeout = smoke_smp4_test_timeout
  if qemu_kvm
    live_qemu_timeout = '240'
    live_qemu_test_timeout = 270
  endif

  qemu_disk_boot_command = [
    '-drive',
    'file=@0@,format=raw,if=ide,index=0'.format(boot_disk.full_path()),
  ]
  qemu_iso_boot_command = [
    '-drive',
    'file=@0@,format=raw,if=none,id=bootcd,readonly=on'.format(iso_image.full_path()),
    '-device',
    'ide-cd,drive=bootcd,bootindex=0',
  ]
  qemu_usb_boot_command = [
    '-drive',
    'file=@0@,format=raw,if=none,id=usbstick'.format(boot_disk.full_path()),
    '-device',
    'usb-storage,drive=usbstick,bootindex=0',
  ]
  qemu_esp_usb_boot_command = [
    '-drive',
    'file=@0@,format=raw,if=none,id=esp'.format(efi_system_image.full_path()),
    '-device',
    'usb-storage,drive=esp,bootindex=0',
  ]
  qemu_live_disk_boot_command = [
    '-drive',
    'file=@0@,format=raw,if=ide,index=0'.format(boot_live_disk.full_path()),
  ]
  qemu_live_usb_boot_command = [
    '-drive',
    'file=@0@,format=raw,if=none,id=liveusb'.format(boot_live_disk.full_path()),
    '-device',
    'usb-storage,drive=liveusb,bootindex=0',
  ]
  qemu_usb_devices = [
    '-device',
    'qemu-xhci,id=xhci',
    '-device',
    'usb-kbd,bus=xhci.0',
    '-device',
    'usb-mouse,bus=xhci.0',
  ]


  qemu_net_devices = [
    '-netdev',
    'user,id=net0',
    '-device',
    'e1000,netdev=net0',
  ]

  # Interactive boots get a sound card so the desktop's audio path is
  # exercisable; the default `none` backend keeps QEMU host-independent
  # (silent but fully functional). run-audio swaps in pulseaudio to listen.
  # The smoke suite stays NIC- and sound-free for deterministic CI. The
  # card is AC97: the HDA driver's codec verb exchange times out against
  # QEMU's intel-hda today (see the audio reference page).
  qemu_audio_silent = [
    '-audiodev',
    'driver=none,id=snd0',
    '-device',
    'AC97,audiodev=snd0',
  ]
  qemu_audio_pa = [
    '-audiodev',
    'driver=pa,id=snd0',
    '-device',
    'AC97,audiodev=snd0',
  ]
  qemu_serial_stdio = ['-serial', 'stdio']
  qemu_headless = ['-serial', 'stdio', '-display', 'none']
  qemu_no_reboot = ['-no-reboot']
  # Test boots run hermetic: -snapshot redirects every writable drive to a
  # throwaway overlay, so parallel suite invocations (meson runs tests
  # concurrently) cannot fight over the write lock on the shared boot.img,
  # and no test boot persists state into the image a later boot would see.
  # Interactive run targets keep writing the real image.
  qemu_test_hermetic = ['-snapshot']

  # SMP variants: default run/smoke targets remain single-core.
  qemu_smp2 = ['-smp', '2']
  qemu_smp4 = ['-smp', '4']
  qemu_smp8 = ['-smp', '8']

  run_target(
    'run-qemu',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command,
  )
  run_target(
    'run-qemu-serial',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command + qemu_serial_stdio,
  )
  run_target(
    'run-qemu-headless',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command + qemu_headless,
  )
  run_target(
    'run-qemu-usb',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_disk_boot_command,
  )
  run_target(
    'run-qemu-usb-serial',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_disk_boot_command + qemu_serial_stdio,
  )
  run_target(
    'run-qemu-net',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_net_devices + qemu_disk_boot_command,
  )
  run_target(
    'run-qemu-net-serial',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_net_devices + qemu_disk_boot_command + qemu_serial_stdio,
  )
  run_target(
    'run-qemu-full',
    depends : [boot_disk],
    command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_net_devices + qemu_disk_boot_command + qemu_serial_stdio,
  )
  run_target(
    'run-qemu-esp-usb',
    depends : [efi_system_image],
    command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_esp_usb_boot_command,
  )
  run_target(
    'run-qemu-esp-usb-serial',
    depends : [efi_system_image],
    command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_esp_usb_boot_command + qemu_serial_stdio,
  )
  run_target(
    'run-qemu-esp-usb-headless',
    depends : [efi_system_image],
    command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_esp_usb_boot_command + qemu_headless,
  )

  # Default interactive runs are networked (slirp user networking); the
  # smoke suite's headless target stays NIC-free so default CI is
  # deterministic. Use run-qemu / run-disk for NIC-free interactive boots.
  run_target('run', depends : [boot_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_net_devices + qemu_disk_boot_command)
  run_target('run-serial', depends : [boot_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_net_devices + qemu_disk_boot_command + qemu_serial_stdio)
  run_target('run-headless', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command + qemu_headless)
  run_target('run-disk', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command)
  run_target('run-disk-serial', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command + qemu_serial_stdio)
  run_target('run-disk-headless', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_disk_boot_command + qemu_headless)
  run_target('run-usb', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_usb_boot_command)
  run_target('run-usb-serial', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_usb_boot_command + qemu_serial_stdio)
  run_target('run-usb-headless', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_usb_boot_command + qemu_headless)

  run_target('run-live', depends : [boot_live_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_net_devices + qemu_live_disk_boot_command)
  run_target('run-live-serial', depends : [boot_live_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_net_devices + qemu_live_disk_boot_command + qemu_serial_stdio)
  run_target('run-live-headless', depends : [boot_live_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_live_disk_boot_command + qemu_headless)
  run_target('run-live-usb', depends : [boot_live_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_live_usb_boot_command)
  run_target('run-live-usb-serial', depends : [boot_live_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_live_usb_boot_command + qemu_serial_stdio)
  run_target('run-live-usb-headless', depends : [boot_live_disk],
             command : qemu_base_command + qemu_audio_silent + qemu_usb_devices + qemu_live_usb_boot_command + qemu_headless)

  run_target('run-smp', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_smp2 + qemu_disk_boot_command)
  run_target('run-smp-serial', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_smp2 + qemu_disk_boot_command + qemu_serial_stdio)
  run_target('run-smp-headless', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_smp2 + qemu_disk_boot_command + qemu_headless)
  run_target('run-smp4', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_smp4 + qemu_disk_boot_command)
  run_target('run-smp4-serial', depends : [boot_disk], command : qemu_base_command + qemu_audio_silent + qemu_smp4 + qemu_disk_boot_command + qemu_serial_stdio)
  # Audible interactive boot: same as run-serial but the HDA codec runs on
  # the pulseaudio backend, so the demo track is actually heard. Swap the
  # audiodev for sdl/alsa in this list when the host lacks a pa server.
  run_target('run-audio', depends : [boot_disk],
             command : qemu_base_command + qemu_audio_pa + qemu_net_devices + qemu_disk_boot_command + qemu_serial_stdio)

  qemu_smoke_success_args = [
    '--success',
    'first desktop frame submitted',
  ]
  if build_is_debug
    qemu_smoke_success_args += [
      '--success',
      'ktest suite passed',
      # XFAILs are recorded baseline deviations; FAIL and XPASS are fatal.
      '--success',
      'posixtest baseline=PASS',
    ]
    # The boot-launched /bin/threadtest.elf prints one summary line; its
    # field tokens appear only there (per-scenario log lines use spaces,
    # never =), so they make unambiguous markers without line anchoring.
    qemu_smoke_success_args += [
      '--success', 'create=PASS',
      '--success', 'mutex=PASS',
      '--success', 'cond=PASS',
      '--success', 'join=PASS',
      '--success', 'detach=PASS',
      '--success', 'tls=PASS',
      '--success', 'wavprobe=PASS',
      '--success', 'proc=PASS',
      '--success', 'priv=PASS',
      '--success', 'exec=PASS',
      '--success', 'sig=PASS',
      '--success', 'fault=PASS',
      '--success', 'child=PASS',
      '--success', 'jobs=PASS',
      '--success', 'time=PASS',
      '--success', 'pty=PASS',
      '--success', 'term=PASS',
      '--success', 'libc=PASS',
      '--success', 'stdio=PASS',
      '--success', 'zlib=PASS',
      '--success', 'dash=PASS',
      '--success', 'make=PASS',
      '--success', 'coreutils=PASS',
      '--success', 'filevm=PASS',
      '--success', 'unix=PASS',
      # net and curl are PASS on a networked boot and SKIP otherwise; only
      # their failures are failures everywhere.
      '--fail', 'net=FAIL',
      '--fail', 'curl=FAIL',
    ]
    # The boot teardown audit task's verdict line: proves every kernel
    # task created during boot was reaped and freed.
    qemu_smoke_success_args += [
      '--success', 'task teardown audit: PASS',
    ]
    # Shared continuous-corner geometry, masks and capsule invariants.
    qemu_smoke_success_args += [
      '--success', 'shape self-test: PASS',
    ]
    # SIMD/canvas pixel operations, including padded-stride surface blits.
    qemu_smoke_success_args += [
      '--success', 'pixel op self-test: PASS',
    ]
    # The WM's font rasterizer self-test (outline coverage, subpixel phases,
    # variation instances, cache budget, draw-vs-measure).
    qemu_smoke_success_args += [
      '--success', 'font self-test: PASS',
    ]
    # The shared text-editing core's invariant self-test (cursor/selection,
    # word movement, clipboard transfer, capacity clamping).
    qemu_smoke_success_args += [
      '--success', 'textedit self-test: PASS',
    ]
    # The dock Glass lens map/sampler invariant self-test.
    qemu_smoke_success_args += [
      '--success', 'glass self-test: PASS',
    ]
  endif
  qemu_smoke_fail_args = [
    '--fail', 'ktest failure:',
    '--fail', 'ktest suite failed',
    '--fail', 'UNHANDLED EXCEPTION',
    '--fail', 'KERNEL PANIC',
    # A multi-core test must not degrade to one CPU and then merely time out
    # waiting for its desktop marker. Report the actual bring-up failure.
    '--fail', 'did not come online in time',
    '--fail', 'smp: no APs started',
    '--fail', 'smp: failed to build trampoline page tables',
    '--fail', 'smp: no free low-memory page',
  ]
  if build_is_debug
    qemu_smoke_fail_args += [
      '--fail', 'posixtest baseline=FAIL',
      '--fail', 'result=FAIL',
      '--fail', 'result=XPASS',
      '--fail', 'create=FAIL',
      '--fail', 'mutex=FAIL',
      '--fail', 'cond=FAIL',
      '--fail', 'join=FAIL',
      '--fail', 'detach=FAIL',
      '--fail', 'tls=FAIL',
      '--fail', 'task teardown audit: FAIL',
      '--fail', 'shape self-test: FAIL',
      '--fail', 'pixel op self-test: FAIL',
      '--fail', 'font self-test: FAIL',
      '--fail', 'textedit self-test: FAIL',
      '--fail', 'glass self-test: FAIL',
      # Idle-loop poll-stage irq leak: the debug probe in kmain warns once
      # per offending stage and recovers; a leak must fail, not hang.
      '--fail', 'idle: interrupts disabled',
      '--fail', 'wavprobe=FAIL',
      '--fail', 'proc=FAIL',
      '--fail', 'priv=FAIL',
      '--fail', 'exec=FAIL',
      '--fail', 'sig=FAIL',
      '--fail', 'fault=FAIL',
      '--fail', 'child=FAIL',
      '--fail', 'jobs=FAIL',
      '--fail', 'time=FAIL',
      '--fail', 'pty=FAIL',
      '--fail', 'term=FAIL',
      '--fail', 'libc=FAIL',
      '--fail', 'stdio=FAIL',
      '--fail', 'zlib=FAIL',
      '--fail', 'dash=FAIL',
      '--fail', 'make=FAIL',
      '--fail', 'coreutils=FAIL',
      '--fail', 'filevm=FAIL',
      '--fail', 'unix=FAIL',
    ]
  endif

  test(
    'qemu-smoke',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_qemu_timeout,
    ] + qemu_smoke_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke',
    timeout : smoke_qemu_test_timeout,
  )

  # RAM above 4 GiB changes the boot identity map and exercises user address
  # allocation next to it. Two cores also cover low-address AP page tables.
  # Release boots suppress the SMP log, so only debug can require its marker.
  qemu_highmem_success_args = qemu_smoke_success_args
  if build_is_debug
    qemu_highmem_success_args += ['--success', 'smp: scheduler ready on 2 CPUs']
  endif
  # The later -m overrides the base command's 512M.
  test(
    'qemu-smoke-highmem',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_qemu_timeout,
    ] + qemu_highmem_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + ['-m', '8G'] + qemu_smp2 + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke',
    timeout : smoke_qemu_test_timeout,
  )

  # Boot the actual El Torito image with no hard disk attached. The ISO uses
  # the same efi.img as the disk tests, so these specifically cover firmware
  # CD discovery and the no-persistent-volume boot path.
  test(
    'qemu-smoke-iso',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_qemu_timeout,
    ] + qemu_smoke_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_iso_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [iso_image],
    suite : 'smoke',
    # Do not starve the guest's wall-clock-sensitive userspace scenarios by
    # running four QEMU instances concurrently on a small CI host.
    is_parallel : false,
    timeout : smoke_qemu_test_timeout,
  )

  test(
    'qemu-smoke-iso-highmem',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_qemu_timeout,
    ] + qemu_highmem_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + ['-m', '8G'] + qemu_smp2 + qemu_iso_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [iso_image],
    suite : 'smoke',
    is_parallel : false,
    timeout : smoke_qemu_test_timeout,
  )

  # Opt-in xHCI/ISO coverage. Besides real controller enumeration, the debug
  # kernel suite reconstructs and frees raw DMA ownership records, covering
  # the slot-cleanup path used by hardware retries and disconnects.
  test(
    'qemu-smoke-iso-xhci',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_smp_qemu_timeout,
    ] + qemu_smoke_success_args + qemu_smoke_fail_args + [
      '--fail', 'invalid free of frame 0xfffffe',
      '--',
    ] + qemu_base_command + qemu_usb_devices + qemu_iso_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [iso_image],
    suite : 'smoke-usb',
    is_parallel : false,
    timeout : smoke_smp_test_timeout,
  )

  # Opt-in SMP smoke: meson test -C build/debug --suite smoke-smp
  test(
    'qemu-smoke-smp',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_smp_qemu_timeout,
    ] + qemu_smoke_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_smp2 + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke-smp',
    timeout : smoke_smp_test_timeout,
  )

  if build_is_debug
    # A real guest-initiated ACPI poweroff with live tasks and pending storage
    # writeback. Natural QEMU exit is required; serial markers alone do not pass.
    test(
      'qemu-smoke-poweroff',
      py,
      args : [
        qemu_smoke,
        '--timeout', smoke_smp_qemu_timeout,
        '--expect-exit', '0',
        '--success', 'poweroff smoke: requesting',
        '--success', 'system powering off',
        '--success', 'acpi: starting shutdown sequence',
      ] + qemu_smoke_fail_args + [
        '--',
      ] + qemu_base_command + qemu_smp2 + [
        '-drive', 'file=@0@,format=raw,if=ide,index=0'.format(poweroff_smoke_disk.full_path()),
      ] + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
      depends : [poweroff_smoke_disk],
      suite : 'smoke-poweroff',
      is_parallel : false,
      timeout : smoke_smp_test_timeout,
    )
  endif

  qemu_live_success_args = qemu_smoke_success_args
  qemu_live_fail_args = qemu_smoke_fail_args
  if build_is_debug
    qemu_live_success_args += ['--success', 'live FAT32 root mounted from', '--success', 'live=PASS']
    qemu_live_fail_args += ['--fail', 'live=FAIL']
  endif
  test(
    'qemu-smoke-live',
    py,
    args : [
      qemu_smoke,
      '--timeout', live_qemu_timeout,
    ] + qemu_live_success_args + qemu_live_fail_args + [
      '--',
    ] + qemu_base_command + qemu_usb_devices + qemu_live_usb_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_live_disk],
    suite : 'smoke-live',
    is_parallel : false,
    timeout : live_qemu_test_timeout,
  )

  if build_is_debug
    test(
      'qemu-smoke-live-persistence',
      py,
      args : [
        files('tools/qemu_live_persistence.py'),
        '--image', boot_live_disk,
        '--work-image', build_root / 'live-persistence.img',
        '--qemu-smoke', qemu_smoke,
        '--etc-passwd', build_root / 'rootfs/etc/passwd',
        '--timeout', live_qemu_timeout,
        '--',
      ] + qemu_base_command + qemu_usb_devices + [
        '-drive', 'file={image},format=raw,if=none,id=liveusb',
        '-device', 'usb-storage,drive=liveusb,bootindex=0',
      ] + qemu_headless + qemu_no_reboot,
      depends : [boot_live_disk],
      suite : 'smoke-live',
      is_parallel : false,
      timeout : 2 * live_qemu_test_timeout,
    )

    test(
      'qemu-smoke-live-invalid-marker',
      py,
      args : [
        files('tools/qemu_live_persistence.py'),
        '--image', boot_live_disk,
        '--work-image', build_root / 'live-invalid-marker.img',
        '--qemu-smoke', qemu_smoke,
        '--etc-passwd', build_root / 'rootfs/etc/passwd',
        '--reject-trailing-marker',
        '--timeout', live_qemu_timeout,
        '--',
      ] + qemu_base_command + qemu_usb_devices + [
        '-drive', 'file={image},format=raw,if=none,id=liveusb',
        '-device', 'usb-storage,drive=liveusb,bootindex=0',
      ] + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
      depends : [boot_live_disk],
      suite : 'smoke-live',
      is_parallel : false,
      timeout : live_qemu_test_timeout,
    )
  endif

  # Opt-in audio smoke: meson test -C build/debug --suite smoke-audio
  # Boots with the silent AC97 card attached so the ktest soundstream
  # branch actually runs; its PASS marker gates this suite. In a release
  # tree the marker never prints, so the test reduces to the plain boot.
  test(
    'qemu-smoke-audio',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_qemu_timeout,
    ] + qemu_smoke_success_args + [
      '--success',
      'soundstream ktest: PASS',
    ] + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_audio_silent + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke-audio',
    timeout : smoke_qemu_test_timeout,
  )

  # Network smoke: meson test -C build/debug --suite smoke-net
  # Boots with slirp user networking against host-side HTTP and NTP servers
  # (tools/smoke_net.py) and asserts the debug net self-test summary:
  # DHCP + ARP + ICMP ping + a real TCP HTTP download + an SNTP exchange that
  # disciplines the wall clock. The net markers only exist in debug builds
  # (#ifdef DEBUG self-test), so they gate like the ktest marker does; in a
  # release tree this reduces to the desktop-frame marker.
  smoke_net = files('tools/smoke_net.py')[0]
  # Field tokens like "ping=PASS" appear only in the self-test summary line
  # (the per-leg log lines use spaces, never '='), so they make unambiguous
  # markers without line anchoring.
  qemu_smoke_net_args = qemu_smoke_success_args
  if build_is_debug
    qemu_smoke_net_args += [
      '--success',
      'arp=PASS',
      '--success',
      'ping=PASS',
      '--success',
      'http=PASS',
      '--success',
      'ntp=PASS',
      # The userspace socket self-test (threadtest) needs the host servers too.
      '--success',
      'net=PASS',
      '--success',
      'curl=PASS',
      '--fail',
      'curl=SKIP',
      '--fail',
      'arp=FAIL',
      '--fail',
      'ping=FAIL',
      '--fail',
      'http=FAIL',
      '--fail',
      'ntp=FAIL',
    ]
  endif
  test(
    'qemu-smoke-net',
    py,
    args : [
      smoke_net,
      '--qemu-smoke',
      qemu_smoke,
      '--timeout',
      smoke_smp_qemu_timeout,
    ] + qemu_smoke_net_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_net_devices + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke-net',
    timeout : smoke_smp_test_timeout,
  )

  test(
    'qemu-smoke-smp4',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_smp4_qemu_timeout,
      '--success',
      'smp: scheduler ready on 4 CPUs',
    ] + qemu_smoke_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_smp4 + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke-smp4',
    timeout : smoke_smp4_test_timeout,
  )

  test(
    'qemu-smoke-smp8',
    py,
    args : [
      qemu_smoke,
      '--timeout',
      smoke_smp8_qemu_timeout,
      '--success',
      'smp: scheduler ready on 8 CPUs',
    ] + qemu_smoke_success_args + qemu_smoke_fail_args + [
      '--',
    ] + qemu_base_command + qemu_smp8 + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
    depends : [boot_disk],
    suite : 'smoke-smp8',
    timeout : smoke_smp8_test_timeout,
  )

  run_target(
    'smp-soak',
    depends : [boot_disk],
    command : [py, qemu_smoke, '--timeout', '180', '--hold', '5', '--repeat', '4',
               '--success', 'smp: scheduler ready on 4 CPUs', '--success', 'ktest suite passed',
               '--fail', 'ktest suite failed', '--fail', 'KERNEL PANIC', '--'] +
              qemu_base_command + qemu_audio_silent + qemu_smp4 + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
  )

  run_target(
    'smp8-soak',
    depends : [boot_disk],
    command : [py, qemu_smoke, '--timeout', smoke_smp8_qemu_timeout, '--hold', '5', '--repeat', '4',
               '--success', 'smp: scheduler ready on 8 CPUs'] + qemu_smoke_success_args + qemu_smoke_fail_args + ['--'] +
              qemu_base_command + qemu_audio_silent + qemu_smp8 + qemu_disk_boot_command + qemu_headless + qemu_no_reboot + qemu_test_hermetic,
  )
endif

run_target(
  'wiki',
  command : [
    py,
    docs_site,
    '--source',
    meson.project_source_root() / 'docs' / 'reference',
    '--dest',
    build_root / 'wiki',
  ],
)

clang_format = find_program('clang-format', required : false)
if clang_format.found()
  format_files_output = run_command(
    py,
    list_sources,
    'src',
    '--glob', '*.cpp',
    '--glob', '*.h',
    check : true,
  ).stdout().strip()
  include_files_output = run_command(
    py,
    list_sources,
    'include',
    '--glob', '*.h',
    check : true,
  ).stdout().strip()
  format_files = []
  if format_files_output != ''
    foreach source_file : format_files_output.split('\n')
      format_files += [meson.project_source_root() / source_file]
    endforeach
  endif
  if include_files_output != ''
    foreach include_file : include_files_output.split('\n')
      format_files += [meson.project_source_root() / include_file]
    endforeach
  endif
  if format_files.length() > 0
    run_target('format', command : [clang_format, '-i'] + format_files)
  endif
endif

cppcheck = find_program('cppcheck', required : false)
if cppcheck.found()
  run_target(
    'lint',
    command : [cppcheck, '--enable=all', '--suppress=missingIncludeSystem', '--error-exitcode=1', '-D__asm__(x)=', meson.project_source_root() / 'src', meson.project_source_root() / 'include'],
  )
endif

clang_tidy = find_program('clang-tidy', required : false)
if clang_tidy.found()
  cpp_only_output = run_command(
    py,
    list_sources,
    'src',
    '--glob', '*.cpp',
    check : true,
  ).stdout().strip()
  cpp_only_files = []
  if cpp_only_output != ''
    foreach cpp_file : cpp_only_output.split('\n')
      cpp_only_files += [meson.project_source_root() / cpp_file]
    endforeach
  endif
  if cpp_only_files.length() > 0
    run_target(
      'analyze',
      command : [clang_tidy, '-p', meson.project_build_root()] + cpp_only_files,
    )
  endif
endif
