// Load generator for an echo server on 127.0.0.1.
//
//   echo_load MODE PORT CONNS SIZE THREADS SECONDS
//
// MODE throughput: each connection pipelines SIZE-byte messages, one write each,
//   keeping up to 16 messages unechoed, and reads the echo as it comes.
// MODE latency: each connection sends one SIZE-byte message, waits for all of
//   it to come back, records the round trip, and repeats.
//
// Every echoed byte is checked against what was sent. After 0.5 s of warm-up,
// SECONDS of steady state are measured. Prints one line:
//   mode conns size MB/s msgs/s p50_us p99_us client_cpu_s spread p999_us
// spread is the fairness: the most bytes one connection got echoed in the window over the
// fewest (inf if one got none).
// client_cpu_s is this process's user+system time over the whole run, so a
// reader can check the client isn't the bottleneck.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PERIOD 251 // pattern byte at stream offset o is o % PERIOD
#define RBUF (256 * 1024)
#define WARMUP 0.5

typedef enum { THROUGHPUT, LATENCY } Mode;

typedef struct {
    int fd;
    unsigned want;
    uint64_t sent, received; // stream offsets
    uint64_t echoed;         // bytes echoed inside the measured window
    uint64_t msg_end;        // offset where the message being written ends
    double msg_start;        // when that message began (latency mode)
} Conn;

typedef struct {
    int first, count;      // this thread's connections
    uint64_t bytes, msgs;  // echoed inside the measured window
    double *rtt;           // round trips inside the window, in microseconds
    size_t nrtt, cap;
} Thread;

static Mode mode;
static int port, size;
static uint64_t window; // most unechoed bytes per connection
static double seconds, t0;
static unsigned char *pattern;
static Conn *conns;
static atomic_int ready;
static int nthreads;
static int quickack; // ECHO_QUICKACK=1: ACK every read at once (see README)

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void die(const char *what) { perror(what); exit(1); }

static int in_window(double t) { return t >= t0 + WARMUP && t < t0 + WARMUP + seconds; }

// Write while the window allows. Returns 1 if the socket would block.
static int pump(Conn *c, double t) {
    for (;;) {
        if (c->sent == c->msg_end) {
            if (c->sent - c->received + size > window) return 0;
            c->msg_end = c->sent + size;
            c->msg_start = t;
        }
        size_t len = c->msg_end - c->sent;
        ssize_t n = write(c->fd, pattern + c->sent % PERIOD, len);
        if (n < 0) {
            if (errno == EAGAIN) return 1;
            die("write");
        }
        c->sent += n;
    }
}

// Read until the socket would block, checking every byte.
static void drain(Conn *c, Thread *th, unsigned char *buf, double t) {
    for (;;) {
        ssize_t n = read(c->fd, buf, RBUF);
        if (n < 0) {
            if (errno == EAGAIN) return;
            die("read");
        }
        if (n == 0) { fprintf(stderr, "echo_load: server closed\n"); exit(1); }
        if (memcmp(buf, pattern + c->received % PERIOD, n) != 0) {
            fprintf(stderr, "echo_load: wrong bytes at offset %llu\n", (unsigned long long)c->received);
            exit(1);
        }
        if (quickack) setsockopt(c->fd, IPPROTO_TCP, TCP_QUICKACK, &quickack, sizeof quickack);
        uint64_t before = c->received;
        c->received += n;
        if (!in_window(t)) continue;
        th->bytes += n;
        c->echoed += n;
        // Every SIZE-byte boundary crossed is one message echoed.
        th->msgs += c->received / size - before / size;
        if (mode == LATENCY && c->received == c->msg_end) {
            if (th->nrtt == th->cap) {
                th->cap = th->cap ? th->cap * 2 : 1 << 16;
                th->rtt = realloc(th->rtt, th->cap * sizeof *th->rtt);
            }
            th->rtt[th->nrtt++] = (t - c->msg_start) * 1e6;
        }
    }
}

