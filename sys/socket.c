// Addresses and the blocking socket helpers, for every backend: struct ratio_addr to and
// from the OS's sockaddr (common.h), and driver.h's ratio_listen, ratio_socket and the
// rest. The OS's differences are the table and the few lines under _WIN32.

// in6_pktinfo: glibc gives it with _GNU_SOURCE, macOS with RFC 3542's names.
#ifdef __linux__
#define _GNU_SOURCE
#endif
#ifdef __APPLE__
#define __APPLE_USE_RFC_3542
#endif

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
#include <netinet/udp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sched.h>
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
// The OS's option names, -1 where it has none (ratio_set_option, to_control).
#define UDP_GRO_OPT -1
#define RECVTOS4 -1
#define RECVTOS6 -1
#define PKTINFO4 -1
#define PKTINFO6 -1
#define TOS4 -1
#define TOS6 -1
#define INCOMING_CPU -1
#else
typedef int sock;
#define BAD_SOCKET (-1)
#define LAST_ERROR() error_of(errno)
#define close_sock close

int sockets_ready(void) {
    return 1;
}

// UDP's GSO and GRO, Linux's alone; glibc before 2.28 lacks the names.
#ifdef __linux__
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef UDP_GRO
#define UDP_GRO 104
#endif
#define UDP_GRO_OPT UDP_GRO
#else
#define UDP_GRO_OPT -1
#endif
#define RECVTOS4 IP_RECVTOS
#define RECVTOS6 IPV6_RECVTCLASS
// IPv4's packet info: IP_PKTINFO on Linux, IP_RECVPKTINFO on macOS, the destination alone
// (IP_RECVDSTADDR) on FreeBSD.
#if defined(IP_RECVPKTINFO)
#define PKTINFO4 IP_RECVPKTINFO
#elif defined(IP_PKTINFO)
#define PKTINFO4 IP_PKTINFO
#else
#define PKTINFO4 IP_RECVDSTADDR
#endif
#define PKTINFO6 IPV6_RECVPKTINFO
#define TOS4 IP_TOS
#define TOS6 IPV6_TCLASS
#ifdef SO_INCOMING_CPU
#define INCOMING_CPU SO_INCOMING_CPU
#else
#define INCOMING_CPU -1
#endif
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
_Static_assert(NFAMILIES == RATIO_AF_UNIX + 1, "to_sockaddr's contract: every family up to UNIX, NONE apart");
_Static_assert(sizeof(((struct sockaddr_un *)0)->sun_path) == UNIX_PATH, "UNIX_PATH is the OS's");
_Static_assert(sizeof(struct sockaddr_un) <= sizeof(((struct head *)0)->addr), "a head holds any sockaddr");
_Static_assert(sizeof(struct ratio_addr) == 120 && sizeof(struct ratio_msg) == 128, "the portable layouts");

int to_sockaddr(const struct ratio_addr *ratio, void *addr, int32_t *len) {
    if (ratio->family == RATIO_AF_NONE || ratio->family >= NFAMILIES) return -RATIO_EAFNOSUPPORT;
    struct sockaddr_storage s;
    memset(&s, 0, sizeof s);
    socklen_t size = FAMILIES[ratio->family].size;
    switch (ratio->family) {
    case RATIO_AF_INET: {
        struct sockaddr_in *in = (struct sockaddr_in *)&s;
        in->sin_port = htons(ratio->port);
        memcpy(&in->sin_addr, ratio->bytes, 4);
        break;
    }
    case RATIO_AF_INET6: {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&s;
        in6->sin6_port = htons(ratio->port);
        in6->sin6_scope_id = ratio->scope;
        memcpy(&in6->sin6_addr, ratio->bytes, 16);
        break;
    }
    case RATIO_AF_UNIX: {
        // The path with no NUL: Linux and Windows take one of 108 bytes, the BSDs of 104.
        struct sockaddr_un *un = (struct sockaddr_un *)&s;
        if (ratio->len > UNIX_PATH) return -RATIO_EINVAL;
        memcpy(un->sun_path, ratio->bytes, ratio->len);
        size += (socklen_t)ratio->len;
        break;
    }
    }
    ((struct sockaddr *)&s)->sa_family = (unsigned short)FAMILIES[ratio->family].native;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    ((struct sockaddr *)&s)->sa_len = (uint8_t)size;
#endif
    memcpy(addr, &s, (size_t)size);
    *len = (int32_t)size;
    return 0;
}

