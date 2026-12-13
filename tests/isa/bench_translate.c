/* Translation-time benchmark on a synthetic large pixel shader (N ALU groups of 4 MULADDs + loop-free control flow). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define ASM_MAX_DW 262144
#include "r600asm.h"

int main(int argc, char **argv)
{
    unsigned groups_total = argc > 1 ? atoi(argv[1]) : 2000, runs = argc > 2 ? atoi(argv[2]) : 20, g, k, cfn = 0;
    asm_prog *p = calloc(1, sizeof(*p));
    static const unsigned xyzw[4] = { 0, 1, 2, 3 };
    r600isa_key key;
    r600isa_mem_reader rd;
    struct timespec t0, t1;
    unsigned i;
    size_t nwords = 0;

    /* clauses of 64 groups; each group = 4 independent MULADD (x..w) chained through R1..R3 */
    for (g = 0; g < groups_total;) {
        unsigned st = p->nclause, n = 0;
        while (n < 40 && g < groups_total) {
            a_alu a[5];
            for (k = 0; k < 4; k++) {
                a[k] = A3(0x10, 1 + (g % 3), k, S(A_R(1 + ((g + 1) % 3)), k), S(A_C(g % 64), k), S(A_R(1 + ((g + 2) % 3)), (k + 1) & 3));
            }
            asm_group(p, a, 4);
            n++; g++;
        }
        asm_cf_alu(p, 8, st, (p->nclause - st) / 2, 0, 0, 0);
        cfn++;
    }
    asm_cf_export(p, EXP_PIXEL, 0, 1, xyzw, 1, CFI_EXPORT_DONE, 1);
    asm_finish(p, NULL, 0);
    memset(&key, 0, sizeof(key));
    key.chip = R600_CHIP_RV630;
    key.stage = R600ISA_STAGE_PS;
    r600isa_mem_reader_init(&rd, p->dw, p->ndw, NULL, 0);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 0; i < runs; i++) {
        r600isa_output out;
        memset(&out, 0, sizeof(out));
        if (r600isa_translate(&key, &rd.base, &out)) {
            printf("translate failed: %s\n", out.log);
            return 1;
        }
        nwords = out.nwords;
        r600isa_output_free(&out);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("%u ALU groups (%u dw program, %zu SPIR-V words): %.3f ms per translation\n", groups_total, p->ndw, nwords,
           ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / runs);
    return 0;
}
