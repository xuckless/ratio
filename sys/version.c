// The library's version, shared by every backend.

#include "driver.h"

uint32_t ratio_driver_version(void) {
    return (uint32_t)RATIO_DRIVER_VERSION_MAJOR << 16 | RATIO_DRIVER_VERSION_MINOR;
}
