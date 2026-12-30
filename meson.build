project(
  'infiniland',
  'c',
  version: '0.2.3',
  license: 'MIT',
  default_options: [
    'c_std=c11',
    'warning_level=2',
    'werror=false',
  ],
)

add_project_arguments(
  [
    '-DWLR_USE_UNSTABLE',
    '-D_POSIX_C_SOURCE=200809L',
    '-DINFINILAND_VERSION="' + meson.project_version() + '"',
  ],
  language: 'c',
)

cc = meson.get_compiler('c')

wlroots_dep = dependency('wlroots-0.20')
wayland_server_dep = dependency('wayland-server')
wayland_protos_dep = dependency('wayland-protocols')
xkbcommon_dep = dependency('xkbcommon')
pixman_dep = dependency('pixman-1')
libdrm_dep = dependency('libdrm')
systemd_dep = dependency('libsystemd')
pipewire_dep = dependency('libpipewire-0.3')
cairo_dep = dependency('cairo')
pangocairo_dep = dependency('pangocairo')
glib_dep = dependency('glib-2.0')
gdk_pixbuf_dep = dependency('gdk-pixbuf-2.0')
rsvg_dep = dependency('librsvg-2.0')
xcb_dep = dependency('xcb')
threads_dep = dependency('threads')
dl_dep = cc.find_library('dl', required: false)
math_dep = cc.find_library('m', required: false)

wayland_scanner = find_program('wayland-scanner')
wl_protocol_dir = wayland_protos_dep.get_variable('pkgdatadir')

xdg_shell_xml = wl_protocol_dir / 'stable/xdg-shell/xdg-shell.xml'
xdg_shell_header = custom_target(
  'xdg-shell-protocol.h',
  input: xdg_shell_xml,
  output: 'xdg-shell-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)

layer_shell_xml = files('protocols/wlr-layer-shell-unstable-v1.xml')
layer_shell_header = custom_target(
  'wlr-layer-shell-unstable-v1-protocol.h',
  input: layer_shell_xml,
  output: 'wlr-layer-shell-unstable-v1-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)

inc = include_directories('include')

sources = files(
  'src/main.c',
  'src/core/server.c',
  'src/core/config.c',
  'src/core/screencast.c',
  'src/core/system.c',
  'src/core/sensors.c',
  'src/core/persistence.c',
  'src/core/util.c',
  'src/canvas/canvas.c',
  'src/canvas/notes.c',
  'src/shell/view.c',
  'src/shell/xwayland.c',
  'src/shell/layer.c',
  'src/shell/launcher.c',
  'src/shell/overview.c',
  'src/shell/bluetooth_panel.c',
  'src/shell/network_panel.c',
  'src/shell/mixer_panel.c',
  'src/shell/power_panel.c',
  'src/shell/lockscreen.c',
  'src/shell/weather_widget.c',
  'src/shell/progress_widget.c',
  'src/shell/aquarium_widget.c',
  'src/shell/notif_widget.c',
  'src/shell/widgets.c',
  'src/output/output.c',
  'src/render/background.c',
  'src/render/font.c',
  'src/render/render.c',
  'src/input/input.c',
  'src/input/touch.c',
  'src/input/tablet.c',
  'src/input/gamepad.c',
  'src/input/osk.c',
  'src/input/text_input.c',
)

executable(
  'infiniland',
  [sources, xdg_shell_header, layer_shell_header],
  include_directories: inc,
  dependencies: [
    wlroots_dep,
    wayland_server_dep,
    xkbcommon_dep,
    pixman_dep,
    libdrm_dep,
    systemd_dep,
    pipewire_dep,
    cairo_dep,
    pangocairo_dep,
    glib_dep,
    gdk_pixbuf_dep,
    rsvg_dep,
    xcb_dep,
    threads_dep,
    dl_dep,
    math_dep,
  ],
  install: true,
)

if not meson.is_cross_build()
  test_canvas = executable(
    'test_canvas',
    files('tests/test_canvas.c', 'src/canvas/canvas.c', 'src/canvas/notes.c'),
    include_directories: inc,
    dependencies: [math_dep],
  )
  test('canvas math and transforms', test_canvas)

  test_util = executable(
    'test_util',
    files('tests/test_util.c', 'src/core/util.c'),
    include_directories: inc,
    dependencies: [math_dep],
  )
  test('shared util helpers', test_util)
endif
