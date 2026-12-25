/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/inc/xtc_net.h
 *	Networking helpers built on top of xtc_io: TCP and UDP sockets,
 *	TCP knobs, Unix domain sockets, credential passing, DNS, and
 *	length-prefixed frames.
 *
 *	The socket family is identified by xtc_net_family_t; xtc owns
 *	the fd and exposes it for direct use with xtc_io_reg_fd /
 *	xtc_io_poll.  None of these calls block -- caller-driven I/O
 *	is the contract.
 */

#ifndef XTC_NET_H
#define XTC_NET_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"

#if !defined(_WIN32)
#include <sys/uio.h> /* struct iovec */
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum xtc_net_family {
	XTC_NET_INET     = 0,
	XTC_NET_INET6    = 1,
	XTC_NET_UNIX     = 2
} xtc_net_family_t;

/* TCP-level knobs.  Defaults pick reasonable server-side values:
 * TCP_NODELAY=1, SO_REUSEADDR=1, KEEPALIVE off (caller opts in).
 *
 * reuseaddr: a listener may bind a port held only by connections in
 * TIME_WAIT, and no second socket binds the address and port it listens
 * on.  On Windows it sets SO_EXCLUSIVEADDRUSE, since Windows SO_REUSEADDR
 * lets a second socket bind a port in use.  One case differs from POSIX
 * there: after a listener that accepted a connection closes, Microsoft
 * documents that another exclusive bind of the port fails until that
 * connection is inactive (idle TIME_WAIT connections, the case measured,
 * do not block it).  XTC_TCP_APPLIED_REUSEADDR reports the option on
 * Windows, on a dialled or accepted socket as well as a listener.
 *
 * The keepalive fields are mapped per platform (macOS spells the idle
 * knob TCP_KEEPALIVE, Windows takes SIO_KEEPALIVE_VALS); only
 * user_timeout_ms is Linux-only.  xtc_net_apply_tcp_opts reports
 * which ones the platform took. */
typedef struct xtc_tcp_opts {
	size_t size;           /* sizeof(xtc_tcp_opts_t): XTC_TCP_OPTS_INIT */
	int  nodelay;          /* TCP_NODELAY: 1 = disable Nagle */
	int  reuseaddr;        /* SO_REUSEADDR (Windows: SO_EXCLUSIVEADDRUSE) */
	int  reuseport;        /* SO_REUSEPORT (Linux/BSD; falls back to no-op) */
	int  keepalive;        /* SO_KEEPALIVE */
	int  keepidle_s;       /* idle before the first probe, seconds; 0 = OS default */
	int  keepintvl_s;      /* between probes, seconds; 0 = OS default */
	int  keepcnt;          /* probes before the connection dies (not Windows) */
	int  user_timeout_ms;  /* TCP_USER_TIMEOUT in ms (Linux only); 0 = OS default */
} xtc_tcp_opts_t;

#define XTC_TCP_OPTS_INIT { \
	.size = sizeof(xtc_tcp_opts_t), \
	.nodelay = 1, .reuseaddr = 1, .reuseport = 0, .keepalive = 0, \
	.keepidle_s = 0, .keepintvl_s = 0, .keepcnt = 0, .user_timeout_ms = 0 \
}

/*
 * Which knobs xtc_net_apply_tcp_opts actually set, one bit each.  A
 * knob the caller left at its default is never reported; nor is one the
 * platform does not have, or whose setsockopt failed.  So a caller can
 * tell "the OS took my 30 s keepalive" from "this platform ignored it",
 * which through 2.3 looked identical (report 25.8).
 */
#define XTC_TCP_APPLIED_NODELAY       0x0001u
#define XTC_TCP_APPLIED_REUSEADDR     0x0002u
#define XTC_TCP_APPLIED_REUSEPORT     0x0004u
#define XTC_TCP_APPLIED_KEEPALIVE     0x0008u
#define XTC_TCP_APPLIED_KEEPIDLE      0x0010u
#define XTC_TCP_APPLIED_KEEPINTVL     0x0020u
#define XTC_TCP_APPLIED_KEEPCNT       0x0040u
#define XTC_TCP_APPLIED_USER_TIMEOUT  0x0080u

