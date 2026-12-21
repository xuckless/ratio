# libratio_driver without Bazel or Rattle: GNU make and a C11 compiler.
#
#   make                  build/libratio_driver.a and build/libratio_driver.so (.dll on Windows)
#   make test             build and run driver_test
#   make fuzz             build driver_fuzz (clang) and run it for FUZZ_TIME seconds
#   make prove            check common.c's and socket.c's contracts with Frama-C/WP (docs/DRIVER_PROOFS.md)
#   make prove-vacuity    check that no proved function's requires is contradictory
#   make mutants          check that each mutant of proof/mutants.tsv fails its proof
#   (the three in the framac/frama-c:33.0 image: proof/box.sh make prove prove-vacuity mutants)
#   make eva              run Frama-C/Eva over the files with no kernel ring (proof/eva.c)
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

# Twice: with the io_uring features the kernel has, and with all off, so each fallback runs too.
test: $(OUT)/driver_test
	$(OUT)/driver_test
	RATIO_URING_OFF=msg_ring $(OUT)/driver_test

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
	release reaped ratio_driver_notify ratio_buf_bytes ratio_driver_take ratio_driver_take_msg take_held pooled unpool \
	unlend ratio_buf_free lend lend_out ratio_driver_take_buf ratio_driver_take_buf_msg free_returns shut destroy ratio_driver_close \
	check_opcode check_user check_len check_path check_flags push hold
# These move structs in and out of bytes, which WP's Typed model refuses: they are proved in its
# Bytes model, on the same contracts.
PROVE_BYTES_FCT := check_addr fill write_msg
# These have goals Alt-Ergo proves only split, one per path and conjunct (-wp-split).
PROVE_SPLIT_FCT := enqueue free_lent ratio_buf_alloc take_buf_held drain_closed
# socket.c's moves between ratio_addr and ratio_dgram and the OS's sockaddrs and control messages,
# in the Bytes model, over glibc's layouts (proof/include); __cmsg_nxthdr is glibc's, copied there.
PROVE_SOCKET_FCT := to_sockaddr from_sockaddr add_control to_control from_control __cmsg_nxthdr
comma := ,
list = $(subst $(eval) ,$(comma),$(strip $(1)))
# -wp-alias-vars=table keeps the handle table in WP's heap. Kept as a plain logic value, as WP
# does for a global whose address C never takes, the drivers it points to were given a region
# that made any live driver contradictory, and every contract over one held vacuously
# (docs/DRIVER_PROOFS.md, "Mutants WP rejects").
PROVE_TIMEOUT ?= 60
PROVE_PAR ?= 6
FRAMA_C := frama-c -machdep ./proof/machdep.yaml -cpp-extra-args=-std=c11 -wp -wp-rte -wp-init-const -wp-alias-vars=table \
	-wp-prover alt-ergo -wp-timeout $(PROVE_TIMEOUT) -wp-par $(PROVE_PAR) -wp-memlimit 1500 -wp-cache none \
	-cpp-frama-c-compliant
# Frama-C's preprocessor: proof/include ahead of Frama-C's libc, for the headers socket.c needs that
# it lacks or lays out unlike glibc. In CPP, which Frama-C reads, as vacuity.sh splits the command.
prove prove-vacuity mutants eva: export CPP := gcc -C -E -I. -Iproof/include
# Each run with functions: name:functions. Its WP options by name, in PROVE_Name. The lemmas,
# which -wp-fct leaves out, are a run of their own with no functions (PROVE_LEMMAS= drops it).
PROVE_LEMMAS ?= Lemma:
PROVE_RUNS = $(foreach r,Typed Bytes Split Socket,$(if $(strip $(PROVE_$(r)_FCT)),$(r):$(call list,$(PROVE_$(r)_FCT)))) $(PROVE_LEMMAS)
PROVE_Typed_FCT = $(PROVE_FCT)
PROVE_Bytes_FCT = $(PROVE_BYTES_FCT)
PROVE_Split_FCT = $(PROVE_SPLIT_FCT)
PROVE_Socket_FCT = $(PROVE_SOCKET_FCT)
PROVE_Typed := -wp-model Typed
PROVE_Bytes := -wp-model Bytes
PROVE_Split := -wp-model Typed -wp-split
PROVE_Socket := -wp-model Bytes
PROVE_Lemma := -wp-model Typed -wp-prop=@lemma

