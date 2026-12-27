/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Internal I2S3 configuration adapted from snd_sunxi_i2s.c, Linux
 * 2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f.
 * Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (c) 2021, Dby <dby@allwinnertech.com>
 * GNU GPL version 2 or (at your option) any later version. */
/* I2S0 capture and I2S0/I2S3 output service (apps/os/audio-stream.h, apps/os/capture.h):
 * straight-line device owner sharing the core-0 DMA0 owner task (apps/os/dma.c,
 * apps/os/dma-internal.h) on DMA0 channel 0 (INTID 143, DRQ 3 or 6).
 *
 * The owner starts the selected audio PLL on demand. Changing clock family
 * drains I2S0 before switching its mux. Each capture run leases
 * the local clock and PB5/PB6/PB8 pins (function 3)
 * and transfers periods on channel 0 with one copy per period into the client buffer
 * (both finite and cyclic modes; no staging buffer and no cross-task IPC).
 * Header output uses PB7 in place of PB8. HDMI uses the internal I2S3 hub.
 *
 * An I2S0, pin or audio PLL fault stays with audio: channel 0 and I2S0 stop, clocks
 * and pins release, capture waiters wake, OS_SERVICE_AUDIO becomes unavailable, and
 * DMA0 channel 1 (RAM copy) and the board continue running. */
#include "os.h"
#include "../i2s-loopback/loopback.h"
#ifndef SUNSTONE_I2S_LOOPBACK
#define SUNSTONE_I2S_LOOPBACK 0
#endif
#include "dma-internal.h"
#include "display-audio-if.h"
#include "application.h"
#include "board.h"
#include "a733_board.h"
#include "a733_dma.h"
#include "a733_dma_regs.h"
#include "a733_i2s.h"
#include "a733_mapping_check.h"
#include "a733_pins.h"
#include "dma_address_width.h"
#include "owner-memory.h"
#include "capture.h"
#include "umem.h"
#include "sunstone_cache_line.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include <string.h>

struct umem *os_large_umem(void);

#define AUDIO_CCU   UINT32_C(0x02002000)
#define AUDIO_XO    UINT32_C(0x07090160)
#define AUDIO_PLL0  (AUDIO_CCU + 0x260u)
#define AUDIO_PLL1  (AUDIO_CCU + 0x280u)
#define AUDIO_GATE  (AUDIO_CCU + 0x191cu)
#define AUDIO_GSTAT (AUDIO_CCU + 0x199cu)
#define I2S0_CLK    (AUDIO_CCU + 0x1200u)
#define I2S0_BGR    (AUDIO_CCU + 0x120cu)
#define I2S3_CLK    (AUDIO_CCU + 0x1230u)
#define I2S3_BGR    (AUDIO_CCU + 0x123cu)
#define BIT(n)      (UINT32_C(1) << (n))

#define PLL_CONTROLS      (BIT(31) | BIT(30) | BIT(29) | BIT(27))
#define SDM_ENABLE (BIT(31) | BIT(27))
#define I2S_MODULE_MASK   (BIT(31) | UINT32_C(0x07000000) | UINT32_C(31))
#define I2S_BUS_MASK      (BIT(16) | BIT(0))

/* I2S private register offsets (A733 Manual / sun60iw2). */
enum {
    I2S_CTL = 0x00, I2S_FMT0 = 0x04, I2S_FMT1 = 0x08, I2S_ISTA = 0x0c,
    I2S_FCTL = 0x14, I2S_FSTA = 0x18, I2S_ICTL = 0x1c, I2S_CLK = 0x24,
    I2S_TXCNT = 0x28, I2S_RXCNT = 0x2c, I2S_CHCFG = 0x30,
    I2S_TXSEL = 0x34, I2S_TXMAP0 = 0x44, I2S_TXMAP1 = 0x48,
    I2S_RXSEL = 0x64, I2S_RXMAP0 = 0x68, I2S_RXMAP1 = 0x6c, I2S_RXMAP2 = 0x70, I2S_RXMAP3 = 0x74,
};

/* A free slot is 0 or 1. The producer and owner compete to fill or close
 * that slot at queue end, so a late write cannot resurrect a stopped run. */
enum { TX_FULL = 2, TX_STARVED };
enum { TX_FIFO_WORDS = 128u, TX_BURST_WORDS = 8u };
enum { PERIODS = 4u, SLOT_BITS = 32u, OPERATION_US = 10000u };

enum audio_fault_step {
    AUD_F_NONE, AUD_F_MAP, AUD_F_DMA, AUD_F_ALLOC, AUD_F_PARENT_CLK, AUD_F_PARENT_HW,
    AUD_F_PARENT_LOCK, AUD_F_PARENT_GATE, AUD_F_LOCAL_CLK, AUD_F_PINS, AUD_F_LOCAL_HW,
    AUD_F_I2S_CFG, AUD_F_FIFO, AUD_F_DMA_CH, AUD_F_TIMEOUT, AUD_F_CYCLIC, AUD_F_CLOSE,
    AUD_F_TX_QUEUE_COUNT, AUD_F_TX_DRAIN_COUNT,
};

/* A733 manual §§4.1.6.46–49 and ccu-sun60iw2.c pll_audio0_4x_sdm_table.
 * N, output divisor and module divisor are encoded minus one. AUDIO0
 * needs the modulation pattern to produce 90.3168 MHz from REF24. */
struct audio_parent {
    uintptr_t pll;
    uint32_t gate, mask, factors, module;
};
static const struct audio_parent audio48 = { AUDIO_PLL1, 6, 0x7ff02, (127u<<8)|(4u<<16), (2u<<24)|24u };
static const struct audio_parent audio44 = { AUDIO_PLL0, 1, 0x7fff02, (74u<<8)|(19u<<16), 3u };

/* State allocated from the unified ledger on os_audio_stream_open; static BSS holds only the pointer. */
static struct os_audio_state {
    struct os_audio_stream_config client;
    struct a733_i2s_plan plan;
    unsigned period_frames;
    uint64_t period_budget_us;

    /* Clocks, pins and DMA0 channel 0 backing. */
    struct a733_clock_token audio_token, local_token;
    const struct audio_parent *clock;
    uint32_t saved_pat0, saved_pat1;
    struct a733_pin_lease_banked pins;
    struct a733_dma_descriptor *descs;
    uint8_t *period_bufs;
    size_t period_stride;
    uint64_t descs_pa, bufs_pa;
    uint32_t saved_pll[2], initial_module, saved_desc;
    a733_clock_mask_t outputs;
    unsigned parent_published, ch_claimed, running;
    enum { LOCAL_OFF, LOCAL_MODULE, LOCAL_BUS, LOCAL_READY } local;
    unsigned contained, stop_done;
    unsigned hdmi_requested, hdmi_held, mapped;

    /* Active run tracking (owner task only). */
    unsigned run, slot;
    enum { TX_MORE, TX_LAST, TX_DRAIN } tx_phase;
    uint64_t frames, period_deadline_us;
    uint32_t pkg_last;
    uint64_t packages, raw_next, cyclic_since_us, cyclic_obs_us, cyclic_window_us;

    /* Client stream handshakes. */
    atomic_uint requested, halted, stopped, failed;
    _Atomic uint64_t written, released;
    uint64_t read, next_frame;
    struct os_audio_period *ring;
    _Atomic(TaskHandle_t) waiter;
    uint32_t tx_bytes, tx_period_bytes, tx_last_bytes;
    atomic_uint tx_free;
    /* Only the submitting task touches this loan. The DMA owner sees
     * a slot only when commit publishes the run or TX_FULL. */
    uint32_t loan_bytes, loan_transfer, loan_slot;
    enum ss_i2s_part loan_part;

    /* Scalar ss_capture_open / ss_capture state. */
    struct {
        atomic_uint opened, request, done;
        uint32_t min_frames, max_frames;
        unsigned active, sequence;
    } capture;
} *audio;

/* The diagnostic image wires DOUT0 to DIN0 inside I2S0 (manual §17.1.8.1).
 * Channel 2 receives into the unused second half of the four-period buffer.
 * The first half holds a TX clip or two streaming slots. */
enum { LOOP_RX = 2 };
static struct {
    uint32_t saved;
    unsigned claimed, complete;
} loop_rx;

static enum os_quiesce_result audio_quiesce_step(struct os_quiesce *q);
static struct os_quiesce audio_quiesce = {
    .owner = OS_QUIESCE_AUDIO,
    .order = OS_QUIESCE_DEVICES,
    .step = audio_quiesce_step,
    .device = OS_QUIESCE_DEVICE(OS_SERVICE_AUDIO),
};

static enum os_quiesce_result audio_quiesce_step(struct os_quiesce *q)
{
    if (os_quiesce_result(q) == OS_QUIESCE_DONE) return OS_QUIESCE_DONE;
    /* A failed deadline registration suspends the owner before its first
     * dispatch, even if a caller already requested the audio service. */
    if (!audio || ((!os_service_started(OS_SERVICE_AUDIO) ||
                    atomic_load_explicit(&os_dma_owner.unserved, memory_order_acquire)) &&
                   !audio->outputs && !audio->local && !atomic_load_explicit(&audio->failed, memory_order_acquire))) {
        os_quiesce_complete(q);
        return OS_QUIESCE_DONE;
    }
    if (os_quiesce_result(q) == OS_QUIESCE_PENDING) os_dma0_notify();
    return os_quiesce_result(q);
}

int os_audio_quiesce_requested(void)
{
    return audio && os_quiesce_requested(&audio_quiesce);
}

int os_audio_failed(void)
{
    return audio && atomic_load_explicit(&audio->failed, memory_order_acquire);
}

static void audio_wake(void)
{
    if (!audio) return;
    TaskHandle_t w = atomic_load_explicit(&audio->waiter, memory_order_acquire);
    if (w) os_application_wake_task(w);
}

/* --- private I2S MMIO helpers (owner task only, no global lock) ---------------------------------------------------- */
static uintptr_t i2s_base(void) { return audio->hdmi_held ? A733_I2S3_BASE : A733_I2S0_BASE; }
static uint32_t i2s_rd(unsigned off) { return os_owner_rd(i2s_base() + off); }

static int i2s_wr(unsigned off, uint32_t val)
{
    os_owner_wr(i2s_base() + off, val);
    if (off == I2S_ISTA) return 1;
    const uint32_t ignore = off == I2S_FCTL ? (3u << 24) : 0u;
    return (os_owner_rd(i2s_base() + off) & ~ignore) == (val & ~ignore);
}

