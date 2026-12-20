// IOCP backend of the ratio driver ABI (driver.h), for Windows with mingw-w64 (clang or
// gcc). common.c keeps handles, owners, held data and push's checks; this file starts ops,
// waits and reaps, and gives the errors and socket helpers that posix.c gives elsewhere.
//
// driver.h's promises are axioms of Rattle's proofs. The checks that keep
// them true at any arguments are marked "axiom:".
//
// One completion port for the process ("shared"), not one per driver: Windows binds a
// handle to one port for life, and ratio moves sockets between workers, each with its own
// driver. Every handle an op touches is bound to the shared port, and each op's record
// names its driver. A router thread dequeues the shared port and reposts each completion
// to its driver's own port, which also takes notify's wake. A completion whose driver has
// closed frees its record and buffer there, once the OS is done with them. The router runs
// while any driver is open: the last close stops it, and the next open starts another.
//
// An fd is a HANDLE or SOCKET value as an int32_t: Windows keeps handles in 32 bits
// (sign-extended, so 64-bit and 32-bit processes can share them) and makes them multiples
// of 4, so an fd < 0 or not a multiple of 4 names nothing and gives -EBADF.
// CONTRACT.md, "IOCP", has the rest.

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <winternl.h>
// winsock's NO_DATA (a resolver error) would hide common.h's.
#undef NO_DATA

#include "common.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);

#ifndef NT_ERROR
#define NT_ERROR(status) ((ULONG)(status) >> 30 == 3)
#endif
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef STATUS_BUFFER_OVERFLOW
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005L)
#endif
#ifndef SIO_BASE_HANDLE
#define SIO_BASE_HANDLE _WSAIOR(IOC_WS2, 34)
#endif
// FileModeInformation, which tells a synchronous handle (ntifs.h).
#define FILE_MODE_INFORMATION_CLASS 16
#define SYNCHRONOUS_IO (0x10 | 0x20) // FILE_SYNCHRONOUS_IO_ALERT, _NONALERT

// Win32 and WSA errors -> the contract's. NTSTATUS results go through RtlNtStatusToDosError
// first. A native error with no row is -EIO.
static const struct {
    DWORD native;
    int ratio;
} ERRORS[] = {
    {ERROR_FILE_NOT_FOUND, RATIO_ENOENT},
    {ERROR_PATH_NOT_FOUND, RATIO_ENOENT},
    {ERROR_TOO_MANY_OPEN_FILES, RATIO_EMFILE},
    {ERROR_ACCESS_DENIED, RATIO_EACCES},
    {ERROR_INVALID_HANDLE, RATIO_EBADF},
    {ERROR_NOT_ENOUGH_MEMORY, RATIO_ENOMEM},
    {ERROR_OUTOFMEMORY, RATIO_ENOMEM},
    {ERROR_NOT_ENOUGH_QUOTA, RATIO_ENOMEM},
    {ERROR_WRITE_PROTECT, RATIO_EROFS},
    {ERROR_HANDLE_DISK_FULL, RATIO_ENOSPC},
    {ERROR_DISK_FULL, RATIO_ENOSPC},
    {ERROR_NOT_SUPPORTED, RATIO_EOPNOTSUPP},
    {ERROR_INVALID_FUNCTION, RATIO_EINVAL},
    {ERROR_INVALID_PARAMETER, RATIO_EINVAL},
    {ERROR_NEGATIVE_SEEK, RATIO_EINVAL},
    {ERROR_BROKEN_PIPE, RATIO_EPIPE},
    {ERROR_NO_DATA, RATIO_EPIPE},
    {ERROR_PIPE_NOT_CONNECTED, RATIO_EPIPE},
    {ERROR_DIRECTORY, RATIO_EISDIR},
    {ERROR_FILE_TOO_LARGE, RATIO_EFBIG},
    {ERROR_SEM_TIMEOUT, RATIO_ETIMEDOUT},
    {ERROR_OPERATION_ABORTED, RATIO_ECANCELED}, // also WSA_OPERATION_ABORTED
    {ERROR_NETNAME_DELETED, RATIO_ECONNRESET},  // a reset, as AFD reports it
    {ERROR_CONNECTION_REFUSED, RATIO_ECONNREFUSED},
    {ERROR_PORT_UNREACHABLE, RATIO_ECONNREFUSED},
    {ERROR_CONNECTION_ABORTED, RATIO_ECONNABORTED},
    {ERROR_NETWORK_UNREACHABLE, RATIO_ENETUNREACH},
    {ERROR_HOST_UNREACHABLE, RATIO_EHOSTUNREACH},
    {ERROR_GRACEFUL_DISCONNECT, RATIO_EPIPE},
    {WSAEINTR, RATIO_EINTR},
    {WSAEBADF, RATIO_EBADF},
    {WSAEACCES, RATIO_EACCES},
    {WSAEFAULT, RATIO_EINVAL},
    {WSAEINVAL, RATIO_EINVAL},
    {WSAEMFILE, RATIO_EMFILE},
    {WSAEWOULDBLOCK, RATIO_EAGAIN},
    {WSAEINPROGRESS, RATIO_EINPROGRESS},
    {WSAEALREADY, RATIO_EALREADY},
    {WSAENOTSOCK, RATIO_ENOTSOCK},
    {WSAEDESTADDRREQ, RATIO_EDESTADDRREQ},
    {WSAEMSGSIZE, RATIO_EMSGSIZE},
    {WSAENOPROTOOPT, RATIO_ENOPROTOOPT},
    {WSAEOPNOTSUPP, RATIO_EOPNOTSUPP},
    {WSAEAFNOSUPPORT, RATIO_EAFNOSUPPORT},
    {WSAEADDRINUSE, RATIO_EADDRINUSE},
    {WSAEADDRNOTAVAIL, RATIO_EADDRNOTAVAIL},
    {WSAENETDOWN, RATIO_ENETDOWN},
    {WSAENETUNREACH, RATIO_ENETUNREACH},
    {WSAENETRESET, RATIO_ECONNRESET},
    {WSAECONNABORTED, RATIO_ECONNABORTED},
    {WSAECONNRESET, RATIO_ECONNRESET},
    {WSAENOBUFS, RATIO_ENOBUFS},
    {WSAEISCONN, RATIO_EISCONN},
    {WSAENOTCONN, RATIO_ENOTCONN},
    {WSAESHUTDOWN, RATIO_EPIPE},
    {WSAETIMEDOUT, RATIO_ETIMEDOUT},
    {WSAECONNREFUSED, RATIO_ECONNREFUSED},
    {WSAEHOSTUNREACH, RATIO_EHOSTUNREACH},
    {WSANOTINITIALISED, RATIO_ENOSYS},
};

