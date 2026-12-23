/* Non-secure and stored priority views of the control interrupt class. */
#include <stdio.h>
#include <stdlib.h>
#include "../include/a733_gic_priority.h"

#define API_MASK_NS 0xb0u /* the port's mask, configMAX_API_CALL_INTERRUPT_PRIORITY 11 << 4 */
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static void view_rules(void)
{
    unsigned control_values = 0, masked_values = 0;
    for (unsigned write = 0; write < 256; ++write) {
        const unsigned stored = A733_GIC_STORED_FROM_NS(write);
        CHECK(stored >= 0x80 && (stored & 7u) == 0);                   /* the stored byte keeps the Group 1 range */
        const int signalled = A733_GIC_SIGNALLED(stored, API_MASK_NS); /* signalled with the kernel mask raised */
        const int above = stored < A733_GIC_STORED_API_FLOOR(API_MASK_NS);
        CHECK(signalled == above);                                     /* above the floor exactly when it passes the mask */
        control_values += signalled;
        masked_values += !signalled;
        CHECK(A733_GIC_STORED_FROM_NS(A733_GIC_NS_VIEW(stored)) == stored); /* a read, then a write, keeps the value */
    }
    CHECK(control_values && masked_values);
    /* The control class passes the raised mask, the API floor and the irq-table minimum do not. */
    CHECK(A733_GIC_SIGNALLED(A733_GIC_CONTROL_STORED, API_MASK_NS));
    CHECK(!A733_GIC_SIGNALLED(A733_GIC_STORED_API_FLOOR(API_MASK_NS), API_MASK_NS));
    CHECK(!A733_GIC_SIGNALLED(0xd8, API_MASK_NS) && !A733_GIC_SIGNALLED(0xf0, API_MASK_NS));
    /* A Non-secure write reads back as the Non-secure view of the stored value. */
    CHECK(A733_GIC_NS_VIEW(A733_GIC_STORED_FROM_NS(A733_GIC_NS_WRITE_FOR_STORED(A733_GIC_CONTROL_STORED))) ==
          A733_GIC_NS_VIEW(A733_GIC_CONTROL_STORED));
    /* With the mask open (Non-secure view 0xf0) every stored priority is signalled. */
    CHECK(A733_GIC_SIGNALLED(0xf8, 0xf8 + 1) && A733_GIC_SIGNALLED(0xe8, 0xf0));
    printf("view rules: %u of 256 writes pass the raised API mask, %u are held off\n", control_values, masked_values);
}

int main(void)
{
    view_rules();
    puts("PASSED");
    return 0;
}