static int i2s_drq(unsigned enabled)
{
    const uint32_t v = i2s_rd(I2S_ICTL);
    const uint32_t mask = audio->client.playback ? BIT(7) : BIT(3);
    return i2s_wr(I2S_ICTL, (v & ~mask) | (enabled ? mask : 0u));
}

/* bits: bit 0 GEN, bit 1 RXEN, bit 2 TXEN; bit 3 preserves current GEN. */
static int i2s_ctl(unsigned bits)
{
    const uint32_t v = i2s_rd(I2S_CTL);
    const unsigned gen = (bits & 8u) ? (v & 1u) : (bits & 1u);
    return i2s_wr(I2S_CTL, (v & ~UINT32_C(7)) | (bits & 6u) | gen);
}

/* --- Audio parent and local I2S0 bring-up / teardown ----------------------------------------------------------- */
static int audio_consumers_closed(void)
{
    static const unsigned offsets[] = {0x1200, 0x1210, 0x1220, 0x1224, 0x1230, 0x1240, 0x1280, 0x12c0};
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i)
        if (os_owner_rd(AUDIO_CCU + offsets[i]) & BIT(31)) return 0;
    return 1;
}

static int gate_status_ready(void *unused)
{
    (void)unused;
    const uint32_t mask = audio->clock->gate << 16;
    return (os_owner_rd(AUDIO_GSTAT) & mask) == mask;
}

static int flush_cleared(void *unused)
{
    (void)unused;
    return (i2s_rd(I2S_FCTL) & (3u << 24)) == 0;
}

/* FSTA counts free words. Wait for a full burst before enabling the serializer. */
static int tx_primed(void *unused)
{
    (void)unused;
    return ((i2s_rd(I2S_FSTA) >> 16) & 255u) <= TX_FIFO_WORDS - TX_BURST_WORDS;
}

static int publish_or_reclaim(int publish)
{
    const uint64_t limit = os_owner_now_us() + OS_OWNER_LEASE_US;
    for (;;) {
        struct a733_clock_token next = {0};
        const enum a733_clock_result r = publish ?
            a733_clock_publish_audio(&providers.shared.clocks, &audio->audio_token,
                                     audio->outputs, limit, &next) :
            a733_clock_reclaim_audio(&providers.shared.clocks, &audio->audio_token, limit, &next);
        if (r == A733_CLOCK_OK) {
            audio->audio_token = next;
            audio->parent_published = (unsigned)(publish != 0);
            return 1;
        }
        if (r != A733_CLOCK_BUSY || os_owner_now_us() >= limit) return 0;
        os_owner_sleep_us(50);
    }
}

static int local_close(void)
{
    int ok = 1;
    const uintptr_t clk = audio->hdmi_held ? I2S3_CLK : I2S0_CLK;
    const uintptr_t bus = audio->hdmi_held ? I2S3_BGR : I2S0_BGR;
    if (audio->local == LOCAL_READY) {
        if (!i2s_drq(0)) ok = 0;
        if (audio->running) {
            if (!i2s_ctl(8u)) ok = 0;
            if (!os_dma0_ch_stop(DMA0_CH_AUDIO, audio->saved_desc)) ok = 0;
            audio->running = 0;
        }
        if (SUNSTONE_I2S_LOOPBACK && loop_rx.claimed) {
            if (!i2s_wr(I2S_ICTL, 0)) ok = 0;
            if (!os_dma0_ch_stop(LOOP_RX, loop_rx.saved) ||
                !os_dma0_ch_release(LOOP_RX, loop_rx.saved)) ok = 0;
            loop_rx.claimed = 0;
        }
        if (!i2s_ctl(0)) ok = 0;
        if (audio->ch_claimed) {
            if (ok && !os_dma0_ch_release(DMA0_CH_AUDIO, audio->saved_desc)) ok = 0;
            audio->ch_claimed = 0;
        }
    }
    /* Readback can fail after a CCU write but before I2S registers are accessible.
     * Admission requires both bus bits clear. Restore the divider only after gating. */
    if (audio->local >= LOCAL_BUS &&
        (!os_owner_update(clk, BIT(31), 0) ||
         !os_owner_update(bus, BIT(16), 0) ||
         !os_owner_update(bus, BIT(0), 0)))
        ok = 0;
    else if (audio->local >= LOCAL_MODULE && !os_owner_update(clk, I2S_MODULE_MASK, audio->initial_module))
        ok = 0;
    audio->local = LOCAL_OFF;
    if (ok && audio->pins.id && !os_owner_pins_release(&audio->pins)) ok = 0;
    if (ok && audio->hdmi_held) {
        ok = os_display_audio_stop() == 1;
        if (ok) audio->hdmi_held = 0;
    }
    /* A failed drain leaves both leases live. No other task may retune
     * the parent or reset I2S while the DMA state is uncertain. */
    return ok && os_owner_clock_release(&audio->local_token);
}

static int modulation_idle(void *unused)
{
    (void)unused;
    return !(os_owner_rd(AUDIO_PLL0 + 12) & BIT(26));
}

static int restore_pll(const struct audio_parent *clock)
{
    const uintptr_t pll = clock->pll;
    const uint32_t saved = audio->saved_pll[pll == AUDIO_PLL1];
    if (!os_owner_update(pll, BIT(27), 0)) return 0;
    /* Manual §4.1.4: stop the pattern and wait for SDM_BUSY before
     * touching static parameters. The inherited pattern was disabled. */
    if (pll == AUDIO_PLL0 &&
        (!os_owner_update(pll + 8, BIT(31), 0) ||
         !os_owner_settle(modulation_idle, NULL, os_owner_now_us() + 50000u, 50) ||
         !os_owner_update(pll + 12, SDM_ENABLE, audio->saved_pat1) ||
         !os_owner_update(pll + 8, UINT32_MAX, audio->saved_pat0))) return 0;
    return os_owner_update(pll, BIT(29), 0) &&
           os_owner_update(pll, BIT(31), 0) &&
           os_owner_update(pll, clock->mask, saved) &&
           os_owner_update(pll, BIT(30), saved);
}

static int parent_down(void)
{
    if (audio->outputs) {
        if ((audio->parent_published && !publish_or_reclaim(0)) || !audio_consumers_closed()) return 0;
        if ((audio->outputs & A733_CLOCK_AUDIO0) && !restore_pll(&audio44)) return 0;
        if ((audio->outputs & A733_CLOCK_AUDIO5) && !restore_pll(&audio48)) return 0;
        audio->outputs = 0;
    }
    return os_owner_clock_release(&audio->audio_token);
}

static int audio_fault(unsigned step, uint32_t detail)
{
    if (!audio) return 0;
    if (!atomic_exchange_explicit(&audio->failed, 1, memory_order_acq_rel)) {
        /* A failed finish_run has already attempted local teardown. */
        const int loc_ok = step != AUD_F_CLOSE && local_close();
        audio->contained = loc_ok && parent_down();
        if (audio->contained) os_quiesce_contained(&audio_quiesce);
        if (!os_quiesce_stopping(&audio_quiesce) && !os_quiesce_recorded(&audio_quiesce))
            (void)os_quiesce_fault(&audio_quiesce,
                SUNSTONE_CRUMB_FAIL_RETURN | (SUNSTONE_CRUMB_FAIL_BOARD << 12) | 0x907u,
                (step << 24) | (detail & 0xffffffu), SUNSTONE_CRUMB_HERE());
        audio_wake();
    }
    return 0;
}

void os_audio_on_dma_fault(void)
{
    if (!audio) return;
    if (audio->local || audio->outputs ||
        atomic_load_explicit(&audio->capture.opened, memory_order_acquire) ||
        os_service_started(OS_SERVICE_AUDIO))
        (void)audio_fault(AUD_F_DMA, 0xffu);
}

/* Playback stages the first request before waking this owner. Capture
 * takes the same backing on the owner task. The modes are exclusive. */
static uint8_t *period_buffers(void)
{
    if (!audio->period_bufs) {
        audio->period_bufs = os_owner_memory_below(PERIODS * audio->period_stride, 4096u,
                                                  OS_MEMORY_CACHED, A733_DMA0_DATA_LIMIT);
    }
    return audio->period_bufs;
}

static int ensure_dma_buffers(void)
{
    if (audio->descs) return 1;
    uint8_t *bufs = period_buffers();
    const size_t stride = audio->period_stride;
    struct a733_dma_descriptor *descs = os_owner_memory_below(4096u, 4096u, OS_MEMORY_CACHED, A733_DMA0_DESCRIPTOR_LIMIT);
    if (!descs || !bufs) return audio_fault(AUD_F_ALLOC, 1);

    const uint64_t descs_pa = os_dma0_pa(descs), bufs_pa = os_dma0_pa(bufs);
    static const struct a733_mapping_rule wb = {A733_MAPPING_WRITE, 1, {{A733_MAIR_NORMAL_WB, A733_SH_INNER}}, 0, 1};
    if (!descs_pa || !bufs_pa || ((descs_pa | bufs_pa) & 63u) ||
        descs_pa >= A733_DMA0_DESCRIPTOR_LIMIT - PERIODS * A733_DMA_DESCRIPTOR_BYTES ||
        bufs_pa >= A733_DMA0_DATA_LIMIT - PERIODS * stride ||
        (audio->client.cyclic && bufs_pa > UINT32_MAX - PERIODS * stride) ||
        !a733_mapping_check_stride(aarch64_device_translate, (uintptr_t)descs, descs_pa, 4096u, 4096u, &wb) ||
        !a733_mapping_check_stride(aarch64_device_translate, (uintptr_t)bufs, bufs_pa, PERIODS * stride, 4096u, &wb))
        return audio_fault(AUD_F_MAP, 2);

    audio->descs = descs;
    audio->descs_pa = descs_pa;
    audio->bufs_pa = bufs_pa;
    return 1;
}

static int pll_locked(uintptr_t pll)
{
    /* Three consecutive LOCK (bit 28) samples spaced >3 us apart, then >20 us settle. */
    const uint64_t lock_limit = os_owner_now_us() + 50000u;
    unsigned locked = 0;
    while (locked < 3u) {
        os_owner_sleep_us(4);
        if (os_owner_rd(pll) & BIT(28)) ++locked;
        else locked = 0;
        if (locked < 3u && os_owner_now_us() >= lock_limit)
            return 0;
    }
    os_owner_sleep_us(21);
    return (os_owner_rd(pll) & BIT(28)) != 0;
}

