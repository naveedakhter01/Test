/**
 * @file server.c
 * @brief Concurrent file-transfer server.
 *
 * Listens on a TCP port and serves read-only files from a single directory.
 * Each accepted connection is handled on its own detached thread and all of a
 * connection's resources are released on a single cleanup path when its thread
 * ends. A per-operation socket timeout bounds connections that stop making
 * progress and concurrency is capped, so one client's failure is contained.
 *
 * Concurrency is bounded (a connection over the limit is politely refused), and
 * on SIGINT/SIGTERM the server stops accepting and waits briefly for in-flight
 * transfers to drain before exiting.
 *
 * Usage: see usage() or run with --help.
 */
#include "checksum.h"
#include "common.h"
#include "delta.h"
#include "net.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ----------------------- global state---------------------------------- */

/** Set to 0 by the signal handler to request a graceful shutdown. */
static volatile sig_atomic_t g_running = 1;

/** Live connection accounting, used to enforce the cap and to drain on exit. */
static int             g_active = 0;
static int             g_max_conns = FT_DEFAULT_MAX_CONNS;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;

/** Per-connection context handed to each worker thread (owned by the thread). */
typedef struct {
    int                fd;
    const char        *base;     /**< canonical served directory (shared, RO) */
    struct sockaddr_in addr;
    char               peer[64]; /**< "ip:port", for logging                  */
} conn_ctx;

/* ------------------------ path resolution -------------------------------- */

/**
 * @brief Resolve a client-supplied @p name to a real path inside @p base.
 *
 * Rejects anything that escapes the served directory (e.g. "..", absolute
 * paths, or symlinks pointing outside) by canonicalising with realpath() and
 * verifying the result is prefixed by @p base. This is the security boundary
 * of the server.
 *
 * @param base Canonical served directory (no trailing slash unless it is "/").
 * @param name Requested file name.
 * @param err  Out: error code to report if resolution fails.
 * @return Heap-allocated canonical path (caller frees) or NULL on failure.
 */
static char *resolve_path(const char *base, const char *name, err_code *err)
{
    if (name[0] == '\0') {
        *err = ERR_BAD_REQUEST;
        return NULL;
    }

    size_t blen = strlen(base);
    char  *cand = malloc(blen + 1 + strlen(name) + 1);
    if (!cand) {
        *err = ERR_INTERNAL;
        return NULL;
    }
    sprintf(cand, "%s/%s", base, name);

    char *resolved = realpath(cand, NULL);
    free(cand);
    if (!resolved) {
        /* Report a uniform NOT_FOUND regardless of the underlying errno: a
         * NOT_FOUND vs ACCESS_DENIED distinction here would let a client probe
         * the existence/permissions of arbitrary paths outside the served
         * directory (an information-disclosure oracle). */
        *err = ERR_NOT_FOUND;
        return NULL;
    }

    /* Confirm the canonical path is within base. The extra '/' guards against
     * a sibling like "/srv-evil" sharing the "/srv" prefix. */
    int inside;
    if (strcmp(base, "/") == 0)
        inside = (resolved[0] == '/');
    else
        inside = strncmp(resolved, base, blen) == 0 && resolved[blen] == '/';

    if (!inside) {
        /* Log the escape attempt for the operator, but tell the client the same
         * NOT_FOUND as for any other unavailable file (no oracle). */
        log_msg(LOG_WARN, "denied path escape: '%s' -> '%s'", name, resolved);
        free(resolved);
        *err = ERR_NOT_FOUND;
        return NULL;
    }
    return resolved;
}

/* ------------------------------- file transfers ---------------------------- */

/** Aggregates the bytes a delta sends, for the per-connection log line. */
typedef struct {
    int      fd;
    uint64_t literal_bytes;
    uint64_t copy_bytes;
} send_ctx;

static int sink_literal(void *ctx, const uint8_t *data, uint32_t len)
{
    send_ctx *s = ctx;
    s->literal_bytes += len;
    return msg_send(s->fd, MSG_LITERAL, data, len);
}

