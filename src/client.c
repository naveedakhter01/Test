/**
 * @file client.c
 * @brief File-transfer client.
 *
 * Connects to an ftserver, requests a file, and writes it to the local
 * filesystem. Two important robustness properties:
 *
 *  - The download is written to a temporary file in the destination directory
 *    and only rename()d into place after its CRC-32 has been verified against
 *    the value the server sends in the DONE trailer. A failed or corrupt
 *    transfer therefore never leaves a partial or wrong file at the
 *    destination, and never destroys a pre-existing good copy.
 *
 *  - If a local copy already exists, the client requests a delta by default:
 *    it sends block signatures of the old copy and the server replies with only
 *    the changed regions (see delta.h). If the delta result fails verification
 *    for any reason, the client transparently falls back to a full transfer.
 *
 * Usage: see usage() or run with --help.
 */
#include "checksum.h"
#include "common.h"
#include "delta.h"
#include "net.h"
#include "protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/** Outcome of one transfer attempt. */
typedef enum {
    XFER_OK            = 0,  /**< file received and verified                   */
    XFER_ERROR         = -1, /**< unrecoverable error (e.g. not found)         */
    XFER_NEEDS_FALLBACK = 2  /**< delta failed verification; retry full        */
} xfer_result;

/* ----------------------------------- helpers ------------------------------------- */

/** @brief Default output name = the last path component of @p remote. */
static const char *basename_of(const char *remote)
{
    const char *slash = strrchr(remote, '/');
    return slash ? slash + 1 : remote;
}

/**
 * @brief Build an mkstemp() template in the same directory as @p output, so the
 *        final rename() is atomic (same filesystem). Caller frees.
 */
static char *make_temp_template(const char *output)
{
    static const char suffix[] = ".ftclient-XXXXXX";
    const char *slash = strrchr(output, '/');
    char       *t;

    if (slash) {
        size_t dlen = (size_t)(slash - output) + 1; /* keep the '/' */
        t = malloc(dlen + sizeof suffix);
        if (t) {
            memcpy(t, output, dlen);
            memcpy(t + dlen, suffix, sizeof suffix);
        }
    } else {
        t = malloc(sizeof suffix);
        if (t)
            memcpy(t, suffix, sizeof suffix);
    }
    return t;
}

/** @brief Write exactly @p len bytes to a (non-socket) file descriptor. */
static int file_write_all(int fd, const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

/** @brief Write @p len bytes from @p data to file @p fd and fold them into @p crc. */
static int write_and_crc(int fd, const uint8_t *data, size_t len, uint32_t *crc)
{
    if (file_write_all(fd, data, len) != 0)
        return -1;
    *crc = crc32_update(*crc, data, len);
    return 0;
}

/* ---------------------- delta signatures ---------------------------------- */

/**
 * @brief Memory-map @p path and compute its block signatures.
 *
 * On success returns the signatures and keeps the file mapped (returned via
 * @p out_map / @p out_size) so the reconstruction step can satisfy COPY
 * instructions directly from the mapping. Returns -1 if the file is missing,
 * too small to be worth a delta, or cannot be mapped — the caller then does a
 * full transfer.
 */
static int load_old_signatures(const char *path, uint32_t blocksize,
                               block_sig **out_sigs, uint32_t *out_n,
                               const uint8_t **out_map, uint64_t *out_size)
{
    *out_sigs = NULL;
    *out_n    = 0;
    *out_map  = NULL;
    *out_size = 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (uint64_t)st.st_size < blocksize || (uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
        close(fd);
        return -1;
    }

    size_t size = (size_t)st.st_size;
    void  *map  = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd); /* the mapping keeps the pages valid after close() */
    if (map == MAP_FAILED)
        return -1;

    if (delta_signatures(map, size, blocksize, out_sigs, out_n) != 0 || *out_n == 0) {
        free(*out_sigs);
        *out_sigs = NULL;
        munmap(map, size);
        return -1;
    }

    *out_map  = map;
    *out_size = size;
    return 0;
}

/* --------------------------- the transfer loop --------------------------------- */

/**
 * @brief Receive the response stream, reconstruct the file, and verify it.
 *
 * @param fd        Connected socket (request already sent).
 * @param output    Destination path.
 * @param old_map   Old file mapping for COPY ops (NULL for a full transfer).
 * @param old_size  Length of @p old_map.
 * @param is_delta  Whether this attempt is a delta (controls fallback result).
 * @return xfer_result.
 */
