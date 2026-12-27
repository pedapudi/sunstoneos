/* Native bounded worker. Published register and protocol references are pinned
 * in docs/radio-transport.md; no Linux driver code or allocation is used. */
#define AIC8800_SITE_FILE 4u
#include "aic8800_sdio_transport.h"
#include "aic8800_wire.h"
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
#endif
#include "a733_radio_profile.h"
#include "aic8800_firmware.h"
#include "aic8800_runtime.h"
#include "aic8800_wifi.h"
#include "aic8800_data.h"
#include "aic8800_security.h"
#include "aic8800_supplicant.h"
#include "a733_range.h"
#include <string.h>
extern void os_log_milestone(const char *) __attribute__((weak));

enum { BLOCK_LO_READ, BLOCK_HI_READ, BLOCK_LO_WRITE, BLOCK_HI_WRITE,
    BLOCK_LO_VERIFY, BLOCK_HI_VERIFY, ENABLE_READ, ENABLE_WRITE, ENABLE_READY,
    PAD_F2, PAD_F1, SETTLE, BYTE_MODE, IRQ_READ, IRQ_WRITE,
    FUNCTION_IRQ_READ, FUNCTION_IRQ_WRITE, CREDIT, TX, RX_STATUS, RX_LENGTH,
    RX, PARSE, RESTORE_PAD, RESTORE_SETTLE, FIRMWARE_STEP, RUNTIME_STEP, PROBE_READ, PROBE_WAKE, PROBE_AWAKE,
    POWER_SLEEP, POWER_WAKE, POWER_AWAKE, SOFT_READ, SOFT_CLEAR,
    SETUP_WAKE, SETUP_AWAKE, HOST_READY, HOST_BYTE_MODE, HOST_WAKE, HOST_AWAKE };
#define SETUP_OPERATION 2u
#define D80_SOFT_INTERRUPT (1u << 7)
#define D80_RX_STATUS_MASK (D80_SOFT_INTERRUPT - 1u)
#define D80_SHORT_COUNT_MASK (AIC8800_D80_RX_FUNCTION_BIT - 1u)
_Static_assert(AIC8800_TRANSPORT_RX_BYTES <= SUNXI_SDIO_MAX_BYTES, "D80 receive fits CMD53");
/* Data flow control, after the vendor's aicwf_sdio_tx_process (aic8800_fdrv/aicwf_sdio.c). Function 1 register 3 counts
 * the chip's free buffers. A data frame needs more than DATA_RESERVE free, which leaves buffers for commands (the
 * vendor's DATA_FLOW_CTRL_THRESH). The vendor spends a reading at once, on one aggregate of at most the count less
 * the reserve, and so does this transport: the data worker packs the frames queued meanwhile (AIC8800_DATA_AGGREGATE),
 * each transfer reads the count immediately before it, and no reading is used again. With one frame per transfer, run
 * 5b2cac21 found the chip freeing its buffers at about 1,000 frames a second while it transmitted at HE-MCS 11. The buffers are shared with frames the chip receives, which take them
 * between readings without the host's knowledge: an aggregate from the access point can take many at once, so a
 * count kept across transfers can overstate the chip's room and overrun it.
 *
 * Frames in the chip wait for the air ahead of any later frame, a ping's reply or a TCP acknowledgement included, so a
 * data frame is also sent only while fewer than AIC8800_FRAME_CAP buffers are in use. The buffers in use come from the
 * chip itself, re-read before each frame: its capacity, the count it reads when the runtime starts and every buffer is
 * free, less the current count. Data frames get no confirmation, so no host-side count could fall as the chip sends
 * them. The difference is at most the host's frames still in the chip, since received frames and the chip's own work
 * take buffers too. A count above the capacity counts as none in use: the largest count ever seen, used as the
 * capacity before run c0eb811d, would stay raised for good by one such reading and hold every later frame. The cap is a count of frames, not air time: the host learns
 * no transmit rate from the chip, and an air estimate at an assumed rate held one frame at a time at a low one.
 *
 * The chip frees a buffer when it has sent the frame over the air, and raises no interrupt for it: the vendor
 * re-reads the register in a delay loop (aicwf_sdio_flow_ctrl), 200 us apart for the first 29 readings, then 2 ms
 * apart up to the 39th, then 10 ms apart. Here a reading that does not let the frame go ends its turn instead, and the
 * transport waits for the card's interrupt or the same back-off, whichever comes first; a frame held at the frame cap
 * waits one bus frame time instead, since the chip has room and the vendor has no such cap. It reads the receive status
 * (register 4) only when the interrupt has come, as the vendor's interrupt handler does, not on every hold: re-reading
 * both one bus frame time apart took 29% of the bus time during the uploads. A received record also ends the
 * wait, because a peer's reply (a TCP acknowledgement, say) follows frames the chip has sent. */
#define DATA_RESERVE 2u
/* The stall probe, after the vendor's host-awake handshake (aicwf_sdio.c aicwf_sdiov3_func_init and aicwf_sdio_wakeup,
 * with CONFIG_SDIO_PWRCTRL as its Makefile sets it). For the D80 the host writes 0x11 to function 1 register 2 to wake
 * the chip and reads register 2 until bit 0 clears, at most 50 reads 200 us apart; register 1 bit 4 then shows the
 * chip awake. This transport never wrote either. When a data frame has waited for buffers (at the reserve or the
 * frame cap) for AIC8800_PROBE_AFTER_MS, whether or not frames arrive meanwhile (runs c0eb811d and be2bdf89 held
 * frames at the cap for tens of seconds without the probe, which then also required silence), the transport reads registers 1 to 4, makes the wake request, reads
 * them again, and then asks the firmware for its version: an answer shows the firmware alive. It runs once. A frame
 * still held when its deadline passes after the probe fails the transport, so that the failure shutdown returns the
 * record with the probe's readings. */
#define WAKE_READS 50u
/* Power control, as the vendor's Wi-Fi driver runs it for the D80 once its firmware runs (aicwf_sdio.c
 * aicwf_sdio_pwr_stctl, aicwf_sdio_wakeup and aicwf_sdio_sleep_allow, CONFIG_SDIO_PWRCTRL). The host starts with the
 * chip allowed to sleep. Before a transfer to the chip, and after handling received frames, a host that let the chip
 * sleep writes 0x11 to function 1 register 2 and reads register 2 until bit 0 clears, at most WAKE_READS reads
 * WAKE_GAP_US apart; it counts as awake after that either way, as the vendor's does. Every bus transfer restarts a
 * POWER_IDLE_MS timer; when it runs out with nothing to send, no command or EAPOL frame awaiting its confirmation and
 * no received record unread, the host writes 0x02 to register 2 and lets the chip sleep. Each is an owner timer or a
 * bounded wait between register reads, never a spin. */
#define POWER_IDLE_MS 30u
#define WAKE_GAP_US 200u
/* Before the first message to the chip, as the vendor's firmware loader wakes it (aicsdio.c aicwf_sdio_wakeup): write
 * 0x11 to function 1 register 2, then read register 1 until bit 4 (awake) is set, at most SETUP_READS reads
 * WAKE_GAP_US apart; write again after REWRITE_GAP_US, at most SETUP_WRITES times, about 42 ms in all, then carry on
 * either way. Once the runtime runs and any binding the firmware asked for is confirmed, as the loader ends
 * (aic_bsp_8800d80.c aicwifi_init: binding verify, then register 2 = 4) and the Wi-Fi driver's probe begins
 * (aicwf_sdio.c aicwf_sdiov3_func_init): write 4 to register 2, 1 to register 7 (no byte mode), 0x11 to register 2,
 * wait HOST_SETTLE_MS, and read register 1. Only then may the Wi-Fi worker start, and the chip counts as asleep until
 * the first transfer wakes it (aicwf_sdio.c, state SDIO_SLEEP_ST after the probe). */
#define SETUP_READS 10u
#define SETUP_WRITES 20u
#define REWRITE_GAP_US 100u
#define HOST_SETTLE_MS 5u
static uint64_t us_ticks(const struct aic8800_sdio_transport *t, unsigned us)
{ return ((uint64_t)us * t->config.ticks_per_ms + 999u) / 1000u; }
/* The runtime's start sequence is due: the runtime receives with no binding outstanding. */
static int host_ready_due(const struct aic8800_sdio_transport *t)
{
    return t->power.starting && t->runtime && t->runtime->state == AIC8800_RUNTIME_RECEIVING &&
        (!t->runtime->binding_seen || t->runtime->binding_confirmed);
}
static int power_quiet(const struct aic8800_sdio_transport *t)
{
    return t->state == AIC8800_TRANSPORT_RUNTIME && !t->power.starting && t->runtime && t->runtime->state == AIC8800_RUNTIME_RECEIVING &&
        !t->rx_paused && !t->pending && t->cursor == t->rx_bytes &&
        !(t->data && (t->data->state == AIC8800_DATA_REQUEST || t->data->state == AIC8800_DATA_WAITING)) &&
        !(t->wifi && (t->wifi->state == AIC8800_WIFI_PREPARING || t->wifi->state == AIC8800_WIFI_REQUEST ||
                      t->wifi->state == AIC8800_WIFI_WAITING)) &&
        !(t->security && (t->security->state == AIC8800_SECURITY_REQUEST || t->security->state == AIC8800_SECURITY_WAITING));
}
/* When the awake host lets the chip sleep, or 0 while it sleeps or before the runtime. */
static uint64_t power_sleep_at(const struct aic8800_sdio_transport *t)
{
    if (t->state != AIC8800_TRANSPORT_RUNTIME || t->power.asleep) return 0;
    const uint64_t idle = (uint64_t)POWER_IDLE_MS * t->config.ticks_per_ms;
    return t->power.active_at > UINT64_MAX - idle ? UINT64_MAX : t->power.active_at + idle;
}
static int power_sleep_due(const struct aic8800_sdio_transport *t, uint64_t now)
{ const uint64_t at = power_sleep_at(t); return at && now >= at && power_quiet(t); }
/* A full data frame's transfer: 1,536 bytes over the four data lines the host runs (sunxi_sdio.h). */
static uint64_t frame_ticks(const struct aic8800_sdio_transport *t)
{
    const uint64_t hz=t->card->host->card_hz?t->card->host->card_hz:1u;
    return (UINT64_C(1536)*8u*1000u*t->config.ticks_per_ms+4u*hz-1u)/(4u*hz);
}
/* A held data frame has gone to the bus or been dropped: the longest hold so far. */
static void hold_end(struct aic8800_sdio_transport *t,uint64_t now)
{
    if(t->flow.hold_since&&now-t->flow.hold_since>t->flow.hold_max)t->flow.hold_max=now-t->flow.hold_since;
    t->flow.hold_since=0;t->flow.hold_polls=0;
}
/* The configured command timeout covers this many bytes; a larger aggregate,
 * a read or a packed write of data frames, gets one timeout per started unit. */