static int parent_up(uint32_t module_hz)
{
    if (os_audio_failed()) return 0;
    const struct audio_parent *clock = module_hz == 22579200u ? &audio44 : &audio48;
    const a733_clock_mask_t output = clock == &audio44 ? A733_CLOCK_AUDIO0 : A733_CLOCK_AUDIO5;
    /* Start each family only on demand. Repeated PLL cycling disturbs
     * the other PLLs (manual §4.1.4), so later opens change only the mux. */
    if (audio->local) return audio_fault(AUD_F_PARENT_CLK, 3);
    audio->clock = clock;
    const uintptr_t pll = clock->pll;

    static const struct a733_mapping_rule dev = {A733_MAPPING_WRITE, 1, {{A733_MAIR_DEVICE_NGNRNE, A733_SH_OUTER}}, 0, 1};
    if (!(audio->mapped & BIT(audio->hdmi_held))) {
        if (!a733_mapping_check(aarch64_device_translate, i2s_base(), i2s_base(), &dev))
            return audio_fault(AUD_F_MAP, 1);
        audio->mapped |= BIT(audio->hdmi_held);
    }

    if (audio->outputs & output) return 1;
    if (!os_dma0_ensure()) return audio_fault(AUD_F_DMA, 1);
    if (!ensure_dma_buffers()) return 0;

    /* AUDIO_CHANGE includes both PLLs and every local consumer. Its
     * ancestry holds REF and OSC through publication and retirement. */
    if (audio->parent_published ? !publish_or_reclaim(0) :
        !os_owner_clock(A733_BOARD_AUDIO_OWNER, 0, A733_CLOCK_AUDIO_CHANGE, &audio->audio_token))
        return audio_fault(AUD_F_PARENT_CLK, 1);

    const uint32_t gates = clock->gate | (clock->gate << 16);
    const uint32_t pat0 = os_owner_rd(pll + 8), pat1 = os_owner_rd(pll + 12);
    if (!a733_i2s_ref_valid(os_owner_rd(AUDIO_XO), os_owner_rd(AUDIO_CCU)) ||
        (os_owner_rd(AUDIO_GATE) & gates) != gates || (pat0 & BIT(31)) ||
        (pat1 & (BIT(26) | BIT(25) | BIT(24) | BIT(20))) ||
        (pll == AUDIO_PLL1 && (pat1 & BIT(27))))
        return audio_fault(AUD_F_PARENT_HW, 1);

    const uint32_t saved = os_owner_rd(pll);
    if ((saved & (PLL_CONTROLS & ~BIT(30))) || !audio_consumers_closed())
        return audio_fault(AUD_F_PARENT_HW, 2);
    if (pll == AUDIO_PLL0) {
        audio->saved_pat0 = pat0;
        audio->saved_pat1 = pat1;
    }
    audio->saved_pll[pll == AUDIO_PLL1] = saved;
    audio->outputs |= output;
    if (!os_owner_update(pll, BIT(30), BIT(30)) ||
        !os_owner_update(pll, clock->mask, clock->factors) ||
        !os_owner_update(pll, BIT(31), BIT(31)) ||
        !os_owner_update(pll, BIT(29), BIT(29)) || !pll_locked(pll))
        return audio_fault(AUD_F_PARENT_LOCK, 1);

    if (pll == AUDIO_PLL0) {
        /* Keep the output gated until the modulated clock locks. */
        if (!os_owner_update(pll + 12, SDM_ENABLE, SDM_ENABLE) ||
            !os_owner_update(pll + 8, UINT32_MAX, UINT32_C(0x2002872b)) ||
            !os_owner_update(pll + 8, BIT(31), BIT(31)) ||
            !os_owner_update(pll, BIT(29), 0) || !os_owner_update(pll, BIT(29), BIT(29)) ||
            !pll_locked(pll)) return audio_fault(AUD_F_PARENT_LOCK, 2);
    }
    if (!os_owner_update(pll, BIT(27), BIT(27))) return audio_fault(AUD_F_PARENT_GATE, 1);

    if (!os_owner_settle(gate_status_ready, NULL, os_owner_now_us() + 50000u, 50))
        return audio_fault(AUD_F_PARENT_GATE, os_owner_rd(AUDIO_GSTAT));

    if (!publish_or_reclaim(1))
        return audio_fault(AUD_F_PARENT_CLK, 2);

    if (!os_service_running(OS_SERVICE_AUDIO)) os_service_ready(OS_SERVICE_AUDIO);
    return 1;
}

static size_t cache_span(size_t bytes)
{
    return (bytes + SS_CACHE_LINE - 1u) & ~(size_t)(SS_CACHE_LINE - 1u);
}

static uint32_t loop_bytes(void)
{
    return audio->tx_period_bytes ? sizeof(i2s_received) : audio->tx_bytes;
}

static int prepare_finite_slot(unsigned slot)
{
    const unsigned tx = audio->client.playback;
    const unsigned width = audio->plan.dma_width;
    const size_t offset = slot * audio->period_stride;
    const struct a733_dma_endpoint ram = {audio->bufs_pa + offset, 0, width, 8};
    const struct a733_dma_endpoint fifo = {
        audio->hdmi_held ? A733_I2S3_TXFIFO : tx ? A733_I2S0_TXFIFO : A733_I2S0_RXFIFO,
        audio->hdmi_held ? A733_I2S3_DMA_REQUEST : A733_I2S0_DMA_REQUEST, width, 8};
    const struct a733_dma_segment seg = {tx ? ram : fifo, tx ? fifo : ram,
                                         tx ? audio->tx_bytes : audio->client.period_bytes};
    /* Every finite transfer retires before reuse. Descriptor 1 stays
     * available for loopback RX across every TX boundary. */
    return a733_dma_build(audio->descs, 1, audio->descs_pa, &seg, 1) == A733_DMA_OK &&
           os_dma0_cache(tx ? AARCH64_CACHE_CLEAN : AARCH64_CACHE_CLEAN_INVALIDATE,
                         audio->period_bufs + offset, cache_span(seg.bytes)) &&
           os_dma0_cache(AARCH64_CACHE_CLEAN, audio->descs, A733_DMA_DESCRIPTOR_BYTES);
}

static void finish_run(void);

/* A refused or lost sink invalidates this run, including any outstanding
 * refill. The caller can stop and reuse the service for another output. */
static int abort_hdmi_run(void)
{
    atomic_store_explicit(&audio->tx_free, TX_STARVED, memory_order_release);
    finish_run();
    return 0;
}