// A Win32 or WSA error, as -RATIO_E*.
int error_of(int native) {
    for (size_t i = 0; i < sizeof ERRORS / sizeof *ERRORS; i++) {
        if (ERRORS[i].native == (DWORD)native) return -ERRORS[i].ratio;
    }
    return -RATIO_EIO;
}

// What an op gives when its handle reports the end (ERROR_HANDLE_EOF, or a pipe whose
// writer closed, ERROR_BROKEN_PIPE): a read's 0, READABLE's "hung up", or an error.
#define END_FAILS INT32_MIN
// SEND_ZC is SEND here: every one is sent from a copy (common.h).
const int ZC_COPIES = 1;

static const int32_t AT_END[RATIO_OPCODES] = {
    [RATIO_NOP] = END_FAILS,
    [RATIO_READ] = 0,
    [RATIO_WRITE] = END_FAILS,
    [RATIO_ACCEPT] = END_FAILS,
    [RATIO_CONNECT] = END_FAILS,
    [RATIO_RECV] = 0,
    [RATIO_SEND] = END_FAILS,
    [RATIO_CLOSE] = END_FAILS,
    [RATIO_TIMEOUT] = END_FAILS,
    [RATIO_CANCEL] = END_FAILS,
    [RATIO_READABLE] = 1,
    [RATIO_SENDTO] = END_FAILS,
    [RATIO_RECVFROM] = 0,
    [RATIO_SEND_ZC] = END_FAILS,
    [RATIO_RECV_DGRAM] = 0,
    [RATIO_SENDMSG] = END_FAILS,
    [RATIO_RECVMSG] = 0,
    [RATIO_OPENAT] = END_FAILS,
    [RATIO_FSYNC] = END_FAILS,
    [RATIO_STATX] = END_FAILS,
    [RATIO_FTRUNCATE] = END_FAILS,
};

// The most queued ops a driver takes, as io_uring's limit.
#define MAX_ENTRIES 32768

// AFD's poll, which READABLE uses on sockets, as wepoll, mio and libuv do: Windows has no
// documented way to wait on a completion port for a socket to be readable.
#define IOCTL_AFD_POLL 0x00012024
#define AFD_POLL_RECEIVE 0x0001
#define AFD_POLL_SEND 0x0004
#define AFD_POLL_DISCONNECT 0x0008
#define AFD_POLL_ABORT 0x0010
#define AFD_POLL_LOCAL_CLOSE 0x0020
#define AFD_POLL_ACCEPT 0x0080
#define AFD_POLL_CONNECT_FAIL 0x0100
// POLLIN's meaning: data, a connection waiting, or a hang-up.
#define AFD_READABLE (AFD_POLL_RECEIVE | AFD_POLL_DISCONNECT | AFD_POLL_ABORT | AFD_POLL_ACCEPT | AFD_POLL_CONNECT_FAIL)
// A connect's end: connected (the socket can send), or failed.
#define AFD_CONNECTED (AFD_POLL_SEND | AFD_POLL_CONNECT_FAIL | AFD_POLL_ABORT)

struct afd_poll {
    LARGE_INTEGER timeout;
    ULONG handles;
    ULONG exclusive;
    struct {
        HANDLE handle;
        ULONG events;
        NTSTATUS status;
    } handle[1];
};

// Keys of a driver's own port (PORT_IO, PORT_NOTIFY, PORT_PENDING) and of the shared port
// (PORT_IO, ROUTER_STOP).
enum port_key {
    PORT_IO = 1,      // an op's completion
    PORT_NOTIFY = 2,  // notify's wake
    PORT_PENDING = 3, // a wake for completions the router couldn't repost (`pending`)
    ROUTER_STOP = 4,  // the last driver closed: the router exits, unless one opened since
};

struct link {
    struct link *prev, *next;
};

// One op the OS or a timer holds, from wait until its completion. Once its driver has
// closed, only the router touches a record still in the OS, and frees it.
struct io {
    OVERLAPPED ov; // first: the port hands back &ov
    struct link link;
    struct io *cancels; // on a target: the CANCELs waiting for its completion, linked
                        // through their own `cancels`
    uint32_t index;     // the driver's entry in `ports`, and its serial there: the router
    uint64_t serial;    // frees the record once they no longer match
    uint64_t user;
    uint32_t opcode;
    HANDLE handle;      // what CancelIoEx cancels: the op's fd, or the AFD device
    uint8_t *bytes;     // the op's held buffer, or NULL; the record's own once its driver closed
    size_t len;
    int64_t deadline;   // TIMEOUT: when it fires, in QueryPerformanceCounter ns
    int afd;            // READABLE went to AFD (a socket), not a zero-byte read
    int32_t fd;         // the op's fd
    int cut;            // a CLOSE on this driver closed `fd`: an error is the cut, -ECANCELED
    WSABUF buf;
    DWORD flags;
    struct afd_poll poll;
    uint32_t msg_flags; // RECVFROM, RECV_DGRAM: RATIO_MSG_TRUNC, for reaped
    struct io *pending; // on its driver's `pending` stack: the next record there
    DWORD moved;        // on that stack: the completion's byte count
};

// A pushed op, until wait starts it.
struct queued {
    struct ratio_op op;
    uint8_t *bytes;
    size_t len;
};

// A completion ready to reap. `held` bit 0: the op had data, so reaping it lets take free it;
// the bits above: its RATIO_MSG_* flags.
struct ready {
    uint64_t user;
    int32_t result;
    int held;
};

