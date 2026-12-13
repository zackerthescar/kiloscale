# Standalone build of the QEMU-independent components + unit tests.
#   meson setup .build/tests && ninja -C .build/tests test
project('kiloscale', 'c', default_options: ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'])
r600_qemu_files = []
r600_isa_files = []
r600_vk_files = []
r600_inc = include_directories('src', 'src/isa', 'src/vk', 'src/common')
subdir('src/isa')
subdir('src/vk')
vulkan = dependency('vulkan', required: false)
r600_cargs = ['-DR600_HAVE_VULKAN=' + (vulkan.found() ? '1' : '0')]
m = meson.get_compiler('c').find_library('m', required: false)
r600_isa_lib = static_library('r600isa', r600_isa_files, include_directories: r600_inc, c_args: r600_cargs, dependencies: [m])
r600_vk_lib = static_library('r600vk', r600_vk_files, include_directories: r600_inc, c_args: r600_cargs,
                             dependencies: [vulkan, m], link_with: r600_isa_lib)
spirv_val = find_program('spirv-val', required: false)
subdir('tests')