static xfer_result receive_file(int fd, const char *output,
                                const uint8_t *old_map, uint64_t old_size,
                                int is_delta)
{
    char *tmpl = make_temp_template(output);
    if (!tmpl) {
        log_msg(LOG_ERROR, "out of memory");
        return XFER_ERROR;
    }

    int tmpfd = mkstemp(tmpl);
    if (tmpfd < 0) {
        log_msg(LOG_ERROR, "cannot create temp file near '%s': %s", output, strerror(errno));
        free(tmpl);
        return XFER_ERROR;
    }

    uint32_t    crc           = crc32_start();
    uint32_t    expected_crc  = 0;
    uint64_t    file_size     = 0;
    uint32_t    file_mode     = 0;
    uint64_t    literal_bytes = 0, copy_bytes = 0;
    int         got_header = 0, got_done = 0;
    xfer_result result     = XFER_ERROR;

    for (;;) {
        msg_type type;
        uint8_t *payload = NULL;
        uint32_t len     = 0;

        int r = msg_recv(fd, &type, &payload, &len);
        if (r <= 0) {
            log_msg(LOG_ERROR, "connection closed before transfer completed");
            break;
        }

        int fail = 0;
        switch (type) {
        case MSG_FILE_HEADER:
            if (len < 24) { fail = 1; break; }
            file_size  = get_u64(payload);
            file_mode  = get_u32(payload + 8);
            got_header = 1;
            break;

        case MSG_LITERAL:
            if (!got_header) { fail = 1; break; }
            if (write_and_crc(tmpfd, payload, len, &crc) != 0) {
                log_msg(LOG_ERROR, "write to temp file failed: %s", strerror(errno));
                fail = 1;
                break;
            }
            literal_bytes += len;
            break;

        case MSG_COPY: {
            if (!got_header || len < 16 || !old_map) { fail = 1; break; }
            uint64_t off = get_u64(payload);
            uint32_t n   = get_u32(payload + 8);
            if (off > old_size || n > old_size - off) { /* guards against a bad/stale span */
                log_msg(LOG_ERROR, "COPY out of range of local copy");
                fail = 1;
                break;
            }
            if (write_and_crc(tmpfd, old_map + off, n, &crc) != 0) {
                log_msg(LOG_ERROR, "write to temp file failed: %s", strerror(errno));
                fail = 1;
                break;
            }
            copy_bytes += n;
            break;
        }

        case MSG_DONE:
            /* Require the header first, mirroring LITERAL/COPY, so a stray DONE
             * cannot drive the commit path with an unset file size. */
            if (!got_header || len < 4) { fail = 1; break; }
            expected_crc = get_u32(payload);
            got_done     = 1;
            break;

        case MSG_ERROR: {
            /* Clamp the message length to the bytes actually present: the length
             * field is peer-supplied and must not be trusted to read past the
             * (non-NUL-terminated) frame buffer. */
            uint32_t    code  = (len >= 4) ? get_u32(payload) : ERR_INTERNAL;
            uint32_t    avail = (len > 6) ? (len - 6) : 0;
            uint32_t    mlen  = (len >= 6) ? get_u16(payload + 4) : 0;
            if (mlen > avail)
                mlen = avail;
            log_msg(LOG_ERROR, "server error %u: %.*s", code, (int)mlen,
                    avail ? (const char *)payload + 6 : "");
            fail = 1;
            break;
        }

        default:
            log_msg(LOG_ERROR, "unexpected message type %d", (int)type);
            fail = 1;
            break;
        }

        free(payload);
        if (fail)
            break;
        if (got_done)
            break;
    }

    /* Verify and commit, or discard the temp file. */
    if (got_done) {
        uint32_t final     = crc32_final(crc);
        uint64_t got_bytes = literal_bytes + copy_bytes;
        if (got_bytes != file_size) {
            /* Stream did not reconstruct the advertised number of bytes. */
            log_msg(LOG_WARN, "size mismatch (got %llu, expected %llu)%s",
                    (unsigned long long)got_bytes, (unsigned long long)file_size,
                    is_delta ? "; will retry full" : "");
            result = is_delta ? XFER_NEEDS_FALLBACK : XFER_ERROR;
        } else if (final == expected_crc) {
            fchmod(tmpfd, file_mode ? file_mode : 0644);
            fsync(tmpfd); /* ensure data hits disk before we rename over the old copy */
            close(tmpfd);
            tmpfd = -1;
            if (rename(tmpl, output) == 0) {
                log_msg(LOG_INFO,
                        "received '%s' (%llu bytes) — %llu literal + %llu copied%s",
                        output, (unsigned long long)file_size,
                        (unsigned long long)literal_bytes,
                        (unsigned long long)copy_bytes,
                        is_delta ? " [delta]" : "");
                result = XFER_OK;
            } else {
                log_msg(LOG_ERROR, "rename to '%s' failed: %s", output, strerror(errno));
            }
        } else {
            log_msg(LOG_WARN, "checksum mismatch (got %08x, expected %08x)%s",
                    final, expected_crc, is_delta ? "; will retry full" : "");
            result = is_delta ? XFER_NEEDS_FALLBACK : XFER_ERROR;
        }
    }

    if (tmpfd >= 0)
        close(tmpfd);
    if (result != XFER_OK)
        unlink(tmpl);
    free(tmpl);
    return result;
}