static int local_open_and_start(void)
{
    if (audio->hdmi_requested) {
        if (os_display_audio_start() != 1) return abort_hdmi_run();
        audio->hdmi_held = 1;
    }
    if (!parent_up(audio->plan.format.module_hz)) return 0;

    const unsigned hdmi = audio->hdmi_held;
    const uintptr_t clk = hdmi ? I2S3_CLK : I2S0_CLK;
    const uintptr_t bus = hdmi ? I2S3_BGR : I2S0_BGR;
    if (!os_owner_clock(A733_BOARD_AUDIO_OWNER, 0, hdmi ? A733_CLOCK_I2S3 : A733_CLOCK_I2S0, &audio->local_token))
        return audio_fault(AUD_F_LOCAL_CLK, 1);

    audio->initial_module = os_owner_rd(clk);
    if ((audio->initial_module & BIT(31)) || (os_owner_rd(bus) & I2S_BUS_MASK))
        return audio_fault(AUD_F_LOCAL_HW, 1);

    /* PB5 BCLK, PB6 LRCK, PB7 DOUT or PB8 DIN. Both data pins also serve TWI1. */
    const unsigned tx = audio->client.playback;
    const unsigned loop = SUNSTONE_I2S_LOOPBACK && tx;
    /* Keep the pads disconnected even if a boot stage selected I2S. */
    const unsigned mux = SUNSTONE_I2S_LOOPBACK ? 15u : 3u;
    const struct a733_pin_request_banked i2s_pins[3] = {
        {A733_PIN_B, 5, {0}, {mux, 0, 0}, 0, 0, 0},
        {A733_PIN_B, 6, {0}, {mux, 0, 0}, 0, 0, 0},
        {A733_PIN_B, tx ? 7u : 8u, {0}, {mux, 0, 0}, 0, 0, 0},
    };
    int retained = 0;
    if (!hdmi && !os_owner_pins(A733_BOARD_AUDIO_OWNER, i2s_pins, 3, &audio->pins, &retained))
        return audio_fault(AUD_F_PINS, (uint32_t)retained);

    os_owner_sleep_us(10);
    audio->local = LOCAL_MODULE;
    if (!os_owner_update(clk, I2S_MODULE_MASK, audio->clock->module))
        return audio_fault(AUD_F_LOCAL_HW, 2);
    audio->local = LOCAL_BUS;
    /* I2S3 needs the bus clock running during reset. */
    if (hdmi) {
        if (!os_owner_update(bus, BIT(0), BIT(0))) return audio_fault(AUD_F_LOCAL_HW, 2);
        os_owner_sleep_us(2);
    }
    if (!os_owner_update(bus, BIT(16), BIT(16)) ||
        (!hdmi && !os_owner_update(bus, BIT(0), BIT(0))) ||
        !os_owner_update(clk, BIT(31), BIT(31)))
        return audio_fault(AUD_F_LOCAL_HW, 2);
    audio->local = LOCAL_READY;

    if (!os_dma0_ch_claim(DMA0_CH_AUDIO, &audio->saved_desc))
        return audio_fault(AUD_F_DMA_CH, 1);
    audio->ch_claimed = 1;

    const uint32_t fc = i2s_rd(I2S_FCTL);
    if ((i2s_rd(I2S_CTL) & 7u) || i2s_rd(I2S_ICTL) || (fc & ((UINT32_C(1) << 31) | (3u << 24))))
        return audio_fault(AUD_F_I2S_CFG, 2);
    const unsigned channels = audio->plan.format.channels;
    const unsigned rx_enabled = !tx || loop;
    if (!i2s_wr(I2S_CTL, audio->plan.ctl | (tx ? BIT(8) : 0u) | (loop ? BIT(3) : 0u)) ||
        !i2s_wr(I2S_FMT0, audio->plan.fmt0) ||
        !i2s_wr(I2S_FMT1, 0) || !i2s_wr(I2S_CLK, audio->plan.clkdiv) ||
        !i2s_wr(I2S_CHCFG, (tx ? channels - 1u : 0u) | (rx_enabled ? audio->plan.chcfg : 0u)))
        return audio_fault(AUD_F_I2S_CFG, 3);
    if (tx) {
        /* DOUT0, one-bit I2S delay, slot 0 for mono or slots 0 and 1 in FIFO order. */
        if (!i2s_wr(I2S_TXSEL, BIT(20) | ((channels - 1u) << 16) | (BIT(channels) - 1u)) ||
            !i2s_wr(I2S_TXMAP0, 0) || !i2s_wr(I2S_TXMAP1, channels == 2 ? 0x10u : 0u))
            return audio_fault(AUD_F_I2S_CFG, 3);
    }
    if (rx_enabled && (!i2s_wr(I2S_RXSEL, audio->plan.rxchsel) || !i2s_wr(I2S_RXMAP0, 0) ||
               !i2s_wr(I2S_RXMAP1, 0) || !i2s_wr(I2S_RXMAP2, 0) || !i2s_wr(I2S_RXMAP3, audio->plan.rxmap3)))
        return audio_fault(AUD_F_I2S_CFG, 3);
    if (!i2s_wr(I2S_FCTL, (hdmi ? BIT(31) : 0u) | (fc & ~UINT32_C(0x7f3f7)) | (64u << 12) | (7u << 4) | 5u))
        return audio_fault(AUD_F_I2S_CFG, 3);

    /* Enable bit clocks, flush FIFO, zero counter, clear error status. */
    const uint32_t flush = loop ? 3u << 24 : tx ? BIT(25) : BIT(24);
    if (!i2s_ctl(1u) || !i2s_wr(I2S_FCTL, i2s_rd(I2S_FCTL) | flush) ||
        !os_owner_settle(flush_cleared, NULL, os_owner_now_us() + OPERATION_US, 10) ||
        (rx_enabled && (!i2s_wr(I2S_RXCNT, 0) || !i2s_wr(I2S_ISTA, 6u))) ||
        (tx && (!i2s_wr(I2S_TXCNT, 0) || !i2s_wr(I2S_ISTA, 0x60u))))
        return audio_fault(AUD_F_FIFO, 1);

    audio->frames = 0;
    audio->slot = 0;
    audio->pkg_last = 0;
    audio->packages = 0;
    audio->raw_next = 0;

    if (audio->client.cyclic) {
        struct a733_dma_segment segs[PERIODS];
        for (unsigned i = 0; i < PERIODS; ++i) {
            segs[i] = (struct a733_dma_segment){
                .source = {.address = A733_I2S0_RXFIFO, .request = A733_I2S0_DMA_REQUEST,
                           .width = audio->plan.dma_width, .burst = 8},
                .destination = {.address = audio->bufs_pa + i * audio->period_stride, .request = 0,
                                .width = audio->plan.dma_width, .burst = 8},
                .bytes = audio->client.period_bytes,
            };
        }
        if (a733_dma_build_cyclic(audio->descs, PERIODS, audio->descs_pa, segs, PERIODS) != A733_DMA_OK)
            return audio_fault(AUD_F_DMA_CH, 2);
        for (unsigned i = 0; i < PERIODS; ++i)
            if (!os_dma0_cache(AARCH64_CACHE_CLEAN_INVALIDATE,
                    audio->period_bufs + i * audio->period_stride, audio->client.period_bytes))
                return audio_fault(AUD_F_DMA_CH, 3);
        if (!os_dma0_cache(AARCH64_CACHE_CLEAN, audio->descs, PERIODS * A733_DMA_DESCRIPTOR_BYTES))
            return audio_fault(AUD_F_DMA_CH, 4);
        /* Submit can fail after programming the channel or enabling DMA.
         * Both modes need the stop sequence from the first submit attempt. */
        audio->running = 1;
        if (!os_dma0_ch_submit(DMA0_CH_AUDIO, audio->descs_pa, DMA0_IRQ_CYCLIC, 1))
            return audio_fault(AUD_F_DMA_CH, 5);
        const uint64_t now = os_owner_now_us();
        audio->cyclic_since_us = audio->cyclic_obs_us = now;
        const uint64_t unambiguous_s = ((uint64_t)INT32_MAX * audio->period_frames) / audio->plan.format.rate_hz;
        const uint64_t unambiguous = unambiguous_s > UINT64_MAX / 1000000u ? UINT64_MAX : unambiguous_s * 1000000u;
        audio->cyclic_window_us = audio->period_budget_us < unambiguous ? audio->period_budget_us : unambiguous;
        audio->period_deadline_us = now + audio->cyclic_window_us;
    } else {
        const unsigned width = audio->plan.dma_width;
        audio->tx_phase = audio->tx_period_bytes ? TX_MORE : TX_LAST;
        if (!prepare_finite_slot(0)) return audio_fault(AUD_F_DMA_CH, 6);
        if (loop) {
            const uint64_t desc = audio->descs_pa + A733_DMA_DESCRIPTOR_BYTES;
            const size_t offset = 2u * audio->period_stride;
            struct a733_dma_segment rx = {
                {A733_I2S0_RXFIFO, A733_I2S0_DMA_REQUEST, width, 8},
                {audio->bufs_pa + offset, 0, width, 8}, loop_bytes(),
            };
            if (rx.bytes > sizeof(i2s_received) ||
                a733_dma_build(&audio->descs[1], 1, desc, &rx, 1) != A733_DMA_OK ||
                !os_dma0_cache(AARCH64_CACHE_CLEAN_INVALIDATE, audio->period_bufs + offset, cache_span(rx.bytes)) ||
                !os_dma0_cache(AARCH64_CACHE_CLEAN, &audio->descs[1], A733_DMA_DESCRIPTOR_BYTES) ||
                !os_dma0_ch_claim(LOOP_RX, &loop_rx.saved))
                return audio_fault(AUD_F_DMA_CH, 20);
            loop_rx.claimed = 1;
            loop_rx.complete = 0;
            if (!os_dma0_ch_submit(LOOP_RX, desc, DMA0_IRQ_FINITE, 0) || !i2s_wr(I2S_ICTL, BIT(3)))
                return audio_fault(AUD_F_DMA_CH, 21);
        }
        audio->running = 1;
        if (!os_dma0_ch_submit(DMA0_CH_AUDIO, audio->descs_pa, DMA0_IRQ_FINITE, 0))
            return audio_fault(AUD_F_DMA_CH, 6);
        audio->period_deadline_us = os_owner_now_us() + audio->period_budget_us;
    }

    if (!i2s_drq(1) || (tx && !os_owner_settle(tx_primed, NULL, os_owner_now_us() + OPERATION_US, 10)))
        return audio_fault(AUD_F_I2S_CFG, 4);
    /* Keep the first frame in the FIFO until the sampler is unmuted. */
    if (hdmi && os_display_audio_unmute() != 1) return abort_hdmi_run();
    if (!i2s_ctl(loop ? 7u : tx ? 5u : 3u))
        return audio_fault(AUD_F_I2S_CFG, 4);
    return 1;
}

static int arm_finite_slot(unsigned slot)
{
    if (!prepare_finite_slot(slot) ||
        !os_dma0_ch_submit(DMA0_CH_AUDIO, audio->descs_pa, DMA0_IRQ_FINITE, 0) ||
        (!audio->client.playback && !i2s_drq(1)))
        return 0;
    audio->slot = slot;
    audio->period_deadline_us = os_owner_now_us() + audio->period_budget_us;
    return 1;
}

/* Copy only into a released slot. Cyclic DMA must pass a second position
 * check before the client can see the copy. */
static uint8_t *copy_period(const uint8_t *src, uint64_t n)
{
    if (n - atomic_load_explicit(&audio->released, memory_order_acquire) >= audio->client.periods)
        return NULL;
    uint8_t *dst = audio->client.buffer + (n % audio->client.periods) * audio->client.period_bytes;
    return memcpy(dst, src, audio->client.period_bytes);
}

static void publish_period(uint8_t *dst, uint64_t n, uint64_t before_us, uint64_t after_us)
{
    if (dst) {
        if (audio->ring) {
            audio->ring[n % audio->client.periods] = (struct os_audio_period){
                dst, audio->client.period_bytes, audio->period_frames,
                audio->frames, before_us, after_us,
            };
        }
        atomic_store_explicit(&audio->written, n + 1u, memory_order_release);
        if (audio->ring) audio_wake();
    }
    audio->frames += audio->period_frames;
}

static void finish_run(void)
{
    if (!local_close()) {
        (void)audio_fault(AUD_F_CLOSE, 1);
        return;
    }
    if (SUNSTONE_I2S_LOOPBACK && audio->client.playback && loop_rx.complete) {
        uint8_t *rx = audio->period_bufs + 2u * audio->period_stride;
        if (!os_dma0_cache(AARCH64_CACHE_INVALIDATE, rx, cache_span(loop_bytes()))) {
            (void)audio_fault(AUD_F_DMA_CH, 22);
            return;
        }
        memcpy(i2s_received, rx, loop_bytes());
    }
    atomic_store_explicit(&audio->stopped, audio->run, memory_order_release);
    if (audio->capture.active) {
        audio->capture.active = 0;
        atomic_store_explicit(&audio->capture.done, audio->capture.sequence, memory_order_release);
    }
    audio_wake();
}

/* --- cyclic RX progress and direct single-copy guard ---------------------------------------------------------------- */
static int cyclic_progress(void)
{
    const uint64_t now = os_owner_now_us();
    const uint32_t count = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_PACKAGES);
    const uint32_t delta = count - audio->pkg_last;
    if (now - audio->cyclic_obs_us >= audio->cyclic_window_us || delta > INT32_MAX ||
        audio->packages > UINT64_MAX - delta)
        return 0;
    audio->pkg_last = count;
    audio->packages += delta;
    const uint64_t total = audio->packages * audio->period_frames;
    const uint64_t elapsed = now - audio->cyclic_since_us;
    const uint64_t rate = audio->plan.format.rate_hz;
    if (elapsed > UINT64_MAX / rate || (elapsed * rate) / 1000000u > UINT64_MAX - 128u ||
        total > (elapsed * rate) / 1000000u + 128u)
        return 0;
    audio->cyclic_obs_us = now;
    if (delta) audio->period_deadline_us = now + audio->cyclic_window_us;
    return 1;
}