/*
 * PUBLIC: int xtc_net_listen __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int *));
 * PUBLIC: int xtc_net_listen_backlog __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int, int *));
 * PUBLIC: int xtc_net_dial __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int *));
 * PUBLIC: int xtc_net_dial_deadline __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int64_t, int *));
 * PUBLIC: int xtc_net_accept __P((int, int *));
 * PUBLIC: int xtc_net_apply_tcp_opts __P((int, const xtc_tcp_opts_t *, uint32_t *));
 * PUBLIC: int xtc_net_setnonblock __P((int));
 * PUBLIC: void xtc_net_close __P((int));
 *
 * PUBLIC: int xtc_net_unix_listen __P((const char *, int *));
 * PUBLIC: int xtc_net_unix_dial __P((const char *, int *));
 * PUBLIC: int xtc_net_unix_send_creds __P((int, const void *, size_t));
 * PUBLIC: int xtc_net_unix_recv_creds __P((int, void *, size_t, uint32_t *, uint32_t *, size_t *));
 *
 * PUBLIC: int xtc_net_udp_socket __P((xtc_net_family_t, const char *, int, int *));
 * PUBLIC: int xtc_net_udp_sendto __P((int, const void *, size_t, const char *, int));
 * PUBLIC: int xtc_net_udp_recvfrom __P((int, void *, size_t, char *, size_t, int *, size_t *));
 *
 * PUBLIC: int xtc_dns_resolve __P((const char *, int, xtc_net_family_t, char *, size_t));
 * PUBLIC: int xtc_dns_resolve_deadline __P((const char *, int, xtc_net_family_t, int64_t, char *, size_t));
 */

/* TCP listen socket.  `host` may be NULL/"" for any-address; `port` 0
 * means kernel-assigned (read it back with getsockname(2)).  Stores
 * the listening fd in *out_fd; caller registers it with xtc_io_reg_fd
 * for accept readiness.  The accept-queue depth is the default:
 * SOMAXCONN, or 4096 if that is smaller, clamped by the kernel to its
 * own limit (net.core.somaxconn on Linux).  It was a fixed 128 through
 * 1.55.0.
 *
 * Every socket this file creates or accepts is closed in a child
 * process: FD_CLOEXEC on POSIX, WSA_FLAG_NO_HANDLE_INHERIT (and a
 * cleared HANDLE_FLAG_INHERIT after accept) on Windows, where they were
 * inheritable through 2.3.
 *
 * @context FIBER
 */
XTC_API int xtc_net_listen(xtc_net_family_t fam, const char *host, int port,
                           const xtc_tcp_opts_t *opts, int *out_fd);

/* xtc_net_listen with an explicit accept-queue depth.  backlog 0 means
 * the default above; negative is XTC_E_INVAL.  The kernel clamps it.
 *
 * @context FIBER
 */
XTC_API int xtc_net_listen_backlog(xtc_net_family_t fam, const char *host,
                                   int port, const xtc_tcp_opts_t *opts,
                                   int backlog, int *out_fd);

/* TCP connect to host:port.  Returns the fd in out_fd.  The connect
 * is non-blocking; caller polls for writability to detect completion. */
/* Accept one pending connection on listen_fd as a non-blocking, CLOEXEC
 * fd.  XTC_E_AGAIN when none is pending.  Charged against XTC_RES_FDS when
 * xtc_res_attach_net is in effect (XTC_E_RESOURCE at the cap; the
 * connection stays in the backlog); xtc_net_close refunds it.
 *
 * @context ANY
 * @context FIBER xtc_net_dial
 */
XTC_API int xtc_net_accept(int listen_fd, int *out_fd);
XTC_API int xtc_net_dial(xtc_net_family_t fam, const char *host, int port,
                         const xtc_tcp_opts_t *opts, int *out_fd);