#define RX_TIMEOUT_BYTES 4096u
static int independent(const struct aic8800_sdio_transport *t, const void *p, size_t n)
{
    if (!a733_span_excl(p, n)) return 0;
    const struct { const void *base; size_t size; } spans[] = {
        { t, sizeof(*t) }, { t->card, sizeof(*t->card) }, { t->card->host, sizeof(*t->card->host) },
        { t->security, sizeof(*t->security) }, { t->supplicant, sizeof(*t->supplicant) },
        { t->data, sizeof(*t->data) }, { t->wifi, sizeof(*t->wifi) },
        { t->runtime, sizeof(*t->runtime) }, { t->firmware, sizeof(*t->firmware) }
    };
    for (unsigned i = 0; i < sizeof(spans) / sizeof(spans[0]); ++i)
        if (spans[i].base && a733_extents_overlap_prechecked((uintptr_t)spans[i].base, spans[i].size, (uintptr_t)p, n))
            return 0;
    if (t->firmware)
        for (unsigned i = 0; i < AIC8800_FIRMWARE_BLOBS; ++i)
            if (a733_extents_overlap_prechecked((uintptr_t)t->firmware->config.blobs[i].data,
                                                t->firmware->config.blobs[i].bytes, (uintptr_t)p, n)) return 0;
    return 1;
}
static void fail_at(struct aic8800_sdio_transport *t, enum aic8800_transport_error e, unsigned site)
{
    if (t->state == AIC8800_TRANSPORT_FAULT) return;
    t->error = e; t->state = AIC8800_TRANSPORT_FAULT; t->fail_site = (uint16_t)site;
    if(t->security) aic8800_security_stop(t->security,t);
#ifdef SUNSTONE_AIC8800_RSN
    if(t->supplicant) aic8800_supplicant_stop(t->supplicant);
#endif
    if (t->data) aic8800_data_stop(t->data, t,
        e == AIC8800_TRANSPORT_TIMEOUT ? AIC8800_DATA_TIME_ERROR : AIC8800_DATA_TRANSPORT_ERROR);
    if (t->wifi) aic8800_wifi_stop(t->wifi, t,
        e == AIC8800_TRANSPORT_TIMEOUT ? AIC8800_WIFI_TIME_ERROR : AIC8800_WIFI_TRANSPORT_ERROR);
    if (t->runtime) aic8800_runtime_stop(t->runtime, t,
        e == AIC8800_TRANSPORT_TIMEOUT ? AIC8800_RUNTIME_TIME_ERROR : AIC8800_RUNTIME_TRANSPORT_ERROR);
    if (t->firmware) aic8800_firmware_stop(t->firmware, t,
        e == AIC8800_TRANSPORT_TIMEOUT ? AIC8800_FW_TIME_ERROR : AIC8800_FW_TRANSPORT_ERROR);
    sunxi_sdio_stop(t->card->host, e == AIC8800_TRANSPORT_TIMEOUT ?
                    SUNXI_SDIO_TIMEOUT : SUNXI_SDIO_CARD_ERROR);
    t->last_result = t->card->host->result;
}
#define fail(t, e) fail_at((t), (e), AIC8800_SITE)
static int observe_at(struct aic8800_sdio_transport *t, uint64_t now)
{
    if (!a733_monotonic_advance(now, &t->card->host->last_now)) {
        fail(t, AIC8800_TRANSPORT_HOST_ERROR); return 0;
    }
    if (now >= t->deadline || (t->enable_deadline && now >= t->enable_deadline)) {
        fail(t, AIC8800_TRANSPORT_TIMEOUT); return 0;
    }
    if (t->runtime) {
        aic8800_runtime_observe(t->runtime, t, now);
        if (t->runtime->state == AIC8800_RUNTIME_FAULT) {
            fail(t, AIC8800_TRANSPORT_RUNTIME_ERROR); return 0;
        }
    }
    if (t->wifi) {
        aic8800_wifi_observe(t->wifi, t, now);
        if (t->wifi->state == AIC8800_WIFI_FAULT) { fail(t, AIC8800_TRANSPORT_WIFI_ERROR); return 0; }
    }
    if (t->data) {
        /* A data frame that waited past its deadline for the chip's buffers is dropped alone; the transport stays up. */
        if (!t->data_tx && aic8800_data_expire(t->data, t, now)) {
            /* A frame held for buffers for its whole deadline while the chip delivered nothing, or after the stall
             * probe: if the firmware answered MM_GET_STA_INFO_REQ during this hold, the SDIO chip is alive and only
             * the wireless data path stalled, so signal recoverable link loss; otherwise the chip has wedged and fails. */
            const int wedged = t->flow.hold_since && !(t->wifi &&
                (t->wifi->associated_scan || t->wifi->off_channel)) &&
                (!t->flow.rx_since_hold || t->probe.stage == 4u);
            const int recoverable = wedged && t->probe.hold_answered;
            ++t->flow.expired; hold_end(t, now);
            if (recoverable) {
                t->data_link_lost = 1;
                t->probe.stage = 0; t->probe.flags = 0;
                t->data->frames_expired += t->data->frames; t->data->frames = 0;
                t->data->state = AIC8800_DATA_IDLE;
            } else if (wedged) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); return 0; }
        }
        aic8800_data_observe(t->data, t, now);
        if (t->data->state == AIC8800_DATA_FAULT) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); return 0; }
    }
    if (t->security) {
        aic8800_security_observe(t->security, t, now);
        if (t->security->state == AIC8800_SECURITY_FAULT) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); return 0; }
    }
#ifdef SUNSTONE_AIC8800_RSN
    if (t->supplicant) {
        aic8800_supplicant_observe(t->supplicant, now);
        if (t->supplicant->state == AIC8800_SUPPLICANT_FAULT) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); return 0; }
    }
#endif
    return 1;
}
static int observe(struct aic8800_sdio_transport *t, uint64_t *now)
{
    A733_PROFILE_BEGIN(began);
    int ok = 0;
    if (!sunxi_sdio_time(t->card->host, now)) fail(t, AIC8800_TRANSPORT_HOST_ERROR);
    else ok = observe_at(t, *now);
    A733_PROFILE_END(A733_PROFILE_OBSERVE, began);
    return ok;
}
/* Why aic8800_transport_init would refuse, by group (zero: it would not). The groups let a failed adoption name its
 * cause in the record: 1 pointers, overlap, initialization and state; 2 the transport config; 3 function count and
 * capabilities; 4 the identity on function 2; 5 function 1's manufacturer; 6 function 1's block size under 512;
 * 7 function 1's enable timeout zero or its tick product overflowing. */
