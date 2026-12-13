
#include <linux/module.h>
#include <drm/drm_device.h>
#include "atom.h"
#include "radeon.h"
extern int atom_debug;
#define NREG (0x10000/4)
static uint32_t regs[NREG];
static uint32_t scratch_dummy;
static int logw = 1;
static void rw(struct card_info *c, uint32_t r, uint32_t v){ if(logw) printf("  W %04x <= %08x\n", r*4, v); regs[r]=v; }
static uint32_t rr(struct card_info *c, uint32_t r){ uint32_t v=regs[r]; if (r*4==0x60c) v=0; return v; }
static void iow(struct card_info *c, uint32_t r, uint32_t v){}
static uint32_t ior(struct card_info *c, uint32_t r){return 0;}
static void mcw(struct card_info *c, uint32_t r, uint32_t v){printf("  MC W %x\n",r);}
static uint32_t mcr(struct card_info *c, uint32_t r){return 0;}
static void pllw(struct card_info *c, uint32_t r, uint32_t v){printf("  PLL W %x\n",r);}
static uint32_t pllr(struct card_info *c, uint32_t r){return 0;}
static int cmdidx(struct atom_context *ctx, const char *n);
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); static uint8_t rom[262144]; size_t n = fread(rom,1,sizeof rom,f); fclose(f);
    struct radeon_device rdev = { CHIP_R600 }; struct drm_device dev = { &rdev };
    struct card_info card = { &dev, rw, rr, iow, ior, mcw, mcr, pllw, pllr };
    atom_debug = getenv("ATOM_DEBUG") != NULL;
    struct atom_context *ctx = atom_parse(&card, rom);
    if (!ctx) { printf("atom_parse FAILED\n"); return 1; }
    atom_allocate_fb_scratch(ctx);
    /* script: lines "name idx p0 p1 ..." from stdin */
    char line[512];
    while (fgets(line, sizeof line, stdin)) {
        int idx; uint32_t ps[32] = {0}; char *p = line; int k = 0;
        if (line[0]=='#' || line[0]=='\n') continue;
        if (line[0]=='%'&&line[1]=='R') { unsigned r,v; sscanf(line+2,"%x %x",&r,&v); regs[r/4]=v; continue; }
        if (line[0]=='%'&&line[1]=='D') { unsigned r; sscanf(line+2,"%x",&r); printf("  REG %04x = %08x\n", r, regs[r/4]); continue; }
        if (line[0]=='%'&&line[1]=='Q') { logw = line[2]=='1'; continue; }
        if (line[0]=='%'&&line[1]=='A') { printf("== asic_init\n"); int r = atom_asic_init(ctx); printf("   ret=%d\n", r); continue; }
        char *name = strtok(line, " \n"); idx = strtol(strtok(NULL, " \n"), NULL, 0);
        char *t; while ((t = strtok(NULL, " \n")) && k < 32) ps[k++] = strtoul(t, NULL, 0);
        printf("== %s (table %d)\n", name, idx);
        int r = atom_execute_table(ctx, idx, ps, sizeof ps);
        printf("   ret=%d ps0=%08x ps1=%08x ps2=%08x\n", r, ps[0], ps[1], ps[2]);
    }
    return 0;
}
