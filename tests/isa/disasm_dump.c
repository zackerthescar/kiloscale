/* Disassemble raw shader dumps: disasm_dump [-7] file.bin  or the built-in xf86 shaders. */
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include "r600isa.h"
#include "xf86_shaders.inc"

int main(int argc, char **argv)
{
    unsigned i;
    if (argc > 1 && strcmp(argv[1], "-x") != 0) {
        FILE *f = fopen(argv[argc - 1], "rb");
        uint32_t *buf = malloc(1 << 20);
        size_t n = f ? fread(buf, 4, 1 << 18, f) : 0;
        r600isa_mem_reader r;
        r600isa_mem_reader_init(&r, buf, n, NULL, 0);
        r600isa_disasm_file(argc > 2 ? R600_CHIP_RV770 : R600_CHIP_R600, &r.base, R600ISA_PROG_MAIN, stdout);
        return 0;
    }
    for (i = 0; i < sizeof(xf_shaders) / sizeof(xf_shaders[0]); i++) {
        r600isa_mem_reader r;
        printf("=== %s (%u dw)\n", xf_shaders[i].name, xf_shaders[i].ndw);
        r600isa_mem_reader_init(&r, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0);
        r600isa_disasm_file(xf_shaders[i].r700 ? R600_CHIP_RV770 : R600_CHIP_R600, &r.base, R600ISA_PROG_MAIN, stdout);
    }
    return 0;
}
