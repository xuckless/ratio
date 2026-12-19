// What driver_test.c and driver_fuzz.c need from the OS besides the driver: pipes, socket
// pairs, plain reads and writes, and finding the fds a driver opened. POSIX, or Windows,
// where an fd is a HANDLE or SOCKET value (CONTRACT.md, "IOCP"): pipes are overlapped named
// pipes, socket pairs loopback TCP, and reads and writes never block.

#ifndef RATIO_TEST_OS_H
#define RATIO_TEST_OS_H

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
// Handle values are multiples of 4; a fresh process has a few hundred.
#define T_FD_STEP 4
#define T_FD_END 65536

static inline void t_init(void) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
}

static inline HANDLE t_handle(int fd) {
    return (HANDLE)(intptr_t)fd;
}

static inline int t_open(int fd) {
    DWORD flags;
    return GetHandleInformation(t_handle(fd), &flags) != 0;
}

// An overlapped pipe, read end first.
static inline int t_pipe(int fds[2]) {
    static LONG count;
    char name[64];
    snprintf(name, sizeof name, "\\\\.\\pipe\\ratio-test-%lu-%ld", GetCurrentProcessId(), InterlockedIncrement(&count));
    HANDLE r = CreateNamedPipeA(name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, NULL);
    if (r == INVALID_HANDLE_VALUE) return -1;
    HANDLE w = CreateFileA(name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (w == INVALID_HANDLE_VALUE) {
        CloseHandle(r);
        return -1;
    }
    fds[0] = (int)(intptr_t)r;
    fds[1] = (int)(intptr_t)w;
    return 0;
}

// One read or write that doesn't block: what the handle takes or has now. The event's low
// bit keeps the completion off any port the driver bound the handle to.
static inline long t_io(int fd, void *bytes, size_t n, int write) {
    u_long ready = 0;
    if (ioctlsocket((SOCKET)fd, FIONREAD, &ready) == 0) {
        int r = write ? send((SOCKET)fd, bytes, (int)n, 0) : recv((SOCKET)fd, bytes, (int)n, 0);
        return r == SOCKET_ERROR ? -1 : r;
    }
    HANDLE event = CreateEventA(NULL, TRUE, FALSE, NULL);
    OVERLAPPED ov = {.hEvent = (HANDLE)((uintptr_t)event | 1)};
    BOOL ok = write ? WriteFile(t_handle(fd), bytes, (DWORD)n, NULL, &ov) : ReadFile(t_handle(fd), bytes, (DWORD)n, NULL, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) CancelIoEx(t_handle(fd), &ov);
    DWORD done = 0;
    ok = (ok || GetLastError() == ERROR_IO_PENDING) && GetOverlappedResult(t_handle(fd), &ov, &done, TRUE);
    CloseHandle(event);
    return ok || done ? (long)done : -1;
}

static inline long t_write(int fd, const void *bytes, size_t n) {
    return t_io(fd, (void *)bytes, n, 1);
}

static inline long t_read(int fd, void *bytes, size_t n) {
    return t_io(fd, bytes, n, 0);
}

static inline int t_dup(int fd) {
    HANDLE copy;
    if (!DuplicateHandle(GetCurrentProcess(), t_handle(fd), GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -1;
    return (int)(intptr_t)copy;
}

static inline void t_close(int fd) {
    if (closesocket((SOCKET)fd) != 0) CloseHandle(t_handle(fd));
}

// Windows picks handle values itself: the fd keeps its own.
static inline int t_renumber(int fd, int want) {
    (void)want;
    return fd;
}

// A connected loopback TCP pair.
static inline int t_socketpair(int fds[2]) {
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int len = sizeof addr;
    if (bind(l, (struct sockaddr *)&addr, sizeof addr) || listen(l, 1) || getsockname(l, (struct sockaddr *)&addr, &len)) return -1;
    SOCKET a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connect(a, (struct sockaddr *)&addr, sizeof addr)) return -1;
    SOCKET b = accept(l, NULL, NULL);
    closesocket(l);
    fds[0] = (int)a;
    fds[1] = (int)b;
    return b == INVALID_SOCKET ? -1 : 0;
}

// Reads give end of file, writes vanish.
static inline int t_nonblock(int fd) {
    u_long on = 1;
    ioctlsocket((SOCKET)fd, FIONBIO, &on); // a pipe's or NUL's t_io never blocks anyway
    return 0;
}

// A path for a Unix socket, unique to this process and `tag`, in the temp folder.
static inline void t_path(char *out, size_t n, const char *tag) {
    char dir[MAX_PATH];
    DWORD len = GetTempPathA(sizeof dir, dir);
    snprintf(out, n, "%.*sratio-%lu-%s", (int)(len < sizeof dir ? len : 0), dir, GetCurrentProcessId(), tag);
}

static inline void t_unlink(const char *path) {
    DeleteFileA(path);
}

// A UDP socket on loopback, connected to itself, non-blocking: t_write feeds it, t_read empties it.
static inline int t_udp_self(void) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int len = sizeof addr;
    u_long on = 1;
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&addr, sizeof addr) || getsockname(s, (struct sockaddr *)&addr, &len) ||
        connect(s, (struct sockaddr *)&addr, sizeof addr) || ioctlsocket(s, FIONBIO, &on)) return -1;
    return (int)s;
}