/* xtc_net_dial, then wait for the connect to finish or for the absolute
 * deadline deadline_ns (an xtc_clock_mono time; negative: none) to pass.  On
 * a fiber it parks; off one the OS thread blocks in poll(2) (WSAPoll on
 * Windows).  XTC_OK with a connected fd in *out_fd; XTC_E_TIMEDOUT when
 * the deadline passed first; the connect's own failure as XTC_E_SYS(errno),
 * so the kernel's connect timeout is XTC_E_SYS(ETIMEDOUT) and stays
 * distinguishable from the caller's deadline.  On every failure the fd
 * is closed and *out_fd is -1.  (2.4)
 *
 * Since 2.5 the deadline also covers the HOST LOOKUP this call makes
 * first: a name that is not a numeric address is resolved on the
 * blocking pool, so the loop thread keeps running, and a lookup still
 * unfinished at the deadline returns XTC_E_TIMEDOUT (the pool thread runs
 * its getaddrinfo to the end and discards the result).  Through 2.4 the
 * deadline started after the lookup, which blocked the loop for as long
 * as the resolver took -- 3.4 to 3.7 s per call for a consumer whose
 * collector name the resolver took 3.9 s to reject (report 29.1).  A
 * numeric host skips the pool entirely.
 *
 * @context FIBER
 */
XTC_API int xtc_net_dial_deadline(xtc_net_family_t fam, const char *host,
                                  int port, const xtc_tcp_opts_t *opts,
                                  int64_t deadline_ns, int *out_fd);

/* Apply TCP knobs to an already-open socket.  out_applied, if not
 * NULL, gets the XTC_TCP_APPLIED_* bits of the knobs it set, so a caller
 * can tell an applied option from a silent per-platform no-op.  Call it
 * on a socket xtc_net_dial or xtc_net_accept already configured to learn
 * the same mask: applying the knobs twice is harmless, every one is
 * idempotent.  A NULL opts sets nothing (and a mask of 0).
 *
 * @context ANY
 */
XTC_API int xtc_net_apply_tcp_opts(int fd, const xtc_tcp_opts_t *opts,
                                   uint32_t *out_applied);

/* Set O_NONBLOCK + FD_CLOEXEC.
 *
 * @context ANY
 */
XTC_API int xtc_net_setnonblock(int fd);

/* Close (always succeeds).
 *
 * @context ANY
 */
XTC_API void xtc_net_close(int fd);

/* Unix domain sockets -- SOCK_STREAM.  The listener's backlog is the
 * same default as xtc_net_listen (it was 64 through 1.55.0); to change
 * it, call listen(2) again on the returned fd with the depth you want.
 *
 * @context ANY
 */
XTC_API int xtc_net_unix_listen(const char *path, int *out_fd);
XTC_API int xtc_net_unix_dial  (const char *path, int *out_fd);

/* Credential passing over a connected UNIX stream socket.  send_creds is
 * a plain send.  recv_creds receives up to buflen bytes into buf and asks
 * the kernel who holds the other end (SO_PEERCRED on Linux,
 * LOCAL_PEERCRED on FreeBSD and macOS): the process that connected, as
 * of the connect.  XTC_OK means *out_uid and *out_gid name it.  When the
 * sender cannot be named the call fails closed: XTC_E_NOSYS where the
 * platform has no mechanism (Windows, illumos, OpenBSD, NetBSD),
 * XTC_E_SYS(errno) when the kernel refuses, XTC_E_SYS(ENOTCONN) for a
 * descriptor with no UNIX peer.  The bytes were still received: *out_n
 * and buf are valid, the sender is unknown, and *out_uid and *out_gid
 * are UINT32_MAX (never 0, which is root).  XTC_E_AGAIN means nothing
 * was received.  Through 2.7 those failures returned XTC_OK with uid
 * and gid 0.
 *
 * @context ANY
 */
XTC_API int xtc_net_unix_send_creds(int fd, const void *buf, size_t buflen);
XTC_API int xtc_net_unix_recv_creds(int fd, void *buf, size_t buflen,
                                    uint32_t *out_uid, uint32_t *out_gid,
                                    size_t *out_n);

/* ---- UDP ----------------------------------------------------- */

/* Open a UDP datagram socket bound to (host, port).  host=NULL
 * means INADDR_ANY / in6addr_any.  port=0 means kernel-assigned.
 * Stores the fd, non-blocking and close-on-exec, in *out_fd.
 *
 * @context ANY
 */