void from_sockaddr(const void *addr, int32_t len, struct ratio_addr *ratio) {
    *ratio = (struct ratio_addr){0};
    struct sockaddr_storage s;
    memset(&s, 0, sizeof s);
    // A sender the OS named with fewer bytes than a family's is unnamed.
    if (len < (int32_t)offsetof(struct sockaddr, sa_data) || len > (int32_t)sizeof s) return;
    memcpy(&s, addr, (size_t)len);
    int native = ((struct sockaddr *)&s)->sa_family;
    uint16_t family = RATIO_AF_NONE;
    /*@ loop invariant 1 <= f <= RATIO_AF_UNIX + 1 && family < f;
        loop assigns f, family;
        loop variant RATIO_AF_UNIX + 1 - f;
    */
    for (uint16_t f = 1; f < NFAMILIES; f++) family = FAMILIES[f].native == native && len >= (int32_t)FAMILIES[f].size ? f : family;
    size_t n = 0; // a Unix path's length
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
        /*@ loop invariant 0 <= n <= room;
            loop assigns n;
            loop variant room - n;
        */
        while (n < room && (un->sun_path[n] || !un->sun_path[0])) n++;
        memcpy(ratio->bytes, un->sun_path, n);
        break;
    }
    }
    ratio->family = family;
    ratio->len = (uint32_t)n;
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

// A binding's address of `addr_len` bytes as a struct ratio_addr in *a and the OS's sockaddr in
// s, its length in *len: 0, or -RATIO_EINVAL if it is no ratio_addr, or to_sockaddr's error.
static int addr_in(const void *addr, size_t addr_len, struct ratio_addr *a, struct sockaddr_storage *s, int32_t *len) {
    if (addr_len != sizeof *a) return -RATIO_EINVAL;
    memcpy(a, addr, sizeof *a);
    return to_sockaddr(a, s, len);
}

// `step` on a socket, closing it if the step fails: the socket, or -RATIO_E*.
static int kept(int fd, int failed) {
    if (fd < 0 || !failed) return fd;
    int err = LAST_ERROR();
    close_sock((sock)fd);
    return err;
}

// SO_REUSEPORT that balances, by OS: -1 where there is none.
#if defined(SO_REUSEPORT_LB)
#define REUSEPORT SO_REUSEPORT_LB
#elif defined(__linux__)
#define REUSEPORT SO_REUSEPORT
#else
#define REUSEPORT -1
#endif

// A stream socket listening on `addr`, `shared` with others on it by SO_REUSEPORT.
static int listen_on(const void *addr, size_t addr_len, int32_t backlog, int shared) {
    struct ratio_addr a;
    struct sockaddr_storage s;
    int32_t len;
    int bad = addr_in(addr, addr_len, &a, &s, &len);
    if (bad) return bad;
    if (shared && (REUSEPORT < 0 || a.family == RATIO_AF_UNIX)) return -RATIO_EOPNOTSUPP;
    int fd = open_socket(a.family, SOCK_STREAM);
#ifndef _WIN32
    // No SO_REUSEADDR on Windows: there it lets another socket take the port, and Windows
    // binds over TIME_WAIT without it.
    int on = 1;
    if (fd >= 0 && a.family != RATIO_AF_UNIX) fd = kept(fd, setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) < 0);
    if (fd >= 0 && shared) fd = kept(fd, setsockopt(fd, SOL_SOCKET, REUSEPORT, &on, sizeof on) < 0);
#endif
    if (fd >= 0) fd = kept(fd, bind((sock)fd, (struct sockaddr *)&s, (socklen_t)len) != 0);
    return fd >= 0 ? kept(fd, listen((sock)fd, backlog) != 0) : fd;
}

int ratio_listen(const void *addr, size_t addr_len, int32_t backlog) {
    return listen_on(addr, addr_len, backlog, 0);
}

