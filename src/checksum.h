/**
 * @file checksum.h
 * @brief Checksum primitives used by the file-transfer protocol.
 *
 * Two algorithms are provided, both implemented from scratch so the project
 * depends only on the C standard library and POSIX:
 *
 *  - CRC-32 (IEEE 802.3 polynomial). Used for end-to-end integrity
 *    verification of a transferred file and as the "strong" checksum of a
 *    block in the delta algorithm. It detects accidental corruption; it is
 *    not a cryptographic hash and is not intended to resist a deliberate
 *    attacker (the task states the content is not sensitive).
 *
 *  - A rolling "weak" checksum (the rsync/adler-style sum). It can be updated
 *    in O(1) as a fixed-size window slides over a buffer, which is what makes
 *    the delta algorithm able to find matching blocks at arbitrary offsets.
 */
#ifndef CHECKSUM_H
#define CHECKSUM_H

#include <stddef.h>
#include <stdint.h>

/* ----------------------------------------------------------------------------
 * CRC-32 (IEEE 802.3, reflected, polynomial 0xEDB88320)
 *
 * Usage as a one-shot:      crc = crc32(buf, len);
 * Usage incrementally:      c = crc32_start();
 *                           c = crc32_update(c, buf, len);   // repeat
 *                           crc = crc32_final(c);
 * ------------------------------------------------------------------------- */

/** @brief Return the initial CRC-32 accumulator value. */
uint32_t crc32_start(void);

/**
 * @brief Fold @p len bytes of @p buf into a running CRC-32 accumulator.
 * @param crc Accumulator returned by crc32_start() or a previous update.
 * @return The updated accumulator (not yet finalised).
 */
uint32_t crc32_update(uint32_t crc, const void *buf, size_t len);

/** @brief Finalise an accumulator into the CRC-32 value. */
uint32_t crc32_final(uint32_t crc);

/** @brief Convenience one-shot CRC-32 over a single buffer. */
uint32_t crc32(const void *buf, size_t len);

/* ----------------------------------------------------------------------------
 * Rolling "weak" checksum.
 *
 * The state is the pair (s1, s2) kept as full 32-bit running sums; the 32-bit
 * digest is formed from their low 16 bits. Keeping the raw sums (rather than
 * pre-masked values) is what allows the O(1) roll step to stay exact.
 * ------------------------------------------------------------------------- */

/** @brief Rolling-checksum state for a window of bytes. */
typedef struct {
    uint32_t s1; /**< Running sum of the window bytes.            */
    uint32_t s2; /**< Running weighted sum of the window bytes.   */
} weak_state;

/**
 * @brief Initialise @p st with the weak checksum of @p buf[0..len).
 * @param st  State to populate.
 * @param buf First byte of the window.
 * @param len Window length in bytes.
 */
void weak_init(weak_state *st, const uint8_t *buf, uint32_t len);

/**
 * @brief Slide the window one byte to the right in O(1).
 *
 * Removes @p out (the byte leaving the window on the left) and adds @p in
 * (the byte entering on the right). @p len is the (unchanged) window length.
 */
void weak_roll(weak_state *st, uint8_t out, uint8_t in, uint32_t len);

/** @brief Return the 32-bit digest for the current state. */
static inline uint32_t weak_digest(const weak_state *st)
{
    return (st->s1 & 0xffffu) | ((st->s2 & 0xffffu) << 16);
}

#endif /* CHECKSUM_H */
