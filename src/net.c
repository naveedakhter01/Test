/**
 * @file net.c
 * @brief Implementation of the socket helpers declared in net.h.
 */
#include "net.h"
#include "common.h"

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

/* Avoid generating SIGPIPE on send() where the platform supports it. We also
 * ignore SIGPIPE process-wide (see server/client main), so this is belt and
 * braces and harmlessly compiles to 0 on platforms without the flag. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

int net_listen(const char *port, int backlog, int *out_port)
{
    struct addrinfo hints, *res = NULL, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;       /* IPv4; simple and sufficient here */
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE;    /* wildcard bind address */

    int rc = getaddrinfo(NULL, port, &hints, &res);
    if (rc != 0) {
        log_msg(LOG_ERROR, "getaddrinfo(port=%s): %s", port, gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;

        /* Allow immediate rebind after restart while old sockets are in
         * TIME_WAIT, which is what one wants for a long-running service. */
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break; /* success */

        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        log_msg(LOG_ERROR, "bind(port=%s): %s", port, strerror(errno));
        return -1;
    }

    if (listen(fd, backlog) < 0) {
        log_msg(LOG_ERROR, "listen: %s", strerror(errno));
        close(fd);
        return -1;
    }

    if (out_port) {
        struct sockaddr_in sin;
        socklen_t          len = sizeof sin;
        if (getsockname(fd, (struct sockaddr *)&sin, &len) == 0)
            *out_port = ntohs(sin.sin_port);
        else
            *out_port = 0;
    }
    return fd;
}

int net_connect(const char *host, const char *port)
{
    struct addrinfo hints, *res = NULL, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_UNSPEC;     /* accept IPv4 or IPv6 */
    hints.ai_socktype = SOCK_STREAM;

    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        log_msg(LOG_ERROR, "getaddrinfo(%s:%s): %s", host, port, gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break; /* success */
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0)
        log_msg(LOG_ERROR, "connect(%s:%s): %s", host, port, strerror(errno));
    return fd;
}

void net_set_nodelay(int fd)
{
    int yes = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes) < 0)
        log_msg(LOG_DEBUG, "TCP_NODELAY not set: %s", strerror(errno));
}

void net_set_timeout(int fd, int seconds)
{
    if (seconds <= 0)
        return;
    struct timeval tv;
    tv.tv_sec  = seconds;
    tv.tv_usec = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) < 0)
        log_msg(LOG_DEBUG, "socket timeout not set: %s", strerror(errno));
}

int read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    size_t   got = 0;

    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r == 0)
            return got == 0 ? 0 : -1; /* clean EOF: ok only at a frame boundary */
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 1;
}

int write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    size_t         sent = 0;

    while (sent < n) {
        ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}