static int sink_copy(void *ctx, uint64_t offset, uint32_t len)
{
    send_ctx *s = ctx;
    s->copy_bytes += len;
    return proto_send_copy(s->fd, offset, len);
}

/**
 * @brief Stream the whole file as LITERAL frames, computing its CRC en route.
 * @return 0 on success, -1 on a socket or read error.
 */
static int serve_full(int fd, int filefd, uint32_t *out_crc)
{
    uint8_t *buf = malloc(FT_IO_CHUNK);
    if (!buf)
        return -1;

    if (lseek(filefd, 0, SEEK_SET) == (off_t)-1) {
        free(buf);
        return -1;
    }

    uint32_t crc = crc32_start();
    int      rc  = 0;
    for (;;) {
        ssize_t r = read(filefd, buf, FT_IO_CHUNK);
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            rc = -1;
            break;
        }
        crc = crc32_update(crc, buf, (size_t)r);
        if (msg_send(fd, MSG_LITERAL, buf, (uint32_t)r) != 0) {
            rc = -1;
            break;
        }
    }
    free(buf);
    *out_crc = crc32_final(crc);
    return rc;
}

/**
 * @brief Serve the file as a delta against the client's block signatures.
 * @return 0 on success, -1 on error (caller may fall back to serve_full).
 */
static int serve_delta(int filefd, uint64_t size, const request *req,
                       uint32_t *out_crc, send_ctx *stats)
{
    if (size > (uint64_t)SIZE_MAX) /* cannot mmap a file larger than address space */
        return -1;

    void *map = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, filefd, 0);
    if (map == MAP_FAILED)
        return -1;

    sig_table *tab = sig_table_build(req->sigs, req->num_blocks, req->blocksize);
    if (!tab) {
        munmap(map, (size_t)size);
        return -1;
    }

    const uint8_t *buf = map;
    *out_crc = crc32(buf, (size_t)size);

    delta_sink sink = { sink_literal, sink_copy, stats };
    int rc = delta_generate(buf, size, tab, req->blocksize, &sink);

    sig_table_free(tab);
    munmap(map, (size_t)size);
    return rc;
}

/* ------------------------- request handlers ------------------------------- */