/**
 * @brief Perform one transfer attempt (delta if @p want_delta and a usable
 *        local copy exists, otherwise full).
 */
static xfer_result do_transfer(const char *host, const char *port,
                               const char *remote, const char *output,
                               int want_delta, uint32_t blocksize)
{
    block_sig     *sigs    = NULL;
    uint32_t       nsigs   = 0;
    const uint8_t *old_map = NULL;
    uint64_t       old_size = 0;
    int            is_delta = 0;

    if (want_delta &&
        load_old_signatures(output, blocksize, &sigs, &nsigs, &old_map, &old_size) == 0) {
        /* Use a delta only if the signature list both fits in one protocol
         * frame and stays within the server's accepted signature count;
         * otherwise a full transfer is simpler than juggling a larger block. */
        uint64_t req_bytes = 14ull + strlen(remote) + (uint64_t)nsigs * 8u;
        if (req_bytes <= FT_MAX_PAYLOAD && nsigs <= FT_MAX_SIGS) {
            is_delta = 1;
        } else {
            log_msg(LOG_WARN, "local copy too large for a single delta request; using full transfer");
            free(sigs);
            sigs = NULL;
            nsigs = 0;
            munmap((void *)old_map, (size_t)old_size);
            old_map = NULL;
        }
    }

    int fd = net_connect(host, port);
    if (fd < 0) {
        free(sigs);
        if (old_map)
            munmap((void *)old_map, (size_t)old_size);
        return XFER_ERROR;
    }
    net_set_nodelay(fd);
    net_set_timeout(fd, FT_IO_TIMEOUT_SEC); /* don't hang forever on an unresponsive server */

    request req = {
        .version    = FT_PROTO_VERSION,
        .mode       = is_delta ? MODE_DELTA : MODE_FULL,
        .blocksize  = is_delta ? blocksize : 0,
        .num_blocks = nsigs,
        .name       = (char *)remote,
        .sigs       = sigs,
    };

    xfer_result result;
    if (proto_send_request(fd, &req) != 0)
        result = XFER_ERROR;
    else
        result = receive_file(fd, output, old_map, old_size, is_delta);

    close(fd);
    free(sigs);
    if (old_map)
        munmap((void *)old_map, (size_t)old_size);
    return result;
}

/* ----------------------- list mode -------------------------------- */

