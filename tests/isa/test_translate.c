/* Translate the xf86-video-ati shaders to SPIR-V and validate them with spirv-val. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "r600isa.h"
#include "xf86_shaders.inc"

static const char *spirv_val_path = "spirv-val";
static const char *out_dir = ".";

static int validate(const char *name, const uint32_t *w, size_t n)
{
    char path[512], cmd[1200];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s.spv", out_dir, name);
    f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return -1;
    }
    fwrite(w, 4, n, f);
    fclose(f);
    snprintf(cmd, sizeof(cmd), "%s --target-env vulkan1.3 %s 2>&1", spirv_val_path, path);
    return system(cmd);
}

int main(int argc, char **argv)
{
    unsigned i;
    int fails = 0;

    if (argc > 1) spirv_val_path = argv[1];
    if (argc > 2) out_dir = argv[2];
    for (i = 0; i < sizeof(xf_shaders) / sizeof(xf_shaders[0]); i++) {
        r600isa_mem_reader r;
        r600isa_key key;
        r600isa_output out;
        int rc;

        memset(&key, 0, sizeof(key));
        memset(&out, 0, sizeof(out));
        key.chip = xf_shaders[i].r700 ? R600_CHIP_RV770 : R600_CHIP_R600;
        key.stage = xf_shaders[i].is_vs ? R600ISA_STAGE_VS : R600ISA_STAGE_PS;
        key.vs_loc_identity = true;
        key.pa_cl_clip_cntl = 1u << 19;
        key.tex[0].dim = key.tex[1].dim = key.tex[2].dim = R600ISA_DIM_2D;
        if (!xf_shaders[i].is_vs) {
            /* two interpolated inputs (texcoord 0/1), semantic == param index */
            key.spi_ps_in_control_0 = 2;
            key.spi_ps_input_cntl[0] = 0;
            key.spi_ps_input_cntl[1] = 1;
        }
        r600isa_mem_reader_init(&r, xf_shaders[i].dw, xf_shaders[i].ndw, NULL, 0);
        rc = r600isa_translate(&key, &r.base, &out);
        if (rc) {
            printf("%s: translate FAILED: %s\n", xf_shaders[i].name, out.log);
            fails++;
            r600isa_output_free(&out);
            continue;
        }
        if (validate(xf_shaders[i].name, out.words, out.nwords)) {
            printf("%s: spirv-val FAILED (%zu words)\n", xf_shaders[i].name, out.nwords);
            fails++;
        } else {
            printf("%s: ok (%zu words, %u bindings%s%s)\n", xf_shaders[i].name, out.nwords, out.nbindings,
                   out.log[0] ? ", log: " : "", out.log);
        }
        r600isa_output_free(&out);
    }
    return fails ? 1 : 0;
}