struct ratio_driver {
    struct shared shared; // first: common.c's part
    uint32_t index;
    uint64_t serial;
    HANDLE port;
    LONG notified; // a notify packet is in the port: later notifies coalesce into it
    int woken;     // a notify was dequeued and no wait that may block has used it yet

    struct queued *queue;
    uint32_t entries, queued;

    // Completions in reap order: [head, end). backend_room makes room for every op pushed
    // and not reaped (`owed`), so a completion never lacks a place.
    struct ready *ready;
    size_t ready_head, ready_end, ready_cap, owed;

    struct link ios;    // ops in the OS, in start order
    struct link timers; // TIMEOUTs not fired, in start order
    // Completions the router couldn't repost to `port`, newest first, linked through
    // `pending`: still in `ios` until wait finishes them. The router pushes (inside a
    // batch, see `routing`), the owner takes the whole stack.
    struct io *pending;
};

// Live drivers as the router finds them: written under `table_lock` by backend_open (a
// whole driver, released) and backend_close (NULL), read by the router without it. An
// io's serial against its driver's tells a reopened entry from the old one.
#define PORTS 1025
static struct ratio_driver *ports[PORTS];
static uint64_t last_serial;

// The router's batches, so close can free a driver without the router taking `table_lock`
// for each (THROUGHPUT_NERFS.md #19). Odd while a batch runs, even between; seq_cst on
// both sides, so of a close's NULL store and a batch's odd store one comes first:
//
//   | router                                   | close (under table_lock)                       |
//   |------------------------------------------|------------------------------------------------|
//   |                                          | CancelIoEx each record in d->ios               |
//   | routing++ (odd), seq_cst                 | ports[i] = NULL, seq_cst                       |
//   | d = ports[i]; d->serial; post to d->port, | e = routing; if e is odd, wait while           |
//   |   or push on d->pending                  |   routing == e                                 |
//   | routing++ (even), seq_cst                | drain d->port and d->pending, free d           |
//
// A batch that loaded d began before close's store, so close saw its odd value and waits
// for its end; a batch that begins after the store loads NULL, or a newer driver whose
// serial isn't the io's, and frees the record: so close walks d->ios, whose records the
// router frees once it can't find d, before the NULL. Close waits on one batch at most:
// the next can't see d. A ROUTER_STOP is handled between batches, under `table_lock`, so close,
// which waits under it, never waits on a router that waits for the lock.
static uint64_t routing;

// Made once, under `table_lock`, and never closed: every handle an op touched stays bound
// to the shared port for life, and the router may use them any time.
static HANDLE shared_port;
static HANDLE afd;

// The router's lifecycle, and the open drivers that keep it running, under `table_lock`.
// The last close posts ROUTER_STOP; the router, seeing it with no driver open, moves to
// STOPPED and exits. An open that finds it STOPPED starts a new one, which takes a stale
// ROUTER_STOP for nothing, since a driver is open.
static enum router { STOPPED, RUNNING } router;
static uint32_t drivers;

#ifdef RATIO_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): route fails this many reposts, as if
// PostQueuedCompletionStatus had, and the router started last has this thread id.
long ratio_test_failed_reposts;
DWORD ratio_test_router;
#define REPOST_FAILS() (__atomic_load_n(&ratio_test_failed_reposts, __ATOMIC_RELAXED) > 0 && __atomic_sub_fetch(&ratio_test_failed_reposts, 1, __ATOMIC_RELAXED) >= 0)
#define ROUTER_STARTED(id) __atomic_store_n(&ratio_test_router, (id), __ATOMIC_RELAXED)
#else
#define REPOST_FAILS() 0
#define ROUTER_STARTED(id) (void)(id)
#endif

// The handle an fd names, or NULL: no handle is negative or has its low two bits set.
static HANDLE handle_of(int32_t fd) {
    return fd < 0 || (fd & 3) ? NULL : (HANDLE)(intptr_t)fd;
}

static int fd_of(HANDLE h) {
    return (uintptr_t)h > INT32_MAX ? INT32_MAX : (int)(intptr_t)h;
}

// Winsock, and ConnectEx, which Windows hands out only through a socket.
static INIT_ONCE winsock_once = INIT_ONCE_STATIC_INIT;
static LPFN_CONNECTEX connect_ex;

static BOOL CALLBACK start_winsock(INIT_ONCE *once, void *param, void **context) {
    (void)once, (void)param, (void)context;
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return FALSE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    GUID guid = WSAID_CONNECTEX;
    DWORD n;
    int ok = s != INVALID_SOCKET && WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof guid, &connect_ex,
                                             sizeof connect_ex, &n, NULL, NULL) == 0;
    if (s != INVALID_SOCKET) closesocket(s);
    return ok;
}

static int winsock(void) {
    return InitOnceExecuteOnce(&winsock_once, start_winsock, NULL, NULL);
}

int sockets_ready(void) {
    return winsock();
}

static int64_t now_ns(void) {
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    int64_t f = frequency.QuadPart;
    return now.QuadPart / f * 1000000000 + now.QuadPart % f * 1000000000 / f;
}

static void link_tail(struct link *list, struct link *l) {
    l->prev = list->prev;
    l->next = list;
    list->prev->next = l;
    list->prev = l;
}

static void unlink_io(struct io *io) {
    io->link.prev->next = io->link.next;
    io->link.next->prev = io->link.prev;
}

static struct io *io_of(struct link *l) {
    return (struct io *)((char *)l - offsetof(struct io, link));
}

// Frees a record whose driver has closed, with the CANCELs waiting on it and its buffer:
// the held table that kept the buffer is gone.
static void free_orphan(struct io *io) {
    while (io->cancels) {
        struct io *next = io->cancels->cancels;
        free(io->cancels);
        io->cancels = next;
    }
    free(io->bytes);
    free(io);
}

