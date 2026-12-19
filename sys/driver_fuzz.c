// libFuzzer harness for the driver ABI: each input is a sequence of calls, with any
// opcodes, fds, sizes, users and handles, including stale ones, while another thread
// notifies whatever handle is current. Run under ASan and UBSan:
//
//   clang -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
//       -pthread sys/uring.c sys/driver_fuzz.c -o driver_fuzz
//   mkdir -p corpus && ASAN_OPTIONS=detect_leaks=0 ./driver_fuzz -max_total_time=600 -rss_limit_mb=4096 corpus
//
// (close leaks the data of ops still in flight, by design, so leak checks are off.)
//
// Not a test target: it runs until stopped. Besides the sanitizers it checks a model:
// a completion names only an op in flight, never the driver's own; take frees only a
// reaped op with data and never refuses one whose every op has completed; and every op
// in flight completes once the input ends and the rest are cancelled; push refuses the
// driver's own fds, and CLOSE pushed on it and ratio_close refuse a second driver's too,
// whose notify still wakes it at the end.

#define _GNU_SOURCE
#include "driver.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define EXPECT(cond)                                                                              \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            fprintf(stderr, "driver_fuzz: %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            abort();                                                                              \
        }                                                                                         \
    } while (0)

// Users the fuzzer picks from, and which ops push takes with each: UNWATCHED (0), which takes
// no data, small slots, the same slots in another generation (slot 0's beside UNWATCHED),
// users out of the slots' range, and the driver's own.
enum takes { ANY, NO_DATA, NOTHING };
static const struct {
    uint64_t user;
    enum takes takes;
} USERS[] = {
    {0, NO_DATA}, {1ull << 32, ANY}, {1, ANY}, {2, ANY}, {3, ANY}, {(1ull << 32) | 1, ANY}, {(1ull << 32) | 2, ANY},
    {RATIO_MAX_HELD - 1, ANY}, {0x7fffffffull << 32, ANY}, {RATIO_MAX_HELD, NO_DATA},
    {(1ull << 31) | RATIO_MAX_HELD, NO_DATA}, {UINT64_MAX, NOTHING}, {(1ull << 31) | 1, NOTHING},
};
#define NUSERS (sizeof USERS / sizeof *USERS)
// The user of the fuzzer's own cancels at the end of an input.
#define CANCEL_USER (5ull << 32 | 77)

static const uint64_t LENS[] = {0, 1, 7, 16, 4096, 65536, RATIO_MAX_DATA, RATIO_MAX_DATA + 1, UINT64_MAX};

// Input bytes for any input op, and room for the largest.
static uint8_t big[RATIO_MAX_DATA + 16];

#define NFDS 12
// A driver's fds, ring and eventfd, into fds[at] and fds[at + 1]: the only io_uring and
// eventfd open that fds doesn't hold already (the fuzzer's eventfd, the other driver's).
static void driver_fds(int *fds, int at) {
    static const char *const kinds[2] = {"anon_inode:[io_uring]", "anon_inode:[eventfd]"};
    fds[at] = fds[at + 1] = -1;
    for (int fd = 0; fd < 1024; fd++) {
        char path[32], link[64] = {0};
        int known = 0;
        for (int i = 0; i < NFDS; i++) known |= fds[i] == fd;
        snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
        if (known || readlink(path, link, sizeof link - 1) < 0) continue;
        for (int k = 0; k < 2; k++) if (!strcmp(link, kinds[k])) fds[at + k] = fd;
    }
    EXPECT(fds[at] >= 0 && fds[at + 1] >= 0);
}

// The handle the notifier thread hammers.
static int64_t current = -1;

static void *notifier(void *unused) {
    (void)unused;
    for (unsigned i = 0;; i++) {
        int r = ratio_driver_notify(__atomic_load_n(&current, __ATOMIC_RELAXED));
        EXPECT(r == 0 || r == -EBADF);
        if (i % 8 == 0) nanosleep(&(struct timespec){0, 50000}, NULL);
    }
    return NULL;
}

