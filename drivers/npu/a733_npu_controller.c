/****************************************************************************
*
*    The MIT License (MIT)
*
*    Copyright (c) 2017 - 2024 Vivante Corporation
*
*    Permission is hereby granted, free of charge, to any person obtaining a
*    copy of this software and associated documentation files (the "Software"),
*    to deal in the Software without restriction, including without limitation
*    the rights to use, copy, modify, merge, publish, distribute, sublicense,
*    and/or sell copies of the Software, and to permit persons to whom the
*    Software is furnished to do so, subject to the following conditions:
*
*    The above copyright notice and this permission notice shall be included in
*    all copies or substantial portions of the Software.
*
*    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
*    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
*    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
*    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
*    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
*    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
*    DEALINGS IN THE SOFTWARE.
*
*****************************************************************************/
/* Register sequences adapted from the pinned VIPLite 2 hardware/device code.
 * The native state machine owns bounded polling and retains resources on fault. */
#include "sunstone_accel_obs.h"
#include "a733_npu_controller.h"
#include "sunstone_stack_callbacks.h"
#ifdef SUNSTONE_NPU_ACTIVE_CANCEL
#include "sunstone_crumb.h"
static void diagnostic_timeout_note(struct a733_npu_controller *c,uint64_t elapsed,
    uint32_t site,const void *where)
{
    c->diagnostic_elapsed=elapsed;
    site|=SUNSTONE_CRUMB_NPU_CANCEL|(3u<<23)|((uint32_t)(c->diagnostic_ticket&127)<<16);
    uint32_t value=(uint32_t)elapsed;
    if(elapsed>UINT32_MAX){site|=SUNSTONE_CRUMB_NPU_CANCEL_HIGH_WORD;value=(uint32_t)(elapsed>>32);}
    sunstone_crumb_fail(site,value,where);
    (void)site;(void)where;
}
#define DIAGNOSTIC_TIMEOUT(c,value) diagnostic_timeout_note((c),(value),SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
#else
#define DIAGNOSTIC_TIMEOUT(c,value) ((void)0)
#endif

#define IDLE_ALL UINT32_C(0x7fffffff)
#define EVENT_DONE 1u
#define EVENT_MMU UINT32_C(0x40000000)
#define IRQ_ENABLE UINT32_C(0xc0000001)
#define SRAM_BASE UINT32_C(0x400000)

static int fail(struct a733_npu_controller *c, enum a733_npu_fault why)
{
    os_accel_event(OS_ACCEL_NPU, OS_ACCEL_FAULT, 0);
    c->state = A733_NPU_FAULT;
    c->fault = why;
    return 0;
}
static int read_reg(struct a733_npu_controller *c, unsigned at, uint32_t *value)
{
    if (c->state == A733_NPU_FAULT) return 0;
    return SS_STACK_CALL(npu_controller_ops.read, c->ops.read)(c->cookie, at, value) ? 1 : fail(c, A733_NPU_IO);
}
static int write_reg(struct a733_npu_controller *c, unsigned at, uint32_t value)
{
    if (c->state == A733_NPU_FAULT) return 0;
    return SS_STACK_CALL(npu_controller_ops.write, c->ops.write)(c->cookie, at, value) ? 1 : fail(c, A733_NPU_IO);
}
static int verify(struct a733_npu_controller *c, unsigned at, uint32_t expected, uint32_t mask)
{
    uint32_t value;
    if (!read_reg(c, at, &value)) return 0;
    return (value & mask) == expected ? 1 : fail(c, A733_NPU_REGISTER);
}
static int idle(struct a733_npu_controller *c)
{
    if (!read_reg(c, 4, &c->last_idle)) return 0;
    return (c->last_idle & IDLE_ALL) == IDLE_ALL ? 1 : fail(c, A733_NPU_NOT_IDLE);
}
static int duration(uint64_t timeout)
{
    return timeout && timeout <= INT64_MAX;
}
static int command_valid(const struct a733_npu_command *cmd)
{
    return cmd && cmd->token && cmd->device && !(cmd->device & 63u) &&
        cmd->readable_bytes >= A733_NPU_MIN_COMMAND_BYTES && !(cmd->readable_bytes & 7) &&
        cmd->readable_bytes <= (UINT64_C(1) << 32) - cmd->device &&
        ((uint64_t)cmd->device + cmd->readable_bytes <= SRAM_BASE || cmd->device >= SRAM_BASE + 0x80000u);
}
static int deadline(struct a733_npu_controller *c)
{
    return SS_STACK_CALL(npu_controller_ops.microseconds, c->ops.microseconds)(c->cookie) - c->start < c->timeout ?
           1 : fail(c, A733_NPU_TIMEOUT);
}
static int check_configuration(struct a733_npu_controller *c)
{
    /* The pinned page-directory setup writes exactly 0x21. Reject unsupported
     * extra control state; this readback does not prove engine confinement. */
    return verify(c, 0x3b4, c->mmu.pd_entry, UINT32_MAX) &&
           verify(c, 0x388, 0x21, UINT32_MAX) && verify(c, 0x14, IRQ_ENABLE, UINT32_MAX);
}
/* The vendor starts a job with the command address, a full barrier and the
 * fetch-size word, reading nothing (vip2/vip_drv_hardware.c:882-893). The
 * configuration, full idle and a clear event word are proved at open (before
 * the bootstrap) and at every completion, and the NPU is idle between a
 * completion and the next trigger. */