XTC_API int xtc_net_udp_socket(xtc_net_family_t fam, const char *host,
                               int port, int *out_fd);

/* Send a single datagram to host:port.  Returns XTC_OK on full
 * send, XTC_E_AGAIN if the kernel buffer is full (caller should
 * poll for writability).
 *
 * @context FIBER
 */
XTC_API int xtc_net_udp_sendto(int fd, const void *buf, size_t len,
                               const char *host, int port);

/* Receive a single datagram.  out_host/out_host_size receive the
 * peer's address as a printable string.  out_port and out_n are
 * filled in.  Returns XTC_OK or XTC_E_AGAIN.
 *
 * @context ANY
 */
XTC_API int xtc_net_udp_recvfrom(int fd, void *buf, size_t buflen,
                                 char *out_host, size_t out_host_size,
                                 int *out_port, size_t *out_n);

/* ---- UDP batches (2.9) ----------------------------------------
 *
 * xtc_net_udp_sendto and _recvfrom move one datagram per system call and
 * resolve or print the peer's address on every call.  A UDP service that
 * moves many datagrams wants both off the hot path: the batch calls move
 * up to XTC_NET_DGRAM_MAX datagrams per call (sendmmsg(2) and recvmmsg(2)
 * on Linux and FreeBSD, one sendto/recvfrom per datagram elsewhere and
 * under the simulator), and carry the peer as an xtc_net_addr_t, a binary
 * socket address that is filled once (xtc_net_addr_set) and copied from
 * a received datagram to a reply as it is.
 */

/* A peer address, opaque to the caller.  len 0 means none.  Fill it with
 * xtc_net_addr_set, read it with xtc_net_addr_get, or copy it whole.
 *
 * NB: sa is 128 bytes on every platform, and that is the contract: it
 * holds any AF_INET, AF_INET6, or AF_UNIX socket address, the families
 * the datagram batches are for.  It is not a struct sockaddr_storage,
 * which is 256 bytes on illumos and OpenBSD; a received sender gets 128
 * bytes of room, and an address the kernel reports longer than that is
 * refused (XTC_E_INVAL) by xtc_net_addr_get and by a send, never read
 * past sa. */
typedef struct xtc_net_addr {
	uint32_t len;          /* bytes of `sa` in use; 0 = no address */
	uint32_t pad_;         /* zero */
	uint64_t sa[16];       /* the socket address, 128 bytes, aligned */
} xtc_net_addr_t;

/*
 * One datagram of a batch.  Size-first: start from XTC_NET_DGRAM_INIT.
 * The calls take an array of these and step through it by d[0].size, so
 * an array built against this header keeps working when a later minor
 * appends a field, and every element of one array has the same size.
 *
 * Send: buf and len are the payload, addr the destination (an addr with
 * len 0 sends to the socket's connected peer).  Receive: buf and len are
 * the caller's buffer, addr receives the sender, and the library writes
 * n (the datagram's bytes) and flags.  A datagram longer than len is cut
 * to len and its flags carry XTC_NET_DGRAM_TRUNC.
 */
typedef struct xtc_net_dgram {
	size_t          size;  /* sizeof(xtc_net_dgram_t): XTC_NET_DGRAM_INIT */
	void           *buf;
	size_t          len;   /* bytes to send, or the buffer's capacity */
	size_t          n;     /* OUT (receive): the datagram's bytes */
	uint32_t        flags; /* OUT (receive): XTC_NET_DGRAM_* */
	uint32_t        pad_;  /* zero */
	xtc_net_addr_t  addr;  /* IN (send) or OUT (receive): the peer */
} xtc_net_dgram_t;

#define XTC_NET_DGRAM_INIT { .size = sizeof(xtc_net_dgram_t) }
#define XTC_NET_DGRAM_TRUNC  0x1u   /* the datagram was longer than len */
/* The most datagrams one batch call takes (Linux's UIO_MAXIOV). */
#define XTC_NET_DGRAM_MAX    1024

