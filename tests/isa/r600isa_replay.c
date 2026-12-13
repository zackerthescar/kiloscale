/*
 * r600isa-replay: re-translate / disassemble / validate shader dumps (*.r6sd) captured by the device
 * (env R600_SHADER_DUMP=dir) or written by the tests.
 *   r600isa-replay [-d] [-q] [-o outdir] [-v spirv-val] dump.r6sd...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "r600isa.h"

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long sz;

    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(sz + 4);
    if (b && fread(b, 1, sz, f) != (size_t)sz) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *n = sz;
    return b;
}

int main(int argc, char **argv)
{
    bool disasm = false, quiet = false;
    int bench = 0;
    const char *outdir = NULL, *val = NULL;
    int i, fails = 0, total = 0;

    for (i = 1; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-d")) disasm = true;
        else if (!strcmp(argv[i], "-q")) quiet = true;
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) bench = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "-v") && i + 1 < argc) val = argv[++i];
        else { fprintf(stderr, "usage: %s [-t runs] [-d] [-q] [-o outdir] [-v spirv-val] dump...\n", argv[0]); return 2; }
    }
    for (; i < argc; i++) {
        size_t n;
        uint8_t *raw = slurp(argv[i], &n);
        uint32_t *aligned;
        r600isa_dump d;
        r600isa_mem_reader rd;
        r600isa_output out;
        int rc;

        total++;
        if (!raw) { fprintf(stderr, "%s: cannot read\n", argv[i]); fails++; continue; }
        aligned = malloc(n + 4);
        memcpy(aligned, raw, n);
        free(raw);
        if (r600isa_dump_parse((uint8_t *)aligned, n, &d)) {
            fprintf(stderr, "%s: not a valid shader dump (version mismatch?)\n", argv[i]);
            fails++;
            free(aligned);
            continue;
        }
        r600isa_dump_reader(&d, &rd);
        if (disasm) {
            printf("=== %s (%s, chip %d, %u+%u dw)\n", argv[i], d.key.stage == R600ISA_STAGE_PS ? "PS" : d.key.stage == R600ISA_STAGE_VS ? "VS" : d.key.stage == R600ISA_STAGE_ES ? "ES" : "GS", d.key.chip,
                   d.main_ndw, d.fs_ndw);
            r600isa_disasm_file(d.key.chip, &rd.base, R600ISA_PROG_MAIN, stdout);
            if (d.fs_ndw) {
                printf("--- fetch shader\n");
                r600isa_disasm_file(d.key.chip, &rd.base, R600ISA_PROG_FETCH, stdout);
            }
            if (d.copy_ndw) {
                printf("--- GS copy shader\n");
                r600isa_disasm_file(d.key.chip, &rd.base, R600ISA_PROG_COPY, stdout);
            }
        }
        if (bench) {
            struct timespec t0, t1;
            int bi;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (bi = 0; bi < bench; bi++) {
                memset(&out, 0, sizeof(out));
                r600isa_translate(&d.key, &rd.base, &out);
                r600isa_output_free(&out);
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            printf("%s: %.3f ms per translation (%d runs, %u+%u dw)\n", argv[i],
                   ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / bench, bench, d.main_ndw, d.fs_ndw);
        }
        memset(&out, 0, sizeof(out));
        rc = r600isa_translate(&d.key, &rd.base, &out);
        if (rc) {
            printf("%s: TRANSLATE FAILED: %s\n", argv[i], out.log);
            fails++;
        } else {
            char path[1024];
            if (outdir) {
                const char *base = strrchr(argv[i], '/');
                FILE *f;
                snprintf(path, sizeof(path), "%s/%s.spv", outdir, base ? base + 1 : argv[i]);
                f = fopen(path, "wb");
                if (f) { fwrite(out.words, 4, out.nwords, f); fclose(f); }
                if (val) {
                    char cmd[2200];
                    snprintf(cmd, sizeof(cmd), "%s --target-env vulkan1.3 %s", val, path);
                    if (system(cmd)) { printf("%s: spirv-val FAILED\n", argv[i]); fails++; }
                }
            }
            if (!quiet) printf("%s: ok (%zu words, %u bindings%s%s)\n", argv[i], out.nwords, out.nbindings,
                               out.log[0] ? ", log: " : "", out.log);
        }
        r600isa_output_free(&out);
        free(aligned);
    }
    printf("replay: %d dumps, %d failures\n", total, fails);
    return fails ? 1 : 0;
}
