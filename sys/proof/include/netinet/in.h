// Frama-C/WP and Eva only: Frama-C's netinet/in.h with glibc's packet info (bits/in.h and
// netinet/in.h of glibc 2.43). Frama-C has no in_pktinfo, and its in6_pktinfo's ifindex is an
// int where glibc's is unsigned, which would make socket.c's store of a uint32_t a cast alarm.
#ifndef RATIO_PROOF_IN_H
#define RATIO_PROOF_IN_H
#define in6_pktinfo fc_in6_pktinfo
#include_next <netinet/in.h>
#undef in6_pktinfo

struct in_pktinfo {
    int ipi_ifindex;
    struct in_addr ipi_spec_dst;
    struct in_addr ipi_addr;
};

struct in6_pktinfo {
    struct in6_addr ipi6_addr;
    unsigned int ipi6_ifindex;
};
#endif
