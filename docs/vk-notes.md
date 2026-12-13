# vk notes
- RTX 4090 (NV 620.73): VK_EXT_external_memory_host works; a 256 MiB anonymous mmap (page aligned) imports as a
  VkBuffer with SHADER_DEVICE_ADDRESS usage; device address obtained. Test: tests/vk/test_init.c
  (`meson setup .build/vk-tests; ninja -C .build/vk-tests test`).
- Requirement: vram pointer and size must be multiples of minImportedHostPointerAlignment (4096 typical) else mirror path.
- API draft: src/vk/r600vk.h (r600_draw = full register snapshot, host iface callbacks gpu_to_vram/read_gpu_mem).
