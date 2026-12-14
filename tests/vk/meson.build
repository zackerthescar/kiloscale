test_init = executable('test_vk_init', 'test_init.c', include_directories: r600_inc,
                       link_with: r600_vk_lib, dependencies: [vulkan, m])
test('vk_init', test_init)
test_tiling = executable('test_vk_tiling', 'test_tiling.c', include_directories: r600_inc,
                         link_with: r600_vk_lib, dependencies: [vulkan, m])
test('vk_tiling', test_tiling)
test_draw = executable('test_vk_draw', 'test_draw.c', include_directories: [r600_inc, include_directories('../isa')],
                       link_with: r600_vk_lib, dependencies: [vulkan, m])
test('vk_draw', test_draw, timeout: 60)
r600vk_replay = executable('r600vk-replay', 'replay.c', include_directories: r600_inc,
                          link_with: r600_vk_lib, dependencies: [vulkan, m])
subdir('video')
