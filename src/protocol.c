/**
 * @file protocol.c
 * @brief Implementation of the wire protocol (see protocol.h, docs/PROTOCOL.md).
 */
#include "protocol.h"
#include "common.h"
#include "net.h"

#include <stdlib.h>
#include <string.h>

/* The fixed message header: type(1) + reserved(3) + length(4). */
#define HDR_SIZE 8

/* --------------------- big-endian packing ---------------------------- */

void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v >> 32));
    put_u32(p + 4, (uint32_t)v);
}

uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) << 32 | get_u32(p + 4);
}

/* ----------------------- low-level IO ------------------------------- */

int msg_send(int fd, msg_type type, const void *payload, uint32_t len)
{
    uint8_t hdr[HDR_SIZE] = { 0 };
    hdr[0] = (uint8_t)type;
    put_u32(hdr + 4, len);

    if (write_full(fd, hdr, HDR_SIZE) != 0)
        return -1;
    if (len > 0 && write_full(fd, payload, len) != 0)
        return -1;
    return 0;
}

int msg_recv(int fd, msg_type *type, uint8_t **payload, uint32_t *len)
{
    uint8_t hdr[HDR_SIZE];
    int     r = read_full(fd, hdr, HDR_SIZE);
    if (r == 0)
        return 0; /* clean shutdown at a frame boundary */
    if (r < 0)
        return -1;

    uint32_t length = get_u32(hdr + 4);
    if (length > FT_MAX_PAYLOAD) {
        log_msg(LOG_WARN, "rejecting oversized frame: %u bytes", length);
        return -1;
    }

    uint8_t *buf = NULL;
    if (length > 0) {
        buf = malloc(length);
        if (!buf) {
            log_msg(LOG_ERROR, "out of memory for %u-byte frame", length);
            return -1;
        }
        if (read_full(fd, buf, length) != 1) { /* EOF here means truncation */
            free(buf);
            return -1;
        }
    }

    *type    = (msg_type)hdr[0];
    *payload = buf;
    *len     = length;
    return 1;
}

/* ------------------------------- MSG_REQUEST ------------------------------------------- */

/* Fixed-size prefix of a REQUEST payload, before the name and signatures:
 *   version(1) mode(1) reserved(2) blocksize(4) num_blocks(4) name_len(2) */
#define REQ_FIXED 14

void request_free(request *req)
{
    if (!req)
        return;
    free(req->name);
    free(req->sigs);
    req->name = NULL;
    req->sigs = NULL;
}

int proto_send_request(int fd, const request *req)
{
    size_t name_len = strlen(req->name);
    if (name_len > 0xFFFF) {
        log_msg(LOG_ERROR, "file name too long (%lu bytes)", (unsigned long)name_len);
        return -1;
    }

    size_t   sigs_bytes = (size_t)req->num_blocks * 8u;
    size_t   total      = REQ_FIXED + name_len + sigs_bytes;
    uint8_t *buf        = malloc(total ? total : 1);
    if (!buf) {
        log_msg(LOG_ERROR, "out of memory building request");
        return -1;
    }

    buf[0] = req->version;
    buf[1] = req->mode;
    put_u16(buf + 2, 0); /* reserved */
    put_u32(buf + 4, req->blocksize);
    put_u32(buf + 8, req->num_blocks);
    put_u16(buf + 12, (uint16_t)name_len);
    memcpy(buf + REQ_FIXED, req->name, name_len);

    uint8_t *p = buf + REQ_FIXED + name_len;
    for (uint32_t i = 0; i < req->num_blocks; i++) {
        put_u32(p, req->sigs[i].weak);
        put_u32(p + 4, req->sigs[i].strong);
        p += 8;
    }

    int rc = msg_send(fd, MSG_REQUEST, buf, (uint32_t)total);
    free(buf);
    return rc;
}

int proto_parse_request(const uint8_t *payload, uint32_t len, request *out)
{
    memset(out, 0, sizeof *out);
    if (len < REQ_FIXED)
        return -1;

    out->version       = payload[0];
    out->mode          = payload[1];
    out->blocksize     = get_u32(payload + 4);
    out->num_blocks    = get_u32(payload + 8);
    uint16_t name_len  = get_u16(payload + 12);

    /* Refuse an implausibly large signature count before allocating for it. */
    if (out->num_blocks > FT_MAX_SIGS)
        return -1;

    /* Validate that the declared name and signatures fit exactly within the
     * frame. Computing in 64-bit avoids any multiply/add overflow. */
    uint64_t need = (uint64_t)REQ_FIXED + name_len + (uint64_t)out->num_blocks * 8u;
    if (need != len)
        return -1;

    out->name = malloc((size_t)name_len + 1);
    if (!out->name)
        return -1;
    memcpy(out->name, payload + REQ_FIXED, name_len);
    out->name[name_len] = '\0';

    if (out->num_blocks > 0) {
        out->sigs = malloc((size_t)out->num_blocks * sizeof(block_sig));
        if (!out->sigs) {
            request_free(out);
            return -1;
        }
        const uint8_t *p = payload + REQ_FIXED + name_len;
        for (uint32_t i = 0; i < out->num_blocks; i++) {
            out->sigs[i].weak   = get_u32(p);
            out->sigs[i].strong = get_u32(p + 4);
            p += 8;
        }
    }
    return 0;
}

/* ----------------------- typed server responses ------------------------------------- */

int proto_send_file_header(int fd, uint64_t size, uint32_t mode, int64_t mtime)
{
    uint8_t buf[24];
    put_u64(buf, size);
    put_u32(buf + 8, mode);
    put_u32(buf + 12, 0); /* reserved */
    put_u64(buf + 16, (uint64_t)mtime);
    return msg_send(fd, MSG_FILE_HEADER, buf, sizeof buf);
}

int proto_send_copy(int fd, uint64_t offset, uint32_t length)
{
    uint8_t buf[16];
    put_u64(buf, offset);
    put_u32(buf + 8, length);
    put_u32(buf + 12, 0); /* reserved */
    return msg_send(fd, MSG_COPY, buf, sizeof buf);
}

int proto_send_done(int fd, uint32_t file_crc)
{
    uint8_t buf[8];
    put_u32(buf, file_crc);
    put_u32(buf + 4, 0); /* reserved */
    return msg_send(fd, MSG_DONE, buf, sizeof buf);
}

int proto_send_error(int fd, err_code code, const char *message)
{
    size_t mlen = message ? strlen(message) : 0;
    if (mlen > 0xFFFF)
        mlen = 0xFFFF;

    size_t   total = 6 + mlen;
    uint8_t *buf   = malloc(total);
    if (!buf)
        return -1;
    put_u32(buf, (uint32_t)code);
    put_u16(buf + 4, (uint16_t)mlen);
    if (mlen)
        memcpy(buf + 6, message, mlen);

    int rc = msg_send(fd, MSG_ERROR, buf, (uint32_t)total);
    free(buf);
    return rc;
}
