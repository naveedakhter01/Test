/**
 * @file net.h
 * @brief Thin wrappers over the BSD sockets API: connection setup and the
 *        reliable, boundary-safe read/write helpers the protocol relies on.
 *
 * TCP is a byte stream with no message boundaries: a single send() may be
 * split across several recv()s, or several sends may be coalesced into one
 * recv(). read_full()/write_full() loop until exactly the requested number of
 * bytes have been transferred, which is what lets the framed protocol parse
 * correctly regardless of how the kernel happens to chunk the data.
 */
#ifndef NET_H
#define NET_H

#include <stddef.h>

/**
 * @brief Create a listening TCP socket bound to @p port on all interfaces.
 * @param port     Service/port string (e.g. "5050"); "0" requests an
 *                 ephemeral port chosen by the OS.
 * @param backlog  listen() backlog.
 * @param out_port If non-NULL, receives the actual bound port number (useful
 *                 when @p port was "0").
 * @return A listening socket fd on success, or -1 on error (logged).
 */
int net_listen(const char *port, int backlog, int *out_port);

/**
 * @brief Open a TCP connection to @p host : @p port.
 * @return A connected socket fd on success, or -1 on error (logged).
 */
int net_connect(const char *host, const char *port);

/**
 * @brief Disable Nagle's algorithm on @p fd.
 *
 * The protocol interleaves small control frames with bulk data; disabling
 * Nagle avoids the extra round-trip-time delays that Nagle/delayed-ACK
 * interactions can introduce on a high-latency link. Best effort; failures
 * are non-fatal.
 */
void net_set_nodelay(int fd);

/**
 * @brief Apply a per-operation send/receive timeout to @p fd.
 *
 * Bounds how long any single recv()/send() on @p fd may block, so a peer that
 * stalls cannot hold the connection (and, on the server, a worker thread) open
 * forever. Best effort; failures are non-fatal.
 *
 * @param seconds Timeout in seconds; <= 0 leaves the socket without a timeout.
 */
void net_set_timeout(int fd, int seconds);

/**
 * @brief Read exactly @p n bytes from @p fd into @p buf.
 * @return  1 if all @p n bytes were read;
 *          0 if the peer closed the connection cleanly before any byte of this
 *            call was read (i.e. an expected end-of-stream);
 *         -1 on error, or on EOF in the middle of the @p n bytes (truncated).
 *
 * EINTR is retried transparently.
 */
int read_full(int fd, void *buf, size_t n);

/**
 * @brief Write exactly @p n bytes from @p buf to @p fd.
 * @return 0 on success, -1 on error (including the peer closing the socket).
 *
 * Partial writes are looped over and EINTR is retried transparently.
 */
int write_full(int fd, const void *buf, size_t n);

#endif /* NET_H */