// The router: hands each completion of the shared port to its driver's port, or frees
// its record if the driver has closed. Each batch inside `routing`, so backend_close,
// which waits for it, finds every packet posted to its port and every record on its
// `pending`.
// It exits through FreeLibraryAndExitThread, dropping the hold start_router took on this
// module, so a DLL unloaded after its last driver closed never runs code that is gone.
static DWORD WINAPI route(void *module) {
    for (int stop = 0; !stop;) {
        OVERLAPPED_ENTRY got[64];
        ULONG n = 0;
        if (!GetQueuedCompletionStatusEx(shared_port, got, 64, &n, INFINITE, FALSE)) continue;
        struct io *orphans = NULL;
        int stopping = 0;
        __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        for (ULONG i = 0; i < n; i++) {
            struct io *io = (struct io *)got[i].lpOverlapped;
            stopping |= got[i].lpCompletionKey == ROUTER_STOP;
            // A packet that names no entry of `ports` isn't ratio's (the caller's own I/O on
            // a bound handle, against CONTRACT.md's IOCP rules): left alone, never freed.
            if (got[i].lpCompletionKey != PORT_IO || !io || io->index >= PORTS) continue;
            struct ratio_driver *d = __atomic_load_n(&ports[io->index], __ATOMIC_SEQ_CST);
            if (d && d->serial != io->serial) d = NULL;
            if (!d) {
                io->link.next = (struct link *)orphans;
                orphans = io;
            } else if (REPOST_FAILS() || !PostQueuedCompletionStatus(d->port, got[i].dwNumberOfBytesTransferred, PORT_IO, &io->ov)) {
                // Its port is out of memory: the record stays in the driver's `ios`, and goes
                // on its `pending` for wait to finish. The wake is a try: without it, the
                // driver's next packet or timer finds the record.
                io->moved = got[i].dwNumberOfBytesTransferred;
                io->pending = __atomic_load_n(&d->pending, __ATOMIC_RELAXED);
                while (!__atomic_compare_exchange_n(&d->pending, &io->pending, io, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
                PostQueuedCompletionStatus(d->port, 0, PORT_PENDING, NULL);
            }
        }
        __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        if (stopping) {
            lock_table();
            stop = !drivers;
            if (stop) router = STOPPED;
            unlock_table();
        }
        while (orphans) {
            struct io *next = (struct io *)orphans->link.next;
            free_orphan(orphans);
            orphans = next;
        }
    }
    FreeLibraryAndExitThread(module, 0);
    return 0;
}

// Under `table_lock`: makes the shared port, once, and starts the router if it is stopped.
// The router holds this module (the DLL, or the program it is linked into) until it exits.
static int start_router(void) {
    if (!shared_port) {
        HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
        if (!port) return error_of((int)GetLastError());
        keep_driver_fd(fd_of(port));
        __atomic_store_n(&shared_port, port, __ATOMIC_RELEASE);
    }
    if (router == RUNNING) return 0;
    HMODULE module;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(uintptr_t)route, &module)) {
        return error_of((int)GetLastError());
    }
    DWORD id;
    HANDLE thread = CreateThread(NULL, 0, route, module, 0, &id);
    if (!thread) {
        FreeLibrary(module);
        return -RATIO_ENOMEM;
    }
    CloseHandle(thread);
    ROUTER_STARTED(id);
    router = RUNNING;
    return 0;
}

// The AFD device that READABLE's polls go through, opened at the first and kept.
static HANDLE afd_device(void) {
    HANDLE h = __atomic_load_n(&afd, __ATOMIC_ACQUIRE);
    if (h) return h;
    lock_table();
    if (!afd) {
        static WCHAR name[] = L"\\Device\\Afd\\Ratio";
        UNICODE_STRING path = {sizeof name - sizeof *name, sizeof name, name};
        OBJECT_ATTRIBUTES attributes = {.Length = sizeof attributes, .ObjectName = &path};
        IO_STATUS_BLOCK status;
        HANDLE device = NULL;
        NTSTATUS r = NtCreateFile(&device, SYNCHRONIZE, &attributes, &status, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  FILE_OPEN, 0, NULL, 0);
        if (!NT_ERROR(r) && CreateIoCompletionPort(device, shared_port, PORT_IO, 0)) {
            keep_driver_fd(fd_of(device));
            __atomic_store_n(&afd, device, __ATOMIC_RELEASE);
        } else if (!NT_ERROR(r)) {
            CloseHandle(device);
        }
    }
    h = afd;
    unlock_table();
    return h;
}

static void free_driver(struct ratio_driver *d) {
    free(d->ready);
    free(d->queue);
    if (d->port) CloseHandle(d->port);
    free(d);
}

// fds: the driver's port, and the shared port, so push refuses ops on either.
struct shared *backend_open(uint32_t entries, int *err) {
    if (entries == 0 || entries > MAX_ENTRIES) {
        *err = -RATIO_EINVAL;
        return NULL;
    }
    uint32_t index = 0;
    while (index < PORTS && ports[index]) index++;
    *err = !winsock() ? -RATIO_ENOSYS : index == PORTS ? -RATIO_EMFILE : 0;
    if (*err) return NULL;
    struct ratio_driver *d = calloc(1, sizeof *d);
    if (!d || !(d->queue = calloc(entries, sizeof *d->queue))) {
        free(d);
        *err = -RATIO_ENOMEM;
        return NULL;
    }
    d->entries = entries;
    d->ios.prev = d->ios.next = &d->ios;
    d->timers.prev = d->timers.next = &d->timers;
    d->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    *err = !d->port ? error_of((int)GetLastError()) : start_router();
    if (*err) {
        free_driver(d);
        return NULL;
    }
    d->shared.fds[0] = fd_of(d->port);
    d->shared.fds[1] = fd_of(shared_port);
    d->index = index;
    d->serial = ++last_serial;
    __atomic_store_n(&ports[index], d, __ATOMIC_RELEASE);
    drivers++;
    return &d->shared;
}