static int cyclic_rx_position(void)
{
    const uint32_t before = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_PACKAGES);
    const uint32_t link = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_DESCRIPTOR);
    const uint32_t dest = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_DESTINATION);
    const uint32_t rem = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_REMAINING);
    const uint32_t again = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_DESCRIPTOR);
    const uint32_t after = os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_PACKAGES);
    if (before != after || link != again || after != audio->pkg_last) return 0;
    const unsigned cur = (unsigned)(audio->packages % PERIODS);
    const uint64_t base = audio->bufs_pa + cur * audio->period_stride;
    const uint64_t expected_link = audio->descs_pa + ((cur + 1u) % PERIODS) * A733_DMA_DESCRIPTOR_BYTES;
    return link == (uint32_t)expected_link && dest >= base && dest - base <= audio->client.period_bytes &&
           rem == audio->client.period_bytes - (dest - base);
}

static void step_cyclic(int irq_event)
{
    const uint64_t now = os_owner_now_us();
    const int timed_out = now >= audio->period_deadline_us;
    if (!irq_event && !timed_out) return;

    if (i2s_rd(I2S_ISTA) & 6u) { (void)audio_fault(AUD_F_FIFO, 2); return; }
    uint32_t pending = 0;
    if (!os_dma0_ch_check_active(DMA0_CH_AUDIO, &pending)) { (void)audio_fault(AUD_F_DMA_CH, 10); return; }
    os_dma0_ch_ack(DMA0_CH_AUDIO, pending);
    if ((pending & (8u | 4u)) || !cyclic_progress()) { (void)audio_fault(AUD_F_CYCLIC, pending); return; }
    if (audio->raw_next > UINT64_MAX - PERIODS || audio->packages > audio->raw_next + PERIODS - 2u) {
        (void)audio_fault(AUD_F_CYCLIC, 0x100u);
        return;
    }

    /* One-period guard on each side: copy directly once from DMA buffer to client slot, then postcheck. */
    while (audio->packages >= audio->raw_next + 2u) {
        if (!cyclic_rx_position()) break;
        const unsigned slot = (unsigned)(audio->raw_next % PERIODS);
        const uint8_t *src = audio->period_bufs + slot * audio->period_stride;
        const uint64_t before_us = os_owner_now_us();
        if (!os_dma0_cache(AARCH64_CACHE_INVALIDATE, src, audio->client.period_bytes)) {
            (void)audio_fault(AUD_F_CYCLIC, 0x200u);
            return;
        }
        os_dma0_barrier();
        const uint64_t n = atomic_load_explicit(&audio->written, memory_order_relaxed);
        uint8_t *dst = copy_period(src, n);
        os_dma0_barrier();
        if (!cyclic_progress() || audio->packages > audio->raw_next + PERIODS - 2u ||
            !cyclic_rx_position() || (os_dma0_ch_rd(DMA0_CH_AUDIO, A733_DMA_REG_PENDING) & ~3u) ||
            (i2s_rd(I2S_ISTA) & 6u)) {
            (void)audio_fault(AUD_F_CYCLIC, 0x300u);
            return;
        }
        const uint64_t after_us = os_owner_now_us();
        if (before_us > after_us) { (void)audio_fault(AUD_F_CYCLIC, 0x400u); return; }
        publish_period(dst, n, before_us, after_us);
        ++audio->raw_next;
        if (atomic_load_explicit(&audio->halted, memory_order_acquire) == audio->run) {
            finish_run();
            return;
        }
    }
}

/* Despite the FIFO-write description in A733 §17.1.8.11, TXCNT advances
 * once per frame even after the FIFO empties (docs/i2s.md). Read the
 * sticky W1C errors after the count so a late IRQ cannot hide an underrun.
 * FSTA counts free words (§17.1.8.7). The reads are not an atomic snapshot. */
static struct i2s_tx_observation observe_tx(void)
{
    struct i2s_tx_observation observation;
    observation.txcnt = i2s_rd(I2S_TXCNT);
    observation.ista = i2s_rd(I2S_ISTA);
    observation.fsta = i2s_rd(I2S_FSTA);
    return observation;
}

static void step_finite(int irq_event)
{
    const uint64_t now = os_owner_now_us();
    const int timed_out = now >= audio->period_deadline_us;
    if (!irq_event && !timed_out) return;

    const int tx = audio->client.playback;
    if (SUNSTONE_I2S_LOOPBACK && loop_rx.claimed && !loop_rx.complete) {
        uint32_t rx;
        if (!os_dma0_ch_check_active(LOOP_RX, &rx) || (rx & 8u)) {
            (void)audio_fault(AUD_F_DMA_CH, 23);
            return;
        }
        if (i2s_rd(I2S_ISTA) & 6u) {
            (void)audio_fault(AUD_F_FIFO, 20);
            return;
        }
        os_dma0_ch_ack(LOOP_RX, rx);
        if (rx & 4u) {
            /* Stop reception before the free-running frame clock overfills
             * RXFIFO. TX stays enabled through the normal drain deadline. */
            if (!i2s_wr(I2S_ICTL, i2s_rd(I2S_ICTL) & ~BIT(3)) || !i2s_ctl(5u)) {
                (void)audio_fault(AUD_F_FIFO, 21);
                return;
            }
            loop_rx.complete = 1;
        }
    }
    const unsigned tx_frames = tx ? audio->tx_bytes / audio->plan.frame_bytes : 0;
    if (tx && audio->tx_phase == TX_DRAIN) {
        if (!timed_out) return;
        const struct i2s_tx_observation end = observe_tx();
        if (SUNSTONE_I2S_LOOPBACK) i2s_drain = end;
        /* Only now can underrun mean the silent tail ran out. The counter
         * can advance beyond it. Compare modulo 2^32 against all submitted
         * frames, since only the final FIFO drain separates the readings. */
        if ((end.ista & BIT(5)) || ((end.fsta >> 16) & 255u) != TX_FIFO_WORDS)
            (void)audio_fault(AUD_F_FIFO, 5);
        else if ((uint32_t)(end.txcnt - audio->frames) > INT32_MAX)
            (void)audio_fault(AUD_F_TX_DRAIN_COUNT, end.txcnt);
        else if (SUNSTONE_I2S_LOOPBACK && !loop_rx.complete)
            (void)audio_fault(AUD_F_TIMEOUT, 20);
        else finish_run();
        return;
    }
    if (i2s_rd(I2S_ISTA) & (tx ? 0x60u : 6u)) { (void)audio_fault(AUD_F_FIFO, 3); return; }
    uint32_t pending = 0;
    if (!os_dma0_ch_check_active(DMA0_CH_AUDIO, &pending)) { (void)audio_fault(AUD_F_DMA_CH, 11); return; }
    os_dma0_ch_ack(DMA0_CH_AUDIO, pending);
    if ((pending & 8u) || (!(pending & 4u) && timed_out)) { (void)audio_fault(AUD_F_TIMEOUT, pending); return; }
    if (!(pending & 4u)) return;

    if (tx) {
        if (audio->tx_phase == TX_LAST && !i2s_drq(0)) { (void)audio_fault(AUD_F_I2S_CFG, 5); return; }
        /* Queue end proves the full descriptor transferred (§13.1.4.3).
         * At most a full FIFO and one frame in flight can remain. Bound
         * the lag by capacity because FSTA can change after reading TXCNT.
         * Reject underrun even on delayed delivery. */
        const struct i2s_tx_observation queued = observe_tx();
        if (SUNSTONE_I2S_LOOPBACK) i2s_queue_end = queued;
        if (queued.ista & 0x60u) { (void)audio_fault(AUD_F_FIFO, 6); return; }
        const unsigned drain_frames = TX_FIFO_WORDS / audio->plan.format.channels + 1u;
        /* A short descriptor can fit in the FIFO before the first clock.
         * Subtract modulo the 32-bit TXCNT for long streams. */
        audio->frames += tx_frames;
        if ((uint32_t)(audio->frames - queued.txcnt) > drain_frames) {
            (void)audio_fault(AUD_F_TX_QUEUE_COUNT, queued.txcnt);
            return;
        }
        if (audio->tx_phase == TX_MORE) {
            /* Keep DRQ and the serializer running from the FIFO. Only
             * release the old page after DMA has gone idle and the next
             * transfer is armed. A missed refill cancels this run. */
            unsigned next = audio->slot ^ 1u;
            if (atomic_compare_exchange_strong_explicit(&audio->tx_free, &next, TX_STARVED,
                                                        memory_order_acq_rel, memory_order_acquire)) {
                finish_run();
                return;
            }
            const unsigned old = audio->slot;
            if (next != TX_FULL || !os_dma0_ch_stop(DMA0_CH_AUDIO, audio->saved_desc)) {
                (void)audio_fault(AUD_F_DMA_CH, 24);
                return;
            }
            /* TX_FULL publishes the final byte count with the samples.
             * Keep both slots closed until the final drain retires. */
            if (audio->tx_last_bytes) {
                audio->tx_phase = TX_LAST;
                audio->tx_bytes = audio->tx_last_bytes;
            }
            if (!arm_finite_slot(old ^ 1u)) { (void)audio_fault(AUD_F_DMA_CH, 24); return; }
            if (i2s_rd(I2S_ISTA) & 0x60u) { (void)audio_fault(AUD_F_FIFO, 6); return; }
            if (audio->tx_phase == TX_LAST) return;
            atomic_store_explicit(&audio->tx_free, old, memory_order_release);
            audio_wake();
            return;
        }
        /* The time source rounds down to whole microseconds, so add one
         * after rounding the maximum drain duration up. */
        audio->tx_phase = TX_DRAIN;
        audio->period_deadline_us = os_owner_now_us() + 1u +
            (drain_frames * 1000000u + audio->plan.format.rate_hz - 1u) / audio->plan.format.rate_hz;
        return;
    }

    /* Pause RX DRQ, sample FIFO headroom, drain channel 0, verify no RX overrun. */
    if (!i2s_drq(0)) { (void)audio_fault(AUD_F_I2S_CFG, 5); return; }
    const uint64_t before_us = os_owner_now_us();
    const unsigned rx_cnt = i2s_rd(I2S_FSTA) & 127u;
    if (rx_cnt > 62u) { (void)audio_fault(AUD_F_FIFO, rx_cnt); return; }
    if (!os_dma0_ch_stop(DMA0_CH_AUDIO, audio->saved_desc)) { (void)audio_fault(AUD_F_DMA_CH, 12); return; }
    if (i2s_rd(I2S_ISTA) & 6u) { (void)audio_fault(AUD_F_FIFO, 4); return; }
    const uint64_t after_us = os_owner_now_us();
    if (before_us > after_us) { (void)audio_fault(AUD_F_TIMEOUT, 0xffu); return; }

    const unsigned done_slot = audio->slot;
    const uint8_t *src = audio->period_bufs + done_slot * audio->period_stride;
    /* Each DMA slot owns the entire last cache line, even for a short burst. */
    if (!os_dma0_cache(AARCH64_CACHE_INVALIDATE, src, cache_span(audio->client.period_bytes))) {
        (void)audio_fault(AUD_F_DMA_CH, 13);
        return;
    }

    const uint64_t n = atomic_load_explicit(&audio->written, memory_order_relaxed);
    /* A scalar capture owns the entire window until the last period. */
    const int will_finish = atomic_load_explicit(&audio->halted, memory_order_acquire) == audio->run ||
        (audio->capture.active && n + 1u == audio->client.periods);

    /* Arm the next DMA slot before copying the completed period so the RX FIFO drains immediately. */
    if (!will_finish) {
        if (!arm_finite_slot((done_slot + 1u) % PERIODS)) {
            (void)audio_fault(AUD_F_DMA_CH, 14);
            return;
        }
    }

    uint8_t *dst = copy_period(src, n);
    publish_period(dst, n, before_us, after_us);
    if (will_finish) finish_run();
}