int ratio_listen_shared(const void *addr, size_t addr_len, int32_t backlog) {
    return listen_on(addr, addr_len, backlog, 1);
}

int ratio_socket(uint32_t family) {
    return open_socket(family, SOCK_STREAM);
}

int ratio_bind_datagram(const void *addr, size_t addr_len) {
    struct ratio_addr a;
    struct sockaddr_storage s;
    int32_t len;
    int bad = addr_in(addr, addr_len, &a, &s, &len);
    if (bad) return bad;
    // A Unix datagram socket that never binds can send, but not be answered.
    int unbound = a.family == RATIO_AF_UNIX && a.len == 0;
    int fd = open_socket(a.family, SOCK_DGRAM);
    return unbound ? fd : kept(fd, fd >= 0 && bind((sock)fd, (struct sockaddr *)&s, (socklen_t)len) != 0);
}

int ratio_connect_datagram(int32_t fd, const void *addr, size_t addr_len) {
    if (!sockets_ready()) return -RATIO_ENOSYS;
    struct ratio_addr a;
    struct sockaddr_storage s;
    int32_t len;
    int bad = addr_in(addr, addr_len, &a, &s, &len);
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

// RATIO_OPT_* -> the OS's option for an IPv4 socket (or any other family's), and for an IPv6
// one: level and name, the name -1 where the OS has none.
static const struct {
    int level4, name4, level6, name6;
} OPTIONS[] = {
    [RATIO_OPT_GRO] = {IPPROTO_UDP, UDP_GRO_OPT, IPPROTO_UDP, UDP_GRO_OPT},
    [RATIO_OPT_RECV_TOS] = {IPPROTO_IP, RECVTOS4, IPPROTO_IPV6, RECVTOS6},
    [RATIO_OPT_PKTINFO] = {IPPROTO_IP, PKTINFO4, IPPROTO_IPV6, PKTINFO6},
    [RATIO_OPT_TOS] = {IPPROTO_IP, TOS4, IPPROTO_IPV6, TOS6},
    [RATIO_OPT_RCVBUF] = {SOL_SOCKET, SO_RCVBUF, SOL_SOCKET, SO_RCVBUF},
    [RATIO_OPT_SNDBUF] = {SOL_SOCKET, SO_SNDBUF, SOL_SOCKET, SO_SNDBUF},
    [RATIO_OPT_INCOMING_CPU] = {SOL_SOCKET, INCOMING_CPU, SOL_SOCKET, INCOMING_CPU},
};
#define NOPTIONS (sizeof OPTIONS / sizeof *OPTIONS)

int ratio_set_option(int32_t fd, uint32_t option, int32_t value) {
    if (!sockets_ready()) return -RATIO_ENOSYS;
    if (option == 0 || option >= NOPTIONS) return -RATIO_EINVAL;
    struct sockaddr_storage s;
    socklen_t len = sizeof s;
    if (getsockname((sock)fd, (struct sockaddr *)&s, &len) != 0) return LAST_ERROR();
    int v6 = s.ss_family == AF_INET6;
    int level = v6 ? OPTIONS[option].level6 : OPTIONS[option].level4, name = v6 ? OPTIONS[option].name6 : OPTIONS[option].name4;
    if (name < 0) return -RATIO_EOPNOTSUPP;
    return setsockopt((sock)fd, level, name, (const char *)&value, sizeof value) != 0 ? LAST_ERROR() : 0;
}

#ifdef _WIN32
// Windows sends and receives datagrams with WSASendTo and WSARecvFrom, which carry no control
// messages: one datagram, its sender, and nothing else (CONTRACT.md §14, "IOCP").
int to_control(const struct ratio_dgram *dgram, size_t payload, uint8_t *control, uint32_t *len) {
    (void)control;
    *len = 0;
    int gso = dgram->segment && dgram->segment < payload;
    return gso || dgram->tos || dgram->local.family != RATIO_AF_NONE || dgram->ifindex ? -RATIO_EOPNOTSUPP : 0;
}

void from_control(const uint8_t *control, uint32_t len, struct ratio_dgram *dgram) {
    (void)control, (void)len, (void)dgram;
}
#else
// One control message at `control + *used`, `n` bytes of `data`, and *used past it.
/*@ requires \valid(control + (0 .. CONTROL - 1)) && \valid(used) && n > 0 && \valid_read((char *)data + (0 .. n - 1));
    requires \separated(control + (0 .. CONTROL - 1), used, (char *)data + (0 .. n - 1));
    requires *used + sizeof(struct cmsghdr) + n <= CONTROL && *used + CMSG_SPACE(n) <= CONTROL;
    assigns control[*used .. *used + sizeof(struct cmsghdr) + n - 1], *used;
    ensures *used == \old(*used) + CMSG_SPACE(n);
*/
static void add_control(uint8_t *control, uint32_t *used, int level, int type, const void *data, size_t n) {
    struct cmsghdr c = {.cmsg_len = CMSG_LEN(n), .cmsg_level = level, .cmsg_type = type};
    memcpy(CMSG_DATA((struct cmsghdr *)(control + *used)), data, n);
    memcpy(control + *used, &c, sizeof c);
    *used += (uint32_t)CMSG_SPACE(n);
}

// FreeBSD reads IP_TOS's control message as one byte; Linux and macOS take an int.
#ifdef __FreeBSD__
typedef uint8_t tos4;
#else
typedef int tos4;
#endif

int to_control(const struct ratio_dgram *dgram, size_t payload, uint8_t *control, uint32_t *len) {
    *len = 0;
    if (dgram->segment && dgram->segment < payload) {
#ifdef UDP_SEGMENT
        if (dgram->segment > UINT16_MAX) return -RATIO_EINVAL;
        uint16_t segment = (uint16_t)dgram->segment;
        add_control(control, len, IPPROTO_UDP, UDP_SEGMENT, &segment, sizeof segment);
#else
        return -RATIO_EOPNOTSUPP;
#endif
    }
    // The TOS both ways: the OS reads the one of its socket's family and skips the other.
    if (dgram->tos > UINT8_MAX) return -RATIO_EINVAL;
    tos4 tos = (tos4)dgram->tos;
    int tclass = (int)dgram->tos;
    if (dgram->tos) add_control(control, len, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    if (dgram->tos) add_control(control, len, IPPROTO_IPV6, IPV6_TCLASS, &tclass, sizeof tclass);
    // The source, and the interface: of the source's family, or else the destination's.
    uint16_t family = dgram->local.family ? dgram->local.family : dgram->peer.family;
    if (dgram->local.family == RATIO_AF_NONE && !dgram->ifindex) return 0;
    switch (family) {
    case RATIO_AF_INET: {
#ifdef IP_PKTINFO
        struct in_pktinfo info = {.ipi_ifindex = (int)dgram->ifindex};
        memcpy(&info.ipi_spec_dst, dgram->local.bytes, 4);
        add_control(control, len, IPPROTO_IP, IP_PKTINFO, &info, sizeof info);
#else
        if (dgram->ifindex) return -RATIO_EOPNOTSUPP;
        struct in_addr source;
        memcpy(&source, dgram->local.bytes, 4);
        add_control(control, len, IPPROTO_IP, IP_SENDSRCADDR, &source, sizeof source);
#endif
        return 0;
    }
    case RATIO_AF_INET6: {
        struct in6_pktinfo info = {.ipi6_ifindex = dgram->ifindex};
        memcpy(&info.ipi6_addr, dgram->local.bytes, 16);
        add_control(control, len, IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof info);
        return 0;
    }
    }
    return -RATIO_EINVAL;
}

// The control messages RECVMSG reads, by level and type: what each fills in.
enum field { SEGMENT, TOS, INFO4, DST4, INFO6 };
static const struct {
    int level, type;
    enum field field;
} CONTROLS[] = {
#ifdef UDP_GRO
    {IPPROTO_UDP, UDP_GRO, SEGMENT},
#endif
    // Linux names a received TOS IP_TOS, the BSDs IP_RECVTOS.
    {IPPROTO_IP, IP_TOS, TOS},
    {IPPROTO_IP, IP_RECVTOS, TOS},
    {IPPROTO_IPV6, IPV6_TCLASS, TOS},
#ifdef IP_PKTINFO
    {IPPROTO_IP, IP_PKTINFO, INFO4},
#endif
#ifdef IP_RECVDSTADDR
    {IPPROTO_IP, IP_RECVDSTADDR, DST4},
#endif
    {IPPROTO_IPV6, IPV6_PKTINFO, INFO6},
};
#define NCONTROLS (sizeof(CONTROLS) / sizeof(CONTROLS[0]))

void from_control(const uint8_t *control, uint32_t len, struct ratio_dgram *dgram) {
    struct msghdr m = {.msg_control = (void *)control, .msg_controllen = len < CONTROL ? len : CONTROL};
    // A message's data stops at the filled bytes' end, whatever its length says.
    const uint8_t *end = control + m.msg_controllen;
    /*@ loop invariant c == \null || (\base_addr(c) == \base_addr(control) && control <= (uint8_t *)c && (uint8_t *)(c + 1) <= end);
        loop assigns c, *dgram;
        loop variant c == \null ? 0 : end - (uint8_t *)c + 1;
    */
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        const uint8_t *data = CMSG_DATA(c);
        size_t n = c->cmsg_len >= CMSG_LEN(0) ? c->cmsg_len - CMSG_LEN(0) : 0;
        if (n > (size_t)(end - data)) n = (size_t)(end - data);
        // A number is an int, or on some OSes for some types (IP_TOS) one byte.
        int number = 0;
        if (n >= sizeof number) memcpy(&number, data, sizeof number);
        else if (n == 1) number = data[0];
        /*@ loop invariant 0 <= k <= NCONTROLS;
            loop assigns k, *dgram;
            loop variant NCONTROLS - k;
        */
        for (size_t k = 0; k < NCONTROLS; k++) {
            if (CONTROLS[k].level != c->cmsg_level || CONTROLS[k].type != c->cmsg_type) continue;
            switch (CONTROLS[k].field) {
            case SEGMENT: dgram->segment = (uint32_t)number; break;
            case TOS: dgram->tos = (uint32_t)number & 0xff; break;
#ifdef IP_PKTINFO
            case INFO4: {
                struct in_pktinfo info;
                if (n < sizeof info) break;
                memcpy(&info, data, sizeof info);
                dgram->local = (struct ratio_addr){.family = RATIO_AF_INET};
                memcpy(dgram->local.bytes, &info.ipi_addr, 4);
                dgram->ifindex = (uint32_t)info.ipi_ifindex;
                break;
            }
#endif
            case DST4:
                if (n < 4) break;
                dgram->local = (struct ratio_addr){.family = RATIO_AF_INET};
                memcpy(dgram->local.bytes, data, 4);
                break;
            case INFO6: {
                struct in6_pktinfo info;
                if (n < sizeof info) break;
                memcpy(&info, data, sizeof info);
                dgram->local = (struct ratio_addr){.family = RATIO_AF_INET6};
                memcpy(dgram->local.bytes, &info.ipi6_addr, 16);
                dgram->ifindex = info.ipi6_ifindex;
                break;
            }
            default: break;
            }
        }
    }
}
#endif

#ifdef __linux__
int ratio_pin_thread(uint32_t first, uint32_t count) {
    cpu_set_t allowed, pinned;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return LAST_ERROR();
    CPU_ZERO(&pinned);
    int cpu = -RATIO_EINVAL;
    uint32_t seen = 0;
    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (!CPU_ISSET(c, &allowed)) continue;
        if (seen >= first && (count == 0 || seen - first < count)) {
            if (cpu < 0) cpu = c;
            CPU_SET(c, &pinned);
        }
        seen++;
    }
    if (cpu < 0) return cpu;
    return sched_setaffinity(0, sizeof pinned, &pinned) != 0 ? LAST_ERROR() : cpu;
}
#else
int ratio_pin_thread(uint32_t first, uint32_t count) {
    (void)first, (void)count;
    return -RATIO_EOPNOTSUPP;
}
#endif
