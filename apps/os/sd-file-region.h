#ifndef SUNSTONE_OS_SD_FILE_REGION_H
#define SUNSTONE_OS_SD_FILE_REGION_H
#include <stddef.h>

/* The storage owner admits writes only after it binds the verified session bounds. Read the published session
 * state to mount read-only without a grant. Release a registered flush region only after its volume has drained. */
int os_sd_file_writable(void);
int os_sd_release_file_region(void *base, size_t bytes);
#endif
