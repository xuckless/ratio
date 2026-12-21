// Tests of the driver contract (CONTRACT.md), including each promise that Rattle takes
// as an axiom. Everything above the io_uring section is backend-neutral: kqueue and IOCP
// backends run it unchanged. The io_uring section checks that backend's own choices.

#define _GNU_SOURCE
#include "driver.h"

#include "test_os.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;

#define CHECK(name, got, want)                                                                    \
    do {                                                                                          \
        long long g_ = (long long)(got), w_ = (long long)(want);                                  \
        if (g_ != w_) {                                                                           \
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);                                   \
            fprintf(stderr, "FAIL %s: %s = %lld, want %lld\n", name, #got, g_, w_);              \
        }                                                                                         \
    } while (0)

// One op with its data: `in` is copied by push, and `out` receives take's copy, `msg`
// (if not NULL) take_msg's, or `dgram` a RECVMSG's. A `lent` call goes through a lent buffer instead: `in` written
// into it and push_buf, or room for op.len; then take_buf_msg, its bytes copied to `out`.
struct call {
    struct ratio_op op;
    const void *in;
    size_t in_len;
    void *out;
    size_t out_len;
    struct ratio_msg *msg;
    int lent;
    struct ratio_dgram *dgram;
};

// Pushes the calls (users 1 .. n; 0 takes no data), waits until each has completed, takes
// each one's data, and stores results and take's results by call.
static void run(int64_t d, struct call *calls, int n, int32_t *results, int32_t *taken) {
    for (int i = 0; i < n; i++) {
        calls[i].op.user = (uint64_t)i + 1;
        uint64_t id;
        uint8_t *ptr;
        size_t len = calls[i].in ? calls[i].in_len : calls[i].op.len;
        if (calls[i].lent) {
            CHECK("alloc", ratio_buf_alloc(d, len, &id, &ptr), 0);
            if (calls[i].in) memcpy(ptr, calls[i].in, len);
        }
        int r = calls[i].lent ? ratio_driver_push_buf(d, &calls[i].op, id, len) : ratio_driver_push(d, &calls[i].op, calls[i].in, calls[i].in_len);
        CHECK("push", r, 0);
    }
    for (int left = n, idle = 0; left > 0;) {
        // A test waiting on what never comes fails here, naming the op, instead of hanging.
        ratio_driver_wait_min(d, 1, 0, 1000000000);
        struct ratio_done done[16];
        int got = ratio_driver_reap(d, done, 16);
        idle = got ? 0 : idle + 1;
        if (idle == 10) {
            for (int i = 0; i < n; i++) fprintf(stderr, "run: call %d, opcode %u, fd %d, len %llu\n", i, calls[i].op.opcode, calls[i].op.fd, (unsigned long long)calls[i].op.len);
            fprintf(stderr, "FAIL run: %d of %d ops still pending after 10 s\n", left, n);
            abort();
        }
        for (int i = 0; i < got; i++) {
            uint64_t k = done[i].user - 1, id;
            uint8_t *ptr;
            size_t size;
            results[k] = done[i].result;
            if (!calls[k].lent) {
                void *msg = calls[k].dgram ? (void *)calls[k].dgram : (void *)calls[k].msg;
                size_t msg_len = calls[k].dgram ? sizeof *calls[k].dgram : sizeof *calls[k].msg;
                taken[k] = ratio_driver_take_msg(d, done[i].user, calls[k].out, calls[k].out_len, msg, msg_len);
                continue;
            }
            taken[k] = ratio_driver_take_buf_msg(d, done[i].user, &id, &ptr, &size, calls[k].msg, sizeof *calls[k].msg);
            if (taken[k] < 0) continue;
            CHECK("take_buf_msg", (size_t)taken[k] <= size, 1);
            if (calls[k].out) memcpy(calls[k].out, ptr, (size_t)taken[k] < calls[k].out_len ? (size_t)taken[k] : calls[k].out_len);
            CHECK("free", ratio_buf_free(d, id), 0);
        }
        left -= got;
    }
}

// Waits and reaps until every user in 1 ..= n has completed, or with `any` one of them,
// storing results by user (results[user]; NOT_YET until then) and taking each one's data
// into `out`.
#define NOT_YET INT32_MIN
static void until(int64_t d, int32_t *results, int n, int any, void *out, size_t out_len) {
    for (;;) {
        int left = 0;
        for (int u = 1; u <= n; u++) left += results[u] == NOT_YET;
        if (left == 0 || (any && left < n)) return;
        ratio_driver_wait(d, 1);
        struct ratio_done done[8];
        int got = ratio_driver_reap(d, done, 8);
        for (int k = 0; k < got; k++) {
            CHECK("completion names a pushed op", done[k].user >= 1 && done[k].user <= (uint64_t)n, 1);
            if (done[k].user < 1 || done[k].user > (uint64_t)n) continue;
            results[done[k].user] = done[k].result;
            ratio_driver_take(d, done[k].user, out, out_len);
        }
    }
}

static int pipe_fds[2];
static const int64_t ONE_MS[2] = {0, 1000000};
static const int64_t ONE_S[2] = {1, 0};
// Bytes of an earlier op that a reused buffer still holds; filled by single_ops.
static char secret[1000];

// One op each, run in order, so a row may rely on the rows above it. A READ or WRITE
// with fd 0 names the pipe's end. `taken` is take's result after the completion: only
// the bytes that arrived, never what a reused buffer held from an earlier op.
static const struct {
    const char *name;
    struct ratio_op op;
    const char *in;
    size_t in_len;
    int32_t want, taken;
} SINGLE[] = {
    {"nop", {.opcode = RATIO_NOP}, NULL, 0, 0, -RATIO_ENOENT},
    {"write to pipe", {.opcode = RATIO_WRITE, .offset = -1}, "hello", 5, 5, 0},
    {"read from pipe", {.opcode = RATIO_READ, .len = 16, .offset = -1}, NULL, 0, 5, 5},
    {"read bad fd", {.opcode = RATIO_READ, .fd = -1, .len = 1, .offset = -1}, NULL, 0, -RATIO_EBADF, 0},
    // The secret passes through one buffer twice; the small read gets that buffer back.
    {"big write", {.opcode = RATIO_WRITE, .offset = -1}, secret, sizeof secret, sizeof secret, 0},
    {"big read", {.opcode = RATIO_READ, .len = sizeof secret, .offset = -1}, NULL, 0, sizeof secret, sizeof secret},
    {"small write", {.opcode = RATIO_WRITE, .offset = -1}, "abc", 3, 3, 0},
    {"small read in a reused buffer", {.opcode = RATIO_READ, .len = sizeof secret, .offset = -1}, NULL, 0, 3, 3},
    {"failed read in a reused buffer", {.opcode = RATIO_READ, .fd = -1, .len = sizeof secret, .offset = -1}, NULL, 0, -RATIO_EBADF, 0},
    {"close bad fd", {.opcode = RATIO_CLOSE, .fd = 9999}, NULL, 0, -RATIO_EBADF, -RATIO_ENOENT},
    {"timeout fires", {.opcode = RATIO_TIMEOUT}, (const char *)ONE_MS, sizeof ONE_MS, -RATIO_ETIME, 0},
    {"cancel nothing", {.opcode = RATIO_CANCEL, .addr = 12345}, NULL, 0, -RATIO_ENOENT, -RATIO_ENOENT},
    // The kernel reads off as a sockaddr for SEND; the driver must not pass it through.
    {"send ignores offset", {.opcode = RATIO_SEND, .fd = -1, .offset = 0xdead0000}, "x", 1, -RATIO_EBADF, 0},
    {"read ignores addr", {.opcode = RATIO_READ, .addr = 0xdead0000, .len = 1, .fd = -1}, NULL, 0, -RATIO_EBADF, 0},
};

static void single_ops(int64_t d) {
    char buffer[sizeof secret + 24];
    memset(secret, 'S', sizeof secret);
    for (size_t i = 0; i < sizeof SINGLE / sizeof *SINGLE; i++) {
        memset(buffer, 0, sizeof buffer);
        struct call call = {SINGLE[i].op, SINGLE[i].in, SINGLE[i].in_len, buffer, sizeof buffer, NULL, 0, NULL};
        if (call.op.opcode == RATIO_WRITE && call.op.fd == 0) call.op.fd = pipe_fds[1];
        if (call.op.opcode == RATIO_READ && call.op.fd == 0) call.op.fd = pipe_fds[0];
        int32_t result = 1 << 30, taken = 1 << 30;
        run(d, &call, 1, &result, &taken);
        CHECK(SINGLE[i].name, result, SINGLE[i].want);
        CHECK(SINGLE[i].name, taken, SINGLE[i].taken);
        size_t clean = taken > 0 ? (size_t)taken : 0;
        while (clean < sizeof buffer && buffer[clean] == 0) clean++;
        CHECK("take writes nothing past what arrived", clean, sizeof buffer);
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
        {"unknown opcode", {.opcode = RATIO_OPCODES}, NULL, 0, -RATIO_EINVAL},
        {"timeout needs 16 bytes", {.user = 1, .opcode = RATIO_TIMEOUT}, sixteen, 8, -RATIO_EINVAL},
        {"data too large", {.user = 1, .opcode = RATIO_RECV, .len = RATIO_MAX_DATA + 1}, NULL, 0, -RATIO_EINVAL},
        {"user out of range", {.opcode = RATIO_RECV, .len = 1, .user = RATIO_MAX_HELD}, NULL, 0, -RATIO_EINVAL},
        {"input without bytes", {.user = 1, .opcode = RATIO_SEND}, NULL, 4, -RATIO_EINVAL},
        // reap would swallow its completion as the driver's own notify read.
        {"notify's user", {.opcode = RATIO_NOP, .user = UINT64_MAX}, NULL, 0, -RATIO_EINVAL},
        // The user the kernel sees for an op with data in slot 3.
        {"tagged user", {.opcode = RATIO_NOP, .user = (1ull << 31) | 3}, NULL, 0, -RATIO_EINVAL},
        // User 0 is the runtime's UNWATCHED: its data would hold slot 0 against the op keyed there.
        {"input on user 0", {.opcode = RATIO_TIMEOUT}, sixteen, 16, -RATIO_EINVAL},
        {"output on user 0", {.opcode = RATIO_RECV, .len = 1}, NULL, 0, -RATIO_EINVAL},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        CHECK(rows[i].name, ratio_driver_push(d, &rows[i].op, rows[i].in, rows[i].in_len), rows[i].want);
    }

    // Fill the queue without submitting: it holds at least its entries (8), a full one
    // refuses with EBUSY (a backend may also never fill), and all complete after wait.
    struct ratio_op nop = {.opcode = RATIO_NOP};
    int pushed = 0, r;
    while ((r = ratio_driver_push(d, &nop, NULL, 0)) == 0 && pushed < 4096) pushed++;
    CHECK("queue full gives EBUSY", r == -RATIO_EBUSY || pushed == 4096, 1);
    CHECK("queue holds its entries", pushed >= 8, 1);
    struct ratio_done done[16];
    for (int left = pushed; left > 0;) {
        ratio_driver_wait(d, 1);
        int got = ratio_driver_reap(d, done, 16);
        CHECK("all queued ops complete", got >= 0, 1);
        left -= got > 0 ? got : left;
    }
}

// The driver owns all data: input is copied at push, and nothing is freed before its
// completion is reaped.
static void owns_data(int64_t d) {
    char text[] = "abc";
    struct ratio_op write = {.user = 7, .opcode = RATIO_WRITE, .fd = pipe_fds[1], .offset = -1};
    CHECK("push write", ratio_driver_push(d, &write, (const uint8_t *)text, 3), 0);
    text[0] = 'X'; // after push: must not reach the pipe
    CHECK("take before reap", ratio_driver_take(d, 7, NULL, 0), -RATIO_EBUSY);
    CHECK("second op in the slot", ratio_driver_push(d, &write, (const uint8_t *)text, 3), -RATIO_EEXIST);
    ratio_driver_wait(d, 1);
    struct ratio_done done[4];
    CHECK("write completes", ratio_driver_reap(d, done, 4), 1);
    CHECK("take after reap", ratio_driver_take(d, 7, NULL, 0), 0);
    CHECK("take twice", ratio_driver_take(d, 7, NULL, 0), -RATIO_ENOENT);
    char got[4] = {0};
    CHECK("pipe has the bytes", t_read(pipe_fds[0], got, 3), 3);
    CHECK("bytes as pushed", memcmp(got, "abc", 3), 0);

    // An empty pipe's read stays in flight; cancel it, then the slot frees on take.
    struct call calls[2] = {
        {.op = {.opcode = RATIO_READ, .fd = pipe_fds[0], .len = 1, .offset = -1}},
        {.op = {.opcode = RATIO_CANCEL, .addr = 1}},
    };
    int32_t results[2], taken[2];
    run(d, calls, 2, results, taken);
    CHECK("cancelled read", results[0], -RATIO_ECANCELED);
    CHECK("cancel finds it", results[1], 0);
    CHECK("cancelled read frees on take", taken[0], 0);

    // A NOP with the user of a read in flight: its completion must not let take free
    // the read's buffer while the kernel still holds it. Both orders of push.
    struct ratio_op read = {.user = 5, .opcode = RATIO_READ, .fd = pipe_fds[0], .len = 1, .offset = -1};
    struct ratio_op nop = {.user = 5, .opcode = RATIO_NOP};
    struct ratio_op cancel = {.opcode = RATIO_CANCEL, .addr = 5};
    for (int nop_first = 0; nop_first < 2; nop_first++) {
        if (nop_first) CHECK("push nop", ratio_driver_push(d, &nop, NULL, 0), 0);
        CHECK("push read", ratio_driver_push(d, &read, NULL, 0), 0);
        if (!nop_first) CHECK("push nop", ratio_driver_push(d, &nop, NULL, 0), 0);
        ratio_driver_wait(d, 1);
        CHECK("only the nop completes", ratio_driver_reap(d, done, 4), 1);
        CHECK("nop's user", done[0].user, 5);
        CHECK("take after the nop", ratio_driver_take(d, 5, NULL, 0), -RATIO_EBUSY);
        CHECK("cancel the read by its user", ratio_driver_push(d, &cancel, NULL, 0), 0);
        for (int left = 2; left > 0;) {
            ratio_driver_wait(d, 1);
            int got = ratio_driver_reap(d, done, 4);
            for (int i = 0; i < got; i++) {
                if (done[i].user == 5) CHECK("read cancelled", done[i].result, -RATIO_ECANCELED);
                if (done[i].user == 0) CHECK("cancel finds the read", done[i].result, 0);
            }
            left -= got;
        }
        CHECK("take after the read", ratio_driver_take(d, 5, NULL, 0), 0);
    }
}

