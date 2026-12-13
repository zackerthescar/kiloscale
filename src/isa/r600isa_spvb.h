/* Minimal SPIR-V binary builder used by the R600 shader translator. */
#ifndef R600ISA_SPVB_H
#define R600ISA_SPVB_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "r600isa_spv.h"

enum {
    SPVB_SEC_CAPS, SPVB_SEC_EXT, SPVB_SEC_IMPORT, SPVB_SEC_MEM, SPVB_SEC_ENTRY, SPVB_SEC_MODE,
    SPVB_SEC_DEBUG, SPVB_SEC_ANNOT, SPVB_SEC_TYPES, SPVB_SEC_VARS, SPVB_SEC_BODY, SPVB_NSEC
};

typedef struct spvb_cache_ent {
    uint32_t key[6];
    uint32_t id;
} spvb_cache_ent;

typedef struct spvb {
    uint32_t *sec[SPVB_NSEC];
    size_t n[SPVB_NSEC], cap[SPVB_NSEC];
    uint32_t bound;
    spvb_cache_ent *cache;
    size_t ncache, capcache;
    int32_t *htab;                  /* open-addressing index into cache[] */
    size_t nhtab;
    bool oom;
} spvb;

void spvb_init(spvb *b);
void spvb_free(spvb *b);
uint32_t spvb_id(spvb *b);
void spvb_emit(spvb *b, int sec, uint32_t op, size_t nw, const uint32_t *w);
#define SPVB_EMIT(b, sec, op, ...) do { \
        const uint32_t w_[] = { __VA_ARGS__ }; \
        spvb_emit((b), (sec), (op), sizeof(w_) / sizeof(w_[0]), w_); \
    } while (0)
/* Emit with a string literal operand after `nfixed` leading words. */
void spvb_emit_str(spvb *b, int sec, uint32_t op, size_t nfixed, const uint32_t *fixed, const char *str);
/* Cached type / constant creation: key = (kind, a, b, c, d, e). */
uint32_t spvb_cached(spvb *b, uint32_t kind, uint32_t a, uint32_t bb, uint32_t c, uint32_t d, uint32_t e,
                     bool *found);
/* Assemble the final module into a freshly malloc'd array. */
uint32_t *spvb_finish(spvb *b, size_t *nwords_out, uint32_t gen_magic);

#endif
