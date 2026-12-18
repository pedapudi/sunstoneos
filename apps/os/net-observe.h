#ifndef SUNSTONE_OS_NET_OBSERVE_H
#define SUNSTONE_OS_NET_OBSERVE_H
#include "sunstone_obs_owner.h"
#include "net.h"

/* Called only by the owner of the underlying state. The reader never holds
 * a socket pointer or touches the radio, HCI or TCP control block. */
void os_observe_socket(struct ss_obs_writer *, bool udp, bool listening, uint16_t port, const struct stcp_conn *, uint64_t now);
void os_observe_wifi(unsigned stage, unsigned link, bool fault, const struct net *, uint64_t now);
void os_observe_bt(unsigned state, unsigned links, unsigned fault, unsigned detail, unsigned restarts, uint64_t now);
#endif
