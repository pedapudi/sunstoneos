/* Which failure notes reach the vector's first-failure call (apps/os/fail_record.h): the first, and one device failure after an
 * application's. Groups: 4 application, 8 NPU, 7 board. */
#include <assert.h>
#include <stdio.h>
#include <pthread.h>
#include "../apps/os/fail_record.h"

static atomic_uint recorded, second;
static unsigned note(unsigned group) { return (unsigned)board_fail_record_wanted(&recorded, &second, (uint32_t)group << 12 | 0x1e5u | 0x80000000u); }
static void reset(void) { recorded = second = 0; }

/* An application's failure and a device's at the same time on two cores: whichever comes first, the device's is recorded.
 * Both threads spin on the round's number, so that they enter the rule within a few instructions of each other. */
enum { ROUNDS = 1000000 };
static atomic_uint round_number, finished;
static unsigned device_wanted;
static void *device(void *unused)
{
    for(unsigned i=1;i<=ROUNDS;++i){
        while(atomic_load(&round_number)!=i){}
        device_wanted=note(8);
        atomic_store(&finished,i);
    }
    return unused;
}
static void together(void)
{
    pthread_t other;
    assert(!pthread_create(&other,NULL,device,NULL));
    for(unsigned i=1;i<=ROUNDS;++i){
        reset();
        atomic_store(&round_number,i);
        for(volatile unsigned wait=i%64;wait;--wait){}
        (void)note(4);
        while(atomic_load(&finished)!=i){}
        assert(device_wanted==1);
    }
    pthread_join(other,NULL);
}

int main(void)
{
    together();
    /* the failure return: the application's failure, then the NPU's, then more */
    reset(); assert(note(4) == 1 && note(8) == 1 && note(8) == 0 && note(7) == 0 && note(4) == 0);
    /* Registered owners retain one secondary RTC record. Their separate
     * descriptor records preserve the remaining faults. */
    reset(); assert(note(4) == 1 && note(11) == 1 && note(11) == 0);
    /* a second application failure (the producer after the main task) is not a device failure */
    reset(); assert(note(4) == 1 && note(4) == 0 && note(8) == 1 && note(8) == 0);
    /* a device failure first keeps its record against every later one */
    reset(); assert(note(8) == 1 && note(7) == 0 && note(4) == 0 && note(8) == 0);
    reset(); assert(note(7) == 1 && note(8) == 0);
    puts("board-fail-record host check passed");
    return 0;
}
