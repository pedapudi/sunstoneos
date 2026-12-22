#ifndef SUNSTONE_OS_STORAGE_H
#define SUNSTONE_OS_STORAGE_H
/* The storage service's OS interface (apps/os/storage.c); the application's is include/sunstone_storage.h. Every call
 * first waits for the startup pass. SFTP and shell file commands use the asynchronous queue. The interpreter
 * and settings commands use the blocking interface to the same worker. */
#include "sunstone_file_request.h"
#include "sunstone_board_name.h"
#include <stddef.h>
#include <stdint.h>

struct os_volume;
struct a733_pin_handoff;
/* The start entry (apps/os/os-services.h): the worker task, whose first work is the startup mount. */
int os_storage_pins(struct a733_pin_handoff *pins);
int os_storage_start(void);
/* 2 mounted writable, 1 mounted read-only, or the negated step and status that left the board without a volume. */
int os_storage_mounted(void);
/* 1 once the startup mount has settled, with or without a volume; never blocks (also declared in application.h). */
int os_storage_settled(void);
/* When it settled, in the deadline clock's microseconds (sunstone_deadline_now_us); 0 before. The supervisor starts the
 * windows of the tasks that wait for it from here (apps/os/os-services.h OS_TASKS_AFTER_VOLUME). */
uint64_t os_storage_settled_us(void);
/* The bench boot's FAT32 image (os_boot()->volume_base, volume_bytes), which the memory ledger holds for the kernel and
 * maps for EL1 (apps/os/large.c): its base and size, or NULL on a card boot or when the ledger refused the range. */
void *os_volume_memory(uint64_t *bytes);
/* Run run(files, context) on the worker, between requests, with the private directories open to it. */
int os_storage_exclusive(int (*run)(struct os_volume *, void *), void *context);
/* One file of os_storage_read_files: its path, and where its bytes go. With data NULL the service places the file in
 * memory of its own from the ledger (os_owner_memory, cached), which the caller keeps, and sets data. The file must
 * hold at most capacity bytes. bytes is its size once every byte is read. */
struct os_storage_file_read { const char *path; void *data; uint64_t capacity, bytes; };
/* Read each file whole, in order, in one request to the worker with the private directories open, so that the list
 * waits for at most the request in progress, and the worker runs only its own code. Stops at the first file that is
 * absent, empty, a directory, larger than its capacity, without memory or not read whole. The number of files read,
 * or a negative errno without a volume. */
int os_storage_read_files(struct os_storage_file_read *files, unsigned count);
/* The board name file's bytes as they are now (0 without one). */
size_t os_storage_board_name(uint8_t line[SS_BOARD_NAME_READ_BYTES]);
const struct os_file_ops *os_storage_file_queue(void);
const struct os_file_system *os_storage_file_system(void);
long os_storage_file_call(struct os_file_request *request);
/* The same with the private directories open, for the settings commands. */
long os_storage_settings_file_call(struct os_file_request *request);
/* Write and close the sibling temporary file before replacing path. The caller reserves the temp name. */
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes);
/* The same, queued and not waited for: path and temp must stay valid (string constants), the bytes are copied. 0 when
 * queued; the replacement's own result is not reported. */
int os_storage_file_replace_detached(const char *path, const char *temp, const void *data, size_t bytes);
/* How many file and directory handles are open (apps/os/pools.c). */
unsigned os_storage_open_files(void);
/* After the stop's storage step (apps/os/storage.c storage_quiesce_step): whether every close and the unmount
 * succeeded. */
int os_storage_clean(void);
#endif