// Ops in flight together, pushed in order: UNWATCHED ones (user 0) beside a keyed op in
// slot 0 (generation 1, index 0). A READ reads the pipe. Each completion and each take must
// be its own row's: the UNWATCHED timeout, pushed first, must not hold the read's slot.
static void unwatched_beside_slot_zero(int64_t d) {
    static const struct {
        const char *name;
        struct ratio_op op;
        const void *in;
        size_t in_len;
        int32_t push, result, taken;
    } rows[] = {
        {"unwatched timeout", {.opcode = RATIO_TIMEOUT}, ONE_MS, sizeof ONE_MS, -RATIO_EINVAL, 0, 0},
        {"keyed read in slot 0", {.user = 1ull << 32, .opcode = RATIO_READ, .len = 8, .offset = -1}, NULL, 0, 0, 3, 3},
        {"unwatched nop", {.opcode = RATIO_NOP}, NULL, 0, 0, 0, -RATIO_ENOENT},
        {"keyed timeout in slot 1", {.user = 1ull << 32 | 1, .opcode = RATIO_TIMEOUT}, ONE_MS, sizeof ONE_MS, 0, -RATIO_ETIME, 0},
    };
    enum { N = sizeof rows / sizeof *rows };
    int left = 0;
    for (size_t i = 0; i < N; i++) {
        struct ratio_op op = rows[i].op;
        if (op.opcode == RATIO_READ) op.fd = pipe_fds[0];
        int r = ratio_driver_push(d, &op, rows[i].in, rows[i].in_len);
        CHECK(rows[i].name, r, rows[i].push);
        left += r == 0;
    }
    CHECK("feed the read", t_write(pipe_fds[1], "abc", 3), 3);
    int completed[N] = {0};
    char got[8] = {0};
    while (left > 0) {
        ratio_driver_wait(d, 1);
        struct ratio_done done[8];
        int n = ratio_driver_reap(d, done, 8);
        for (int k = 0; k < n; k++) {
            size_t i = 0;
            while (i < N && (rows[i].push != 0 || rows[i].op.user != done[k].user)) i++;
            CHECK("completion names a pushed row", i < N, 1);
            if (i == N) continue;
            completed[i]++;
            CHECK(rows[i].name, done[k].result, rows[i].result);
            CHECK(rows[i].name, ratio_driver_take(d, done[k].user, (uint8_t *)got, sizeof got), rows[i].taken);
        }
        left -= n;
    }
    for (size_t i = 0; i < N; i++) CHECK(rows[i].name, completed[i], rows[i].push == 0);
    CHECK("read gives its own bytes", memcmp(got, "abc", 3), 0);
}

static void tcp_round_trip(int64_t d) {
    int listener = ratio_tcp_listen(0x7f000001, 0, 16);
    int client = ratio_tcp_socket();
    CHECK("listen", listener >= 0, 1);
    CHECK("socket", client >= 0, 1);
    struct ratio_addr addr;
    CHECK("listener's address", ratio_local_addr(listener, &addr, sizeof addr), 0);
    CHECK("listener's port", addr.port, ratio_local_port(listener));

    struct call accept = {.op = {.opcode = RATIO_ACCEPT, .fd = listener}};
    int32_t results[4], taken[4];
    run(d, &accept, 1, results, taken);
    CHECK("accept with no connection", results[0], -RATIO_EAGAIN);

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
    CHECK("cancelled waiter", raced[9], -RATIO_ECANCELED);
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
    CHECK("recv's arrived bytes taken", taken[1], 5);
    CHECK("recv gives what was sent", memcmp(got, "hello", 5), 0);

    struct call closes[3] = {
        {.op = {.opcode = RATIO_CLOSE, .fd = server}},
        {.op = {.opcode = RATIO_CLOSE, .fd = client}},
        {.op = {.opcode = RATIO_CLOSE, .fd = listener}},
    };
    run(d, closes, 3, results, taken);
    for (int i = 0; i < 3; i++) CHECK("close", results[i], 0);
}

// A CLOSE cuts off the ops in flight on its fd: each completes with -ECANCELED, or with its
// own result if it finished first, on every backend (CONTRACT.md §10). An op that already
// completed completes once, and a CLOSE that fails cuts nothing: a CANCEL (user 3) pushed
// after it still finds the op. A completion the driver keeps for itself ([uring]: the cancel ahead of the CLOSE)
// fails `until`'s check.
static void close_cuts_off(int64_t d) {
    static const struct {
        const char *name;
        struct ratio_op op; // user 1, on a socket
        int ready;          // "hello" waits on the socket before the op starts
        int closes;         // the CLOSE (user 2) names the op's socket, or else fd 9999
        int32_t op_result, close_result;
    } rows[] = {
        {"recv cut off by close", {.user = 1, .opcode = RATIO_RECV, .len = 8}, 0, 1, -RATIO_ECANCELED, 0},
        {"readable cut off by close", {.user = 1, .opcode = RATIO_READABLE}, 0, 1, -RATIO_ECANCELED, 0},
        {"recv done before close", {.user = 1, .opcode = RATIO_RECV, .len = 8}, 1, 1, 5, 0},
        {"failed close cuts nothing", {.user = 1, .opcode = RATIO_RECV, .len = 8}, 0, 0, -RATIO_ECANCELED, -RATIO_EBADF},
        {"recvfrom cut off by close", {.user = 1, .opcode = RATIO_RECVFROM, .len = 8}, 0, 1, -RATIO_ECANCELED, 0},
        {"recvfrom done before close", {.user = 1, .opcode = RATIO_RECVFROM, .len = 8}, 1, 1, 5, 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int pair[2];
        CHECK("socket pair", t_socketpair(pair), 0);
        if (rows[i].ready) CHECK(rows[i].name, t_write(pair[1], "hello", 5), 5);
        struct ratio_op op = rows[i].op, close = {.user = 2, .opcode = RATIO_CLOSE, .fd = rows[i].closes ? pair[0] : 9999};
        struct ratio_op cancel = {.user = 3, .opcode = RATIO_CANCEL, .addr = 1};
        op.fd = pair[0];
        int32_t results[4] = {0, NOT_YET, NOT_YET, rows[i].closes ? 0 : NOT_YET};
        CHECK(rows[i].name, ratio_driver_push(d, &op, NULL, 0), 0);
        if (rows[i].ready) until(d, results, 1, 0, NULL, 0);
        else ratio_driver_wait(d, 0);
        CHECK(rows[i].name, ratio_driver_push(d, &close, NULL, 0), 0);
        // After a failed CLOSE, a CANCEL still finds the op (0, not -ENOENT).
        if (!rows[i].closes) CHECK(rows[i].name, ratio_driver_push(d, &cancel, NULL, 0), 0);
        until(d, results, 3, 0, NULL, 0);
        CHECK(rows[i].name, results[1], rows[i].op_result);
        CHECK(rows[i].name, results[2], rows[i].close_result);
        CHECK(rows[i].name, results[3], 0);
        if (!rows[i].closes) t_close(pair[0]);
        t_close(pair[1]);
    }
}

// An fd number that ratio_close freed and a new socket took: an op on the new socket waits
// and completes with its own bytes. [kqueue]: a cancel that emptied the old fd's list left
// its filter marked armed, and the close dropped the knote; the new op must register again.
// A one-second TIMEOUT (user 2) ends the wait if the op never wakes.
static void reused_fd(int64_t d) {
    int old[2], fresh[2];
    CHECK("socket pair", t_socketpair(old), 0);
    struct ratio_op recv = {.user = 1, .opcode = RATIO_RECV, .fd = old[0], .len = 8};
    struct ratio_op guard = {.user = 2, .opcode = RATIO_TIMEOUT};
    struct ratio_op cancels[2] = {{.user = 3, .opcode = RATIO_CANCEL, .addr = 1}, {.user = 4, .opcode = RATIO_CANCEL, .addr = 2}};
    CHECK("recv on the old socket", ratio_driver_push(d, &recv, NULL, 0), 0);
    ratio_driver_wait(d, 0);
    CHECK("cancel it", ratio_driver_push(d, &cancels[0], NULL, 0), 0);
    int32_t results[5] = {0, NOT_YET, 0, NOT_YET, 0};
    until(d, results, 3, 0, NULL, 0);
    CHECK("old recv cancelled", results[1], -RATIO_ECANCELED);
    int number = old[0];
    CHECK("ratio_close the old socket", ratio_close(old[0]), 0);
    t_close(old[1]);
    CHECK("socket pair", t_socketpair(fresh), 0);
    fresh[0] = t_renumber(fresh[0], number);
    CHECK("new socket", fresh[0] >= 0, 1);

    recv.fd = fresh[0];
    char got[8] = {0};
    CHECK("recv on the new socket", ratio_driver_push(d, &recv, NULL, 0), 0);
    CHECK("guard", ratio_driver_push(d, &guard, (const uint8_t *)ONE_S, sizeof ONE_S), 0);
    ratio_driver_wait(d, 0);
    CHECK("write to the new socket", t_write(fresh[1], "hello", 5), 5);
    for (int u = 1; u <= 4; u++) results[u] = u <= 2 ? NOT_YET : 0;
    until(d, results, 2, 1, got, sizeof got);
    for (int k = 0; k < 2; k++) CHECK("cancel what is left", ratio_driver_push(d, &cancels[k], NULL, 0), 0);
    results[3] = results[4] = NOT_YET;
    until(d, results, 4, 0, got, sizeof got);
    CHECK("recv on a reused number", results[1], 5);
    CHECK("recv gets the new socket's bytes", memcmp(got, "hello", 5), 0);
    t_close(fresh[0]);
    t_close(fresh[1]);
}

// Portable addresses: loopback for each IP family, a temp path for Unix.
static struct ratio_addr address(uint16_t family, const char *tag) {
    struct ratio_addr a = {.family = family};
    static const uint8_t V4[4] = {127, 0, 0, 1}, V6[16] = {[15] = 1};
    if (family == RATIO_AF_INET) memcpy(a.bytes, V4, 4);
    if (family == RATIO_AF_INET6) memcpy(a.bytes, V6, 16);
    if (family == RATIO_AF_UNIX) {
        t_path((char *)a.bytes, sizeof a.bytes, tag);
        a.len = (uint32_t)strlen((const char *)a.bytes);
        t_unlink((const char *)a.bytes);
    }
    return a;
}

static int same_addr(const struct ratio_addr *a, const struct ratio_addr *b) {
    return a->family == b->family && a->port == b->port && a->len == b->len && memcmp(a->bytes, b->bytes, sizeof a->bytes) == 0;
}

// Whether a family is missing on this machine (no ::1, say): its rows are skipped, loudly.
static int missing(const char *name, int r) {
    if (r != -RATIO_EADDRNOTAVAIL && r != -RATIO_EAFNOSUPPORT) return 0;
    fprintf(stderr, "skip %s: %d\n", name, r);
    return 1;
}

// A datagram's bytes followed by its destination, as SENDTO takes them.
static size_t datagram(uint8_t *out, const char *bytes, size_t n, const struct ratio_addr *to) {
    memcpy(out, bytes, n);
    memcpy(out + n, to, sizeof *to);
    return n + sizeof *to;
}

// SENDTO on a connected datagram socket is the backend's (CONTRACT.md §8): the BSDs
// refuse it, Linux and Windows send to the address given.
#if defined(__APPLE__) || defined(__FreeBSD__)
#define CONNECTED_SENDTO(sent) (-RATIO_EISCONN)
#else
#define CONNECTED_SENDTO(sent) (sent)
#endif

// Datagram sockets of each family: two bound sockets, `a` sending to `b`. The rows run in
// order on each family: datagram boundaries, a zero-length datagram, truncation, the
// sender's address, a connected socket's SEND and SENDTO, and a RECVFROM cancelled with nothing to
// receive. Windows has no Unix datagrams: binding one gives -EAFNOSUPPORT.
static void datagrams(int64_t d) {
    static const struct {
        const char *name;
        uint16_t family;
        int windows; // what binding gives on Windows: 0 (a socket) or an error
    } families[] = {
        {"udp", RATIO_AF_INET, 0},
        {"udp6", RATIO_AF_INET6, 0},
        {"unix datagram", RATIO_AF_UNIX, -RATIO_EAFNOSUPPORT},
    };
    enum to { TO_B, CONNECTED, RECV_B, DGRAM_B, LENT_DGRAM_B };
    static const struct {
        const char *name;
        enum to to;       // TO_B: SENDTO a→b; CONNECTED: SEND on a, connected to b; RECV_B: RECVFROM on b;
                          // DGRAM_B: RECV_DGRAM on b, which names no sender; LENT_DGRAM_B: the same
                          // into a lent buffer, its flags from take_buf_msg
        const char *bytes; // what a sends
        size_t len;       // the bytes sent, or RECVFROM's len
        int32_t result;   // the op's result, and take's
        uint32_t flags;   // RECVFROM's or RECV_DGRAM's msg flags
    } rows[] = {
        {"first of two datagrams", TO_B, "hello", 5, 5, 0},
        {"second of two datagrams", TO_B, "abc", 3, 3, 0},
        {"a datagram's boundary: the first alone", RECV_B, "hello", 16, 5, 0},
        {"a datagram's boundary: then the second", RECV_B, "abc", 16, 3, 0},
        {"zero-length datagram", TO_B, "", 0, 0, 0},
        {"zero-length datagram arrives", RECV_B, "", 16, 0, 0},
        {"long datagram", TO_B, "0123456789", 10, 10, 0},
        {"truncated: its head, flagged", RECV_B, "0123", 4, 4, RATIO_MSG_TRUNC},
        {"send on a connected socket", CONNECTED, "ping", 4, 4, 0},
        {"its datagram arrives", RECV_B, "ping", 16, 4, 0},
        {"sendto on a connected socket", TO_B, "pong", 4, CONNECTED_SENDTO(4), 0},
        {"sendto's datagram arrives", RECV_B, "pong", 16, CONNECTED_SENDTO(4), 0},
        {"send for recv_dgram", CONNECTED, "hello world", 11, 11, 0},
        {"recv_dgram: a whole datagram", DGRAM_B, "hello world", 16, 11, 0},
        {"send a long one", CONNECTED, "0123456789", 10, 10, 0},
        {"recv_dgram: cut, and flagged", DGRAM_B, "0123", 4, 4, RATIO_MSG_TRUNC},
        {"send an empty one", CONNECTED, "", 0, 0, 0},
        {"recv_dgram: zero-length", DGRAM_B, "", 16, 0, 0},
        {"send for a lent recv_dgram", CONNECTED, "hello world", 11, 11, 0},
        {"lent recv_dgram: a whole datagram", LENT_DGRAM_B, "hello world", 16, 11, 0},
        {"send a long one to a lent buffer", CONNECTED, "0123456789", 10, 10, 0},
        {"lent recv_dgram: cut, and take_buf_msg flags it", LENT_DGRAM_B, "0123", 4, 4, RATIO_MSG_TRUNC},
    };
    for (size_t f = 0; f < sizeof families / sizeof *families; f++) {
        struct ratio_addr at[2] = {address(families[f].family, "dgram-a"), address(families[f].family, "dgram-b")};
        int fds[2];
        for (int k = 0; k < 2; k++) fds[k] = ratio_bind_datagram(&at[k], sizeof at[k]);
#ifdef _WIN32
        CHECK(families[f].name, fds[0] < 0 ? fds[0] : 0, families[f].windows);
        if (families[f].windows) continue;
#endif
        if (missing(families[f].name, fds[0])) continue;
        CHECK(families[f].name, fds[0] >= 0 && fds[1] >= 0, 1);
        for (int k = 0; k < 2; k++) CHECK("bound address", ratio_local_addr(fds[k], &at[k], sizeof at[k]), 0);
        for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
            int receives = rows[i].to == RECV_B || rows[i].to == DGRAM_B || rows[i].to == LENT_DGRAM_B;
            if (receives && rows[i].result < 0) continue; // nothing was sent
            uint8_t in[256], out[32] = {0};
            struct ratio_msg msg;
            memset(&msg, 0xff, sizeof msg);
            struct call call = {.op = {.fd = fds[receives]}, .out = out, .out_len = sizeof out, .msg = &msg, .lent = rows[i].to == LENT_DGRAM_B};
            if (receives) {
                call.op.opcode = rows[i].to == RECV_B ? RATIO_RECVFROM : RATIO_RECV_DGRAM;
                call.op.len = rows[i].len;
            } else if (rows[i].to == TO_B) {
                call.op.opcode = RATIO_SENDTO;
                call.in = in;
                call.in_len = datagram(in, rows[i].bytes, rows[i].len, &at[1]);
            } else {
                // Rows after this one run on a connected socket.
                CHECK("connect a datagram socket", ratio_connect_datagram(fds[0], &at[1], sizeof at[1]), 0);
                call.op.opcode = RATIO_SEND;
                call.in = rows[i].bytes;
                call.in_len = rows[i].len;
            }
            int32_t result = 1 << 30, taken = 1 << 30;
            run(d, &call, 1, &result, &taken);
            char name[96];
            snprintf(name, sizeof name, "%s, %s", families[f].name, rows[i].name);
            CHECK(name, result, rows[i].result);
            CHECK(name, taken, receives ? rows[i].result : 0);
            // take_msg writes a msg for a RECVFROM or RECV_DGRAM only.
            CHECK(name, msg.flags, receives ? rows[i].flags : UINT32_MAX);
            if (!receives) continue;
            CHECK(name, memcmp(out, rows[i].bytes, strlen(rows[i].bytes)), 0);
            CHECK(name, out[strlen(rows[i].bytes)], 0);
            if (rows[i].to == RECV_B) CHECK("the sender's address", same_addr(&msg.from, &at[0]), 1);
            else CHECK("recv_dgram names no sender", msg.from.family, RATIO_AF_NONE);
        }
        // Nothing to receive: the RECVFROM waits until cancelled, then gives no sender.
        struct ratio_msg msg;
        struct call cancel[2] = {
            {.op = {.opcode = RATIO_RECVFROM, .fd = fds[1], .len = 8}, .msg = &msg},
            {.op = {.opcode = RATIO_CANCEL, .addr = 1}},
        };
        int32_t results[2], taken[2];
        run(d, cancel, 2, results, taken);
        CHECK("cancelled recvfrom", results[0], -RATIO_ECANCELED);
        CHECK("cancel finds the recvfrom", results[1], 0);
        CHECK("a cancelled recvfrom names no sender", msg.from.family, RATIO_AF_NONE);
        for (int k = 0; k < 2; k++) CHECK("close a datagram socket", ratio_close(fds[k]), 0);
        for (int k = 0; k < 2; k++) if (at[k].family == RATIO_AF_UNIX) t_unlink((const char *)at[k].bytes);
    }
}