// Close, under `table_lock`: once the router's batch that may have found this driver ends
// (`routing`), it can't reach it. The OS keeps going with the ops it holds, so each is
// cancelled and its record, with its buffer, left to the router, which frees it when its
// completion comes. Those already posted to the port, or on `pending`, are freed here. The
// last driver to close stops the router; if the post fails it runs on.
void backend_close(struct shared *s) {
    struct ratio_driver *d = (struct ratio_driver *)s;
    // Cancel while the router still finds this driver: it reposts a record that completes
    // now, never frees it, so the walk reads no freed link. Once the entry is NULL it may.
    for (struct link *l = d->ios.next; l != &d->ios; l = l->next) {
        struct io *io = io_of(l);
        CancelIoEx(io->handle, &io->ov);
    }
    __atomic_store_n(&ports[d->index], NULL, __ATOMIC_SEQ_CST);
    uint64_t batch = __atomic_load_n(&routing, __ATOMIC_SEQ_CST);
    while (batch % 2 && __atomic_load_n(&routing, __ATOMIC_SEQ_CST) == batch) SwitchToThread();
    if (!--drivers) PostQueuedCompletionStatus(shared_port, 0, ROUTER_STOP, NULL);
    OVERLAPPED_ENTRY got[64];
    ULONG n;
    while (GetQueuedCompletionStatusEx(d->port, got, 64, &n, 0, FALSE)) {
        for (ULONG i = 0; i < n; i++) {
            if (got[i].lpCompletionKey == PORT_IO) free_orphan((struct io *)got[i].lpOverlapped);
        }
    }
    for (struct io *io = __atomic_exchange_n(&d->pending, NULL, __ATOMIC_ACQUIRE), *next; io; io = next) {
        next = io->pending;
        free_orphan(io);
    }
    while (d->timers.next != &d->timers) {
        struct io *io = io_of(d->timers.next);
        unlink_io(io);
        free(io);
    }
    free_driver(d);
}

int backend_notify(struct shared *s) {
    struct ratio_driver *d = (struct ratio_driver *)s;
    if (InterlockedExchange(&d->notified, 1) || PostQueuedCompletionStatus(d->port, 0, PORT_NOTIFY, NULL)) return 0;
    InterlockedExchange(&d->notified, 0);
    return error_of((int)GetLastError());
}

int backend_room(struct shared *s, const struct ratio_op *op) {
    (void)op;
    struct ratio_driver *d = (struct ratio_driver *)s;
    if (d->queued == d->entries) return -RATIO_EBUSY;
    if (d->owed < d->ready_cap) return 0;
    size_t cap = d->ready_cap ? 2 * d->ready_cap : 64;
    struct ready *grown = realloc(d->ready, cap * sizeof *grown);
    if (!grown) return -RATIO_ENOMEM;
    d->ready = grown;
    d->ready_cap = cap;
    return 0;
}

void backend_queue(struct shared *s, const struct ratio_op *op, struct held *held) {
    struct ratio_driver *d = (struct ratio_driver *)s;
    d->queue[d->queued++] = (struct queued){*op, held ? held->bytes : NULL, held ? held->len : 0};
    d->owed++;
}

// Queues a completion for reap; backend_room made room for it.
static void complete(struct ratio_driver *d, uint64_t user, int32_t result, int held) {
    if (d->ready_end == d->ready_cap) {
        memmove(d->ready, d->ready + d->ready_head, (d->ready_end - d->ready_head) * sizeof *d->ready);
        d->ready_end -= d->ready_head;
        d->ready_head = 0;
    }
    d->ready[d->ready_end++] = (struct ready){user, result, held};
}

// An op's result for a native error: the end of a handle is a read's 0 or READABLE's
// hang-up, not an error.
static int32_t failed(uint32_t opcode, DWORD native) {
    int end = native == ERROR_HANDLE_EOF || native == ERROR_BROKEN_PIPE;
    return end && AT_END[opcode] != END_FAILS ? AT_END[opcode] : error_of((int)native);
}

// Binds a handle to the shared port. One already bound gives ERROR_INVALID_PARAMETER: to
// this port, unless the caller bound it to its own (CONTRACT.md, "IOCP").
static int32_t bind_port(HANDLE h) {
    if (CreateIoCompletionPort(h, shared_port, PORT_IO, 0) || GetLastError() == ERROR_INVALID_PARAMETER) return 0;
    return error_of((int)GetLastError());
}

#define STARTED INT32_MIN

// An NT call's outcome. The port gets a packet for every status but an error's, so all
// others are STARTED, warnings included (kernel32's ReadFile would give FALSE for a
// warning, whose packet comes all the same).
static int32_t started(uint32_t opcode, NTSTATUS status) {
    return NT_ERROR(status) ? failed(opcode, RtlNtStatusToDosError(status)) : STARTED;
}

// A Winsock call's outcome: Winsock queues no packet for a call that fails at once, but
// for WSAEMSGSIZE, a datagram truncated at once: that is NT's warning
// STATUS_BUFFER_OVERFLOW, and its packet comes as any warning's does.
static int32_t wsa_started(uint32_t opcode, int ok) {
    int e = ok ? 0 : WSAGetLastError();
    int datagram = opcode == RATIO_RECVFROM || opcode == RATIO_RECV_DGRAM || opcode == RATIO_RECVMSG;
    return ok || e == WSA_IO_PENDING || (e == WSAEMSGSIZE && datagram) ? STARTED : failed(opcode, (DWORD)e);
}

// Polls socket `s` through AFD for `events` (and its local close), as READABLE and a Unix
// CONNECT wait: STARTED, or the op's result, or -ENOTSOCK if `s` has no AFD base handle.
static int32_t afd_poll(struct io *io, SOCKET s, ULONG events) {
    SOCKET base;
    DWORD n;
    if (WSAIoctl(s, SIO_BASE_HANDLE, NULL, 0, &base, sizeof base, &n, NULL, NULL) != 0) return -RATIO_ENOTSOCK;
    HANDLE device = afd_device();
    if (!device) return -RATIO_ENOSYS;
    io->afd = 1;
    io->handle = device;
    io->poll = (struct afd_poll){.timeout.QuadPart = INT64_MAX, .handles = 1};
    io->poll.handle[0].handle = (HANDLE)base;
    io->poll.handle[0].events = events | AFD_POLL_LOCAL_CLOSE;
    return started(io->opcode, NtDeviceIoControlFile(device, NULL, NULL, &io->ov, (IO_STATUS_BLOCK *)&io->ov.Internal,
                                                     IOCTL_AFD_POLL, &io->poll, sizeof io->poll, &io->poll, sizeof io->poll));
}

