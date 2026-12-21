/* The board name is shared by cable setup and SSH discovery. */
#include "sunstone_board_name.h"
#include "sunstone_net.h"
#include "net.h"
#include "settings-lock.h"
#include "storage.h"
#include <errno.h>
#include <string.h>

static int hostname_locked(char name[SS_BOARD_NAME_MAX + 1], const char *requested)
{
    _Static_assert(SS_BOARD_NAME_MAX == NET_SSH_NAME_MAX, "SSH discovery returns one DNS label");
    if (!name) return -EINVAL;
    char label[SS_BOARD_NAME_MAX + 1];
    if (requested) {
        size_t bytes = strlen(requested);
        if (!bytes || bytes > SS_BOARD_NAME_MAX || requested[bytes - 1] == '\n' ||
            !os_board_name_parse(label, (const uint8_t *)requested, bytes)) return -EINVAL;
        struct ssh_file_request dir = { .op = SSH_FILE_STAT, .path = "/sunstone" };
        int rc = (int)os_storage_file_call(&dir);
        if (rc == -ENOENT) {
            dir.op = SSH_FILE_MKDIR;
            rc = (int)os_storage_file_call(&dir);
            if (rc == -EEXIST) rc = 0;
        }
        if (rc < 0) return rc;
        label[bytes] = '\n';
        rc = os_storage_file_replace(SS_BOARD_NAME_PATH, "/sunstone/.name.tmp", label, bytes + 1);
        if (rc < 0) return rc;
        label[bytes] = 0;
    }
    struct sunstone_net_call call = { .op = SUNSTONE_NET_CALL_SSH_HOSTNAME,
        .task = xTaskGetCurrentTaskHandle(), .name = requested ? label : NULL, .hostname = name };
    if (!sunstone_net_call_post(&call)) return -ENETDOWN;
    const int lent = sunstone_net_call_lend();  /* on, when an application lent this task more than the radio owner's */
    while (atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    sunstone_net_call_lend_end(lent);
    return call.result == 1 ? 0 : -ENETDOWN;
}
/* A change takes the settings lock from the write to the network owner's answer, so the name the network announces is the
 * one last written to the card (apps/os/settings-lock.h). */
int os_ssh_hostname(char name[SS_BOARD_NAME_MAX + 1], const char *requested)
{
    if (!requested) return hostname_locked(name, NULL);
    os_settings_lock();
    const int rc = hostname_locked(name, requested);
    os_settings_unlock();
    return rc;
}
