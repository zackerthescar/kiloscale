# owned by shader agent
isa_test_inc = include_directories('.')
test_disasm = executable('test_disasm', 'test_disasm.c', include_directories: [r600_inc, isa_test_inc],
                         link_with: r600_isa_lib)
test('isa-disasm', test_disasm, args: [files('golden/xf86_disasm.txt')])

test_translate = executable('test_translate', 'test_translate.c', include_directories: [r600_inc, isa_test_inc],
                            link_with: r600_isa_lib, dependencies: [m])
if spirv_val.found()
  test('isa-translate-xf86', test_translate, args: [spirv_val.full_path(), meson.current_build_dir()])
endif

if vulkan.found()
  test_exec = executable('test_exec', ['test_exec.c', 'vkrun.c'], include_directories: [r600_inc, isa_test_inc],
                         link_with: r600_isa_lib, dependencies: [m, vulkan],
                         c_args: ['-Wno-missing-field-initializers', '-Wno-unused-variable'])
  test('isa-exec-gpu', test_exec, timeout: 120)   # exit 77 (skip) if no Vulkan 1.3 device
endif

test_fuzz = executable('test_fuzz', 'test_fuzz.c', include_directories: [r600_inc, isa_test_inc], link_with: r600_isa_lib,
                       dependencies: [m])
test('isa-fuzz', test_fuzz, args: ['3000'], timeout: 120)

test_dump = executable('test_dump', 'test_dump.c', include_directories: [r600_inc, isa_test_inc], link_with: r600_isa_lib,
                       dependencies: [m])
test('isa-dump', test_dump, args: [meson.current_build_dir()])

# replay tool: re-translate (and validate) dumps; guest captures checked into tests/isa/dumps/ become regression tests
r600isa_replay = executable('r600isa-replay', 'r600isa_replay.c', include_directories: [r600_inc], link_with: r600_isa_lib,
                            dependencies: [m])
replay_dumps = run_command('sh', '-c', 'ls ' + meson.current_source_dir() + '/dumps/*.r6sd 2>/dev/null || true',
                           check: false).stdout().split()
if replay_dumps.length() > 0 and spirv_val.found()
  test('isa-replay-dumps', r600isa_replay, args: ['-q', '-o', meson.current_build_dir(), '-v', spirv_val.full_path()] + replay_dumps)
endif
