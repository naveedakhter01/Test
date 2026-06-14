/**
 * @file delta.c
 * @brief Implementation of the rsync-style delta algorithm (see delta.h).
 */
#include "delta.h"
#include "checksum.h"
#include "common.h"

#include <stdlib.h>

/* -------------------------------------------------------------------------- */
/* Client side: signature computation                                         */
/* -------------------------------------------------------------------------- */

int delta_signatures(const uint8_t *buf, uint64_t len, uint32_t blocksize,
                     block_sig **out_sigs, uint32_t *out_n)
{
    *out_sigs = NULL;
    *out_n    = 0;
    if (blocksize == 0)
        return -1;

    uint64_t nblocks = len / blocksize; /* full blocks only */
    if (nblocks == 0 || nblocks > FT_MAX_SIGS)
        return 0; /* too few or too many blocks to signal; caller does a full transfer */

    block_sig *sigs = malloc((size_t)nblocks * sizeof *sigs);
    if (!sigs)
        return -1;

    for (uint64_t i = 0; i < nblocks; i++) {
        const uint8_t *blk = buf + i * blocksize;
        weak_state     st;
        weak_init(&st, blk, blocksize);
        sigs[i].weak   = weak_digest(&st);
        sigs[i].strong = crc32(blk, blocksize);
    }

    *out_sigs = sigs;
    *out_n    = (uint32_t)nblocks;
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Server side: signature index                                               */
/*                                                                            */
/* A chained hash table keyed on the weak checksum. To avoid a malloc per      */
/* entry, all entries live in one array and buckets are singly-linked through  */
/* integer "next" indices (-1 terminates a chain).                            */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint32_t weak;
    uint32_t strong;
    uint64_t offset;
    int      next;
} sig_entry;

struct sig_table {
    uint32_t   blocksize;
    uint32_t   mask;  /**< table size - 1 (table size is a power of two) */
    int       *head;  /**< bucket heads, length mask + 1                 */
    sig_entry *ent;   /**< entries, length n                             */
    uint32_t   n;
};

sig_table *sig_table_build(const block_sig *sigs, uint32_t n, uint32_t blocksize)
{
    sig_table *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->blocksize = blocksize;
    t->n         = n;

    /* Smallest power of two >= n, keeping chains short; minimum size 1. */
    uint32_t size = 1;
    while (size < n)
        size <<= 1;
    t->mask = size - 1;

    t->head = malloc((size_t)size * sizeof *t->head);
    t->ent  = malloc((size_t)(n ? n : 1) * sizeof *t->ent);
    if (!t->head || !t->ent) {
        sig_table_free(t);
        return NULL;
    }
    for (uint32_t i = 0; i < size; i++)
        t->head[i] = -1;

    for (uint32_t i = 0; i < n; i++) {
        uint32_t b   = sigs[i].weak & t->mask;
        t->ent[i].weak   = sigs[i].weak;
        t->ent[i].strong = sigs[i].strong;
        t->ent[i].offset = (uint64_t)i * blocksize;
        t->ent[i].next   = t->head[b];
        t->head[b]       = (int)i;
    }
    return t;
}

void sig_table_free(sig_table *t)
{
    if (!t)
        return;
    free(t->head);
    free(t->ent);
    free(t);
}

/**
 * @brief Look up a block-sized @p window by its precomputed @p weak checksum.
 *
 * The strong CRC-32 is computed at most once per call (only when at least one
 * weak checksum collides), so the common "no match" path stays cheap.
 *
 * @return 1 and sets @p out_offset if a block matches; 0 otherwise.
 */
static int sig_lookup(const sig_table *t, uint32_t weak,
                      const uint8_t *window, uint32_t window_len,
                      uint64_t *out_offset)
{
    int      have_strong = 0;
    uint32_t strong      = 0;

    for (int i = t->head[weak & t->mask]; i != -1; i = t->ent[i].next) {
        if (t->ent[i].weak != weak)
            continue;
        if (!have_strong) {
            strong      = crc32(window, window_len);
            have_strong = 1;
        }
        if (t->ent[i].strong == strong) {
            *out_offset = t->ent[i].offset;
            return 1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Server side: delta generation                                              */
/* -------------------------------------------------------------------------- */

/** @brief Emit @p [from,to) of @p buf as one or more LITERAL chunks. */
static int flush_literal(const uint8_t *buf, uint64_t from, uint64_t to,
                         const delta_sink *sink)
{
    while (from < to) {
        uint64_t n = to - from;
        if (n > FT_IO_CHUNK)
            n = FT_IO_CHUNK;
        if (sink->literal(sink->ctx, buf + from, (uint32_t)n) != 0)
            return -1;
        from += n;
    }
    return 0;
}

/* Largest span emitted in a single COPY. A coalesced run of contiguous matched
 * blocks can exceed 4 GiB, but the COPY length field is a uint32_t, so we split
 * such a run across multiple COPY instructions rather than truncating it. */
#define COPY_MAX (1u << 30) /* 1 GiB, comfortably within uint32_t */

/** @brief Emit a (possibly >4 GiB) copy of @p len bytes as one or more COPYs. */
static int flush_copy(uint64_t off, uint64_t len, const delta_sink *sink)
{
    while (len > 0) {
        uint32_t n = (len > COPY_MAX) ? COPY_MAX : (uint32_t)len;
        if (sink->copy(sink->ctx, off, n) != 0)
            return -1;
        off += n;
        len -= n;
    }
    return 0;
}

int delta_generate(const uint8_t *buf, uint64_t len, const sig_table *t,
                   uint32_t blocksize, const delta_sink *sink)
{
    uint64_t   a          = 0; /* window start / current scan position        */
    uint64_t   lit_start  = 0; /* start of the not-yet-emitted literal run    */
    int        copy_active = 0;
    uint64_t   copy_off = 0, copy_len = 0; /* pending (coalesced) COPY         */
    weak_state st;

    if (len >= blocksize)
        weak_init(&st, buf, blocksize);

    while (a + blocksize <= len) {
        uint64_t match_off;
        if (sig_lookup(t, weak_digest(&st), buf + a, blocksize, &match_off)) {
            /* Flush literal bytes accumulated before this match. */
            if (flush_literal(buf, lit_start, a, sink) != 0)
                return -1;

            /* Coalesce with the pending COPY if the source spans are
             * contiguous in the old file; otherwise flush it and start anew. */
            if (copy_active && match_off == copy_off + copy_len) {
                copy_len += blocksize;
            } else {
                if (copy_active && flush_copy(copy_off, copy_len, sink) != 0)
                    return -1;
                copy_active = 1;
                copy_off    = match_off;
                copy_len    = blocksize;
            }

            a += blocksize;
            lit_start = a; /* nothing pending as literal after a match */
            if (a + blocksize <= len)
                weak_init(&st, buf + a, blocksize);
            continue;
        }

        /* No match at this position: buf[a] becomes literal. A pending COPY
         * must be emitted before any literal bytes that follow it. */
        if (copy_active) {
            if (flush_copy(copy_off, copy_len, sink) != 0)
                return -1;
            copy_active = 0;
            lit_start   = a;
        }
        if (a + blocksize < len)
            weak_roll(&st, buf[a], buf[a + blocksize], blocksize);
        a++;
    }

    /* Drain: emit any trailing COPY, then the final literal tail (which
     * includes the sub-block remainder that no window could cover). */
    if (copy_active && flush_copy(copy_off, copy_len, sink) != 0)
        return -1;
    return flush_literal(buf, lit_start, len, sink);
}
