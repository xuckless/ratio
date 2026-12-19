// Baseline echo server: one thread per worker, each with its own SO_REUSEPORT
// listener and its own level-triggered epoll loop. Nonblocking sockets.
// Like examples/echo, each connection reads at most 16384 bytes and writes them
// all back before it reads again.
//
//   cc -O2 -pthread -o epoll_echo epoll_echo.c && ./epoll_echo PORT THREADS [READS]
//
// READS, if given, caps the reads per readiness event: a connection that still has data
// waits for the next epoll_wait, behind the others ready (level-triggered), so service is
// round-robin. Without it a connection is served until it would block, which is unfair
// under pipelined load (bench/README.md, "spread").
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef BUF
#define BUF 16384
#endif

typedef struct {
    int fd;
    unsigned want; // the events epoll waits for on fd
    int len, off; // bytes read but not yet written back: buf[off..len)
    char buf[BUF];
} Conn;

static int port, reads; // reads: the cap per readiness event, 0 for none

static void die(const char *what) { perror(what); exit(1); }

static int listener(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int one = 1;
    if (fd < 0) die("socket");
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) die("bind");
    if (listen(fd, 4096) < 0) die("listen");
    return fd;
}

// Write what is pending, then read and write until the socket would block.
// Returns the epoll events to wait for next, or 0 to close.
static unsigned serve(Conn *c) {
    for (int done = 0;; done++) {
        while (c->off < c->len) {
            ssize_t n = write(c->fd, c->buf + c->off, c->len - c->off);
            if (n < 0) return errno == EAGAIN ? EPOLLOUT : 0;
            c->off += n;
        }
        if (done == reads && reads) return EPOLLIN;
        ssize_t n = read(c->fd, c->buf, BUF);
        if (n < 0) return errno == EAGAIN ? EPOLLIN : 0;
        if (n == 0) return 0;
        c->len = n;
        c->off = 0;
    }
}

static void *worker(void *unused) {
    (void)unused;
    int lfd = listener(), ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN, .data.ptr = NULL}, evs[256];
    if (epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev) < 0) die("epoll_ctl");
    for (;;) {
        int n = epoll_wait(ep, evs, 256, -1);
        for (int i = 0; i < n; i++) {
            Conn *c = evs[i].data.ptr;
            if (c == NULL) { // the listener
                int fd;
                while ((fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK)) >= 0) {
                    c = calloc(1, sizeof *c);
                    c->fd = fd;
                    c->want = EPOLLIN;
                    ev = (struct epoll_event){.events = EPOLLIN, .data.ptr = c};
                    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
                }
                continue;
            }
            unsigned want = serve(c);
            if (want == 0) {
                close(c->fd); // also removes it from the epoll set
                free(c);
                continue;
            }
            if (want == c->want) continue;
            c->want = want;
            ev = (struct epoll_event){.events = want, .data.ptr = c};
            epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &ev);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) { fprintf(stderr, "usage: epoll_echo PORT THREADS [READS]\n"); return 2; }
    signal(SIGPIPE, SIG_IGN); // a client that closes mid-echo must not kill the server
    port = atoi(argv[1]);
    int threads = atoi(argv[2]);
    reads = argc == 4 ? atoi(argv[3]) : 0;
    pthread_t t;
    for (int i = 1; i < threads; i++) pthread_create(&t, NULL, worker, NULL);
    printf("epoll_echo: listening on 127.0.0.1:%d with %d threads\n", port, threads);
    fflush(stdout);
    worker(NULL);
}
