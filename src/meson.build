# Included by QEMU as hw/display/r600/meson.build (see scripts/integrate-qemu.sh).
# Each component directory appends to its own list; never edit another component's list.
r600_qemu_files = []
r600_isa_files = []
r600_vk_files = []
r600_inc = include_directories('.', 'isa', 'vk', 'common')
subdir('qemu')
subdir('isa')
subdir('vk')

r600_vulkan = dependency('vulkan', required: false)
r600_cargs = ['-DR600_HAVE_VULKAN=' + (r600_vulkan.found() ? '1' : '0')]
r600_lib = static_library('r600-libs', r600_isa_files + r600_vk_files,
                          include_directories: r600_inc,
                          c_args: r600_cargs,
                          dependencies: [r600_vulkan],
                          pic: true)
r600_dep = declare_dependency(link_with: r600_lib, include_directories: r600_inc,
                              compile_args: r600_cargs, dependencies: [r600_vulkan])
system_ss.add(when: 'CONFIG_R600', if_true: [r600_qemu_files, pixman, r600_dep])
