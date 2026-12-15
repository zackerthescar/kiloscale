
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r600isa.h"
#include "r600asm.h"
#include "vkrun.h"
static const unsigned xyzw[4] = {0,1,2,3};
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); fseek(f,0,SEEK_END); long n = ftell(f); rewind(f);
    uint32_t *buf = malloc(n); if (fread(buf,1,n,f)!=(size_t)n) return 2; fclose(f);
    r600isa_dump d; if (r600isa_dump_parse((uint8_t*)buf, n, &d)) { puts("bad dump"); return 2; }
    unsigned W = argc>5?atoi(argv[5]):64, H = argc>6?atoi(argv[6]):64, TW = 1381, TH = 884;
    vkrun *vk = vkrun_create(); if (!vk) return 77;
    /* VS: pos from C[8+vid], PARAM0/1 from C[16+vid]/C[24+vid] */
    asm_prog vs; memset(&vs,0,sizeof vs); a_alu g[5]; unsigned k;
    g[0] = ANW(A1(0x18,0,0,S(A_R(0),0))); asm_group(&vs,g,1);
    for (k=0;k<4;k++) g[k]=A1(0x19,1,k,SREL(A_C(8),k)); asm_group(&vs,g,4);
    for (k=0;k<4;k++) g[k]=A1(0x19,2,k,SREL(A_C(16),k)); asm_group(&vs,g,4);
    for (k=0;k<4;k++) g[k]=A1(0x19,3,k,SREL(A_C(24),k)); asm_group(&vs,g,4);
    asm_cf_alu(&vs,8,0,vs.nclause/2,0,0,0);
    asm_cf_export(&vs, EXP_POS, 60, 1, xyzw, 1, CFI_EXPORT, 0);
    asm_cf_export(&vs, EXP_PARAM, 0, 2, xyzw, 1, CFI_EXPORT, 0);
    asm_cf_export(&vs, EXP_PARAM, 1, 3, xyzw, 1, CFI_EXPORT, 0);
    asm_cf_export(&vs, EXP_PARAM, 2, 3, xyzw, 1, CFI_EXPORT_DONE, 1);
    asm_finish(&vs,NULL,0);
    r600isa_key vk_key; memset(&vk_key,0,sizeof vk_key); vk_key.chip = d.key.chip; vk_key.stage = R600ISA_STAGE_VS;
    r600isa_mem_reader rd; r600isa_output vso, pso; memset(&vso,0,sizeof vso); memset(&pso,0,sizeof pso);
    r600isa_mem_reader_init(&rd, vs.dw, vs.ndw, NULL, 0);
    if (r600isa_translate(&vk_key,&rd.base,&vso)) { printf("VS: %s\n", vso.log); return 1; }
    r600isa_mem_reader_init(&rd, d.main_dw, d.main_ndw, NULL, 0);
    if (r600isa_translate(&d.key,&rd.base,&pso)) { printf("PS: %s\n", pso.log); return 1; }
    if (pso.log[0]) printf("PS log: %s\n", pso.log);
    r600_drawinfo *di = calloc(1,sizeof *di); di->version = R600_DRAWINFO_VERSION;
    static const float pos[3][4] = {{-1,-1,0,1},{3,-1,0,1},{-1,3,0,1}};
    memcpy(di->stage[R600_STAGE_VS].cfile[8], pos, sizeof pos);
    /* param0.xy = (pixel - W/2): vertices ndc -1 -> -32, 3 -> 96 ; z,w = 0 */
    float hx=W/2.0f, hy=H/2.0f; float p0[3][4] = {{-hx,-hy,0,0},{3*hx,-hy,0,0},{-hx,3*hy,0,0}};
    float p1[3][4] = {{7,8,9,10},{7,8,9,10},{7,8,9,10}};
    memcpy(di->stage[R600_STAGE_VS].cfile[16], p0, sizeof p0);
    memcpy(di->stage[R600_STAGE_VS].cfile[24], p1, sizeof p1);
    void *cbp; uint64_t cba = vkrun_alloc(vk, 4096, &cbp);
    FILE *kf = fopen(argv[2],"rb"); if (fread(cbp,1,512,kf)!=512) return 2; fclose(kf);
    di->stage[R600_STAGE_PS].kcache[15].addr = cba; di->stage[R600_STAGE_PS].kcache[15].size = 512; di->stage[R600_STAGE_PS].kcache[15].stride = 16;
    float *tx = malloc((size_t)TW*TH*16);
    if (argc>4 && strcmp(argv[4],"-")) { FILE *tf=fopen(argv[4],"rb"); if (fread(tx,16,(size_t)TW*TH,tf)!=(size_t)TW*TH) return 2; fclose(tf); }
    else for (unsigned y=0;y<TH;y++) for (unsigned x=0;x<TW;x++) { float *p = tx+((size_t)y*TW+x)*4; p[0]=(float)x/TW; p[1]=(float)y/TH; p[2]=0.25f; p[3]=1; }
    vkrun_tex tex[1] = {{ .w=TW, .h=TH, .kind=VKT_2D, .depth=1, .levels=1, .rgba=tx }};
    float *out = malloc((size_t)W*H*16);
    vkrun_job job; memset(&job,0,sizeof job);
    job.vs=vso.words; job.nvs=vso.nwords; job.ps=pso.words; job.nps=pso.nwords; job.binds=pso.bindings; job.nbinds=pso.nbindings;
    job.tex=tex; job.ntex=1; job.width=W; job.height=H; job.nrt=1; job.di=di; job.nvertices=3; job.out=out;
    printf("PS bindings %u, tex mask %llx\n", pso.nbindings, (unsigned long long)pso.tex_used_mask);
    if (vkrun_draw(vk,&job)) { puts("draw failed"); return 1; }
    FILE *o = fopen(argv[3],"wb"); fwrite(out,16,(size_t)W*H,o); fclose(o);
    return 0;
}
