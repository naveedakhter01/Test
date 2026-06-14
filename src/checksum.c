/**
 * @file checksum.c
 * @brief Implementation of the CRC-32 and rolling weak checksum (see checksum.h).
 */
#include "checksum.h"

#include <pthread.h>

/* -------------------------------------------------------------------------- */
/* CRC-32                                                                      */
/* -------------------------------------------------------------------------- */

static uint32_t crc_table[256];
static pthread_once_t crc_table_once = PTHREAD_ONCE_INIT;

/** @brief Build the 256-entry lookup table (called exactly once, thread-safe). */
static void crc32_build_table(void)
{
    const uint32_t poly = 0xEDB88320u; /* reflected IEEE 802.3 polynomial */
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (poly ^ (c >> 1)) : (c >> 1);
        crc_table[i] = c;
    }
}

uint32_t crc32_start(void)
{
    pthread_once(&crc_table_once, crc32_build_table);
    return 0xFFFFFFFFu;
}

uint32_t crc32_update(uint32_t crc, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    for (size_t i = 0; i < len; i++)
        crc = crc_table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc;
}

uint32_t crc32_final(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFu;
}

uint32_t crc32(const void *buf, size_t len)
{
    return crc32_final(crc32_update(crc32_start(), buf, len));
}

/* -------------------------------------------------------------------------- */
/* Rolling weak checksum                                                      */
/*                                                                            */
/* Definitions (CHAR_OFFSET is 0, so it is omitted):                          */
/*   s1 = sum_{i}        b_i                                                   */
/*   s2 = sum_{i} (len-i) b_i   (equivalently the running sum of partial s1s)  */
/* The roll step is the standard rsync update for a window of fixed length.    */
/* -------------------------------------------------------------------------- */

void weak_init(weak_state *st, const uint8_t *buf, uint32_t len)
{
    uint32_t s1 = 0, s2 = 0;
    for (uint32_t i = 0; i < len; i++) {
        s1 += buf[i];
        s2 += s1;
    }
    st->s1 = s1;
    st->s2 = s2;
}

void weak_roll(weak_state *st, uint8_t out, uint8_t in, uint32_t len)
{
    st->s1 += (uint32_t)in - (uint32_t)out;
    st->s2 += st->s1 - len * (uint32_t)out;
}