static int trigger(struct a733_npu_controller *c)
{
    if (!deadline(c) || !write_reg(c, 0x654, c->job.device)) return 0;
    SS_STACK_CALL(npu_controller_ops.barrier, c->ops.barrier)(c->cookie);
    if (!c->bootstrap) os_accel_event(OS_ACCEL_NPU, OS_ACCEL_SUBMIT, 0);
    return write_reg(c, 0x3a4, a733_npu_fetch_word(c->job.readable_bytes));
}
/* Before the bootstrap trigger only: the programmed configuration, full idle
 * and no pending event. */
static int ready_to_start(struct a733_npu_controller *c)
{
    uint32_t pending;
    if (!check_configuration(c) || !idle(c) || !read_reg(c, 0x10, &pending)) return 0;
    return pending ? fail(c, A733_NPU_IRQ) : 1;
}

static int reset(struct a733_npu_controller *c)
{
    /* The reference requires two successful reset passes. A failed pass ends
     * this attempt; there is no reset retry loop around an unresolved failure. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (!deadline(c) || !write_reg(c, 0x00, 0x70900) ||
            !write_reg(c, 0x104, 0) || !write_reg(c, 0x10c, 0x15a0881) ||
            !write_reg(c, 0x10c, 0x15a0880) || !write_reg(c, 0, 0x70b00)) return 0;
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, 5);
        if (!deadline(c) || !write_reg(c, 0, 0x70900)) return 0;
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, 20);
        if (!deadline(c) || !write_reg(c, 0, 0xf0900) || !write_reg(c, 0x3a8, 1)) return 0;
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, 20);
        if (!deadline(c) || !write_reg(c, 0x3a8, 0)) return 0;
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, 40);
        if (!deadline(c) || !write_reg(c, 0, 0xf0900) || !write_reg(c, 0, 0x70900)) return 0;
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, 50);
        if (!deadline(c) || !verify(c, 4, 1, 1) || !verify(c, 0, 0x30000, 0x30000) ||
            !verify(c, 0x388, 0, 1)) return 0;
    }
    uint32_t value;
    if (!write_reg(c, 0x55c, 0xffffff) || !read_reg(c, 0x90, &value) ||
        !write_reg(c, 0x90, value & ~64u)) return 0;
    return idle(c);
}

int a733_npu_open(struct a733_npu_controller *c, const struct a733_npu_ops *ops, void *cookie,
                  const struct a733_npu_mmu_image *mmu, const struct a733_npu_command *boot,
                  uint64_t timeout)
{
    if (!c || (c->state != A733_NPU_COLD && c->state != A733_NPU_CLOSED) || !ops ||
        !ops->read || !ops->write || !ops->microseconds || !ops->delay ||
        !ops->barrier || !ops->publish || !ops->finish || !mmu ||
        !command_valid(boot) || !duration(timeout) || mmu->physical >= (UINT64_C(1) << 40) ||
        (mmu->physical & 4095u) || mmu->bytes < 4096 || mmu->bytes > A733_NPU_MMU_MAX_BYTES ||
        (mmu->bytes & 63u) || (mmu->physical >> 32) != ((mmu->physical + mmu->bytes - 1) >> 32) ||
        mmu->pd_entry != ((uint32_t)((mmu->physical >> 12) << 4) | 1u)) return 0;
    c->ops = *ops; c->cookie = cookie; c->job = *boot; c->mmu = *mmu;
    c->state = A733_NPU_BOOTING; c->fault = A733_NPU_NO_FAULT; c->bootstrap = 1;
    c->irq_seen = 0; c->start = SS_STACK_CALL(npu_controller_ops.microseconds, ops->microseconds)(cookie); c->timeout = timeout;
    if (!write_reg(c, 0, 0x70900) || !read_reg(c, 0x20, &c->chip_model) ||
        !read_reg(c, 0x24, &c->chip_revision) || !read_reg(c, 0x30, &c->chip_product) ||
        !read_reg(c, 0x28, &c->chip_date)) return 0;
    if (c->chip_product != 0x1000003b || c->chip_revision != 0x9202)
        return fail(c, A733_NPU_IDENTITY);
    if (SS_STACK_CALL(npu_controller_ops.publish, c->ops.publish)(cookie, &c->mmu, &c->job, 1) != 1) return fail(c, A733_NPU_MEMORY);
    SS_STACK_CALL(npu_controller_ops.barrier, c->ops.barrier)(cookie);
    if (!reset(c)) return 0;
    uint32_t value;
    if (!write_reg(c, 0, 0x70900) || !write_reg(c, 0, 0x70100) ||
        !write_reg(c, 0x3a8, 2) || !write_reg(c, 0x3c, UINT32_MAX) ||
        !write_reg(c, 0x3c, 0) || !write_reg(c, 0x100, 0x140021) ||
        !write_reg(c, 0x3b4, c->mmu.pd_entry) || !write_reg(c, 0x388, 0x21) ||
        !write_reg(c, 0x104, 0) || !read_reg(c, 0x10c, &value) ||
        !write_reg(c, 0x10c, (value & ~0x10000u) | 0x20000u) ||
        !read_reg(c, 0x90, &value) || !write_reg(c, 0x90, value | 64u) ||
        !read_reg(c, 0x414, &value) || !write_reg(c, 0x414, value & ~1u) ||
        !write_reg(c, 0x14, IRQ_ENABLE) || !read_reg(c, 0x10, &value)) return 0;
    /* Drain reset-era status once; the start check requires a later clear read. */
    SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(cookie, 10);
    return ready_to_start(c) && trigger(c);
}

