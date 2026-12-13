/* Robustness: random programs must never crash, hang or overrun; failures must be reported cleanly. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "r600isa.h"
#include "xf86_shaders.inc"

static uint64_t rng_state;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}

int main(int argc, char **argv)
{
    struct timespec ts0, ts1;
    double max_ms = 0, sum_ms = 0;
    unsigned max_i = 0;
    size_t max_words = 0;
    unsigned iters = argc > 1 ? atoi(argv[1]) : 3000, i, ok = 0, bad = 0, validated = 0, invalid = 0;
    const char *val_cmd = argc > 2 ? argv[2] : NULL;
    unsigned nval = argc > 3 ? atoi(argv[3]) : 200;
    uint32_t prog[512], fs[128];

    for (i = 0; i < iters; i++) {
        r600isa_mem_reader rd;
        r600isa_key key;
        r600isa_output out;
        unsigned n = 8 + rnd() % 500, k;
        int rc;
        char *d;

        rng_state = 0x9e3779b97f4a7c15ull * (i + 1);
        /* start from a real shader and mutate it, or pure noise */
        if (rnd() & 1) {
            unsigned s = rnd() % (sizeof(xf_shaders) / sizeof(xf_shaders[0]));
            n = xf_shaders[s].ndw;
            memcpy(prog, xf_shaders[s].dw, n * 4);
            for (k = 0; k < 1 + rnd() % 6; k++) prog[rnd() % n] ^= 1u << (rnd() % 32);
        } else {
            for (k = 0; k < n; k++) prog[k] = rnd() ^ ((uint64_t)rnd() << 7);
        }
        for (k = 0; k < 128; k++) fs[k] = rnd();
        memset(&key, 0, sizeof(key));
        memset(&out, 0, sizeof(out));
        key.chip = (rnd() & 1) ? R600_CHIP_RV770 : R600_CHIP_RV630;
        key.stage = (R600ISA_STAGE_VS + (rnd() % 4 == 0 ? 1 : 0) * 0) ? (r600isa_stage)(rnd() % 4) : R600ISA_STAGE_PS;
        key.gs_in_prim = rnd() % 8; key.gs_out_prim = rnd() % 5; key.gs_max_vertices = rnd() % 70;
        for (k = 0; k < 16; k++) key.vtx_fmt[k] = rnd();
        key.spi_ps_in_control_0 = rnd() & 0x7ff;
        key.spi_ps_in_control_1 = rnd();
        for (k = 0; k < R600ISA_MAX_TEX; k++) key.tex[k].dim = rnd() % 10;
        key.pa_cl_vs_out_cntl = rnd();
        key.pa_cl_vte_cntl = rnd();
        key.pa_cl_clip_cntl = rnd();
        key.first_binding = rnd() % 64;
        key.descriptor_set = rnd() % 3;
        key.sx_alpha_test_control = rnd();
        key.use_spi_vs_out_id = rnd() & 1;
        for (k = 0; k < 10; k++) key.spi_vs_out_id[k] = rnd();
        for (k = 0; k < R600ISA_MAX_PS_IN; k++) key.spi_ps_input_cntl[k] = rnd();
        key.vs_loc_identity = rnd() & 1;
        for (k = 0; k < R600ISA_MAX_VS_OUT; k++) key.vs_param_loc[k] = rnd();
        for (k = 0; k < 8; k++) key.color_export_type[k] = rnd() % 3;
        r600isa_mem_reader_init(&rd, prog, n, fs, 128);
        r600isa_mem_reader_set_copy(&rd, fs, 128);
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        rc = r600isa_translate(&key, &rd.base, &out);
        clock_gettime(CLOCK_MONOTONIC, &ts1);
        {
            double ms = (ts1.tv_sec - ts0.tv_sec) * 1e3 + (ts1.tv_nsec - ts0.tv_nsec) / 1e6;
            if (ms > max_ms) { max_ms = ms; max_i = i; max_words = rc ? 0 : out.nwords; }
            sum_ms += ms;
        }
        if (rc == 0) {
            ok++;
            if (val_cmd && validated < nval && (i % 7) == 0) {
                char cmd[600];
                FILE *fp = fopen("/tmp/r600isa_fuzz.spv", "wb");
                fwrite(out.words, 4, out.nwords, fp);
                fclose(fp);
                snprintf(cmd, sizeof(cmd), "%s --target-env vulkan1.3 /tmp/r600isa_fuzz.spv", val_cmd);
                validated++;
                if (system(cmd)) {
                    printf("fuzz: iteration %u produced INVALID SPIR-V\n", i);
                    invalid++;
                    snprintf(cmd, sizeof(cmd), "cp /tmp/r600isa_fuzz.spv /tmp/r600isa_fuzz_bad_%u.spv", i);
                    if (system(cmd)) { }
                }
            }
        } else {
            bad++;
        }
        r600isa_output_free(&out);
        d = r600isa_disasm(key.chip, &rd.base, R600ISA_PROG_MAIN);
        free(d);
    }
    printf("fuzz: translate time avg %.4f ms, max %.3f ms (iteration %u, %zu words)\n", sum_ms / iters, max_ms, max_i, max_words);
    printf("fuzz: %u iterations, %u translated, %u rejected cleanly, %u validated, %u invalid\n", iters, ok, bad, validated, invalid);
    return invalid ? 1 : 0;
}
