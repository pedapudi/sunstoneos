#!/usr/bin/env python3
"""Exercise the USB and radio stop adapters without hardware access."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/owner-wakes.h', 'include/a733_typec.h', 'apps/os/board-slots.h', 'apps/os/client.c', 'apps/os/main.c', 'apps/os/quiesce.h', 'include/a733_fault_order.h',
                'checks/os-quiesce-radio.py', 'apps/os/quiesce.c', 'apps/os/radio.c', 'apps/os/radio_scan.c',
                'apps/os/board-radio.c', 'apps/os/radio-bench.c']

PRELUDE = r'''
#define SUNSTONE_A733_USB_FAILURE_TEST 1
#include "board-slots.h"
#include "owner-wakes.h"
struct os_usb_owner_wakes os_usb_owner_wakes;
#include "quiesce.h"
#include "os-services.h"
#include "a733_fault_block.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
static unsigned returning=1, failing=1, registered, notifications, fatal, closing, application_wakes;
static uint64_t published_deadline;
/* Whether a class call has opened the USB host (apps/os/services.c). */
static int usb_opened=1;
static int os_service_started(enum os_service s) {assert(s==OS_SERVICE_USB_HOST); return usb_opened;}
static int os_stop_requested(void) {return closing;}
/* PARKED: the stop's application step has parked the application (os_application_stopped, apps/os/application.c). */
static int parked;
static int os_application_stopped(void) {return parked;}
static unsigned retires;
static void os_usb_service_retire(void) {++retires;}
uint32_t a733_typec_diagnostic(void) {return 0;}
/* FAILING: a stop runs (its target set), which holds every owner's failure; no owner is excluded (apps/os/quiesce.c). */
static int resident_stop(void) {return failing;}
static int skipped(const struct os_quiesce *q) {(void)q; return 0;}
static uint64_t os_stop_deadline_us(void) {return published_deadline;}
/* The Type-C stop's request and result (USB_SUPPORT), which the step reaches before the support code. */
static int a733_typec_native_stop_request(void *typec,uint64_t deadline);
/* A revoke wakes both Type-C owners (platform/a733/typec_native.c revoked). */
static unsigned revokes;
void a733_typec_revoke(struct a733_typec *provider) {(void)provider;++revokes;}
static int a733_typec_native_stop_result(void *typec);
static struct {
 void *handles[BOARD_SLOT_COUNT]; atomic_uint result; struct { uint64_t deadline_us; } session;
 struct {unsigned core_started,stop_phase; struct {unsigned marker,fault_line,guard_fault;} core;
   struct {unsigned stop_phase,failed; uint32_t fault_order; enum a733_fault_block block;} platform;} host;
 /* The Type-C stop's progress words that the USB stop's step-6 wait reports (apps/os/client.c usb_return_poll). */
 struct {unsigned marker,opened; uint32_t fault_order; enum a733_fault_block block; atomic_uint provider_stopped,power_stopped; unsigned stop_phase;
   struct a733_typec provider; struct {unsigned state;} bus;} typec;
} board;
#ifndef SUNSTONE_CRUMB_FAIL_BOARD
#define SUNSTONE_CRUMB_FAIL_BOARD 1u
#endif
#undef SUNSTONE_CRUMB_HERE
#undef SUNSTONE_CRUMB_FAIL_SITE
#define SUNSTONE_CRUMB_HERE() ((const void *)1)
#define SUNSTONE_CRUMB_FAIL_SITE(group) (1u<<12)
static int os_returning(void) { return returning; }
static void xTaskNotifyGive(void *task) { assert(task); ++notifications; }
static void os_application_wake_main(void) { ++application_wakes; }
static void platform_exit(unsigned detail) { (void)detail; abort(); }
static void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{ (void)site; (void)value; (void)caller; ++fatal; }
int os_quiesce_register(struct os_quiesce *q)
{ assert(q->order==OS_QUIESCE_DEVICES); ++registered; q->registered=1; return 1; }
int os_quiesce_requested(const struct os_quiesce *q) { return atomic_load(&q->requested); }
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q) { return atomic_load(&q->result); }
'''

USB_SUPPORT = r'''
static int halt_result,irq_result,broker_idle,platform_result,typec_result,request_result=1;
static unsigned halt_calls,irq_calls,platform_calls,broker_stops,typec_requests;
static uint64_t usb_now;
static uint64_t a733_smp_counter(void) {return usb_now*24;}
static void os_usb_service_dispatch(void) {assert(halt_result==1&&irq_result==1);}
static int os_usb_service_idle(void) {return broker_idle;}
static unsigned os_usb_service_busy(void) {return 0;}
static uint32_t usb_stop_state(void) {return 0;}
static int usb_return_waits(unsigned step,uint32_t state) {(void)step;(void)state;return 0;}
static int expiring;
static void os_usb_service_stopped(void) {assert(halt_result==1&&irq_result==1);++broker_stops;}
static void os_usb_serial_native_stopped(void) {assert(halt_result==1&&irq_result==1);}
static int a733_xhci_stop_draining(const void *core) {(void)core;return halt_result==0;}
static int board_host_irq_before(void) {return 1;}
static int board_host_irq_after(void) {return 1;}
static int a733_usb2_native_halt(void *host,uint64_t deadline)
{(void)host;assert(deadline==3000000);++halt_calls;return halt_result;}
static int board_host_irq_retire(uint64_t deadline) {assert(deadline==3000000&&halt_result==1);++irq_calls;return irq_result;}
static int a733_usb2_native_stop(void *host,uint64_t deadline)
{(void)host;assert(deadline==3000000&&halt_result==1&&irq_result==1&&broker_idle);++platform_calls;return platform_result;}
static int a733_typec_native_stop_request(void *typec,uint64_t deadline)
{(void)typec;assert(deadline==3000000&&(platform_result==1||halt_result<0||irq_result<0||platform_result<0||
  atomic_load(&board.result)==2||usb_now>=deadline||expiring));
 ++typec_requests;return request_result;}
static int a733_typec_native_stop_result(void *typec) {(void)typec;return typec_result;}
'''

USB_CASES = r'''
static void reset_usb(void)
{
 atomic_store(&usb_quiesce.result,OS_QUIESCE_PENDING);
 atomic_store(&usb_quiesce.fault_state,0);atomic_store(&usb_quiesce.requested,1);
 halt_result=irq_result=platform_result=typec_result=0;broker_idle=request_result=1;
 halt_calls=irq_calls=platform_calls=broker_stops=typec_requests=0;
 usb_now=0;usb_held_detail=usb_held_value=0;
 board.host.core_started=1;atomic_store(&usb_quiesce.contained,0);
 board.host.stop_phase=0;board.host.platform.failed=0;board.host.platform.block=A733_FAULT_BLOCK_UNOPENED;
 board.typec.opened=1;board.typec.block=A733_FAULT_BLOCK_UNOPENED;
}
int main(void)
{
    assert(!os_usb_failure_ready());os_usb_failure_checkpoint(1);assert(!os_usb_failure_ready());
    struct a733_typec port={.state=A733_TYPEC_LOOK};
    os_usb_observe_look(&port);assert(!os_usb_failure_ready());
    port.wait_irq=1;os_usb_observe_look(&port);assert(os_usb_failure_ready());
    os_usb_observe_look(&port);assert(application_wakes==2);
    /* A sink that never takes power returns to LOOK without an IRQ wait. */
    atomic_store(&usb_failure_checkpoints,1);
    port.wait_irq=0;port.dropped[5]=1;port.cc[0]=1;port.cc[1]=2;
    os_usb_observe_look(&port);assert(os_usb_failure_ready()&&application_wakes==3);
    assert(atomic_load(&os_usb_owner_wakes.look)==0x2090);
    atomic_store(&usb_failure_checkpoints,0);
    os_usb_failure_checkpoint(16);assert(os_usb_failure_ready()&&application_wakes==4);
    /* Every lifetime registers the owner (power-plan D1: a resident stop steps it too). */
    returning=0;assert(os_usb_quiesce_start()&&registered==1);
    returning=1;
    board.handles[BOARD_SLOT_USB2]=(void *)1;
    /* A USB host that no call opened has touched nothing: the stop completes without waking its owner. */
    usb_opened=0;
    assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_DONE&&notifications==0);
    atomic_store(&usb_quiesce.result,OS_QUIESCE_PENDING);usb_opened=1;
    assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_PENDING&&notifications==1&&!retires);
    /* A parked application holds class handles it will never release: the step retires the class service for it, which
     * ends its requests and returns its borrowed pages, before waking the owner. */
    parked=1;
    assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_PENDING&&notifications==2&&retires==1);
    parked=0;
    /* A host that failed outside the stop is contained and its task suspended: the step requests the Type-C stop
     * itself, waits only for it and completes, without waking the suspended host task or sitting out the bound. */
    {
      const uint64_t saved=published_deadline;
      for(unsigned outcome=0;outcome<3;++outcome){
        atomic_store(&usb_quiesce.result,OS_QUIESCE_PENDING);atomic_store(&usb_quiesce.fault_state,0);
        atomic_store(&board.result,2);board.handles[BOARD_SLOT_TYPEC]=board.handles[BOARD_SLOT_POWER]=(void *)2;
        typec_requests=0;typec_result=0;request_result=1;notifications=0;
        published_deadline=0;
        assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_PENDING&&!typec_requests&&!notifications);
        published_deadline=3000000;
        assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_PENDING&&typec_requests==1&&notifications==2);
        assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_PENDING&&typec_requests==2&&notifications==4);
        if(outcome==0){typec_result=1;assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_DONE&&!atomic_load(&usb_quiesce.fault_state));}
        if(outcome==1){typec_result=-1;assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_FAULT&&(usb_quiesce.site&0xfffu)==0x804);}
        if(outcome==2){request_result=-1;assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_FAULT&&(usb_quiesce.site&0xfffu)==0x804);}
        assert(!fatal&&notifications==4);
      }
      atomic_store(&board.result,0);board.handles[BOARD_SLOT_TYPEC]=board.handles[BOARD_SLOT_POWER]=0;published_deadline=saved;
      typec_requests=0;typec_result=0;request_result=1;
      atomic_store(&usb_quiesce.result,OS_QUIESCE_PENDING);atomic_store(&usb_quiesce.fault_state,0);
    }
    notifications=1;
    usb_stop_fault(0x801,2);
    assert(usb_quiesce.step(&usb_quiesce)==OS_QUIESCE_FAULT);
    assert(usb_quiesce.site==0x1801&&usb_quiesce.value==2&&!fatal);
    usb_stop_fault(0x801,1);assert(usb_quiesce.value==2&&!fatal);
    atomic_store(&usb_quiesce.fault_state,0);
    usb_stop_fault(0x801,1);assert(usb_quiesce.value==1&&!fatal);
    /* A requested normal return uses the same fault latch. */
    failing=0;atomic_store(&usb_quiesce.requested,1);
    atomic_store(&usb_quiesce.result,OS_QUIESCE_PENDING);
    atomic_store(&usb_quiesce.fault_state,0);
    usb_stop_fault(0x801,2);
    assert(os_quiesce_result(&usb_quiesce)==OS_QUIESCE_FAULT&&usb_quiesce.value==2&&!fatal);
    os_quiesce_complete(&usb_quiesce);
    assert(os_quiesce_result(&usb_quiesce)==OS_QUIESCE_FAULT);
    atomic_store(&usb_quiesce.requested,0);
    /* Outside a stop the USB host is a device that failed: the record is kept, the board is not failed and the result
     * stays PENDING, so a later stop still runs the host's shutdown (apps/os/quiesce.c os_quiesce_fault_at). */
    atomic_store(&usb_quiesce.fault_state,0);atomic_store(&usb_quiesce.result,OS_QUIESCE_PENDING);
    failing=0;usb_stop_fault(0x801,1);
    assert(!fatal&&atomic_load(&usb_quiesce.fault_state)==2&&usb_quiesce.value==1&&
        os_quiesce_result(&usb_quiesce)==OS_QUIESCE_PENDING);
    reset_usb();
    closing=1;published_deadline=0;assert(usb_return_unpublished());
    published_deadline=3000000;assert(!usb_return_unpublished());
    closing=0;published_deadline=0;assert(!usb_return_unpublished());
    assert(!usb_return_poll(0)&&!halt_calls); /* Deadline not published yet. */
    assert(!usb_return_poll(3000000)&&halt_calls==1&&!irq_calls);
    halt_result=1;assert(!usb_return_poll(3000000)&&irq_calls==1&&!broker_stops);
    irq_result=1;broker_idle=0;assert(!usb_return_poll(3000000)&&broker_stops==1&&!platform_calls);
    broker_idle=1;assert(!usb_return_poll(3000000)&&platform_calls==1&&!typec_requests);
    platform_result=1;assert(!usb_return_poll(3000000)&&typec_requests==1);
    assert(os_quiesce_result(&usb_quiesce)==OS_QUIESCE_PENDING);
    typec_result=1;assert(usb_return_poll(3000000)==1&&os_quiesce_result(&usb_quiesce)==OS_QUIESCE_DONE);
    reset_usb();halt_result=1;assert(!usb_return_poll(3000000)&&irq_calls==1);
    /* Past the bound (0x805) the Type-C stop is still requested before the fault is recorded. */
    usb_now=3000000;assert(usb_return_poll(3000000)==-1&&irq_calls==1&&halt_calls==1&&typec_requests==1);
    assert((usb_quiesce.site&0xfffu)==0x805);
    /* At the class's overrun the expired hook requests the Type-C stop and revokes the provider, which wakes its owners. */
    {const uint64_t saved=published_deadline;reset_usb();published_deadline=3000000;expiring=1;revokes=0;
     usb_quiesce.expired(&usb_quiesce);assert(typec_requests==1&&revokes==1);
     published_deadline=0;usb_quiesce.expired(&usb_quiesce);assert(typec_requests==1&&revokes==2);
     expiring=0;published_deadline=saved;}
    /* Untouched constructors use the same published terminal proofs. */
    reset_usb();board.host.core_started=0;
    halt_result=irq_result=platform_result=typec_result=1;
    assert(usb_return_poll(3000000)==1&&os_quiesce_result(&usb_quiesce)==OS_QUIESCE_DONE);
    /* A host step fails before the Type-C step (the controller's halt, the interrupt retirement, the platform stop):
     * the Type-C stop is requested at once, and the USB part of the stop stays pending, its fault unrecorded, until the
     * Type-C stop is terminal (its S_TWI1 idle after a STOP). Then the first fault is recorded as it was. At the bound it
     * is recorded as it stands. */
    for(unsigned fault=0;fault<4;++fault){
      reset_usb();halt_result=irq_result=platform_result=1;
      if(fault==0)halt_result=-1;if(fault==1)irq_result=-1;if(fault==2)platform_result=-1;if(fault==3)halt_result=-1;
      const unsigned detail=fault==0||fault==3?0x801:fault==1?0x802:0x803;
      assert(!usb_return_poll(3000000)&&typec_requests==1);
      assert(os_quiesce_result(&usb_quiesce)==OS_QUIESCE_PENDING&&!atomic_load(&usb_quiesce.fault_state)&&!fatal);
      /* The host steps are not repeated while the fault is held. */
      halt_result=irq_result=platform_result=1;
      const unsigned halts=halt_calls,irqs=irq_calls,platforms=platform_calls;
      assert(!usb_return_poll(3000000)&&os_quiesce_result(&usb_quiesce)==OS_QUIESCE_PENDING&&typec_requests==1);
      assert(halt_calls==halts&&irq_calls==irqs&&platform_calls==platforms);
      /* A failed halt or platform stop loses the host (a733_usb2_native_lost), whose fault gates its own block. */
      if(fault!=1){board.host.platform.failed=1;board.host.platform.block=A733_FAULT_BLOCK_OFF;}
      if(fault==3)usb_now=3000000;else typec_result=fault==2?-1:1;
      assert(usb_return_poll(3000000)==-1&&os_quiesce_result(&usb_quiesce)==OS_QUIESCE_FAULT&&!fatal);
      assert((usb_quiesce.site&0xfffu)==detail);
      /* Contained only with both blocks off: the host lost with its block gated, and Type-C stopped. A failed interrupt
       * retirement leaves the host unlost, the bound leaves Type-C unstopped, and a failed Type-C stop leaves S_TWI1 as
       * its fault left it (here not gated). */
      assert(atomic_load(&usb_quiesce.contained)==(fault==0));
    }
    /* The marks that decide containment, one at a time, from a host lost with its block gated and Type-C stopped. */
    for(unsigned c=0;c<6;++c){
      reset_usb();halt_result=-1;board.host.platform.failed=1;board.host.platform.block=A733_FAULT_BLOCK_OFF;typec_result=1;
      if(c==1)board.host.platform.block=A733_FAULT_BLOCK_UNKNOWN; /* a gate or reset write failed: may still run */
      if(c==2){board.host.platform.failed=0;board.host.stop_phase=3;} /* the host stopped; the fault is not its own */
      if(c==3){typec_result=-1;board.typec.block=A733_FAULT_BLOCK_OFF;} /* Type-C failed its stop with S_TWI1 gated */
      if(c==4){typec_result=-1;board.typec.opened=0;} /* Type-C never opened S_TWI1 */
      if(c==5){typec_result=-1;board.typec.block=A733_FAULT_BLOCK_UNKNOWN;} /* S_TWI1 may still be clocked */
      if(c==2){halt_result=irq_result=platform_result=1;typec_result=-1;board.typec.block=A733_FAULT_BLOCK_OFF;}
      (void)usb_return_poll(3000000);(void)usb_return_poll(3000000);
      assert(os_quiesce_result(&usb_quiesce)==OS_QUIESCE_FAULT&&!fatal);
      assert(atomic_load(&usb_quiesce.contained)==(c!=1&&c!=5));
    }
    for(unsigned fault=0;fault<5;++fault){
      reset_usb();halt_result=irq_result=platform_result=typec_result=1;
      if(fault==0)halt_result=-1;if(fault==1)irq_result=-1;
      if(fault==2)platform_result=-1;if(fault==3)request_result=-1;if(fault==4)typec_result=-1;
      assert(usb_return_poll(3000000)==-1&&os_quiesce_result(&usb_quiesce)==OS_QUIESCE_FAULT&&!fatal);
      os_quiesce_complete(&usb_quiesce);assert(os_quiesce_result(&usb_quiesce)==OS_QUIESCE_FAULT);
    }
    return 0;
}
'''




def function(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 0
    for offset in range(opening, len(source)):
        depth += source[offset] == '{'
        depth -= source[offset] == '}'
        if not depth:
            return source[start:offset + 1] + '\n'
    raise AssertionError('unclosed function: ' + signature)


def build(out, name, body, cases):
    folder = out / name
    folder.mkdir(parents=True, exist_ok=True)
    source, binary = folder / 'check.c', folder / 'check'
    # Run the production fault/completion transitions. The request bit here
    # represents a class whose supervisor publication is already complete.
    registry = (ROOT / 'apps/os/quiesce.c').read_text()
    # A fault's record and its "no device" outside a stop (os_quiesce_fault_at); the services and the board's note are
    # not linked, so the weak hooks are null and the noting is a stub.
    hooks = ('#include "a733_fault_order.h"\n'
             'extern void os_service_absent(enum os_service) __attribute__((weak));\n'
             'extern void board_fail_note(uint32_t,uint32_t,const void *) __attribute__((weak));\n'
             'void os_quiesce_note_recorded(void (*note)(uint32_t,uint32_t,const void *),int all){(void)note;(void)all;}\n'
             'static atomic_uint_fast64_t recorded_orders;\n')
    transitions = hooks + ''.join(function(registry, f) for f in (
        'static void order_recorded(', 'void os_quiesce_complete(', 'int os_quiesce_stopping(', 'int os_quiesce_recorded(', 'static void record(',
        'static void note_due(',
        'int os_quiesce_fault_at(', 'int os_quiesce_fault(', 'void os_quiesce_order_noted(', 'void os_quiesce_contained('))
    source.write_text(PRELUDE + transitions + body + cases)
    subprocess.run(['clang-21', '-std=c11', '-Wall', '-Wextra', '-Wno-unused-function',
                    '-fsanitize=address,undefined', '-I' + str(ROOT / 'apps/os'), '-I' + str(ROOT / 'include'),
                    str(source), '-o', str(binary)], check=True, capture_output=True)
    return subprocess.run([str(binary)], capture_output=True, text=True)


def usb(out):
    source = (ROOT / 'apps/os/client.c').read_text()
    body = source[source.index('static enum os_quiesce_result usb_quiesce_step'):source.index('void os_application_usb_changed(void);')]
    body += USB_SUPPORT + function(source, 'static unsigned usb_held_detail') + function(source, 'static int usb_return_poll(')
    result = build(out, 'usb', body, USB_CASES)
    assert result.returncode == 0, result.stderr
    registration = 'os_quiesce_register(&usb_quiesce)'
    assert body.count(registration) == 1
    assert build(out, 'usb-no-registration', body.replace(registration, '1'), USB_CASES).returncode != 0
    step = '    if(os_quiesce_fault_at(&usb_quiesce,host?host:typec,site,value,caller))return;'
    assert body.count(step) == 1
    assert build(out, 'usb-exit-in-return', body.replace(step, step.replace('return;', '{platform_exit(6);return;}')), USB_CASES).returncode != 0
    halt = 'int result=a733_usb2_native_halt(&board.host,deadline);'
    assert build(out, 'usb-skip-halt-proof', body.replace(halt, 'int result=1;'), USB_CASES).returncode != 0
    # A host step's fault recorded at once, as before: the reset could land on a Type-C transfer still in flight.
    # A host failed outside the stop: the step waking the suspended host task instead of finishing the Type-C stop.
    contained = 'if(atomic_load_explicit(&board.result,memory_order_acquire)==2){'
    assert body.count(contained) == 1
    assert build(out, 'usb-failed-host-waits-on-its-task', body.replace(contained, 'if(0){'), USB_CASES).returncode != 0
    hold = 'if(a733_smp_counter()/24<deadline&&!a733_typec_native_stop_result(&board.typec))'
    assert body.count(hold) == 1
    assert build(out, 'usb-host-fault-not-held', body.replace(hold, 'if(0)'), USB_CASES).returncode != 0
    # A fault marked contained whatever its blocks: a later class would start with the host or S_TWI1 still running.
    marked = 'if(usb_contained())os_quiesce_contained(&usb_quiesce);'
    assert body.count(marked) == 1
    assert build(out, 'usb-contained-always', body.replace(marked, 'os_quiesce_contained(&usb_quiesce);'), USB_CASES).returncode != 0
    assert build(out, 'usb-contained-never', body.replace(marked, ''), USB_CASES).returncode != 0
    typec = 'result=a733_typec_native_stop_result(&board.typec);'
    assert build(out, 'usb-skip-typec-proof', body.replace(typec, 'result=1;'), USB_CASES).returncode != 0
    assert 'if(usb_return_unpublished())' in source
    assert 'if(board.host.platform.phase==6u&&!board.host.core_started)os_usb_failure_checkpoint(1);' in source
    assert 'if(os_quiesce_requested(&usb_quiesce))goto stopped;' in source
    assert 'if(os_quiesce_requested(&usb_quiesce))break;' in source
    patch = (ROOT / 'apps/os/main.c').read_text()
    # The Type-C provider and power task keep polling while a return's deadline is unpublished: they monitor an
    # energized output on a 10 ms freshness lease, shorter than the supervisor's 20 ms cadence (apps/os/typec-wait.h).
    assert patch.count('os_returning()&&os_stop_requested()&&!os_stop_deadline_us()') == 0
    assert '(!os_usb_quiesce_start||!os_usb_quiesce_start())' in patch
    print('PASS USB stop: a parked application\'s class handles are retired; original owner orders halt, IRQ, broker, platform and Type-C proofs; faults stay latched; a host step\'s fault waits for the Type-C stop; a host failed before the stop finishes only the Type-C stop; a fault is marked contained only with the host and Type-C blocks off; eight mutants fail')


RETURN_WAIT_PRELUDE = r'''
#include "board-slots.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
enum {SUNSTONE_DEADLINE_ERROR=-1,SUNSTONE_DEADLINE_NOTIFIED=0,SUNSTONE_DEADLINE_EXPIRED=1};
#define OS_NO_DEADLINE_US UINT64_C(0x0fffffffffffffff)
static uint64_t clock_us,step_us;
static unsigned waits;
static uint32_t usb_return_state;
/* Each read of the clock finds the task preempted for step_us since the last one. */
static uint64_t sunstone_deadline_now_us(void) {clock_us+=step_us;return clock_us;}
/* As runtime/deadline.c: a wait whose end is already past expires at once; only a refused wait is an error. */
static int sunstone_deadline_wait_until(uint64_t until)
{++waits;if(clock_us<until)clock_us=until;return SUNSTONE_DEADLINE_EXPIRED;}
/* The return's failure asks the Type-C owners to stop at the bound and wakes both first. */
static struct {void *handles[BOARD_SLOT_COUNT];int typec;} board={.handles={[BOARD_SLOT_TYPEC]=(void *)2,[BOARD_SLOT_POWER]=(void *)3}};
static unsigned stop_requests,notifies;
static uint64_t requested;
static int a733_typec_native_stop_request(void *typec,uint64_t deadline) {(void)typec;++stop_requests;requested=deadline;return 1;}
static void xTaskNotifyGive(void *task) {(void)task;++notifies;}
static void usb_fail_value(uint32_t value)
{(void)value;if(stop_requests!=1||requested!=3000000||notifies!=2)exit(99);exit(10+(int)waits);}
static void vTaskSuspend(void *task) {(void)task;abort();}
'''

RETURN_WAIT_CASES = r'''
int main(void)
{
    /* Preempted for 60 us between its reads, longer than the 50 us retry: the return polls again. */
    step_us=60;clock_us=1000;usb_return_wait(3000000);assert(waits==1);
    /* Within the bound but nearer than one retry: the wait ends at the bound. */
    step_us=0;clock_us=2999990;usb_return_wait(3000000);assert(waits==2&&clock_us==3000000);
    /* At the stop's bound the return fails. */
    step_us=0;clock_us=3000000;usb_return_wait(3000000);
    return 0;
}
'''


def return_wait(out):
    source = (ROOT / 'apps/os/client.c').read_text()
    body = function(source, 'static void usb_return_wait(')
    def run(name, text):
        folder = out / name
        folder.mkdir(parents=True, exist_ok=True)
        (folder / 'check.c').write_text(RETURN_WAIT_PRELUDE + text + RETURN_WAIT_CASES)
        subprocess.run(['clang-21', '-std=c11', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                        '-I'+str(ROOT / 'apps/os'), str(folder / 'check.c'), '-o', str(folder / 'check')], check=True, capture_output=True)
        return subprocess.run([str(folder / 'check')], capture_output=True, text=True).returncode
    # The return fails (exit 10 plus the waits taken) only in the last case, after both earlier cases waited.
    assert run('usb-return-wait', body) == 12
    # The return's failure without the Type-C stop request: exit 99.
    ask = '        if(a733_typec_native_stop_request(&board.typec,deadline?deadline:now+1)==1){'
    assert body.count(ask) == 1
    assert run('usb-return-wait-no-typec-stop', body.replace(ask, '        if(0){')) == 99
    # The form before: an over retry interval failed the return.
    old = '    if(sunstone_deadline_now_us()>=until||sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR){'
    new = '    if((deadline?now>=deadline:now>=until)||sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR){'
    assert body.count(new) == 1
    assert run('usb-return-wait-mutant', body.replace(new, old)) == 10
    print('PASS USB return wait: a retry interval over by preemption polls again; the stop bound fails it after asking '
          'the Type-C owners to stop')


def radio(out):
    subprocess.run([sys.executable, str(ROOT / 'checks/os-quiesce-radio.py'),
                    '--output', str(out / 'radio')], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    usb(args.output)
    return_wait(args.output)
    radio(args.output)


if __name__ == '__main__':
    main()
