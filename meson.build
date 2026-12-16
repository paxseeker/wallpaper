project('wallpaper', 'c')

fs = import('fs')

sources = files('src/main.c',
  'src/wayland.c',
  'src/output.c')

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

executable(
  'wallpaper',
  sources + proto_src,
  proto_hdr,
  include_directories: include_directories('./include'),
  dependencies: [dep_wayland],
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