/* --- shared owner-task hooks (called by apps/os/dma.c) -------------------------------------------------------------- */
/* The previous run has stopped. Starting a new one releases all of its
 * periods and publishes zero-based indices to the owner. */
static void queue_run(unsigned run)
{
    audio->read = audio->next_frame = 0;
    atomic_store_explicit(&audio->written, 0, memory_order_relaxed);
    atomic_store_explicit(&audio->released, 0, memory_order_relaxed);
    atomic_store_explicit(&audio->requested, run, memory_order_release);
}

int os_audio_has_pending_work(void)
{
    if (!audio || os_audio_failed()) return 0;
    if (audio->running && atomic_load_explicit(&audio->halted, memory_order_acquire) == audio->run) return 1;
    if (!audio->running && atomic_load_explicit(&audio->requested, memory_order_acquire) != audio->run) return 1;
    if (atomic_load_explicit(&audio->capture.opened, memory_order_acquire) && !audio->capture.active &&
        atomic_load_explicit(&audio->capture.request, memory_order_acquire) > audio->capture.sequence)
        return 1;
    return 0;
}

void os_audio_owner_step(int irq_event, int *active_out, uint64_t *deadline_out)
{
    *active_out = 0;
    *deadline_out = OS_NO_DEADLINE_US;
    if (!audio || os_audio_failed()) return;

    /* Start a queued ss_capture sequence when idle. */
    if (!audio->running && atomic_load_explicit(&audio->capture.opened, memory_order_acquire) && !audio->capture.active) {
        const unsigned seq = atomic_load_explicit(&audio->capture.request, memory_order_acquire);
        if (seq > audio->capture.sequence) {
            audio->capture.sequence = seq;
            audio->capture.active = 1;
            queue_run(audio->run + 1u);
        }
    }

    if (!audio->running) {
        const unsigned req = atomic_load_explicit(&audio->requested, memory_order_acquire);
        if (req == audio->run) return;
        audio->run = req;
        if (atomic_load_explicit(&audio->halted, memory_order_acquire) == req) {
            atomic_store_explicit(&audio->stopped, req, memory_order_release);
            audio_wake();
            return;
        }
        if (!local_open_and_start()) return;
        *active_out = 1;
        *deadline_out = audio->period_deadline_us;
        return;
    }

    if (atomic_load_explicit(&audio->halted, memory_order_acquire) == audio->run) {
        const unsigned errors = audio->tx_phase == TX_DRAIN ? BIT(5) : 0x60u;
        if (audio->tx_period_bytes && (i2s_rd(I2S_ISTA) & errors)) (void)audio_fault(AUD_F_FIFO, 6);
        else finish_run();
        return;
    }

    if (audio->hdmi_held && os_display_audio_healthy() != 1) {
        (void)abort_hdmi_run();
        return;
    }
    if (audio->client.cyclic) step_cyclic(irq_event);
    else step_finite(irq_event);

    if (audio->running) {
        *active_out = 1;
        *deadline_out = audio->period_deadline_us;
    }
}

void os_audio_owner_stop(void)
{
    if (!audio || audio->stop_done) return;
    audio->stop_done = 1;
    if (os_quiesce_result(&audio_quiesce) == OS_QUIESCE_DONE) return;
    if (!os_service_started(OS_SERVICE_AUDIO) && !audio->outputs && !audio->local && !os_audio_failed()) {
        os_quiesce_complete(&audio_quiesce);
        return;
    }
    /* A fault already attempted teardown. Preserve any retained leases. */
    int ok = audio->contained;
    if (!os_audio_failed()) {
        ok = local_close() && parent_down();
    }
    audio_wake();
    if (ok) {
        if (os_quiesce_result(&audio_quiesce) == OS_QUIESCE_PENDING)
            os_quiesce_complete(&audio_quiesce);
    } else if (os_quiesce_result(&audio_quiesce) == OS_QUIESCE_PENDING) {
        (void)os_quiesce_fault(&audio_quiesce,
            SUNSTONE_CRUMB_FAIL_RETURN | (SUNSTONE_CRUMB_FAIL_BOARD << 12) | 0x906u,
            AUD_F_CLOSE, SUNSTONE_CRUMB_HERE());
    }
}

/* --- configuration helpers and public API --------------------------------------------------------------------------- */
int os_audio_pins(struct a733_pin_handoff *pins)
{
    if (!pins) return 0;
    pins->authorized[A733_PIN_B] |= BIT(5) | BIT(6) | BIT(7) | BIT(8);
    return 1;
}

static int validate_profile(const struct os_audio_stream_config *c, struct a733_i2s_plan *plan)
{
    const struct os_audio_format *fmt = &c->format;
    const struct a733_i2s_format wire = {
        a733_i2s_module_hz(fmt->rate_hz), fmt->rate_hz, 0, fmt->bits, SLOT_BITS, fmt->channels, 0,
    };
    return !fmt->reserved && fmt->valid_bits <= fmt->bits && a733_i2s_plan(&wire, plan) &&
           c->period_bytes && c->period_bytes <= A733_DMA_MAX_SEGMENT_BYTES &&
           !(c->period_bytes % plan->frame_bytes) && !(c->period_bytes % (plan->dma_width * 8u)) &&
           (!c->cyclic || !(c->period_bytes % 64u));
}

static struct os_audio_period *compute_ring(const struct os_audio_stream_config *c)
{
    if (!c->periods || !c->buffer || ((uintptr_t)c->buffer % _Alignof(struct os_audio_period)) ||
        c->periods > SIZE_MAX / c->period_bytes)
        return NULL;
    const size_t minimum = os_audio_stream_buffer_bytes((size_t)c->periods * c->period_bytes, c->periods);
    const uintptr_t start = (uintptr_t)c->buffer;
    if (!minimum || c->buffer_bytes < minimum || c->buffer_bytes > UINTPTR_MAX - start ||
        (start < (uintptr_t)(audio + 1) && (uintptr_t)audio < start + c->buffer_bytes))
        return NULL;
    const uintptr_t end = (start + c->buffer_bytes) & ~(uintptr_t)(_Alignof(struct os_audio_period) - 1u);
    return (struct os_audio_period *)(end - (size_t)c->periods * sizeof(struct os_audio_period));
}

static void apply_client(const struct os_audio_stream_config *c, const struct a733_i2s_plan *plan,
                         struct os_audio_period *records)
{
    const unsigned frames = c->period_bytes / plan->frame_bytes;
    const unsigned rate = plan->format.rate_hz;
    const uint64_t wire_us = ((uint64_t)frames * 1000000u + rate - 1u) / rate;
    const uint64_t budget = wire_us + OPERATION_US;
    audio->period_budget_us = budget > 1000000u ? budget : 1000000u;
    audio->client = *c;
    audio->hdmi_requested = 0;
    audio->plan = *plan;
    audio->period_frames = frames;
    audio->ring = records;
    audio->tx_period_bytes = audio->tx_bytes = audio->tx_last_bytes = 0;
}

int os_audio_stream_open(const struct os_audio_stream_config *c)
{
    if (!board_live(NULL) || !c || audio || c->playback || c->cyclic > 1u) return 0;
    struct a733_i2s_plan plan;
    if (!validate_profile(c, &plan)) return 0;

    struct umem *ledger = os_large_umem();
    const struct umem_request req = {
        .bytes = (sizeof(*audio) + UMEM_PAGE - 1u) & ~(UMEM_PAGE - 1u),
        .align = UMEM_PAGE, .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW, .policy = UMEM_WB,
    };
    struct umem_buf b;
    if (!ledger || umem_alloc(ledger, &req, &b) != UMEM_OK) return 0;
    audio = (struct os_audio_state *)(uintptr_t)b.base;
    memset(audio, 0, sizeof(*audio));

    struct os_audio_period *records = compute_ring(c);
    if (!records && (c->buffer || c->periods || c->buffer_bytes)) {
        audio = NULL;
        (void)umem_free(ledger, &b);
        return 0;
    }
    if (!os_quiesce_register(&audio_quiesce)) {
        audio = NULL;
        (void)umem_free(ledger, &b);
        return 0;
    }
    audio->period_stride = (c->period_bytes + 4095u) & ~(size_t)4095u;
    apply_client(c, &plan, records);
    return 1;
}

static int audio_available(void)
{
    return audio && atomic_load_explicit(&os_dma_owner.task, memory_order_acquire) &&
           !os_dma0_is_failed() && !os_audio_failed() && !os_audio_quiesce_requested();
}

static int submitting_task(void)
{
    return audio && atomic_load_explicit(&audio->waiter, memory_order_acquire) == xTaskGetCurrentTaskHandle();
}