unsigned aic8800_transport_init_refusals(const struct aic8800_sdio_transport *t, const struct sdio_card *c,
                                         const struct aic8800_transport_config *cfg)
{
    unsigned why = 0;
    if (!a733_span_excl(t, sizeof(*t)) || !a733_span_excl(c, sizeof(*c)) || !a733_span_excl(cfg, sizeof(*cfg)) ||
        !a733_span_excl(c->host, sizeof(*c->host)) ||
        a733_extents_overlap_prechecked((uintptr_t)t, sizeof(*t), (uintptr_t)c, sizeof(*c)) ||
        a733_extents_overlap_prechecked((uintptr_t)t, sizeof(*t), (uintptr_t)cfg, sizeof(*cfg)) ||
        a733_extents_overlap_prechecked((uintptr_t)t, sizeof(*t), (uintptr_t)c->host, sizeof(*c->host)) ||
        a733_extents_overlap_prechecked((uintptr_t)c, sizeof(*c), (uintptr_t)cfg, sizeof(*cfg)) ||
        a733_extents_overlap_prechecked((uintptr_t)c->host, sizeof(*c->host), (uintptr_t)cfg, sizeof(*cfg)) ||
        t->initialized || !c->initialized || !c->host->initialized || c->state != SDIO_CARD_READY ||
        c->host->state != SUNXI_SDIO_READY || c->host->entered || c->entered) return 1u;
    if (cfg->variant != AIC8800_TRANSPORT_D80_BOOTSTRAP ||
        (cfg->pad != AIC8800_PAD_KEEP && cfg->pad != AIC8800_PAD_WRITE_80) ||
        !cfg->ticks_per_ms || !cfg->command_timeout || !cfg->poll_interval) why |= 2u;
    if (c->function_count < 2 || !(c->capabilities & 2)) why |= 4u;
    /* The vendor driver matches c8a1:0182 on function 2 (aicsdio.c:213) and then runs all I/O on function 1
     * (aicsdio.c:218, "replace 2 with 1"); the board's function 1 reads c8a1:0082. */
    if (!c->functions[2].has_manufacturer || c->functions[2].manufacturer != 0xc8a1 ||
        c->functions[2].device != 0x0182) why |= 8u;
    if (!c->functions[1].has_manufacturer || c->functions[1].manufacturer != 0xc8a1) why |= 16u;
    if (c->functions[1].max_block_bytes < 512) why |= 32u;
    if (!c->functions[1].enable_timeout_ms ||
        cfg->ticks_per_ms > UINT64_MAX / c->functions[1].enable_timeout_ms) why |= 64u;
    return why;
}
int aic8800_transport_init(struct aic8800_sdio_transport *t, struct sdio_card *c,
                          const struct aic8800_transport_config *cfg)
{
    if (aic8800_transport_init_refusals(t, c, cfg)) return 0;
    memset(t, 0, sizeof(*t));
    t->card = c; t->config = *cfg; t->initialized = 1; return 1;
}
int aic8800_transport_setup(struct aic8800_sdio_transport *t, uint64_t deadline)
{
    if (!t || !t->initialized || t->entered || t->state != AIC8800_TRANSPORT_NEW ||
        t->card->host->state != SUNXI_SDIO_READY || deadline <= t->card->host->last_now) return 0;
    t->deadline = deadline; t->phase = BLOCK_LO_READ; t->state = AIC8800_TRANSPORT_SETUP; return 1;
}
static void encode(struct aic8800_sdio_transport *t)
{
    t->tx_bytes = 512;
    memset(t->tx, 0, t->tx_bytes);
    if (t->expected == SETUP_OPERATION)
        t->codec_result = aic8800_sdio_encode_bootstrap_setup(t->tx, sizeof(t->tx));
    else t->codec_result = aic8800_sdio_encode_identity_read(
        (enum aic8800_identity_register)t->expected, t->tx, sizeof(t->tx));
    if (t->codec_result != AIC8800_CODEC_OK) fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR);
}
int aic8800_transport_read_identity(struct aic8800_sdio_transport *t,
                                  const struct aic8800_identity_admission *a, uint64_t deadline)
{
    if (!t || !t->initialized || t->entered || t->state != AIC8800_TRANSPORT_READY ||
        !independent(t, a, sizeof(*a)) || !a->record || a->address != AIC8800_SDIO_SETUP_ADDRESS || a->value != AIC8800_SDIO_SETUP_VALUE ||
        a->awake != 1 || a->no_outstanding_debug_operations != 1 ||
        t->card->host->state != SUNXI_SDIO_READY || deadline <= t->card->host->last_now) return 0;
    t->admission = *a; t->deadline = deadline; t->wait_until = 0;
    t->expected = SETUP_OPERATION; t->state = AIC8800_TRANSPORT_IDENTITY;
    t->phase = CREDIT; encode(t); return 1;
}
int aic8800_transport_load_firmware(struct aic8800_sdio_transport *t,
                                  struct aic8800_firmware *f, uint64_t deadline)
{
    if (!t || !t->initialized || t->entered || t->state != AIC8800_TRANSPORT_COMPLETE ||
        t->rx_paused || t->pending || t->firmware || t->card->host->state != SUNXI_SDIO_READY ||
        !independent(t, f, sizeof(*f)) || !f->initialized || f->state != AIC8800_FW_NEW ||
        deadline <= t->card->host->last_now) return 0;
    for (unsigned i = 0; i < AIC8800_FIRMWARE_BLOBS; ++i)
        if (!independent(t, f->config.blobs[i].data, f->config.blobs[i].bytes)) return 0;
    uint64_t delay = t->config.ticks_per_ms / 2 + t->config.ticks_per_ms % 2 + 1;
    if (!aic8800_firmware_claim(f, &t->identity, t, t->card->host->last_now, deadline, delay)) return 0;
    t->firmware = f; t->deadline = deadline; t->wait_until = 0;
    t->phase = FIRMWARE_STEP; t->state = AIC8800_TRANSPORT_FIRMWARE; return 1;
}
int aic8800_transport_start_runtime(struct aic8800_sdio_transport *t,
                                  struct aic8800_runtime *r, uint64_t deadline)
{
    if (!t || !t->initialized || t->entered || t->state != AIC8800_TRANSPORT_START_CONFIRMED ||
        t->rx_paused || t->pending || t->runtime || !t->firmware ||
        t->firmware->state != AIC8800_FW_START_CONFIRMED || t->card->host->state != SUNXI_SDIO_READY ||
        !independent(t, r, sizeof(*r)) || !r->initialized || r->state != AIC8800_RUNTIME_NEW ||
        deadline <= t->card->host->last_now) return 0;
    if (!aic8800_runtime_claim(r, t, t->card->host->last_now,
            t->firmware->binding_required ? t->firmware->binding_challenge : NULL)) return 0;
    t->runtime = r; t->deadline = deadline; t->wait_until = 0;
    t->power.starting = 1; t->power.asleep = 0; t->power.active_at = t->card->host->last_now;
    t->phase = RUNTIME_STEP; t->state = AIC8800_TRANSPORT_RUNTIME; return 1;
}
static int data_busy(const struct aic8800_sdio_transport *t)
{ return t->data && (t->data->state == AIC8800_DATA_REQUEST || t->data->state == AIC8800_DATA_WAITING); }
static int runtime_idle(const struct aic8800_sdio_transport *t)
{
    return t && t->initialized && !t->entered && t->state == AIC8800_TRANSPORT_RUNTIME &&
        t->runtime && t->runtime->state == AIC8800_RUNTIME_RECEIVING && !t->power.starting && !t->rx_paused && !t->pending &&
        t->cursor == t->rx_bytes && t->card->host->state == SUNXI_SDIO_READY &&
        (t->phase == RUNTIME_STEP || t->phase == RX_STATUS);
}
int aic8800_transport_attachment_ready(const struct aic8800_sdio_transport *t)
{
    return runtime_idle(t)&&t->data&&t->data->state==AIC8800_DATA_IDLE&&
        !t->data_tx&&!t->security_tx;
}
int aic8800_transport_start_wifi(struct aic8800_sdio_transport *t, struct aic8800_wifi *w, uint64_t deadline)
{
    if (!runtime_idle(t) || t->wifi || !independent(t, w, sizeof(*w)) || !w->initialized ||
        w->state != AIC8800_WIFI_NEW || deadline > t->deadline || deadline <= t->card->host->last_now) return 0;
    uint64_t now; t->entered = 1; int ok = observe(t, &now);
    if (ok) ok = aic8800_wifi_claim(w, t, now, deadline, t->config.ticks_per_ms);
    if (ok) { t->wifi = w; t->phase = RUNTIME_STEP; t->wait_until = 0; }
    t->entered = 0; return ok;
}
static int scan_begin(struct aic8800_sdio_transport *t, uint64_t deadline, uint64_t mask)
{
    if (!runtime_idle(t) || !t->wifi || t->wifi->state != AIC8800_WIFI_READY || deadline > t->deadline) return 0;
    uint64_t now; t->entered = 1; int ok = observe(t, &now);
    if (ok) ok = mask ? aic8800_wifi_scan_channels(t->wifi, t, now, deadline, mask) : aic8800_wifi_scan(t->wifi, t, now, deadline);
    if (ok) { t->phase = RUNTIME_STEP; t->wait_until = 0; }
    t->entered = 0; return ok;
}
int aic8800_transport_permit_initiation(struct aic8800_sdio_transport *t, unsigned channel_index)
{
    if (!runtime_idle(t) || !t->wifi) return 0;
    return aic8800_wifi_permit_initiation(t->wifi, t, channel_index);
}
int aic8800_transport_scan(struct aic8800_sdio_transport *t, uint64_t deadline) { return scan_begin(t, deadline, 0); }
int aic8800_transport_scan_channels(struct aic8800_sdio_transport *t, uint64_t mask, uint64_t deadline)
{ return mask && scan_begin(t, deadline, mask); }
int aic8800_transport_connect(struct aic8800_sdio_transport *t,const struct aic8800_wifi_target *target,uint64_t deadline)
{
    if(!runtime_idle(t)||!t->wifi||(data_busy(t)||t->security)||!independent(t,target,sizeof(*target))||deadline>t->deadline)return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok)ok=aic8800_wifi_connect(t->wifi,t,target,now,deadline);
    if(ok){t->phase=RUNTIME_STEP;t->wait_until=0;}
    t->entered=0;return ok;
}
int aic8800_transport_disconnect(struct aic8800_sdio_transport *t,uint16_t reason,uint64_t deadline)
{
    if(!runtime_idle(t)||!t->wifi||data_busy(t)||deadline>t->deadline)return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok)ok=aic8800_wifi_disconnect(t->wifi,t,reason,now,deadline);
    if(ok){t->phase=RUNTIME_STEP;t->wait_until=0;}
    t->entered=0;return ok;
}
int aic8800_transport_take_scan(struct aic8800_sdio_transport *t, struct aic8800_wifi_scan_summary *out)
{
    /* Completion already owns the summary. Unrelated data transfers can stay in flight. */
    if (!t || !t->initialized || t->entered || t->state != AIC8800_TRANSPORT_RUNTIME ||
        !t->wifi || t->wifi->state != AIC8800_WIFI_SCAN_DONE || !independent(t, out, sizeof(*out))) return 0;
    *out = t->wifi->summary; t->wifi->state = AIC8800_WIFI_READY;
    if(!t->wifi->off_channel)t->wifi->associated_scan=0;
    return 1;
}
int aic8800_transport_start_data(struct aic8800_sdio_transport *t,struct aic8800_data *d)
{
    if(!runtime_idle(t)||!t->wifi||t->wifi->state!=AIC8800_WIFI_READY||t->data||
        !independent(t,d,sizeof(*d))||!d->initialized||d->owner||d->state!=AIC8800_DATA_IDLE)return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok)ok=aic8800_data_claim(d,t,t->wifi,now);
    if(ok)t->data=d;
    t->entered=0;return ok;
}
int aic8800_transport_authorize_open_data(struct aic8800_sdio_transport *t,uint64_t record)
{
    if(!runtime_idle(t)||!t->data)return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok)ok=aic8800_data_authorize_open(t->data,t,record);
    t->entered=0;return ok;
}
int aic8800_transport_send_data(struct aic8800_sdio_transport *t,const uint8_t *p,size_t n,uint64_t deadline)
{ return aic8800_transport_send_data_ahead(t,p,n,0,deadline); }
int aic8800_transport_send_data_ahead(struct aic8800_sdio_transport *t,const uint8_t *p,size_t n,int ahead,uint64_t deadline)
{ return aic8800_transport_send_data_class(t,p,n,ahead,1u,deadline); }
int aic8800_transport_send_data_class(struct aic8800_sdio_transport *t,const uint8_t *p,size_t n,int ahead,unsigned ac,
    uint64_t deadline)
{
    if(!runtime_idle(t)||!t->data||(t->supplicant&&t->supplicant->state!=AIC8800_SUPPLICANT_AUTHORIZED)||
        !independent(t,p,n)||deadline>t->deadline||(t->supplicant&&n>=14&&p[12]==0x88&&p[13]==0x8e))return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok)ok=aic8800_data_send_class(t->data,t,p,n,now,deadline,ahead,ac);
    if(ok){t->phase=RUNTIME_STEP;t->wait_until=0;}
    t->entered=0;return ok;
}
int aic8800_transport_take_data_result(struct aic8800_sdio_transport *t,struct aic8800_data_result *out)
{
    if(!t||!t->initialized||t->entered||t->state!=AIC8800_TRANSPORT_RUNTIME||!t->data||
        t->data->state!=AIC8800_DATA_DONE||(t->supplicant&&t->supplicant->action_active)||!independent(t,out,sizeof(*out)))return 0;
    *out=t->data->result;t->data->state=AIC8800_DATA_IDLE;return 1;
}
#ifdef SUNSTONE_AIC8800_RSN
int aic8800_transport_start_security(struct aic8800_sdio_transport *t,struct aic8800_security *sec,
    struct aic8800_supplicant *s,uint64_t deadline)
{
    if(!runtime_idle(t)||!t->data||t->data->state!=AIC8800_DATA_IDLE||t->security||t->supplicant||
        !independent(t,sec,sizeof(*sec))||!independent(t,s,sizeof(*s))||
        a733_extents_overlap_prechecked((uintptr_t)sec,sizeof(*sec),(uintptr_t)s,sizeof(*s))||!sec->initialized||sec->owner||!s->initialized||s->owner||
        deadline>t->deadline||deadline<=t->card->host->last_now)return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok) {
        ok=aic8800_supplicant_claim(s,t,sec,now,deadline);
        /* A claim that retained either owner is irrevocable even on failure. */
        if(sec->owner==t){t->security=sec;t->supplicant=s;t->data->security=sec;}
        if(!ok&&t->security)fail(t,AIC8800_TRANSPORT_DATA_ERROR);
        if(ok){t->phase=RUNTIME_STEP;t->wait_until=0;}
        /* The frame that came before this attachment goes to the supplicant as if it had just arrived. */
        if(ok&&t->early_bytes){
            const struct aic8800_data_frame early={.generation=t->early_generation,.ethernet=t->early_eapol,
                .bytes=t->early_bytes,.eapol=1,.encrypted=t->early_encrypted};
            if(early.generation==s->generation&&aic8800_supplicant_receive(s,&early,now)&&os_log_milestone)
                os_log_milestone("Wi-Fi early EAPOL replayed");
            /* As the live path does: a supplicant fault after the irrevocable claim fails the transport. */
            if(s->state==AIC8800_SUPPLICANT_FAULT){ok=0;fail(t,AIC8800_TRANSPORT_DATA_ERROR);}
        }
        t->early_bytes=0;
    }
    t->entered=0;return ok;
}
int aic8800_transport_retire_security(struct aic8800_sdio_transport *t,uint64_t deadline)
{
    if(!runtime_idle(t)||!t->supplicant)return 0;
    uint64_t now;t->entered=1;int ok=observe(t,&now);
    if(ok)ok=aic8800_supplicant_retire(t->supplicant,now,deadline);
    if(ok){t->phase=RUNTIME_STEP;t->wait_until=0;}t->entered=0;return ok;
}
int aic8800_transport_finish_security(struct aic8800_sdio_transport *t)
{
    if(!runtime_idle(t)||!t->supplicant||t->supplicant->state!=AIC8800_SUPPLICANT_RETIRED||
        !t->security||!t->security->retired||t->data->state!=AIC8800_DATA_IDLE)return 0;
    t->data->security=0;t->security=0;t->supplicant=0;return 1;
}
#endif
static int cmd52(struct aic8800_sdio_transport *t, unsigned fn, uint32_t addr, int write, uint8_t value,
                 struct sunxi_sdio_request *r)
{
    return sdio_card_cmd52(t->card, fn, addr, write, 0, value, r);
}
#ifdef SUNSTONE_AIC8800_RSN
static int event_actions(const struct aic8800_sdio_transport *t)
{
    const struct aic8800_supplicant *s=t->supplicant;
    if(!s||s->state==AIC8800_SUPPLICANT_FAULT||s->state==AIC8800_SUPPLICANT_RETIRED)return 0;
    if(s->state==AIC8800_SUPPLICANT_RETIRING)
        return t->security&&(t->security->state==AIC8800_SECURITY_IDLE||t->security->state==AIC8800_SECURITY_DONE);
    if(s->state==AIC8800_SUPPLICANT_FAILED){
        /* Draining a failed handshake (aic8800_supplicant_step): a held confirmation, or queued work to drop. */
        if(s->action_active)return s->actions[s->head].kind==AIC8800_SUPPLICANT_EAPOL?
            t->data&&(t->data->state==AIC8800_DATA_DONE||t->data->state==AIC8800_DATA_IDLE):
            t->security&&t->security->state==AIC8800_SECURITY_DONE;
        if(s->port_pending)return t->security&&t->security->state==AIC8800_SECURITY_DONE;
        return s->count||s->deferred_bytes;
    }
    if(s->count){
        if(!s->action_active)return 1;
        return s->actions[s->head].kind==AIC8800_SUPPLICANT_EAPOL?
            t->data&&t->data->state==AIC8800_DATA_DONE:
            t->security&&t->security->state==AIC8800_SECURITY_DONE;
    }
    if(s->completed&&s->state==AIC8800_SUPPLICANT_HANDSHAKE)
        return !s->port_pending||(t->security&&t->security->state==AIC8800_SECURITY_DONE);
    return s->deferred_bytes&&t->data&&t->data->state==AIC8800_DATA_IDLE;
}
static int event_timers(struct aic8800_sdio_transport *t,uint64_t now)
{
    struct aic8800_supplicant *s=t->supplicant;
    if(!s||(s->state!=AIC8800_SUPPLICANT_HANDSHAKE&&s->state!=AIC8800_SUPPLICANT_AUTHORIZED))return 0;
    unsigned due=0;
    for(unsigned i=0;i<AIC8800_SUPPLICANT_TIMERS;++i)
        if(s->timers[i].handler&&s->timers[i].due<=now){due=1;break;}
    if(!due)return 0;
    /* observe already authenticates this serialized generation and time.
     * A callback only publishes supplicant work; the transport still owns
     * admission of its next command and every borrowed receive buffer. */
    if(!aic8800_supplicant_os_enter(s)){fail(t,AIC8800_TRANSPORT_DATA_ERROR);return 0;}
    int fired=aic8800_supplicant_os_timer(s);aic8800_supplicant_os_leave(s);
    if(s->state==AIC8800_SUPPLICANT_FAULT)fail(t,AIC8800_TRANSPORT_DATA_ERROR);
    return fired;
}
#endif
static int data_can_send(const struct aic8800_sdio_transport *t,uint64_t now)
{
    return t->data&&t->data->state==AIC8800_DATA_REQUEST&&t->wifi&&!t->wifi->off_channel&&
        !aic8800_wifi_waiting_for_confirmation(t->wifi)&&
        !(t->security&&t->security->state==AIC8800_SECURITY_WAITING)&&
        (t->credit_until<=now||aic8800_data_ahead(t->data));
}
static int admit(struct aic8800_sdio_transport *t, uint64_t now)
{
    struct sunxi_sdio_request r = {0};
    uint64_t deadline;
    /* The card has raised its interrupt since a status read found nothing and the transport waited for it. */
    const int announced=t->irq_wait&&t->card->host->sdio_pending;
    if(announced){t->irq_wait=0;t->wait_until=0;}
    if (now < t->wait_until) return 1;
    if(t->phase==RX_STATUS&&t->irq_wait&&data_can_send(t,now))t->phase=RUNTIME_STEP;
#ifdef SUNSTONE_AIC8800_RSN
    if(t->card->host->events&&t->runtime&&t->phase==RX_STATUS&&event_actions(t))t->phase=RUNTIME_STEP;
#endif
    if ((t->phase == RX_STATUS || t->phase == RUNTIME_STEP) && power_sleep_due(t, now)) t->phase = POWER_SLEEP;
    uint64_t timeout = t->config.command_timeout;
    if (t->phase == RX || (t->phase == TX && t->data_tx)) {
        const size_t bytes = t->phase == RX ? t->rx_bytes : t->tx_bytes;
        uint64_t units = (bytes + RX_TIMEOUT_BYTES - 1) / RX_TIMEOUT_BYTES;
        if (timeout > UINT64_MAX / units) return 0;
        timeout *= units;
    }
    if (!a733_deadline_after(now, timeout, &deadline)) return 0;
    if (deadline > t->deadline) deadline = t->deadline;
    if (t->enable_deadline && deadline > t->enable_deadline) deadline = t->enable_deadline;
    int ok;
    switch (t->phase) {
    case BLOCK_LO_READ: case BLOCK_LO_VERIFY: ok = cmd52(t, 0, 0x110, 0, 0, &r); break;
    case BLOCK_HI_READ: case BLOCK_HI_VERIFY: ok = cmd52(t, 0, 0x111, 0, 0, &r); break;
    case BLOCK_LO_WRITE: ok = cmd52(t, 0, 0x110, 1, 0, &r); break;
    case BLOCK_HI_WRITE: ok = cmd52(t, 0, 0x111, 1, 2, &r); break;
    case ENABLE_READ: ok = cmd52(t, 0, 2, 0, 0, &r); break;
    case ENABLE_WRITE: ok = cmd52(t, 0, 2, 1, t->prior_enable | 2, &r); break;
    case ENABLE_READY: ok = cmd52(t, 0, 3, 0, 0, &r); break;
    case PAD_F2: ok = cmd52(t, 0, 0xf2, 1, 0x7f, &r); break;
    case PAD_F1: ok = cmd52(t, 0, 0xf1, 1, 0x80, &r); break;
    case SETTLE: t->phase = BYTE_MODE; return 1;
    case RESTORE_PAD: ok = cmd52(t, 0, 0xf1, 1, 0, &r); break;
    case RESTORE_SETTLE: t->expected = 0; t->phase = CREDIT; encode(t); return 1;
    case BYTE_MODE: ok = cmd52(t, 1, 7, 1, 1, &r); break;
    case IRQ_READ: ok = cmd52(t, 0, 4, 0, 0, &r); break;
    case IRQ_WRITE: ok = cmd52(t, 0, 4, 1, t->prior_irq | 7, &r); break;
    case FUNCTION_IRQ_READ: ok = cmd52(t, 1, 0, 0, 0, &r); break;
    case FUNCTION_IRQ_WRITE: ok = cmd52(t, 1, 0, 1, t->prior_function_irq | 7, &r); break;
    case FIRMWARE_STEP:
        aic8800_firmware_step(t->firmware, t, now);
        if (t->firmware->state == AIC8800_FW_FAULT) { fail(t, AIC8800_TRANSPORT_FIRMWARE_ERROR); return 1; }
        if (t->firmware->state == AIC8800_FW_REQUEST) {
            t->tx_bytes = t->firmware->request_bytes;
            if (!t->tx_bytes || t->tx_bytes > sizeof(t->tx) || t->tx_bytes % 512) return 0;
            memcpy(t->tx, t->firmware->request, t->tx_bytes);
            t->phase = CREDIT;
        }
        return 1;
    case RUNTIME_STEP:
        if (host_ready_due(t)) { t->phase = HOST_READY; return 1; }
        if (t->power.asleep && t->power.received) {
            t->power.received = 0; t->power.resume = RUNTIME_STEP; t->power.reads = 0; t->phase = POWER_WAKE; return 1; }
        /* Management confirmation serializes the command lane. An acknowledged survey can run beside data. */
        if (t->wifi && aic8800_wifi_waiting_for_confirmation(t->wifi)) { t->phase = RX_STATUS; return 1; }
#ifdef SUNSTONE_AIC8800_RSN
        if(t->supplicant) {
            /* The supplicant's key and port commands share the command lane with the Wi-Fi worker's. A Wi-Fi command
             * about to go (a scan requested between two polls) goes first: the security worker refuses a command while
             * the lane is taken, and the supplicant stops on a refusal. Its queued work waits for the confirmation. */
            if(!aic8800_wifi_command_pending(t->wifi)) {
                aic8800_supplicant_step(t->supplicant,now);
                if(t->supplicant->state==AIC8800_SUPPLICANT_FAULT) {fail(t,AIC8800_TRANSPORT_DATA_ERROR);return 1;}
            }
            if(t->security->state==AIC8800_SECURITY_WAITING){t->phase=RX_STATUS;return 1;}
        }
#endif
        aic8800_runtime_step(t->runtime, t, now);
        if (t->runtime->state == AIC8800_RUNTIME_FAULT) { fail(t, AIC8800_TRANSPORT_RUNTIME_ERROR); return 1; }
        if (t->runtime->state == AIC8800_RUNTIME_REQUEST) {
            t->tx_bytes = sizeof(t->runtime->request);
            memcpy(t->tx, t->runtime->request, t->tx_bytes);
            t->phase = CREDIT;
        } else if (t->runtime->state == AIC8800_RUNTIME_RECEIVING && t->wifi) {
            aic8800_wifi_step(t->wifi, t, now);
            if (t->wifi->state == AIC8800_WIFI_FAULT) { fail(t, AIC8800_TRANSPORT_WIFI_ERROR); return 1; }
            if (t->wifi->state == AIC8800_WIFI_REQUEST) {
                t->tx_bytes = sizeof(t->wifi->request);
                memcpy(t->tx, t->wifi->request, t->tx_bytes);
                t->phase = CREDIT;
            } else if(t->security && t->security->state == AIC8800_SECURITY_REQUEST) {
                t->tx_bytes=sizeof(t->security->request);
                memcpy(t->tx,t->security->request,t->tx_bytes);
                t->security_tx=1;t->phase=CREDIT;
            } else if(announced) {
                /* A read goes before a write when the card has announced records: they hold buffers that the next
                 * credit reading would count as taken, and its frames (a peer's acknowledgements among them) need not
                 * wait behind an aggregate. Only an interrupt the transport was waiting for counts, so neither a
                 * stream of received aggregates nor an interrupt the card holds raised keeps queued frames back; the
                 * status read after each write finds those. */
                t->phase = RX_STATUS;
            } else if(data_can_send(t,now)) {
                /* The reading decides how many of the packed frames go (CREDIT); the data worker then lends
                 * them, and its request stays unchanged until aic8800_data_sent, so CMD53 borrows it directly
                 * instead of copying it into tx. */
                t->tx_bytes=0;t->data_tx=1;t->phase=CREDIT;
            } else if(!t->irq_wait)t->phase = RX_STATUS;
        } else if (t->runtime->state != AIC8800_RUNTIME_VERIFYING&&!t->irq_wait) t->phase = RX_STATUS;
        if (t->phase == CREDIT && t->power.asleep) { t->power.resume = CREDIT; t->power.reads = 0; t->phase = POWER_WAKE; }
        return 1;
    case CREDIT: ok = cmd52(t, 1, 3, 0, 0, &r); break;
    case RX_STATUS:
        if(t->irq_wait)return 1;
        /* Acknowledge the controller's SDIO latch before reading the status,
         * as the reference does (sunxi-mmc.c sunxi_mmc_irq clears RINT before
         * the function handler reads it). A card interrupt raised after this
         * read then stays latched; acknowledging after an empty read would
         * clear one raised between the two, and the latch does not set again
         * while the card holds its interrupt. */
        t->rx_status_flags=(uint8_t)((t->card->host->sdio_pending?1u:0u)|(t->unlatched_read?2u:0u));
        if(t->card->host->events&&!sunxi_sdio_ack_irq(t->card->host))return 0;
        ok = cmd52(t, 1, 4, 0, 0, &r); break;
    case RX_LENGTH: ok = cmd52(t, 1, 5, 0, 0, &r); break;
    case PROBE_READ: ok = cmd52(t, 1, 1u + t->probe.index, 0, 0, &r); break;
    case PROBE_WAKE: ok = cmd52(t, 1, 2, 1, 0x11, &r); break;
    case PROBE_AWAKE: ok = cmd52(t, 1, 2, 0, 0, &r); break;
    case POWER_SLEEP: ok = cmd52(t, 1, 2, 1, 0x02, &r); break;
    case POWER_WAKE: ok = cmd52(t, 1, 2, 1, 0x11, &r); break;
    case POWER_AWAKE: ok = cmd52(t, 1, 2, 0, 0, &r); break;
    case SOFT_READ: ok = cmd52(t, 1, 1, 0, 0, &r); break;
    case SOFT_CLEAR: ok = cmd52(t, 1, 1, 1, t->soft_pending, &r); break;
    case SETUP_WAKE: case HOST_WAKE: ok = cmd52(t, 1, 2, 1, 0x11, &r); break;
    case SETUP_AWAKE: case HOST_AWAKE: ok = cmd52(t, 1, 1, 0, 0, &r); break;
    case HOST_READY: ok = cmd52(t, 1, 2, 1, 4, &r); break;
    case HOST_BYTE_MODE: ok = cmd52(t, 1, 7, 1, 1, &r); break;
    case TX:
        if(t->data_tx)t->trace_tx_flags|=4u;
        else {
            t->trace_tx_id=(uint16_t)(t->tx[8]|(unsigned)t->tx[9]<<8);t->trace_tx_flags=1u;t->trace_rx_records=0;
            t->trace_rx_last_id=0;memset(t->trace_rx_kind,0,sizeof(t->trace_rx_kind));t->trace_rx_aggregates=0;
            t->trace_status_reads=0;t->trace_tx_at=0;t->trace_parse_wifi=t->trace_parse_phase=0;
        }
        ok = sdio_card_cmd53(t->card, 1, 0x10, 1, 0, 512, t->data_tx ? t->data->request : t->tx,
                     t->tx_bytes, &r);
        radio_timeline_log(t->timeline,RADIO_TL_TX_START,t->data_tx?t->data->lent:0u,
            (unsigned)((t->data_tx?t->data->request_bytes:t->tx_bytes)/4u)); break;
    case RX: radio_timeline_log(t->timeline,RADIO_TL_RX_READ,
            (unsigned)((t->rx_bytes+AIC8800_D80_BLOCK_BYTES-1u)/AIC8800_D80_BLOCK_BYTES),
            (unsigned)(t->rx_bytes/4u));
#ifdef SUNSTONE_RADIO_CEILING
        if (t->data) aic8800_ceiling_read_started(t->data->ceiling, (uint32_t)t->rx_bytes);
#endif
        ok = sdio_card_cmd53(t->card, 1, 0x0f, 0, 0,
                     t->rx_bytes > AIC8800_D80_BLOCK_BYTES ? AIC8800_D80_BLOCK_BYTES : 0,
                     t->rx, t->rx_bytes, &r); break;
    default: return 0;
    }
    if (!ok) return 0;
    A733_PROFILE_BEGIN(submit);
    if (!sunxi_sdio_submit(t->card->host, &r, deadline)) return 0;
    A733_PROFILE_END(A733_PROFILE_SUBMIT, submit);
    if (r.command == 53 && (r.argument >> 31)) A733_PROFILE_ISSUED(A733_PROFILE_CMD53_WRITE);
    else if (r.command == 52) A733_PROFILE_ISSUED(A733_PROFILE_CMD52);
    else if (r.command == 53) A733_PROFILE_ISSUED(A733_PROFILE_CMD53_READ);
    t->pending = 1; return 1;
}
static void advanced(struct aic8800_sdio_transport *t)
{ if (t->progress != UINT64_MAX) ++t->progress; }
static void delay(struct aic8800_sdio_transport *t, uint64_t now, uint64_t ticks)
{
    if (!a733_deadline_after(now, ticks, &t->wait_until)) fail(t, AIC8800_TRANSPORT_TIMEOUT);
}
static void settle(struct aic8800_sdio_transport *t,uint64_t now)
{
    /* One caller-clock tick covers a floor-rounded origin. Native owners use
     * microseconds; coarse providers retain this conservative extra tick. */
    if(t->config.ticks_per_ms==UINT64_MAX){fail(t,AIC8800_TRANSPORT_TIMEOUT);return;}
    delay(t,now,t->config.ticks_per_ms+1);
}
static void rx_size(struct aic8800_sdio_transport *t, size_t bytes)
{
    t->rx_bytes = bytes; t->cursor = 0;
    if (!bytes || bytes > sizeof(t->rx) || (bytes & 3) ||
        (bytes > AIC8800_D80_BLOCK_BYTES && bytes % AIC8800_D80_BLOCK_BYTES)) {
        fail(t, AIC8800_TRANSPORT_RX_BOUNDS); return;
    }
    t->phase = RX;
}
static void trace_count(uint8_t *v){if(*v!=UINT8_MAX)++*v;}
/* One receive record decoded or retired since the last command write: its transport type, and a command response's id. */
static void trace_record(struct aic8800_sdio_transport *t, uint8_t type, int has_message, uint16_t id)
{
    if(t->trace_rx_records!=UINT16_MAX)++t->trace_rx_records;
    type&=0x7f;
    trace_count(&t->trace_rx_kind[type==0x11?0:!(type&0x10)?1:type==0x12?2:3]);
    if(type==0x11&&has_message)t->trace_rx_last_id=id;
}
/* The time from the last command write's completion to its confirmation, kept when it is the slowest so far: management
 * (calibration among them) and security commands alike. */
