project(
    'cz-ream',
    'c','cpp',
    version : run_command('cat', files('./VERSION'), check : false).stdout().strip(),
    meson_version: '>= 0.60.0',
    default_options: [
        'warning_level=2',
        'buildtype=release',
        'cpp_std=c++20'])
NAME='Ream'
VERSION_MAJOR = meson.project_version().split('.')[0]
VERSION_MINOR = meson.project_version().split('.')[1]
VERSION_PATCH = meson.project_version().split('.')[2]
VERSION_BUILD = run_command('cat', './BUILD', check : false).stdout()
HEADERS_INSTALL_PATH = join_paths(get_option('prefix'), get_option('includedir'), 'CZ/Ream')
CONF_FILE_NAME = 'CZ' + NAME + 'Version.h'

conf = configuration_data()
conf.set('VERSION_MAJOR', VERSION_MAJOR)
conf.set('VERSION_MINOR', VERSION_MINOR)
conf.set('VERSION_PATCH', VERSION_PATCH)
conf_file = configure_file(
    input : 'src/CZ/Ream/' + CONF_FILE_NAME +'.in',
    output : CONF_FILE_NAME,
    configuration : conf)

install_data(
    conf_file,
    install_dir: HEADERS_INSTALL_PATH)

# -------------- DEPENDENCIES --------------

cpp             = meson.get_compiler('cpp')
pkg             = import('pkgconfig')
cz_core_dep     = dependency('cz-core', fallback:['cz-core', 'cz_core_dep'])
cz_skia_dep     = dependency('cz-skia', fallback:['cz-skia', 'cz_skia_dep'], include_type: 'system')
wayland_client_dep = dependency('wayland-client')
wayland_egl_dep = dependency('wayland-egl')
egl_dep         = dependency('egl', version: '>= 1.5')
gles2_dep       = dependency('glesv2', version: '>= 3.2')
gbm_dep         = dependency('gbm', version: '>= 23.2.1')
# Header-only: Boost.Container's flat_set (see RDRMFormat.h). Just the header is checked: Meson's
# Boost lookup fails where only Boost's headers are installed (e.g. Ubuntu 26.04's libboost-dev)
cpp.has_header('boost/container/flat_set.hpp', required: true)
boost_dep       = declare_dependency()
drm_dep         = dependency('libdrm', version: '>= 2.4.113')
drm_headers_dep = drm_dep.partial_dependency(compile_args: true, includes: true)
vulkan_dep      = dependency('vulkan', version: '>= 1.1')

deps = [
    cz_core_dep,
    cz_skia_dep,
    wayland_client_dep,
    wayland_egl_dep,
    egl_dep,
    gles2_dep,
    gbm_dep,
    boost_dep,
    drm_dep,
    drm_headers_dep,
    vulkan_dep
]

# -------------- HEADERS --------------

header_dirs = [
    ['src/CZ/Ream',     ''],
    ['src/CZ/Ream/DRM', 'DRM'],
    ['src/CZ/Ream/RS',  'RS'],
    ['src/CZ/Ream/GL',  'GL'],
    ['src/CZ/Ream/VK',  'VK'],
    ['src/CZ/Ream/WL',  'WL'],
    ['src/CZ/Ream/GBM', 'GBM'],
    ['src/CZ/Ream/EGL', 'EGL'],
    ['src/CZ/Ream/SK',  'SK'],
    ['src/CZ/Ream/OF',  'OF']
]

foreach header_dir : header_dirs
    header_files = run_command('find', header_dir[0], '-type', 'f', '-name', '*.h', '-maxdepth', '1', check : false).stdout().strip().split('\n')
    install_headers(header_files, install_dir : join_paths(HEADERS_INSTALL_PATH, header_dir[1]))
endforeach

# -------------- SHADERS (GLSL -> embedded SPIR-V) --------------

glslc = find_program('glslc')
shader_names = ['painter.vert', 'color.frag', 'image.frag', 'effect.frag']
shader_headers = []

foreach s : shader_names
    shader_headers += custom_target(
        s + '.spv.h',
        input  : join_paths('src/CZ/Ream/VK/shaders', s),
        output : s.replace('.', '_') + '.spv.h',
        command: [glslc, '-O', '--target-env=vulkan1.1', '-mfmt=num', '@INPUT@', '-o', '@OUTPUT@'])
endforeach

# -------------- WAYLAND PROTOCOLS (client) --------------
# Generate the linux-dmabuf-v1 client glue so the Wayland platform can query the
# compositor's advertised main_device (used to pick a matching Vulkan physical device).

wl_scanner       = find_program('wayland-scanner')
wl_protocols_dep = dependency('wayland-protocols', version: '>= 1.24')
wl_protocols_dir = wl_protocols_dep.get_variable(pkgconfig: 'pkgdatadir')

dmabuf_xml = join_paths(wl_protocols_dir, 'stable', 'linux-dmabuf', 'linux-dmabuf-v1.xml')

dmabuf_client_header = custom_target('linux-dmabuf-v1-client-protocol.h',
    input  : dmabuf_xml,
    output : 'linux-dmabuf-v1-client-protocol.h',
    command: [wl_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

dmabuf_client_code = custom_target('linux-dmabuf-v1-protocol.c',
    input  : dmabuf_xml,
    output : 'linux-dmabuf-v1-protocol.c',
    command: [wl_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

wl_protocols = [dmabuf_client_header, dmabuf_client_code]

# -------------- LIBRARY --------------

cz_ream = library(
    'cz-ream',
    sources : run_command('find', './src/CZ', '-type', 'f', '-name', '*[.cpp,.c]', check : false).stdout().strip().split('\n') + shader_headers + wl_protocols,
    include_directories : ['src'],
    dependencies : deps,
    soversion: VERSION_MAJOR,
    install : true)

cz_ream_dep = declare_dependency(
    dependencies: deps,
    include_directories : ['src', 'src/CZ','src/CZ/Ream'],
    link_with : cz_ream)

pkg.generate(
    cz_ream,
    name: 'cz-ream',
    description: 'C++ graphics library for Linux',
    version: meson.project_version(),
    filebase: 'cz-ream',
    libraries: deps,
    subdirs:'CZ/Ream')

subdir('src/examples/cz-ream-wl-swapchain')
