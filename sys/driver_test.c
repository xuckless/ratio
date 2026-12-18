// Tests of the driver ABI, including each promise that Rattle takes as an axiom.
// Backend-neutral: kqueue and IOCP backends run the same file.

#define _GNU_SOURCE
#include "driver.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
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

// One op with its data: `in` is copied by push, and `out` receives take's copy.
struct call {
    struct ratio_op op;
    const void *in;
    size_t in_len;
    void *out;
    size_t out_len;
};

// Pushes the calls (users 0 .. n-1), waits until each has completed, takes each one's
// data, and stores results and take's results by user.
static void run(int64_t d, struct call *calls, int n, int32_t *results, int32_t *taken) {
    for (int i = 0; i < n; i++) {
        calls[i].op.user = (uint64_t)i;
        CHECK("push", ratio_driver_push(d, &calls[i].op, calls[i].in, calls[i].in_len), 0);
    }
    for (int left = n; left > 0;) {
        ratio_driver_wait(d, 1);
        struct ratio_done done[16];
        int got = ratio_driver_reap(d, done, 16);
        for (int i = 0; i < got; i++) {
            uint64_t user = done[i].user;
            results[user] = done[i].result;
            taken[user] = ratio_driver_take(d, user, calls[user].out, calls[user].out_len);
        }
        left -= got;
    }
}

static int pipe_fds[2];
static const int64_t ONE_MS[2] = {0, 1000000};

// One op each, run in order, so a row may rely on the rows above it. A READ or WRITE
// with fd 0 names the pipe's end. `taken` is take's result after the completion.
static const struct {
    const char *name;
    struct ratio_op op;
    const char *in;
    size_t in_len;
    int32_t want, taken;
} SINGLE[] = {
    {"nop", {.opcode = RATIO_NOP}, NULL, 0, 0, -ENOENT},
    {"write to pipe", {.opcode = RATIO_WRITE, .offset = -1}, "hello", 5, 5, 0},
    {"read from pipe", {.opcode = RATIO_READ, .len = 16, .offset = -1}, NULL, 0, 5, 16},
    {"read bad fd", {.opcode = RATIO_READ, .fd = -1, .len = 1, .offset = -1}, NULL, 0, -EBADF, 1},
    {"close bad fd", {.opcode = RATIO_CLOSE, .fd = 9999}, NULL, 0, -EBADF, -ENOENT},
    {"timeout fires", {.opcode = RATIO_TIMEOUT}, (const char *)ONE_MS, sizeof ONE_MS, -ETIME, 0},
    {"cancel nothing", {.opcode = RATIO_CANCEL, .addr = 12345}, NULL, 0, -ENOENT, -ENOENT},
    // The kernel reads off as a sockaddr for SEND; the driver must not pass it through.
    {"send ignores offset", {.opcode = RATIO_SEND, .fd = -1, .offset = 0xdead0000}, "x", 1, -EBADF, 0},
    {"read ignores addr", {.opcode = RATIO_READ, .addr = 0xdead0000, .len = 1, .fd = -1}, NULL, 0, -EBADF, 1},
};

static void single_ops(int64_t d) {
    char buffer[16] = {0};
    for (size_t i = 0; i < sizeof SINGLE / sizeof *SINGLE; i++) {
        struct call call = {SINGLE[i].op, SINGLE[i].in, SINGLE[i].in_len, buffer, sizeof buffer};
        if (call.op.opcode == RATIO_WRITE && call.op.fd == 0) call.op.fd = pipe_fds[1];
        if (call.op.opcode == RATIO_READ && call.op.fd == 0) call.op.fd = pipe_fds[0];
        int32_t result = 1 << 30, taken = 1 << 30;
        run(d, &call, 1, &result, &taken);
        CHECK(SINGLE[i].name, result, SINGLE[i].want);
        CHECK(SINGLE[i].name, taken, SINGLE[i].taken);
        if (call.op.opcode == RATIO_READ && result == 5) CHECK("read gives what was written", memcmp(buffer, "hello", 5), 0);
    }
}

// Pushes that fail before touching the ring.
static void rejects(int64_t d) {
    static const char sixteen[16];
    struct {
        const char *name;
        struct ratio_op op;
        const void *in;
        size_t in_len;
        int want;
    } rows[] = {
        {"unknown opcode", {.opcode = RATIO_OPCODES}, NULL, 0, -EINVAL},
        {"timeout needs 16 bytes", {.opcode = RATIO_TIMEOUT}, sixteen, 8, -EINVAL},
        {"data too large", {.opcode = RATIO_RECV, .len = RATIO_MAX_DATA + 1}, NULL, 0, -EINVAL},
        {"user out of range", {.opcode = RATIO_RECV, .len = 1, .user = RATIO_MAX_HELD}, NULL, 0, -EINVAL},
        {"input without bytes", {.opcode = RATIO_SEND}, NULL, 4, -EINVAL},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        CHECK(rows[i].name, ratio_driver_push(d, &rows[i].op, rows[i].in, rows[i].in_len), rows[i].want);
    }

    // Fill the queue without submitting; the next push must refuse, then all complete after wait.
    struct ratio_op nop = {.opcode = RATIO_NOP};
    int pushed = 0;
    while (ratio_driver_push(d, &nop, NULL, 0) == 0) pushed++;
    CHECK("queue full gives EBUSY", ratio_driver_push(d, &nop, NULL, 0), -EBUSY);
    CHECK("queue holds its entries", pushed, 8);
    ratio_driver_wait(d, (uint32_t)pushed);
    struct ratio_done done[16];
    CHECK("all queued ops complete", ratio_driver_reap(d, done, 16), pushed);
}