/** @brief Serve a MSG_REQUEST: validate, resolve, and stream the file. */
static void handle_get(conn_ctx *c, request *req)
{
    if (req->version != FT_PROTO_VERSION) {
        proto_send_error(c->fd, ERR_UNSUPPORTED, "unsupported protocol version");
        return;
    }

    err_code err;
    char    *path = resolve_path(c->base, req->name, &err);
    if (!path) {
        proto_send_error(c->fd, err, "cannot serve requested file");
        log_msg(LOG_INFO, "%s GET '%s' rejected (err=%d)", c->peer, req->name, err);
        return;
    }

    /* O_NOFOLLOW closes the realpath()->open() TOCTOU window for the final
     * component: `path` is already canonical (realpath resolved every symlink),
     * so this never rejects a legitimate in-base symlink, but it does refuse to
     * follow a symlink swapped in after the check. (A swap of an intermediate
     * *directory* component is still a residual race, only relevant if the
     * served directory is writable by untrusted users — see README.) */
    int filefd = open(path, O_RDONLY | O_NOFOLLOW);
    if (filefd < 0) {
        proto_send_error(c->fd, ERR_NOT_FOUND, "cannot open file");
        free(path);
        return;
    }

    struct stat st;
    if (fstat(filefd, &st) != 0 || !S_ISREG(st.st_mode)) {
        proto_send_error(c->fd, ERR_ACCESS_DENIED, "not a regular file");
        close(filefd);
        free(path);
        return;
    }

    uint64_t size = (uint64_t)st.st_size;
    if (proto_send_file_header(c->fd, size, st.st_mode & 0777,
                               (int64_t)st.st_mtime) != 0) {
        close(filefd);
        free(path);
        return;
    }

    /* Choose delta when the client asked for it, supplied signatures, and the
     * block size is sane; otherwise (or on any delta error) send the whole
     * file. The end-to-end CRC in DONE lets the client verify either way. */
    send_ctx stats = { c->fd, 0, 0 };
    uint32_t crc   = 0;
    int      rc;
    int      used_delta = 0;

    if (req->mode == MODE_DELTA && req->num_blocks > 0 && size > 0 &&
        req->blocksize >= FT_MIN_BLOCK && req->blocksize <= FT_MAX_BLOCK) {
        rc = serve_delta(filefd, size, req, &crc, &stats);
        if (rc == 0) {
            used_delta = 1;
        } else if (stats.literal_bytes == 0 && stats.copy_bytes == 0) {
            /* The delta failed before any bytes were sent (e.g. mmap failed),
             * so the response stream is still empty and we can safely switch
             * to a full transfer. */
            log_msg(LOG_WARN, "%s delta setup failed, sending full file", c->peer);
            rc = serve_full(c->fd, filefd, &crc);
        } else {
            /* Bytes were already streamed; we cannot restart on this
             * connection. This only happens when the socket itself failed, so
             * the client has gone away and will retry. */
            log_msg(LOG_WARN, "%s delta aborted mid-stream", c->peer);
        }
    } else {
        rc = serve_full(c->fd, filefd, &crc);
    }

    if (rc == 0 && proto_send_done(c->fd, crc) == 0) {
        if (used_delta)
            log_msg(LOG_INFO, "%s GET '%s' delta ok: %llu literal + %llu copied of %llu bytes",
                    c->peer, req->name,
                    (unsigned long long)stats.literal_bytes,
                    (unsigned long long)stats.copy_bytes,
                    (unsigned long long)size);
        else
            log_msg(LOG_INFO, "%s GET '%s' full ok: %llu bytes",
                    c->peer, req->name, (unsigned long long)size);
    } else {
        log_msg(LOG_WARN, "%s GET '%s' aborted (peer closed?)", c->peer, req->name);
    }

    close(filefd);
    free(path);
}

/** @brief Serve a MSG_LIST_REQUEST: list regular files in the served directory. */
static void handle_list(conn_ctx *c)
{
    DIR *d = opendir(c->base);
    if (!d) {
        proto_send_error(c->fd, ERR_INTERNAL, "cannot read directory");
        return;
    }

    /* Build the reply payload incrementally: count placeholder, then entries. */
    size_t   cap = 256, used = 4; /* first 4 bytes hold the count */
    uint8_t *buf = malloc(cap);
    if (!buf) {
        closedir(d);
        proto_send_error(c->fd, ERR_INTERNAL, "out of memory");
        return;
    }

    uint32_t       count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char full[PATH_MAX];
        if ((size_t)snprintf(full, sizeof full, "%s/%s", c->base, de->d_name) >= sizeof full)
            continue; /* path too long for our stat buffer; skip it */

        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        size_t nlen = strlen(de->d_name);
        if (nlen > 0xFFFF)
            continue;

        size_t need = used + 2 + nlen + 8;
        if (need > cap) {
            while (need > cap)
                cap *= 2;
            uint8_t *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                closedir(d);
                proto_send_error(c->fd, ERR_INTERNAL, "out of memory");
                return;
            }
            buf = nb;
        }
        put_u16(buf + used, (uint16_t)nlen);
        used += 2;
        memcpy(buf + used, de->d_name, nlen);
        used += nlen;
        put_u64(buf + used, (uint64_t)st.st_size);
        used += 8;
        count++;
    }
    closedir(d);

    put_u32(buf, count);
    if (msg_send(c->fd, MSG_LIST_REPLY, buf, (uint32_t)used) == 0)
        log_msg(LOG_INFO, "%s LIST ok: %u files", c->peer, count);
    free(buf);
}

