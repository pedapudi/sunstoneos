#ifndef SUNSTONE_OS_SD_FILE_REGION_H
#define SUNSTONE_OS_SD_FILE_REGION_H
#include <stddef.h>
#include <stdint.h>

/* The storage owner admits writes only after it binds the verified session bounds. Read the published session
 * state to mount read-only without a grant. Release a registered flush region only after its volume has drained. */
int os_sd_file_writable(void);
int os_sd_release_file_region(void *base, size_t bytes);
/* The storage service's use of the card (apps/os/storage.c): in an image that links the service it is the card's only
 * user, and the application's ss_storage_* calls are refused. The meanings are those of include/sunstone_storage.h. */
struct fwr_device;
int os_sd_writes_enable(const void *bounds, size_t bytes);
/* The session's card-write grant: its first input as the bounds, when the session grants SS_DEVICE_CARD_WRITE and the input
 * matches its sealed digest; 0 otherwise. The owner enables writes for no other bounds. */
int os_sd_session_bounds(const uint8_t **blob, size_t *bytes);
int os_sd_reads_open(void);
int os_sd_file_region(void *base, size_t bytes);
int os_sd_file_device(struct fwr_device *);
#endif
