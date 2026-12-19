// Addresses and the blocking socket helpers, for every backend: struct ratio_addr to and
// from the OS's sockaddr (common.h), and driver.h's ratio_listen, ratio_socket and the
// rest. The OS's differences are the table and the few lines under _WIN32.

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <mswsock.h>
#include <windows.h>
#undef NO_DATA
#else
#include <errno.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "common.h"

#include <stddef.h>
#include <string.h>

#ifdef _WIN32
typedef SOCKET sock;
typedef int socklen_t;
#define BAD_SOCKET INVALID_SOCKET
#define LAST_ERROR() error_of(WSAGetLastError())
#define close_sock closesocket
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
typedef int sock;
#define BAD_SOCKET (-1)
#define LAST_ERROR() error_of(errno)
#define close_sock close

int sockets_ready(void) {
    return 1;
}
#endif

// RATIO_AF_* -> the OS's family, and how a ratio_addr's bytes fill its sockaddr.
static const struct {
    int native;
    socklen_t size; // the sockaddr's whole size; for Unix, up to the path
} FAMILIES[] = {
    [RATIO_AF_NONE] = {0, 0},
    [RATIO_AF_INET] = {AF_INET, sizeof(struct sockaddr_in)},
    [RATIO_AF_INET6] = {AF_INET6, sizeof(struct sockaddr_in6)},
    [RATIO_AF_UNIX] = {AF_UNIX, offsetof(struct sockaddr_un, sun_path)},
};
#define NFAMILIES (sizeof FAMILIES / sizeof *FAMILIES)
_Static_assert(sizeof(struct sockaddr_un) <= sizeof(((struct head *)0)->addr), "a head holds any sockaddr");
_Static_assert(sizeof(struct ratio_addr) == 120 && sizeof(struct ratio_msg) == 128, "the portable layouts");

int to_sockaddr(const void *ratio, size_t ratio_len, void *addr, int32_t *len) {
    struct ratio_addr a;
    if (ratio_len != sizeof a) return -RATIO_EINVAL;
    memcpy(&a, ratio, sizeof a);
    if (a.family == RATIO_AF_NONE || a.family >= NFAMILIES) return -RATIO_EAFNOSUPPORT;
    struct sockaddr_storage s;
    memset(&s, 0, sizeof s);
    socklen_t size = FAMILIES[a.family].size;
    switch (a.family) {
    case RATIO_AF_INET: {
        struct sockaddr_in *in = (struct sockaddr_in *)&s;
        in->sin_port = htons(a.port);
        memcpy(&in->sin_addr, a.bytes, 4);
        break;
    }
    case RATIO_AF_INET6: {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&s;
        in6->sin6_port = htons(a.port);
        in6->sin6_scope_id = a.scope;
        memcpy(&in6->sin6_addr, a.bytes, 16);
        break;
    }
    case RATIO_AF_UNIX: {
        // The path with no NUL: Linux and Windows take one of 108 bytes, the BSDs of 104.
        struct sockaddr_un *un = (struct sockaddr_un *)&s;
        if (a.len > sizeof un->sun_path) return -RATIO_EINVAL;
        memcpy(un->sun_path, a.bytes, a.len);
        size += (socklen_t)a.len;
        break;
    }
    }
    ((struct sockaddr *)&s)->sa_family = (unsigned short)FAMILIES[a.family].native;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    ((struct sockaddr *)&s)->sa_len = (uint8_t)size;
#endif
    memcpy(addr, &s, (size_t)size);
    *len = (int32_t)size;
    return 0;
}

void from_sockaddr(const void *addr, int32_t len, struct ratio_addr *ratio) {
    memset(ratio, 0, sizeof *ratio);
    struct sockaddr_storage s;
    memset(&s, 0, sizeof s);
    // A sender the OS named with fewer bytes than a family's is unnamed.
    if (len < (int32_t)offsetof(struct sockaddr, sa_data) || len > (int32_t)sizeof s) return;
    memcpy(&s, addr, (size_t)len);
    int native = ((struct sockaddr *)&s)->sa_family;
    uint16_t family = RATIO_AF_NONE;
    for (uint16_t f = 1; f < NFAMILIES; f++) family = FAMILIES[f].native == native && len >= (int32_t)FAMILIES[f].size ? f : family;
    ratio->family = family;
    switch (family) {
    case RATIO_AF_INET: {
        struct sockaddr_in *in = (struct sockaddr_in *)&s;
        ratio->port = ntohs(in->sin_port);
        memcpy(ratio->bytes, &in->sin_addr, 4);
        break;
    }
    case RATIO_AF_INET6: {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&s;
        ratio->port = ntohs(in6->sin6_port);
        ratio->scope = in6->sin6_scope_id;
        memcpy(ratio->bytes, &in6->sin6_addr, 16);
        break;
    }
    case RATIO_AF_UNIX: {
        // A path up to its NUL, if any; Linux's abstract names (a leading NUL) are all bytes.
        struct sockaddr_un *un = (struct sockaddr_un *)&s;
        size_t room = (size_t)len - offsetof(struct sockaddr_un, sun_path);
        if (room > sizeof un->sun_path) room = sizeof un->sun_path;
        size_t n = 0;
        while (n < room && (un->sun_path[n] || !un->sun_path[0])) n++;
        memcpy(ratio->bytes, un->sun_path, n);
        ratio->len = (uint32_t)n;
        break;
    }
    }
}