/**
 * @brief Read and dispatch the single request on a connection.
 *
 * Centralises resource ownership: the request and the received payload are
 * freed here on every path.
 */
static void handle_client(conn_ctx *c)
{
    msg_type type;
    uint8_t *payload = NULL;
    uint32_t len     = 0;

    int r = msg_recv(c->fd, &type, &payload, &len);
    if (r <= 0)
        return; /* client closed before sending, or a read error */

    if (type == MSG_LIST_REQUEST) {
        handle_list(c);
    } else if (type == MSG_REQUEST) {
        request req;
        if (proto_parse_request(payload, len, &req) != 0) {
            proto_send_error(c->fd, ERR_BAD_REQUEST, "malformed request");
        } else {
            handle_get(c, &req);
            request_free(&req);
        }
    } else {
        proto_send_error(c->fd, ERR_BAD_REQUEST, "unexpected message");
    }

    free(payload);
}

/* ---------------------- thread plumbing ------------------------------ */

/** @brief Worker thread entry: serve one connection, then release everything. */
static void *client_thread(void *arg)
{
    conn_ctx *c = arg;
    log_msg(LOG_DEBUG, "%s connected", c->peer);

    handle_client(c);

    close(c->fd);
    free(c);

    pthread_mutex_lock(&g_lock);
    g_active--;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

/* ------------------------------------- main ----------------------------------- */

static void usage(const char *prog)
{
    printf(
        "Usage: %s [options]\n"
        "Serve files from a directory over TCP to ftclient.\n\n"
        "Options:\n"
        "  -d, --dir DIR        directory to serve (default: current directory)\n"
        "  -p, --port PORT      port to listen on, or 0 for an ephemeral port\n"
        "                       (default: %s)\n"
        "  -m, --max-conns N    max concurrent connections (default: %d)\n"
        "  -v, --verbose        enable debug logging\n"
        "  -h, --help           show this help and exit\n",
        prog, FT_DEFAULT_PORT, FT_DEFAULT_MAX_CONNS);
}

int main(int argc, char **argv)
{
    const char *dir     = ".";
    const char *port    = FT_DEFAULT_PORT;
    int         verbose = 0;

    static const struct option longopts[] = {
        { "dir",       required_argument, 0, 'd' },
        { "port",      required_argument, 0, 'p' },
        { "max-conns", required_argument, 0, 'm' },
        { "verbose",   no_argument,       0, 'v' },
        { "help",      no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "d:p:m:vh", longopts, NULL)) != -1) {
        switch (opt) {
        case 'd': dir = optarg; break;
        case 'p': port = optarg; break;
        case 'm':
            g_max_conns = atoi(optarg);
            if (g_max_conns < 1) {
                fprintf(stderr, "max-conns must be >= 1\n");
                return 2;
            }
            break;
        case 'v': verbose = 1; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 2;
        }
    }

    log_init(verbose);

    /* Ignore SIGPIPE: writing to a client that has gone away must return an
     * error to the worker thread, not kill the whole server. */
    signal(SIGPIPE, SIG_IGN);

    /* Install graceful-shutdown handlers. The accept loop polls with a short
     * timeout, so it re-checks g_running promptly even if the signal happens to
     * be delivered to a worker thread rather than the main thread; omitting
     * SA_RESTART additionally makes poll() return EINTR for an immediate wakeup
     * when the main thread handles the signal. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    char *base = realpath(dir, NULL);
    if (!base) {
        log_msg(LOG_ERROR, "cannot resolve served directory '%s': %s",
                dir, strerror(errno));
        return 1;
    }

    int bound_port = 0;
    int listen_fd  = net_listen(port, 128, &bound_port);
    if (listen_fd < 0) {
        free(base);
        return 1;
    }
    log_msg(LOG_INFO, "serving '%s' on port %d (max %d connections)",
            base, bound_port, g_max_conns);

    /* Non-blocking listen socket: the accept loop waits via poll() and treats a
     * spurious readiness as a no-op rather than blocking in accept(). */
    fcntl(listen_fd, F_SETFL, O_NONBLOCK);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    while (g_running) {
        /* Wait for an incoming connection with a short timeout instead of
         * blocking in accept(), so the loop re-checks g_running within ~0.5s of
         * a shutdown request — regardless of whether the signal was delivered to
         * this thread or to a worker, and with no check-then-block race. */
        struct pollfd pfd = { .fd = listen_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0)
            continue; /* timeout or EINTR: loop back and re-check g_running */

        struct sockaddr_in cli;
        socklen_t          clilen = sizeof cli;
        int cfd = accept(listen_fd, (struct sockaddr *)&cli, &clilen);
        if (cfd < 0) {
            /* Non-fatal: EAGAIN/EWOULDBLOCK (spurious readiness on the
             * non-blocking listener), ECONNABORTED (peer left before accept),
             * or EINTR (a signal). Anything else is logged. */
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == ECONNABORTED)
                continue;
            log_msg(LOG_WARN, "accept: %s", strerror(errno));
            continue;
        }

        /* The worker uses blocking I/O (read_full/write_full). Some platforms
         * (e.g. Cygwin) let an accepted socket inherit the listener's
         * non-blocking flag, so clear it explicitly here. */
        int fl = fcntl(cfd, F_GETFL, 0);
        if (fl != -1)
            fcntl(cfd, F_SETFL, fl & ~O_NONBLOCK);

        /* Apply socket options immediately so they also cover the busy-reject
         * path below: a refused client must not be able to stall the accept
         * loop on the error write. */
        net_set_nodelay(cfd);
        net_set_timeout(cfd, FT_IO_TIMEOUT_SEC);

        /* Enforce the concurrency cap. */
        pthread_mutex_lock(&g_lock);
        if (g_active >= g_max_conns) {
            pthread_mutex_unlock(&g_lock);
            proto_send_error(cfd, ERR_SERVER_BUSY, "server busy, try again later");
            close(cfd);
            log_msg(LOG_WARN, "connection refused: at capacity (%d)", g_max_conns);
            continue;
        }
        g_active++;
        pthread_mutex_unlock(&g_lock);

        conn_ctx *c = calloc(1, sizeof *c);
        if (!c) {
            close(cfd);
            pthread_mutex_lock(&g_lock);
            g_active--;
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        c->fd   = cfd;
        c->base = base;
        c->addr = cli;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &cli.sin_addr, ip, sizeof ip);
        snprintf(c->peer, sizeof c->peer, "%s:%d", ip, ntohs(cli.sin_port));

        pthread_t tid;
        if (pthread_create(&tid, &attr, client_thread, c) != 0) {
            log_msg(LOG_ERROR, "pthread_create: %s", strerror(errno));
            close(cfd);
            free(c);
            pthread_mutex_lock(&g_lock);
            g_active--;
            pthread_mutex_unlock(&g_lock);
        }
    }

    /* Graceful shutdown: stop accepting and let in-flight transfers finish
     * (bounded wait so a stuck client cannot block exit forever). */
    log_msg(LOG_INFO, "shutting down; draining active connections...");
    close(listen_fd);
    pthread_attr_destroy(&attr);

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&g_lock);
    while (g_active > 0) {
        if (pthread_cond_timedwait(&g_cond, &g_lock, &deadline) == ETIMEDOUT)
            break;
    }
    int remaining = g_active;
    pthread_mutex_unlock(&g_lock);

    /* Only release `base` if every worker has finished. If the drain timed out
     * with threads still running, those detached threads may still dereference
     * `base` (e.g. in resolve_path); freeing it here would be a use-after-free.
     * The process is exiting, so leaving it to the OS is correct and safe. */
    if (remaining == 0) {
        free(base);
    } else {
        log_msg(LOG_WARN, "exiting with %d connection(s) still active", remaining);
    }
    return 0;
}
