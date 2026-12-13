/* Disassemble the xf86-video-ati hand-written shaders and compare with the golden listing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "r600isa.h"
#include "xf86_shaders.inc"

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long n;

    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = calloc(1, n + 1);
    if (fread(b, 1, n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    size_t cap = 1 << 16, len = 0;
    char *all = calloc(1, cap), *golden;
    unsigned i;

    for (i = 0; i < sizeof(xf_shaders) / sizeof(xf_shaders[0]); i++) {
        r600isa_mem_reader r;
        char *t, hdr[128];

        r600isa_mem_reader_init(&r, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0);
        t = r600isa_disasm(xf_shaders[i].r700 ? R600_CHIP_RV770 : R600_CHIP_R600, &r.base, R600ISA_PROG_MAIN);
        snprintf(hdr, sizeof(hdr), "=== %s (%u dw)\n", xf_shaders[i].name, xf_shaders[i].ndw);
        while (len + strlen(hdr) + strlen(t) + 1 > cap) {
            all = realloc(all, cap *= 2);
        }
        len += sprintf(all + len, "%s%s", hdr, t);
        free(t);
    }
    if (argc > 2 && !strcmp(argv[2], "--update")) {
        FILE *f = fopen(argv[1], "wb");
        fwrite(all, 1, len, f);
        fclose(f);
        return 0;
    }
    golden = argc > 1 ? slurp(argv[1]) : NULL;
    if (!golden) {
        fprintf(stderr, "cannot read golden file\n");
        return 2;
    }
    if (strcmp(golden, all)) {
        fprintf(stderr, "disassembly differs from golden\n--- got:\n%s\n", all);
        return 1;
    }
    printf("disasm: %u shaders ok\n", (unsigned)(sizeof(xf_shaders) / sizeof(xf_shaders[0])));
    return 0;
}