// What each OS can do with a datagram's metadata (CONTRACT.md §8, "Datagram metadata"): GSO
// and GRO on Linux alone; the TOS and the local address everywhere but Windows, whose SENDMSG
// and RECVMSG carry none. A send the OS can't make is refused at push.
#ifdef __linux__
#define GSO(ok) (ok)
#else
#define GSO(ok) (-RATIO_EOPNOTSUPP)
#endif
#ifdef _WIN32
#define META(ok) (-RATIO_EOPNOTSUPP)
#else
#define META(ok) (ok)
#endif
// FreeBSD takes an IPv4 source address only on a socket bound to the wildcard address; these are
// bound to loopback, so its op fails (ip(4), IP_SENDSRCADDR).
#ifdef __FreeBSD__
#define SOURCE4(ok) (-RATIO_EINVAL)
#else
#define SOURCE4(ok) (ok)
#endif

// SENDMSG and RECVMSG on UDP and UDP over IPv6: two bound sockets, `a` sending to `b`. The rows
// run in order on each family: options set on b, sends with their metadata and what b's
// RECVMSG gets of each, GSO without GRO and with it, truncation, a connected socket. Then
// four receives and four sends in one wait, and a RECVMSG cancelled with nothing to receive.
static void datagram_meta(int64_t d) {
    enum act { OPT, SEND, RECV, CONNECT };
    static const struct {
        const char *name;
        enum act act;
        uint32_t option;   // OPT: the option set to 1 on b
        const char *bytes; // SEND: what a sends; RECV: what b gets
        size_t len;        // SEND: its length; RECV: the op's len
        uint32_t segment;  // SEND: the GSO segment; RECV: the GRO segment b gets
        uint32_t tos;      // SEND: the TOS sent; RECV: the TOS b gets, with RATIO_OPT_RECV_TOS on
        int source;        // SEND: from a's own address
        int32_t result;    // OPT: set_option's; SEND: push's if negative, else the op's; RECV: the
                           // op's, the row skipped if negative (nothing was sent)
        uint32_t flags;    // RECV: the dgram's flags
    } rows[] = {
        {"recv_tos on", OPT, RATIO_OPT_RECV_TOS, NULL, 0, 0, 0, 0, META(0), 0},
        {"pktinfo on", OPT, RATIO_OPT_PKTINFO, NULL, 0, 0, 0, 0, META(0), 0},
        {"a plain datagram", SEND, 0, "hello", 5, 0, 0, 0, 5, 0},
        {"arrives with its sender and local address", RECV, 0, "hello", 64, 0, 0, 0, 5, 0},
        {"a datagram with ECT(0)", SEND, 0, "ecn", 3, 0, 2, 0, META(3), 0},
        {"arrives with its TOS", RECV, 0, "ecn", 64, 0, 2, 0, META(3), 0},
        {"a datagram from a source address", SEND, 0, "src", 3, 0, 0, 1, META(3), 0},
        {"arrives from it", RECV, 0, "src", 64, 0, 0, 0, META(3), 0},
        {"one datagram, within its segment", SEND, 0, "whole", 5, 8, 0, 0, 5, 0},
        {"arrives whole", RECV, 0, "whole", 64, 0, 0, 0, 5, 0},
        {"GSO: four datagrams in one send", SEND, 0, "aaaabbbbccccdd", 14, 4, 0, 0, GSO(14), 0},
        {"without GRO: the first alone", RECV, 0, "aaaa", 64, 0, 0, 0, GSO(4), 0},
        {"the second", RECV, 0, "bbbb", 64, 0, 0, 0, GSO(4), 0},
        {"the third", RECV, 0, "cccc", 64, 0, 0, 0, GSO(4), 0},
        {"the short last", RECV, 0, "dd", 64, 0, 0, 0, GSO(2), 0},
        {"gro on", OPT, RATIO_OPT_GRO, NULL, 0, 0, 0, 0, GSO(0), 0},
        {"GSO again", SEND, 0, "aaaabbbbccccdd", 14, 4, 0, 0, GSO(14), 0},
        {"with GRO: one buffer and its segment", RECV, 0, "aaaabbbbccccdd", 64, 4, 0, 0, GSO(14), 0},
        {"a long datagram", SEND, 0, "0123456789", 10, 0, 0, 0, 10, 0},
        {"cut, and flagged", RECV, 0, "0123", 4, 0, 0, 0, 4, RATIO_MSG_TRUNC},
        {"connect a to b", CONNECT, 0, NULL, 0, 0, 0, 0, 0, 0},
        {"to the connected peer, named by none", SEND, 0, "peer", 4, 0, 0, 0, 4, 0},
        {"arrives", RECV, 0, "peer", 64, 0, 0, 0, 4, 0},
    };
    static const struct {
        const char *name;
        uint16_t family;
    } families[] = {{"udp", RATIO_AF_INET}, {"udp6", RATIO_AF_INET6}};
    static const uint8_t ZERO[RATIO_PATH_MAX];
    for (size_t f = 0; f < sizeof families / sizeof *families; f++) {
        struct ratio_addr at[2] = {address(families[f].family, NULL), address(families[f].family, NULL)};
        int fds[2];
        for (int k = 0; k < 2; k++) fds[k] = ratio_bind_datagram(&at[k], sizeof at[k]);
        if (missing(families[f].name, fds[0])) continue;
        for (int k = 0; k < 2; k++) CHECK("bound address", ratio_local_addr(fds[k], &at[k], sizeof at[k]), 0);
        int on[RATIO_OPT_SNDBUF + 1] = {0}, connected = 0, sent = 0;
        for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
            char name[96];
            snprintf(name, sizeof name, "%s, %s", families[f].name, rows[i].name);
            int receives = rows[i].act == RECV;
            if (rows[i].act == OPT) {
                int r = ratio_set_option(fds[1], rows[i].option, 1);
                CHECK(name, r, rows[i].result);
                on[rows[i].option] = r == 0;
                continue;
            }
            if (rows[i].act == CONNECT) {
                CHECK(name, ratio_connect_datagram(fds[0], &at[1], sizeof at[1]), 0);
                connected = 1;
                continue;
            }
            // A receive waits for what its send sent: none if that send failed (and was reported).
            if (receives && (rows[i].result < 0 || !sent)) continue;
            uint8_t in[64 + sizeof(struct ratio_dgram)], out[64] = {0};
            struct ratio_dgram meta = {.peer = at[1], .segment = rows[i].segment, .tos = rows[i].tos}, got;
            if (connected) meta.peer.family = RATIO_AF_NONE;
            if (rows[i].source) meta.local = at[0];
            if (!receives) memcpy(in, rows[i].bytes, rows[i].len);
            if (!receives) memcpy(in + rows[i].len, &meta, sizeof meta);
            memset(&got, 0xff, sizeof got);
            struct call call = {.op = {.fd = fds[receives], .opcode = receives ? RATIO_RECVMSG : RATIO_SENDMSG, .len = rows[i].len},
                                .in = receives ? NULL : in, .in_len = receives ? 0 : rows[i].len + sizeof meta,
                                .out = out, .out_len = sizeof out, .dgram = &got};
            if (!receives && rows[i].result < 0) {
                struct ratio_op op = {.user = 1, .opcode = RATIO_SENDMSG, .fd = fds[0]};
                CHECK(name, ratio_driver_push(d, &op, call.in, call.in_len), rows[i].result);
                continue;
            }
            int32_t result = 1 << 30, taken = 1 << 30;
            run(d, &call, 1, &result, &taken);
            CHECK(name, result, rows[i].source && families[f].family == RATIO_AF_INET ? SOURCE4(rows[i].result) : rows[i].result);
            sent = !receives ? result >= 0 : sent;
            if (!receives) continue;
            CHECK(name, taken, rows[i].result);
            CHECK(name, memcmp(out, rows[i].bytes, strlen(rows[i].bytes)), 0);
            CHECK(name, got.flags, rows[i].flags);
            CHECK(name, got.segment, rows[i].segment);
            CHECK(name, same_addr(&got.peer, &at[0]), 1);
            CHECK(name, got.tos, on[RATIO_OPT_RECV_TOS] ? rows[i].tos : 0);
            // The local address: b's own (with no port), and on Linux the interface it came in on.
            CHECK(name, got.local.family, on[RATIO_OPT_PKTINFO] ? families[f].family : RATIO_AF_NONE);
            CHECK(name, memcmp(got.local.bytes, on[RATIO_OPT_PKTINFO] ? at[1].bytes : ZERO, sizeof ZERO), 0);
#ifdef __linux__
            CHECK(name, got.ifindex != 0, 1);
#endif
        }
        // Four receives, then four sends, pushed together: the receives wait, then each gets one
        // datagram, whole ([epoll] one recvmmsg once the socket is readable, one sendmmsg).
        enum { N = 4 }; // 2N fill the driver's queue of 8
        struct call calls[2 * N];
        uint8_t ins[N][4 + sizeof(struct ratio_dgram)], outs[N][8];
        // a is connected to b by now: named none, as the BSDs refuse a named peer (-EISCONN).
        struct ratio_dgram metas[N], meta = {.peer = {.family = RATIO_AF_NONE}};
        int32_t results[2 * N], taken[2 * N];
        for (int k = 0; k < N; k++) {
            memcpy(ins[k], "dg", 2);
            ins[k][2] = (uint8_t)('0' + k);
            ins[k][3] = '!';
            memcpy(ins[k] + 4, &meta, sizeof meta);
            calls[k] = (struct call){.op = {.opcode = RATIO_RECVMSG, .fd = fds[1], .len = 8}, .out = outs[k], .out_len = 8, .dgram = &metas[k]};
            calls[N + k] = (struct call){.op = {.opcode = RATIO_SENDMSG, .fd = fds[0]}, .in = ins[k], .in_len = sizeof ins[k]};
        }
        run(d, calls, 2 * N, results, taken);
        unsigned seen = 0;
        for (int k = 0; k < N; k++) {
            CHECK("a batch of sends", results[N + k], 4);
            CHECK("a batch of receives", results[k], 4);
            CHECK("a batch of receives", memcmp(outs[k], "dg", 2) == 0 && outs[k][3] == '!' && outs[k][2] >= '0' && outs[k][2] < '0' + N, 1);
            CHECK("a batch of receives: the sender", same_addr(&metas[k].peer, &at[0]), 1);
            seen |= 1u << (outs[k][2] - '0');
        }
        CHECK("a batch of receives: each once", seen, (1u << N) - 1);
        // Nothing to receive: the RECVMSG waits until cancelled, then gives no metadata.
        struct ratio_dgram none;
        memset(&none, 0xff, sizeof none);
        struct call cancel[2] = {
            {.op = {.opcode = RATIO_RECVMSG, .fd = fds[1], .len = 8}, .dgram = &none},
            {.op = {.opcode = RATIO_CANCEL, .addr = 1}},
        };
        run(d, cancel, 2, results, taken);
        CHECK("cancelled recvmsg", results[0], -RATIO_ECANCELED);
        CHECK("cancelled recvmsg: all zero", memcmp(&none, &(struct ratio_dgram){0}, sizeof none), 0);
        for (int k = 0; k < 2; k++) CHECK("close a datagram socket", ratio_close(fds[k]), 0);
    }
    // Refused: at push, before any socket; options on what can't take them.
    static uint8_t big[70000 + sizeof(struct ratio_dgram)];
    static const struct {
        const char *name;
        struct ratio_dgram meta;
        size_t payload;
        int want;
    } bad[] = {
        {"sendmsg to an unknown family", {.peer = {.family = 99}}, 3, -RATIO_EAFNOSUPPORT},
        {"sendmsg from a Unix address", {.peer = {.family = RATIO_AF_INET}, .local = {.family = RATIO_AF_UNIX}}, 3, META(-RATIO_EINVAL)},
        {"sendmsg with a TOS above a byte", {.peer = {.family = RATIO_AF_INET}, .tos = 256}, 3, META(-RATIO_EINVAL)},
        {"sendmsg with a GSO segment above 65535", {.peer = {.family = RATIO_AF_INET}, .segment = 65536}, 70000, GSO(-RATIO_EINVAL)},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        memcpy(big + bad[i].payload, &bad[i].meta, sizeof bad[i].meta);
        struct ratio_op op = {.user = 1, .opcode = RATIO_SENDMSG, .fd = pipe_fds[1]};
        CHECK(bad[i].name, ratio_driver_push(d, &op, big, bad[i].payload + sizeof bad[i].meta), bad[i].want);
    }
    struct ratio_op op = {.user = 1, .opcode = RATIO_SENDMSG, .fd = pipe_fds[1]};
    CHECK("sendmsg with no room for its metadata", ratio_driver_push(d, &op, big, sizeof(struct ratio_dgram) - 1), -RATIO_EINVAL);
    op = (struct ratio_op){.user = 1, .opcode = RATIO_RECVMSG, .len = RATIO_MAX_DATAGRAM_MSG + 1};
    CHECK("recvmsg too large", ratio_driver_push(d, &op, NULL, 0), -RATIO_EINVAL);
    CHECK("no option 0", ratio_set_option(pipe_fds[1], 0, 1), -RATIO_EINVAL);
    CHECK("no option past the last", ratio_set_option(pipe_fds[1], RATIO_OPT_INCOMING_CPU + 1, 1), -RATIO_EINVAL);
    CHECK("an option on a pipe", ratio_set_option(pipe_fds[1], RATIO_OPT_RCVBUF, 1 << 16), -RATIO_ENOTSOCK);
}