// Per fuzzer user: ops in flight, and the state of its op with data.
enum held { NONE, IN_FLIGHT, REAPED };
static struct {
    int in_flight;
    enum held data;
    size_t len;
} model[NUSERS];

// Bytes that closes with data in flight leaked; past a limit, close drains first.
static size_t leaked;

static int user_index(uint64_t user) {
    for (size_t i = 0; i < NUSERS; i++) if (USERS[i].user == user) return (int)i;
    return -1;
}

struct input {
    const uint8_t *at;
    size_t left;
};

static uint64_t next(struct input *in, size_t bytes) {
    uint64_t v = 0;
    for (size_t i = 0; i < bytes && in->left; i++, in->left--) v = v << 8 | *in->at++;
    return v;
}

static int cancels_in_flight;

// Reaps everything ready, checking each completion against the model, and frees the data
// of each reaped op with data when `take_all`.
static int reap(int64_t d, size_t cap, int take_all) {
    struct ratio_done done[16];
    int got = ratio_driver_reap(d, done, cap);
    EXPECT(got >= 0 && (size_t)got <= cap);
    for (int i = 0; i < got; i++) {
        EXPECT(done[i].user != UINT64_MAX);
        if (done[i].user == CANCEL_USER) {
            EXPECT(cancels_in_flight > 0);
            cancels_in_flight--;
            continue;
        }
        int u = user_index(done[i].user);
        EXPECT(u >= 0 && model[u].in_flight > 0);
        model[u].in_flight--;
        // Only the last op of a user surely is its op with data.
        if (model[u].in_flight == 0 && model[u].data == IN_FLIGHT) model[u].data = REAPED;
        if (take_all && model[u].data == REAPED) {
            EXPECT(ratio_driver_take(d, done[i].user, NULL, 0) >= 0);
            model[u].data = NONE;
        }
    }
    return got;
}