int a733_npu_submit_bounded(struct a733_npu_controller *c, const struct a733_npu_command *cmd,
                            uint64_t timeout, uint64_t sampled_us, uint64_t cutoff_us)
{
    if (!c || c->state != A733_NPU_READY || !command_valid(cmd) || !duration(timeout)) return 0;
    const uint64_t start = SS_STACK_CALL(npu_controller_ops.microseconds, c->ops.microseconds)(c->cookie);
    if (cutoff_us) {
        const uint64_t elapsed = start - sampled_us;
        if (elapsed >= cutoff_us) return -1;
        if (cutoff_us - elapsed < timeout) timeout = cutoff_us - elapsed;
    }
    c->job = *cmd; c->bootstrap = 0; c->irq_seen = 0;
    c->start = start; c->timeout = timeout;
    c->state = A733_NPU_RUNNING;
    int published = SS_STACK_CALL(npu_controller_ops.publish, c->ops.publish)(c->cookie, &c->mmu, &c->job, 0);
    if (published != 1) return fail(c, published < 0 ? A733_NPU_COUNTER : A733_NPU_MEMORY);
    SS_STACK_CALL(npu_controller_ops.barrier, c->ops.barrier)(c->cookie);
    return trigger(c);
}

int a733_npu_submit(struct a733_npu_controller *c, const struct a733_npu_command *cmd, uint64_t timeout)
{
    return a733_npu_submit_bounded(c, cmd, timeout, 0, 0);
}