// ACCEPT once the listener is readable, as CONTRACT.md §8 asks: ACCEPT never waits, and a
// client's CONNECT can end before the listener holds the connection (FreeBSD's loopback
// hands the client's last ACK to the listener later, so an ACCEPT at once gave -EAGAIN).
static int accepted(int64_t d, int listener) {
    struct call steps[2] = {{.op = {.opcode = RATIO_READABLE, .fd = listener}}, {.op = {.opcode = RATIO_ACCEPT, .fd = listener}}};
    int32_t results[1], taken[1];
    for (int k = 0; k < 2; k++) run(d, &steps[k], 1, results, taken);
    return results[0];
}

// Stream sockets of each family: listen, CONNECT, ACCEPT, a round trip, and the addresses.
static void streams(int64_t d) {
    static const struct {
        const char *name;
        uint16_t family;
    } families[] = {{"tcp", RATIO_AF_INET}, {"tcp6", RATIO_AF_INET6}, {"unix stream", RATIO_AF_UNIX}};
    for (size_t f = 0; f < sizeof families / sizeof *families; f++) {
        const char *name = families[f].name;
        struct ratio_addr at = address(families[f].family, "stream");
        int listener = ratio_listen(&at, sizeof at, 16);
        if (missing(name, listener)) continue;
        CHECK(name, listener >= 0, 1);
        CHECK(name, ratio_local_addr(listener, &at, sizeof at), 0);
        CHECK(name, at.family, families[f].family);
        int client = ratio_socket(families[f].family);
        CHECK(name, client >= 0, 1);
        struct call connect = {.op = {.opcode = RATIO_CONNECT, .fd = client}, .in = &at, .in_len = sizeof at};
        int32_t results[2], taken[2];
        run(d, &connect, 1, results, taken);
        CHECK(name, results[0], 0);
        int server = accepted(d, listener);
        CHECK(name, server >= 0, 1);
        char got[8] = {0};
        struct call io[2] = {
            {.op = {.opcode = RATIO_SEND, .fd = client}, .in = "hello", .in_len = 5},
            {.op = {.opcode = RATIO_RECV, .fd = server, .len = sizeof got}, .out = got, .out_len = sizeof got},
        };
        run(d, io, 2, results, taken);
        CHECK(name, results[1], 5);
        CHECK(name, memcmp(got, "hello", 5), 0);
        int fds[3] = {server, client, listener};
        for (int k = 0; k < 3; k++) CHECK(name, ratio_close(fds[k]), 0);
        if (at.family == RATIO_AF_UNIX) t_unlink((const char *)at.bytes);
    }
}

// Shared listeners (2.6): two on one TCP port, each taking connections, where the OS
// balances (Linux, FreeBSD); -EOPNOTSUPP elsewhere, and for a Unix path everywhere.
#if defined(__linux__) || defined(__FreeBSD__)
#define SHARES 1
#else
#define SHARES 0
#endif
#ifdef __linux__
#define INCOMING 0
#else
#define INCOMING (-RATIO_EOPNOTSUPP)
#endif
static void shared_listeners(int64_t d) {
    struct ratio_addr at = address(RATIO_AF_INET, "shared");
    int first = ratio_listen_shared(&at, sizeof at, 64);
    if (!SHARES) {
        CHECK("shared: none where the OS doesn't balance", first, -RATIO_EOPNOTSUPP);
        return;
    }
    CHECK("shared: the first", first >= 0, 1);
    CHECK("shared: its port", ratio_local_addr(first, &at, sizeof at), 0);
    int second = ratio_listen_shared(&at, sizeof at, 64);
    CHECK("shared: a second on the same port", second >= 0, 1);
    CHECK("shared: a plain listener can't join", ratio_listen(&at, sizeof at, 16), -RATIO_EADDRINUSE);
    CHECK("shared: the incoming CPU", ratio_set_option(first, RATIO_OPT_INCOMING_CPU, 0), INCOMING);
    // And none again (-1): on Linux 6.1+ a listener whose CPU is the connecting one's takes every
    // connection, so a test thread on CPU 0 would leave the second with none below.
    CHECK("shared: no incoming CPU", ratio_set_option(first, RATIO_OPT_INCOMING_CPU, -1), INCOMING);
    struct ratio_addr path = address(RATIO_AF_UNIX, "shared");
    CHECK("shared: no Unix path", ratio_listen_shared(&path, sizeof path, 16), -RATIO_EOPNOTSUPP);
    // The kernel picks a listener by the connection's hash: 32 connections reach both.
    int clients[32], took[2] = {0, 0}, listeners[2] = {first, second};
    for (int k = 0; k < 32; k++) {
        clients[k] = ratio_socket(RATIO_AF_INET);
        struct call connect = {.op = {.opcode = RATIO_CONNECT, .fd = clients[k]}, .in = &at, .in_len = sizeof at};
        int32_t result, taken;
        run(d, &connect, 1, &result, &taken);
        CHECK("shared: connect", result, 0);
    }
    // ACCEPT never waits, and a connection may reach its listener after CONNECT ends (FreeBSD).
    for (int round = 0; took[0] + took[1] < 32 && round < 100000; round++) {
        struct call accept = {.op = {.opcode = RATIO_ACCEPT, .fd = listeners[round % 2]}};
        int32_t result, taken;
        run(d, &accept, 1, &result, &taken);
        if (result < 0) continue;
        took[round % 2]++;
        ratio_close(result);
    }
    CHECK("shared: every connection accepted once", took[0] + took[1], 32);
    CHECK("shared: both listeners took some", took[0] > 0 && took[1] > 0, 1);
    for (int k = 0; k < 32; k++) ratio_close(clients[k]);
    CHECK("shared: close", ratio_close(first) | ratio_close(second), 0);
}

// Pinning (2.6), on a thread of its own so the rest keep every CPU: the first allowed CPU,
// then all from it, then one past the mask.
static void *pin_rows(void *arg) {
    int *got = arg;
    got[0] = ratio_pin_thread(0, 1);
    got[1] = ratio_pin_thread(0, 0);
    got[2] = ratio_pin_thread(1u << 20, 1);
    return NULL;
}

static void pinning(void) {
    int got[3];
    pthread_t thread;
    pthread_create(&thread, NULL, pin_rows, got);
    pthread_join(thread, NULL);
#ifdef __linux__
    CHECK("pin: one CPU", got[0] >= 0, 1);
    CHECK("pin: from the first on", got[1], got[0]);
    CHECK("pin: past the mask", got[2], -RATIO_EINVAL);
#else
    for (int k = 0; k < 3; k++) CHECK("pin: none here", got[k], -RATIO_EOPNOTSUPP);
#endif
}

// A Unix CONNECT to a listener that doesn't accept yet never stalls the driver: a TIMEOUT
// pushed after it completes meanwhile. The backlog is 0, so the second client finds it
// full: Linux's connect waits for an ACCEPT, the BSDs refuse it, Windows does either. Once
// the timer fires, ACCEPTs run until the connect ends.
static void pending_connect(int64_t d) {
    struct ratio_addr at = address(RATIO_AF_UNIX, "pending");
    int listener = ratio_listen(&at, sizeof at, 0);
    if (missing("pending connect", listener)) return;
    CHECK("pending connect: listen", listener >= 0, 1);
    int clients[2] = {ratio_socket(RATIO_AF_UNIX), ratio_socket(RATIO_AF_UNIX)};
    struct call first = {.op = {.opcode = RATIO_CONNECT, .fd = clients[0]}, .in = &at, .in_len = sizeof at};
    int32_t result, taken;
    run(d, &first, 1, &result, &taken);
    CHECK("pending connect: the first fits", result, 0);
    // results[user]: 1 the second CONNECT, 2 the TIMEOUT, 3 the ACCEPT (none in flight yet).
    int32_t results[4] = {0, NOT_YET, NOT_YET, -RATIO_EAGAIN};
    struct ratio_op ops[2] = {{.user = 1, .opcode = RATIO_CONNECT, .fd = clients[1]}, {.user = 2, .opcode = RATIO_TIMEOUT}};
    CHECK("pending connect: push", ratio_driver_push(d, &ops[0], (const uint8_t *)&at, sizeof at), 0);
    CHECK("pending connect: push the timer", ratio_driver_push(d, &ops[1], (const uint8_t *)ONE_MS, sizeof ONE_MS), 0);
    int rounds = 0;
    for (; (results[1] == NOT_YET || results[2] == NOT_YET || results[3] == NOT_YET) && rounds < 100000; rounds++) {
        if (results[2] != NOT_YET && results[3] != NOT_YET && results[1] == NOT_YET) {
            if (results[3] >= 0) CHECK("pending connect: close the accepted", ratio_close(results[3]), 0);
            results[3] = NOT_YET;
            struct ratio_op accept = {.user = 3, .opcode = RATIO_ACCEPT, .fd = listener};
            CHECK("pending connect: push accept", ratio_driver_push(d, &accept, NULL, 0), 0);
        }
        ratio_driver_wait(d, 1);
        struct ratio_done done[8];
        int got = ratio_driver_reap(d, done, 8);
        for (int k = 0; k < got; k++) {
            results[done[k].user] = done[k].result;
            ratio_driver_take(d, done[k].user, NULL, 0);
        }
    }
    CHECK("pending connect: ends", rounds < 100000, 1);
    CHECK("pending connect: the timer fires meanwhile", results[2], -RATIO_ETIME);
    CHECK("pending connect: connected or refused", results[1] == 0 || results[1] == -RATIO_ECONNREFUSED, 1);
    if (results[3] >= 0) CHECK("pending connect: close the accepted", ratio_close(results[3]), 0);
    int fds[3] = {clients[0], clients[1], listener};
    for (int k = 0; k < 3; k++) CHECK("pending connect: close", ratio_close(fds[k]), 0);
    t_unlink((const char *)at.bytes);
}

// Addresses push and the helpers refuse, before any socket or op.
static void bad_addresses(int64_t d) {
    struct ratio_addr none = {.family = RATIO_AF_NONE}, alien = {.family = 99}, long_path = {.family = RATIO_AF_UNIX, .len = 200};
    uint8_t in[256];
    struct {
        const char *name;
        uint32_t opcode;
        const struct ratio_addr *to;
        size_t len; // the data's length: the address's, or a payload's and the address's
        int want;
    } rows[] = {
        {"connect to no family", RATIO_CONNECT, &none, sizeof none, -RATIO_EAFNOSUPPORT},
        {"connect to an unknown family", RATIO_CONNECT, &alien, sizeof alien, -RATIO_EAFNOSUPPORT},
        {"connect to a path too long", RATIO_CONNECT, &long_path, sizeof long_path, -RATIO_EINVAL},
        {"connect to a short address", RATIO_CONNECT, &alien, 16, -RATIO_EINVAL},
        {"sendto an unknown family", RATIO_SENDTO, &alien, 3 + sizeof alien, -RATIO_EAFNOSUPPORT},
        {"sendto with no room for an address", RATIO_SENDTO, &alien, sizeof alien - 1, -RATIO_EINVAL},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        size_t payload = rows[i].len >= sizeof(struct ratio_addr) ? rows[i].len - sizeof(struct ratio_addr) : 0;
        memset(in, 'x', sizeof in);
        memcpy(in + payload, rows[i].to, rows[i].len - payload < sizeof *rows[i].to ? rows[i].len - payload : sizeof *rows[i].to);
        struct ratio_op op = {.user = 1, .opcode = rows[i].opcode, .fd = pipe_fds[1]};
        CHECK(rows[i].name, ratio_driver_push(d, &op, in, rows[i].len), rows[i].want);
    }
    CHECK("recvfrom too large", ratio_driver_push(d, &(struct ratio_op){.user = 1, .opcode = RATIO_RECVFROM, .len = RATIO_MAX_DATAGRAM + 1}, NULL, 0), -RATIO_EINVAL);
    CHECK("bind an unknown family", ratio_bind_datagram(&alien, sizeof alien), -RATIO_EAFNOSUPPORT);
    CHECK("listen on an unknown family", ratio_listen(&alien, sizeof alien, 1), -RATIO_EAFNOSUPPORT);
    CHECK("a socket of an unknown family", ratio_socket(99), -RATIO_EAFNOSUPPORT);
    CHECK("bind a short address", ratio_bind_datagram(&alien, 16), -RATIO_EINVAL);
}

