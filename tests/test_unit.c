/**
 * @file test_unit.c
 * @brief Unit tests for the internal algorithms (checksums and delta).
 *
 * Deliberately framework-free to keep dependencies at zero: a couple of macros
 * count assertions and the process exits non-zero if any fail. The delta tests
 * exercise the algorithm purely in memory (no sockets) via a reconstructing
 * sink, which is exactly why delta_generate() takes a sink abstraction.
 */
#include "checksum.h"
#include "delta.h"
#include "protocol.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_run = 0;
static int g_fail = 0;

#define CHECK(cond, what)                                                  \
    do {                                                                   \
        g_run++;                                                           \
        if (!(cond)) {                                                     \
            g_fail++;                                                      \
            printf("  FAIL: %s (%s:%d)\n", (what), __FILE__, __LINE__);    \
        }                                                                  \
    } while (0)

/* ---------------------------checksums---------------------------------- */

static void test_crc32(void)
{
    printf("test_crc32\n");

    /* Canonical CRC-32/ISO-HDLC check value for the ASCII string "123456789". */
    CHECK(crc32("123456789", 9) == 0xCBF43926u, "crc32 standard check vector");
    CHECK(crc32("", 0) == 0x00000000u, "crc32 of empty input is 0");

    /* Incremental updates must match the one-shot result. */
    const char *s = "the quick brown fox";
    uint32_t    c = crc32_start();
    c = crc32_update(c, s, 4);
    c = crc32_update(c, s + 4, strlen(s) - 4);
    CHECK(crc32_final(c) == crc32(s, strlen(s)), "crc32 incremental == one-shot");
}

static void test_weak_rolling(void)
{
    printf("test_weak_rolling\n");

    uint8_t buf[1000];
    srand(12345);
    for (size_t i = 0; i < sizeof buf; i++)
        buf[i] = (uint8_t)rand();

    const uint32_t bs = 64;
    weak_state     st;
    weak_init(&st, buf, bs);

    int mismatch = 0;
    for (uint32_t pos = 0;; pos++) {
        weak_state ref;
        weak_init(&ref, buf + pos, bs);
        if (weak_digest(&st) != weak_digest(&ref))
            mismatch = 1;
        if (pos + bs >= sizeof buf)
            break;
        weak_roll(&st, buf[pos], buf[pos + bs], bs);
    }
    CHECK(!mismatch, "rolled weak checksum matches recomputed at every offset");
}

/* -------------------------------- delta tests--------------------------------- */

/** Reconstruction sink: rebuilds the new file from literal + copy ops. */
typedef struct {
    const uint8_t *old;
    uint64_t       old_len;
    uint8_t       *out;
    size_t         out_len;
    size_t         out_cap;
    uint64_t       literal_bytes;
    uint64_t       copy_bytes;
    int            error;
} recon;

static int recon_reserve(recon *r, size_t extra)
{
    if (r->out_len + extra <= r->out_cap)
        return 0;
    size_t cap = r->out_cap ? r->out_cap : 256;
    while (cap < r->out_len + extra)
        cap *= 2;
    uint8_t *p = realloc(r->out, cap);
    if (!p)
        return -1;
    r->out     = p;
    r->out_cap = cap;
    return 0;
}

static int recon_literal(void *ctx, const uint8_t *data, uint32_t len)
{
    recon *r = ctx;
    if (recon_reserve(r, len) != 0) { r->error = 1; return -1; }
    memcpy(r->out + r->out_len, data, len);
    r->out_len += len;
    r->literal_bytes += len;
    return 0;
}

static int recon_copy(void *ctx, uint64_t offset, uint32_t len)
{
    recon *r = ctx;
    if (offset > r->old_len || len > r->old_len - offset) { r->error = 1; return -1; }
    if (recon_reserve(r, len) != 0) { r->error = 1; return -1; }
    memcpy(r->out + r->out_len, r->old + offset, len);
    r->out_len += len;
    r->copy_bytes += len;
    return 0;
}

/**
 * @brief Run a full delta round-trip and assert the reconstruction is exact.
 * @param expect_copy If non-zero, also assert that at least one byte was copied
 *                    (i.e. the delta actually exploited the similarity).
 */
static void roundtrip(const char *name, const uint8_t *oldb, uint64_t oldn,
                      const uint8_t *newb, uint64_t newn, uint32_t bs,
                      int expect_copy)
{
    block_sig *sigs = NULL;
    uint32_t   n    = 0;
    CHECK(delta_signatures(oldb, oldn, bs, &sigs, &n) == 0, "delta_signatures ok");

    sig_table *t = sig_table_build(sigs, n, bs);
    CHECK(t != NULL, "sig_table_build ok");

    recon r;
    memset(&r, 0, sizeof r);
    r.old     = oldb;
    r.old_len = oldn;

    delta_sink sink = { recon_literal, recon_copy, &r };
    int        rc   = delta_generate(newb, newn, t, bs, &sink);

    CHECK(rc == 0 && !r.error, name);
    CHECK(r.out_len == newn && memcmp(r.out, newb, (size_t)newn) == 0,
          "reconstruction is byte-exact");
    if (expect_copy)
        CHECK(r.copy_bytes > 0, "delta reused data from the old copy");

    free(r.out);
    sig_table_free(t);
    free(sigs);
}

static void fill_pattern(uint8_t *buf, size_t len, unsigned seed)
{
    srand(seed);
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)rand();
}

static void test_delta(void)
{
    printf("test_delta\n");

    enum { N = 8192 };
    const uint32_t bs = 256;
    uint8_t       *a  = malloc(N);
    uint8_t       *b  = malloc(N + 1000);

    /* 1. Identical files: everything should be copied. */
    fill_pattern(a, N, 1);
    memcpy(b, a, N);
    roundtrip("identical files", a, N, b, N, bs, 1);

    /* 2. A few bytes changed in the middle (in place). */
    memcpy(b, a, N);
    b[N / 2] ^= 0xFF;
    b[N / 2 + 1] ^= 0xFF;
    roundtrip("byte change in middle", a, N, b, N, bs, 1);

    /* 3. Bytes inserted near the front (shifts the remainder). */
    memcpy(b, a, 100);
    memset(b + 100, 0x5A, 50);
    memcpy(b + 150, a + 100, N - 100);
    roundtrip("insertion near front", a, N, b, (uint64_t)N + 50, bs, 1);

    /* 4. A block deleted from the middle. */
    memcpy(b, a, 1000);
    memcpy(b + 1000, a + 1000 + 500, N - 1000 - 500);
    roundtrip("deletion in middle", a, N, b, (uint64_t)N - 500, bs, 1);

    /* 5. Data appended to the end. */
    memcpy(b, a, N);
    fill_pattern(b + N, 777, 2);
    roundtrip("append to end", a, N, b, (uint64_t)N + 777, bs, 1);

    /* 6. Completely different content: correct, just no reuse. */
    fill_pattern(b, N, 99);
    roundtrip("totally different", a, N, b, N, bs, 0);

    /* 7. New file smaller than one block. */
    roundtrip("new smaller than block", a, N, b, 10, bs, 0);

    /* 8. New file empty. */
    roundtrip("empty new file", a, N, b, 0, bs, 0);

    /* 9. Old file smaller than a block (no signatures): all literal. */
    roundtrip("old smaller than block", a, 10, b, N, bs, 0);

    free(a);
    free(b);
}

int main(void)
{
    test_crc32();
    test_weak_rolling();
    test_delta();

    printf("\n%d checks, %d failed\n", g_run, g_fail);
    return g_fail == 0 ? 0 : 1;
}
