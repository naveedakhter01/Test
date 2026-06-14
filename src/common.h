/**
 * @file common.h
 * @brief Project-wide constants and a small thread-safe logging facility.
 */
#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>

/** Default TCP port used by both client and server when none is given. */
#define FT_DEFAULT_PORT "5050"

/** Wire protocol version. Bumped on any incompatible change to PROTOCOL.md. */
#define FT_PROTO_VERSION 1

/**
 * Default delta block size in bytes. Larger blocks mean smaller signature
 * uploads but coarser matching; this is a reasonable balance for the
 * "small edits to large-ish files" case and can be overridden on the client.
 */
#define FT_DEFAULT_BLOCK 2048
#define FT_MIN_BLOCK     64
#define FT_MAX_BLOCK     (1u << 20) /* 1 MiB */

/**
 * Size of the buffer used for streaming file data. Kept comfortably large so
 * that on a high-latency link we put many bytes in flight per write() and are
 * not dominated by per-message framing overhead.
 */
#define FT_IO_CHUNK (64 * 1024)

/**
 * Upper bound on a single protocol message payload. This caps how much memory
 * a peer can make us allocate from one frame, so a malformed or hostile length
 * field cannot exhaust the process. File data is streamed in <= FT_IO_CHUNK
 * pieces, so only the (rarely large) block-signature list approaches this.
 */
#define FT_MAX_PAYLOAD (64u * 1024u * 1024u)

/** Default cap on concurrent client connections (overridable with --max-conns). */
#define FT_DEFAULT_MAX_CONNS 64

/**
 * Per-operation socket timeout in seconds, applied to every accepted connection
 * (and to the client). It bounds any single read/write, so a peer that stops
 * making progress is dropped rather than holding its worker thread forever. It
 * is an idle timeout, not a whole-transfer deadline, so it does not penalise a
 * genuinely slow-but-progressing link (the task notes the link may be slow).
 * It does not by itself stop a deliberately *trickling* client under a
 * thread-per-connection model; see the README "limitations" for that trade-off.
 */
#define FT_IO_TIMEOUT_SEC 30

/**
 * Upper bound on the number of delta block signatures accepted in one request.
 * A request frame could otherwise declare millions of tiny blocks and force the
 * server to allocate a disproportionately large signature index (memory
 * amplification). The client keeps itself within this bound and falls back to a
 * full transfer otherwise; the server rejects requests that exceed it.
 */
#define FT_MAX_SIGS (1u << 20)

/* ---------------------------------- logging ------------------------------------------- */

/** @brief Severity levels for log_msg(). */
typedef enum {
    LOG_ERROR = 0,
    LOG_WARN,
    LOG_INFO,
    LOG_DEBUG
} log_level;

/**
 * @brief Configure logging.
 * @param verbose If non-zero, LOG_DEBUG messages are emitted; otherwise they
 *                are suppressed.
 */
void log_init(int verbose);

/**
 * @brief Emit a timestamped, level-tagged log line to stderr.
 *
 * Output is serialised with a mutex so lines from concurrent server threads do
 * not interleave. Use like printf().
 */
void log_msg(log_level level, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

#endif /* COMMON_H */