static void *run(void *arg) {
    Thread *th = arg;
    unsigned char *buf = malloc(RBUF);
    int ep = epoll_create1(0);
    for (int i = th->first; i < th->first + th->count; i++) {
        Conn *c = &conns[i];
        c->fd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        if (connect(c->fd, (struct sockaddr *)&a, sizeof a) < 0) die("connect");
        if (fcntl(c->fd, F_SETFL, O_NONBLOCK) < 0) die("fcntl");
        c->want = EPOLLIN;
        struct epoll_event ev = {.events = EPOLLIN, .data.ptr = c};
        epoll_ctl(ep, EPOLL_CTL_ADD, c->fd, &ev);
    }
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&ready) < nthreads + 1) {}
    double t = now();
    for (int i = th->first; i < th->first + th->count; i++) {
        Conn *c = &conns[i];
        unsigned want = EPOLLIN | (pump(c, t) ? EPOLLOUT : 0);
        if (want != c->want) {
            c->want = want;
            struct epoll_event ev = {.events = want, .data.ptr = c};
            epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &ev);
        }
    }
    struct epoll_event evs[256];
    while ((t = now()) < t0 + WARMUP + seconds) {
        int n = epoll_wait(ep, evs, 256, 10);
        for (int i = 0; i < n; i++) {
            Conn *c = evs[i].data.ptr;
            t = now();
            drain(c, th, buf, t);
            unsigned want = EPOLLIN | (pump(c, t) ? EPOLLOUT : 0);
            if (want != c->want) {
                c->want = want;
                struct epoll_event ev = {.events = want, .data.ptr = c};
                epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &ev);
            }
        }
    }
    return NULL;
}

static int cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    if (argc != 7) {
        fprintf(stderr, "usage: echo_load throughput|latency PORT CONNS SIZE THREADS SECONDS\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    quickack = getenv("ECHO_QUICKACK") && atoi(getenv("ECHO_QUICKACK"));
    mode = strcmp(argv[1], "latency") == 0 ? LATENCY : THROUGHPUT;
    port = atoi(argv[2]);
    int nconns = atoi(argv[3]);
    size = atoi(argv[4]);
    nthreads = atoi(argv[5]);
    if (nthreads > nconns) nthreads = nconns;
    seconds = atof(argv[6]);
    window = (uint64_t)size * (mode == LATENCY ? 1 : 16);
    pattern = malloc(PERIOD + 2 * size + RBUF);
    for (int i = 0; i < PERIOD + 2 * size + RBUF; i++) pattern[i] = i % PERIOD;
    conns = calloc(nconns, sizeof *conns);
    Thread *ths = calloc(nthreads, sizeof *ths);
    pthread_t *ids = calloc(nthreads, sizeof *ids);
    for (int i = 0, first = 0; i < nthreads; i++) {
        ths[i].first = first;
        ths[i].count = nconns / nthreads + (i < nconns % nthreads);
        first += ths[i].count;
        pthread_create(&ids[i], NULL, run, &ths[i]);
    }
    while (atomic_load(&ready) < nthreads) {}
    t0 = now();
    atomic_fetch_add(&ready, 1);
    uint64_t bytes = 0, msgs = 0;
    size_t nrtt = 0;
    for (int i = 0; i < nthreads; i++) {
        pthread_join(ids[i], NULL);
        bytes += ths[i].bytes;
        msgs += ths[i].msgs;
        nrtt += ths[i].nrtt;
    }
    double *rtt = malloc((nrtt + 1) * sizeof *rtt);
    for (int i = 0, k = 0; i < nthreads; i++) {
        memcpy(rtt + k, ths[i].rtt, ths[i].nrtt * sizeof *rtt);
        k += ths[i].nrtt;
    }
    qsort(rtt, nrtt, sizeof *rtt, cmp);
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    double cpu = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
    uint64_t most = 0, fewest = UINT64_MAX;
    for (int i = 0; i < nconns; i++) {
        most = conns[i].echoed > most ? conns[i].echoed : most;
        fewest = conns[i].echoed < fewest ? conns[i].echoed : fewest;
    }
    printf("%s %d %d %.1f %.0f %.1f %.1f %.2f %.2f %.1f\n", argv[1], nconns, size, bytes / seconds / 1e6,
           msgs / seconds, nrtt ? rtt[nrtt / 2] : 0, nrtt ? rtt[nrtt * 99 / 100] : 0, cpu,
           fewest ? (double)most / fewest : 1.0 / 0.0, nrtt ? rtt[nrtt * 999 / 1000] : 0);
    return 0;
}
