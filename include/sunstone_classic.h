#ifndef SUNSTONE_CLASSIC_H
#define SUNSTONE_CLASSIC_H

#include <stdint.h>

/* Optional registration for the Classic transport used by the headset service.
 * Counts reserve ACL link identities, L2CAP channel records, synchronous link
 * identities and RAM link keys for the session. Peer and profile permissions
 * still come from the admitted headset profile. The controller enforces its
 * connection and transmit-credit limits. */
struct ss_bluetooth_classic {
    uint32_t links, channels, synchronous_links, pairings;
};
extern const struct ss_bluetooth_classic ss_bluetooth_classic;
#define SS_BLUETOOTH_CLASSIC_DECLARE(links_, channels_, synchronous_, pairings_) \
    const struct ss_bluetooth_classic ss_bluetooth_classic = { \
        .links = (links_), .channels = (channels_), .synchronous_links = (synchronous_), .pairings = (pairings_) \
    }

#endif
