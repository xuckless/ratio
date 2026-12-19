// A main for driver_fuzz.c where clang has no libFuzzer (mingw-w64): random inputs for a
// given time, with no coverage guidance. Same model, same checks.
//
//   driver_fuzz [seconds [seed]]

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int main(int argc, char **argv) {
    long seconds = argc > 1 ? atol(argv[1]) : 60;
    unsigned seed = argc > 2 ? (unsigned)atol(argv[2]) : (unsigned)time(NULL);
    fprintf(stderr, "driver_fuzz: seed %u, %ld s\n", seed, seconds);
    srand(seed);
    static uint8_t input[1024];
    long runs = 0;
    for (time_t end = time(NULL) + seconds; time(NULL) < end; runs++) {
        size_t size = (size_t)rand() % sizeof input;
        for (size_t i = 0; i < size; i++) input[i] = (uint8_t)rand();
        LLVMFuzzerTestOneInput(input, size);
    }
    fprintf(stderr, "driver_fuzz: %ld runs\n", runs);
    return 0;
}