// Lent buffers (CONTRACT.md §6, "Lent buffers"): one walk through every transition, the
// refused ones included, in order. Buffer A goes Free → Lent → InFlight → Reaped → Lent, sends
// and then receives in place, and is freed; C takes A's entry and must never answer to A's id;
// D is a copying READ's buffer, lent out by take_buf; OTHER is another driver's. WRITEs and
// READs go through the pipe; FEED writes `text` to it.
static void lent_buffers(int64_t d) {
    enum call { ALLOC, FREE, PUSH_BUF, PUSH, FEED, REAP, TAKE_BUF, TAKE };
    enum buf { A, C, D, OTHER, NO_ID, BUFS };
    static const struct {
        const char *name;
        enum call call;
        enum buf buf;
        struct ratio_op op; // PUSH_BUF, PUSH, REAP, TAKE_BUF, TAKE: user 1 but where named
        size_t len;         // ALLOC: the size; PUSH_BUF: the bytes
        const char *text;   // ALLOC: written in; FEED: written to the pipe; TAKE_BUF: what the buffer holds
        int want;           // the call's result; REAP: the op's
    } rows[] = {
        {"alloc", ALLOC, A, {0}, 8, "hello", 0},
        {"push a lent write", PUSH_BUF, A, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, 0},
        {"free an id in flight", FREE, A, {0}, 0, NULL, -RATIO_EBUSY},
        {"push an id in flight", PUSH_BUF, A, {.user = 2, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, -RATIO_EBUSY},
        {"take_buf before reap", TAKE_BUF, A, {.user = 1}, 0, NULL, -RATIO_EBUSY},
        {"the lent write completes", REAP, A, {.user = 1}, 0, NULL, 5},
        {"take_buf gives it back, as it was", TAKE_BUF, A, {.user = 1}, 0, "hello", 0},
        {"take_buf twice", TAKE_BUF, A, {.user = 1}, 0, NULL, -RATIO_ENOENT},
        {"push a lent read", PUSH_BUF, A, {.user = 1, .opcode = RATIO_READ, .offset = -1}, 8, NULL, 0},
        {"the lent read completes", REAP, A, {.user = 1}, 0, NULL, 5},
        {"take_buf gives the bytes in place", TAKE_BUF, A, {.user = 1}, 0, "hello", 5},
        {"push more than the buffer", PUSH_BUF, A, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 9, NULL, -RATIO_EINVAL},
        {"push_buf an op with an address", PUSH_BUF, A, {.user = 1, .opcode = RATIO_CONNECT}, 8, NULL, -RATIO_EINVAL},
        {"push_buf id 0", PUSH_BUF, NO_ID, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, -RATIO_ENOENT},
        {"push another driver's id", PUSH_BUF, OTHER, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, -RATIO_ENOENT},
        {"free another driver's id", FREE, OTHER, {0}, 0, NULL, -RATIO_ENOENT},
        {"free", FREE, A, {0}, 0, NULL, 0},
        {"free twice", FREE, A, {0}, 0, NULL, -RATIO_ENOENT},
        {"push a freed id", PUSH_BUF, A, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, -RATIO_ENOENT},
        {"a new buffer on the freed entry", ALLOC, C, {0}, 8, "world", 0},
        {"the old id stays dead", PUSH_BUF, A, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, -RATIO_ENOENT},
        {"push the new one", PUSH_BUF, C, {.user = 1, .opcode = RATIO_WRITE, .offset = -1}, 5, NULL, 0},
        {"it completes", REAP, C, {.user = 1}, 0, NULL, 5},
        {"take copies, and lends it back", TAKE, C, {.user = 1}, 0, NULL, 0},
        {"push it to read", PUSH_BUF, C, {.user = 1, .opcode = RATIO_READ, .offset = -1}, 8, NULL, 0},
        {"it reads", REAP, C, {.user = 1}, 0, NULL, 5},
        {"free a reaped buffer, with its op's data", FREE, C, {0}, 0, NULL, 0},
        {"its op's data went with it", TAKE, C, {.user = 1}, 0, NULL, -RATIO_ENOENT},
        {"feed a copying read", FEED, D, {0}, 0, "abc", 0},
        {"a copying read", PUSH, D, {.user = 3, .opcode = RATIO_READ, .len = 8, .offset = -1}, 0, NULL, 0},
        {"it reads too", REAP, D, {.user = 3}, 0, NULL, 3},
        {"take_buf lends its buffer out", TAKE_BUF, D, {.user = 3}, 0, "abc", 3},
        {"which frees like any", FREE, D, {0}, 0, NULL, 0},
    };
    int64_t other = ratio_driver_open(8);
    uint64_t ids[BUFS] = {0};
    uint8_t *ptrs[BUFS] = {0};
    CHECK("another driver's buffer", ratio_buf_alloc(other, 8, &ids[OTHER], &ptrs[OTHER]), 0);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        enum buf b = rows[i].buf;
        struct ratio_op op = rows[i].op;
        op.fd = op.opcode == RATIO_WRITE ? pipe_fds[1] : pipe_fds[0];
        uint64_t id = 0;
        uint8_t *ptr = NULL;
        size_t size = 0;
        switch (rows[i].call) {
        case ALLOC:
            CHECK(name, ratio_buf_alloc(d, rows[i].len, &ids[b], &ptrs[b]), rows[i].want);
            memcpy(ptrs[b], rows[i].text, strlen(rows[i].text));
            break;
        case FREE: CHECK(name, ratio_buf_free(d, ids[b]), rows[i].want); break;
        case PUSH_BUF: CHECK(name, ratio_driver_push_buf(d, &op, ids[b], rows[i].len), rows[i].want); break;
        case PUSH: CHECK(name, ratio_driver_push(d, &op, NULL, 0), rows[i].want); break;
        case FEED: CHECK(name, t_write(pipe_fds[1], rows[i].text, strlen(rows[i].text)), (int)strlen(rows[i].text)); break;
        case REAP:
            // Without take: the op's data stays for the next row.
            for (int32_t result = NOT_YET; result == NOT_YET;) {
                ratio_driver_wait(d, 1);
                struct ratio_done done[4];
                int n = ratio_driver_reap(d, done, 4);
                for (int k = 0; k < n; k++) {
                    CHECK(name, done[k].user, op.user);
                    result = done[k].result;
                }
                if (result != NOT_YET) CHECK(name, result, rows[i].want);
            }
            break;
        case TAKE_BUF: {
            int r = ratio_driver_take_buf(d, op.user, &id, &ptr, &size);
            CHECK(name, r, rows[i].want);
            if (r < 0) break;
            // Its own id and bytes back, or a new id for a copying op's.
            if (ids[b]) CHECK(name, id, ids[b]);
            if (ptrs[b]) CHECK(name, ptr == ptrs[b], 1);
            ids[b] = id;
            ptrs[b] = ptr;
            CHECK(name, memcmp(ptr, rows[i].text, strlen(rows[i].text)), 0);
            break;
        }
        case TAKE: CHECK(name, ratio_driver_take(d, op.user, NULL, 0), rows[i].want); break;
        }
    }
    // ratio_buf_bytes is the slice of a binding's record, and a valid empty one for none.
    struct ratio_lent rec = {ptrs[OTHER], 8}, empty = {NULL, 8};
    struct ratio_bytes got = ratio_buf_bytes(&rec), none = ratio_buf_bytes(&empty);
    CHECK("ratio_buf_bytes", got.ptr == ptrs[OTHER] && got.len == 8, 1);
    CHECK("ratio_buf_bytes of none", none.ptr != NULL && none.len == 0, 1);
    CHECK("ratio_buf_bytes of NULL", ratio_buf_bytes(NULL).len, 0);
    // Close leaves a LENT buffer allocated, its pointer valid (CONTRACT.md §11): written and
    // read after, under ASan. Nothing frees it but its owner, here free(3) for LeakSanitizer.
    memcpy(ptrs[OTHER], "kept", 4);
    CHECK("close the other driver", ratio_driver_close(other), 0);
    CHECK("a lent buffer outlives close", memcmp(ptrs[OTHER], "kept", 4), 0);
    CHECK("its id with the driver gone", ratio_buf_free(other, ids[OTHER]), -RATIO_EBADF);
    free(ptrs[OTHER]);
}

// What another thread gives back: `id`, `times` times, each result into `results`; then it
// wakes `driver`'s owner, which waits meanwhile.
struct giver {
    int64_t driver;
    uint64_t id;
    int times;
    int results[2];
};
static void *give_back(void *arg) {
    struct giver *g = arg;
    for (int k = 0; k < g->times; k++) g->results[k] = ratio_buf_return(g->id);
    ratio_driver_notify(g->driver);
    return NULL;
}

#ifdef RATIO_TEST_HOOKS
extern uint64_t ratio_test_dropped_returns;
#define DROPPED() __atomic_load_n(&ratio_test_dropped_returns, __ATOMIC_RELAXED)
#else
#define DROPPED() UINT64_C(0)
#endif

// ratio_buf_return (CONTRACT.md §6, "Giving back from any thread"), from the owner's thread
// and from another while the owner waits, for each kind of id. `want` is the last give-back's
// result; `dropped` how many the owner's next call drops (counted in test builds). After it,
// the id is gone, but an op's: that one's buffer is still the op's, and its take_buf works.
static void returns(int64_t d) {
    enum who { OWNER, OTHER };
    enum kind { LENT_ID, IN_FLIGHT, FREED_ID, ZERO, CLOSED_ID, REOPENED };
    static const struct {
        const char *name;
        enum who who;
        enum kind kind;
        int times;
        int want;
        uint64_t dropped;
    } rows[] = {
        {"the owner gives back", OWNER, LENT_ID, 1, 0, 0},
        {"the owner gives back twice", OWNER, LENT_ID, 2, -RATIO_ENOENT, 0},
        {"the owner gives back an id in flight", OWNER, IN_FLIGHT, 1, -RATIO_EBUSY, 0},
        {"the owner gives back a freed id", OWNER, FREED_ID, 1, -RATIO_ENOENT, 0},
        {"the owner gives back id 0", OWNER, ZERO, 1, -RATIO_ENOENT, 0},
        {"the owner gives back a closed driver's id", OWNER, CLOSED_ID, 1, -RATIO_EBADF, 0},
        {"the owner gives back a stale id after reopen", OWNER, REOPENED, 1, -RATIO_ENOENT, 0},
        {"another thread gives back while the owner waits", OTHER, LENT_ID, 1, 0, 0},
        {"another thread gives back twice", OTHER, LENT_ID, 2, 0, 1},
        {"another thread gives back an id in flight", OTHER, IN_FLIGHT, 1, 0, 1},
        {"another thread gives back a freed id", OTHER, FREED_ID, 1, 0, 1},
        {"another thread gives back id 0", OTHER, ZERO, 1, -RATIO_ENOENT, 0},
        {"another thread gives back a closed driver's id", OTHER, CLOSED_ID, 1, -RATIO_EBADF, 0},
        {"another thread gives back a stale id after reopen", OTHER, REOPENED, 1, 0, 1},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        enum kind kind = rows[i].kind;
        // The driver the id is lent from, and the one on its slot at the give-back.
        int64_t from = kind == CLOSED_ID || kind == REOPENED ? ratio_driver_open(8) : d;
        uint64_t id = 0;
        uint8_t *ptr = NULL;
        if (kind != ZERO) CHECK(name, ratio_buf_alloc(from, 8, &id, &ptr), 0);
        struct ratio_op read = {.user = 1, .opcode = RATIO_READ, .fd = pipe_fds[0], .offset = -1};
        if (kind == IN_FLIGHT) CHECK(name, ratio_driver_push_buf(d, &read, id, 8), 0);
        if (kind == FREED_ID) CHECK(name, ratio_buf_free(d, id), 0);
        if (from != d) CHECK(name, ratio_driver_close(from), 0);
        int64_t on = kind == REOPENED ? ratio_driver_open(8) : d;
        if (kind == REOPENED) CHECK(name, (uint32_t)on, (uint32_t)from);
        uint64_t dropped = DROPPED();
        struct giver g = {.driver = on, .id = id, .times = rows[i].times};
        if (rows[i].who == OWNER) {
            give_back(&g);
        } else {
            pthread_t thread;
            pthread_create(&thread, NULL, give_back, &g);
            ratio_driver_wait(on, 1);
            pthread_join(thread, NULL);
        }
        CHECK(name, g.results[rows[i].times - 1], rows[i].want);
        if (rows[i].who == OTHER && rows[i].times == 2) CHECK(name, g.results[0], 0);
        CHECK(name, ratio_buf_free(on, id), kind == IN_FLIGHT ? -RATIO_EBUSY : -RATIO_ENOENT);
#ifdef RATIO_TEST_HOOKS
        CHECK(name, DROPPED() - dropped, rows[i].dropped);
#endif
        (void)dropped;
        if (kind == IN_FLIGHT) {
            uint64_t back = 0;
            uint8_t *bytes = NULL;
            size_t size = 0;
            CHECK(name, t_write(pipe_fds[1], "x", 1), 1);
            for (int32_t result = NOT_YET; result == NOT_YET;) {
                ratio_driver_wait(d, 1);
                struct ratio_done done[4];
                for (int k = ratio_driver_reap(d, done, 4); k > 0; k--) result = done[k - 1].result;
            }
            CHECK(name, ratio_driver_take_buf(d, 1, &back, &bytes, &size), 1);
            CHECK(name, back, id);
            CHECK(name, ratio_buf_free(d, id), 0);
        }
        // A closed driver's LENT buffer stays allocated, the caller's to free.
        if (from != d) free(ptr);
        if (kind == REOPENED) CHECK(name, ratio_driver_close(on), 0);
    }
}

// A give-back racing close, many times: it is freed (0), or it finds the driver closed
// (-EBADF) and the buffer stays allocated, as a LENT one at close, for the caller to free.
// LeakSanitizer and TSan watch the rest. Nothing is dropped, since no slot reopens meanwhile.
static void *give_back_now(void *arg) {
    struct giver *g = arg;
    g->results[0] = ratio_buf_return(g->id);
    return NULL;
}
static void returns_race_close(void) {
    uint64_t dropped = DROPPED();
    for (int round = 0; round < 500; round++) {
        int64_t d = ratio_driver_open(8);
        uint8_t *ptr = NULL;
        struct giver g = {.driver = d, .times = 1};
        CHECK("give back racing close: alloc", ratio_buf_alloc(d, 8, &g.id, &ptr), 0);
        pthread_t thread;
        pthread_create(&thread, NULL, give_back_now, &g);
        CHECK("give back racing close: close", ratio_driver_close(d), 0);
        pthread_join(thread, NULL);
        int r = g.results[0];
        CHECK("give back racing close", r == 0 || r == -RATIO_EBADF, 1);
        if (r == -RATIO_EBADF) free(ptr);
    }
    CHECK("give back racing close: none dropped", DROPPED() - dropped, 0);
}

#ifdef __linux__
#include <errno.h>
#include <sys/syscall.h>
#include <linux/io_uring.h>
// Whether the Linux driver runs on io_uring, as it chooses at its first open (CONTRACT.md,
// "epoll"): unless RATIO_BACKEND forces epoll, or the OS refuses io_uring.
static int on_uring(void) {
    const char *forced = getenv("RATIO_BACKEND");
    if (forced && strcmp(forced, "uring") == 0) return 1;
    if (forced && strcmp(forced, "epoll") == 0) return 0;
    struct io_uring_params params = {0};
    int ring = (int)syscall(__NR_io_uring_setup, 2, &params);
    if (ring >= 0) close(ring);
    return ring >= 0 || (errno != ENOSYS && errno != EPERM);
}
#endif

// SEND_ZC over TCP (Linux refuses zero copy on Unix sockets): the completion comes first and
// counts the bytes; take_msg, or for a lent buffer take_buf_msg, gives -EBUSY until the OS let
// go of the data ([uring]: the notification), then succeeds, and the peer gets the bytes as
// sent. With RLIMIT_MEMLOCK at 0 the OS can't pin the pages ([uring]: -ENOMEM): the driver
// sends a copy instead, and the result is the same but for RATIO_MSG_COPIED, which a backend
// with no zero copy gives every time.
static void send_zc(int64_t d) {
    static const struct {
        const char *name;
        int lent;    // pushed from a lent buffer, taken back with take_buf_msg; else copied in
        int memlock; // the soft RLIMIT_MEMLOCK is 0 for the send
    } rows[] = {
        {"send_zc, copied in", 0, 0},
        {"send_zc, from a lent buffer", 1, 0},
        {"send_zc that can't pin: a copy, flagged", 0, 1},
        {"send_zc from a lent buffer that can't pin", 1, 1},
    };
    int listener = ratio_tcp_listen(0x7f000001, 0, 4), client = ratio_tcp_socket();
    struct ratio_addr at;
    CHECK("send_zc's listener", ratio_local_addr(listener, &at, sizeof at), 0);
    struct call connect = {.op = {.opcode = RATIO_CONNECT, .fd = client}, .in = &at, .in_len = sizeof at};
    int32_t result, taken;
    run(d, &connect, 1, &result, &taken);
    CHECK("send_zc's connect", result, 0);
    int server = accepted(d, listener);
    CHECK("send_zc's connection", server >= 0, 1);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        // A process that may lock memory (CAP_IPC_LOCK, as root has) pins past the limit.
        if (rows[i].memlock && !t_memlock_zero(1)) {
            fprintf(stderr, "skip %s: memory locking isn't limited here\n", name);
            continue;
        }
        char text[] = "zero copy";
        uint64_t id = 0;
        uint8_t *ptr = (uint8_t *)text;
        size_t size;
        struct ratio_op op = {.user = 1, .opcode = RATIO_SEND_ZC, .fd = client};
        if (rows[i].lent) {
            CHECK(name, ratio_buf_alloc(d, sizeof text, &id, &ptr), 0);
            memcpy(ptr, text, sizeof text);
            CHECK(name, ratio_driver_push_buf(d, &op, id, sizeof text), 0);
        } else {
            CHECK(name, ratio_driver_push(d, &op, ptr, sizeof text), 0);
        }
        int32_t result = NOT_YET;
        while (result == NOT_YET) {
            ratio_driver_wait(d, 1);
            struct ratio_done done[4];
            int n = ratio_driver_reap(d, done, 4);
            for (int k = 0; k < n; k++) result = done[k].user == 1 ? done[k].result : result;
        }
        if (rows[i].memlock) t_memlock_zero(0);
        CHECK(name, result, (int)sizeof text);
        // Until the OS lets go, only -EBUSY; a wait returns when its notification comes.
        struct ratio_msg msg = {0};
        int r;
        for (int tries = 0; (r = rows[i].lent ? ratio_driver_take_buf_msg(d, 1, &id, &ptr, &size, &msg, sizeof msg) : ratio_driver_take_msg(d, 1, NULL, 0, &msg, sizeof msg)) == -RATIO_EBUSY && tries < 100; tries++) {
            // reap takes the notification in (it is no completion: none comes back).
            struct ratio_done none[4];
            ratio_driver_wait(d, 1);
            CHECK(name, ratio_driver_reap(d, none, 4), 0);
        }
        CHECK(name, r, 0);
#ifdef __linux__
        CHECK(name, msg.flags, rows[i].memlock || !on_uring() ? RATIO_MSG_COPIED : 0);
#else
        CHECK(name, msg.flags, RATIO_MSG_COPIED);
#endif
        if (rows[i].lent) CHECK(name, ratio_buf_free(d, id), 0);
        CHECK(name, ratio_driver_take(d, 1, NULL, 0), -RATIO_ENOENT);
        char got[sizeof text] = {0};
        CHECK(name, t_read(server, got, sizeof got), (int)sizeof got);
        CHECK(name, memcmp(got, "zero copy", sizeof got), 0);
    }
    int fds[3] = {server, client, listener};
    for (int k = 0; k < 3; k++) CHECK("send_zc's sockets", ratio_close(fds[k]), 0);
}

