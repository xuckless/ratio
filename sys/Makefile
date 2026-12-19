# libratio_driver without Bazel or Rattle: GNU make and a C11 compiler.
#
#   make                  build/libratio_driver.a and build/libratio_driver.so
#   make test             build and run driver_test
#   make fuzz             build driver_fuzz (clang) and run it for FUZZ_TIME seconds
#   make clean
#
# Sanitizers: make test OUT=build/san CFLAGS='-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'
# Or with no make at all, on Linux:
#   cc -std=c11 -O2 -fPIC -c uring.c common.c posix.c version.c && ar rcs libratio_driver.a *.o
#
# The backend is chosen by OS: uring.c on Linux, kqueue.c on macOS and the BSDs. iocp.c
# is a slot for a backend not written yet (CONTRACT.md, "Writing a backend"). common.c
# is every backend's, posix.c every one's but IOCP's.

UNAME := $(shell uname -s)
BACKEND_Linux := uring.c
BACKEND_Darwin := kqueue.c
BACKEND_FreeBSD := kqueue.c
BACKEND_OpenBSD := kqueue.c
BACKEND_NetBSD := kqueue.c
# Windows under MSYS2 or MinGW: uname says MINGW64_NT-..., MSYS_NT-...
BACKEND := $(if $(findstring _NT,$(UNAME)),iocp.c,$(BACKEND_$(UNAME)))
ifeq ($(wildcard $(BACKEND)),)
$(error no ratio driver backend for $(UNAME) yet: $(or $(BACKEND),none) is not written (CONTRACT.md, "Writing a backend"))
endif

CC ?= cc
FUZZ_CC ?= clang
CFLAGS ?= -O2 -g
WARN := -std=c11 -Wall -Wextra -Werror
OUT ?= build
FUZZ_TIME ?= 60
SRCS := $(BACKEND) common.c $(if $(findstring iocp,$(BACKEND)),,posix.c) version.c
OBJS := $(SRCS:%.c=$(OUT)/%.o)

all: $(OUT)/libratio_driver.a $(OUT)/libratio_driver.so

$(OUT)/%.o: %.c driver.h common.h | $(OUT)
	$(CC) $(WARN) $(CFLAGS) -fPIC -c $< -o $@

$(OUT)/libratio_driver.a: $(OBJS)
	$(AR) rcs $@ $^

$(OUT)/libratio_driver.so: $(OBJS)
	$(CC) $(CFLAGS) -shared -pthread $^ -o $@

$(OUT)/driver_test: driver_test.c $(OUT)/libratio_driver.a
	$(CC) $(WARN) $(CFLAGS) -pthread $^ -o $@

test: $(OUT)/driver_test
	$(OUT)/driver_test

# libFuzzer needs clang. Leak checks are off: close leaks in-flight ops' data by design.
$(OUT)/driver_fuzz: driver_fuzz.c $(SRCS) driver.h common.h | $(OUT)
	$(FUZZ_CC) -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -pthread \
		driver_fuzz.c $(SRCS) -o $@

fuzz: $(OUT)/driver_fuzz
	mkdir -p $(OUT)/corpus
	ASAN_OPTIONS=detect_leaks=0 $(OUT)/driver_fuzz -max_total_time=$(FUZZ_TIME) -rss_limit_mb=4096 $(OUT)/corpus

$(OUT):
	mkdir -p $@

clean:
	rm -rf $(OUT)

.PHONY: all test fuzz clean
