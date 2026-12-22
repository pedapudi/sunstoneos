/* USB and SSH settings tasks share the card and the radio owner. */
#include "wifi-card.h"
#include "settings-lock.h"
#include "storage.h"
#include "sunstone_net.h"
#include <errno.h>
#include <string.h>

static int radio_call(struct sunstone_net_call *call)
{
    call->task = xTaskGetCurrentTaskHandle();
    if (!sunstone_net_call_post(call)) return 0;
    /* The caller lends these buffers until the owner completes or closes the queue. */
    const int lent = sunstone_net_call_lend();
    while (atomic_load_explicit(&call->state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    sunstone_net_call_lend_end(lent);
    return call->result;
}

int os_wifi_survey(struct os_wifi_scan *scan)
{
    return radio_call(&(struct sunstone_net_call){.op=SUNSTONE_NET_CALL_WIFI_SCAN, .wifi_scan=scan});
}

static int path_op(enum ssh_file_op op, const char *path)
{
    return (int)os_storage_settings_file_call(&(struct ssh_file_request){.op=op, .path=path});
}

int os_wifi_apply(const struct os_wifi_update *update)
{
    char path[sizeof "/sunstone/wifi/" + OS_WIFI_NAME_BYTES];
    strcat(strcpy(path, "/sunstone/wifi/"), update->name);

    os_settings_lock();
    int rc;
    if (update->record) {
        rc = path_op(SSH_FILE_MKDIR, "/sunstone");
        if (!rc || rc == -EEXIST) rc = path_op(SSH_FILE_MKDIR, "/sunstone/wifi");
        if (!rc || rc == -EEXIST)
            rc = os_storage_file_replace(path, "/sunstone/wifi/.new", update->record, OS_WIFI_CARD_BYTES);
    } else rc = path_op(SSH_FILE_REMOVE, path);
    if (!rc && !radio_call(&(struct sunstone_net_call){.op=SUNSTONE_NET_CALL_WIFI_UPDATE, .wifi_update=update}))
        rc = OS_WIFI_DEFERRED;
    os_settings_unlock();
    return rc;
}