static inline int t_null(void) {
    HANDLE h = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
    return h == INVALID_HANDLE_VALUE ? -1 : (int)(intptr_t)h;
}

// Windows has no memory-lock limit: its SEND_ZC copies anyway.
static inline int t_memlock_zero(int on) {
    (void)on;
    return 1;
}

#else
#define T_FD_STEP 1
#define T_FD_END 1024

static inline void t_init(void) {
    signal(SIGPIPE, SIG_IGN);
}

static inline int t_open(int fd) {
    return fcntl(fd, F_GETFD) >= 0;
}

static inline int t_pipe(int fds[2]) {
    return pipe(fds);
}

static inline long t_write(int fd, const void *bytes, size_t n) {
    return (long)write(fd, bytes, n);
}

static inline long t_read(int fd, void *bytes, size_t n) {
    return (long)read(fd, bytes, n);
}

static inline int t_dup(int fd) {
    return dup(fd);
}

static inline void t_close(int fd) {
    close(fd);
}

// Moves fd to the number `want` and gives the fd's number: `want`, or -1.
static inline int t_renumber(int fd, int want) {
    if (fd == want) return fd;
    int moved = dup2(fd, want);
    close(fd);
    return moved;
}

static inline int t_socketpair(int fds[2]) {
    return socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
}

static inline int t_nonblock(int fd) {
    return fcntl(fd, F_SETFL, O_NONBLOCK);
}

static inline int t_null(void) {
    return open("/dev/null", O_RDWR);
}

static inline void t_path(char *out, size_t n, const char *tag) {
    snprintf(out, n, "/tmp/ratio-%ld-%s", (long)getpid(), tag);
}

static inline void t_unlink(const char *path) {
    unlink(path);
}

// on: sets the soft RLIMIT_MEMLOCK to 0, and says whether it binds this process (not root,
// which may lock past it); off: puts the limit back.
static inline int t_memlock_zero(int on) {
    static struct rlimit saved;
    if (!on) return setrlimit(RLIMIT_MEMLOCK, &saved) == 0;
    if (geteuid() == 0 || getrlimit(RLIMIT_MEMLOCK, &saved)) return 0;
    struct rlimit zero = {0, saved.rlim_max};
    return setrlimit(RLIMIT_MEMLOCK, &zero) == 0;
}

static inline int t_udp_self(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    if (s < 0 || bind(s, (struct sockaddr *)&addr, sizeof addr) || getsockname(s, (struct sockaddr *)&addr, &len) ||
        connect(s, (struct sockaddr *)&addr, sizeof addr) || fcntl(s, F_SETFL, O_NONBLOCK)) return -1;
    return s;
}
#endif

#endif