// Starts an op as overlapped I/O. Returns STARTED, after which exactly one packet for it
// reaches the shared port, or the op's result, if the OS refused it at once.
static int32_t overlap(struct io *io, int32_t fd, uint64_t offset) {
    HANDLE h = handle_of(fd);
    if (!h) return -RATIO_EBADF;
    io->handle = h;
    SOCKET s = (SOCKET)h;
    int32_t r;
    switch (io->opcode) {
    case RATIO_READABLE: {
        // A socket's readiness comes from AFD; any other handle's from a zero-byte read.
        if ((r = afd_poll(io, s, AFD_READABLE)) != -RATIO_ENOTSOCK) return r;
    }
    // fall through
    case RATIO_READ:
    case RATIO_WRITE: {
        // axiom: an op on a synchronous handle would block the owner, so it is refused.
        ULONG mode;
        IO_STATUS_BLOCK status;
        NTSTATUS q = NtQueryInformationFile(h, &status, &mode, sizeof mode, (FILE_INFORMATION_CLASS)FILE_MODE_INFORMATION_CLASS);
        if (NT_ERROR(q)) return failed(io->opcode, RtlNtStatusToDosError(q));
        if (mode & SYNCHRONOUS_IO) return -RATIO_EINVAL;
        if ((r = bind_port(h))) return r;
        // -1, the current position: an overlapped file has none, so a WRITE appends
        // (FILE_WRITE_TO_END_OF_FILE) and a READ fails. Pipes and sockets ignore the
        // offset, but Windows refuses a READ at -1 on them too, so it reads at 0.
        int current = offset == UINT64_MAX && io->opcode == RATIO_READ;
        if (current && GetFileType(h) == FILE_TYPE_DISK) return -RATIO_EINVAL;
        LARGE_INTEGER at = {.QuadPart = current ? 0 : (LONGLONG)offset};
        IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)&io->ov.Internal;
        void *bytes = io->bytes ? (void *)io->bytes : (void *)&io->flags;
        return started(io->opcode, io->opcode == RATIO_WRITE
                                       ? NtWriteFile(h, NULL, NULL, &io->ov, iosb, bytes, (ULONG)io->len, &at, NULL)
                                       : NtReadFile(h, NULL, NULL, &io->ov, iosb, bytes, (ULONG)io->len, &at, NULL));
    }
    // SEND_ZC is SEND: Winsock has no zero-copy send with a notification of its own.
    // RECV_DGRAM is RECV: a datagram it cuts ends with STATUS_BUFFER_OVERFLOW (outcome).
    case RATIO_RECV:
    case RATIO_RECV_DGRAM:
    case RATIO_SEND:
    case RATIO_SEND_ZC: {
        if ((r = bind_port(h))) return r;
        io->buf = (WSABUF){(ULONG)io->len, (char *)io->bytes};
        int sends = io->opcode == RATIO_SEND || io->opcode == RATIO_SEND_ZC;
        return wsa_started(io->opcode, (sends ? WSASend(s, &io->buf, 1, NULL, 0, &io->ov, NULL)
                                              : WSARecv(s, &io->buf, 1, NULL, &io->flags, &io->ov, NULL)) == 0);
    }
    // SENDMSG and RECVMSG are SENDTO and RECVFROM: to_control refused any metadata at push, and
    // a SENDMSG to a connected socket's peer names none.
    case RATIO_SENDTO:
    case RATIO_RECVFROM:
    case RATIO_SENDMSG:
    case RATIO_RECVMSG: {
        // The head's sockaddr and its length stay put until the packet comes.
        struct head *head = (struct head *)io->bytes;
        if ((r = bind_port(h))) return r;
        io->buf = (WSABUF){(ULONG)io->len, (char *)io->bytes + OPCODES[io->opcode].head};
        struct sockaddr *addr = head->addr_len ? (struct sockaddr *)head->addr : NULL;
        int sends = io->opcode == RATIO_SENDTO || io->opcode == RATIO_SENDMSG;
        return wsa_started(io->opcode, (sends ? WSASendTo(s, &io->buf, 1, NULL, 0, addr, head->addr_len, &io->ov, NULL)
                                              : WSARecvFrom(s, &io->buf, 1, NULL, &io->flags, addr, (INT *)&head->addr_len, &io->ov, NULL)) == 0);
    }
    case RATIO_CONNECT: {
        if ((r = bind_port(h))) return r;
        // ConnectEx is TCP's: a Unix socket connects non-blocking, as mio does, and waits
        // through AFD until it can send (connected) or the connect failed. Only a Unix
        // socket's mode is touched: it ends blocking, as ratio_socket makes it. A Unix
        // address on another socket fails, as connect(2) fails it on Linux.
        if (((struct sockaddr *)io->bytes)->sa_family == AF_UNIX) {
            WSAPROTOCOL_INFOW info;
            int info_len = sizeof info;
            if (getsockopt(s, SOL_SOCKET, SO_PROTOCOL_INFOW, (char *)&info, &info_len) != 0) return error_of(WSAGetLastError());
            if (info.iAddressFamily != AF_UNIX) return -RATIO_EAFNOSUPPORT;
            u_long on = 1, off = 0;
            if (ioctlsocket(s, FIONBIO, &on) != 0) return error_of(WSAGetLastError());
            int e = connect(s, (struct sockaddr *)io->bytes, (int)io->len) == 0 ? 0 : WSAGetLastError();
            ioctlsocket(s, FIONBIO, &off);
            if (e != WSAEWOULDBLOCK) return e ? error_of(e) : 0;
            return afd_poll(io, s, AFD_CONNECTED);
        }
        // ConnectEx wants a bound socket: bind it to any address of the family, unless it is.
        struct sockaddr_storage any = {.ss_family = ((struct sockaddr *)io->bytes)->sa_family};
        int any_len = any.ss_family == AF_INET6 ? (int)sizeof(struct sockaddr_in6) : (int)sizeof(struct sockaddr_in);
        if (bind(s, (struct sockaddr *)&any, any_len) != 0 && WSAGetLastError() != WSAEINVAL) return error_of(WSAGetLastError());
        return wsa_started(io->opcode, connect_ex(s, (struct sockaddr *)io->bytes, (int)io->len, NULL, 0, NULL, &io->ov));
    }
    }
    return -RATIO_EINVAL;
}

