/* Minimal SPIR-V binary builder. */
#include <stdlib.h>
#include <string.h>
#include "r600isa_spvb.h"

void spvb_init(spvb *b)
{
    memset(b, 0, sizeof(*b));
    b->bound = 1;
}

void spvb_free(spvb *b)
{
    int i;

    for (i = 0; i < SPVB_NSEC; i++) {
        free(b->sec[i]);
    }
    free(b->cache);
    free(b->htab);
    memset(b, 0, sizeof(*b));
}

uint32_t spvb_id(spvb *b)
{
    return b->bound++;
}

static void sec_reserve(spvb *b, int sec, size_t extra)
{
    if (b->n[sec] + extra > b->cap[sec]) {
        size_t nc = b->cap[sec] ? b->cap[sec] * 2 : 256;
        uint32_t *p;

        while (nc < b->n[sec] + extra) {
            nc *= 2;
        }
        p = realloc(b->sec[sec], nc * sizeof(uint32_t));
        if (!p) {
            b->oom = true;
            return;
        }
        b->sec[sec] = p;
        b->cap[sec] = nc;
    }
}

void spvb_emit(spvb *b, int sec, uint32_t op, size_t nw, const uint32_t *w)
{
    sec_reserve(b, sec, nw + 1);
    if (b->oom) {
        return;
    }
    b->sec[sec][b->n[sec]++] = ((uint32_t)(nw + 1) << 16) | op;
    memcpy(b->sec[sec] + b->n[sec], w, nw * sizeof(uint32_t));
    b->n[sec] += nw;
}

void spvb_emit_str(spvb *b, int sec, uint32_t op, size_t nfixed, const uint32_t *fixed, const char *str)
{
    size_t len = strlen(str) + 1, nstr = (len + 3) / 4, i;

    sec_reserve(b, sec, nfixed + nstr + 1);
    if (b->oom) {
        return;
    }
    b->sec[sec][b->n[sec]++] = ((uint32_t)(nfixed + nstr + 1) << 16) | op;
    for (i = 0; i < nfixed; i++) {
        b->sec[sec][b->n[sec]++] = fixed[i];
    }
    for (i = 0; i < nstr; i++) {
        uint32_t w = 0;
        size_t k;

        for (k = 0; k < 4; k++) {
            size_t pos = i * 4 + k;
            if (pos < len) {
                w |= (uint32_t)(uint8_t)str[pos] << (8 * k);
            }
        }
        b->sec[sec][b->n[sec]++] = w;
    }
}

static uint32_t hash_key(const uint32_t *k)
{
    uint32_t h = 2166136261u;
    int i;

    for (i = 0; i < 6; i++) {
        h = (h ^ k[i]) * 16777619u;
        h ^= h >> 15;
    }
    return h;
}

static void cache_rehash(spvb *b, size_t nslots)
{
    int32_t *tab = malloc(nslots * sizeof(int32_t));
    size_t i;

    if (!tab) {
        b->oom = true;
        return;
    }
    memset(tab, 0xff, nslots * sizeof(int32_t));
    for (i = 0; i < b->ncache; i++) {
        size_t s = hash_key(b->cache[i].key) & (nslots - 1);
        while (tab[s] >= 0) {
            s = (s + 1) & (nslots - 1);
        }
        tab[s] = (int32_t)i;
    }
    free(b->htab);
    b->htab = tab;
    b->nhtab = nslots;
}

uint32_t spvb_cached(spvb *b, uint32_t kind, uint32_t a, uint32_t bb, uint32_t c, uint32_t d, uint32_t e,
                     bool *found)
{
    uint32_t key[6] = { kind, a, bb, c, d, e };
    size_t s;

    if (!b->nhtab || (b->ncache + 1) * 2 > b->nhtab) {
        cache_rehash(b, b->nhtab ? b->nhtab * 2 : 256);
        if (b->oom) {
            *found = true;
            return 0;
        }
    }
    s = hash_key(key) & (b->nhtab - 1);
    while (b->htab[s] >= 0) {
        if (!memcmp(b->cache[b->htab[s]].key, key, sizeof(key))) {
            *found = true;
            return b->cache[b->htab[s]].id;
        }
        s = (s + 1) & (b->nhtab - 1);
    }
    if (b->ncache == b->capcache) {
        size_t nc = b->capcache ? b->capcache * 2 : 128;
        spvb_cache_ent *p = realloc(b->cache, nc * sizeof(*p));
        if (!p) {
            b->oom = true;
            *found = true;
            return 0;
        }
        b->cache = p;
        b->capcache = nc;
    }
    memcpy(b->cache[b->ncache].key, key, sizeof(key));
    b->cache[b->ncache].id = spvb_id(b);
    b->htab[s] = (int32_t)b->ncache;
    *found = false;
    return b->cache[b->ncache++].id;
}

uint32_t *spvb_finish(spvb *b, size_t *nwords_out, uint32_t gen_magic)
{
    static const int order[] = { SPVB_SEC_CAPS, SPVB_SEC_EXT, SPVB_SEC_IMPORT, SPVB_SEC_MEM, SPVB_SEC_ENTRY,
                                 SPVB_SEC_MODE, SPVB_SEC_DEBUG, SPVB_SEC_ANNOT, SPVB_SEC_TYPES, SPVB_SEC_VARS,
                                 SPVB_SEC_BODY };
    size_t total = 5, i, pos = 5;
    uint32_t *out;

    if (b->oom) {
        return NULL;
    }
    for (i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        total += b->n[order[i]];
    }
    out = malloc(total * sizeof(uint32_t));
    if (!out) {
        return NULL;
    }
    out[0] = SPV_MAGIC;
    out[1] = 0x00010600;
    out[2] = gen_magic;
    out[3] = b->bound;
    out[4] = 0;
    for (i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        if (b->n[order[i]]) {
            memcpy(out + pos, b->sec[order[i]], b->n[order[i]] * sizeof(uint32_t));
        }
        pos += b->n[order[i]];
    }
    *nwords_out = total;
    return out;
}