static void slow_confirmation(struct aic8800_sdio_transport *t, uint64_t now)
{
    if (!(t->trace_tx_flags & 2u) || now < t->trace_tx_at || !t->config.ticks_per_ms) return;
    uint64_t ms = (now - t->trace_tx_at) / t->config.ticks_per_ms; if (ms > 65535u) ms = 65535u;
    if (!t->trace_slow_id || ms > t->trace_slow_ms) { t->trace_slow_id = t->trace_tx_id; t->trace_slow_ms = (uint16_t)ms; }
}
/* A receive status (function 1 register 4): nothing waiting, or the blocks or byte length of the next read. */
static void rx_status(struct aic8800_sdio_transport *t, uint64_t now, uint8_t value)
{
    /* The soft interrupt was acknowledged separately. Bit 7 carries no
     * length and would make every function-1 report select the short count. */
    unsigned count = value & D80_RX_STATUS_MASK;
    t->rx_idle = count == 0;
    if (t->rx_idle) {
        /* The latch was acknowledged before this read; a fresh latch seen since
         * re-reads immediately, while a latch already set before the read keeps
         * the declared protocol cadence instead of spinning. */
        if(t->card->host->events)t->irq_wait=!t->card->host->sdio_pending;
        if(!t->irq_wait&&(!t->card->host->events||(t->rx_status_flags&1u)))delay(t, now, t->config.poll_interval);
        else t->wait_until=0;
        t->phase = t->runtime ? RUNTIME_STEP : RX_STATUS;
        return;
    }
    const unsigned channel_code = count | AIC8800_D80_RX_FUNCTION_BIT;
    if (count == AIC8800_D80_RX_BYTE_MODE || channel_code == D80_RX_STATUS_MASK) {
        t->phase = RX_LENGTH;
        return;
    }
    if (channel_code > AIC8800_D80_RX_BYTE_MODE) count &= D80_SHORT_COUNT_MASK;
    rx_size(t, count * AIC8800_D80_BLOCK_BYTES);
}
static void completed(struct aic8800_sdio_transport *t, uint64_t now)
{
    uint8_t value = (uint8_t)t->last_result.response;
    switch (t->phase) {
    case BLOCK_LO_READ: t->prior_block_bytes = value; ++t->phase; break;
    case BLOCK_HI_READ: t->prior_block_bytes |= (uint16_t)value << 8; ++t->phase; break;
    case BLOCK_LO_VERIFY: if (value) { fail(t, AIC8800_TRANSPORT_SETUP_ERROR); break; } ++t->phase; break;
    case BLOCK_HI_VERIFY: if (value != 2) { fail(t, AIC8800_TRANSPORT_SETUP_ERROR); break; } ++t->phase; break;
    case ENABLE_READ: t->prior_enable = value; ++t->phase; break;
    case ENABLE_WRITE:
        if (!a733_deadline_after(now, t->config.ticks_per_ms * t->card->functions[1].enable_timeout_ms,
                                 &t->enable_deadline)) { fail(t, AIC8800_TRANSPORT_TIMEOUT); break; }
        ++t->phase; break;
    case ENABLE_READY:
        if (value & 2) { t->enable_deadline = 0; ++t->phase; }
        else delay(t, now, t->config.poll_interval);
        break;
    case PAD_F2:
        if (t->config.pad == AIC8800_PAD_WRITE_80) ++t->phase;
        else { t->phase = SETTLE; settle(t, now); }
        break;
    case PAD_F1: t->phase = SETTLE; settle(t, now); break;
    case RESTORE_PAD: t->phase = RESTORE_SETTLE; settle(t, now); break;
    case IRQ_READ: t->prior_irq = value; ++t->phase; break;
    case FUNCTION_IRQ_READ: t->prior_function_irq = value; ++t->phase; break;
    case FUNCTION_IRQ_WRITE: t->power.writes = 0; t->phase = SETUP_WAKE; break;
    case SETUP_WAKE: ++t->power.writes; t->power.reads = 0; t->phase = SETUP_AWAKE; break;
    case SETUP_AWAKE:
        t->power.setup_awake = value; ++t->power.reads;
        if (value & 0x10u) { t->state = AIC8800_TRANSPORT_READY; break; }
        if (t->power.reads < SETUP_READS) { delay(t, now, us_ticks(t, WAKE_GAP_US)); break; }
        if (t->power.writes < SETUP_WRITES) { t->phase = SETUP_WAKE; delay(t, now, us_ticks(t, REWRITE_GAP_US)); break; }
        t->state = AIC8800_TRANSPORT_READY; break;
    case HOST_READY: t->phase = HOST_BYTE_MODE; break;
    case HOST_BYTE_MODE: t->phase = HOST_WAKE; break;
    case HOST_WAKE: t->phase = HOST_AWAKE; delay(t, now, (uint64_t)HOST_SETTLE_MS * t->config.ticks_per_ms); break;
    case HOST_AWAKE:
        t->power.runtime_awake = value; t->power.starting = 0; t->power.asleep = 1; t->power.active_at = now;
        t->phase = RUNTIME_STEP; break;
    case CREDIT:
        radio_timeline_log(t->timeline,RADIO_TL_CREDIT,value,t->data_tx);
        if (!t->sample.credit_reads++ || value < t->sample.credit_min) t->sample.credit_min = value;
        t->sample.credit_sum += value; ++t->sample.credit_hist[value & 0x7fu];
        /* The chip's capacity: its first reading once the runtime starts, before any data or command has gone, when
         * every buffer is free. */
        if (t->state == AIC8800_TRANSPORT_RUNTIME && !t->credit_pool) t->credit_pool = value;
        if (t->data_tx) {
            t->credit_read = value;
            const uint8_t used = (uint8_t)(value < t->credit_pool ? (unsigned)t->credit_pool - value : 0u);
            ++t->flow.reads; t->flow.used = used;
            if (value < t->flow.credit_min || t->flow.reads == 1u) t->flow.credit_min = value;
            if (used > t->flow.used_max) t->flow.used_max = used;
            /* As the vendor's aicwf_sdio_send: one transfer carries at most the free count less the reserve, and with
             * the frame cap no more data frames than leave fewer than AIC8800_FRAME_CAP in use. The cap keeps a ping's
             * reply or a TCP acknowledgement from waiting in the chip behind many data frames, so the frames packed
             * ahead of the data (aic8800_data_send_ahead) are not held by it: the count it reads also includes frames
             * the chip has received and the host not yet read, which run 02de1723's download held its
             * acknowledgements behind 4,933 times. */
            /* The chip's drain rate while it was full: the buffers freed since a reading that held a frame at the cap,
             * over the time since it. Nothing is sent between the two, so the count rose by what the air took. */
            if (t->drain.at) {
                if (value > t->drain.value && now > t->drain.at) {
                    t->drain.freed = (uint8_t)(value - t->drain.value); t->drain.ticks = now - t->drain.at; }
                t->drain.at = 0;
            }
            const unsigned room = value > DATA_RESERVE ? value - DATA_RESERVE : 0u;
#ifdef SUNSTONE_RADIO_CEILING
            /* The ceiling measurement sets its own cap for each of its segments, 0 for none (aic8800_ceiling.h). */
            const unsigned cap = (t->data && aic8800_ceiling_active(t->data->ceiling, CEILING_TX)) ? t->data->ceiling->cap :
                t->flow_reference ? 0u : AIC8800_FRAME_CAP;
#else
            const unsigned cap = t->flow_reference ? 0u : AIC8800_FRAME_CAP;
#endif
            unsigned allowed = !cap ? room : used < cap ? cap - used : 0u;
            if (allowed > room) allowed = room;
            const unsigned urgent = aic8800_data_ahead(t->data);
            if (allowed < urgent) allowed = urgent < room ? urgent : room;
            if (allowed) {
                const unsigned lent = aic8800_data_lend(t->data, t, allowed);
#ifdef SUNSTONE_RADIO_CEILING
                aic8800_ceiling_credit_read(t->data->ceiling, value, lent, 0);
#endif
                t->tx_bytes = t->data->request_bytes;
                if (!lent || !t->tx_bytes || t->tx_bytes > sizeof(t->data->request) || t->tx_bytes % 512) {
                    fail(t, AIC8800_TRANSPORT_DATA_ERROR); break; }
                t->flow.reason = 0; t->phase = TX; break; }
            t->flow.reason = value > DATA_RESERVE ? 2u : 1u;
            ++*(value > DATA_RESERVE ? &t->flow.holds_cap : &t->flow.holds_reserve);
#ifdef SUNSTONE_RADIO_CEILING
            aic8800_ceiling_credit_read(t->data->ceiling, value, 0, value <= DATA_RESERVE);
#endif
            if (!t->flow.hold_since) {
                t->flow.hold_since = now; t->flow.rx_since_hold = 0; t->flow.hold_polls = 0;
                /* A previous stall may have cleared after its probe. This wait needs its own reply. */
                t->probe.stage = t->probe.hold_answered = 0;
            }
            /* At the reserve the chip is out of buffers, the only hold the vendor has, and it waits by the vendor's
             * back-off. At the frame cap the chip has room and holds the host's own frames, which leave at the air's
             * pace, so the count is read again one bus frame time later, the time one frame takes to cross the bus.
             * The back-off's 2 ms and 10 ms steps there held the upload of run 1796844115141530184-d9d584c3 at the cap
             * for 168 ms of its 862 ms and cost a third of its throughput. */
            uint64_t back_off = frame_ticks(t);
            if (value <= DATA_RESERVE) {
                if (t->flow.hold_polls < UINT16_MAX) ++t->flow.hold_polls;
                back_off = us_ticks(t, t->flow.hold_polls < 30u ? 200u : t->flow.hold_polls < 40u ? 2000u : 10000u);
            } else {
                /* At the cap, read again when the measured drain has freed half the cap, so the transfer that follows
                 * carries that many frames while the other half keeps the air busy: refilling takes one reading and
                 * one write, tens of microseconds, against the 1.4 ms the air takes for half a cap of 64 at 21,900
                 * frames a second. At 200
                 * MHz a bus frame time is 15 us, and re-reading that often in run 1796848337953452091-81247584 held
                 * frames at the cap 4,969 times in its upload, sent one frame per transfer as each buffer came free,
                 * and spent the owner's time on readings. Without a measurement yet, one bus frame time; at most the
                 * vendor's longest back-off step, 10 ms; a received record ends the wait sooner, as does a frame for
                 * the urgent lane (RUNTIME_STEP). */
                if (t->drain.freed) {
                    const uint64_t wait = (t->drain.ticks * (cap / 2u) + t->drain.freed - 1u) / t->drain.freed;
                    const uint64_t most = us_ticks(t, 10000u);
                    back_off = wait < back_off ? back_off : wait > most ? most : wait;
                }
                t->drain.at = now; t->drain.value = value;
            }
            if (!a733_deadline_after(now, back_off, &t->credit_until)) {
                fail(t, AIC8800_TRANSPORT_TIMEOUT); break; }
            t->data_tx = 0; t->wait_until = 0;
            /* With the card's interrupt delivered as an event, wait for it or the back-off, once a status read has found
             * nothing waiting (rx_idle); after a record the card may hold its interrupt raised for the next, which no
             * new interrupt announces, so the status is read first. Waiting there held frames for up to 116 ms in run
             * 1796843029872964901-a983ea13. A polled host has only the status read to learn of received data. */
            t->irq_wait = t->card->host->events && t->rx_idle ? !t->card->host->sdio_pending : 0;
            t->phase = t->irq_wait ? RUNTIME_STEP : RX_STATUS;
            if (!t->probe.stage &&
                now - t->flow.hold_since >= (uint64_t)AIC8800_PROBE_AFTER_MS * t->config.ticks_per_ms) {
                t->probe.stage = 1; t->probe.index = 0; t->probe.flags = 1; t->phase = PROBE_READ; }
        } else if (value && t->tx_bytes < (size_t)value * 1536) {
            t->phase = TX; t->trace_credit = value;
        } else delay(t, now, t->config.poll_interval);
        break;
    case TX: {
        const unsigned data = t->data_tx;
        radio_timeline_log(t->timeline,RADIO_TL_TX_END,data?t->data->lent:0u,0);
        if(!t->data_tx){t->trace_tx_flags=(uint8_t)((t->trace_tx_flags|2u)&~4u);t->trace_tx_at=now;}
        if(t->security_tx) {
            if(!aic8800_security_sent(t->security,t)) {fail(t,AIC8800_TRANSPORT_DATA_ERROR);break;}
            t->security_tx=0;aic8800_security_zero(t->tx,sizeof(t->tx));
        } else if(t->data_tx) {
#ifdef SUNSTONE_RADIO_CEILING
            aic8800_ceiling_sent(t->data->ceiling,t->data->request,t->data->ends,t->data->lent);
#endif
            if(!aic8800_data_sent(t->data,t)) {fail(t,AIC8800_TRANSPORT_DATA_ERROR);break;}
            t->data_tx=0;hold_end(t,now);
        } else if (t->wifi && t->wifi->state == AIC8800_WIFI_REQUEST) {
            if (!aic8800_wifi_sent(t->wifi, t)) { fail(t, AIC8800_TRANSPORT_WIFI_ERROR); break; }
        } else if (t->runtime) {
            if (!aic8800_runtime_sent(t->runtime, t)) { fail(t, AIC8800_TRANSPORT_RUNTIME_ERROR); break; }
        } else if (t->firmware && !aic8800_firmware_sent(t->firmware, t)) { fail(t, AIC8800_TRANSPORT_FIRMWARE_ERROR); break; }
        t->power.active_at=now;
        /* After a data write the vendor reads no receive status (aicwf_sdio_tx_process); its interrupt handler reads
         * it, on its own path beside the transmit thread. Here one owner does both, and the controller's latch may
         * miss a card interrupt raised while a write holds the data lines: the card then keeps its interrupt raised,
         * and the latch does not set again while it does. With nothing else to read the status, received records
         * (a peer's TCP acknowledgements, a ping) would wait until the transmit queue empties and a timer runs: run
         * 8da576ba went 230 ms without receiving, with ping p99 under upload at 440 ms. So every write is followed by
         * a status read, which at a fast clock the controller ends in place (sunxi_sdio_poll) within the same pass. */
        t->unlatched_read=(uint8_t)(data&&t->rx_idle&&!t->card->host->sdio_pending);
        t->irq_wait=0;t->phase = RX_STATUS;
        break;}
    case RX_STATUS:
        t->raw_rx_status = value; trace_count(&t->trace_status_reads);
        ++t->sample.status_reads;
        if (value & 0x7fu) {
            ++t->sample.status_found; t->sample.status_blocks += value & 0x7fu;
            if ((value & 0x7fu) > t->sample.status_blocks_max) t->sample.status_blocks_max = (uint8_t)(value & 0x7fu); }
        radio_timeline_log(t->timeline,RADIO_TL_RX_STATUS,value,t->rx_status_flags);
        if (t->unlatched_read) {
            t->unlatched_read = 0;
            if (t->unlatched.reads < UINT32_MAX) ++t->unlatched.reads;
            if ((value & 0x7fu) && t->unlatched.found < UINT32_MAX) ++t->unlatched.found;
            if ((value & 0x7fu) > t->unlatched.blocks_max) t->unlatched.blocks_max = (uint8_t)(value & 0x7fu);
        }
        /* Read register 1 and write it back with bit 0 cleared before
         * using the length from the original status. */
        if (value & D80_SOFT_INTERRUPT) { t->phase = SOFT_READ; break; }
        t->soft_reread = 0;
        rx_status(t, now, value); break;
    case SOFT_READ: t->soft_pending = (uint8_t)(value & ~1u); t->phase = SOFT_CLEAR; break;
    case SOFT_CLEAR:
        /* A soft interrupt held DAT1 low across SOFT_READ and SOFT_CLEAR: a
         * confirmation queued before the clear raises no new edge on an
         * edge-latched host, so re-read status once instead of sleeping on 0x80. */
        if (!(t->raw_rx_status & D80_RX_STATUS_MASK) && !t->soft_reread) {
            t->soft_reread = 1; t->irq_wait = 0; t->phase = RX_STATUS; break;
        }
        t->soft_reread = 0;
        rx_status(t, now, t->raw_rx_status); break;
    case POWER_SLEEP: t->power.asleep = 1; ++t->power.sleeps; t->irq_wait = 0; t->phase = RX_STATUS; break;
    case POWER_WAKE: t->phase = POWER_AWAKE; break;
    case POWER_AWAKE:
        ++t->power.reads;
        if ((value & 1u) && t->power.reads < WAKE_READS) {
            delay(t, now, us_ticks(t, WAKE_GAP_US)); break; }
        if (value & 1u) ++t->power.missed;
        ++t->power.wakes; t->power.asleep = 0; t->power.active_at = now; t->phase = t->power.resume; break;
    case RX_LENGTH:
        t->byte_length = value;
        if (value > AIC8800_D80_BLOCK_BYTES / 4u) fail(t, AIC8800_TRANSPORT_RX_BOUNDS);
        else rx_size(t, (size_t)value * 4u);
        break;
    case PROBE_READ:
        (t->probe.stage == 1 ? t->probe.before : t->probe.after)[t->probe.index] = value;
        if (++t->probe.index < 4u) break;
        t->probe.index = 0;
        if (t->probe.stage == 1) { t->probe.stage = 2; t->probe.wake_reads = 0; t->phase = PROBE_WAKE; break; }
        t->probe.stage = 4; t->irq_wait = 0; t->phase = RX_STATUS;
        if (t->wifi && t->wifi->state == AIC8800_WIFI_READY) {
            uint64_t until;
            if (!a733_deadline_after(now, t->wifi->confirm_ticks, &until) || until > t->deadline) until = t->deadline;
            if (aic8800_wifi_probe(t->wifi, t, now, until)) t->probe.answer = (uint8_t)(t->wifi->answers < 255u ? t->wifi->answers + 1u : 255u);
        }
        break;
    case PROBE_WAKE: t->phase = PROBE_AWAKE; break;
    case PROBE_AWAKE:
        ++t->probe.wake_reads;
        if (!(value & 1u)) t->probe.flags |= 2u;
        if (!(value & 1u) || t->probe.wake_reads >= WAKE_READS) { t->probe.stage = 3; t->phase = PROBE_READ; break; }
        delay(t, now, (t->config.ticks_per_ms + 4u) / 5u);
        break;
    case RX: trace_count(&t->trace_rx_aggregates); t->credit_until = 0; t->flow.rx_since_hold = 1;
        t->power.active_at = now; t->power.received = t->power.asleep; t->phase = PARSE; break;
    default: ++t->phase; break;
    }
}
static int active_state(const struct aic8800_sdio_transport *t)
{
    return t->state == AIC8800_TRANSPORT_SETUP || t->state == AIC8800_TRANSPORT_IDENTITY ||
        t->state == AIC8800_TRANSPORT_FIRMWARE || t->state == AIC8800_TRANSPORT_RUNTIME;
}
int aic8800_transport_event_work(const struct aic8800_sdio_transport *t,uint64_t now)
{
    if(!t||!t->initialized||t->rx_paused||t->pending||!active_state(t))return 0;
    if(t->wait_until>now)return 0;
#ifdef SUNSTONE_AIC8800_RSN
    if(t->runtime&&event_actions(t))return 1;
#endif
    if(!t->irq_wait||t->card->host->sdio_pending)return 1;
    if(t->phase!=RX_STATUS&&t->phase!=RUNTIME_STEP)return 1;
    if(power_sleep_due(t,now)||data_can_send(t,now)||(t->phase==RUNTIME_STEP&&host_ready_due(t)))return 1;
    return t->phase==RUNTIME_STEP&&((t->runtime&&
        (t->runtime->state==AIC8800_RUNTIME_REQUEST||t->runtime->state==AIC8800_RUNTIME_VERIFYING))||
        (t->wifi&&(t->wifi->state==AIC8800_WIFI_REQUEST||t->wifi->state==AIC8800_WIFI_PREPARING))||
        (t->security&&t->security->state==AIC8800_SECURITY_REQUEST));
}
static uint64_t earlier_future(uint64_t a,uint64_t b,uint64_t now)
{return b>now&&(!a||b<a)?b:a;}
static uint64_t earlier_timer(uint64_t a,uint64_t b)
{return b&&(!a||b<a)?b:a;}
uint64_t aic8800_transport_event_deadline(const struct aic8800_sdio_transport *t,uint64_t now)
{
    if(!t||!t->initialized||!active_state(t))return 0;
    uint64_t until=earlier_timer(0,t->deadline);
    until=earlier_future(until,t->wait_until,now);
    until=earlier_timer(until,t->enable_deadline);
    if(t->runtime&&t->runtime->binding_seen&&!t->runtime->binding_confirmed)
        until=earlier_timer(until,t->runtime->binding_deadline);
    if(t->wifi&&(t->wifi->state==AIC8800_WIFI_PREPARING||t->wifi->state==AIC8800_WIFI_REQUEST||t->wifi->state==AIC8800_WIFI_WAITING)){
        until=earlier_timer(until,t->wifi->deadline);until=earlier_timer(until,t->wifi->command_deadline);}
    if(t->data&&(t->data->state==AIC8800_DATA_REQUEST||t->data->state==AIC8800_DATA_WAITING))until=earlier_timer(until,t->data->deadline);
    if(t->data&&t->data->state==AIC8800_DATA_REQUEST)until=earlier_future(until,t->credit_until,now);
    if(power_quiet(t))until=earlier_future(until,power_sleep_at(t),now);
    if(t->security&&(t->security->state==AIC8800_SECURITY_REQUEST||t->security->state==AIC8800_SECURITY_WAITING))
        until=earlier_timer(until,t->security->deadline);
#ifdef SUNSTONE_AIC8800_RSN
    if(t->supplicant){
        /* A failed handshake has no bound of its own: its held work keeps the workers' bounds. */
        if(t->supplicant->state!=AIC8800_SUPPLICANT_AUTHORIZED&&t->supplicant->state!=AIC8800_SUPPLICANT_RETIRED&&
           t->supplicant->state!=AIC8800_SUPPLICANT_FAILED)
            until=earlier_timer(until,t->supplicant->deadline);
        if(t->supplicant->sae&&!t->supplicant->sae_accepted&&t->supplicant->state==AIC8800_SUPPLICANT_NEW)
            until=earlier_timer(until,t->supplicant->sae_deadline);
        if(t->supplicant->state==AIC8800_SUPPLICANT_HANDSHAKE||t->supplicant->state==AIC8800_SUPPLICANT_AUTHORIZED)
            for(unsigned i=0;i<AIC8800_SUPPLICANT_TIMERS;++i)
                if(t->supplicant->timers[i].handler)until=earlier_timer(until,t->supplicant->timers[i].due);
    }
#endif
    return until;
}
static void aggregate_done(struct aic8800_sdio_transport *t)
{
    t->cursor = t->rx_bytes;
    if (t->runtime) { t->phase = RUNTIME_STEP; return; }
    if (t->firmware) {
        if (t->firmware->state == AIC8800_FW_WAITING) t->phase = RX_STATUS;
        else if (t->firmware->state == AIC8800_FW_START_CONFIRMED) t->state = AIC8800_TRANSPORT_START_CONFIRMED;
        else t->phase = FIRMWARE_STEP;
        return;
    }
    if (t->expected == SETUP_OPERATION) {
        if (!t->setup_confirmed) t->phase = RX_STATUS;
        else if (t->config.pad == AIC8800_PAD_WRITE_80) t->phase = RESTORE_PAD;
        else { t->expected = 0; t->phase = CREDIT; encode(t); }
        return;
    }
    if (!t->have[t->expected]) { t->phase = RX_STATUS; return; }
    if (!t->expected) { t->expected = 1; t->phase = CREDIT; encode(t); return; }
    t->codec_result = aic8800_sdio_identity(&t->confirmations[0], &t->confirmations[1], &t->identity);
    if (t->codec_result != AIC8800_CODEC_OK) fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR);
    else t->state = AIC8800_TRANSPORT_COMPLETE;
}
static uint64_t assoc_gen(const struct aic8800_sdio_transport *t) { return t->wifi ? t->wifi->association_generation : 0; }
static int report_record(struct aic8800_sdio_transport *t, enum aic8800_dispatch_record_kind kind,
    uint8_t type, uint8_t has_msg, uint16_t id, const uint8_t *p, size_t record_bytes, size_t consumed)
{
    if (t->dispatcher) {
        if (!t->dispatch_record(t->dispatcher, kind, assoc_gen(t), type, has_msg, id, p, record_bytes)) {
            fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); return 0;
        }
    } else if (t->unclaimed_cb) {
        struct aic8800_sdio_response ur = { .record = p, .record_bytes = record_bytes, .consumed = consumed,
            .transport_type = type, .has_message = has_msg, .message_id = id,
            .parameter_bytes = has_msg && record_bytes >= 16 ? aic8800_le16(p + 10) : 0,
            .parameters = has_msg && record_bytes >= 16 ? p + 16 : NULL };
        t->unclaimed_cb(t->unclaimed_ctx, &ur);
    }
    return 1;
}
struct data_cb_ctx { struct aic8800_sdio_transport *t; uint64_t now; };
static int deliver_data_cb(void *ctx, const struct aic8800_data_frame *frame, int has_seq, int last)
{
    struct data_cb_ctx *c = ctx;
    struct aic8800_sdio_transport *t = c->t;
    if (frame->eapol) {
#ifdef SUNSTONE_AIC8800_RSN
        if (t->supplicant) {
            int taken = aic8800_supplicant_receive(t->supplicant, frame, c->now);
            if (t->supplicant->state == AIC8800_SUPPLICANT_FAULT) return -1;
            if (taken) return 1;
        } else if (frame->bytes && frame->bytes <= sizeof t->early_eapol) {
            memcpy(t->early_eapol, frame->ethernet, frame->bytes);
            t->early_bytes = frame->bytes; t->early_generation = frame->generation; t->early_encrypted = frame->encrypted;
        }
#endif
        if (t->dispatcher)
            return t->dispatch_event(t->dispatcher, AIC8800_DISPATCH_EAPOL, frame->generation,
                NULL, frame->ethernet, frame->bytes);
    }
    if (t->rx_cb) return t->rx_cb(t->rx_ctx, frame, has_seq, last);
    if (t->discarded_data != UINT64_MAX) ++t->discarded_data;
    return 1;
}
static int drain_bootstrap_record(struct aic8800_sdio_transport *t, uint8_t *p, size_t avail, uint64_t now)
{
    struct aic8800_sdio_response r;
    t->codec_result = t->firmware ? aic8800_firmware_response(t->firmware, t, p, avail, now, &r)
        : t->expected == SETUP_OPERATION ? aic8800_sdio_decode_bootstrap_setup_response(p, avail, &r)
        : aic8800_sdio_decode_identity_response(p, avail, (enum aic8800_identity_register)t->expected, &r);
    if (t->codec_result == AIC8800_CODEC_END) { aggregate_done(t); return 0; }
    if (t->codec_result != AIC8800_CODEC_OK && t->codec_result != AIC8800_CODEC_UNRELATED) {
        fail(t, t->firmware && t->firmware->state == AIC8800_FW_FAULT ?
            AIC8800_TRANSPORT_FIRMWARE_ERROR : AIC8800_TRANSPORT_MESSAGE_ERROR);
        return 0;
    }
    trace_record(t, r.transport_type, r.has_message, r.message_id);
    if (t->firmware) {
        if (t->firmware->state == AIC8800_FW_FAULT) { fail(t, AIC8800_TRANSPORT_FIRMWARE_ERROR); return 0; }
        if (t->codec_result == AIC8800_CODEC_UNRELATED && t->unclaimed_cb) t->unclaimed_cb(t->unclaimed_ctx, &r);
    } else {
        int have = t->expected == SETUP_OPERATION ? t->setup_confirmed : t->have[t->expected];
        if (t->codec_result == AIC8800_CODEC_OK && !have) {
            if (t->expected == SETUP_OPERATION) {
                t->setup_confirmation = (struct aic8800_sdio_response){ .is_memory_write = 1,
                    .message_id = r.message_id, .parameter_bytes = r.parameter_bytes,
                    .address = r.address, .value = r.value };
                t->setup_confirmed = 1;
            } else {
                t->confirmations[t->expected] = (struct aic8800_sdio_response){ .is_memory_read = 1,
                    .address = r.address, .value = r.value };
                t->have[t->expected] = 1;
            }
        } else if (t->unclaimed_cb) t->unclaimed_cb(t->unclaimed_ctx, &r);
    }
    t->cursor += r.consumed; advanced(t); return 1;
}
/* Parse the CMD53 receive aggregate once, in wire order. Data frames go in place
 * through aic8800_data_rx straight to the network (or supplicant / dispatcher);
 * control, management, TX confirmation and print records run in the same loop. */