// drain and close (CONTRACT.md §11), each row on a driver of its own, closed after: with ops
// of every kind pending, a read of the empty pipe copied and lent, a write reaped and not taken
// and a one-second TIMEOUT, it cancels and takes them all (0), the lent buffer is the caller's
// again, and nothing is held; on an idle driver it returns 0 at once; with cancels turned off
// (a test hook) the pending read outlives a 20 ms timeout (-ETIME) and stays held, until a drain
// that cancels; with its own TIMEOUT refused (a test hook) it returns that error at once rather
// than wait with no deadline. A close with only reaped data, copied and lent, not taken frees
// it all without a drain. Under ASan, a close that leaked after a 0 would fail the run.
#ifdef RATIO_TEST_HOOKS
extern int ratio_test_drain_cancels, ratio_test_drain_timer_fails;
#endif
static void drains(void) {
    enum pending { IDLE, ALL, REAPED };
    static const struct {
        const char *name;
        enum pending pending; // ALL: the ops above; REAPED: the write, and a lent one, reaped
        int cancels;          // drain cancels (a test hook)
        int timer_fails;      // drain's TIMEOUT is refused (a test hook)
        int drains;           // drain before the close
        int32_t timeout_ms, want;
    } rows[] = {
        {"drain with ops pending", ALL, 1, 0, 1, -1, 0},
        {"drain an idle driver", IDLE, 1, 0, 1, 0, 0},
        {"drain times out", ALL, 0, 0, 1, 20, -RATIO_ETIME},
        {"drain whose timer is refused", ALL, 1, 1, 1, 1000, -RATIO_ENOMEM},
        {"close frees reaped data", REAPED, 1, 0, 0, 0, 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
#ifndef RATIO_TEST_HOOKS
        // Bazel's build has no hooks: drain always cancels there.
        if (!rows[i].cancels || rows[i].timer_fails) continue;
#endif
        int64_t d = ratio_driver_open(8);
        uint64_t id = 0, wid = 0;
        uint8_t *ptr;
        if (rows[i].pending != IDLE) {
            CHECK(name, ratio_buf_alloc(d, 8, &id, &ptr), 0);
            struct ratio_op ops[5] = {
                {.user = 1, .opcode = RATIO_READ, .fd = pipe_fds[0], .len = 8, .offset = -1},
                {.user = 2, .opcode = RATIO_READ, .fd = pipe_fds[0], .offset = -1},
                {.user = 3, .opcode = RATIO_WRITE, .fd = pipe_fds[1], .offset = -1},
                {.user = 4, .opcode = RATIO_TIMEOUT},
                {.user = 5, .opcode = RATIO_WRITE, .fd = pipe_fds[1], .offset = -1},
            };
            if (rows[i].pending == ALL) {
                CHECK(name, ratio_driver_push(d, &ops[0], NULL, 0), 0);
                CHECK(name, ratio_driver_push_buf(d, &ops[1], id, 8), 0);
                CHECK(name, ratio_driver_push(d, &ops[3], (const uint8_t *)ONE_S, sizeof ONE_S), 0);
            }
            // The writes' bytes would feed a read: they go to a pipe of their own.
            int spare[2];
            CHECK(name, t_pipe(spare), 0);
            ops[2].fd = ops[4].fd = spare[1];
            CHECK(name, ratio_driver_push(d, &ops[2], (const uint8_t *)"x", 1), 0);
            if (rows[i].pending == REAPED) {
                CHECK(name, ratio_buf_alloc(d, 8, &wid, &ptr), 0);
                CHECK(name, ratio_driver_push_buf(d, &ops[4], wid, 1), 0);
            }
            // Reaped, and not taken.
            for (int written = 0; written != (rows[i].pending == REAPED ? 3 : 1);) {
                ratio_driver_wait(d, 1);
                struct ratio_done done[4];
                int n = ratio_driver_reap(d, done, 4);
                for (int k = 0; k < n; k++) written |= (done[k].user == 3) | (done[k].user == 5) << 1;
            }
            t_close(spare[0]);
            t_close(spare[1]);
        }
        if (!rows[i].drains) {
            // The unpushed lent buffer is the caller's to free; the reaped data is close's.
            CHECK(name, ratio_buf_free(d, id), 0);
            CHECK(name, ratio_driver_close(d), 0);
            continue;
        }
#ifdef RATIO_TEST_HOOKS
        __atomic_store_n(&ratio_test_drain_cancels, rows[i].cancels, __ATOMIC_RELAXED);
        __atomic_store_n(&ratio_test_drain_timer_fails, rows[i].timer_fails, __ATOMIC_RELAXED);
#endif
        CHECK(name, ratio_driver_drain(d, rows[i].timeout_ms), rows[i].want);
#ifdef RATIO_TEST_HOOKS
        __atomic_store_n(&ratio_test_drain_cancels, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&ratio_test_drain_timer_fails, 0, __ATOMIC_RELAXED);
#endif
        if (rows[i].want < 0) {
            CHECK(name, ratio_driver_take(d, 1, NULL, 0), -RATIO_EBUSY);
            CHECK(name, ratio_driver_drain(d, -1), 0);
        }
        for (uint64_t u = 1; u <= 4; u++) CHECK(name, ratio_driver_take(d, u, NULL, 0), -RATIO_ENOENT);
        if (id) CHECK(name, ratio_buf_free(d, id), 0);
        CHECK(name, ratio_driver_close(d), 0);
    }
}

static void *notify_later(void *driver) {
    usleep(20000);
    ratio_driver_notify(*(int64_t *)driver);
    return NULL;
}

static void notify_wakes_wait(int64_t d) {
    // In order: the second row shows the driver re-arms its wake after one is used, and
    // the third that a wait on a full queue still arms it (it hangs if not).
    static const struct {
        const char *name;
        int fill; // queue reads of the empty pipe until push refuses
    } rows[] = {{"notify wakes wait", 0}, {"and again", 0}, {"with the queue full", 1}};
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int queued = 0;
        while (rows[i].fill && queued < 64) {
            struct ratio_op read = {.user = 100 + (uint64_t)queued, .opcode = RATIO_READ, .fd = pipe_fds[0], .len = 1, .offset = -1};
            if (ratio_driver_push(d, &read, NULL, 0) != 0) break;
            queued++;
        }
        pthread_t thread;
        pthread_create(&thread, NULL, notify_later, &d);
        int r = ratio_driver_wait(d, 1);
        CHECK(rows[i].name, r >= 0 || r == -RATIO_EINTR, 1);
        struct ratio_done done[16];
        CHECK("notify is not a completion", ratio_driver_reap(d, done, 16), 0);
        pthread_join(thread, NULL);
        // Let the reads finish.
        CHECK("feed the reads", t_write(pipe_fds[1], "12345678", (size_t)queued), queued);
        for (int left = queued; left > 0;) {
            ratio_driver_wait(d, 1);
            int got = ratio_driver_reap(d, done, 16);
            for (int k = 0; k < got; k++) CHECK("fed read takes", ratio_driver_take(d, done[k].user, NULL, 0), 0);
            left -= got;
        }
    }
}

// wait_min (CONTRACT.md §9): one row's arrivals, a byte on each of two socket pairs at so
// many ms (0: none), each for a RECV pushed first (users 1 and 2), and a notify at
// `notify_ms` (0: none), all from another thread; then one wait_min, which must reap
// `reaped` of the RECVs and take between `low` and `high` µs. The rest are then waited out.
// Bytes, not TIMEOUTs: [uring] a TIMEOUT that fires ends any wait. Timings have room for a
// loaded machine.
#define MS(n) ((int64_t)(n) * 1000000)

struct gather {
    const char *name;
    int arrivals[2];
    int notify_ms;
    uint32_t min_complete, min_usec;
    int64_t max_ns;
    int reaped;
    uint64_t low, high;
};

struct feed {
    const struct gather *row;
    int64_t d;
    int fds[2][2];
    uint64_t start;
};

// Writes each arrival's byte and makes the notify, in time order, timed on ratio_clock_ns from
// `start`: the clock wait_min and the check keep. usleep keeps another, which on macOS ran
// 6 ms short of it in 30.
static void *feeder(void *arg) {
    struct feed *f = arg;
    int at[3] = {f->row->arrivals[0], f->row->arrivals[1], f->row->notify_ms};
    for (int done = 0; done < 3; done++) {
        int next = -1;
        for (int k = 0; k < 3; k++) {
            if (at[k] && (next < 0 || at[k] < at[next])) next = k;
        }
        if (next < 0) break;
        uint64_t due = f->start + (uint64_t)at[next] * 1000000;
        for (uint64_t now; (now = ratio_clock_ns()) < due;) usleep((useconds_t)((due - now + 999) / 1000));
        at[next] = 0;
        if (next < 2) t_write(f->fds[next][1], "x", 1);
        else ratio_driver_notify(f->d);
    }
    return NULL;
}

static void gathers(int64_t d, const struct gather *rows, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const struct gather *row = &rows[i];
        struct feed f = {row, d, {{-1, -1}, {-1, -1}}, 0};
        int32_t results[3] = {0, row->arrivals[0] ? NOT_YET : 0, row->arrivals[1] ? NOT_YET : 0};
        for (int k = 0; k < 2; k++) {
            if (!row->arrivals[k]) continue;
            CHECK(row->name, t_socketpair(f.fds[k]), 0);
            struct ratio_op recv = {.user = (uint64_t)k + 1, .opcode = RATIO_RECV, .fd = f.fds[k][0], .len = 1};
            CHECK(row->name, ratio_driver_push(d, &recv, NULL, 0), 0);
        }
        // The RECVs go in before the clock starts.
        ratio_driver_wait(d, 0);
        pthread_t thread;
        f.start = ratio_clock_ns();
        pthread_create(&thread, NULL, feeder, &f);
        CHECK(row->name, ratio_driver_wait_min(d, row->min_complete, row->min_usec, row->max_ns) >= 0, 1);
        uint64_t took = (ratio_clock_ns() - f.start) / 1000;
        struct ratio_done done[4];
        int got = ratio_driver_reap(d, done, 4);
        for (int k = 0; k < got; k++) {
            results[done[k].user] = done[k].result;
            ratio_driver_take(d, done[k].user, NULL, 0);
        }
        CHECK(row->name, got, row->reaped);
        if (took < row->low || took > row->high) {
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "FAIL %s: took %llu us, want %llu to %llu\n", row->name, (unsigned long long)took, (unsigned long long)row->low, (unsigned long long)row->high);
        }
        until(d, results, 2, 0, NULL, 0);
        pthread_join(thread, NULL);
        for (int k = 0; k < 2; k++) {
            if (f.fds[k][0] >= 0) t_close(f.fds[k][0]);
            if (f.fds[k][1] >= 0) t_close(f.fds[k][1]);
        }
    }
}

static void waits_min(int64_t d) {
    static const struct gather rows[] = {
        {"wait_min: min_complete reached", {5, 30}, 0, 2, 0, MS(5000), 2, 25000, 1000000},
        {"wait_min: a ready one waits at most min_usec", {5, 500}, 0, 2, 20000, MS(5000), 1, 4000, 400000},
        {"wait_min: one alone wakes within min_usec", {30}, 0, 8, 5000, MS(5000), 1, 25000, 400000},
        {"wait_min: max_ns ends it with none", {0}, 0, 1, 1000, MS(30), 0, 29000, 400000},
        {"wait_min: max_ns ends it before min_usec", {0}, 0, 8, 500000, MS(30), 0, 29000, 400000},
        {"wait_min: a notify ends it", {0}, 20, 8, 1000, MS(5000), 0, 15000, 1000000},
        // Under a millisecond: [iocp] rounds up to one, so only the floor is exact everywhere.
        {"wait_min: max_ns ends it within a millisecond", {0}, 0, 1, 0, 400000, 0, 400, 150000},
        {"wait_min: max_ns 0 never blocks", {0}, 0, 8, 1000, 0, 0, 0, 150000},
        {"wait_min: min_complete 0 never blocks", {200}, 0, 0, 1000, MS(1000), 0, 0, 150000},
    };
    gathers(d, rows, sizeof rows / sizeof *rows);
    uint64_t before = ratio_clock_ns();
    usleep(10000);
    CHECK("the clock goes on", ratio_clock_ns() - before >= 9000000, 1);
}

// Every owner-only call from another thread, on a live handle: each must refuse.
static void *intrude(void *driver) {
    int64_t d = *(int64_t *)driver;
    struct ratio_op nop = {.opcode = RATIO_NOP};
    struct ratio_done done[1];
    CHECK("push from another thread", ratio_driver_push(d, &nop, NULL, 0), -RATIO_EBADF);
    CHECK("wait from another thread", ratio_driver_wait(d, 0), -RATIO_EBADF);
    CHECK("reap from another thread", ratio_driver_reap(d, done, 1), -RATIO_EBADF);
    CHECK("take from another thread", ratio_driver_take(d, 0, NULL, 0), -RATIO_EBADF);
    CHECK("close from another thread", ratio_driver_close(d), -RATIO_EBADF);
    CHECK("notify from another thread", ratio_driver_notify(d), 0);
    return NULL;
}

// Opens a driver and exits without closing it.
static void *open_and_exit(void *driver) {
    *(int64_t *)driver = ratio_driver_open(8);
    return NULL;
}

