// Frama-C/WP and Eva only: Frama-C's sys/socket.h with glibc's control messages instead of its
// own. Frama-C's struct cmsghdr has a 4-byte length (12 bytes, data at +12), glibc's a size_t
// (16 bytes, data at +16): a bound proved over the first would not hold for the second. So the
// layout, CMSG_FIRSTHDR and __cmsg_nxthdr's body are glibc 2.43's (bits/socket.h, x86-64),
// copied, so the walk WP proves is the one the driver runs.
#ifndef RATIO_PROOF_SOCKET_H
#define RATIO_PROOF_SOCKET_H
#define cmsghdr fc_cmsghdr
#define msghdr fc_msghdr
#include_next <sys/socket.h>
#undef cmsghdr
#undef msghdr
#undef CMSG_DATA
#undef CMSG_FIRSTHDR
#undef CMSG_NXTHDR

struct msghdr {
    void *msg_name;
    socklen_t msg_namelen;
    struct iovec *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
};

struct cmsghdr {
    size_t cmsg_len;
    int cmsg_level;
    int cmsg_type;
};

#define CMSG_DATA(cmsg) ((unsigned char *)((struct cmsghdr *)(cmsg) + 1))
#define CMSG_FIRSTHDR(mhdr) \
    ((size_t)(mhdr)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(mhdr)->msg_control : (struct cmsghdr *)0)
#define CMSG_NXTHDR(mhdr, cmsg) __cmsg_nxthdr(mhdr, cmsg)
#define __CMSG_PADDING(len) ((sizeof(size_t) - ((len) & (sizeof(size_t) - 1))) & (sizeof(size_t) - 1))

/*@ axiomatic CmsgAlign {
      // x's low 3 bits are x % 8, and glibc's two roundings agree: CMSG_ALIGN(x) is x and its
      // padding up to a multiple of 8. Trusted: WP knows no law linking & to %, so Alt-Ergo can't
      // prove them (docs/DRIVER_PROOFS.md, "What is assumed"); proof/cmsg_align.c checks both for
      // every x below 2^32.
      axiom low_bits: \forall integer x; 0 <= x <= 0xffffffff ==> (x & 7) == x % 8;
      axiom cmsg_align: \forall integer x; 0 <= x <= 0xffffffff ==> CMSG_ALIGN(x) == x + __CMSG_PADDING(x);
    }
*/

// The walk's step: the next header lies wholly in the buffer, after this one, or there is none.
/*@ requires \valid_read(__mhdr) && \valid_read(__cmsg);
    requires \base_addr(__cmsg) == \base_addr((unsigned char *)__mhdr->msg_control);
    requires (unsigned char *)__mhdr->msg_control <= (unsigned char *)__cmsg;
    requires (unsigned char *)(__cmsg + 1) <= (unsigned char *)__mhdr->msg_control + __mhdr->msg_controllen;
    requires __mhdr->msg_controllen <= 0xffffffff;
    assigns \nothing;
    ensures \result == \null || (\base_addr(\result) == \base_addr(__cmsg) && (unsigned char *)__cmsg < (unsigned char *)\result &&
        (unsigned char *)(\result + 1) <= (unsigned char *)__mhdr->msg_control + __mhdr->msg_controllen);
*/
static struct cmsghdr *__cmsg_nxthdr(struct msghdr *__mhdr, struct cmsghdr *__cmsg) {
    unsigned char *__msg_control_ptr = (unsigned char *)__mhdr->msg_control;
    unsigned char *__cmsg_ptr = (unsigned char *)__cmsg;
    size_t __size_needed = sizeof(struct cmsghdr) + __CMSG_PADDING(__cmsg->cmsg_len);
    if ((size_t)__cmsg->cmsg_len < sizeof(struct cmsghdr)) return (struct cmsghdr *)0;
    if (((size_t)(__msg_control_ptr + __mhdr->msg_controllen - __cmsg_ptr) < __size_needed) ||
        ((size_t)(__msg_control_ptr + __mhdr->msg_controllen - __cmsg_ptr - __size_needed) < __cmsg->cmsg_len))
        return (struct cmsghdr *)0;
    //@ assert fits: __cmsg->cmsg_len + __size_needed <= __mhdr->msg_controllen - ((unsigned char *)__cmsg - (unsigned char *)__mhdr->msg_control);
    //@ assert small: __cmsg->cmsg_len <= 0xffffffff;
    //@ assert needed: __size_needed == sizeof(struct cmsghdr) + __CMSG_PADDING(__cmsg->cmsg_len);
    //@ assert align: CMSG_ALIGN(__cmsg->cmsg_len) == __cmsg->cmsg_len + __CMSG_PADDING(__cmsg->cmsg_len);
    __cmsg = (struct cmsghdr *)((unsigned char *)__cmsg + CMSG_ALIGN(__cmsg->cmsg_len));
    return __cmsg;
}
#endif