/*
 * PUBLIC: int xtc_net_addr_set __P((xtc_net_addr_t *, const char *, int));
 * PUBLIC: int xtc_net_addr_get __P((const xtc_net_addr_t *, char *, size_t, int *));
 *
 * xtc_net_addr_set fills addr from a NUMERIC host (an IPv4 or IPv6
 * literal) and a port; a name is XTC_E_INVAL (resolve it once with
 * xtc_dns_resolve).  xtc_net_addr_get prints the address into out_host
 * (at least 46 bytes holds any) and the port into *out_port; either may
 * be NULL.  XTC_E_INVAL for a NULL addr, a port outside 0..65535, or an
 * addr that holds no IPv4 or IPv6 address.  (2.9)
 *
 * @context ANY
 */
XTC_API int xtc_net_addr_set(xtc_net_addr_t *addr, const char *host,
                             int port);
XTC_API int xtc_net_addr_get(const xtc_net_addr_t *addr, char *out_host,
                             size_t out_host_size, int *out_port);

/*
 * PUBLIC: int xtc_net_udp_sendn __P((int, xtc_net_dgram_t *, int, size_t *));
 * PUBLIC: int xtc_net_udp_recvn __P((int, xtc_net_dgram_t *, int, int64_t, size_t *));
 *
 * xtc_net_udp_sendn sends d[0..n) in order and returns when all n are
 * sent, parking the calling fiber while the socket's buffer is full (off
 * a fiber the thread waits in poll(2)).  XTC_OK with *out_n = n.  On a
 * send error it stops: XTC_E_SYS(errno) with *out_n the datagrams sent
 * before it (the failed one is d[*out_n]).
 *
 * xtc_net_udp_recvn receives up to n datagrams into d[0..n) and returns
 * as soon as at least one is in: what the socket holds then, up to n, in
 * one call.  timeout_ns: XTC_FOREVER waits until a datagram arrives,
 * XTC_NOWAIT tries once, a positive value bounds the wait.  XTC_OK with
 * the count in *out_n (>= 1), each datagram's n, flags and addr written;
 * XTC_E_TIMEDOUT when the wait ran out with none, XTC_E_AGAIN for
 * XTC_NOWAIT with none, XTC_E_SYS(errno) for a receive error.
 *
 * Both: fd is a UDP socket (xtc_net_udp_socket); n is 1 to
 * XTC_NET_DGRAM_MAX; d[0].size covers every field above and is the
 * array's stride; XTC_E_INVAL for any of these, a NULL d or out_n, or a
 * NULL buf with a non-zero len, before anything moves.  *out_n is
 * written on XTC_OK and on a send error.  (2.9)
 *
 * @context FIBER
 */
XTC_API int xtc_net_udp_sendn(int fd, xtc_net_dgram_t *d, int n,
                              size_t *out_n);
XTC_API int xtc_net_udp_recvn(int fd, xtc_net_dgram_t *d, int n,
                              int64_t timeout_ns, size_t *out_n);

/* ---- DNS resolution ------------------------------------------
 *
 * xtc_dns_resolve resolves a hostname to a printable address string.
 * Where the lookup runs depends on the caller, and since 2.5 these are
 * the rules for every call in this header that resolves a name
 * (xtc_net_dial, xtc_net_dial_deadline, xtc_net_listen,
 * xtc_net_udp_sendto and this pair):
 *
 *   A NUMERIC host (an address literal, or NULL / "" for the wildcard)
 *   needs no resolver, so it is parsed inline and costs nothing extra.
 *
 *   A NAME on a fiber is resolved on the blocking pool and the fiber
 *   parks, so the loop thread keeps serving its other work.  Through 2.4
 *   every one of these calls ran getaddrinfo(3) on the calling thread,
 *   which on a loop stalled every fiber sharing it for the resolver's
 *   whole latency (report 29.1).
 *
 *   A NAME off a fiber (a plain OS thread) is resolved synchronously on
 *   that thread, which stalls nothing else.
 *
 *   A DEADLINE bounds the lookup, on a fiber and on a plain thread
 *   alike: xtc_dns_resolve_deadline and xtc_net_dial_deadline return
 *   XTC_E_TIMEDOUT when their deadline passes first.  Without a deadline
 *   the lookup is NOT bounded, on either -- a getaddrinfo in flight
 *   cannot be cancelled, so a caller that needs a bound must give one.
 *   What the deadline bounds is the CALLER's wait: the pool thread
 *   finishes its getaddrinfo and its result is discarded.
 *
 * So a resolver that hangs costs a parked fiber (and one pool thread)
 * rather than the loop, and with a deadline it costs the caller only
 * until the deadline.  A fully asynchronous resolver (c-ares-style, with
 * its own sockets on the loop) would also bound the pool thread; it is
 * not implemented.
 *
 * @context FIBER
 */
