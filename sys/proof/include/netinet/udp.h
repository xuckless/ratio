// Frama-C/WP and Eva only (sys/Makefile's FRAMA_C puts this folder ahead of Frama-C's libc).
// Frama-C's libc has no netinet/udp.h; socket.c needs only UDP_SEGMENT and UDP_GRO, which it
// defines itself when the header lacks them.
