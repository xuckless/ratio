// libFuzzer harness for the driver contract (CONTRACT.md): each input is a sequence of
// calls, with any opcodes, fds, sizes, users and handles, including stale ones, while
// another thread notifies whatever handle is current, with datagram ops and addresses
// good and bad. Backend-neutral C, on POSIX or
// Windows through test_os.h. Run under
// ASan and UBSan, with leak checks off (close leaks the data of ops still in flight, by
// design):
//
//   make -C sys fuzz FUZZ_TIME=600
//
// Not a test target: it runs until stopped. Besides the sanitizers it checks a model:
// a completion names only an op in flight, never the driver's own; take frees only a
// reaped op with data and never refuses one whose every op has completed; and every op
// in flight completes once the input ends and the rest are cancelled; a wait_min with a
// max_ns ends by it; push refuses the
// driver's own fds, and CLOSE pushed on it and ratio_close refuse a second driver's too,
// whose notify still wakes it at the end.

#define _GNU_SOURCE
#include "driver.h"

#include "test_os.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
enum takes { ANY, DATALESS, NOTHING };
static const struct {
    uint64_t user;
    enum takes takes;
} USERS[] = {
    {0, DATALESS}, {1ull << 32, ANY}, {1, ANY}, {2, ANY}, {3, ANY}, {(1ull << 32) | 1, ANY}, {(1ull << 32) | 2, ANY},
    {RATIO_MAX_HELD - 1, ANY}, {0x7fffffffull << 32, ANY}, {RATIO_MAX_HELD, DATALESS},
    {(1ull << 31) | RATIO_MAX_HELD, DATALESS}, {UINT64_MAX, NOTHING}, {(1ull << 31) | 1, NOTHING},
};
#define NUSERS (sizeof USERS / sizeof *USERS)
// The user of the fuzzer's own cancels at the end of an input.
#define CANCEL_USER (5ull << 32 | 77)

static const uint64_t LENS[] = {0, 1, 7, 16, 4096, 65536, RATIO_MAX_DATA, RATIO_MAX_DATA + 1, UINT64_MAX};

// Input bytes for any input op, and room for the largest.
static uint8_t big[RATIO_MAX_DATA + 16];

// Addresses CONNECT and SENDTO carry, and what push gives for each: good ones, then bad.
static struct {
    struct ratio_addr addr;
    int push;
} ADDRS[] = {
    {{.family = RATIO_AF_INET, .port = 9, .bytes = {127, 0, 0, 1}}, 0},
    {{.family = RATIO_AF_INET6, .port = 9, .bytes = {[15] = 1}}, 0},
    {{.family = RATIO_AF_UNIX, .len = 5, .bytes = "/nope"}, 0},
    {{.family = RATIO_AF_INET}, 0}, // the UDP socket's own, filled in at the start
    {{.family = RATIO_AF_UNIX, .len = 200}, -RATIO_EINVAL},
    {{.family = 99}, -RATIO_EAFNOSUPPORT},
    {{.family = RATIO_AF_NONE}, -RATIO_EAFNOSUPPORT},
};
#define NADDRS (sizeof ADDRS / sizeof *ADDRS)
#define UDP_SELF 3

#define NFDS 13

// OPENAT's paths, good and bad, and whether push takes each: a scratch file (t_path, filled in
// at the start), a missing one, a directory; then none ending in its only NUL, and one too long.
static char too_long[RATIO_FILE_PATH_MAX + 1];
static struct {
    char path[128];
    size_t len; // with the NUL; 0: strlen + 1
    int push;
} PATHS[] = {
    {"", 0, 0},
    {"", 0, 0},
    {".", 0, 0},
    {"", 1, 0},
    {"file", 4, -RATIO_EINVAL},
    {"fi\0le", 6, -RATIO_EINVAL},
};
#define NPATHS (sizeof PATHS / sizeof *PATHS)

