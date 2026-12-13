/* Dump round trip: serialize/parse/translate equality, dump-to-dir capture helper, cache hash properties. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r600isa.h"
#include "xf86_shaders.inc"

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    unsigned i;
    int fails = 0;

    for (i = 0; i < sizeof(xf_shaders) / sizeof(xf_shaders[0]); i++) {
        r600isa_mem_reader rd, rd2;
        r600isa_key key;
        r600isa_output o1, o2;
        size_t size;
        uint8_t *buf;
        uint32_t *al;
        r600isa_dump d;
        uint64_t h1, h2;

        memset(&key, 0, sizeof(key));
        key.chip = xf_shaders[i].r700 ? R600_CHIP_RV770 : R600_CHIP_R600;
        key.stage = xf_shaders[i].is_vs ? R600ISA_STAGE_VS : R600ISA_STAGE_PS;
        key.vs_loc_identity = true;
        key.tex[0].dim = key.tex[1].dim = R600ISA_DIM_2D;
        if (!xf_shaders[i].is_vs) key.spi_ps_in_control_0 = 2;
        r600isa_mem_reader_init(&rd, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0);
        if (r600isa_program_extent(key.chip, &rd.base, R600ISA_PROG_MAIN) > xf_shaders[i].ndw) {
            printf("FAIL %s: extent exceeds program\n", xf_shaders[i].name);
            fails++;
        }
        if (r600isa_dump_to_dir(dir, &key, &rd.base)) {
            printf("FAIL %s: dump_to_dir\n", xf_shaders[i].name);
            fails++;
        }
        buf = r600isa_dump_serialize(&key, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0, &size);
        al = malloc(size);
        memcpy(al, buf, size);
        free(buf);
        if (r600isa_dump_parse((uint8_t *)al, size, &d)) {
            printf("FAIL %s: parse\n", xf_shaders[i].name);
            fails++;
            free(al);
            continue;
        }
        r600isa_dump_reader(&d, &rd2);
        memset(&o1, 0, sizeof(o1));
        memset(&o2, 0, sizeof(o2));
        if (r600isa_translate(&key, &rd.base, &o1) || r600isa_translate(&d.key, &rd2.base, &o2) ||
            o1.nwords != o2.nwords || memcmp(o1.words, o2.words, o1.nwords * 4)) {
            printf("FAIL %s: translation differs after dump round trip\n", xf_shaders[i].name);
            fails++;
        }
        h1 = r600isa_cache_hash(&key, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0);
        h2 = r600isa_cache_hash(&d.key, d.main_dw, d.main_ndw, NULL, 0);
        if (h1 != h2) {
            printf("FAIL %s: hash differs after round trip\n", xf_shaders[i].name);
            fails++;
        }
        /* hash must change with the key and ignore stage-irrelevant fields */
        {
            r600isa_key k2 = key;
            k2.tex[0].dim = R600ISA_DIM_3D;
            if (r600isa_cache_hash(&k2, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0) == h1) { printf("FAIL hash ignores tex\n"); fails++; }
            k2 = key;
            if (key.stage == R600ISA_STAGE_VS) k2.spi_ps_in_control_0 = 7; else k2.pa_cl_vte_cntl = 0x700;
            if (r600isa_cache_hash(&k2, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0) != h1) { printf("FAIL hash sees stage-irrelevant field\n"); fails++; }
        }
        {
            r600isa_output o3;
            r600isa_job *job = r600isa_translate_start(&key, &rd.base);
            memset(&o3, 0, sizeof(o3));
            if (!job || r600isa_job_finish(job, &o3) || o3.nwords != o1.nwords || memcmp(o3.words, o1.words, o1.nwords * 4)) {
                printf("FAIL %s: async translation differs\n", xf_shaders[i].name);
                fails++;
            }
            r600isa_output_free(&o3);
        }
        r600isa_output_free(&o1);
        r600isa_output_free(&o2);
        free(al);
    }
    printf("dump: %d failures\n", fails);
    return fails ? 1 : 0;
}
