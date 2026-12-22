#ifndef LARGE_REGION_SD_READ_H
#define LARGE_REGION_SD_READ_H
#include <stdint.h>
#define SD_READ_INPUT "/input/sd-read"
_Noreturn void compare_sd_reads(uint64_t bytes);
#endif
