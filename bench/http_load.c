// wrk-style HTTP/1.1 load generator for bench/tpc.py, closed loop over keep-alive connections.
//
//   http_load PORT CONNS THREADS SECONDS [HOT WORK]
//   cc -O2 -pthread -o http_load http_load.c
//
// CONNS connections to 127.0.0.1:PORT spread over THREADS threads (epoll each), one request
// in flight per connection. The first HOT connections send GET /work/WORK (a CPU-heavy
// request), the rest GET /plaintext. After 0.5 s of warm-up, SECONDS are measured; each
// request completed in the window adds its latency (from the start of its write to the
// last byte of its reply, CLOCK_MONOTONIC) to a log-bucket histogram. Every reply is
// checked: status line 200, Content-Length, and the body. Any bad reply, closed
// connection, or connection that completes nothing in the window exits 1. Prints:
//   reqs req_per_s p50_us p99_us p999_us cold_p50_us cold_p99_us cold_p999_us spread
// cold_* are over the non-HOT connections only; spread is the most requests one non-HOT
// connection completed in the window over the fewest (inf if one completed none).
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
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define WARMUP 0.5
#define RBUF 4096
#define BODY "Hello, World!"
// Histogram: 1 µs buckets below 2048 µs, then 1024 buckets per power of two (0.1%).
#define SUB 1024
#define BUCKETS (SUB * 34)

// A connection's one lifecycle: write the request, then read its reply, then again.
typedef enum { SENDING, READING } Phase;
typedef enum { COLD, HOT, KINDS } Kind;

typedef struct {
    int fd;
    Kind kind;
    Phase phase;
    unsigned want;    // the epoll events registered
    size_t sent, got; // request bytes written; reply bytes buffered
    double start;     // when this request's write began
    uint64_t done;    // requests completed inside the window
    char buf[RBUF];
} Conn;

typedef struct {
    int first, count;
    uint64_t hist[KINDS][BUCKETS];
} Thread;

static int port, nthreads;
static double seconds, t0;
static Conn *conns;
static atomic_int ready;
static const char *request[KINDS];
static size_t request_len[KINDS];

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void fail(const char *what, int i) {
    fprintf(stderr, "http_load: connection %d: %s\n", i, what);
    exit(1);
}

static unsigned bucket(uint64_t us) {
    unsigned shift = us < 2 * SUB ? 0 : 63 - __builtin_clzll(us) - 10;
    unsigned b = shift * SUB + (unsigned)(us >> shift);
    return b < BUCKETS ? b : BUCKETS - 1;
}

static uint64_t bucket_us(unsigned b) {
    unsigned shift = b < 2 * SUB ? 0 : b / SUB - 1;
    return (uint64_t)(b - shift * SUB) << shift;
}

static uint64_t percentile(const uint64_t *h, uint64_t n, double q) {
    uint64_t want = (uint64_t)(n * q), seen = 0;
    for (unsigned b = 0; b < BUCKETS; b++)
        if ((seen += h[b]) > want) return bucket_us(b);
    return 0;
}

// Length of the complete reply at the front of c->buf, 0 if more bytes are needed.
// Exits on a malformed reply.
static size_t reply_len(Conn *c, int i) {
    static const char status[] = "HTTP/1.1 200 OK\r\n";
    if (c->got >= sizeof status - 1 && memcmp(c->buf, status, sizeof status - 1) != 0) fail("bad status line", i);
    char *end = memmem(c->buf, c->got, "\r\n\r\n", 4);
    if (!end) {
        if (c->got == RBUF) fail("headers too long", i);
        return 0;
    }
    long body = -1;
    for (char *line = c->buf; line < end; line = memchr(line, '\n', end + 2 - line) + 1)
        if (strncasecmp(line, "Content-Length:", 15) == 0) body = strtol(line + 15, NULL, 10);
    if (body != sizeof BODY - 1) fail("bad Content-Length", i);
    size_t head = end + 4 - c->buf, len = head + body;
    if (c->got < len) return 0;
    if (memcmp(c->buf + head, BODY, body) != 0) fail("bad body", i);
    if (c->got > len) fail("bytes past the reply", i);
    return len;
}

