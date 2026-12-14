#ifndef BLUETOOTH_CHECK_PERIPHERAL_H
#define BLUETOOTH_CHECK_PERIPHERAL_H

#include "sunstone_app.h"

struct bluetooth_peripheral_input {
    uint8_t nonce[12], seed[16];
};
struct bluetooth_peripheral_exact_input {
    struct bluetooth_peripheral_input peer;
    uint32_t exact;
};

/* The peripheral case: in is the peer record, a struct bluetooth_peripheral_input or, for the exact case, a
 * struct bluetooth_peripheral_exact_input, bytes long. */
_Noreturn void bluetooth_check_peripheral(const void *in, size_t bytes);

#endif
