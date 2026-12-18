// Tests of the driver ABI. Backend-neutral: kqueue and IOCP backends run the same file.

#define _GNU_SOURCE
#include "driver.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;

#define CHECK(name, got, want)                                                                    \
    do {                                                                                          \
        long long g_ = (long long)(got), w_ = (long long)(want);                                  \
        if (g_ != w_) {                                                                           \
            failures++;                                                                           \
            fprintf(stderr, "FAIL %s: %s = %lld, want %lld\n", name, #got, g_, w_);              \
        }                                                                                         \
    } while (0)

// Pushes ops, then waits until each has completed. Returns their results in order of `user`.
static void run(struct ratio_driver *d, const struct ratio_op *ops, int n, int32_t *results) {
    for (int i = 0; i < n; i++) CHECK("push", ratio_driver_push(d, &ops[i]), 0);
    for (int left = n; left > 0;) {
        ratio_driver_wait(d, 1);
        struct ratio_done done[16];
        uint32_t got = ratio_driver_reap(d, done, 16);
        for (uint32_t i = 0; i < got; i++) results[done[i].user] = done[i].result;
        left -= (int)got;
    }
}

static int pipe_fds[2];
static char text[] = "hello";
static char buffer[16];
static struct ratio_timespec one_ms = {0, 1000000};

#define ADDR(p) ((uint64_t)(uintptr_t)(p))

// One op each, run in order, so a row may rely on the rows above it.
static const struct {
    const char *name;
    struct ratio_op op;
    int32_t want;
} SINGLE[] = {
    {"nop", {.opcode = RATIO_NOP}, 0},
    {"write to pipe", {.opcode = RATIO_WRITE, .addr = ADDR(text), .len = 5, .offset = -1}, 5},
    {"read from pipe", {.opcode = RATIO_READ, .addr = ADDR(buffer), .len = sizeof buffer, .offset = -1}, 5},
    {"read bad fd", {.opcode = RATIO_READ, .fd = -1, .addr = ADDR(buffer), .len = 1, .offset = -1}, -EBADF},
    {"close bad fd", {.opcode = RATIO_CLOSE, .fd = 9999}, -EBADF},
    {"timeout fires", {.opcode = RATIO_TIMEOUT, .addr = ADDR(&one_ms), .len = 1}, -ETIME},
    {"cancel nothing", {.opcode = RATIO_CANCEL, .addr = 12345}, -ENOENT},
};

static void single_ops(struct ratio_driver *d) {
    for (size_t i = 0; i < sizeof SINGLE / sizeof *SINGLE; i++) {
        struct ratio_op op = SINGLE[i].op;
        // Rows name the pipe by its end: reads use the read end, writes the write end.
        if (op.opcode == RATIO_WRITE) op.fd = pipe_fds[1];
        if (op.opcode == RATIO_READ && op.fd == 0) op.fd = pipe_fds[0];
        op.user = 0;
        int32_t result = 1 << 30;
        run(d, &op, 1, &result);
        CHECK(SINGLE[i].name, result, SINGLE[i].want);
    }
    CHECK("read gives what was written", memcmp(buffer, text, 5), 0);
}

static void rejects(struct ratio_driver *d) {
    struct ratio_op bad = {.opcode = RATIO_OPCODES};
    CHECK("unknown opcode", ratio_driver_push(d, &bad), -EINVAL);

    // Fill the queue without submitting; the next push must refuse, then succeed after wait.
    struct ratio_op nop = {.opcode = RATIO_NOP, .user = 0};
    int pushed = 0;
    while (ratio_driver_push(d, &nop) == 0) pushed++;
    CHECK("queue full gives EBUSY", ratio_driver_push(d, &nop), -EBUSY);
    CHECK("queue holds its entries", pushed, 8);
    ratio_driver_wait(d, (uint32_t)pushed);
    struct ratio_done done[16];
    CHECK("all queued ops complete", ratio_driver_reap(d, done, 16), pushed);
}

static void cancel_in_flight(struct ratio_driver *d) {
    // A read on an empty pipe stays in flight until cancelled.
    struct ratio_op ops[2] = {
        {.user = 0, .opcode = RATIO_READ, .fd = pipe_fds[0], .addr = ADDR(buffer), .len = 1, .offset = -1},
        {.user = 1, .opcode = RATIO_CANCEL, .addr = 0},
    };
    int32_t results[2];
    run(d, ops, 2, results);
    CHECK("cancelled read", results[0], -ECANCELED);
    CHECK("cancel finds it", results[1], 0);
}

static void tcp_round_trip(struct ratio_driver *d) {
    int listener = ratio_tcp_listen(0x7f000001, 0, 16);
    int client = ratio_tcp_socket();
    CHECK("listen", listener >= 0, 1);
    CHECK("socket", client >= 0, 1);
    uint8_t addr[16];
    uint32_t addr_len = ratio_sockaddr_v4(addr, 0x7f000001, (uint16_t)ratio_local_port(listener));

    struct ratio_op accept = {.user = 0, .opcode = RATIO_ACCEPT, .fd = listener};
    int32_t results[3];
    run(d, &accept, 1, results);
    CHECK("accept with no connection", results[0], -EAGAIN);

    // The kernel race this layout avoids (ISSUES.md, kernel 1): one waiter is cancelled while
    // another waits, and the connection lands in the same submit. The other must still wake.
    struct ratio_op ops[3] = {
        {.user = 0, .opcode = RATIO_READABLE, .fd = listener},
        {.user = 1, .opcode = RATIO_READABLE, .fd = listener},
        {.user = 2, .opcode = RATIO_CANCEL, .addr = 0},
    };
    CHECK("push waiter", ratio_driver_push(d, &ops[0]), 0);
    ratio_driver_wait(d, 0);
    struct ratio_op connect = {.user = 0, .opcode = RATIO_CONNECT, .fd = client, .addr = ADDR(addr), .offset = addr_len};
    struct ratio_op rest[3] = {ops[2], ops[1], connect};
    rest[2].user = 3;
    int32_t raced[4];
    for (int i = 0; i < 3; i++) CHECK("push", ratio_driver_push(d, &rest[i]), 0);
    for (int left = 4; left > 0;) {
        ratio_driver_wait(d, 1);
        struct ratio_done done[8];
        uint32_t got = ratio_driver_reap(d, done, 8);
        for (uint32_t i = 0; i < got; i++) raced[done[i].user] = done[i].result;
        left -= (int)got;
    }
    CHECK("cancelled waiter", raced[0], -ECANCELED);
    CHECK("other waiter wakes", raced[1] > 0, 1);
    CHECK("cancel finds the waiter", raced[2], 0);
    CHECK("connect", raced[3], 0);

    run(d, &accept, 1, results);
    int server = results[0];
    CHECK("accept gives fd", server >= 0, 1);

    char got[8] = {0};
    struct ratio_op io[2] = {
        {.user = 0, .opcode = RATIO_SEND, .fd = client, .addr = ADDR(text), .len = 5},
        {.user = 1, .opcode = RATIO_RECV, .fd = server, .addr = ADDR(got), .len = sizeof got},
    };
    run(d, io, 2, results);
    CHECK("send", results[0], 5);
    CHECK("recv", results[1], 5);
    CHECK("recv gives what was sent", memcmp(got, text, 5), 0);

    struct ratio_op closes[3] = {
        {.user = 0, .opcode = RATIO_CLOSE, .fd = server},
        {.user = 1, .opcode = RATIO_CLOSE, .fd = client},
        {.user = 2, .opcode = RATIO_CLOSE, .fd = listener},
    };
    int32_t closed[3];
    run(d, closes, 3, closed);
    for (int i = 0; i < 3; i++) CHECK("close", closed[i], 0);
}

static void *notify_later(void *driver) {
    usleep(20000);
    ratio_driver_notify(driver);
    return NULL;
}

static void notify_wakes_wait(struct ratio_driver *d) {
    // Twice, to show the driver re-arms its wake after one is used.
    for (int round = 0; round < 2; round++) {
        pthread_t thread;
        pthread_create(&thread, NULL, notify_later, d);
        int r = ratio_driver_wait(d, 1);
        CHECK("wait returns after notify", r >= 0 || r == -EINTR, 1);
        struct ratio_done done[4];
        CHECK("notify is not a completion", ratio_driver_reap(d, done, 4), 0);
        pthread_join(thread, NULL);
    }
}

int main(void) {
    struct ratio_driver *d;
    CHECK("open", ratio_driver_open(&d, 8), 0);
    CHECK("pipe", pipe(pipe_fds), 0);
    single_ops(d);
    rejects(d);
    cancel_in_flight(d);
    tcp_round_trip(d);
    notify_wakes_wait(d);
    ratio_driver_close(d);
    puts(failures ? "driver_test: FAILED" : "driver_test: ok");
    return failures != 0;
}
