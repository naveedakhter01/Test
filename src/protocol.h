/**
 * @file protocol.h
 * @brief The wire protocol: message types, framing, and (de)serialisation.
 *
 * See docs/PROTOCOL.md for the authoritative byte-level specification and a
 * description of the message exchange. In short:
 *
 *  - Every message is a fixed 8-byte header followed by a payload:
 *        byte 0      : message type
 *        bytes 1..3  : reserved (zero)
 *        bytes 4..7  : payload length, big-endian uint32
 *  - All multi-byte integers on the wire are big-endian (network byte order),
 *    serialised explicitly so the protocol does not depend on host endianness
 *    or struct padding.
 *  - A transfer is a stream: REQUEST -> {FILE_HEADER, (LITERAL|COPY)*, DONE}
 *    or an ERROR. FILE_HEADER carries the size; DONE carries the whole-file
 *    CRC-32 trailer so the server can stream in a single pass.
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>

/** @brief Message type identifiers (the first byte of every frame). */
typedef enum {
    MSG_REQUEST      = 1,  /**< client -> server: please send this file        */
    MSG_LIST_REQUEST = 2,  /**< client -> server: list available files         */
    MSG_FILE_HEADER  = 10, /**< server -> client: size/metadata of the file    */
    MSG_LITERAL      = 11, /**< server -> client: raw bytes to append          */
    MSG_COPY         = 12, /**< server -> client: copy a span from the old file*/
    MSG_DONE         = 13, /**< server -> client: end of transfer + file CRC   */
    MSG_ERROR        = 14, /**< server -> client: request could not be served  */
    MSG_LIST_REPLY   = 15  /**< server -> client: directory listing            */
} msg_type;

/** @brief Application error codes carried by MSG_ERROR. */
typedef enum {
    ERR_NONE          = 0,
    ERR_NOT_FOUND     = 1, /**< requested file does not exist                  */
    ERR_ACCESS_DENIED = 2, /**< name escapes the served directory / not a file */
    ERR_BAD_REQUEST   = 3, /**< malformed request                             */
    ERR_UNSUPPORTED   = 4, /**< unsupported protocol version                  */
    ERR_SERVER_BUSY   = 5, /**< too many concurrent connections               */
    ERR_INTERNAL      = 6  /**< server-side I/O or allocation failure          */
} err_code;

/** @brief Transfer mode requested by the client. */
typedef enum {
    MODE_FULL  = 0, /**< send the whole file                                   */
    MODE_DELTA = 1  /**< send only differences vs the client's block signatures*/
} transfer_mode;

/** @brief One block signature: a weak rolling checksum + a strong CRC-32. */
typedef struct {
    uint32_t weak;
    uint32_t strong;
} block_sig;

/**
 * @brief A parsed MSG_REQUEST.
 *
 * @c name is heap-allocated and NUL-terminated. @c sigs is heap-allocated and
 * holds @c num_blocks entries (NULL when @c num_blocks is 0). Free both with
 * request_free().
 */
typedef struct {
    uint8_t    version;
    uint8_t    mode;       /**< transfer_mode */
    uint32_t   blocksize;  /**< delta block size; 0 for MODE_FULL */
    uint32_t   num_blocks; /**< number of entries in @c sigs       */
    char      *name;       /**< requested file name (relative)     */
    block_sig *sigs;       /**< client's block signatures          */
} request;

/** @brief Release memory owned by a request parsed by proto_recv_request(). */
void request_free(request *req);

/* ---------------- big-endian packing ---------------------------- */
/* Small helpers to read/write integers to/from a byte buffer in network byte
 * order, used by the protocol code and reusable by callers building payloads. */
void     put_u16(uint8_t *p, uint16_t v);
void     put_u32(uint8_t *p, uint32_t v);
void     put_u64(uint8_t *p, uint64_t v);
uint16_t get_u16(const uint8_t *p);
uint32_t get_u32(const uint8_t *p);
uint64_t get_u64(const uint8_t *p);

/* ------------------------------ low-level IO ------------------------------------------- */

/**
 * @brief Send a framed message.
 * @param fd      Connected socket.
 * @param type    Message type.
 * @param payload Payload bytes (may be NULL if @p len is 0).
 * @param len     Payload length.
 * @return 0 on success, -1 on error.
 */
int msg_send(int fd, msg_type type, const void *payload, uint32_t len);

/**
 * @brief Receive one framed message.
 * @param fd       Connected socket.
 * @param type     Out: message type.
 * @param payload  Out: heap-allocated payload (NULL if length 0); caller frees.
 * @param len      Out: payload length.
 * @return  1 on success;
 *          0 if the peer closed the connection cleanly at a frame boundary;
 *         -1 on error (including an oversized length field).
 */
int msg_recv(int fd, msg_type *type, uint8_t **payload, uint32_t *len);

/* -------------------- typed senders/parse ------------------------- */

/** @brief Build and send a MSG_REQUEST from @p req. @return 0/-1. */
int proto_send_request(int fd, const request *req);

/**
 * @brief Parse the payload of a MSG_REQUEST into @p out.
 * @return 0 on success, -1 if the payload is malformed. On success the caller
 *         owns @p out and must release it with request_free().
 */
int proto_parse_request(const uint8_t *payload, uint32_t len, request *out);

/** @brief Send MSG_FILE_HEADER. @return 0/-1. */
int proto_send_file_header(int fd, uint64_t size, uint32_t mode, int64_t mtime);

/** @brief Send MSG_COPY (copy @p length bytes from the old file at @p offset). */
int proto_send_copy(int fd, uint64_t offset, uint32_t length);

/** @brief Send MSG_DONE carrying the whole-file CRC-32. @return 0/-1. */
int proto_send_done(int fd, uint32_t file_crc);

/** @brief Send a MSG_ERROR with code @p code and a human-readable @p message. */
int proto_send_error(int fd, err_code code, const char *message);

#endif /* PROTOCOL_H */