// The result of an op whose packet came, from its status and byte count.
static int32_t outcome(struct io *io, DWORD bytes) {
    NTSTATUS status = (NTSTATUS)io->ov.Internal;
    if (NT_ERROR(status)) return io->cut ? -RATIO_ECANCELED : failed(io->opcode, RtlNtStatusToDosError(status));
    switch (io->opcode) {
    case RATIO_READABLE:
        // AFD's events that mean readable; a poll that only a local close ended was cut off
        // by it, -ECANCELED like any op a CLOSE cuts off (CONTRACT.md §10).
        if (!io->afd) return 1;
        return io->poll.handle[0].events & AFD_READABLE ? (int32_t)(io->poll.handle[0].events & AFD_READABLE) : -RATIO_ECANCELED;
    case RATIO_CONNECT: {
        if (!io->afd) {
            setsockopt((SOCKET)io->handle, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0);
            return 0;
        }
        // A Unix connect's poll: connected, failed (the socket's error), or cut off.
        ULONG events = io->poll.handle[0].events;
        int err = 0, len = sizeof err;
        if (events & AFD_POLL_SEND) return 0;
        if (!(events & AFD_CONNECTED)) return -RATIO_ECANCELED;
        getsockopt((SOCKET)handle_of(io->fd), SOL_SOCKET, SO_ERROR, (char *)&err, &len);
        return err ? error_of(err) : -RATIO_ECONNREFUSED;
    }
    case RATIO_RECVFROM:
    case RATIO_RECV_DGRAM:
    case RATIO_RECVMSG:
        // A datagram longer than the buffer ends with NT's warning, its head received.
        io->msg_flags = status == STATUS_BUFFER_OVERFLOW ? RATIO_MSG_TRUNC : 0;
        return (int32_t)bytes;
    default:
        return (int32_t)bytes;
    }
}

// Delivers an op's completion, and those of the CANCELs that waited for it: 0 if it was
// cancelled, -EALREADY if it ran to its own result anyway.
static void finish(struct ratio_driver *d, struct io *io, int32_t result) {
    unlink_io(io);
    complete(d, io->user, result, (io->bytes != NULL) | (int)io->msg_flags << 1);
    while (io->cancels) {
        struct io *next = io->cancels->cancels;
        complete(d, io->cancels->user, result == -RATIO_ECANCELED ? 0 : -RATIO_EALREADY, 0);
        free(io->cancels);
        io->cancels = next;
    }
    free(io);
}

// CANCEL: the target is the op with data under `target` if one is in flight, else the
// first op in flight with that user.
static void cancel(struct ratio_driver *d, uint64_t user, uint64_t target) {
    struct io *found = NULL;
    struct link *lists[] = {&d->ios, &d->timers};
    for (int k = 0; k < 2 && !(found && found->bytes); k++) {
        for (struct link *l = lists[k]->next; l != lists[k]; l = l->next) {
            struct io *io = io_of(l);
            if (io->user != target) continue;
            if (!found || io->bytes) found = io;
            if (io->bytes) break;
        }
    }
    struct io *waiter = found && found->opcode != RATIO_TIMEOUT ? calloc(1, sizeof *waiter) : NULL;
    if (!found) {
        complete(d, user, -RATIO_ENOENT, 0);
    } else if (found->opcode == RATIO_TIMEOUT) {
        finish(d, found, -RATIO_ECANCELED);
        complete(d, user, 0, 0);
    } else if (!waiter) {
        complete(d, user, -RATIO_ENOMEM, 0);
    } else if (CancelIoEx(found->handle, &found->ov)) {
        waiter->user = user;
        waiter->cancels = found->cancels;
        found->cancels = waiter;
    } else {
        // Done already: its packet is on its way.
        free(waiter);
        complete(d, user, -RATIO_ENOENT, 0);
    }
}

// Closes a socket or another handle.
static int32_t close_fd(int32_t fd) {
    HANDLE h = handle_of(fd);
    if (!h) return -RATIO_EBADF;
    if (closesocket((SOCKET)h) == 0) return 0;
    if (WSAGetLastError() != WSAENOTSOCK) return error_of(WSAGetLastError());
    return CloseHandle(h) ? 0 : error_of((int)GetLastError());
}

// ACCEPT never waits: the listener is made non-blocking (each time: it is cheap), and the
// new socket blocking, as accept(2) gives it, and not inherited.
static int32_t accept_now(int32_t fd) {
    HANDLE h = handle_of(fd);
    if (!h) return -RATIO_EBADF;
    u_long on = 1, off = 0;
    if (ioctlsocket((SOCKET)h, FIONBIO, &on) != 0) return error_of(WSAGetLastError());
    SOCKET s = accept((SOCKET)h, NULL, NULL);
    if (s == INVALID_SOCKET) return error_of(WSAGetLastError());
    if ((uintptr_t)s > INT32_MAX) {
        closesocket(s);
        return -RATIO_EMFILE;
    }
    ioctlsocket(s, FIONBIO, &off);
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    return (int32_t)s;
}

