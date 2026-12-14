test_h264 = executable('test_h264', 'test_h264.c', include_directories: r600_inc,
                       link_with: r600_vk_lib, dependencies: [vulkan, m])
ffmpeg = find_program('ffmpeg', required: false)
if ffmpeg.found()
  test('vk_video_h264', find_program('run_h264.sh'), args: [test_h264, ffmpeg], timeout: 300)
endif