int a733_npu_recover(struct a733_npu_controller *c, const struct a733_npu_command *boot, uint64_t timeout,
                     int *cancel_seen)
{
    if (cancel_seen) *cancel_seen = 0;
    if (!c || c->state != A733_NPU_FAULT || c->fault != A733_NPU_MMU || c->bootstrap || !boot) return 0;
    /* The vendor's first recovery step (vipdrv_hw_cancel, vip_drv_hardware.c:1119-1194): set +0x3a8 bit 3, wait
     * 100 us, clear it, and poll bit 4 in 100 us steps, at most 200 times. A cancel that does not complete is not
     * the end of the recovery here: the reset below follows either way, and the caller is told. */
    uint32_t value;
    /* The fault state refuses every register access; the recovery leaves it first. A failed access faults again. */
    c->job.token = 0; c->state = A733_NPU_CLOSED; c->fault = A733_NPU_NO_FAULT; c->mmu_stage = 0;
    if (!read_reg(c, 0x3a8, &value) || !write_reg(c, 0x3a8, value | 8u)) return 0;
    SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, A733_NPU_RECOVERY_CANCEL_INTERVAL_US);
    if (!read_reg(c, 0x3a8, &value) || !write_reg(c, 0x3a8, value & ~8u)) return 0;
    for (unsigned tries = 0; tries < A733_NPU_RECOVERY_CANCEL_POLLS; ++tries) {
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, A733_NPU_RECOVERY_CANCEL_INTERVAL_US);
        if (!read_reg(c, 0x3a8, &value)) return 0;
        if (value & 16u) { if (cancel_seen) *cancel_seen = 1; break; }
    }
    /* The vendor then re-initializes the core (its reset and initial command). The faulted job is abandoned: the
     * caller has taken its token, and no output of it is used. A fresh open resets the NPU twice, programs the MMU
     * again and runs the bootstrap command. */
    struct a733_npu_ops ops = c->ops;
    struct a733_npu_mmu_image mmu = c->mmu;
    void *cookie = c->cookie;
    return a733_npu_open(c, &ops, cookie, &mmu, boot, timeout);
}

int a733_npu_cancel(struct a733_npu_controller *c, uint64_t timeout)
{
    if (!c || (c->state != A733_NPU_RUNNING && c->state != A733_NPU_BOOTING) ||
        !duration(timeout) || timeout <= 100) return 0;
    c->cancel_start = SS_STACK_CALL(npu_controller_ops.microseconds, c->ops.microseconds)(c->cookie); c->cancel_timeout = timeout;
    c->state = A733_NPU_CANCEL_ASSERTED;
    uint32_t value;
    if (!read_reg(c, 0x3a8, &value) || !write_reg(c, 0x3a8, value | 8u)) return 0;
    /* The source holds cancel for 100 us after asserting it. Preserve the
     * original hard timeout while measuring that minimum after the write. */
    c->cancel_asserted_us=SS_STACK_CALL(npu_controller_ops.microseconds, c->ops.microseconds)(c->cookie);
    if(c->cancel_asserted_us-c->cancel_start>=c->cancel_timeout) {
        DIAGNOSTIC_TIMEOUT(c,c->cancel_asserted_us-c->cancel_start);
        return fail(c,A733_NPU_TIMEOUT);
    }
    return 1;
}

static int mmu_capture(struct a733_npu_controller *c)
{
    c->mmu_stage = 2;
    if (!read_reg(c, 0x384, &c->mmu_status)) return 0;
    c->mmu_stage = 4;
    if (!read_reg(c, 0x380, &c->mmu_address)) return 0;
    c->mmu_stage = 5;
    return 1;
}

enum a733_npu_state a733_npu_check_timeout(struct a733_npu_controller *c)
{
    if(!c)return A733_NPU_FAULT;
    int canceled=c->state==A733_NPU_CANCEL_ASSERTED || c->state==A733_NPU_CANCEL_WAIT;
    if(canceled || c->state==A733_NPU_BOOTING || c->state==A733_NPU_RUNNING) {
        uint64_t elapsed=SS_STACK_CALL(npu_controller_ops.microseconds, c->ops.microseconds)(c->cookie)-(canceled?c->cancel_start:c->start);
        if(elapsed >= (canceled?c->cancel_timeout:c->timeout)) {
            DIAGNOSTIC_TIMEOUT(c,elapsed);
#ifdef SUNSTONE_NPU_MMU_CAPTURE_ON_TIMEOUT
            /* Test images only: keep the MMU registers of a job that stalled, so that the record shows whether the
             * MMU had reported. The reads can stall too; mmu_stage then shows where. */
            (void)mmu_capture(c);
#endif
            fail(c,A733_NPU_TIMEOUT);
        }
    }
    return c->state;
}

