project('wallpaper', 'c')

fs = import('fs')

sources = files('src/main.c',
  'src/client.c',
  'src/cli.c',
  'src/daemon.c',
  'src/server.c',
  'src/runtime.c',
  'src/config.c',
  'src/ipc.c',
  'src/playback.c',
  'src/wayland.c',
  'src/output.c',
  'src/video.c',
  'src/gpu.c',
  'src/yuv.c',
  'src/render_core.c',
  'src/output_surface.c',
  'src/cuda_gl.c',
  'src/cover.c')

wayland_scanner = find_program('wayland-scanner')

protocol_xmls = [
  'protocol/wlr-layer-shell-unstable-v1.xml',
  'protocol/viewporter.xml',
  'protocol/xdg-shell.xml',
]

proto_src = []
proto_hdr = []

foreach xml : protocol_xmls
  basename = xml.split('/')[-1]
  name = basename.split('.')[0]

  hdr = custom_target(
    name + '_client_header',
    output: name + '-client.h',
    input: xml,
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )

  src = custom_target(
    name + '_private_code',
    output: name + '-code.c',
    input: xml,
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )

  proto_hdr += hdr
  proto_src += src
endforeach

dep_wayland = dependency('wayland-client')
dep_avformat = dependency('libavformat')
dep_avcodec = dependency('libavcodec')
dep_avutil = dependency('libavutil')
dep_swscale = dependency('libswscale')
dep_egl = dependency('egl')
dep_glesv2 = dependency('glesv2')
dep_wayland_egl = dependency('wayland-egl')
dep_libdrm = dependency('libdrm')
cc = meson.get_compiler('c')
dep_m = cc.find_library('m', required: false)

executable(
  'wallpaper',
  sources + proto_src,
  proto_hdr,
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland, dep_avformat, dep_avcodec, dep_avutil,
    dep_swscale, dep_egl, dep_glesv2, dep_wayland_egl, dep_libdrm],
  install: true,
)

cover_test = executable(
  'test_cover',
  ['tests/test_cover.c', 'src/cover.c'],
  include_directories: include_directories('./include'),
)
test('cover', cover_test)

output_test = executable(
  'test_output',
  ['tests/test_output.c', 'src/output.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
)
test('output', output_test)

yuv_test = executable(
  'test_yuv',
  ['tests/test_yuv.c', 'src/yuv.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_m],
)
test('yuv', yuv_test)

gpu_test = executable(
  'test_gpu',
  ['tests/test_gpu.c', 'src/gpu.c'],
  include_directories: include_directories('./include'),
)
test('gpu', gpu_test)

ipc_test = executable(
  'test_ipc',
  ['tests/test_ipc.c', 'src/ipc.c'],
  include_directories: include_directories('./include'),
)
test('ipc', ipc_test)

playback_test = executable(
  'test_playback',
  ['tests/test_playback.c', 'src/playback.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
)
test('playback', playback_test)

cli_test = executable(
  'test_cli',
  ['tests/test_cli.c', 'src/cli.c', 'src/gpu.c'],
  include_directories: include_directories('./include'),
)
test('cli', cli_test)

runtime_test = executable(
  'test_runtime',
  ['tests/test_runtime.c', 'src/runtime.c'],
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
)
test('runtime', runtime_test)

config_test = executable(
  'test_config',
  ['tests/test_config.c', 'src/config.c', 'src/gpu.c'],
  include_directories: include_directories('./include'),
)
test('config', config_test)

server_test = executable(
  'test_server',
  ['tests/test_server.c', 'src/server.c', 'src/ipc.c'],
  include_directories: include_directories('./include'),
)
test('server', server_test)
