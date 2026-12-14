#ifndef SUNSTONE_OS_STORAGE_H
#define SUNSTONE_OS_STORAGE_H
/* The storage service's OS interface (apps/os/storage.c); the application's is include/sunstone_storage.h. Every call
 * first waits for the startup pass. SSH calls the queue from its poll loop; SFTP, the interpreter and the settings
 * commands use the blocking interface to the same worker. */
#include "ssh_file_request.h"
#include "sunstone_board_name.h"
#include <stddef.h>
#include <stdint.h>

struct ssh_files;
struct a733_pin_handoff;
/* The start entry (apps/os/os-services.h): the worker task, whose first work is the startup mount. */
int os_storage_task_privileged(void (*entry)(void *), void *context);
int os_storage_pins(struct a733_pin_handoff *pins);
int os_storage_start(void);
/* 2 mounted writable, 1 mounted read-only, or the negated step and status that left the board without a volume. */
int os_storage_mounted(void);
/* 1 once the startup mount has settled, with or without a volume; never blocks (also declared in application.h). */
int os_storage_settled(void);
/* The bench boot's FAT32 image (os_boot()->volume_base, volume_bytes), which the memory ledger holds for the kernel and
 * maps for EL1 (apps/os/large.c): its base and size, or NULL on a card boot or when the ledger refused the range. */
void *os_volume_memory(uint64_t *bytes);
/* Size the flush buffers: files writable descriptors of each bytes (a multiple of 512). The first declaration sizes
 * them; a later one within it returns 0, a larger one -EBUSY. */
int os_storage_declare(unsigned files, size_t each);
/* Run run(files, context) on the worker, between requests, with the private directories open to it. */
int os_storage_exclusive(int (*run)(struct ssh_files *, void *), void *context);
/* The board name file's bytes as the startup pass read them (0 without one). */
size_t os_storage_board_name(uint8_t line[SS_BOARD_NAME_READ_BYTES]);
const struct ssh_file_ops *os_storage_file_queue(void);
const struct ssh_fs *os_storage_file_system(void);
long os_storage_file_call(struct ssh_file_request *request);
/* The same with the private directories open, for the settings commands. */
long os_storage_settings_file_call(struct ssh_file_request *request);
/* Write and close the sibling temporary file before replacing path. The caller reserves the temp name. */
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes);
/* The application's finish (ss_finish): closes admission, drains accepted requests, closes every remaining descriptor
 * and unmounts; os_storage_retired holds once the worker has done so, and os_storage_clean says whether every close
 * and the unmount succeeded. */
void os_storage_retire(void);
int os_storage_retired(void);
int os_storage_clean(void);
#endif
