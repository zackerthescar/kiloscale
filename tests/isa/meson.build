# owned by shader agent
isa_test_inc = include_directories('.')
test_disasm = executable('test_disasm', 'test_disasm.c', include_directories: [r600_inc, isa_test_inc],
                         link_with: r600_isa_lib)
test('isa-disasm', test_disasm, args: [files('golden/xf86_disasm.txt')])