/* A capture owns its buffer between requests. A starved producer
 * acknowledges the lost period with play_stop before changing formats. */
static int can_reconfigure(void)
{
    return audio_available() && !audio->client.buffer && !audio->loan_bytes &&
           atomic_load_explicit(&audio->requested, memory_order_relaxed) ==
               atomic_load_explicit(&audio->stopped, memory_order_acquire) &&
           (!audio->tx_period_bytes || audio->tx_last_bytes);
}

static int prepare_client(const struct os_audio_stream_config *c, struct a733_i2s_plan *plan)
{
    return c && can_reconfigure() && c->period_bytes <= audio->period_stride &&
           c->cyclic == audio->client.cyclic && validate_profile(c, plan);
}

static int configure_client(const struct os_audio_stream_config *c, const struct a733_i2s_plan *plan)
{
    struct os_audio_period *records = compute_ring(c);
    if (c->playback) {
        if (c->cyclic || c->periods || c->buffer || c->buffer_bytes ||
            c->period_bytes > A733_DMA_MAX_SEGMENT_BYTES - TX_BURST_WORDS * plan->dma_width) return 0;
    } else if (!records) return 0;
    apply_client(c, plan, records);
    return 1;
}

int os_audio_stream_configure(const struct os_audio_stream_config *c)
{
    struct a733_i2s_plan plan;
    return prepare_client(c, &plan) && configure_client(c, &plan);
}

int os_audio_stream_start(void)
{
    if (!audio_available() || (!audio->client.buffer && !audio->tx_bytes)) return -1;
    if (!os_service_started(OS_SERVICE_AUDIO) && os_service_open(OS_SERVICE_AUDIO) < 0) return -1;
    const unsigned run = atomic_load_explicit(&audio->requested, memory_order_relaxed);
    if (atomic_load_explicit(&audio->stopped, memory_order_acquire) != run)
        return atomic_load_explicit(&audio->halted, memory_order_relaxed) == run ? 0 : 1;
    if (os_dma0_is_failed()) return -1;
    queue_run(run + 1u);
    os_dma0_notify();
    return audio_available() ? 1 : -1;
}

static struct os_audio_format stream_format(const struct ss_audio_format *f)
{
    return (struct os_audio_format){f->rate_hz, f->channels, f->bits,
                                    f->valid_bits ? f->valid_bits : f->bits, 0};
}

static int same_format(const struct os_audio_format *fmt)
{
    const struct os_audio_format *active = &audio->client.format;
    return active->rate_hz == fmt->rate_hz && active->bits == fmt->bits &&
           active->channels == fmt->channels && active->valid_bits == fmt->valid_bits;
}

static int play_reserve(const struct ss_audio_format *f, size_t bytes, enum ss_i2s_part part, void **pcm,
                        unsigned hdmi)
{
    const size_t frame = os_i2s_frame_bytes(f);
    if (!audio_available() || audio->client.buffer || audio->loan_bytes || os_application_live() != 1 ||
        !pcm || !frame || !bytes || bytes % frame || (unsigned)part > SS_I2S_LAST) return -1;
    /* Two pages for a clip, one page per streaming slot. Reserve one
     * burst even for a full-size final period so silence fits in its slot. */
    const size_t burst = TX_BURST_WORDS * (f->bits / 8u);
    const size_t capacity = (part == SS_I2S_CLIP ? 2u : 1u) * OS_AUDIO_CAPTURE_PERIOD_BYTES;
    if (bytes > capacity - burst || (part == SS_I2S_PERIOD && bytes % burst)) return -1;
    const size_t transfer = part == SS_I2S_PERIOD ? bytes : ((bytes + burst - 1u) / burst + 1u) * burst;
    const struct os_audio_format fmt = stream_format(f);
    const unsigned run = atomic_load_explicit(&audio->requested, memory_order_relaxed);
    const int refill = audio->tx_period_bytes && !audio->tx_last_bytes;
    const int busy = atomic_load_explicit(&audio->stopped, memory_order_acquire) != run;
    if ((refill || busy) && (audio->hdmi_requested != hdmi || !same_format(&fmt))) return -1;
    unsigned slot = 0;
    if (refill) {
        if (!submitting_task()) return -1;
        if (part == SS_I2S_CLIP || atomic_load_explicit(&audio->halted, memory_order_acquire) == run) return 0;
        if (bytes > audio->tx_period_bytes || (part == SS_I2S_PERIOD && bytes != audio->tx_period_bytes)) return -1;
        slot = atomic_load_explicit(&audio->tx_free, memory_order_acquire);
        if (slot >= TX_FULL) return slot == TX_FULL ? 0 : -1;
    } else {
        if (busy) return 0;
        const struct os_audio_stream_config config = {
            .format = fmt, .period_bytes = OS_AUDIO_CAPTURE_PERIOD_BYTES, .playback = 1,
        };
        if (!os_audio_stream_configure(&config) || !period_buffers()) return -1;
        audio->hdmi_requested = hdmi;
        atomic_store_explicit(&audio->waiter, xTaskGetCurrentTaskHandle(), memory_order_relaxed);
    }
    audio->loan_bytes = bytes;
    audio->loan_transfer = transfer;
    audio->loan_slot = slot;
    audio->loan_part = part;
    *pcm = audio->period_bufs + slot * audio->period_stride;
    return 1;
}

int ss_i2s_play_reserve(const struct ss_audio_format *f, size_t bytes, enum ss_i2s_part part, void **pcm)
{
    return play_reserve(f, bytes, part, pcm, 0);
}

int ss_hdmi_audio_reserve(size_t bytes, enum ss_i2s_part part, void **pcm)
{
    const struct ss_audio_format f = {.rate_hz = 48000, .channels = 2, .bits = 16};
    return SUNSTONE_I2S_LOOPBACK ? -1 : play_reserve(&f, bytes, part, pcm, 1);
}

static int playback_loan(void)
{
    return submitting_task() && audio->loan_bytes;
}

int ss_i2s_play_cancel(void)
{
    if (!playback_loan()) return -1;
    audio->loan_bytes = 0;
    if (!audio->tx_period_bytes) {
        audio->client.playback = 0;
        atomic_store_explicit(&audio->waiter, NULL, memory_order_relaxed);
    }
    return 1;
}

int ss_i2s_play_commit(void)
{
    if (!playback_loan()) return -1;
    const uint32_t bytes = audio->loan_bytes, transfer = audio->loan_transfer;
    const enum ss_i2s_part part = audio->loan_part;
    unsigned slot = audio->loan_slot;
    audio->loan_bytes = 0;
    if (os_application_live() != 1 || !audio_available()) return -1;
    uint8_t *dst = audio->period_bufs + slot * audio->period_stride;
    if (transfer > bytes) memset(dst + bytes, 0, transfer - bytes);
    if (audio->tx_period_bytes) {
        if (part == SS_I2S_LAST) audio->tx_last_bytes = transfer;
        if (atomic_compare_exchange_strong_explicit(&audio->tx_free, &slot, TX_FULL,
                                                    memory_order_release, memory_order_relaxed)) return 1;
        audio->tx_last_bytes = 0;
        return -1;
    }
    audio->tx_period_bytes = part == SS_I2S_PERIOD ? bytes : 0;
    atomic_store_explicit(&audio->tx_free, 1, memory_order_relaxed);
    audio->tx_bytes = transfer;
    int rc = os_audio_stream_start();
    if (rc != 1 && audio_available()) audio->tx_period_bytes = 0;
    return rc;
}

int ss_i2s_submit(const struct ss_audio_format *f, const void *pcm, size_t bytes, enum ss_i2s_part part)
{
    if (!pcm) return -1;
    void *dst;
    const int rc = ss_i2s_play_reserve(f, bytes, part, &dst);
    if (rc != 1) return rc;
    memcpy(dst, pcm, bytes);
    return ss_i2s_play_commit();
}

int ss_i2s_play(uint32_t rate_hz, unsigned channels, const int16_t *pcm, size_t bytes)
{
    if (channels > 2u) return -1;
    const struct ss_audio_format f = {rate_hz, channels, 16, 0, 0, 0};
    return ss_i2s_submit(&f, pcm, bytes, SS_I2S_CLIP);
}

int ss_i2s_write(uint32_t rate_hz, unsigned channels, const int16_t pcm[SS_I2S_PERIOD_WORDS])
{
    if (channels > 2u) return -1;
    const struct ss_audio_format f = {rate_hz, channels, 16, 0, 0, 0};
    return ss_i2s_submit(&f, pcm, SS_I2S_PERIOD_WORDS * sizeof(*pcm), SS_I2S_PERIOD);
}

int ss_i2s_write_last(uint32_t rate_hz, unsigned channels, const int16_t *pcm, size_t bytes)
{
    if (channels > 2u || bytes > SS_I2S_PERIOD_WORDS * sizeof(*pcm)) return -1;
    const struct ss_audio_format f = {rate_hz, channels, 16, 0, 0, 0};
    return ss_i2s_submit(&f, pcm, bytes, SS_I2S_LAST);
}

int ss_i2s_play_done(void)
{
    if (audio && audio->loan_bytes && !audio->tx_period_bytes) return -1;
    if (!audio_available() || os_application_live() != 1 || !audio->client.playback) return -1;
    const unsigned run = atomic_load_explicit(&audio->requested, memory_order_relaxed);
    const unsigned stopped = atomic_load_explicit(&audio->stopped, memory_order_acquire);
    if (atomic_load_explicit(&audio->tx_free, memory_order_acquire) == TX_STARVED) return -1;
    if (!run || atomic_load_explicit(&audio->halted, memory_order_relaxed) == run) return -1;
    return stopped == run;
}

int ss_i2s_play_stop(void)
{
    if (!submitting_task()) return -1;
    if (audio->loan_bytes) {
        if (ss_i2s_play_cancel() != 1) return -1;
        if (!audio->tx_period_bytes) return 1;
    }
    if (os_application_live() != 1 || !audio->client.playback || os_audio_quiesce_requested() ||
        !atomic_load_explicit(&audio->requested, memory_order_relaxed)) return -1;
    int rc = os_audio_stream_stop();
    if (rc == 1) audio->tx_period_bytes = 0;
    return rc;
}

/* A capture can be queued before the owner allocates a stream run, so
 * compare capture sequence numbers directly. Playback and cancellation
 * both end when the owner publishes the stopped run. */