static void drain_rx(struct aic8800_sdio_transport *t, uint64_t now)
{
    while (t->phase == PARSE && !t->rx_paused && t->state != AIC8800_TRANSPORT_FAULT) {
        if (t->cursor == t->rx_bytes) { aggregate_done(t); break; }
        uint8_t *p = t->rx + t->cursor;
        size_t avail = t->rx_bytes - t->cursor;
        if (!t->runtime) { if (!drain_bootstrap_record(t, p, avail, now)) break; continue; }
        if (avail < 4) { t->codec_result = AIC8800_CODEC_TRUNCATED; fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
        size_t length = aic8800_le16(p);
        uint8_t type = p[2], base = type & 0x7fu;
        if (!length) { t->codec_result = AIC8800_CODEC_END; aggregate_done(t); break; }
        size_t record_bytes = (type & 0x10) ? length + 4u : length + 60u;
        size_t consumed = (type & 0x10) ? 4u + ((length + 3u) & ~(size_t)3u) : (record_bytes + 3u) & ~(size_t)3u;
        if (consumed > avail) { t->codec_result = AIC8800_CODEC_TRUNCATED; fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
        enum aic8800_dispatch_record_kind diag_kind = AIC8800_DISPATCH_UNCLAIMED;
        uint8_t has_msg = 0; uint16_t id = 0;
        if (!(type & 0x10)) {
            trace_record(t, type, 0, 0);
            if (t->data) {
                struct data_cb_ctx dctx = { .t = t, .now = now };
                int rc = aic8800_data_rx(t->data, t, p, record_bytes, deliver_data_cb, &dctx);
                if (rc == 1) goto advance;
                if (rc == -2) { t->rx_paused = 1; break; }
                if (rc < 0) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); break; }
            }
            diag_kind = AIC8800_DISPATCH_UNSUPPORTED_DATA;
        } else if (base == 0x12) {
            trace_record(t, type, 0, 0);
            if (t->data) {
                int rc = aic8800_data_tx_cfm(t->data, t, p, record_bytes);
                if (rc > 0) goto advance;
                if (rc < 0) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); break; }
            }
        } else if (base == 0x13) {
            trace_record(t, type, 0, 0); diag_kind = AIC8800_DISPATCH_PRINT;
        } else if (base != 0x11) {
            trace_record(t, type, 0, 0);
        } else {
            if (length < 12) { t->codec_result = AIC8800_CODEC_MALFORMED; fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
            id = aic8800_le16(p + 4); uint16_t parameters = aic8800_le16(p + 10); has_msg = 1;
            int valid = parameters <= AIC8800_SDIO_MAX_PARAMETERS && parameters <= length - 12;
            int taken_rt = aic8800_runtime_takes(t->runtime, id);
            int taken_wi = aic8800_wifi_takes(t->wifi, id, valid ? p + 16 : NULL, valid ? parameters : SIZE_MAX);
            int taken_sec = aic8800_security_takes(t->security, id);
            if (!taken_rt && !taken_wi && !taken_sec) {
                if (!valid && !t->dispatcher) { t->codec_result = AIC8800_CODEC_MALFORMED; fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
#ifdef SUNSTONE_RADIO_CEILING
                if (id == 0x140b && valid && t->data) aic8800_ceiling_indication(t->data->ceiling, p + 16, parameters);
#endif
                trace_record(t, type, 1, id);
                diag_kind = valid ? AIC8800_DISPATCH_UNCLAIMED : AIC8800_DISPATCH_MALFORMED_UNCLAIMED;
            } else {
                if (!valid) { t->codec_result = AIC8800_CODEC_MALFORMED; fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
                if (taken_wi && t->dispatcher && t->dispatch_event_full(t->dispatcher) &&
                    (id == 0x1004 || id == 0x0043 || id == 0x1802 || id == 0x1805 ||
                     (id == 0x1801 && parameters >= 1 && p[16]))) {
                    t->rx_paused = 1; break;
                }
                struct aic8800_sdio_response r = { .record = p, .record_bytes = record_bytes, .consumed = consumed,
                    .transport_type = type, .has_message = 1, .message_id = id,
                    .parameter_bytes = parameters, .parameters = p + 16 };
                trace_record(t, type, 1, id);
                if (taken_rt) {
                    t->codec_result = aic8800_runtime_response(t->runtime, t, p, avail, now, &r);
                    if (t->runtime->state == AIC8800_RUNTIME_FAULT) { fail(t, AIC8800_TRANSPORT_RUNTIME_ERROR); break; }
                } else if (taken_wi) {
                    const struct aic8800_wifi *w = t->wifi;
                    t->trace_parse_wifi = (uint8_t)(((unsigned)w->state & 15u) | 32u | 128u);
                    t->trace_parse_phase = w->phase;
                    const int awaited = w->state == AIC8800_WIFI_WAITING && id == w->expected_cfm;
                    const int probing = w->probing;
                    unsigned ev = AIC8800_WIFI_NO_EVENT;
                    t->codec_result = aic8800_wifi_response(t->wifi, t, &r, now, &ev);
                    if (t->wifi->state == AIC8800_WIFI_FAULT) { fail(t, AIC8800_TRANSPORT_WIFI_ERROR); break; }
                    if (awaited && t->codec_result == AIC8800_CODEC_OK) {
                        if (probing && t->probe.stage == 4u && t->flow.hold_since) t->probe.hold_answered = 1;
                        slow_confirmation(t, now);
                    }
                    if (ev && t->dispatcher) {
                        int pushed = ev == AIC8800_WIFI_EVENT_SCAN
                            ? t->dispatch_event(t->dispatcher, AIC8800_DISPATCH_SCAN, assoc_gen(t),
                                &t->wifi->result, t->wifi->result.frame, t->wifi->result.frame_bytes)
                            : t->dispatch_event(t->dispatcher, AIC8800_DISPATCH_STATION, assoc_gen(t),
                                &t->wifi->station_event, t->wifi->station_event.payload, t->wifi->station_event.bytes);
                        if (pushed <= 0) { fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
                    } else if (ev && t->unclaimed_cb) t->unclaimed_cb(t->unclaimed_ctx, &r);
                    if (ev == AIC8800_WIFI_EVENT_STATION && t->data && t->data->state != AIC8800_DATA_IDLE) {
                        aic8800_data_observe(t->data, t, now);
                        if (t->data->state == AIC8800_DATA_FAULT) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); break; }
                        if (t->data->state == AIC8800_DATA_IDLE) hold_end(t, now);
                    }
                } else {
                    t->codec_result = aic8800_security_response(t->security, t, &r, now);
                    if (t->codec_result == AIC8800_CODEC_OK && t->security->state == AIC8800_SECURITY_DONE)
                        slow_confirmation(t, now);
                    if (t->security->state == AIC8800_SECURITY_FAULT) { fail(t, AIC8800_TRANSPORT_DATA_ERROR); break; }
                }
                if (t->codec_result != AIC8800_CODEC_OK) { fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); break; }
                goto advance;
            }
        }
        if (!report_record(t, diag_kind, type, has_msg, id, p, record_bytes, consumed)) break;
advance:
        t->cursor += consumed; t->codec_result = AIC8800_CODEC_OK; advanced(t);
    }
}
/* The host has ended the pending request: take its result and act on it. 0 when the transport failed. */
static int finish_request(struct aic8800_sdio_transport *t, uint64_t *now)
{
    A733_PROFILE_FINISHED();
    if (!sunxi_sdio_take_result(t->card->host, &t->last_result)) { fail(t, AIC8800_TRANSPORT_HOST_ERROR); return 0; }
    t->pending = 0;
    if (!observe(t, now)) return 0;
    A733_PROFILE_BEGIN(completion);
    completed(t, *now);
    A733_PROFILE_END(A733_PROFILE_COMPLETED, completion);
    if (t->state != AIC8800_TRANSPORT_FAULT && t->card->host->request.command == 53 &&
        t->last_result.error == SUNXI_SDIO_NO_ERROR && t->last_result.transferred &&
        t->completed_transfers != UINT64_MAX) ++t->completed_transfers;
    return 1;
}
void aic8800_transport_set_rx(struct aic8800_sdio_transport *t, aic8800_transport_rx_fn cb, void *ctx)
{ if (t && t->initialized && !t->entered) { t->rx_cb = cb; t->rx_ctx = ctx; } }
void aic8800_transport_set_unclaimed(struct aic8800_sdio_transport *t, aic8800_transport_unclaimed_fn cb, void *ctx)
{ if (t && t->initialized && !t->entered) { t->unclaimed_cb = cb; t->unclaimed_ctx = ctx; } }
void aic8800_transport_fault(struct aic8800_sdio_transport *t)
{ if (t && t->initialized && !t->entered && t->state != AIC8800_TRANSPORT_FAULT) fail(t, AIC8800_TRANSPORT_MESSAGE_ERROR); }
static void poll_step(struct aic8800_sdio_transport *t, uint64_t now, int read_clock)
{
    if (!t || !t->initialized || t->entered || !active_state(t)) return;
    t->entered = 1;
    A733_PROFILE_BEGIN(transport);
    enum aic8800_transport_state state = t->state;
    uint8_t phase = t->phase, pending = t->pending, paused = t->rx_paused;
    size_t cursor = t->cursor;
    uint64_t host_progress = t->card->host->progress;
    unsigned timer_fired = 0; int did_cmd53 = 0;
    /* A caller's reading taken before another call read the clock (another owner call, say) is older than
     * the host's last reading but is no clock regression: the later reading stands. */
    if (!read_clock && now < t->card->host->last_now) now = t->card->host->last_now;
    if (!(read_clock ? observe(t, &now) : observe_at(t, now))) goto out;
#ifdef SUNSTONE_AIC8800_RSN
    if(t->card->host->events)timer_fired=(unsigned)event_timers(t,now);
    if(t->state==AIC8800_TRANSPORT_FAULT)goto out;
#endif
    if (t->pending) {
        A733_PROFILE_BEGIN(host_poll); sunxi_sdio_poll(t->card->host);
        A733_PROFILE_END(A733_PROFILE_HOST_POLL, host_poll);
        if (t->card->host->state == SUNXI_SDIO_FAULT) { fail(t, AIC8800_TRANSPORT_HOST_ERROR); goto out; }
        if (t->card->host->state != SUNXI_SDIO_DONE) goto post;
        A733_PROFILE_END(A733_PROFILE_HOST_DONE, host_poll);
        if (t->card->host->request.command == 53) did_cmd53 = 1;
        if (!finish_request(t, &now)) goto out;
    }
    for (int chained = 0, stepped = 0; active_state(t); chained = 1) {
        if (t->phase == PARSE) {
            A733_PROFILE_BEGIN(parse);
            drain_rx(t, now);
            A733_PROFILE_END(A733_PROFILE_PARSE, parse);
            if (t->state == AIC8800_TRANSPORT_FAULT || t->phase == PARSE ||
                (t->wifi && t->wifi->completion_deadline) ||
                (t->security && t->security->completion_deadline) ||
                (t->data && t->data->completion_deadline)) break;
            stepped = 0; continue;
        }
        const uint8_t before = t->phase;
        A733_PROFILE_BEGIN(admission);
        if (!admit(t, now)) fail(t, AIC8800_TRANSPORT_HOST_ERROR);
        A733_PROFILE_END(A733_PROFILE_ADMIT, admission);
        if (t->state == AIC8800_TRANSPORT_FAULT) break;
        if (!t->pending) { if (chained && !stepped && t->phase != before) { stepped = 1; continue; } break; }
        stepped = 0;
        if (did_cmd53 && !t->card->host->config.dma && (t->phase == TX || t->phase == RX)) break;
        A733_PROFILE_BEGIN(issue); sunxi_sdio_poll(t->card->host);
        A733_PROFILE_END(A733_PROFILE_HOST_POLL, issue);
        if (t->card->host->state == SUNXI_SDIO_FAULT) { fail(t, AIC8800_TRANSPORT_HOST_ERROR); goto out; }
        if (t->card->host->state != SUNXI_SDIO_DONE) break;
        if (t->card->host->request.command == 53) did_cmd53 = 1;
        if (!finish_request(t, &now)) goto out;
    }
post:
    if (t->state != AIC8800_TRANSPORT_FAULT &&
        ((t->runtime && t->runtime->binding_seen && !t->runtime->binding_confirmed) ||
         (t->wifi && t->wifi->completion_deadline) || (t->security && t->security->completion_deadline) ||
         (t->data && t->data->completion_deadline)))
        (void)observe(t, &now);
out:
    if (t->state != state || t->phase != phase || t->pending != pending || t->rx_paused != paused ||
        t->cursor != cursor || t->card->host->progress != host_progress || timer_fired) advanced(t);
    A733_PROFILE_END(A733_PROFILE_TRANSPORT, transport);
    t->entered = 0;
}
void aic8800_transport_poll_at(struct aic8800_sdio_transport *t, uint64_t now) { poll_step(t, now, 0); }
void aic8800_transport_poll(struct aic8800_sdio_transport *t) { poll_step(t, 0, 1); }
void aic8800_transport_card_interrupt(struct aic8800_sdio_transport *t)
{
    if (t && t->initialized && !t->pending && t->card->host->events && !t->card->host->sdio_pending &&
        t->card->host->state == SUNXI_SDIO_READY) sunxi_sdio_poll(t->card->host);
}
/* The in-place pair needs no idle transport: the worker's request is the transfer's own buffer, which no transfer has
 * borrowed while room is nonzero, and the transport takes packed frames at its next step (admit, RUNTIME_STEP). */
static int data_open(const struct aic8800_sdio_transport *t)
{
    return t&&t->initialized&&!t->entered&&t->state==AIC8800_TRANSPORT_RUNTIME&&t->data&&
        (!t->wifi||!t->wifi->off_channel)&&
        (!t->supplicant||t->supplicant->state==AIC8800_SUPPLICANT_AUTHORIZED);
}
unsigned aic8800_transport_data_room(const struct aic8800_sdio_transport *t)
{return data_open(t)?aic8800_data_room(t->data):0u;}
uint8_t *aic8800_transport_data_reserve(struct aic8800_sdio_transport *t,size_t bytes)
{return data_open(t)?aic8800_data_reserve(t->data,t,bytes):NULL;}
int aic8800_transport_data_commit(struct aic8800_sdio_transport *t,size_t bytes,unsigned ac,uint64_t deadline)
{
    return data_open(t)&&deadline<=t->deadline&&
        aic8800_data_commit(t->data,t,bytes,t->card->host->last_now,deadline,ac);
}
void aic8800_transport_data_flush(struct aic8800_sdio_transport *t)
{
    if(runtime_idle(t)&&t->data&&t->data->state==AIC8800_DATA_REQUEST){t->phase=RUNTIME_STEP;t->wait_until=0;}
}