// The driver owns all data: input is copied at push, and nothing is freed before its
// completion is reaped.
static void owns_data(int64_t d) {
    char text[] = "abc";
    struct ratio_op write = {.user = 7, .opcode = RATIO_WRITE, .fd = pipe_fds[1], .offset = -1};
    CHECK("push write", ratio_driver_push(d, &write, (const uint8_t *)text, 3), 0);
    text[0] = 'X'; // after push: must not reach the pipe
    CHECK("take before reap", ratio_driver_take(d, 7, NULL, 0), -EBUSY);
    CHECK("second op in the slot", ratio_driver_push(d, &write, (const uint8_t *)text, 3), -EEXIST);
    ratio_driver_wait(d, 1);
    struct ratio_done done[4];
    CHECK("write completes", ratio_driver_reap(d, done, 4), 1);
    CHECK("take after reap", ratio_driver_take(d, 7, NULL, 0), 0);
    CHECK("take twice", ratio_driver_take(d, 7, NULL, 0), -ENOENT);
    char got[4] = {0};
    CHECK("pipe has the bytes", read(pipe_fds[0], got, 3), 3);
    CHECK("bytes as pushed", memcmp(got, "abc", 3), 0);

    // An empty pipe's read stays in flight; cancel it, then the slot frees on take.
    struct call calls[2] = {
        {.op = {.opcode = RATIO_READ, .fd = pipe_fds[0], .len = 1, .offset = -1}},
        {.op = {.opcode = RATIO_CANCEL, .addr = 0}},
    };
    int32_t results[2], taken[2];
    run(d, calls, 2, results, taken);
    CHECK("cancelled read", results[0], -ECANCELED);
    CHECK("cancel finds it", results[1], 0);
    CHECK("cancelled read frees on take", taken[0], 0);
}

static void tcp_round_trip(int64_t d) {
    int listener = ratio_tcp_listen(0x7f000001, 0, 16);
    int client = ratio_tcp_socket();
    CHECK("listen", listener >= 0, 1);
    CHECK("socket", client >= 0, 1);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)ratio_local_port(listener)),
                               .sin_addr.s_addr = htonl(0x7f000001)};

    struct call accept = {.op = {.opcode = RATIO_ACCEPT, .fd = listener}};
    int32_t results[4], taken[4];
    run(d, &accept, 1, results, taken);
    CHECK("accept with no connection", results[0], -EAGAIN);

    // The kernel race this layout avoids (ISSUES.md, kernel 1): one waiter (user 9) is
    // cancelled while another waits, and the connection lands in the same submit.
    struct ratio_op first = {.user = 9, .opcode = RATIO_READABLE, .fd = listener};
    CHECK("push waiter", ratio_driver_push(d, &first, NULL, 0), 0);
    ratio_driver_wait(d, 0);
    struct ratio_op rest[3] = {
        {.user = 9, .opcode = RATIO_CANCEL, .addr = 9},
        {.user = 1, .opcode = RATIO_READABLE, .fd = listener},
        {.user = 2, .opcode = RATIO_CONNECT, .fd = client},
    };
    rest[0].user = 3;
    CHECK("push cancel", ratio_driver_push(d, &rest[0], NULL, 0), 0);
    CHECK("push second waiter", ratio_driver_push(d, &rest[1], NULL, 0), 0);
    CHECK("push connect", ratio_driver_push(d, &rest[2], (const uint8_t *)&addr, sizeof addr), 0);
    int32_t raced[10] = {0};
    for (int left = 4; left > 0;) {
        ratio_driver_wait(d, 1);
        struct ratio_done done[8];
        int got = ratio_driver_reap(d, done, 8);
        for (int i = 0; i < got; i++) {
            raced[done[i].user] = done[i].result;
            ratio_driver_take(d, done[i].user, NULL, 0);
        }
        left -= got;
    }
    CHECK("cancelled waiter", raced[9], -ECANCELED);
    CHECK("other waiter wakes", raced[1] > 0, 1);
    CHECK("connect", raced[2], 0);
    CHECK("cancel finds the waiter", raced[3], 0);

    run(d, &accept, 1, results, taken);
    int server = results[0];
    CHECK("accept gives fd", server >= 0, 1);

    char got[8] = {0};
    struct call io[2] = {
        {.op = {.opcode = RATIO_SEND, .fd = client}, .in = "hello", .in_len = 5},
        {.op = {.opcode = RATIO_RECV, .fd = server, .len = sizeof got}, .out = got, .out_len = sizeof got},
    };
    run(d, io, 2, results, taken);
    CHECK("send", results[0], 5);
    CHECK("recv", results[1], 5);
    CHECK("recv's buffer taken", taken[1], 8);
    CHECK("recv gives what was sent", memcmp(got, "hello", 5), 0);

    struct call closes[3] = {
        {.op = {.opcode = RATIO_CLOSE, .fd = server}},
        {.op = {.opcode = RATIO_CLOSE, .fd = client}},
        {.op = {.opcode = RATIO_CLOSE, .fd = listener}},
    };
    run(d, closes, 3, results, taken);
    for (int i = 0; i < 3; i++) CHECK("close", results[i], 0);
}