static int i2s_finished(void)
{
    if (!audio_available() || os_application_live() != 1) return -1;
    if (audio->client.playback || audio->ring) {
        const unsigned run = atomic_load_explicit(&audio->requested, memory_order_relaxed);
        if (atomic_load_explicit(&audio->halted, memory_order_relaxed) == run)
            return atomic_load_explicit(&audio->stopped, memory_order_acquire) == run;
        if (audio->ring)
            return audio->read != atomic_load_explicit(&audio->written, memory_order_acquire);
        /* A refused or disconnected HDMI sink also retires the run. */
        if (!audio->tx_period_bytes || audio->tx_last_bytes) return ss_i2s_play_done();
        unsigned slot = atomic_load_explicit(&audio->tx_free, memory_order_acquire);
        return slot == TX_STARVED ? -1 : slot != TX_FULL;
    }
    return atomic_load_explicit(&audio->capture.done, memory_order_acquire) ==
           atomic_load_explicit(&audio->capture.request, memory_order_relaxed);
}

int ss_i2s_wait_until(uint64_t until_us)
{
    if (!submitting_task() || audio->loan_bytes ||
        (atomic_load_explicit(&audio->capture.opened, memory_order_acquire) &&
         !atomic_load_explicit(&audio->capture.request, memory_order_relaxed))) return -1;
    int done;
    while (!(done = i2s_finished())) {
        if (os_owner_now_us() >= until_us) return 0;
        if (os_application_wait_unless(until_us, i2s_finished) == SUNSTONE_DEADLINE_ERROR) return -1;
    }
    return done;
}

int os_audio_stream_read(struct os_audio_period *out)
{
    if (!audio_available() || !out || !audio->ring) return -1;
    const uint64_t n = atomic_load_explicit(&audio->written, memory_order_acquire);
    if (audio->read == n) return 0;
    *out = audio->ring[audio->read % audio->client.periods];
    ++audio->read;
    return 1;
}

int os_audio_stream_release(void)
{
    if (!audio) return -1;
    const uint64_t n = atomic_load_explicit(&audio->released, memory_order_relaxed);
    if (n == audio->read) return -1;
    atomic_store_explicit(&audio->released, n + 1u, memory_order_release);
    return 1;
}

int os_audio_stream_stop(void)
{
    if (!audio || os_audio_failed()) return -1;
    const unsigned run = atomic_load_explicit(&audio->requested, memory_order_relaxed);
    if (atomic_load_explicit(&audio->stopped, memory_order_acquire) == run) return 1;
    if (os_dma0_is_failed()) return -1;
    if (atomic_exchange_explicit(&audio->halted, run, memory_order_acq_rel) != run) os_dma0_notify();
    return 0;
}

/* --- synchronous ss_capture_open and nonblocking ss_capture --------------------------------------------------------- */
struct capture_open_args {
    struct os_audio_stream_config config;
    struct a733_i2s_plan plan;
    TaskHandle_t caller;
    uint32_t min_frames, max_frames;
};

static int capture_open_op(const struct capture_open_args *a)
{
    if (!can_reconfigure() || !parent_up(a->plan.format.module_hz)) return -1;
    apply_client(&a->config, &a->plan, NULL);
    atomic_store_explicit(&audio->waiter, a->caller, memory_order_relaxed);
    /* Reset sequence numbers on the owner. Until this point an owner
     * step that saw the old open can only see its completed request. */
    audio->capture.sequence = 0;
    atomic_store_explicit(&audio->capture.request, 0, memory_order_relaxed);
    atomic_store_explicit(&audio->capture.done, 0, memory_order_relaxed);
    audio->capture.min_frames = a->min_frames;
    audio->capture.max_frames = a->max_frames;
    atomic_store_explicit(&audio->capture.opened, 1, memory_order_release);
    return 1;
}

int os_audio_dispatch(unsigned op, void *arg)
{
    if (op == DMA_OP_AUDIO_CAPTURE_OPEN) return capture_open_op(arg);
    return -1;
}

int os_audio_capture_open(const struct ss_audio_format *f)
{
    if (!audio_available()) return -1;
    struct capture_open_args args = {
        .config = {.format = stream_format(f), .period_bytes = OS_AUDIO_CAPTURE_PERIOD_BYTES},
        .caller = xTaskGetCurrentTaskHandle(), .min_frames = f->min_frames, .max_frames = f->max_frames,
    };
    if (atomic_load_explicit(&audio->capture.opened, memory_order_acquire)) {
        if (!submitting_task() || !same_format(&args.config.format)) return -1;
        return audio->capture.min_frames == f->min_frames && audio->capture.max_frames == f->max_frames ? 1 : -1;
    }
    if (!prepare_client(&args.config, &args.plan)) return -1;

    /* The DMA owner copies complete periods. The application sees max_frames. */
    const size_t bytes = (size_t)f->max_frames * args.plan.frame_bytes;
    const size_t period = args.config.period_bytes;
    args.config.periods = (uint32_t)((bytes + period - 1u) / period);
    args.config.buffer_bytes = args.config.periods * period;
    void *base;
    if (os_memory_held_acquire(SS_CAPTURE_HEADROOM + args.config.buffer_bytes,
                               SS_MEMORY_READ | SS_MEMORY_WRITE, &base) != SS_MEMORY_OK) return -1;
    args.config.buffer = (uint8_t *)base + SS_CAPTURE_HEADROOM;
    if (!audio_available() || os_service_open(OS_SERVICE_AUDIO) < 0 ||
        os_owner_call(&os_dma_owner, DMA_OP_AUDIO_CAPTURE_OPEN, &args) != 1) {
        (void)os_memory_held_release(base);
        return -1;
    }
    return 1;
}

int os_audio_capture_close(void)
{
    if (!audio || !atomic_load_explicit(&audio->capture.opened, memory_order_acquire)) return 1;
    if (!submitting_task()) return -1;
    /* Only the caller submits requests. finish_run publishes done after
     * the last copy and local_close. Both counters are zero before use. */
    const int done = i2s_finished();
    if (done != 1) return done;
    if (os_memory_held_release(audio->client.buffer - SS_CAPTURE_HEADROOM) != SS_MEMORY_OK) return -1;
    audio->client.buffer = NULL;
    atomic_store_explicit(&audio->waiter, NULL, memory_order_relaxed);
    atomic_store_explicit(&audio->capture.opened, 0, memory_order_release);
    return 1;
}

int os_audio_capture_read(uint32_t sequence, void **pcm, size_t *bytes)
{
    if (!audio_available() || !atomic_load_explicit(&audio->capture.opened, memory_order_acquire) ||
        !submitting_task()) return -1;
    const unsigned req = atomic_load_explicit(&audio->capture.request, memory_order_relaxed);
    if (sequence < req) return -1;
    if (sequence > req) {
        atomic_store_explicit(&audio->capture.request, sequence, memory_order_release);
        os_dma0_notify();
    }
    if (atomic_load_explicit(&audio->capture.done, memory_order_acquire) != sequence) return 0;
    *pcm = audio->client.buffer;
    *bytes = (size_t)audio->capture.max_frames * audio->plan.frame_bytes;
    return 1;
}

static int capture_owner(void)
{
    return submitting_task() && audio->ring && os_application_live() == 1;
}

int ss_i2s_capture_start(const struct ss_audio_format *f, uint32_t periods)
{
    return ss_i2s_capture_start_sized(f, periods, OS_AUDIO_CAPTURE_PERIOD_BYTES);
}

int ss_i2s_capture_start_sized(const struct ss_audio_format *f, uint32_t periods, uint32_t period_bytes)
{
    if (os_application_live() != 1 || !os_i2s_frame_bytes(f) ||
        !periods || period_bytes > OS_AUDIO_CAPTURE_PERIOD_BYTES) return -1;
    struct os_audio_stream_config config = {
        .format = stream_format(f), .period_bytes = period_bytes, .periods = periods,
    };
    struct a733_i2s_plan plan;
    if (!prepare_client(&config, &plan)) return -1;
    config.buffer_bytes = os_audio_stream_buffer_bytes((size_t)period_bytes * periods, periods);
    void *base;
    if (!config.buffer_bytes || os_memory_held_acquire(config.buffer_bytes, SS_MEMORY_READ, &base) != SS_MEMORY_OK)
        return -1;
    config.buffer = base;
    if (!can_reconfigure() || !configure_client(&config, &plan)) {
        (void)os_memory_held_release(base);
        return -1;
    }
    atomic_store_explicit(&audio->waiter, xTaskGetCurrentTaskHandle(), memory_order_relaxed);
    if (os_audio_stream_start() == 1) return 1;
    /* A fault after submission retains the binding until owner teardown. */
    if (!os_audio_failed()) (void)ss_i2s_capture_stop();
    return -1;
}

int ss_i2s_capture_read(struct ss_i2s_period *out)
{
    if (!out || !capture_owner() || os_audio_quiesce_requested() ||
        atomic_load_explicit(&audio->halted, memory_order_relaxed) ==
        atomic_load_explicit(&audio->requested, memory_order_relaxed)) return -1;
    struct os_audio_period p;
    const int rc = os_audio_stream_read(&p);
    if (rc != 1) return rc;
    *out = (struct ss_i2s_period){
        .data = p.data, .bytes = p.bytes, .frames = p.frames,
        .sequence = p.first_frame / p.frames, .first_frame = p.first_frame,
        .lost_frames = p.first_frame - audio->next_frame,
        .observed_before_us = p.observed_before_us, .observed_after_us = p.observed_after_us,
    };
    audio->next_frame = p.first_frame + p.frames;
    return 1;
}

int ss_i2s_capture_release(void)
{
    return capture_owner() ? os_audio_stream_release() : -1;
}

int ss_i2s_capture_stop(void)
{
    if (!capture_owner() || os_audio_quiesce_requested()) return -1;
    const int stopped = os_audio_stream_stop();
    if (stopped != 1) return stopped;
    if (audio->read != atomic_load_explicit(&audio->released, memory_order_relaxed)) return 0;
    if (os_memory_held_release(audio->client.buffer) != SS_MEMORY_OK) return -1;
    audio->client.buffer = NULL;
    audio->ring = NULL;
    atomic_store_explicit(&audio->waiter, NULL, memory_order_relaxed);
    return 1;
}