enum a733_npu_state a733_npu_advance(struct a733_npu_controller *c, int sample_events)
{
    if (!c) return A733_NPU_FAULT;
    if (c->state != A733_NPU_BOOTING && c->state != A733_NPU_RUNNING &&
        c->state != A733_NPU_CANCEL_ASSERTED && c->state != A733_NPU_CANCEL_WAIT) {
        /* An unexpected event between jobs is never attributed to the next job. */
        if (sample_events && c->state != A733_NPU_FAULT && c->state != A733_NPU_CLOSED) {
            uint32_t pending;
            if (c->state == A733_NPU_COLD) fail(c, A733_NPU_IRQ);
            else if (read_reg(c, 0x10, &pending) && pending) fail(c, A733_NPU_IRQ);
        }
        return c->state;
    }
    int canceled = c->state == A733_NPU_CANCEL_ASSERTED || c->state == A733_NPU_CANCEL_WAIT;
    uint64_t sampled = SS_STACK_CALL(npu_controller_ops.microseconds, c->ops.microseconds)(c->cookie);
    uint64_t elapsed = sampled - (canceled ? c->cancel_start : c->start);
    if (elapsed >= (canceled ? c->cancel_timeout : c->timeout)) {
        DIAGNOSTIC_TIMEOUT(c,elapsed);
        fail(c, A733_NPU_TIMEOUT); return c->state;
    }
    /* The configuration is checked at open and at close
     * (a733_npu_close), not on every poll or completion. */
    uint32_t value;
    if (sample_events) {
        if (!read_reg(c, 0x10, &value)) return c->state;
        c->irq_seen |= value;
    }
    if (c->irq_seen & EVENT_MMU) {
        /* The vendor driver checks +0x388 on this event (vip_drv_task_common.c:621) and reads the status and address
         * registers in its dump (vip_drv_debug.c:355, :406). Record them before the fault. A failed read leaves the
         * fault an I/O one; a read that never returns is visible in mmu_stage. */
        c->mmu_stage = 1;
        if (mmu_capture(c)) fail(c, A733_NPU_MMU);
        return c->state;
    }
    if (c->irq_seen & ~EVENT_DONE) { fail(c, A733_NPU_IRQ); return c->state; }
    if (c->state == A733_NPU_CANCEL_ASSERTED) {
        /* A rounded timestamp needs one extra us to guarantee the pulse. */
        if (sampled-c->cancel_asserted_us <= 100) return c->state;
        if (!read_reg(c, 0x3a8, &value) || !write_reg(c, 0x3a8, value & ~8u)) return c->state;
        c->state = A733_NPU_CANCEL_WAIT;
        return c->state;
    }
    if (canceled) {
        if (!read_reg(c, 0x3a8, &value) || !(value & 16u)) return c->state;
    } else if (!(c->irq_seen & EVENT_DONE)) return c->state;
    /* One event read per completion, as the vendor's handler reads +0x010
     * once (vip_drv_device_driver.c:382), then full idle before the caches
     * are invalidated. A later event stays pending in +0x010: the interrupt
     * profile samples it between jobs, the next completion's read attributes
     * it, and close refuses it. */
    if (!read_reg(c, 4, &c->last_idle) || (c->last_idle & IDLE_ALL) != IDLE_ALL) return c->state;
    /* A job may have raised its completion while the interrupt was masked
     * for cancellation. Once idle, drain that event before releasing it. */
    if (canceled) {
        if (!read_reg(c, 0x10, &value)) return c->state;
        if (value & EVENT_MMU) {
            c->mmu_stage = 1;
            if (mmu_capture(c)) fail(c, A733_NPU_MMU);
            return c->state;
        }
        if (value & ~EVENT_DONE) { fail(c, A733_NPU_IRQ); return c->state; }
    }
    if (!c->bootstrap) os_accel_event(OS_ACCEL_NPU, OS_ACCEL_SIGNAL, 0);
    SS_STACK_CALL(npu_controller_ops.barrier, c->ops.barrier)(c->cookie);
    int finished = SS_STACK_CALL(npu_controller_ops.finish, c->ops.finish)(c->cookie, &c->job, canceled);
    if (finished != 1) {
        fail(c, finished < 0 ? A733_NPU_COUNTER : A733_NPU_MEMORY); return c->state;
    }
    if (canceled) {
        os_accel_event(OS_ACCEL_NPU, OS_ACCEL_CANCEL, 0);
        c->state = A733_NPU_CANCELED;
    }
    else if (c->bootstrap) {
        /* Preserve VIPLite's 10 us post-initialization settling delay
         * before publishing READY (vip_drv_hardware.c:848-850). */
        SS_STACK_CALL(npu_controller_ops.delay, c->ops.delay)(c->cookie, 10);
        if (!deadline(c)) return c->state;
        c->job.token = 0; c->state = A733_NPU_READY;
    }
    else {
        os_accel_event(OS_ACCEL_NPU, OS_ACCEL_COMPLETE, 0);
        c->state = A733_NPU_DONE;
    }
    return c->state;
}