// Drives one connection as far as its socket allows. Returns the epoll events it waits on.
static unsigned step(Thread *th, int i, double t) {
    Conn *c = &conns[i];
    for (;;) {
        switch (c->phase) {
        case SENDING: {
            if (c->sent == 0) c->start = t;
            ssize_t n = write(c->fd, request[c->kind] + c->sent, request_len[c->kind] - c->sent);
            if (n < 0 && errno == EAGAIN) return EPOLLOUT;
            if (n < 0) fail(strerror(errno), i);
            c->sent += n;
            if (c->sent == request_len[c->kind]) c->phase = READING;
            break;
        }
        case READING: {
            ssize_t n = read(c->fd, c->buf + c->got, RBUF - c->got);
            if (n < 0 && errno == EAGAIN) return EPOLLIN;
            if (n < 0) fail(strerror(errno), i);
            if (n == 0) fail("server closed", i);
            c->got += n;
            if (!reply_len(c, i)) break;
            t = now();
            if (t >= t0 + WARMUP && t < t0 + WARMUP + seconds) {
                th->hist[c->kind][bucket((uint64_t)((t - c->start) * 1e6))]++;
                c->done++;
            }
            c->got = c->sent = 0;
            c->phase = SENDING;
            break;
        }
        }
    }
}

static void *run(void *arg) {
    Thread *th = arg;
    int ep = epoll_create1(0);
    for (int i = th->first; i < th->first + th->count; i++) {
        Conn *c = &conns[i];
        c->fd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        if (connect(c->fd, (struct sockaddr *)&a, sizeof a) < 0) fail(strerror(errno), i);
        fcntl(c->fd, F_SETFL, O_NONBLOCK);
        c->want = EPOLLIN;
        struct epoll_event ev = {.events = EPOLLIN, .data.u32 = i};
        epoll_ctl(ep, EPOLL_CTL_ADD, c->fd, &ev);
    }
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&ready) < nthreads + 1) {}
    // Every connection steps once to send its first request, then on each of its events.
    struct epoll_event *evs = malloc((th->count > 256 ? th->count : 256) * sizeof *evs);
    int n = 0;
    for (int i = th->first; i < th->first + th->count; i++) evs[n++].data.u32 = i;
    do {
        for (int k = 0; k < n; k++) {
            int i = evs[k].data.u32;
            unsigned want = step(th, i, now());
            if (want != conns[i].want) {
                conns[i].want = want;
                struct epoll_event ev = {.events = want, .data.u32 = i};
                epoll_ctl(ep, EPOLL_CTL_MOD, conns[i].fd, &ev);
            }
        }
        n = epoll_wait(ep, evs, 256, 10);
    } while (now() < t0 + WARMUP + seconds);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 5 && argc != 7) {
        fprintf(stderr, "usage: http_load PORT CONNS THREADS SECONDS [HOT WORK]\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    port = atoi(argv[1]);
    int nconns = atoi(argv[2]);
    nthreads = atoi(argv[3]);
    if (nthreads > nconns) nthreads = nconns;
    seconds = atof(argv[4]);
    int hot = argc == 7 ? atoi(argv[5]) : 0;
    char hot_req[64];
    snprintf(hot_req, sizeof hot_req, "GET /work/%s HTTP/1.1\r\nHost: b\r\n\r\n", argc == 7 ? argv[6] : "0");
    request[COLD] = "GET /plaintext HTTP/1.1\r\nHost: b\r\n\r\n";
    request[HOT] = hot_req;
    for (int k = 0; k < KINDS; k++) request_len[k] = strlen(request[k]);
    conns = calloc(nconns, sizeof *conns);
    for (int i = 0; i < nconns; i++) conns[i].kind = i < hot ? HOT : COLD;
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
    static uint64_t all[BUCKETS], cold[BUCKETS];
    for (int i = 0; i < nthreads; i++) {
        pthread_join(ids[i], NULL);
        for (unsigned b = 0; b < BUCKETS; b++) {
            cold[b] += ths[i].hist[COLD][b];
            all[b] += ths[i].hist[COLD][b] + ths[i].hist[HOT][b];
        }
    }
    uint64_t reqs = 0, ncold = 0, most = 0, fewest = UINT64_MAX;
    for (int i = 0; i < nconns; i++) {
        if (!conns[i].done) fail("completed nothing in the window", i);
        reqs += conns[i].done;
        if (conns[i].kind == HOT) continue;
        ncold += conns[i].done;
        most = conns[i].done > most ? conns[i].done : most;
        fewest = conns[i].done < fewest ? conns[i].done : fewest;
    }
    printf("%llu %.0f %llu %llu %llu %llu %llu %llu %.2f\n", (unsigned long long)reqs, reqs / seconds,
           (unsigned long long)percentile(all, reqs, 0.5), (unsigned long long)percentile(all, reqs, 0.99),
           (unsigned long long)percentile(all, reqs, 0.999), (unsigned long long)percentile(cold, ncold, 0.5),
           (unsigned long long)percentile(cold, ncold, 0.99), (unsigned long long)percentile(cold, ncold, 0.999),
           ncold ? (double)most / fewest : 0.0);
    return 0;
}
