/*
 * Asynchronous translation jobs (snapshot + worker thread).
 *
 * Copyright (c) 2026 KiloScale contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "r600isa.h"

struct r600isa_job {
    r600isa_key key;
    uint32_t *dw[3];
    uint32_t ndw[3];
    r600isa_mem_reader rd;
    r600isa_output out;
    int rc;
    pthread_t thread;
    bool started;
    int done;           /* atomic */
};

static void *job_main(void *arg)
{
    r600isa_job *j = arg;

    j->rc = r600isa_translate(&j->key, &j->rd.base, &j->out);
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void job_free(r600isa_job *j)
{
    int i;

    for (i = 0; i < 3; i++) {
        free(j->dw[i]);
    }
    free(j);
}

static bool snapshot(r600isa_job *j, const r600isa_reader *rd, r600isa_prog_id prog)
{
    uint32_t n = r600isa_program_extent(j->key.chip, rd, prog);
    const uint32_t *p;

    if (!n) {
        return false;
    }
    p = rd->read(rd->user, prog, 0, n);
    if (!p) {
        return false;
    }
    j->dw[prog] = malloc(n * sizeof(uint32_t));
    if (!j->dw[prog]) {
        return false;
    }
    memcpy(j->dw[prog], p, n * sizeof(uint32_t));
    j->ndw[prog] = n;
    return true;
}

r600isa_job *r600isa_translate_start(const r600isa_key *key, const r600isa_reader *rd)
{
    r600isa_job *j = calloc(1, sizeof(*j));
    uint32_t pc;

    if (!j) {
        return NULL;
    }
    j->key = *key;
    if (!snapshot(j, rd, R600ISA_PROG_MAIN)) {
        job_free(j);
        return NULL;
    }
    /* optional programs: fetch shader when called, copy shader for GS */
    for (pc = 0; pc < j->ndw[0] / 2; pc++) {
        r600isa_cf cf;
        r600isa_decode_cf(key->chip, j->dw[0] + pc * 2, pc, &cf);
        if (cf.op == R600ISA_CF_CALL_FS) {
            snapshot(j, rd, R600ISA_PROG_FETCH);
            break;
        }
    }
    if (key->stage == R600ISA_STAGE_GS) {
        snapshot(j, rd, R600ISA_PROG_COPY);
    }
    r600isa_mem_reader_init(&j->rd, j->dw[0], j->ndw[0], j->dw[1], j->ndw[1]);
    r600isa_mem_reader_set_copy(&j->rd, j->dw[2], j->ndw[2]);
    if (pthread_create(&j->thread, NULL, job_main, j)) {
        /* no thread available: translate synchronously */
        job_main(j);
    } else {
        j->started = true;
    }
    return j;
}

bool r600isa_job_done(r600isa_job *j)
{
    return __atomic_load_n(&j->done, __ATOMIC_ACQUIRE) != 0;
}

int r600isa_job_finish(r600isa_job *j, r600isa_output *out)
{
    int rc;

    if (j->started) {
        pthread_join(j->thread, NULL);
    }
    *out = j->out;
    rc = j->rc;
    job_free(j);
    return rc;
}
