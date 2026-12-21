// Frama-C/WP and Eva only: Frama-C's arpa/inet.h and netinet/in.h share one header, so this
// takes netinet/in.h's first, with glibc's packet info (proof/include/netinet/in.h).
#include <netinet/in.h>
#include_next <arpa/inet.h>