static void *notify_later(void *driver) {
    usleep(20000);
    ratio_driver_notify(*(int64_t *)driver);
    return NULL;
}

static void notify_wakes_wait(int64_t d) {
    // Twice, to show the driver re-arms its wake after one is used.
    for (int round = 0; round < 2; round++) {
        pthread_t thread;
        pthread_create(&thread, NULL, notify_later, &d);
        int r = ratio_driver_wait(d, 1);
        CHECK("wait returns after notify", r >= 0 || r == -EINTR, 1);
        struct ratio_done done[4];
        CHECK("notify is not a completion", ratio_driver_reap(d, done, 4), 0);
        pthread_join(thread, NULL);
    }
}

// Every owner-only call from another thread, on a live handle: each must refuse.
static void *intrude(void *driver) {
    int64_t d = *(int64_t *)driver;
    struct ratio_op nop = {.opcode = RATIO_NOP};
    struct ratio_done done[1];
    CHECK("push from another thread", ratio_driver_push(d, &nop, NULL, 0), -EBADF);
    CHECK("wait from another thread", ratio_driver_wait(d, 0), -EBADF);
    CHECK("reap from another thread", ratio_driver_reap(d, done, 1), -EBADF);
    CHECK("take from another thread", ratio_driver_take(d, 0, NULL, 0), -EBADF);
    CHECK("close from another thread", ratio_driver_close(d), -EBADF);
    CHECK("notify from another thread", ratio_driver_notify(d), 0);
    return NULL;
}

static void handles(int64_t d) {
    pthread_t thread;
    pthread_create(&thread, NULL, intrude, &d);
    pthread_join(thread, NULL);
    // The notify above left a wake pending; use it up.
    ratio_driver_wait(d, 1);
    struct ratio_done done[4];
    ratio_driver_reap(d, done, 4);

    struct ratio_op nop = {.opcode = RATIO_NOP};
    int64_t made_up[] = {-1, 0x7fffffff, (int64_t)0xffff << 32};
    for (size_t i = 0; i < sizeof made_up / sizeof *made_up; i++) {
        CHECK("made-up handle push", ratio_driver_push(made_up[i], &nop, NULL, 0), -EBADF);
        CHECK("made-up handle notify", ratio_driver_notify(made_up[i]), -EBADF);
    }

    int64_t other = ratio_driver_open(8);
    CHECK("open another", other >= 0, 1);
    CHECK("close it", ratio_driver_close(other), 0);
    CHECK("closed handle push", ratio_driver_push(other, &nop, NULL, 0), -EBADF);
    CHECK("closed handle notify", ratio_driver_notify(other), -EBADF);
    CHECK("closed twice", ratio_driver_close(other), -EBADF);
    int64_t again = ratio_driver_open(8);
    CHECK("reopen", again >= 0, 1);
    CHECK("stale handle after reuse", ratio_driver_push(other, &nop, NULL, 0), -EBADF);
    CHECK("close reopened", ratio_driver_close(again), 0);
}

// notify racing close: hammer notify from a thread while the owner closes.
static void *hammer(void *driver) {
    for (int i = 0; i < 100000; i++) {
        int r = ratio_driver_notify(*(int64_t *)driver);
        if (r != 0 && r != -EBADF) {
            CHECK("notify during close", r, 0);
            break;
        }
    }
    return NULL;
}

static void notify_races_close(void) {
    for (int round = 0; round < 20; round++) {
        int64_t d = ratio_driver_open(8);
        pthread_t thread;
        pthread_create(&thread, NULL, hammer, &d);
        usleep(100);
        CHECK("close under notify", ratio_driver_close(d), 0);
        pthread_join(thread, NULL);
    }
}

int main(void) {
    int64_t d = ratio_driver_open(8);
    CHECK("open", d >= 0, 1);
    CHECK("pipe", pipe(pipe_fds), 0);
    single_ops(d);
    rejects(d);
    owns_data(d);
    tcp_round_trip(d);
    notify_wakes_wait(d);
    handles(d);
    notify_races_close();
    CHECK("close", ratio_driver_close(d), 0);
    puts(failures ? "driver_test: FAILED" : "driver_test: ok");
    return failures != 0;
}