// A socket of the address's family and `type`, close-on-exec and blocking, or -RATIO_E*.
static int open_socket(uint32_t family, int type) {
    if (!sockets_ready()) return -RATIO_ENOSYS;
    if (family == RATIO_AF_NONE || family >= NFAMILIES) return -RATIO_EAFNOSUPPORT;
    int native = FAMILIES[family].native;
#ifdef _WIN32
    // Windows has Unix stream sockets only.
    if (family == RATIO_AF_UNIX && type == SOCK_DGRAM) return -RATIO_EAFNOSUPPORT;
    sock s = WSASocketW(native, type, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == BAD_SOCKET) return LAST_ERROR();
    if ((uintptr_t)s > INT32_MAX) {
        closesocket(s);
        return -RATIO_EMFILE;
    }
    // A UDP socket whose datagram met a closed port would fail its next receive with a reset;
    // POSIX reports that only to a connected socket, which Windows still does.
    BOOL off = FALSE;
    DWORD n;
    if (type == SOCK_DGRAM) WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &n, NULL, NULL);
#elif defined(SOCK_CLOEXEC)
    sock s = socket(native, type | SOCK_CLOEXEC, 0);
    if (s == BAD_SOCKET) return LAST_ERROR();
#else
    // macOS has no SOCK_CLOEXEC.
    sock s = socket(native, type, 0);
    if (s == BAD_SOCKET) return LAST_ERROR();
    if (fcntl(s, F_SETFD, FD_CLOEXEC) < 0) {
        int err = LAST_ERROR();
        close(s);
        return err;
    }
#endif
    if (family == RATIO_AF_INET6) {
        // IPv6 only, as Windows has it by default: an IPv4 peer needs an IPv4 socket.
        int on = 1;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&on, sizeof on);
    }
    return (int)s;
}

// The family a ratio_addr names, or RATIO_AF_NONE if it is no ratio_addr.
static uint32_t family_of(const void *addr, size_t addr_len) {
    struct ratio_addr a;
    if (addr_len != sizeof a) return RATIO_AF_NONE;
    memcpy(&a, addr, sizeof a);
    return a.family;
}

// `step` on a socket, closing it if the step fails: the socket, or -RATIO_E*.
static int kept(int fd, int failed) {
    if (fd < 0 || !failed) return fd;
    int err = LAST_ERROR();
    close_sock((sock)fd);
    return err;
}

int ratio_listen(const void *addr, size_t addr_len, int32_t backlog) {
    struct sockaddr_storage s;
    int32_t len;
    int bad = to_sockaddr(addr, addr_len, &s, &len);
    if (bad) return bad;
    uint32_t family = family_of(addr, addr_len);
    int fd = open_socket(family, SOCK_STREAM);
#ifndef _WIN32
    // No SO_REUSEADDR on Windows: there it lets another socket take the port, and Windows
    // binds over TIME_WAIT without it.
    int on = 1;
    if (fd >= 0 && family != RATIO_AF_UNIX) fd = kept(fd, setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) < 0);
#endif
    if (fd >= 0) fd = kept(fd, bind((sock)fd, (struct sockaddr *)&s, (socklen_t)len) != 0);
    return fd >= 0 ? kept(fd, listen((sock)fd, backlog) != 0) : fd;
}

int ratio_socket(uint32_t family) {
    return open_socket(family, SOCK_STREAM);
}

int ratio_bind_datagram(const void *addr, size_t addr_len) {
    struct ratio_addr a;
    if (addr_len != sizeof a) return -RATIO_EINVAL;
    memcpy(&a, addr, sizeof a);
    struct sockaddr_storage s;
    int32_t len;
    // A Unix datagram socket that never binds can send, but not be answered.
    int unbound = a.family == RATIO_AF_UNIX && a.len == 0;
    int bad = unbound ? 0 : to_sockaddr(addr, addr_len, &s, &len);
    if (bad) return bad;
    int fd = open_socket(a.family, SOCK_DGRAM);
    return unbound ? fd : kept(fd, fd >= 0 && bind((sock)fd, (struct sockaddr *)&s, (socklen_t)len) != 0);
}

int ratio_connect_datagram(int32_t fd, const void *addr, size_t addr_len) {
    if (!sockets_ready()) return -RATIO_ENOSYS;
    struct sockaddr_storage s;
    int32_t len;
    int bad = to_sockaddr(addr, addr_len, &s, &len);
    if (bad) return bad;
    return connect((sock)fd, (struct sockaddr *)&s, (socklen_t)len) != 0 ? LAST_ERROR() : 0;
}

int ratio_local_addr(int32_t fd, void *addr, size_t addr_len) {
    if (!sockets_ready()) return -RATIO_ENOSYS;
    if (addr_len != sizeof(struct ratio_addr)) return -RATIO_EINVAL;
    struct sockaddr_storage s;
    socklen_t len = sizeof s;
    if (getsockname((sock)fd, (struct sockaddr *)&s, &len) != 0) return LAST_ERROR();
    struct ratio_addr a;
    from_sockaddr(&s, (int32_t)len, &a);
    memcpy(addr, &a, sizeof a);
    return 0;
}

int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog) {
    struct ratio_addr a = {.family = RATIO_AF_INET, .port = port};
    uint32_t net = htonl(ip);
    memcpy(a.bytes, &net, 4);
    return ratio_listen(&a, sizeof a, backlog);
}

int ratio_tcp_socket(void) {
    return ratio_socket(RATIO_AF_INET);
}

int ratio_local_port(int32_t fd) {
    struct ratio_addr a;
    int r = ratio_local_addr(fd, &a, sizeof a);
    return r < 0 ? r : a.port;
}
