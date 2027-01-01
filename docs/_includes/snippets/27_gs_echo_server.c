/* SNIPPET: compile-only */
/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/27_gs_echo_server.c --
 * the "A small TCP server" program of docs/getting-started.md: one process
 * per connection.  Compile-only, because it listens on 127.0.0.1:7777
 * until it is killed; 13_tcp_echo.c is the echo server the gate runs.
 *
 * docs/getting-started.md has no Jekyll front matter, so the site copies
 * it as a plain file and it cannot include this one.  It shows the region
 * below verbatim instead, and test/docs/test_doc_snippets.sh fails when
 * the two differ.
 */

/* !region full */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <xtc.h>

struct conn_args {
    int fd;
};

/* Write all n bytes.  The socket is non-blocking, so a client that reads
 * slowly leaves a short write: park until there is room again, 30 s at
 * most.  Returns 0, or -1 when the client is gone. */
static int
write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        uint32_t revents;
        ssize_t w = write(fd, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
        } else if (errno != EAGAIN ||
                   xtc_proc_wait_fd(fd, XTC_IO_WRITABLE,
                                    30LL * 1000 * 1000 * 1000, &revents)
                       != XTC_OK) {
            return -1;
        }
    }
    return 0;
}

static void
conn_proc(void *arg)
{
    struct conn_args *a = arg;
    char buf[1024];
    for (;;) {
        uint32_t revents;
        ssize_t n;
        /* Wait for the socket to become readable, with a 30s idle
         * timeout to keep mostly-idle connections from holding
         * the proc forever. */
        if (xtc_proc_wait_fd(a->fd, XTC_IO_READABLE | XTC_IO_HUP,
                             30LL * 1000 * 1000 * 1000, &revents) != XTC_OK)
            break;
        if (revents & (XTC_IO_HUP | XTC_IO_ERR)) break;

        n = read(a->fd, buf, sizeof buf);
        if (n <= 0) break;
        if (write_all(a->fd, buf, (size_t)n) != 0) break;
    }
    xtc_net_close(a->fd);   /* refunds what xtc_net_accept charged */
    free(a);
}

static xtc_loop_t *loop;
static int listen_fd;

static void
listener(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t revents;
        int conn_fd, rc;
        struct conn_args *a;
        xtc_pid_t pid;

        if (xtc_proc_wait_fd(listen_fd, XTC_IO_READABLE, -1, &revents)
            != XTC_OK)
            break;
        /* Non-blocking accept: XTC_E_AGAIN when another wakeup took
         * the connection first.  Out of descriptors or memory, the
         * connection stays queued and the socket stays readable, so
         * wait a moment for some to come back instead of spinning.
         * Any other error means the listening socket is no good. */
        rc = xtc_net_accept(listen_fd, &conn_fd);
        if (rc == XTC_E_AGAIN) continue;
        if (rc == XTC_E_RESOURCE || rc == XTC_E_NOMEM) {
            (void)xtc_proc_sleep(10LL * 1000 * 1000);
            continue;
        }
        if (rc != XTC_OK) {
            fprintf(stderr, "accept: %s\n", xtc_strerror(rc));
            break;
        }

        if ((a = malloc(sizeof *a)) == NULL) {
            xtc_net_close(conn_fd);
            continue;
        }
        a->fd = conn_fd;
        if (xtc_proc_spawn(loop, conn_proc, a, NULL, &pid) != XTC_OK) {
            xtc_net_close(conn_fd);
            free(a);
        }
    }
}

int
main(void)
{
    xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
    xtc_pid_t pid;
    int rc;

    /* A write to a client that has gone raises SIGPIPE, which kills the
     * process by default.  Ignored, write returns -1 instead. */
    signal(SIGPIPE, SIG_IGN);

    rc = xtc_net_listen(XTC_NET_INET, "127.0.0.1", 7777, &opts, &listen_fd);
    if (rc != XTC_OK) {
        fprintf(stderr, "listen: %s\n", xtc_strerror(rc));
        return 1;
    }
    if ((rc = xtc_loop_create(&loop)) != XTC_OK ||
        (rc = xtc_proc_spawn(loop, listener, NULL, NULL, &pid)) != XTC_OK) {
        fprintf(stderr, "start: %s\n", xtc_strerror(rc));
        return 1;
    }
    printf("echo server listening on 127.0.0.1:7777\n");
    xtc_loop_run(loop);
    /* The listener returns only on an error, so this is a failure. */
    xtc_loop_destroy(loop);
    xtc_net_close(listen_fd);
    return 1;
}
/* !endregion full */