enum a733_npu_state a733_npu_poll(struct a733_npu_controller *c)
{
    if(!c)return A733_NPU_FAULT;
    if(c->state!=A733_NPU_BOOTING && c->state!=A733_NPU_RUNNING &&
       c->state!=A733_NPU_CANCEL_ASSERTED && c->state!=A733_NPU_CANCEL_WAIT)return c->state;
    return a733_npu_advance(c,1);
}

int a733_npu_reap(struct a733_npu_controller *c, void **token, int *canceled)
{
    if (!c || !token || !canceled || (c->state != A733_NPU_DONE && c->state != A733_NPU_CANCELED)) return 0;
    *token = c->job.token; *canceled = c->state == A733_NPU_CANCELED;
    c->job.token = 0; c->state = *canceled ? A733_NPU_DRAINED : A733_NPU_READY;
    return 1;
}

int a733_npu_close(struct a733_npu_controller *c)
{
    if (!c || (c->state != A733_NPU_READY && c->state != A733_NPU_DRAINED)) return 0;
    uint32_t pending;
    if (!check_configuration(c) || !idle(c) || !read_reg(c, 0x10, &pending)) return 0;
    if (pending) return fail(c, A733_NPU_IRQ);
    if (!write_reg(c, 0x14, 0) ||
        !verify(c, 0x14, 0, UINT32_MAX) || !write_reg(c, 0x388, 0) ||
        !verify(c, 0x388, 0, 1)) return 0;
    SS_STACK_CALL(npu_controller_ops.barrier, c->ops.barrier)(c->cookie);
    if (!idle(c)) return 0;
    c->state = A733_NPU_CLOSED;
    return 1;
}

int a733_npu_bootstrap(void *memory, size_t capacity)
{
    if (!memory || ((uintptr_t)memory & 63u) || capacity < A733_NPU_BOOTSTRAP_BYTES ||
        A733_NPU_BOOTSTRAP_BYTES - 1 > UINTPTR_MAX - (uintptr_t)memory) return 0;
    const uint32_t words[] = {
        0x08010061, 0xffffff7f, 0x08010e02, 0x30000701, 0x48000000, 0x30000701,
        0x0801028a, 0x11, 0x08010e13, 2, 0x08010e12, 0x18010000,
        0x08010e55, 0x03010000, 0x08010e55, 0x03010001,
        0x08010e55, 0x03010002, 0x08010e55, 0x03010003,
        0x08010e55, 0x03010004, 0x08010e55, 0x03010005,
        0x08010e55, 0x03010006, 0x08010e55, 0x03010007,
        0x08010e21, 0x20000, 0x08010e02, 0x701, 0x48000000, 0x701,
        0x0801022c, 0x1f, 0x08010e4e, SRAM_BASE,
        0x08010e4f, 0, 0x08010e50, 0, /* AXI SRAM base/end stay zero. */
        0x08010e02, 0x30000701, 0x48000000, 0x30000701,
        0x08010e01, 0x40, 0x10000000, 0,
        0x10000000, 0 /* Prefetch padding after END repeats END. */
    };
    _Static_assert(sizeof(words) == A733_NPU_BOOTSTRAP_BYTES, "bootstrap size");
    uint8_t *out = memory;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        out[4*i] = (uint8_t)words[i]; out[4*i+1] = (uint8_t)(words[i] >> 8);
        out[4*i+2] = (uint8_t)(words[i] >> 16); out[4*i+3] = (uint8_t)(words[i] >> 24);
    }
    return 1;
}