# First the arithmetic the socket.c proofs take as given, against this libc (proof/cmsg_align.c).
prove: | $(OUT)
	$(CC) -O2 proof/cmsg_align.c -o $(OUT)/cmsg_align && $(OUT)/cmsg_align
	test -n "$(PROVE_RUNS)" || exit 1; rm -f $(OUT)/prove-*.log; status=0; \
	for run in $(PROVE_RUNS); do \
		log=$(OUT)/prove-$${run%%:*}.log; \
		f=common.c; case $$run in Typed:*) o='$(PROVE_Typed)';; Bytes:*) o='$(PROVE_Bytes)';; Split:*) o='$(PROVE_Split)';; \
			Socket:*) o='$(PROVE_Socket)'; f=socket.c;; Lemma:*) o='$(PROVE_Lemma)';; esac; \
		fct=$${run#*:}; $(FRAMA_C) $$o $$f $${fct:+-wp-fct $$fct} > $$log 2>&1 || status=1; \
		grep -E '^\[wp\] \[(Timeout|Unknown|Failure|Unsuccess)|Proved goals|^\[kernel\].*[Ee]rror' $$log; \
		grep -Eq 'Proved goals: +([0-9]+) / \1$$' $$log || status=1; \
	done; test $$status = 0

# Each proved function's requires must be satisfiable: WP must fail to prove `assert \false`
# first in its body (proof/vacuity.sh).
prove-vacuity: | $(OUT)
	for run in $(filter-out Lemma:,$(PROVE_RUNS)); do \
		f=common.c; case $$run in Typed:*) o='$(PROVE_Typed)';; Bytes:*) o='$(PROVE_Bytes)';; Split:*) o='$(PROVE_Split)';; \
			Socket:*) o='$(PROVE_Socket)'; f=socket.c;; esac; \
		proof/vacuity.sh $(OUT)/$${run%%:*} $$f $(FRAMA_C) $$o -- $$(echo $${run#*:} | tr , ' ') || exit 1; \
	done

# Each row of proof/mutants.tsv is a change to common.c, socket.c or a proof header that `make prove`
# of its function must reject (or, a known hole, still prove), docs/DRIVER_PROOFS.md "Mutants".
# MUTANTS_PAR at once.
MUTANTS_PAR ?= 3
mutants: | $(OUT)
	proof/mutants.sh $(OUT)/mutants proof/mutants.tsv $(MUTANTS_PAR) PROVE_TIMEOUT=$(PROVE_TIMEOUT) PROVE_PAR=$(PROVE_PAR)

# Eva over the driver's files that need no kernel ring, as proof/eva.c's closed program
# (docs/DRIVER_PROOFS.md, "Stage 5"). Its alarms are explained there, not zero: it fails when
# their count is not EVA_ALARMS, so a new one is triaged before it is let in.
EVA_ALARMS := 625
eva: | $(OUT)
	frama-c -machdep ./proof/machdep.yaml -cpp-extra-args=-std=c11 -cpp-frama-c-compliant \
		common.c socket.c posix.c version.c proof/eva.c -eva -main main -then -metrics -metrics-eva-cover > $(OUT)/eva.log 2>&1
	sed -n '/ANALYSIS SUMMARY/,/have been proven/p' $(OUT)/eva.log
	grep -Eq '^  $(EVA_ALARMS) alarms generated' $(OUT)/eva.log || { echo "eva: not $(EVA_ALARMS) alarms: triage the change"; exit 1; }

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

.PHONY: all test fuzz prove prove-vacuity mutants eva genmc clean
