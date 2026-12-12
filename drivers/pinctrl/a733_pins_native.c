#include "a733_pins_native.h"
#include "sunstone_stack_callbacks.h"
#include "a733_mmio.h"

static int native_enter(void *cookie, uint64_t deadline)
{
    struct a733_pins_native *n=cookie;
    return SS_STACK_CALL(a733_pin_lock.enter, n->locks.enter)(n->locks.cookie,deadline);
}
static void native_leave(void *cookie)
{
    struct a733_pins_native *n=cookie;
    SS_STACK_CALL(a733_pin_lock.leave, n->locks.leave)(n->locks.cookie);
}
static int native_now(void *cookie, uint64_t *value)
{
    struct a733_pins_native *n=cookie;
    return SS_STACK_CALL(a733_pin_lock.now, n->locks.now)(n->locks.cookie,value);
}
static int native_read(void *cookie, uintptr_t address, uint32_t *value)
{
    struct a733_pins_native *n=cookie;
    uint64_t now;
    if (!SS_STACK_CALL(a733_pin_lock.now, n->locks.now)(n->locks.cookie,&now) || !value || !a733_pins_native_address(address,0)) return 0;
    *value=a733_mmio_read32_dsb_sy_both(address);
    return 1;
}
static int native_write(void *cookie, uintptr_t address, uint32_t value)
{
    struct a733_pins_native *n=cookie;
    uint64_t now;
    if (!SS_STACK_CALL(a733_pin_lock.now, n->locks.now)(n->locks.cookie,&now) || !a733_pins_native_address(address,1)) return 0;
    a733_mmio_write32_dsb_sy_both(address,value);
    return 1;
}
int a733_pins_native_init(struct a733_pins_native *n, const struct a733_pins_locks *locks)
{
    if (!n || n->initialized || !locks || !locks->enter || !locks->leave || !locks->now) return 0;
    n->locks=*locks;
    n->operations=(struct a733_pins_operations){
        SS_STACK_BIND(a733_pins_operations.enter, native_enter),
        SS_STACK_BIND(a733_pins_operations.leave, native_leave),
        SS_STACK_BIND(a733_pins_operations.now, native_now),
        SS_STACK_BIND(a733_pins_operations.read, native_read),
        SS_STACK_BIND(a733_pins_operations.write, native_write)
    };
    n->initialized=1;
    return 1;
}