static void handles(int64_t d) {
    pthread_t thread;
    pthread_create(&thread, NULL, intrude, &d);
    pthread_join(thread, NULL);
    // An owner that exited leaves its driver open and owned by nobody: a new thread,
    // likely on the dead one's stack and thread-locals, must not inherit it.
    int64_t orphan = -1;
    pthread_create(&thread, NULL, open_and_exit, &orphan);
    pthread_join(thread, NULL);
    CHECK("open on a thread that exits", orphan >= 0, 1);
    pthread_create(&thread, NULL, intrude, &orphan);
    pthread_join(thread, NULL);
    // The notify above left a wake pending; use it up.
    ratio_driver_wait(d, 1);
    struct ratio_done done[4];
    ratio_driver_reap(d, done, 4);

    struct ratio_op nop = {.opcode = RATIO_NOP};
    int64_t made_up[] = {-1, 0x7fffffff, (int64_t)0xffff << 32};
    for (size_t i = 0; i < sizeof made_up / sizeof *made_up; i++) {
        CHECK("made-up handle push", ratio_driver_push(made_up[i], &nop, NULL, 0), -RATIO_EBADF);
        CHECK("made-up handle notify", ratio_driver_notify(made_up[i]), -RATIO_EBADF);
    }

    int64_t other = ratio_driver_open(8);
    CHECK("open another", other >= 0, 1);
    CHECK("close it", ratio_driver_close(other), 0);
    CHECK("closed handle push", ratio_driver_push(other, &nop, NULL, 0), -RATIO_EBADF);
    CHECK("closed handle notify", ratio_driver_notify(other), -RATIO_EBADF);
    CHECK("closed twice", ratio_driver_close(other), -RATIO_EBADF);
    int64_t again = ratio_driver_open(8);
    CHECK("reopen", again >= 0, 1);
    CHECK("stale handle after reuse", ratio_driver_push(other, &nop, NULL, 0), -RATIO_EBADF);
    CHECK("close reopened", ratio_driver_close(again), 0);
}

// Opens a driver into `d` and finds the fds it opened for itself: those open after the
// open that weren't before. Returns their count, at most 4.
static int open_with_fds(int64_t *d, int *fds) {
    static char open_before[T_FD_END / T_FD_STEP];
    int n = 0;
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) open_before[fd / T_FD_STEP] = t_open(fd);
    *d = ratio_driver_open(8);
    CHECK("open for driver fds", *d >= 0, 1);
    for (int fd = 0; fd < T_FD_END && n < 4; fd += T_FD_STEP) {
        if (!open_before[fd / T_FD_STEP] && t_open(fd)) fds[n++] = fd;
    }
    CHECK("driver holds fds", n > 0, 1);
    return n;
}

// The fds two drivers open for themselves. An op on its own driver's fd, any op, and a
// CLOSE pushed on the other driver, and ratio_close, must refuse, or notify could write
// into whatever socket reuses the number. (`across` marks the rows the other driver
// refuses too: the rest only read the fd.) Then both drivers still wake and run, and
// closing an fd of the caller's still works.
static void driver_fds(void) {
    static const struct {
        const char *name;
        struct ratio_op op;
        int across;
    } rows[] = {
        {"close driver fd", {.opcode = RATIO_CLOSE}, 1},
        {"read driver fd", {.opcode = RATIO_READ, .len = 8, .offset = -1}, 0},
        {"readable driver fd", {.opcode = RATIO_READABLE}, 0},
        {"nop naming driver fd", {.opcode = RATIO_NOP}, 0},
    };
    int64_t d[2];
    int fds[2][4], n[2];
    for (int k = 0; k < 2; k++) n[k] = open_with_fds(&d[k], fds[k]);
    for (int pusher = 0; pusher < 2; pusher++) {
        for (int k = 0; k < 2; k++) {
            for (int f = 0; f < n[k]; f++) {
                for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
                    if (pusher != k && !rows[i].across) continue;
                    char name[64];
                    snprintf(name, sizeof name, "%s, %s", rows[i].name, pusher == k ? "own" : "other's");
                    struct ratio_op op = rows[i].op;
                    op.fd = fds[k][f];
                    CHECK(name, ratio_driver_push(d[pusher], &op, NULL, 0), -RATIO_EBADF);
                }
            }
        }
    }
    for (int k = 0; k < 2; k++) {
        for (int f = 0; f < n[k]; f++) {
            CHECK("ratio_close driver fd", ratio_close(fds[k][f]), -RATIO_EBADF);
            CHECK("driver fd still open", t_open(fds[k][f]), 1);
        }
        CHECK("notify after", ratio_driver_notify(d[k]), 0);
        int r = ratio_driver_wait(d[k], 1);
        CHECK("notify still wakes", r >= 0 || r == -RATIO_EINTR, 1);
        struct call nop = {.op = {.opcode = RATIO_NOP}};
        int32_t result = 1, taken;
        run(d[k], &nop, 1, &result, &taken);
        CHECK("ring still runs", result, 0);
    }
    int32_t result = 1, taken;
    int spare = t_dup(pipe_fds[0]);
    struct call close_op = {.op = {.opcode = RATIO_CLOSE, .fd = spare}};
    run(d[0], &close_op, 1, &result, &taken);
    CHECK("close op on a caller's fd", result, 0);
    spare = t_dup(pipe_fds[0]);
    CHECK("ratio_close on a caller's fd", ratio_close(spare), 0);
    CHECK("ratio_close twice", ratio_close(spare), -RATIO_EBADF);
    for (int k = 0; k < 2; k++) CHECK("close driver-fd driver", ratio_driver_close(d[k]), 0);
}

// notify racing close, many at once: owner threads each open, use and close drivers in a
// loop, publishing each handle, while hammer threads notify every published handle. Run
// under TSan too: make -C sys test OUT=build/tsan CC=clang CFLAGS='-g -O1 -fsanitize=thread'.
#define OWNERS 8
#define HAMMERS 4
static int64_t published[OWNERS];
static int stop;

static void *own(void *index) {
    int64_t *slot = &published[(intptr_t)index];
    struct ratio_op nop = {.opcode = RATIO_NOP};
    struct ratio_done done[4];
    for (int round = 0; round < 200; round++) {
        int64_t d = ratio_driver_open(4);
        CHECK("open under notify", d >= 0, 1);
        __atomic_store_n(slot, d, __ATOMIC_RELAXED);
        CHECK("push under notify", ratio_driver_push(d, &nop, NULL, 0), 0);
        ratio_driver_wait(d, 1);
        ratio_driver_reap(d, done, 4);
        CHECK("close under notify", ratio_driver_close(d), 0);
    }
    return NULL;
}

static void *hammer(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        for (int i = 0; i < OWNERS; i++) {
            int r = ratio_driver_notify(__atomic_load_n(&published[i], __ATOMIC_RELAXED));
            if (r != 0 && r != -RATIO_EBADF) CHECK("notify during close", r, 0);
        }
    }
    return NULL;
}

static void notify_races_close(void) {
    for (int i = 0; i < OWNERS; i++) published[i] = -1;
    pthread_t owners[OWNERS], hammers[HAMMERS];
    for (int i = 0; i < HAMMERS; i++) pthread_create(&hammers[i], NULL, hammer, NULL);
    for (intptr_t i = 0; i < OWNERS; i++) pthread_create(&owners[i], NULL, own, (void *)i);
    for (int i = 0; i < OWNERS; i++) pthread_join(owners[i], NULL);
    __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < HAMMERS; i++) pthread_join(hammers[i], NULL);
}

// Drivers opened and closed on several threads while their ops complete: [iocp] the
// router hands each completion to a driver that may be closing, so a close must not free
// one a batch still uses (THROUGHPUT_NERFS.md #19). READABLEs hold no data, so the closes
// leak nothing; on odd turns a byte makes one complete as its driver closes.
#define CHURNERS 4
static void *churn(void *unused) {
    (void)unused;
    for (int turn = 0; turn < 200; turn++) {
        int fds[2];
        int64_t d = ratio_driver_open(8);
        if (d < 0 || t_socketpair(fds) < 0) {
            CHECK("churn: open", 0, 1);
            return NULL;
        }
        for (int k = 0; k < 2; k++) {
            struct ratio_op ready = {.user = (uint64_t)k + 1, .fd = fds[k], .opcode = RATIO_READABLE};
            ratio_driver_push(d, &ready, NULL, 0);
        }
        ratio_driver_wait(d, 0);
        if (turn % 2) t_write(fds[1], "x", 1);
        CHECK("churn: close with ops in flight", ratio_driver_close(d), 0);
        for (int k = 0; k < 2; k++) t_close(fds[k]);
    }
    return NULL;
}

static void close_races_router(void) {
    pthread_t churners[CHURNERS];
    for (int i = 0; i < CHURNERS; i++) pthread_create(&churners[i], NULL, churn, NULL);
    for (int i = 0; i < CHURNERS; i++) pthread_join(churners[i], NULL);
}

// Files (2.5): OPENAT, READ and WRITE at offsets, FSYNC, STATX, FTRUNCATE, CLOSE, one op a row in
// order on the file the last OPENAT that succeeded opened. `on` names the path an OPENAT opens, or
// the fd another op takes; `size` is what a STATX says. [iocp]: each file op completes with -EOPNOTSUPP.
#define OPENED INT32_MAX
static void files(int64_t d) {
    enum on { FILE_, MISSING, DIR_, LONG, BAD_FD };
    static char paths[4][RATIO_FILE_PATH_MAX];
    t_path(paths[FILE_], sizeof paths[FILE_], "file");
    t_path(paths[MISSING], sizeof paths[MISSING], "no-such-file");
    strcpy(paths[DIR_], ".");
    // One byte under the limit with its NUL: the driver takes it, the OS refuses it.
    memset(paths[LONG], 'a', RATIO_FILE_PATH_MAX - 1);
    t_unlink(paths[FILE_]);
    enum { RW = RATIO_O_READ | RATIO_O_WRITE };
    static const struct {
        const char *name;
        uint32_t opcode;
        enum on on;
        uint64_t len, offset;
        const char *in;
        size_t in_len;
        int32_t want;
        const char *out; // READ: the bytes that arrived
        uint64_t size;   // STATX: the file's
    } rows[] = {
        {"open a missing file", RATIO_OPENAT, MISSING, RATIO_O_READ, 0, NULL, 0, -RATIO_ENOENT, NULL, 0},
        {"create it, exclusive", RATIO_OPENAT, FILE_, RW | RATIO_O_EXCL, 0600, NULL, 0, OPENED, NULL, 0},
        {"exclusive again: it exists", RATIO_OPENAT, FILE_, RW | RATIO_O_EXCL, 0600, NULL, 0, -RATIO_EEXIST, NULL, 0},
        {"a new file is empty", RATIO_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratio_stat), NULL, 0},
        {"read an empty file: end of file", RATIO_READ, FILE_, 64, 0, NULL, 0, 0, "", 0},
        {"write at 0", RATIO_WRITE, FILE_, 0, 0, "hello world", 11, 11, NULL, 0},
        {"write at 6, over it", RATIO_WRITE, FILE_, 0, 6, "there", 5, 5, NULL, 0},
        {"write past the end leaves a hole", RATIO_WRITE, FILE_, 0, 16, "!", 1, 1, NULL, 0},
        {"read at 0", RATIO_READ, FILE_, 64, 0, NULL, 0, 17, "hello there\0\0\0\0\0!", 0},
        {"read at 6, short", RATIO_READ, FILE_, 5, 6, NULL, 0, 5, "there", 0},
        {"read near the end: what is left", RATIO_READ, FILE_, 64, 14, NULL, 0, 3, "\0\0!", 0},
        {"read at the end", RATIO_READ, FILE_, 64, 17, NULL, 0, 0, "", 0},
        {"read past the end", RATIO_READ, FILE_, 64, 1u << 30, NULL, 0, 0, "", 0},
        {"its length", RATIO_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratio_stat), NULL, 17},
        {"fsync", RATIO_FSYNC, FILE_, 0, 0, NULL, 0, 0, NULL, 0},
        {"fsync, the data alone", RATIO_FSYNC, FILE_, RATIO_FSYNC_DATA, 0, NULL, 0, 0, NULL, 0},
        {"truncate to 5", RATIO_FTRUNCATE, FILE_, 0, 5, NULL, 0, 0, NULL, 0},
        {"its length after", RATIO_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratio_stat), NULL, 5},
        {"what is left of it", RATIO_READ, FILE_, 64, 0, NULL, 0, 5, "hello", 0},
        {"truncate to grow it", RATIO_FTRUNCATE, FILE_, 0, 4096, NULL, 0, 0, NULL, 0},
        {"its length grown", RATIO_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratio_stat), NULL, 4096},
        {"truncate to a length past off_t's", RATIO_FTRUNCATE, FILE_, 0, UINT64_MAX, NULL, 0, -RATIO_EINVAL, NULL, 0},
        {"close it", RATIO_CLOSE, FILE_, 0, 0, NULL, 0, 0, NULL, 0},
        {"open it to read", RATIO_OPENAT, FILE_, RATIO_O_READ, 0, NULL, 0, OPENED, NULL, 0},
        {"its bytes are kept", RATIO_READ, FILE_, 5, 0, NULL, 0, 5, "hello", 0},
        {"no write to a file opened to read", RATIO_WRITE, FILE_, 0, 0, "x", 1, -RATIO_EBADF, NULL, 0},
        {"open it truncated", RATIO_OPENAT, FILE_, RATIO_O_WRITE | RATIO_O_TRUNCATE, 0, NULL, 0, OPENED, NULL, 0},
        {"truncated to nothing", RATIO_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratio_stat), NULL, 0},
        {"open it to append", RATIO_OPENAT, FILE_, RATIO_O_APPEND, 0, NULL, 0, OPENED, NULL, 0},
        {"an append at 0 goes at the end", RATIO_WRITE, FILE_, 0, UINT64_MAX, "ab", 2, 2, NULL, 0},
        {"and another after it", RATIO_WRITE, FILE_, 0, UINT64_MAX, "cd", 2, 2, NULL, 0},
        {"the appends' length", RATIO_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratio_stat), NULL, 4},
        {"create an existing one keeps it", RATIO_OPENAT, FILE_, RW | RATIO_O_CREATE, 0600, NULL, 0, OPENED, NULL, 0},
        {"its bytes, by the cursor", RATIO_READ, FILE_, 64, UINT64_MAX, NULL, 0, 4, "abcd", 0},
        {"a directory, to write", RATIO_OPENAT, DIR_, RATIO_O_WRITE, 0, NULL, 0, -RATIO_EISDIR, NULL, 0},
        {"a path the OS finds too long", RATIO_OPENAT, LONG, RATIO_O_READ, 0, NULL, 0, -RATIO_ENAMETOOLONG, NULL, 0},
        {"statx a bad fd", RATIO_STATX, BAD_FD, 0, 0, NULL, 0, -RATIO_EBADF, NULL, 0},
        {"fsync a bad fd", RATIO_FSYNC, BAD_FD, 0, 0, NULL, 0, -RATIO_EBADF, NULL, 0},
        {"truncate a bad fd", RATIO_FTRUNCATE, BAD_FD, 0, 0, NULL, 0, -RATIO_EBADF, NULL, 0},
    };
    int fd = -1;
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        char out[64] = {0};
        struct ratio_stat stat = {UINT64_MAX};
        int opens = rows[i].opcode == RATIO_OPENAT;
        const char *path = paths[rows[i].on];
        struct call call = {{.opcode = rows[i].opcode, .fd = rows[i].on == BAD_FD ? -1 : fd, .len = rows[i].len, .offset = rows[i].offset},
                            opens ? path : rows[i].in, opens ? strlen(path) + 1 : rows[i].in_len,
                            rows[i].opcode == RATIO_STATX ? (void *)&stat : out, rows[i].opcode == RATIO_STATX ? sizeof stat : sizeof out, NULL, 0, NULL};
        int32_t result, taken;
        run(d, &call, 1, &result, &taken);
