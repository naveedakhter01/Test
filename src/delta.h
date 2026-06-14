/**
 * @file delta.h
 * @brief The delta (differential transfer) algorithm.
 *
 * This is the rsync rolling-checksum scheme, which lets the server send only
 * the parts of a file that differ from the copy the client already has, even
 * when edits insert or delete bytes (and therefore shift everything after
 * them). The mechanism:
 *
 *   1. The client splits its OLD copy into fixed-size blocks and computes, for
 *      each, a weak rolling checksum and a strong CRC-32 (delta_signatures()).
 *      It sends these "signatures" to the server.
 *   2. The server slides a block-sized window one byte at a time over the NEW
 *      file. At each position it cheaply tests the window's weak checksum
 *      against the client's blocks; on a weak hit it confirms with the strong
 *      checksum (delta_generate() + a sig_table).
 *   3. Where a block matches, the server emits a COPY instruction (take these
 *      bytes from the old file); elsewhere it emits the differing bytes as
 *      LITERAL data. Adjacent COPYs are coalesced so unchanged regions cost
 *      almost nothing on the wire.
 *
 * The algorithm is expressed against in-memory buffers and an output "sink",
 * with no knowledge of sockets, so it can be exercised directly by unit tests
 * and reused by the server with an mmap'd file and a socket-writing sink.
 */
#ifndef DELTA_H
#define DELTA_H

#include "protocol.h" /* block_sig */

#include <stdint.h>

/**
 * @brief Compute block signatures for @p buf (the caller's old copy).
 *
 * Produces one signature per *full* block of @p blocksize bytes; a trailing
 * partial block is not represented (any new data matching it is simply sent as
 * literal, which is correct, just slightly less optimal). If the buffer yields
 * no full blocks, or more than FT_MAX_SIGS of them, it succeeds with @p out_n
 * set to 0 so the caller falls back to a full transfer.
 *
 * @param buf        Buffer to sign.
 * @param len        Length of @p buf.
 * @param blocksize  Block size (must be > 0).
 * @param out_sigs   Out: heap-allocated array of signatures (caller frees), or
 *                   NULL when @p out_n is 0.
 * @param out_n      Out: number of signatures produced (may be 0; see above).
 * @return 0 on success, -1 on allocation failure.
 */
int delta_signatures(const uint8_t *buf, uint64_t len, uint32_t blocksize,
                     block_sig **out_sigs, uint32_t *out_n);

/** @brief Opaque index over a set of block signatures (built on the server). */
typedef struct sig_table sig_table;

/**
 * @brief Build a lookup index from the client's block signatures.
 * @param sigs       Signature array (offset of block i is i * @p blocksize).
 * @param n          Number of signatures.
 * @param blocksize  Block size the signatures were computed with.
 * @return A heap-allocated table (free with sig_table_free()), or NULL on
 *         allocation failure.
 */
sig_table *sig_table_build(const block_sig *sigs, uint32_t n, uint32_t blocksize);

/** @brief Release a table from sig_table_build(). */
void sig_table_free(sig_table *t);

/**
 * @brief Destination for the instructions produced by delta_generate().
 *
 * Each callback returns 0 on success or -1 to abort generation (e.g. a socket
 * write failed). @c ctx is passed through untouched.
 */
typedef struct {
    int (*literal)(void *ctx, const uint8_t *data, uint32_t len);
    int (*copy)(void *ctx, uint64_t offset, uint32_t len);
    void *ctx;
} delta_sink;

/**
 * @brief Generate a delta of @p buf against @p t and feed it to @p sink.
 *
 * Emits a sequence of literal/copy instructions that together reconstruct
 * @p buf[0..len) from the old file the signatures describe. Literal runs are
 * chunked so no single emission exceeds FT_IO_CHUNK; copy runs are split so no
 * single emission exceeds the 32-bit length the protocol can carry.
 *
 * @return 0 on success, -1 if a sink callback returned -1.
 */
int delta_generate(const uint8_t *buf, uint64_t len, const sig_table *t,
                   uint32_t blocksize, const delta_sink *sink);

#endif /* DELTA_H */
