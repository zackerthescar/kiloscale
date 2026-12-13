test_init = executable('test_vk_init', 'test_init.c', include_directories: r600_inc,
                       link_with: r600_vk_lib, dependencies: [vulkan, m])
test('vk_init', test_init)