// Whether push takes OPENAT `flags` (driver.h): known ones that read or write, making or cutting
// the file only with a write.
static int open_flags_ok(uint64_t flags) {
    uint64_t writes = RATIO_O_WRITE | RATIO_O_APPEND, makes = RATIO_O_CREATE | RATIO_O_TRUNCATE | RATIO_O_EXCL;
    return !(flags & ~(RATIO_O_READ | writes | makes)) && (flags & (RATIO_O_READ | writes)) && (!(flags & makes) || (flags & writes));
}
// Opens a driver and puts the fds it opened for itself, those open after the open that
// weren't before, into fds[at] and fds[at + 1]. A backend with one fd fills both slots
// with it; one with more than two fails here.
static int64_t open_driver(uint32_t entries, int *fds, int at) {
    static char before[T_FD_END / T_FD_STEP];
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) before[fd / T_FD_STEP] = t_open(fd);
    int64_t d = ratio_driver_open(entries);
    EXPECT(d >= 0);
    int n = 0;
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) {
        if (before[fd / T_FD_STEP] || !t_open(fd)) continue;
        EXPECT(n < 2);
        fds[at + n++] = fd;
    }
    EXPECT(n > 0);
    if (n == 1) fds[at + 1] = fds[at];
    return d;
}

// The handle the notifier thread hammers.
static int64_t current = -1;

static void *notifier(void *unused) {
    (void)unused;
    for (unsigned i = 0;; i++) {
        int r = ratio_driver_notify(__atomic_load_n(&current, __ATOMIC_RELAXED));
        EXPECT(r == 0 || r == -RATIO_EBADF);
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
    int plain; // its data is plain bytes: take_buf may lend it
    int zc;    // its op with data is a SEND_ZC: once reaped, take may still refuse it until
               // the OS's notification
} model[NUSERS];

// Lent buffers the fuzzer holds: id 0 is none. `held_by` is the user whose op has it, or -1.
// `dead` is an id freed since, and `foreign` the other driver's: both must give -ENOENT.
#define NBUFS 4
static struct {
    uint64_t id;
    uint8_t *ptr;
    size_t size;
    int held_by;
} bufs[NBUFS];
static uint64_t dead, foreign;

// A take freed user u's data: a lent buffer it held is the fuzzer's again.
static void untake(int u) {
    for (int k = 0; k < NBUFS; k++) if (bufs[k].id && bufs[k].held_by == u) bufs[k].held_by = -1;
}

// Close leaves LENT buffers allocated (CONTRACT.md §11): the fuzzer frees its own first, and
// those of reaped ops (a drain made them LENT again); one an op still has goes as held data.
static void free_lent(int64_t d) {
    for (int k = 0; k < NBUFS; k++) {
        int r = bufs[k].id ? ratio_buf_free(d, bufs[k].id) : 0;
        EXPECT(r == 0 || (r == -RATIO_EBUSY && bufs[k].held_by >= 0));
    }
}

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
            int r = ratio_driver_take(d, done[i].user, NULL, 0);
            EXPECT(r >= 0 || (r == -RATIO_EBUSY && model[u].zc));
            if (r < 0) continue;
            model[u].data = NONE;
            untake(u);
        }
    }
    return got;
}

// Unblocks what the fds can, cancels the rest, and waits until every op has completed.
static void drain(int64_t d, const int *fds) {
    for (int i = 1; i < 4; i++) t_write(fds[i], "x", 1);
    t_write(fds[12], "x", 1);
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
            EXPECT(r >= 0 || (r == -RATIO_EBUSY && (model[u].data == IN_FLIGHT || model[u].zc)));
            if (r >= 0) model[u].data = NONE;
            if (r >= 0) untake((int)u);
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
        t_init();
        t_path(PATHS[0].path, sizeof PATHS[0].path, "fuzz-file");
        t_path(PATHS[1].path, sizeof PATHS[1].path, "fuzz-missing");
        memset(too_long, 'a', sizeof too_long);
        pthread_create(&thread, NULL, notifier, NULL);
        // A backend may make fds for the whole process at its first open (IOCP's shared
        // port, and its router thread's), which aren't a driver's own: make them before any
        // open counts its own.
        EXPECT(ratio_driver_close(ratio_driver_open(1)) == 0);
    }
    struct input in = {data, size};
    memset(model, 0, sizeof model);