/** @brief Request and print the server's directory listing. */
static int do_list(const char *host, const char *port)
{
    int fd = net_connect(host, port);
    if (fd < 0)
        return 1;
    net_set_nodelay(fd);
    net_set_timeout(fd, FT_IO_TIMEOUT_SEC);

    int rc = 1;
    if (msg_send(fd, MSG_LIST_REQUEST, NULL, 0) != 0) {
        close(fd);
        return 1;
    }

    msg_type type    = (msg_type)0;
    uint8_t *payload = NULL;
    uint32_t len     = 0;
    if (msg_recv(fd, &type, &payload, &len) == 1 && type == MSG_LIST_REPLY && len >= 4) {
        uint32_t count = get_u32(payload);
        uint32_t off   = 4;
        printf("%-40s %12s\n", "NAME", "SIZE");
        for (uint32_t i = 0; i < count && off + 2 <= len; i++) {
            uint16_t nlen = get_u16(payload + off);
            off += 2;
            if (off + nlen + 8 > len)
                break;
            printf("%-40.*s %12llu\n", (int)nlen, (const char *)payload + off,
                   (unsigned long long)get_u64(payload + off + nlen));
            off += nlen + 8;
        }
        rc = 0;
    } else if (type == MSG_ERROR && len >= 6) {
        uint32_t avail = len - 6;
        uint32_t mlen  = get_u16(payload + 4);
        if (mlen > avail)
            mlen = avail; /* never read past the received frame */
        log_msg(LOG_ERROR, "server error %u: %.*s", get_u32(payload),
                (int)mlen, avail ? (const char *)payload + 6 : "");
    } else {
        log_msg(LOG_ERROR, "unexpected response to list request");
    }

    free(payload);
    close(fd);
    return rc;
}

/* ----------------------------- main ------------------------------------- */

static void usage(const char *prog)
{
    printf(
        "Usage: %s [options] HOST REMOTE-FILE\n"
        "       %s [options] --list HOST\n"
        "Download REMOTE-FILE from an ftserver to the local filesystem.\n\n"
        "Options:\n"
        "  -p, --port PORT     server port (default: %s)\n"
        "  -o, --output PATH   local output path (default: basename of REMOTE-FILE)\n"
        "  -b, --block SIZE    delta block size in bytes (default: %d)\n"
        "      --full          force a full transfer even if a local copy exists\n"
        "  -l, --list          list files available on the server\n"
        "  -v, --verbose       enable debug logging\n"
        "  -h, --help          show this help and exit\n\n"
        "By default, if the output file already exists the client requests only\n"
        "the differences (a delta) and falls back to a full transfer if needed.\n",
        prog, prog, FT_DEFAULT_PORT, FT_DEFAULT_BLOCK);
}

int main(int argc, char **argv)
{
    const char *port    = FT_DEFAULT_PORT;
    const char *output  = NULL;
    uint32_t    block   = FT_DEFAULT_BLOCK;
    int         force_full = 0;
    int         list_mode  = 0;
    int         verbose    = 0;

    enum { OPT_FULL = 256 };
    static const struct option longopts[] = {
        { "port",    required_argument, 0, 'p' },
        { "output",  required_argument, 0, 'o' },
        { "block",   required_argument, 0, 'b' },
        { "full",    no_argument,       0, OPT_FULL },
        { "list",    no_argument,       0, 'l' },
        { "verbose", no_argument,       0, 'v' },
        { "help",    no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "p:o:b:lvh", longopts, NULL)) != -1) {
        switch (opt) {
        case 'p': port = optarg; break;
        case 'o': output = optarg; break;
        case 'b': {
            long b = atol(optarg);
            if (b < FT_MIN_BLOCK || b > FT_MAX_BLOCK) {
                fprintf(stderr, "block size must be between %d and %u\n",
                        FT_MIN_BLOCK, FT_MAX_BLOCK);
                return 2;
            }
            block = (uint32_t)b;
            break;
        }
        case OPT_FULL: force_full = 1; break;
        case 'l': list_mode = 1; break;
        case 'v': verbose = 1; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 2;
        }
    }

    log_init(verbose);
    signal(SIGPIPE, SIG_IGN);

    if (list_mode) {
        if (optind >= argc) {
            fprintf(stderr, "list mode requires HOST\n");
            return 2;
        }
        return do_list(argv[optind], port);
    }

    if (optind + 2 > argc) {
        usage(argv[0]);
        return 2;
    }
    const char *host   = argv[optind];
    const char *remote = argv[optind + 1];
    if (!output)
        output = basename_of(remote);

    /* Use a delta when a local copy exists and the user has not forced full. */
    int want_delta = !force_full && access(output, R_OK) == 0;

    xfer_result rc = do_transfer(host, port, remote, output, want_delta, block);
    if (rc == XFER_NEEDS_FALLBACK) {
        log_msg(LOG_INFO, "retrying with a full transfer");
        rc = do_transfer(host, port, remote, output, 0, block);
    }
    return rc == XFER_OK ? 0 : 1;
}
