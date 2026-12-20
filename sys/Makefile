# libratio_driver without Bazel or Rattle: GNU make and a C11 compiler.
#
#   make                  build/libratio_driver.a and build/libratio_driver.so (.dll on Windows)
#   make test             build and run driver_test
#   make fuzz             build driver_fuzz (clang) and run it for FUZZ_TIME seconds
#   make prove            check common.c's contracts with Frama-C/WP (docs/DRIVER_PROOFS.md)
#   make prove-vacuity    check that no proved function's requires is contradictory
#   make genmc            model-check the lock-free code with GenMC, and its mutants
#   make clean
#
# Sanitizers: make test OUT=build/san CFLAGS='-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'
# Or with no make at all, on Linux:
#   cc -std=c11 -O2 -fPIC -c uring.c common.c socket.c posix.c version.c && ar rcs libratio_driver.a *.o
#
# The backend is chosen by OS: uring.c on Linux, kqueue.c on macOS and the BSDs, iocp.c on
# Windows (MSYS2's CLANG64 or MINGW64: clang or gcc with mingw-w64). common.c and socket.c
# are every backend's, posix.c every one's but IOCP's.

UNAME := $(shell uname -s)
BACKEND_Linux := uring.c epoll.c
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
WINDOWS := $(findstring iocp,$(BACKEND))
# clang has no libFuzzer for mingw-w64: there fuzz_main.c feeds random inputs instead.
FUZZ_SAN := $(if $(WINDOWS),address,fuzzer,address),undefined
FUZZ_MAIN := $(if $(WINDOWS),fuzz_main.c)
FUZZ_ARGS := $(if $(WINDOWS),$(FUZZ_TIME),-max_total_time=$(FUZZ_TIME) -rss_limit_mb=4096 $(OUT)/corpus)
SRCS := $(BACKEND) common.c socket.c $(if $(WINDOWS),,posix.c) version.c
OBJS := $(SRCS:%.c=$(OUT)/%.o)
# Windows code is always position-independent, and its libraries are named apart.
PIC := $(if $(WINDOWS),,-fPIC)
SO := $(if $(WINDOWS),dll,so)
LIBS := $(if $(WINDOWS),-lws2_32 -lntdll)

all: $(OUT)/libratio_driver.a $(OUT)/libratio_driver.$(SO)

$(OUT)/%.o: %.c driver.h common.h | $(OUT)
	$(CC) $(WARN) $(CFLAGS) $(PIC) -c $< -o $@

$(OUT)/libratio_driver.a: $(OBJS)
	$(AR) rcs $@ $^

$(OUT)/libratio_driver.$(SO): $(OBJS)
	$(CC) $(CFLAGS) -shared -pthread $^ $(LIBS) -o $@

# From the sources, with the test-only hooks (RATIO_TEST_HOOKS: iocp.c's fault injection).
$(OUT)/driver_test: driver_test.c test_os.h $(SRCS) driver.h common.h | $(OUT)
	$(CC) $(WARN) $(CFLAGS) -DRATIO_TEST_HOOKS -pthread driver_test.c $(SRCS) $(LIBS) -o $@

test: $(OUT)/driver_test
	$(OUT)/driver_test

# libFuzzer needs clang. Leak checks are off: close leaks in-flight ops' data by design.
$(OUT)/driver_fuzz: driver_fuzz.c test_os.h $(FUZZ_MAIN) $(SRCS) driver.h common.h | $(OUT)
	$(FUZZ_CC) -std=c11 -g -O1 -fsanitize=$(FUZZ_SAN) -fno-sanitize-recover=all -pthread \
		driver_fuzz.c $(FUZZ_MAIN) $(SRCS) $(LIBS) -o $@

fuzz: $(OUT)/driver_fuzz
	mkdir -p $(OUT)/corpus
	ASAN_OPTIONS=detect_leaks=0 $(OUT)/driver_fuzz $(FUZZ_ARGS)

# Frama-C 33 with Alt-Ergo 2.6, as in the framac/frama-c:33.0 image CI runs. Alt-Ergo only: Z3
# under Why3 1.8 proves false goals (ISSUES.md, "Proof tool issues"). Every goal must be
# proved: the run fails on any timeout or unknown. No cache, so a proof is redone, never
# remembered. PROVE_FCT is each function whose contract WP checks; the rest of common.c is
# trusted (docs/DRIVER_PROOFS.md names each part and why).
PROVE_FCT := class_of any_driver_fd keep_driver_fd mark_driver_fds self owned driver_fd held_of lent_of arrived \
	release reaped ratio_driver_notify ratio_buf_bytes ratio_driver_take
comma := ,
# -wp-alias-vars=table keeps the handle table in WP's heap. Kept as a plain logic value, as WP
# does for a global whose address C never takes, the drivers it points to were given a region
# that made any live driver contradictory, and every contract over one held vacuously
# (docs/DRIVER_PROOFS.md, "Mutants WP rejects").
PROVE_TIMEOUT ?= 60
PROVE_PAR ?= 6
FRAMA_C := frama-c -machdep ./proof/machdep.yaml -cpp-extra-args=-std=c11 -wp -wp-rte -wp-init-const -wp-alias-vars=table \
	-wp-prover alt-ergo -wp-timeout $(PROVE_TIMEOUT) -wp-par $(PROVE_PAR) -wp-memlimit 1500 -wp-cache none

prove: | $(OUT)
	$(FRAMA_C) common.c -wp-fct $(subst $(eval) ,$(comma),$(strip $(PROVE_FCT))) > $(OUT)/prove.log 2>&1; status=$$?; \
	grep -E '^\[wp\] \[(Timeout|Unknown|Failure|Unsuccess)|Proved goals|^\[kernel\].*[Ee]rror' $(OUT)/prove.log; \
	test $$status = 0 && grep -Eq 'Proved goals: +([0-9]+) / \1$$' $(OUT)/prove.log

# Each proved function's requires must be satisfiable: WP must fail to prove `assert \false`
# first in its body (proof/vacuity.sh).
prove-vacuity: | $(OUT)
	proof/vacuity.sh $(OUT) $(FRAMA_C) -- $(PROVE_FCT)

# GenMC v0.20.0 (docs/DRIVER_PROOFS.md, "Concurrency"): every RC11 execution of small harnesses
# over the real common.c and uring.c, and a model of iocp.c's router; then each harness's
# mutants must fail.
GENMC ?= genmc
genmc:
	GENMC=$(GENMC) sh proof/genmc/check.sh

$(OUT):
	mkdir -p $@

clean:
	rm -rf $(OUT)

.PHONY: all test fuzz prove prove-vacuity genmc clean