#ifndef _WIN32
    // What OPENAT opens is closed at the end: every fd open then that isn't now.
    static char open_before[T_FD_END / T_FD_STEP];
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) open_before[fd / T_FD_STEP] = t_open(fd);
#endif
    cancels_in_flight = 0;

    // fds: pipe read, pipe write, socket pair ends, /dev/null, all non-blocking; then bad
    // numbers; then the driver's own, which push must refuse for any op; then the other
    // driver's, which push must refuse for CLOSE; then a UDP socket connected to itself.
    int fds[NFDS] = {-1, -1, -1, -1, -1, -1, 9999, 0x7fffffff, -1, -1, -1, -1, -1};
    EXPECT(t_pipe(fds) == 0);
    EXPECT(t_socketpair(fds + 2) == 0);
    fds[4] = t_null();
    for (int i = 0; i < 5; i++) EXPECT(t_nonblock(fds[i]) == 0);
    fds[12] = t_udp_self();
    EXPECT(fds[12] >= 0);
    EXPECT(ratio_local_addr(fds[12], &ADDRS[UDP_SELF].addr, sizeof ADDRS[UDP_SELF].addr) == 0);
    int64_t d = open_driver((uint32_t)next(&in, 1) % 64 + 1, fds, 8);
    __atomic_store_n(&current, d, __ATOMIC_RELAXED);
    int64_t stale = d;
    int64_t other = open_driver(4, fds, 10);
    memset(bufs, 0, sizeof bufs);
    uint8_t *foreign_ptr;
    EXPECT(ratio_buf_alloc(other, 16, &foreign, &foreign_ptr) == 0);

    while (in.left) {
        switch (next(&in, 1) % 12) {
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
            // An address: CONNECT's whole data, the end of SENDTO's, unless the input says not.
            int with_addr = (opcode == RATIO_CONNECT || opcode == RATIO_SENDTO || opcode == RATIO_SENDMSG) && next(&in, 1) % 4;
            size_t a = (size_t)next(&in, 1) % NADDRS;
            // SENDMSG's metadata: the address as its destination, a GSO segment and an ECN mark
            // now and then, which an OS without them refuses (-EOPNOTSUPP).
            struct ratio_dgram meta = {.peer = ADDRS[a].addr, .segment = next(&in, 1) % 4 ? 0 : (uint32_t)next(&in, 1) % 32,
                                       .tos = next(&in, 1) % 4 ? 0 : (uint32_t)next(&in, 1) % 4};
            if (with_addr) {
                size_t payload = opcode == RATIO_CONNECT ? 0 : (size_t)next(&in, 1) % 65;
                data_len = payload + (opcode == RATIO_SENDMSG ? sizeof meta : sizeof(struct ratio_addr));
                if (opcode == RATIO_SENDMSG) memcpy(big + payload, &meta, sizeof meta);
                else memcpy(big + payload, &ADDRS[a].addr, sizeof ADDRS[a].addr);
            }
            // CLOSE closes only a copy of the pipe's read end, or tries a bad fd or a driver's.
            int spare = -1;
            if (opcode == RATIO_CLOSE) op.fd = next(&in, 1) % 4 ? (spare = t_dup(fds[0])) : fds[6 + next(&in, 1) % 6];
            const uint8_t *bytes = next(&in, 1) % 8 ? big : NULL;
            // OPENAT: a path from PATHS, or the too long one, with any flags and mode.
            size_t p = (size_t)next(&in, 1) % (NPATHS + 1);
            if (opcode == RATIO_OPENAT) {
                const char *path = p < NPATHS ? PATHS[p].path : too_long;
                data_len = p == NPATHS ? sizeof too_long : PATHS[p].len ? PATHS[p].len : strlen(path) + 1;
                memcpy(big, path, data_len);
                op.len = next(&in, 1) % 128;
            }
            int r = ratio_driver_push(d, &op, bytes, data_len);
            if (r != 0 && spare >= 0) t_close(spare);
            int input = opcode == RATIO_WRITE || opcode == RATIO_CONNECT || opcode == RATIO_SEND || opcode == RATIO_TIMEOUT ||
                        opcode == RATIO_SENDTO || opcode == RATIO_SEND_ZC || opcode == RATIO_SENDMSG || opcode == RATIO_OPENAT;
            int output = opcode == RATIO_READ || opcode == RATIO_RECV || opcode == RATIO_RECVFROM || opcode == RATIO_RECV_DGRAM || opcode == RATIO_RECVMSG ||
                         opcode == RATIO_STATX;
            // OPENAT's path and flags, checked after its bytes are known to be there.
            int bad_path = opcode == RATIO_OPENAT && bytes && data_len && ((p < NPATHS ? PATHS[p].push : -RATIO_EINVAL) || !open_flags_ok(op.len));
            int meta_op = opcode == RATIO_SENDMSG || opcode == RATIO_RECVMSG;
            int msg = opcode == RATIO_SENDTO || opcode == RATIO_RECVFROM;
            uint64_t most = meta_op ? RATIO_MAX_DATAGRAM_MSG : msg ? RATIO_MAX_DATAGRAM : RATIO_MAX_DATA;
            size_t addr = sizeof(struct ratio_addr), tail = opcode == RATIO_SENDTO ? addr : opcode == RATIO_SENDMSG ? sizeof meta : 0;
            size_t payload = data_len >= tail ? data_len - tail : data_len;
            // In push's order: what it refuses before reading the address, the address, then the rest.
            int early = opcode >= RATIO_OPCODES || USERS[u].takes == NOTHING ||
                        (input && (payload > most || (data_len && !bytes))) ||
                        (opcode == RATIO_TIMEOUT && data_len != 16) || (output && opcode != RATIO_STATX && op.len > most) || bad_path ||
                        (opcode == RATIO_CONNECT && data_len != addr) || data_len < tail;
            int addressed = !early && (opcode == RATIO_CONNECT || opcode == RATIO_SENDTO || opcode == RATIO_SENDMSG);
            struct ratio_addr sent;
            if (addressed) memcpy(&sent, bytes + (opcode == RATIO_CONNECT ? 0 : payload), sizeof sent);
            // A SENDMSG to family NONE is to the connected peer.
            int unnamed = opcode == RATIO_SENDMSG && sent.family == RATIO_AF_NONE;
            int addr_error = !addressed || unnamed ? 0 : sent.family == RATIO_AF_NONE || sent.family > RATIO_AF_UNIX ? -RATIO_EAFNOSUPPORT
                                            : sent.family == RATIO_AF_UNIX && sent.len > 104 ? -RATIO_EINVAL : 0;
            // A Unix path of 105 to 108 bytes is too long on the BSDs alone: the fuzzer's are 5 or 200.
            int want = early ? -RATIO_EINVAL : addr_error ? addr_error : (input || output) && USERS[u].takes == DATALESS ? -RATIO_EINVAL : 0;
            int own = op.fd == fds[8] || op.fd == fds[9] ||
                      (opcode == RATIO_CLOSE && (op.fd == fds[10] || op.fd == fds[11]));
            EXPECT((r == -RATIO_EBADF) == own);
            // What the OS can't send is refused after the address, before the users' rules.
            EXPECT(r != -RATIO_EOPNOTSUPP || (!early && !addr_error));
            EXPECT(own || r == -RATIO_EOPNOTSUPP || (r == -RATIO_EINVAL) == (want == -RATIO_EINVAL));
            EXPECT(own || (r == -RATIO_EAFNOSUPPORT) == (want == -RATIO_EAFNOSUPPORT));
            EXPECT(r == 0 || r == -RATIO_EBUSY || r == -RATIO_EEXIST || r == -RATIO_EINVAL || r == -RATIO_EBADF ||
                   r == -RATIO_EAFNOSUPPORT || (r == -RATIO_EOPNOTSUPP && opcode == RATIO_SENDMSG));
            if (r == 0) {
                model[u].in_flight++;
                if (input || output) {
                    EXPECT(model[u].data == NONE);
                    model[u].data = IN_FLIGHT;
                    model[u].len = input ? data_len : opcode == RATIO_STATX ? 256 : (size_t)op.len;
                    model[u].plain = opcode == RATIO_READ || opcode == RATIO_WRITE || opcode == RATIO_RECV || opcode == RATIO_SEND || opcode == RATIO_SEND_ZC ||
                                     opcode == RATIO_RECV_DGRAM;
                    model[u].zc = opcode == RATIO_SEND_ZC;
                }
            }
            if (r == -RATIO_EEXIST) {
                int held = 0;
                for (size_t v = 0; v < NUSERS; v++) held |= (uint32_t)USERS[v].user == (uint32_t)op.user && model[v].data != NONE;
                EXPECT(held && (input || output));
            }
            break;
        }
        case 2: { // wait: 1 only with the notifier to end it. wait_min: above 1 only with a
                  // min_usec (after which a notify ends it) or a max_ns, which bounds it
            uint8_t how = (uint8_t)next(&in, 1);
            uint32_t min = how % 2, usec = 0;
            int64_t max_ns = -1;
            if (how & 2) {
                min = how >> 4;
                usec = (uint32_t)next(&in, 1) * 8;
                // -4 to 19 ms, in 50 µs steps, so sub-millisecond bounds come up too.
                max_ns = ((int64_t)next(&in, 2) % 480 - 80) * 50000;
                if (!usec && max_ns < 0 && min > 1) usec = 1;
            }
            uint64_t start = ratio_clock_ns();
            int r = how & 2 ? ratio_driver_wait_min(d, min, usec, max_ns) : ratio_driver_wait(d, min);
            EXPECT(r >= 0 || r == -RATIO_EINTR || r == -RATIO_EBUSY);
            // Generous: sanitizers and a loaded machine are slow, but not by seconds.
            EXPECT(max_ns < 0 || ratio_clock_ns() - start < (uint64_t)max_ns + 2000000000u);
            break;
        }
        case 3:
            reap(d, (size_t)next(&in, 1) % 17, 0);
            break;
        case 4: { // take
            int u = (int)(next(&in, 1) % NUSERS);
            uint8_t out[64];
            size_t out_len = (size_t)next(&in, 1) % (sizeof out + 1);
            // take_msg, now and then, with room for its msg or not.
            // Zero is a valid msg: take_msg leaves it alone but for a RECVFROM.
            struct ratio_msg msg = {0};
            size_t msg_len = next(&in, 1) % 3 ? 0 : next(&in, 1) % 2 ? sizeof msg : sizeof msg - 1;
            int r = ratio_driver_take_msg(d, USERS[u].user, next(&in, 1) % 4 ? out : NULL, out_len, msg_len ? &msg : NULL, msg_len);
            EXPECT(r == -RATIO_ENOENT || r == -RATIO_EBUSY || (r >= 0 && (size_t)r <= out_len));
            EXPECT(r < 0 || msg_len < sizeof msg || (msg.from.family <= RATIO_AF_UNIX && msg.from.len <= RATIO_PATH_MAX && !(msg.flags & ~(RATIO_MSG_TRUNC | RATIO_MSG_COPIED))));
            if (r >= 0) {
                EXPECT(model[u].data != NONE);
                model[u].data = NONE;
                untake(u);
            }
            if (r == -RATIO_ENOENT) EXPECT(model[u].data == NONE);
            if (r == -RATIO_EBUSY) EXPECT(model[u].data == IN_FLIGHT || model[u].zc);
            if (model[u].data == REAPED && !model[u].zc) EXPECT(r >= 0);
            break;
        }
        case 5: // notify, and ratio_close, which must refuse either driver's fds
            EXPECT(ratio_driver_notify(d) == 0);
            EXPECT(ratio_close(fds[8 + next(&in, 1) % 4]) == -RATIO_EBADF);
            break;
        case 6: { // stale and made-up handles
            int64_t handles[] = {stale, -1, (int64_t)next(&in, 8), d + (1ll << 32), d + 1};
            int64_t h = handles[next(&in, 1) % 5];
            struct ratio_op nop = {.opcode = RATIO_NOP};
            struct ratio_done done[1];
            // d + 1 is the other driver when both slots are on the same generation.
            if (h == d || h == other) break;
            EXPECT(ratio_driver_push(h, &nop, NULL, 0) == -RATIO_EBADF);
            EXPECT(ratio_driver_wait(h, 0) == -RATIO_EBADF);
            EXPECT(ratio_driver_reap(h, done, 1) == -RATIO_EBADF);
            EXPECT(ratio_driver_take(h, 0, NULL, 0) == -RATIO_EBADF);
            int n = ratio_driver_notify(h);
            EXPECT(n == -RATIO_EBADF || n == 0);
            EXPECT(ratio_driver_close(h) == -RATIO_EBADF);
            break;
        }
        case 7: { // feed or empty the fds so ops complete
            uint8_t bytes[64] = {0};
            int k = (int)(next(&in, 1) % 6);
            int fd = fds[k == 5 ? 12 : k];
            if (next(&in, 1) % 2) t_write(fd, bytes, (size_t)next(&in, 1) % 64 + 1);
            else t_read(fd, bytes, sizeof bytes);
            break;
        }
        case 9: { // lend a buffer, or give one back (free or return): the fuzzer's own, a freed one, another driver's
            int k = (int)(next(&in, 1) % NBUFS);
            if (next(&in, 1) % 2 && !bufs[k].id) {
                size_t len = (size_t)LENS[next(&in, 1) % 6];
                EXPECT(ratio_buf_alloc(d, len, &bufs[k].id, &bufs[k].ptr) == 0);
                EXPECT(bufs[k].id != 0 && bufs[k].id != dead && bufs[k].id != foreign);
                memset(bufs[k].ptr, 'L', len);
                bufs[k].size = len;
                bufs[k].held_by = -1;
                break;
            }
            uint64_t ids[] = {bufs[k].id, dead, foreign, next(&in, 8)};
            int which = (int)(next(&in, 1) % 4);
            // Its own id goes back by free or, on the owner's thread alike, by ratio_buf_return.
            int r = which == 0 && next(&in, 1) % 2 ? ratio_buf_return(ids[0]) : ratio_buf_free(d, ids[which]);
            if (which != 0) {
                EXPECT(r == -RATIO_ENOENT || (which == 3 && ids[3] == bufs[k].id));
                break;
            }
            // The model knows an op reaped only once its user has nothing else in flight.
            int u = bufs[k].held_by;
            EXPECT(r == (!bufs[k].id ? -RATIO_ENOENT : u < 0 || (model[u].data == REAPED && !model[u].zc) ? 0 : r));
            EXPECT(r != -RATIO_EBUSY || (u >= 0 && (model[u].data == IN_FLIGHT || model[u].zc)));
            EXPECT(r == 0 || r == -RATIO_EBUSY || r == -RATIO_ENOENT);
            if (r == 0) {
                if (u >= 0) model[u].data = NONE;
                dead = bufs[k].id;
                bufs[k].id = 0;
            }
            break;
        }
        case 10: { // push_buf: the bytes of a lent buffer, or of an id that names none
            static const uint32_t PLAIN[] = {RATIO_READ, RATIO_WRITE, RATIO_RECV, RATIO_SEND, RATIO_SEND_ZC, RATIO_RECV_DGRAM, RATIO_CONNECT};
            int k = (int)(next(&in, 1) % NBUFS), u = (int)(next(&in, 1) % NUSERS);
            uint32_t opcode = PLAIN[next(&in, 1) % 7];
            struct ratio_op op = {.user = USERS[u].user, .offset = UINT64_MAX, .fd = fds[next(&in, 1) % 5], .opcode = opcode};
            uint64_t ids[] = {bufs[k].id, dead, foreign};
            int which = (int)(next(&in, 1) % 3);
            size_t len = next(&in, 1) % 8 ? (size_t)next(&in, 4) % (bufs[k].size + 1) : bufs[k].size + 1;
            int r = ratio_driver_push_buf(d, &op, ids[which], len);
            EXPECT(r == 0 || r == -RATIO_EINVAL || r == -RATIO_ENOENT || r == -RATIO_EBUSY || r == -RATIO_EEXIST);
            EXPECT(r != 0 || (which == 0 && bufs[k].id && bufs[k].held_by < 0 && len <= bufs[k].size && opcode != RATIO_CONNECT &&
                              USERS[u].takes == ANY && model[u].data == NONE));
            EXPECT(r != -RATIO_ENOENT || which != 0 || !bufs[k].id);
            if (r == 0) {
                model[u].in_flight++;
                model[u].data = IN_FLIGHT;
                model[u].len = len;
                model[u].plain = 1;
                model[u].zc = opcode == RATIO_SEND_ZC;
                bufs[k].held_by = u;
            }
            break;
        }
        case 11: { // take_buf: lends an op's bytes back, or out under a new id
            int u = (int)(next(&in, 1) % NUSERS);
            uint64_t id;
            uint8_t *ptr;
            size_t size;
            // take_buf_msg now and then: a msg only for an op that reports one, flags it knows.
            struct ratio_msg msg;
            memset(&msg, 0xee, sizeof msg);
            int with_msg = (int)(next(&in, 1) % 2);
            int r = with_msg ? ratio_driver_take_buf_msg(d, USERS[u].user, &id, &ptr, &size, &msg, sizeof msg)
                             : ratio_driver_take_buf(d, USERS[u].user, &id, &ptr, &size);
            EXPECT(r < 0 || !with_msg || msg.reserved == 0xeeeeeeee || (msg.from.family == RATIO_AF_NONE && !(msg.flags & ~(RATIO_MSG_TRUNC | RATIO_MSG_COPIED))));
            EXPECT((r == -RATIO_ENOENT) == (model[u].data == NONE));
            EXPECT(r != -RATIO_EBUSY || model[u].data == IN_FLIGHT || model[u].zc);
            EXPECT(model[u].data == NONE || r == -RATIO_EBUSY || (r == -RATIO_EINVAL) == !model[u].plain);
            if (r < 0) break;
            EXPECT((size_t)r <= size);
            memset(ptr, 'T', size);
            model[u].data = NONE;
            int k = 0;
            while (k < NBUFS && !(bufs[k].id && bufs[k].held_by == u)) k++;
            if (k < NBUFS) {
                EXPECT(id == bufs[k].id && ptr == bufs[k].ptr && size == bufs[k].size);
                bufs[k].held_by = -1;
                break;
            }
            // A copying op's buffer, lent under a new id: kept if there is room, else given back.
            for (k = 0; k < NBUFS && bufs[k].id; k++) {}
            if (k == NBUFS) {
                EXPECT(ratio_buf_free(d, id) == 0);
                break;
            }
            bufs[k].id = id;
            bufs[k].ptr = ptr;
            bufs[k].size = size;
            bufs[k].held_by = -1;
            break;
        }
        case 8: // close mid-sequence: in-flight ops are cancelled, and their data leaks
            if (next(&in, 1) % 4) break;
            size_t held = 0;
            for (size_t u = 0; u < NUSERS; u++) held += model[u].data == NONE ? 0 : model[u].len + 1;
            // Now and then ratio_driver_drain, which must end every held op: fed or cancelled,
            // each completes within the 5 s drain() allows.
            if (next(&in, 1) % 2) EXPECT(ratio_driver_drain(d, 5000) == 0);
            else if (leaked + held > (1u << 30)) drain(d, fds);
            else leaked += held;
            free_lent(d);
            EXPECT(ratio_driver_close(d) == 0);
            EXPECT(ratio_driver_close(d) == -RATIO_EBADF);
            stale = d;
            memset(model, 0, sizeof model);
            // The driver's lent buffers went with it: their ids are dead.
            dead = bufs[0].id ? bufs[0].id : dead;
            memset(bufs, 0, sizeof bufs);
            cancels_in_flight = 0;
            d = open_driver((uint32_t)next(&in, 1) % 64 + 1, fds, 8);
            EXPECT(d != stale);
            __atomic_store_n(&current, d, __ATOMIC_RELAXED);
            break;
        }
    }
    drain(d, fds);
    free_lent(d);
    EXPECT(ratio_driver_close(d) == 0);
    // Every op on the other driver's fds has completed, so a notify is still there to wake it.
    EXPECT(ratio_driver_notify(other) == 0);
    EXPECT(ratio_driver_wait(other, 1) >= 0);
    EXPECT(ratio_buf_free(other, foreign) == 0);
    EXPECT(ratio_driver_close(other) == 0);
    for (int i = 0; i < 5; i++) t_close(fds[i]);
    t_close(fds[12]);
#ifndef _WIN32
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) {
        if (!open_before[fd / T_FD_STEP] && t_open(fd)) t_close(fd);
    }
#endif
    // An OPENAT with CREATE may have made the missing one too.
    t_unlink(PATHS[0].path);
    t_unlink(PATHS[1].path);
    return 0;
}