// Unblocks what the fds can, cancels the rest, and waits until every op has completed.
static void drain(int64_t d, const int *fds) {
    static const uint8_t eight[8] = {1};
    write(fds[1], "x", 1);
    write(fds[2], "x", 1);
    write(fds[3], "x", 1);
    write(fds[4], eight, 8);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int round = 0;; round++) {
        int left = cancels_in_flight;
        for (size_t u = 0; u < NUSERS; u++) {
            left += model[u].in_flight;
            for (int k = 0; k < model[u].in_flight && round % 4 == 0; k++) {
                struct ratio_op cancel = {.user = CANCEL_USER, .opcode = RATIO_CANCEL, .addr = USERS[u].user};
                if (ratio_driver_push(d, &cancel, NULL, 0) == 0) cancels_in_flight++;
            }
        }
        // A cancel by user finds a held op's other ops only once take has freed it, and
        // the model can't tell which op of a user completed first: so try every one.
        for (size_t u = 0; u < NUSERS; u++) {
            int r = model[u].data == NONE ? 0 : ratio_driver_take(d, USERS[u].user, NULL, 0);
            EXPECT(r >= 0 || (r == -EBUSY && model[u].data == IN_FLIGHT));
            if (r >= 0) model[u].data = NONE;
        }
        if (!left) return;
        ratio_driver_wait(d, 0);
        reap(d, 16, 1);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec > 5) {
            for (size_t u = 0; u < NUSERS; u++) {
                if (model[u].in_flight) fprintf(stderr, "user %#llx: %d in flight\n", (unsigned long long)USERS[u].user, model[u].in_flight);
            }
            EXPECT(!"every op completes");
        }
        nanosleep(&(struct timespec){0, 100000}, NULL);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static pthread_t thread;
    if (!thread) {
        signal(SIGPIPE, SIG_IGN);
        pthread_create(&thread, NULL, notifier, NULL);
    }
    struct input in = {data, size};
    memset(model, 0, sizeof model);
    cancels_in_flight = 0;

    int64_t d = ratio_driver_open((uint32_t)next(&in, 1) % 64 + 1);
    EXPECT(d >= 0);
    __atomic_store_n(&current, d, __ATOMIC_RELAXED);
    int64_t stale = d;

    // fds: pipe read, pipe write, socketpair ends, eventfd; then bad numbers; then the
    // driver's own, which push must refuse for any op; then the other driver's, which
    // push must refuse for CLOSE.
    int fds[NFDS] = {-1, -1, -1, -1, -1, -1, 9999, 0x7fffffff, -1, -1, -1, -1};
    EXPECT(pipe2(fds, O_NONBLOCK) == 0);
    EXPECT(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds + 2) == 0);
    fds[4] = eventfd(0, EFD_NONBLOCK);
    EXPECT(fds[4] >= 0);
    driver_fds(fds, 8);
    int64_t other = ratio_driver_open(4);
    EXPECT(other >= 0);
    driver_fds(fds, 10);

    while (in.left) {
        switch (next(&in, 1) % 9) {
        case 0:
        case 1: { // push
            uint32_t opcode = (uint32_t)next(&in, 1) % (RATIO_OPCODES + 1);
            int u = (int)(next(&in, 1) % NUSERS);
            struct ratio_op op = {
                .user = USERS[u].user,
                .addr = USERS[next(&in, 1) % NUSERS].user,
                .len = LENS[next(&in, 1) % (sizeof LENS / sizeof *LENS)],
                .offset = next(&in, 1) % 2 ? UINT64_MAX : next(&in, 1),
                .fd = fds[next(&in, 1) % NFDS],
                .opcode = opcode,
            };
            size_t data_len = (size_t)LENS[next(&in, 1) % (sizeof LENS / sizeof *LENS)];
            if (opcode == RATIO_TIMEOUT && next(&in, 1) % 4) data_len = 16;
            if (data_len > sizeof big) data_len = sizeof big;
            // A timeout of up to a millisecond, unless the input leaves garbage.
            int64_t when[2] = {0, (int64_t)(next(&in, 2) * 16)};
            memcpy(big, when, sizeof when);
            // CLOSE closes only a copy of the pipe's read end, or tries a bad fd or a driver's.
            int spare = -1;
            if (opcode == RATIO_CLOSE) op.fd = next(&in, 1) % 4 ? (spare = dup(fds[0])) : fds[6 + next(&in, 1) % 6];
            const uint8_t *bytes = next(&in, 1) % 8 ? big : NULL;
            int r = ratio_driver_push(d, &op, bytes, data_len);
            if (r != 0 && spare >= 0) close(spare);
            int input = opcode == RATIO_WRITE || opcode == RATIO_CONNECT || opcode == RATIO_SEND || opcode == RATIO_TIMEOUT;
            int output = opcode == RATIO_READ || opcode == RATIO_RECV;
            int bad = opcode >= RATIO_OPCODES || USERS[u].takes == NOTHING ||
                      ((input || output) && USERS[u].takes == NO_DATA) ||
                      (input && (data_len > RATIO_MAX_DATA || (data_len && !bytes))) ||
                      (opcode == RATIO_TIMEOUT && data_len != 16) || (output && op.len > RATIO_MAX_DATA);
            int own = op.fd == fds[8] || op.fd == fds[9] ||
                      (opcode == RATIO_CLOSE && (op.fd == fds[10] || op.fd == fds[11]));
            EXPECT((r == -EBADF) == own);
            EXPECT(own || (r == -EINVAL) == bad);
            EXPECT(r == 0 || r == -EBUSY || r == -EEXIST || r == -EINVAL || r == -EBADF);
            if (r == 0) {
                model[u].in_flight++;
                if (input || output) {
                    EXPECT(model[u].data == NONE);
                    model[u].data = IN_FLIGHT;
                    model[u].len = input ? data_len : (size_t)op.len;
                }
            }
            if (r == -EEXIST) {
                int held = 0;
                for (size_t v = 0; v < NUSERS; v++) held |= (uint32_t)USERS[v].user == (uint32_t)op.user && model[v].data != NONE;
                EXPECT(held && (input || output));
            }
            break;
        }
        case 2: { // wait: 1 only with the notifier to end it
            int r = ratio_driver_wait(d, (uint32_t)next(&in, 1) % 2);
            EXPECT(r >= 0 || r == -EINTR || r == -EBUSY);
            break;
        }
        case 3:
            reap(d, (size_t)next(&in, 1) % 17, 0);
            break;
        case 4: { // take
            int u = (int)(next(&in, 1) % NUSERS);
            uint8_t out[64];
            size_t out_len = (size_t)next(&in, 1) % (sizeof out + 1);
            int r = ratio_driver_take(d, USERS[u].user, next(&in, 1) % 4 ? out : NULL, out_len);
            EXPECT(r == -ENOENT || r == -EBUSY || (r >= 0 && (size_t)r <= out_len));
            if (r >= 0) {
                EXPECT(model[u].data != NONE);
                model[u].data = NONE;
            }
            if (r == -ENOENT) EXPECT(model[u].data == NONE);
            if (r == -EBUSY) EXPECT(model[u].data == IN_FLIGHT);
            if (model[u].data == REAPED) EXPECT(r >= 0);
            break;
        }
        case 5: // notify, and ratio_close, which must refuse either driver's fds
            EXPECT(ratio_driver_notify(d) == 0);
            EXPECT(ratio_close(fds[8 + next(&in, 1) % 4]) == -EBADF);
            break;
        case 6: { // stale and made-up handles
            int64_t handles[] = {stale, -1, (int64_t)next(&in, 8), d + (1ll << 32), d + 1};
            int64_t h = handles[next(&in, 1) % 5];
            struct ratio_op nop = {.opcode = RATIO_NOP};
            struct ratio_done done[1];
            if (h == d) break;
            EXPECT(ratio_driver_push(h, &nop, NULL, 0) == -EBADF);
            EXPECT(ratio_driver_wait(h, 0) == -EBADF);
            EXPECT(ratio_driver_reap(h, done, 1) == -EBADF);
            EXPECT(ratio_driver_take(h, 0, NULL, 0) == -EBADF);
            int n = ratio_driver_notify(h);
            EXPECT(n == -EBADF || n == 0);
            EXPECT(ratio_driver_close(h) == -EBADF);
            break;
        }
        case 7: { // feed or empty the fds so ops complete
            uint8_t bytes[64] = {0};
            int fd = fds[next(&in, 1) % 5];
            if (next(&in, 1) % 2) write(fd, bytes, fd == fds[4] ? 8 : (size_t)next(&in, 1) % 64 + 1);
            else read(fd, bytes, fd == fds[4] ? 8 : sizeof bytes);
            break;
        }
        case 8: // close mid-sequence: in-flight ops are cancelled, and their data leaks
            if (next(&in, 1) % 4) break;
            size_t held = 0;
            for (size_t u = 0; u < NUSERS; u++) held += model[u].data == NONE ? 0 : model[u].len + 1;
            if (leaked + held > (1u << 30)) drain(d, fds);
            else leaked += held;
            EXPECT(ratio_driver_close(d) == 0);
            EXPECT(ratio_driver_close(d) == -EBADF);
            stale = d;
            memset(model, 0, sizeof model);
            cancels_in_flight = 0;
            d = ratio_driver_open((uint32_t)next(&in, 1) % 64 + 1);
            EXPECT(d >= 0 && d != stale);
            driver_fds(fds, 8);
            __atomic_store_n(&current, d, __ATOMIC_RELAXED);
            break;
        }
    }
    drain(d, fds);
    EXPECT(ratio_driver_close(d) == 0);
    // Every op on the other driver's fds has completed, so a notify is still there to wake it.
    EXPECT(ratio_driver_notify(other) == 0);
    EXPECT(ratio_driver_wait(other, 1) >= 0);
    EXPECT(ratio_driver_close(other) == 0);
    for (int i = 0; i < 5; i++) close(fds[i]);
    return 0;
}