#ifdef _WIN32
        // No OPENAT opened a file, so READ, WRITE and CLOSE meet fd -1.
        CHECK(rows[i].name, result, rows[i].opcode >= RATIO_OPENAT ? -RATIO_EOPNOTSUPP : -RATIO_EBADF);
        continue;
#endif
        CHECK(rows[i].name, rows[i].want == OPENED ? result >= 0 : result == rows[i].want, 1);
        if (rows[i].want == OPENED && result >= 0) {
            if (fd >= 0) ratio_close(fd);
            fd = result;
        }
        if (rows[i].opcode == RATIO_CLOSE && result == 0) fd = -1;
        if (rows[i].out) CHECK(rows[i].name, memcmp(out, rows[i].out, (size_t)rows[i].want), 0);
        if (rows[i].opcode == RATIO_STATX && result > 0) CHECK(rows[i].name, stat.size, rows[i].size);
    }
    if (fd >= 0) ratio_close(fd);
    t_unlink(paths[FILE_]);
}

// OPENAT's data and flags, refused at push, and the file ops no lent buffer carries.
static void file_rejects(int64_t d) {
    static char at_limit[RATIO_FILE_PATH_MAX + 1];
    memset(at_limit, 'a', RATIO_FILE_PATH_MAX);
    struct {
        const char *name;
        uint32_t opcode;
        uint64_t len;
        const void *in;
        size_t in_len;
    } rows[] = {
        {"a path without its NUL", RATIO_OPENAT, RATIO_O_READ, "file", 4},
        {"a path with a NUL inside", RATIO_OPENAT, RATIO_O_READ, "fi\0le", 6},
        {"an empty path", RATIO_OPENAT, RATIO_O_READ, "", 0},
        {"a path past RATIO_FILE_PATH_MAX", RATIO_OPENAT, RATIO_O_READ, at_limit, sizeof at_limit},
        {"no path at all", RATIO_OPENAT, RATIO_O_READ, NULL, 5},
        {"an unknown flag", RATIO_OPENAT, RATIO_O_READ | 64, "file", 5},
        {"neither read nor write", RATIO_OPENAT, 0, "file", 5},
        {"create, to read", RATIO_OPENAT, RATIO_O_READ | RATIO_O_CREATE, "file", 5},
        {"truncate, to read", RATIO_OPENAT, RATIO_O_READ | RATIO_O_TRUNCATE, "file", 5},
        {"exclusive, to read", RATIO_OPENAT, RATIO_O_READ | RATIO_O_EXCL, "file", 5},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        struct ratio_op op = {.user = 1, .opcode = rows[i].opcode, .len = rows[i].len};
        CHECK(rows[i].name, ratio_driver_push(d, &op, rows[i].in, rows[i].in_len), -RATIO_EINVAL);
    }
    uint64_t id;
    uint8_t *ptr;
    CHECK("alloc", ratio_buf_alloc(d, 8, &id, &ptr), 0);
    memcpy(ptr, "file", 5);
    static const uint32_t unlent[] = {RATIO_OPENAT, RATIO_STATX};
    for (size_t i = 0; i < sizeof unlent / sizeof *unlent; i++) {
        struct ratio_op op = {.user = 1, .opcode = unlent[i], .len = RATIO_O_READ};
        CHECK("a file op on a lent buffer", ratio_driver_push_buf(d, &op, id, 5), -RATIO_EINVAL);
    }
    CHECK("free", ratio_buf_free(d, id), 0);
}

// ---- io_uring only -------------------------------------------------------------------
// How the Linux backend meets the contract, not the contract itself: a binding may not
// rely on these, and other backends skip them, epoll too.
#ifdef __linux__
#ifdef RATIO_TEST_HOOKS
#include <sys/wait.h>
extern int ratio_test_no_min_wait, ratio_test_probe_fails;
int64_t ratio_test_uring_features(int64_t handle);
void ratio_test_unchoose(void);

// A kernel short of an opcode the driver needs (the probe at open, made to fail by a test hook):
// with io_uring forced, open gives -ENOSYS; unforced, the driver falls back to epoll, whose
// eventpoll fd it opens, and runs. In a child, which chooses its backend anew.
static void probe_falls_back(void) {
    pid_t child = fork();
    if (child == 0) {
        __atomic_store_n(&ratio_test_probe_fails, 1, __ATOMIC_RELAXED);
        setenv("RATIO_BACKEND", "uring", 1);
        ratio_test_unchoose();
        CHECK("forced io_uring without its opcodes", ratio_driver_open(8), -RATIO_ENOSYS);
        unsetenv("RATIO_BACKEND");
        ratio_test_unchoose();
        int64_t d;
        int fds[4], n = open_with_fds(&d, fds), epoll = 0;
        for (int k = 0; k < n; k++) {
            char path[64], link[64] = {0};
            snprintf(path, sizeof path, "/proc/self/fd/%d", fds[k]);
            epoll |= readlink(path, link, sizeof link - 1) > 0 && strstr(link, "eventpoll") != NULL;
        }
        CHECK("falls back to epoll", epoll, 1);
        struct call nop = {.op = {.opcode = RATIO_NOP}};
        int32_t result = 1, taken;
        run(d, &nop, 1, &result, &taken);
        CHECK("epoll runs after the fallback", result, 0);
        CHECK("close after the fallback", ratio_driver_close(d), 0);
        _exit(failures != 0);
    }
    int status = 1;
    waitpid(child, &status, 0);
    CHECK("the fallback child", WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
}
#endif
// Each row opens a driver with `entries`, fills its queue until push refuses, and waits
// once with nothing to wait for: the queue is the submission ring, `entries` rounded up to
// a power of two (two at least), and wait counts the ops it handed the kernel, the notify
// read included. A CLOSE takes two SQEs: with one free it gives -EBUSY.
static void uring_only(void) {
    if (!on_uring()) return;
    static const struct {
        const char *name;
        uint32_t entries;
        int queued, submitted;
    } rows[] = {
        {"one entry rounds up to two, for a CLOSE", 1, 2, 3},
        {"five round up to eight", 5, 8, 9},
        {"eight", 8, 8, 9},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int64_t d = ratio_driver_open(rows[i].entries);
        struct ratio_op nop = {.opcode = RATIO_NOP};
        int queued = 0;
        while (queued < 64 && ratio_driver_push(d, &nop, NULL, 0) == 0) queued++;
        CHECK(rows[i].name, queued, rows[i].queued);
        CHECK(rows[i].name, ratio_driver_wait(d, 0), rows[i].submitted);
        struct ratio_done done[64];
        for (int left = queued; left > 0;) {
            ratio_driver_wait(d, 1);
            left -= ratio_driver_reap(d, done, 64);
        }
        // One SQE free: a CLOSE waits for the next wait to make room.
        struct ratio_op close = {.opcode = RATIO_CLOSE, .fd = 9999};
        for (int k = 1; k < queued; k++) CHECK(rows[i].name, ratio_driver_push(d, &nop, NULL, 0), 0);
        CHECK(rows[i].name, ratio_driver_push(d, &close, NULL, 0), -RATIO_EBUSY);
        ratio_driver_wait(d, 0);
        CHECK(rows[i].name, ratio_driver_push(d, &close, NULL, 0), 0);
        for (int left = queued; left > 0;) {
            ratio_driver_wait(d, 1);
            left -= ratio_driver_reap(d, done, 64);
        }
        CHECK(rows[i].name, ratio_driver_close(d), 0);
    }
    // wait_min waits for more past the first with the kernel's min_wait_usec (6.12), and ends
    // at the first without it (the test hook, or an older kernel).
    struct io_uring_params params = {0};
    int ring = (int)syscall(__NR_io_uring_setup, 2, &params);
    int min_wait = ring >= 0 && (params.features & IORING_FEAT_MIN_TIMEOUT);
    int msg_ring = ring >= 0 && (params.features & IORING_FEAT_RW_ATTR);
    if (ring >= 0) close(ring);
    static const struct gather kernel[] = {
        {"wait_min gathers past the first", {2, 10}, 0, 8, 30000, MS(5000), 2, 25000, 400000},
    };
    static const struct gather fallback[] = {
        {"wait_min without min_wait_usec ends at the first", {2, 10}, 0, 8, 30000, MS(5000), 1, 1000, 25000},
    };
    int64_t d = ratio_driver_open(8);
    if (min_wait) gathers(d, kernel, 1);
    ratio_driver_close(d);
#ifdef RATIO_TEST_HOOKS
    __atomic_store_n(&ratio_test_no_min_wait, 1, __ATOMIC_RELAXED);
    d = ratio_driver_open(8);
    __atomic_store_n(&ratio_test_no_min_wait, 0, __ATOMIC_RELAXED);
    gathers(d, fallback, 1);
    ratio_driver_close(d);
    probe_falls_back();
    // RATIO_URING_OFF's whole names turn features off (bits: msg_ring 1), each at open; a
    // notify the kernel refuses turns msg_ring off then. In a child, whose env this can change.
    static const struct {
        const char *name, *off;
        int64_t features;
    } features[] = {
        {"every feature by default", NULL, 1},
        {"msg_ring off", "msg_ring", 0},
        {"in a list", "x,msg_ring,y", 0},
        {"only whole names", "msg_ringx,msg,xmsg_ring", 1},
        {"an empty list", "", 1},
    };
    for (size_t i = 0; i < sizeof features / sizeof *features; i++) {
        pid_t child = fork();
        if (child == 0) {
            if (features[i].off) setenv("RATIO_URING_OFF", features[i].off, 1);
            else unsetenv("RATIO_URING_OFF");
            int64_t f = ratio_driver_open(8);
            CHECK(features[i].name, ratio_test_uring_features(f), features[i].features);
            struct call nop = {.op = {.opcode = RATIO_NOP}};
            int32_t result = 1, taken;
            run(f, &nop, 1, &result, &taken);
            CHECK(features[i].name, result, 0);
            // A notify ends a wait either way, and keeps msg_ring where the kernel sends it
            // (6.13; IORING_FEAT_RW_ATTR, 6.14, marks it).
            CHECK(features[i].name, ratio_driver_notify(f), 0);
            CHECK(features[i].name, ratio_driver_wait(f, 1) >= 0, 1);
            struct ratio_done none[4];
            CHECK(features[i].name, ratio_driver_reap(f, none, 4), 0);
            CHECK(features[i].name, ratio_test_uring_features(f), features[i].features & (msg_ring ? 1 : 0));
            CHECK(features[i].name, ratio_driver_close(f), 0);
            _exit(failures != 0);
        }
        int status = 1;
        waitpid(child, &status, 0);
        CHECK(features[i].name, WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
    }
#else
    (void)fallback;
#endif
}
#else
static void uring_only(void) {}
#endif

// ---- IOCP only -----------------------------------------------------------------------
// Through the hooks iocp.c has in test builds (RATIO_TEST_HOOKS, sys/Makefile). Runs before
// main opens any other driver, so each row's driver is the only one: its open starts the
// router and its close stops it, so a DLL can unload. A WRITE of one byte to the pipe goes
// through the router; a row may make its repost fail, then reap it, cancel it (once the
// router had it) or close the driver over it. Each would read a freed record if the router
// freed one still in the driver's list.
#ifdef _WIN32
extern long ratio_test_failed_reposts;
extern DWORD ratio_test_router;

static void iocp_only(void) {
    enum then { REAP, CANCEL, CLOSE };
    static const struct {
        const char *name;
        long failed_reposts;
        enum then then;
        int32_t cancel; // the CANCEL's result, for CANCEL
    } rows[] = {
        {"router starts and stops", 0, REAP, 0},
        {"a failed repost still completes", 1, REAP, 0},
        {"cancel after a failed repost", 1, CANCEL, -RATIO_ENOENT},
        {"close after a failed repost", 1, CLOSE, 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        __atomic_store_n(&ratio_test_router, 0, __ATOMIC_RELAXED);
        int64_t d = ratio_driver_open(8);
        DWORD router = __atomic_load_n(&ratio_test_router, __ATOMIC_RELAXED);
        CHECK(rows[i].name, router != 0, 1);
        __atomic_store_n(&ratio_test_failed_reposts, rows[i].failed_reposts, __ATOMIC_RELAXED);
        struct ratio_op ops[2] = {
            {.user = 1, .opcode = RATIO_WRITE, .fd = pipe_fds[1], .offset = -1},
            {.user = 2, .opcode = RATIO_CANCEL, .addr = 1},
        };
        CHECK(rows[i].name, ratio_driver_push(d, &ops[0], (const uint8_t *)"x", 1), 0);
        ratio_driver_wait(d, 0);
        Sleep(100); // the write's completion reaches the router
        if (rows[i].then == CANCEL) CHECK(rows[i].name, ratio_driver_push(d, &ops[1], NULL, 0), 0);
        int32_t results[3] = {0, NOT_YET, rows[i].then == CANCEL ? NOT_YET : 0};
        if (rows[i].then != CLOSE) until(d, results, 2, 0, NULL, 0);
        if (rows[i].then != CLOSE) CHECK(rows[i].name, results[1], 1);
        if (rows[i].then == CANCEL) CHECK(rows[i].name, results[2], rows[i].cancel);
        CHECK("the failed reposts were made", __atomic_load_n(&ratio_test_failed_reposts, __ATOMIC_RELAXED), 0);
        CHECK(rows[i].name, ratio_driver_close(d), 0);
        char byte;
        CHECK("the write reached the pipe", t_read(pipe_fds[0], &byte, 1), 1);
        // The last close stops the router: its thread exits (or has, and its id names none).
        HANDLE thread = OpenThread(SYNCHRONIZE, FALSE, router);
        CHECK(rows[i].name, !thread || WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0, 1);
        if (thread) CloseHandle(thread);
    }
}
#else
static void iocp_only(void) {}
#endif

int main(void) {
    t_init();
    CHECK("version", ratio_driver_version(), RATIO_DRIVER_VERSION_MAJOR << 16 | RATIO_DRIVER_VERSION_MINOR);
    CHECK("pipe", t_pipe(pipe_fds), 0);
    iocp_only();
    int64_t d = ratio_driver_open(8);
    CHECK("open", d >= 0, 1);
    single_ops(d);
    rejects(d);
    owns_data(d);
    unwatched_beside_slot_zero(d);
    tcp_round_trip(d);
    streams(d);
    shared_listeners(d);
    pinning();
    pending_connect(d);
    datagrams(d);
    datagram_meta(d);
    bad_addresses(d);
    files(d);
    file_rejects(d);
    close_cuts_off(d);
    lent_buffers(d);
    returns(d);
    send_zc(d);
    reused_fd(d);
    notify_wakes_wait(d);
    waits_min(d);
    handles(d);
    driver_fds();
    notify_races_close();
    returns_race_close();
    close_races_router();
    drains();
    uring_only();
    CHECK("close", ratio_driver_close(d), 0);
    puts(failures ? "driver_test: FAILED" : "driver_test: ok");
    return failures != 0;
}