// Starts one queued op: at once for those the OS doesn't hold, as a timer, or as
// overlapped I/O.
static void start(struct ratio_driver *d, const struct queued *q) {
    const struct ratio_op *op = &q->op;
    int held = q->bytes != NULL;
    switch (op->opcode) {
    case RATIO_NOP:
        complete(d, op->user, 0, held);
        return;
    case RATIO_CLOSE: {
        // The OS aborts the handle's I/O, each op with an error of its own (a socket's recv:
        // STATUS_CONNECTION_ABORTED): this driver's are cut off, -ECANCELED (CONTRACT.md §10).
        int32_t r = close_fd(op->fd);
        for (struct link *l = d->ios.next; l != &d->ios && r == 0; l = l->next) io_of(l)->cut |= io_of(l)->fd == op->fd;
        complete(d, op->user, r, held);
        return;
    }
    case RATIO_ACCEPT:
        complete(d, op->user, accept_now(op->fd), held);
        return;
    case RATIO_CANCEL:
        cancel(d, op->user, op->addr);
        return;
    // Files (2.5) need handles opened overlapped, which no fd here names yet (CONTRACT.md, "IOCP").
    case RATIO_OPENAT:
    case RATIO_FSYNC:
    case RATIO_STATX:
    case RATIO_FTRUNCATE:
        complete(d, op->user, -RATIO_EOPNOTSUPP, held);
        return;
    }
    struct io *io = malloc(sizeof *io);
    if (!io) {
        complete(d, op->user, -RATIO_ENOMEM, held);
        return;
    }
    *io = (struct io){.index = d->index, .serial = d->serial, .user = op->user, .opcode = op->opcode, .bytes = q->bytes, .len = q->len, .fd = op->fd};
    if (op->opcode == RATIO_TIMEOUT) {
        int64_t when[2];
        memcpy(when, q->bytes, sizeof when);
        if (when[0] < 0 || when[1] < 0 || when[1] >= 1000000000) {
            free(io);
            complete(d, op->user, -RATIO_EINVAL, held);
            return;
        }
        int64_t now = now_ns();
        io->deadline = when[0] > (INT64_MAX - now - when[1]) / 1000000000 ? INT64_MAX : now + when[0] * 1000000000 + when[1];
        link_tail(&d->timers, &io->link);
        return;
    }
    int32_t r = overlap(io, op->fd, op->opcode == RATIO_READ || op->opcode == RATIO_WRITE ? op->offset : 0);
    if (r == STARTED) {
        link_tail(&d->ios, &io->link);
        return;
    }
    free(io);
    complete(d, op->user, r, held);
}

// Fires the timers that are due, and gives the milliseconds until the next, or INFINITE.
static DWORD fire_timers(struct ratio_driver *d) {
    int64_t now = now_ns(), next = INT64_MAX;
    for (struct link *l = d->timers.next, *after; l != &d->timers; l = after) {
        after = l->next;
        struct io *io = io_of(l);
        if (io->deadline <= now) finish(d, io, -RATIO_ETIME);
        else if (io->deadline < next) next = io->deadline;
    }
    if (next == INT64_MAX) return INFINITE;
    int64_t ms = (next - now + 999999) / 1000000;
    return ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
}

// Takes up to 64 packets from the driver's port, waiting up to `timeout` ms for the first,
// then the completions the router couldn't repost. Returns how many packets, or -RATIO_E*.
static int dequeue(struct ratio_driver *d, DWORD timeout) {
    OVERLAPPED_ENTRY got[64];
    ULONG n = 0;
    if (!GetQueuedCompletionStatusEx(d->port, got, 64, &n, timeout, FALSE) && GetLastError() != WAIT_TIMEOUT) {
        return error_of((int)GetLastError());
    }
    for (ULONG i = 0; i < n; i++) {
        struct io *io = (struct io *)got[i].lpOverlapped;
        switch (got[i].lpCompletionKey) {
        case PORT_IO:
            finish(d, io, outcome(io, got[i].dwNumberOfBytesTransferred));
            break;
        case PORT_NOTIFY:
            InterlockedExchange(&d->notified, 0);
            d->woken = 1;
            break;
        }
    }
    // After the packets, so a PORT_PENDING wake finds the records it was posted for.
    for (struct io *io = __atomic_exchange_n(&d->pending, NULL, __ATOMIC_ACQUIRE), *next; io; io = next) {
        next = io->pending;
        finish(d, io, outcome(io, io->moved));
    }
    return (int)n;
}

int ratio_driver_wait(int64_t handle, uint32_t min_complete) {
    return ratio_driver_wait_min(handle, min_complete, 0, -1);
}

uint64_t ratio_clock_ns(void) {
    return (uint64_t)now_ns();
}

// Waits are in milliseconds: one that would hold a ready completion for less than a
// millisecond more ends at once, as the contract allows; max_ns is waited out in full, rounded
// up to a millisecond.
int ratio_driver_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t started = d->queued;
    d->queued = 0;
    for (uint32_t i = 0; i < started; i++) start(d, &d->queue[i]);
    int64_t begun = now_ns(), gather = begun + (int64_t)min_usec * 1000;
    int64_t end = max_ns >= 0 && max_ns < INT64_MAX - begun ? begun + max_ns : INT64_MAX;
    for (;;) {
        int n;
        while ((n = dequeue(d, 0)) == 64) {}
        if (n < 0) return n;
        DWORD timeout = fire_timers(d);
        size_t ready = d->ready_end - d->ready_head + (size_t)d->woken;
        int64_t now = now_ns();
        if (ready >= min_complete || now >= end) break;
        int64_t left = end == INT64_MAX ? INFINITE : (end - now + 999999) / 1000000;
        int64_t held = min_usec && ready ? (gather > now ? (gather - now) / 1000000 : 0) : left;
        if (held < left) left = held;
        if (left == 0) break;
        if (left < (int64_t)timeout) timeout = (DWORD)left;
        if ((n = dequeue(d, timeout)) < 0) return n;
    }
    // A notify counts toward min_complete once, and only a wait that may block uses it up.
    if (min_complete) d->woken = 0;
    return (int)started;
}

int ratio_driver_reap(int64_t handle, struct ratio_done *out, size_t cap) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    size_t n = 0;
    for (; d->ready_head < d->ready_end && n < cap && n < INT32_MAX; n++) {
        struct ready r = d->ready[d->ready_head++];
        if (r.held & 1) reaped(&d->shared, r.user, r.result, (uint32_t)r.held >> 1);
        out[n] = (struct ratio_done){.user = r.user, .result = r.result, .flags = 0};
    }
    if (d->ready_head == d->ready_end) d->ready_head = d->ready_end = 0;
    d->owed -= n;
    return (int)n;
}

int ratio_close(int32_t fd) {
    if (!winsock()) return -RATIO_ENOSYS;
    lock_table();
    // Under the lock, so no driver opens or closes the handle between check and close.
    int result = any_driver_fd(fd) ? -RATIO_EBADF : close_fd(fd);
    unlock_table();
    return result;
}
