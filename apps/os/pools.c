/* ss_pool_usage (include/sunstone_app.h): the in-use count of each OS-wide pool, read from its owner. Each read takes
 * that owner's own lock for a moment and nothing else, so the counts are each exact but not one snapshot together;
 * a leak check judges each count's trend on its own. */
#include "FreeRTOS.h"
#include "task.h"
#include "application.h"
#include "storage.h"
#include "sunstone_app.h"
#include "sunstone_deadline.h"
#include <malloc.h>

/* The storage service is in an image whose application links it (cmake/sunstone-os-core.cmake); without it no file is
 * open. */
extern unsigned os_storage_open_files(void) __attribute__((weak));

void ss_pool_usage(struct ss_pool_usage *usage)
{
    if (!usage) return;
    *usage = (struct ss_pool_usage){0};
    os_ledger_usage(&usage->ledger_bytes, &usage->ledger_meta_bytes);
    usage->heap_bytes = os_heap_in_use();
    usage->c_heap_bytes = mallinfo().uordblks;   /* under the C library's allocator lock */
    usage->tasks = (uint32_t)uxTaskGetNumberOfTasks();
    usage->deadline_owners = sunstone_deadline_owners();
    usage->files = os_storage_open_files ? os_storage_open_files() : 0;
}