XTC_API int xtc_dns_resolve(const char *hostname, int port,
                            xtc_net_family_t fam,
                            char *out_addr, size_t out_addr_size);

/* xtc_dns_resolve with the lookup bounded by the absolute deadline
 * deadline_ns (an xtc_clock_mono time; negative: none, identical to
 * xtc_dns_resolve).  XTC_E_TIMEDOUT when the deadline passed before the
 * lookup finished, XTC_E_INVAL for a bad argument or a name that does
 * not resolve.  (2.5)
 *
 * @context FIBER
 */
XTC_API int xtc_dns_resolve_deadline(const char *hostname, int port,
                                     xtc_net_family_t fam,
                                     int64_t deadline_ns,
                                     char *out_addr,
                                     size_t out_addr_size);

/* ---- length-framed transport --------------------------------
 *
 * A 4-byte big-endian length prefix + payload.  On a non-blocking fd
 * these yield the calling fiber, a proc or a coroutine, (via the loop)
 * on partial I/O instead of blocking, so many connections share one
 * loop; off a fiber they fall back to poll(2).  Through 2.7 a coroutine
 * fell back to poll(2) too, and blocked its loop thread.  Set the fd non-blocking (xtc_net_setnonblock)
 * for the loop-friendly behaviour.
 *
 * xtc_net_recv_frame allocates the frame with the xtc allocator (free
 * it with xtc_free) and rejects a claimed length above max_len
 * (max_len 0 = no cap) with XTC_E_RANGE -- so a peer cannot force an
 * unbounded allocation.  Returns XTC_E_TIMEDOUT when the wait runs out,
 * XTC_E_AGAIN when XTC_NOWAIT found no frame, XTC_E_INVAL
 * if the peer closed mid-frame.  A zero-length frame returns XTC_OK
 * with *out == NULL.
 *
 * Neither copies the payload in user space: send_frame hands the
 * caller's buffer to the kernel together with the 4-byte prefix in one
 * sendmsg(2) (one TCP segment for a small frame), and recv_frame reads
 * straight into the frame it returns.
 *
 * @context FIBER
 */
XTC_API int xtc_net_send_frame(int fd, const void *buf, size_t len);
XTC_API int xtc_net_recv_frame(int fd, void **out, size_t *out_len,
    size_t max_len, int64_t timeout_ns);

/*
 * PUBLIC: int xtc_net_send_zc __P((int, const void *, size_t, size_t *));
 *
 * Send len bytes of buf on the connected stream socket fd without the
 * kernel copying them: the network card reads buf itself.  The call
 * returns when all len bytes are sent AND the kernel no longer references
 * buf, so the caller may reuse or free buf as soon as it returns, exactly
 * as after a copying send.  NB: until then the bytes on the wire are
 * whatever buf holds when the card reads it, so nothing (another fiber,
 * another thread) may write buf while the call runs.
 *
 * The kernel releases the pages once the peer has acknowledged the data,
 * so the call takes at least a round trip, and a peer that stops reading
 * holds it until its window opens again or the connection ends.  A kill
 * or a send error stops the sending but not that wait, so a killed fiber
 * unwinds only once the buffer is free.  shutdown(2) of the socket does
 * not end it (the queued data stays pinned); user_timeout_ms
 * (xtc_tcp_opts_t) does, with XTC_E_SYS(ETIMEDOUT), and so does an
 * abortive disconnect from another fiber (connect(2) to an AF_UNSPEC
 * address), with XTC_E_SYS(ECONNRESET).  On io_uring (Linux 6.0 and later) it is one
 * IORING_OP_SEND_ZC per call and the fiber parks for its completion and
 * its notification; on the other Linux backends it is send(2) with
 * MSG_ZEROCOPY and SO_ZEROCOPY, and the fiber parks for the notifications
 * on the socket's error queue.  Elsewhere (macOS, the BSDs, illumos, AIX,
 * Windows), on a socket that does not do zero copy (a UNIX socket), with
 * the select backend, and under the simulator it is an ordinary copying
 * send: the same bytes and outcome.  The kernel itself copies a send on
 * loopback.  Off a fiber the OS thread waits in poll(2).
 *
 * Zero copy costs a page pin and a notification per send, which a copy
 * of a small buffer is cheaper than; see xtc_net(3) for where it starts
 * to pay.
 *
 * XTC_OK with *out_n = len; XTC_E_INVAL for a NULL out_n, a negative fd,
 * or a NULL buf with a non-zero len; XTC_E_SYS(errno) when the send
 * fails (EPIPE for a peer that has gone, never SIGPIPE), after the kernel
 * has released what was already sent, *out_n then unwritten.  One call
 * at a time per socket: two zero-copy sends on one socket at once mix
 * their notifications.  (2.9)
 *
 * @context FIBER
 */
XTC_API int xtc_net_send_zc(int fd, const void *buf, size_t len,
                            size_t *out_n);

/*
 * PUBLIC: int xtc_net_sendfile __P((int, int, int64_t, size_t, size_t *));
 *
 * Send up to len bytes of the file file_fd, starting at file offset off,
 * to the stream socket sock, from the page cache without a copy through
 * user space: sendfile(2) on Linux and FreeBSD.  Elsewhere (macOS, the
 * other BSDs, illumos, AIX, Windows) and under the simulator the call
 * reads the file into a buffer of its own and sends that, so the bytes
 * and the outcome are the same and only the CPU cost differs.  TLS is
 * not involved: for a kernel-TLS connection use xtc_tls_sendfile.
 *
 * The call returns when all len bytes are sent, when the file ends
 * (fewer bytes, as with pread(2)), or on an error.  A full socket parks
 * the calling fiber until the socket is writable (off a fiber the OS
 * thread waits in poll(2)), so a non-blocking socket is the loop-friendly
 * choice, as for xtc_net_send_frame.  It does not move the file's own
 * offset.  XTC_OK with the bytes sent in *out_n (0 at or past the end of
 * the file); XTC_E_INVAL for a NULL out_n, a negative sock, file_fd or
 * off; XTC_E_SYS(errno) when the read or the send fails (EPIPE for a
 * peer that has gone, never SIGPIPE), *out_n then unwritten.  (2.9)
 *
 * NB: sendfile(2) reads the file's pages on the calling thread, so a
 * range that is not in the page cache stalls the loop for the disk read.
 * It suits files that are cached (a log segment just written, a hot
 * static file); ask for the read ahead first (xtc_fs_fadvise WILLNEED)
 * or read cold data with xtc_aio_pread and send it.
 *
 * @context FIBER
 */
XTC_API int xtc_net_sendfile(int sock, int file_fd, int64_t off, size_t len,
                             size_t *out_n);

#if !defined(_WIN32)
/*
 * PUBLIC: int xtc_net_send_framev __P((int, const struct iovec *, int));
 *
 * Scatter-gather send_frame: one frame whose payload is the
 * concatenation of iov[0..iovcnt), sent straight from those buffers
 * (no assembly copy into a contiguous message).  Use it for a header
 * plus a body that live apart -- a reply header on the stack and a
 * value in a cache, a record batch in several slabs.  The receiver sees
 * an ordinary frame (xtc_net_recv_frame).  Zero-length pieces are
 * skipped; iovcnt 0 sends an empty frame.  The caller's iovec array is
 * not modified.  iovcnt is at most 63 (XTC_E_INVAL above that); the
 * total at most 0xFFFFFFFF bytes.  Same waiting and return codes as
 * xtc_net_send_frame.  POSIX only.
 *
 * @context FIBER
 */
XTC_API int xtc_net_send_framev(int fd, const struct iovec *iov, int iovcnt);
#endif

#ifdef __cplusplus
}
#endif

#endif /* XTC_NET_H */
