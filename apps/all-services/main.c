/* SPDX-License-Identifier: Apache-2.0 */
/* all-services: every service of the OS image at once, in one run, for as long as the configuration says
 * (README.md; docs/designs/one-os-image.md). It extends apps/compose-measure, whose NPU and HFP parts it copies, with
 * one worker for each further service, and records what each did in the same 10 s rows:
 *
 *   NPU       shufflenet jobs back to back, each output compared with the reference (compose-measure);
 *   HFP       the Bluetooth hands-free gateway serving a host peer's repeated voice activations (compose-measure);
 *   GPU       vector-add jobs through the GPU queue one after another, each output checked (apps/queue-add's program);
 *   DMA       4 KiB RAM copies through the DMA0 copy service one after another, each verified (apps/latency/native.c);
 *   capture   I2S capture of the configured frame count, one sequence after another;
 *   storage   a rolling file written, read back and compared every row, and the result file (a card build);
 *   Wi-Fi     a steady UDP echo exchange with a LAN peer (station.c, on the radio's client task);
 *   USB host  each class used through its own call: storage sectors read and read again, input events, the
 *             serial device's identity, camera frames (usb_poll);
 * and the SSH server (ssh_serve), whose shell and SFTP show the board and the card's files while the workers run;
 * with the CPU clocks raised (ss_clock_ready) and the thermal policy sampled every second. The USB0 host channel needs
 * nothing from the application.
 *
 * An application uses a service by calling it, so every worker runs that has what it needs: the NPU its graph pack, HFP
 * and Wi-Fi their peer records, capture a frame count in the configuration, storage a writable volume. A worker whose
 * service does not open (no such hardware on this board, or its bring-up failed) is recorded as not available, and one
 * that lacks its input as such, so one image runs on any board; a worker that fails stops alone and the others go on.
 * The NPU, HFP, GPU, DMA and capture workers are state machines of the main task, polled between its waits, and so is
 * the USB host worker: the GPU queue binds its context to the main task, the DMA copy service binds its client to the
 * main task, and the NPU, HFP and capture calls return at once. The storage worker is a task of its own, because each
 * file call waits for the card. The Wi-Fi worker runs on the radio's client task (station.c).
 *
 * Inputs, files under /input/ on the volume: config, the 32-byte configuration; and those its inputs field names:
 * models and vectors, the graph pack and its input vectors (INPUT_NPU); hfp-peer, the HFP peer's 20-byte record
 * (INPUT_HFP); lan-peer, the LAN peer's 16-byte record (INPUT_LAN). authorized_keys, when present, holds the public keys
 * that may log in over SSH for a test; without it they are the card's own, /sunstone/ssh/authorized_keys. */
#include "sunstone_app.h"
#include "sunstone_classic.h"
#include "sunstone_dma.h"
#include "sunstone_ssh.h"
#include "FreeRTOS.h"
#include "task.h"
#include "vectors.h"
#include "program.h"
#include "result.h"
_Static_assert(IRQ_WAIT_BINS == SS_BLUETOOTH_IRQ_WAIT_BINS, "interrupt wait bins (result.h)");
#include "station.h"
#include <string.h>

void all_services_init(void);
void all_services_main(void);

/* compose-measure's declaration, as mimus's: 64 events of 255 bytes, 480 ms of wideband audio between the task's polls;
 * the gateway's SDP server and its RFCOMM listener for the peer's own connection. */
SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX(1, 2, 1, 1, SS_CLASSIC_HFP_AG, 64, 6, UINT8_MAX);

/* --- the reasons for the numbers ----------------------------------------------------------------------------------
 * POLL_US: a job in flight is polled this often (compose-measure: 0.1 % of a 251 ms NPU job); GPU and DMA completions
 * also wake the task (gpu_queue.h, apps/os/dma.c client_event).
 * JOB_TIMEOUT_US: the longest one NPU job may take (the NPU's own window is 5 s, apps/os/os-services.h).
 * CLOSE_US: the HFP close, one response interval each for SCO, RFCOMM/L2CAP and ACL (compose-measure).
 * SETUP_US: the HFP connection's inquiry and page (60 s bound each) and the peer's first
 * activation, compose-measure's setup bound.
 * END_US: what the end at the window needs after the last job: the HFP close, then the final result write; the
 * progress window declares it, since the end reports no progress meanwhile. The OS's stop parks the application.
 * GPU_WAIT_TICKS and GPU_JOB_US: apps/queue-add's waits and job bound for the same program.
 * WIFI_CLOSE_US: the socket close, apps/wifi-udp-check's bound. */
#define POLL_US 250u
#define JOB_TIMEOUT_US 2000000u
#define CLOSE_US (UINT64_C(6) * 1000000u)
#define SETUP_US (UINT64_C(120) * 1000000u)
#define STORAGE_FINAL_US (UINT64_C(2) * 1000000u)
#define END_US (CLOSE_US + STORAGE_FINAL_US)
#define WIFI_CLOSE_US 1000000u
#define GPU_WAIT_TICKS 500u
#define GPU_JOB_US 200000u
#define GPU_ELEMENTS 65u
#define TONE_HZ 500u
#define PERIODS 32u
#define ROW_US ((uint64_t)ROW_SECONDS * 1000000u)

static struct result out;
/* The whole result is published: more than the fixed record holds, so the application declares it. */
const uint32_t ss_result_bytes = sizeof(struct result);
static uint8_t npu_output[64];
struct station station;

static uint64_t now(void) { return ss_counter_ticks() / 24u; }
static uint64_t word(const uint8_t *at, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)at[i] << (8 * i);
    return v;
}
static unsigned magnitude(int32_t value) { return (unsigned)(value < 0 ? -value : value); }
static uint16_t saturate16(uint32_t v) { return v > UINT16_MAX ? UINT16_MAX : (uint16_t)v; }
static uint32_t clip32(uint64_t v) { return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v; }
static void raise_to(uint32_t *at, uint32_t value) { if (value > *at) *at = value; }

/* Worker states. Each worker's entry has one writer: the main task, except the storage worker's, which its task writes. */
static int active(unsigned w) { return out.worker[w].state == W_RUNNING; }
static void fail(unsigned w, uint32_t detail)
{
    if (out.worker[w].state != W_RUNNING) return;
    out.worker[w] = (struct worker){W_FAILED, detail, now()};
}
static void log2_add(unsigned h, uint64_t us)
{
    const uint32_t v = clip32(us);
    ++out.histogram[h][v ? 31u - (unsigned)__builtin_clz(v) : 0u];
}

/* --- rows ----------------------------------------------------------------------------------------------------------
 * The main task starts each row: it clears the ring slot and then tells the storage task, whose fields of that row only
 * it writes. Every other field of a row is the main task's. */
static TaskHandle_t storage_task;
static atomic_uint storage_row;
static void rows_advance(uint64_t at)
{
    if (!out.begin_us || at < out.begin_us) return;
    const uint64_t index = (at - out.begin_us) / ROW_US;
    if (index < out.rows) return;
    while (out.rows <= index) {
        struct row *r = &out.row[out.rows % ROWS];
        memset(r, 0, sizeof *r);
        r->index = out.rows++;
    }
    if (storage_task) {
        atomic_store_explicit(&storage_row, out.rows, memory_order_release);  /* the row number plus one */
        xTaskNotifyGive(storage_task);
    }
}
static struct row *row_at(uint64_t at)
{
    if (!out.rows || at < out.begin_us) return NULL;
    const uint64_t index = (at - out.begin_us) / ROW_US;
    if (index >= out.rows || index + ROWS < out.rows) return NULL;
    return &out.row[index % ROWS];
}

/* --- pool snapshots: the leak check's record (result.h SNAPSHOTS) ------------------------------------------------- */
static void pools_sample(uint64_t at)
{
    if (!out.begin_us || at < out.begin_us || !pool_snapshot_due(&out, (at - out.begin_us) / 1000000u)) return;
    struct ss_pool_usage usage;
    ss_pool_usage(&usage);
    out.snapshot[out.snapshots] = (struct pool_snapshot){
        .at_s = (uint32_t)((at - out.begin_us) / 1000000u), .tasks = usage.tasks, .ledger_bytes = usage.ledger_bytes,
        .ledger_meta_bytes = usage.ledger_meta_bytes, .heap_bytes = usage.heap_bytes, .c_heap_bytes = usage.c_heap_bytes,
        .deadline_owners = usage.deadline_owners, .files = usage.files};
    ++out.snapshots;
}

static void sample_thermal(uint64_t at)
{
    struct ss_thermal_status t;
    ss_thermal_status(&t);
    ++out.thermal_samples;
    const unsigned level = t.level < 3 ? t.level : 2;
    ++out.level_seconds[level];
    if (level > out.level_max) out.level_max = level;
    const int throttled = ss_throttled();
    if (throttled) ++out.throttled_samples;
    struct row *r = row_at(at);
    for (unsigned i = 0; i < 5; ++i) {
        if (t.millicelsius[i] > out.temp_max[i]) out.temp_max[i] = t.millicelsius[i];
        if (r && t.millicelsius[i] / 100 > r->temp_max[i]) r->temp_max[i] = (int16_t)(t.millicelsius[i] / 100);
    }
    if (r) {
        if (level > r->level_max) r->level_max = (uint8_t)level;
        if (throttled && r->throttled < UINT8_MAX) ++r->throttled;
    }
}

/* --- NPU: one synchronous job after another (compose-measure) -------------------------------------------------- */
struct npu { int running; unsigned model; const uint8_t *input; size_t input_bytes; uint64_t started; };
/* The NPU from the graph pack and its vectors: one slot and one job in flight. The open gives the pack, and the OS sizes
 * the NPU's memory from the graphs in it (each graph's header states its regions and tensors); nothing here declares a
 * size. The job runs the pack's first graph. An open that fails means this board has no NPU to use. */
static void npu_open(struct npu *n, const struct ss_span *models, const struct ss_span *vectors)
{
    const uint8_t *const pack = models->base;
    const uint64_t bytes = models->bytes;
    /* The index's head (apps/os/npu-graph-index.h): the OS checks the rest. */
    if (bytes < 16 || word(pack, 4) != 0x4c444d4eu || !word(pack + 8, 8) || word(pack + 8, 8) > UINT32_MAX) { fail(W_NPU, 2); return; }
    const struct ss_npu_config declaration = {.slots = 1, .in_flight = 1, .graphs = (uint32_t)word(pack + 8, 8),
                                              .pack = pack, .pack_bytes = (size_t)bytes};
    int opened;
    while ((opened = ss_npu_open(&declaration)) == 0) { ss_progress(); vTaskDelay(1); }
    if (opened != 1) { out.worker[W_NPU].state = W_NOT_AVAILABLE; return; }
    const uint64_t begin = now();
    n->model = 0;
    struct ss_npu_model model;
    int described;
    while ((described = ss_npu_model_info(n->model, &model)) == 0) {
        if (now() - begin > 10000000u) { fail(W_NPU, 6); return; }
        ss_progress(); vTaskDelay(1);
    }
    if (described != 1 || model.output_bytes != cpu_npu_reference_bytes || cpu_npu_reference_bytes > sizeof npu_output ||
        model.input_bytes > vectors->bytes) { fail(W_NPU, 7); return; }
    out.npu.output_bytes = (uint32_t)model.output_bytes;
    n->input = vectors->base;
    n->input_bytes = model.input_bytes;
}
/* Octave o holds [LOW_US << o, LOW_US << (o + 1)), split into SUB equal bins. */
static void npu_record(uint32_t us, uint64_t at)
{
    struct npu_totals *t = &out.npu;
    ++t->jobs;
    t->sum_us += us;
    if (!t->min_us || us < t->min_us) t->min_us = us;
    raise_to(&t->max_us, us);
    if (us < LOW_US) ++t->under;
    else {
        unsigned octave = 0;
        while (octave < OCTAVES && us >= ((uint32_t)LOW_US << (octave + 1))) ++octave;
        if (octave == OCTAVES) ++t->over;
        else ++out.npu_histogram[octave * SUB + (unsigned)(((uint64_t)(us - (LOW_US << octave)) * SUB) >> (octave + 8))];
    }
    struct row *r = row_at(at);
    if (r) { ++r->npu_jobs; raise_to(&r->npu_max_us, us); }
}
/* One poll: collect the job in flight and start the next at once while start holds. */
static void npu_poll(struct npu *n, int start)
{
    for (;;) {
        if (!n->running) {
            if (!start || !active(W_NPU)) return;
            memset(npu_output, 0xa5, sizeof npu_output);
            n->started = now();
            n->running = 1;
        }
        const int ran = ss_npu_run(n->model, n->input, n->input_bytes, npu_output, out.npu.output_bytes, JOB_TIMEOUT_US);
        if (!ran) return;
        const uint64_t done = now();
        n->running = 0;
        if (ran != 1) { fail(W_NPU, 20 | (uint32_t)ran << 8); return; }
        npu_record(clip32(done - n->started), done);
        if (memcmp(npu_output, cpu_npu_reference, out.npu.output_bytes)) ++out.npu.mismatches;
    }
}
/* 1 closed, -1 when the NPU was never opened. An NPU that ran nothing is closed too: the OS retires only a closed
 * mailbox at ss_finish. */
static int npu_close(void)
{
    int closed;
    while ((closed = ss_npu_close()) == 0) { ss_progress(); vTaskDelay(1); }
    return closed;
}

/* --- HFP: segments of voice-activated audio (compose-measure) -------------------------------------------------- */
struct tone { int32_t in_phase, quadrature; uint32_t absolute, samples; uint8_t low, partial, done; };
struct hfp {
    int requested, discovered, found, closing, segment, ending, lossy;
    int8_t best_rssi;
    struct ss_classic_peer peer;
    uint64_t segment_at, activated_at, last_frame_at, setup_by;
    struct tone tone;
};
static void tone_add(struct tone *t, const uint8_t *data, size_t length)
{
    const unsigned period = out.hfp.rate / TONE_HZ, wanted = period * PERIODS;
    for (size_t i = 0; i < length && t->samples < wanted; ++i) {
        if (!t->partial) { t->low = data[i]; t->partial = 1; continue; }
        t->partial = 0;
        const int32_t value = (int16_t)(t->low | (unsigned)data[i] << 8);
        const unsigned phase = t->samples++ % period;
        t->in_phase += phase < period / 2 ? value : -value;
        t->quadrature += (phase + period / 4) % period < period / 2 ? value : -value;
        t->absolute += magnitude(value);
    }
    if (t->samples == wanted && !t->done) {
        t->done = 1;
        const uint32_t per_mille = t->absolute ?
            (uint32_t)((uint64_t)(magnitude(t->in_phase) + magnitude(t->quadrature)) * 1000u / t->absolute) : 0;
        if (!out.hfp.tone_min_per_mille || per_mille < out.hfp.tone_min_per_mille) out.hfp.tone_min_per_mille = per_mille;
        if (per_mille < 700 || t->absolute / wanted < 16) ++out.hfp.tone_failed;
    }
}
static void segment_end(struct hfp *h, uint64_t at)
{
    if (!h->segment) return;
    h->segment = 0;
    ++out.hfp.segments;
    out.hfp.audio_us += at - h->segment_at;
    if (h->lossy) ++out.hfp.lossy_segments;
    if (!h->tone.done) ++out.hfp.short_segments;
    struct row *r = row_at(at);
    if (r && r->hfp_segments < UINT8_MAX) ++r->hfp_segments;
}
static void hfp_event(struct hfp *h, const struct ss_classic_event *event, unsigned features, uint64_t at)
{
    struct hfp_totals *t = &out.hfp;
    struct row *r = row_at(at);
    switch (event->type) {
    case SS_CLASSIC_DISCOVERED:
        if (event->length >= sizeof(struct ss_classic_discovered)) {
            struct ss_classic_discovered d = {0};
            memcpy(&d, event->data, sizeof(d));
            if (!h->found || ((d.flags & SS_CLASSIC_FOUND_RSSI) && d.rssi > h->best_rssi)) {
                memcpy(h->peer.address, d.address, sizeof(h->peer.address));
                h->peer.page_scan_mode = d.page_scan_mode;
                h->peer.clock_offset = d.clock_offset;
                h->best_rssi = d.rssi;
                h->found = 1;
            }
        }
        break;
    case SS_CLASSIC_DISCOVERY_DONE:
        if (event->status || !h->found) fail(W_HFP, 8 | (uint32_t)(event->status ? event->status : 0x102u) << 8);
        else { h->discovered = 1; h->requested = 0; }
        break;
    /* The gateway serves for as long as the OS runs (sunstone_classic.h): a connection that ends gives DISCONNECTED
     * with restored SS_CLASSIC_RECONNECTING, then ENCRYPTED with the stored link key (restored 1) and CONNECTED again. */
    case SS_CLASSIC_ENCRYPTED:
        if (event->status || (event->restored && !t->outages)) fail(W_HFP, 4 | (uint32_t)event->status << 8);
        else if (!event->restored) ++t->encrypted;
        break;
    case SS_CLASSIC_BONDED:
        if (event->status || event->length != sizeof(struct ss_classic_bond)) fail(W_HFP, 5 | (uint32_t)event->status << 8);
        else ++t->bonded;
        break;
    case SS_CLASSIC_CONNECTED:
        if (event->status || t->encrypted != 1 || t->connected != t->outages) fail(W_HFP, 6 | (uint32_t)event->status << 8);
        else ++t->connected;
        break;
    case SS_CLASSIC_HFP_VOICE:
        if (!(features & SS_CLASSIC_HFP_VOICE_RECOGNITION) || event->status > 1 ||
            event->status != (t->voice_on == t->voice_off)) { fail(W_HFP, 13 | (uint32_t)event->status << 8); break; }
        if (event->status) {
            ++t->voice_on;
            h->activated_at = at;
            if (r && r->hfp_activations < UINT8_MAX) ++r->hfp_activations;
        } else {
            ++t->voice_off;
            segment_end(h, at);
            h->ending = 0;
        }
        break;
    case SS_CLASSIC_AUDIO_CONFIG:
        if (t->connected != t->outages + 1 || (event->status != 8000 && event->status != 16000) ||
            (t->rate && t->rate != event->status) || t->voice_on != t->voice_off + 1) { fail(W_HFP, 14 | (uint32_t)event->status << 8); break; }
        t->rate = event->status;
        ++t->audio_configs;
        raise_to(&t->activation_audio_max_us, clip32(at - h->activated_at));
        h->segment = 1;
        h->segment_at = h->last_frame_at = at;
        h->lossy = 0;
        h->tone = (struct tone){0};
        break;
    case SS_CLASSIC_HFP_PCM:
        if (t->connected != t->outages + 1 || !t->rate || (!event->status && !event->length)) { fail(W_HFP, 7 | (uint32_t)event->status << 8); break; }
        if (!h->segment) break;   /* audio after the application ended the segment, before the close */
        raise_to(&t->frame_gap_max_us, clip32(at - h->last_frame_at));
        if (r) raise_to(&r->hfp_gap_max_us, clip32(at - h->last_frame_at));
        h->last_frame_at = at;
        if (event->status) {
            h->lossy = 1;
            /* Empty with a count: the OS dropped that many for want of room. Otherwise one lost frame or damaged packet. */
            if (event->restored) {
                ++t->markers;
                t->dropped += event->restored;
                if (r) r->hfp_markers = saturate16(r->hfp_markers + 1u);
            } else {
                ++t->lost;
                if (r) r->hfp_lost = saturate16(r->hfp_lost + 1u);
            }
            /* The tone check wants contiguous audio: start it again. */
            if (!h->tone.done) h->tone = (struct tone){0};
            break;
        }
        ++t->frames;
        if (r) r->hfp_frames = saturate16(r->hfp_frames + 1u);
        tone_add(&h->tone, event->data, event->length);
        break;
    case SS_CLASSIC_DISCONNECTED:
        segment_end(h, at);
        if (event->restored == SS_CLASSIC_RECONNECTING && t->connected == t->outages + 1) {
            /* An outage: the activation in progress ends with the connection. */
            ++t->outages;
            t->outage_status = event->status;
            if (t->voice_on != t->voice_off) ++t->voice_off;
            h->ending = 0;
        } else if (event->status || event->restored) fail(W_HFP, 8 | (uint32_t)event->status << 8);
        else ++t->disconnected;
        break;
    default:
        fail(W_HFP, 9 | (uint32_t)event->type << 8);
        break;
    }
}
/* One pass of the gateway; 1 once it has nothing left to do. running: the run is not ending. */
static int hfp_poll(struct hfp *h, const struct fixture_input *peer, const struct ss_classic_peer *policy, int running,
                    uint64_t segment)
{
    struct hfp_totals *t = &out.hfp;
    struct ss_bluetooth_status controller = {0};
    if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED) {
        /* The failed step (enum fault in apps/os/bluetooth.c) in the top byte and the low half of its detail below; the
         * result keeps the whole detail, whose encoding uses all 32 bits (apps/os/bluetooth-classic.c). */
        out.bluetooth_fault_detail = controller.fault_detail;
        fail(W_HFP, 2 | controller.fault << 24 | (controller.fault_detail & 0xffffu) << 8);
    } else t->events_max = controller.events_max;
    struct ss_bluetooth_irq_wait wait;
    if (ss_bluetooth_irq_wait(&wait) == 1) {
        out.irq_wait_max_us = wait.max_us;
        out.irq_wait_hfp_max_us = wait.hfp_max_us;
        memcpy(out.irq_wait, wait.bins, sizeof out.irq_wait);
        memcpy(out.irq_wait_hfp, wait.hfp_bins, sizeof out.irq_wait_hfp);
    }
    if (h->segment) out.voice_refreshes += controller.encryption_refreshes - out.encryption_refreshes;
    out.encryption_refreshes = controller.encryption_refreshes;
    out.encryption_changes = controller.encryption_changes;
    if (!h->requested && running && active(W_HFP)) {
        if (!h->discovered) {
            struct ss_classic_discovery disc = {.periods = peer->inquiry_periods, .filter = SS_CLASSIC_FILTER_UUID};
            memcpy(disc.uuid, peer->uuid, sizeof(disc.uuid));
            h->best_rssi = INT8_MIN;
            h->requested = ss_classic_discover(&disc, 60000000u);
        } else {
            struct ss_classic_peer target = *policy;
            memcpy(target.address, h->peer.address, sizeof(target.address));
            target.page_scan_mode = h->peer.page_scan_mode;
            target.clock_offset = h->peer.clock_offset;
            h->requested = ss_classic_connect(&target, SS_CLASSIC_HFP_AG, NULL, 0, 0, 60000000u);
        }
        if (h->requested < 0) fail(W_HFP, 3 | (uint32_t)-h->requested << 8);
    }
    const struct ss_classic_event *event;
    while (h->requested > 0 && (event = ss_classic_event()) != NULL) {
        hfp_event(h, event, peer->features, now());
        if (ss_classic_event_release(event) != 1) fail(W_HFP, 10);
    }
    if (!t->voice_on && now() > h->setup_by) fail(W_HFP, 17);
    const int ok = active(W_HFP);
    /* End a segment after segment_ms, as mimus ends an activation after five seconds; at the end of the run end the
     * one open and then the connection. */
    if (h->segment && !h->ending && (now() - h->segment_at >= segment || !running || !ok)) h->ending = 1;
    if (h->ending == 1) {
        static const uint8_t off = 0;
        const int sent = ss_classic_send(&off, 1, CLOSE_US);
        if (sent < 0) fail(W_HFP, 15 | (uint32_t)-sent << 8);
        else if (sent) h->ending = 2;
    }
    if (!running && ok && !h->closing && !h->segment && !h->ending && h->requested > 0 && t->connected &&
        t->voice_on == t->voice_off) {
        h->closing = ss_classic_disconnect(CLOSE_US);
        if (h->closing != 1) fail(W_HFP, 11 | (uint32_t)h->closing << 8);
    }
    if (t->disconnected) return 1;
    if (!active(W_HFP)) {
        /* The gateway no longer ends the segment, whose end time would otherwise keep waking the main loop. */
        segment_end(h, now());
        if (!h->requested || !t->connected || h->closing) return 1;
        h->closing = ss_classic_disconnect(CLOSE_US);
        return h->closing != 1;
    }
    /* The run ended before the peer connected: nothing to close. */
    return !running && !t->connected;
}

/* --- GPU: vector-add jobs one after another (apps/queue-add) ------------------------------------------------------ */
struct gpu {
    int running, closed;
    struct gpu_queue_context context;
    struct gpu_queue_job job;
    uint32_t *input;
    const volatile uint32_t *output;
    uint32_t sequence;
    uint64_t submitted;
};
static void gpu_open(struct gpu *g)
{
    /* The CPU fills the input, which the GPU reads; the GPU writes the output, which the CPU only reads. Each takes one
     * 2 MiB block, the queue's lease unit (GPU_QUEUE_LEASE_ALIGN). */
    void *in, *output;
    int rc;
    if ((rc = ss_memory_acquire(GPU_ELEMENTS * 8u, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &in)) != SS_MEMORY_OK ||
        (rc = ss_memory_acquire(GPU_ELEMENTS * 4u, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &output)) != SS_MEMORY_OK) {
        fail(W_GPU, 1 | (uint32_t)-rc << 8);
        return;
    }
    g->input = in;
    g->output = output;
    const struct gpu_queue_context_config config = {
        .job_us = GPU_JOB_US, .program = &gpu_queue_program, .lease_count = 2,
        .lease = {{.address = (uintptr_t)output}, {.address = (uintptr_t)in}}
    };
    struct gpu_queue_lease_info info[2];
    if ((rc = gpu_queue_context_create(&config, GPU_WAIT_TICKS, &g->context, info)) != GPU_QUEUE_OK) {
        fail(W_GPU, 2 | (uint32_t)rc << 8);
        return;
    }
    if (info[0].address != (uintptr_t)output || info[1].address != (uintptr_t)in) { fail(W_GPU, 3); return; }
    g->job = (struct gpu_queue_job){
        .bindings = 2, .argument_bytes = sizeof(uint32_t), .groups = {3, 1, 1},
        .binding = {{.lease = 0, .sync_bytes = GPU_ELEMENTS * 4u}, {.lease = 1, .sync_bytes = GPU_ELEMENTS * 8u}}
    };
    for (unsigned i = 0; i < sizeof(uint32_t); ++i) g->job.arguments[i] = (unsigned char)(GPU_ELEMENTS >> (8u * i));
}
static void gpu_poll(struct gpu *g, int start)
{
    struct gpu_totals *t = &out.gpu;
    if (g->running) {
        struct gpu_queue_record record;
        const int rc = gpu_queue_wait(g->context, &record, 0);
        if (rc == GPU_QUEUE_TIMEOUT) return;
        const uint64_t at = now();
        g->running = 0;
        if (rc != GPU_QUEUE_OK || record.sequence != g->sequence) { fail(W_GPU, 5 | (uint32_t)rc << 8); return; }
        struct row *r = row_at(at);
        ++t->jobs;
        if (r) ++r->gpu_jobs;
        if (record.result != GPU_QUEUE_OK) {
            ++t->failures;
            if (r) ++r->gpu_failures;
            /* A fault leaves the service recovering (gpu_queue.h): the worker stops here, with the record's detail. */
            if (record.result == GPU_QUEUE_FAULT) { fail(W_GPU, 6 | (uint32_t)record.detail << 8); return; }
        } else {
            /* Every job rotates the vectors by one element, so the previous job's output fails (apps/queue-add). */
            unsigned wrong = 0;
            for (unsigned i = 0; i < GPU_ELEMENTS; ++i)
                wrong += g->output[i] != 4u * ((i + g->sequence - 1) % GPU_ELEMENTS) + 8u;
            if (wrong) { ++t->mismatches; if (r) ++r->gpu_failures; }
        }
        raise_to(&t->kick_max_us, record.kick_to_done_us);
        raise_to(&t->collect_max_us, clip32(at - g->submitted));
        t->kick_sum_us += record.kick_to_done_us;
        if (r) raise_to(&r->gpu_max_us, record.kick_to_done_us);
        log2_add(H_GPU, record.kick_to_done_us);
    }
    if (!start || !active(W_GPU)) return;
    const uint32_t sequence = g->sequence + 1;
    for (unsigned i = 0; i < GPU_ELEMENTS; ++i) {
        const unsigned at = (i + sequence - 1) % GPU_ELEMENTS;
        g->input[i] = UINT32_MAX - 3u * at;
        g->input[GPU_ELEMENTS + i] = 7u * at + 9u;
    }
    g->job.sequence = sequence;
    const int rc = gpu_queue_submit(g->context, &g->job);
    /* PARKED: the OS closed the device for thermal throttling; BUSY: no free slot. Neither queued the job: the next
     * pass submits it again. */
    if (rc == GPU_QUEUE_PARKED) { ++t->parked; return; }
    if (rc == GPU_QUEUE_BUSY) { ++t->busy; return; }
    if (rc != GPU_QUEUE_OK) { fail(W_GPU, 4 | (uint32_t)rc << 8); return; }
    g->sequence = sequence;
    g->submitted = now();
    g->running = 1;
}

/* --- DMA: 4 KiB RAM copies one after another (apps/latency/native.c) --------------------------------------------- */
enum { DMA_OPEN, DMA_FILL, DMA_SUBMIT, DMA_WAIT, DMA_REAP, DMA_CLOSE, DMA_RETIRE, DMA_DONE };
struct dma { struct ss_dma_buffers buffers; unsigned stage; uint32_t number; uint64_t submitted; };
static uint8_t dma_byte(uint32_t number, uint32_t i) { return (uint8_t)(i * 13u + (i >> 8) + number * 101u); }
/* 1 while a copy or the close is in flight. */
static int dma_poll(struct dma *d, int start)
{
    if (d->stage == DMA_DONE || out.worker[W_DMA].state != W_RUNNING) return 0;
    struct dma_totals *t = &out.dma;
    int r = 0;
    switch (d->stage) {
    case DMA_OPEN:
        r = ss_dma_open(&d->buffers);
        if (r == 1) {
            if (!d->buffers.bytes) { fail(W_DMA, 0x10); return 0; }
            t->copy_bytes = d->buffers.bytes;
            d->stage = start ? DMA_FILL : DMA_CLOSE;
        } else if (r < 0) {
            /* No copy service: the OS does not own DMA0 in this boot (apps/os/dma-open.c, os_dma_owned), so
             * ss_dma_owner_stats finds no constructed service. */
            struct ss_dma_owner_stats stats;
            if (!ss_dma_owner_stats(&stats)) { out.worker[W_DMA].state = W_NOT_AVAILABLE; d->stage = DMA_DONE; return 0; }
        }
        break;
    case DMA_FILL: {
        if (!start) { d->stage = DMA_CLOSE; break; }
        uint8_t *source = d->buffers.source, *destination = d->buffers.destination;
        for (uint32_t i = 0; i < d->buffers.bytes; ++i) { source[i] = dma_byte(d->number, i); destination[i] = 0; }
        d->stage = DMA_SUBMIT;
        break;
    }
    case DMA_SUBMIT:
        r = ss_dma_submit();
        if (r == 1) { d->submitted = now(); d->stage = DMA_WAIT; }
        break;
    case DMA_WAIT:
        r = ss_dma_complete();
        if (r == 1) {
            const uint64_t at = now();
            const uint8_t *data = d->buffers.destination;
            unsigned wrong = 0;
            for (uint32_t i = 0; i < d->buffers.bytes; ++i) wrong += data[i] != dma_byte(d->number, i);
            ++d->number;
            ++t->copies;
            t->bytes += d->buffers.bytes;
            const uint32_t took = clip32(at - d->submitted);
            raise_to(&t->max_us, took);
            log2_add(H_DMA, took);
            struct row *row = row_at(at);
            if (row) { ++row->dma_copies; raise_to(&row->dma_max_us, took); }
            if (wrong) { ++t->mismatches; if (row) ++row->dma_mismatches; }
            d->stage = DMA_REAP;
        }
        break;
    case DMA_REAP:
        r = ss_dma_reap();
        if (r == 1) d->stage = start ? DMA_FILL : DMA_CLOSE;
        break;
    case DMA_CLOSE:
        r = ss_dma_close();
        if (r == 1) d->stage = DMA_RETIRE;
        break;
    case DMA_RETIRE:
        r = ss_dma_retire();
        if (r == 1) d->stage = DMA_DONE;
        break;
    default:
        break;
    }
    if (r < 0) { fail(W_DMA, 0x20 | d->stage); d->stage = DMA_DONE; }
    return d->stage != DMA_DONE && d->stage != DMA_FILL;
}

/* --- I2S capture: the configured frame count, one sequence after another --------------------------------------- */
/* Each sequence starts the stream, takes the open's frame count into the capture buffer and stops it
 * (apps/os/audio.c capture_step), so the buffer cannot overrun; what is measured is each capture's time against its
 * frames' duration (expected_us) and its samples. */
struct capture { int running; uint32_t sequence; uint64_t started; };
static void capture_open(uint32_t frames, uint32_t rate)
{
    struct capture_totals *t = &out.capture;
    t->rate_hz = rate;
    t->frames_each = frames;
    t->expected_us = rate ? (uint32_t)((uint64_t)frames * 1000000u / rate) : 0;
    if (!rate) { fail(W_CAPTURE, 4); return; }  /* the configuration names no capture rate */
    const struct ss_audio_format format = {rate, 1, 16, frames, frames};
    /* The open allocates the buffer and starts the I2S service; a board without the microphone path fails it. */
    if (ss_capture_open(&format) != 1) out.worker[W_CAPTURE].state = W_NOT_AVAILABLE;
}
/* 1 while a capture is in flight. */
static int capture_poll(struct capture *c, int start)
{
    struct capture_totals *t = &out.capture;
    if (c->running) {
        void *pcm;
        size_t bytes;
        const int got = ss_capture(c->sequence, &pcm, &bytes);
        if (!got) return 1;
        const uint64_t at = now();
        c->running = 0;
        struct row *r = row_at(at);
        if (got < 0) {
            ++t->failures;
            if (r) r->capture_failures = saturate16(r->capture_failures + 1u);
            fail(W_CAPTURE, 2 | c->sequence << 8);
            return 0;
        }
        const int16_t *samples = pcm;
        const uint32_t frames = (uint32_t)(bytes / sizeof(int16_t));
        uint32_t nonzero = 0;
        for (uint32_t i = 0; i < frames; ++i) nonzero += samples[i] != 0;
        const uint32_t took = clip32(at - c->started);
        ++t->captures;
        t->frames += frames;
        t->nonzero += nonzero;
        raise_to(&t->max_us, took);
        log2_add(H_CAPTURE, took);
        if (r) {
            r->captures = saturate16(r->captures + 1u);
            r->capture_frames += frames;
            r->capture_nonzero += nonzero;
            raise_to(&r->capture_max_us, took);
        }
    }
    if (!start || !active(W_CAPTURE)) return 0;
    void *pcm;
    size_t bytes;
    const uint32_t sequence = c->sequence + 1;
    const int got = ss_capture(sequence, &pcm, &bytes);
    if (got < 0) { ++t->failures; fail(W_CAPTURE, 3 | sequence << 8); return 0; }
    c->sequence = sequence;
    c->started = now();
    c->running = 1;
    return 1;
}

/* --- USB host: each class through its own call ------------------------------------------------------------------ */
/* Storage reads sectors 0..USB_SECTORS-1 in turn, one at a time. Every mass-storage device has those 32 KiB, and the
 * application never writes the device, so a sector's second and later reads must hash as its first did. The input
 * queue holds USB_EVENTS events: a boot-protocol device reports at most every 1 ms (a 1 ms interrupt interval), and the
 * main task is away at most one 100 ms wait, so 128 cover it with room. The serial identity is read once a second; the
 * camera's frames are released as soon as they are acquired (one published frame, the default the first acquire
 * opens). A class whose device is absent answers SS_USB_NO_DEVICE and is recorded by its zero counts, not as a
 * failure: the board runs with whatever is plugged in. */
#define USB_SECTORS 64u
#define USB_EVENTS 128u
struct usb {
    uint32_t sector, failed_row;
    int reading;
    uint64_t started, next_identity, attachment;
    uint32_t hash[USB_SECTORS];
    uint8_t seen[USB_SECTORS];
    uint8_t data[512];
};
static uint32_t fnv(const uint8_t *data, size_t bytes)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < bytes; ++i) h = (h ^ data[i]) * 16777619u;
    return h;
}
/* The input queue's open starts the USB host; a host that does not open (on this board, or failed) is not available. */
static void usb_open(struct usb *u)
{
    u->failed_row = UINT32_MAX;
    if (ss_input_open(USB_EVENTS) != 1) out.worker[W_USB].state = W_NOT_AVAILABLE;
}
/* 1 while a storage read is in flight. */
static int usb_poll(struct usb *u, int start, uint64_t at)
{
    struct usb_totals *t = &out.usb;
    struct row *r = row_at(at);
    if (u->reading) {
        const int got = ss_storage_read(u->sector, u->data);
        if (!got) {
            if (at - u->started > JOB_TIMEOUT_US) { u->reading = 0; ++t->storage_failures; fail(W_USB, 3 | u->sector << 8); }
            return u->reading;
        }
        u->reading = 0;
        if (got == SS_USB_NO_DEVICE) u->failed_row = out.rows;  /* no stick: asked again in the next row */
        else if (got < 0) {
            /* Counted, then tried again in the next row, not every pass. */
            ++t->storage_failures;
            u->failed_row = out.rows;
        } else {
            const uint32_t took = clip32(now() - u->started), h = fnv(u->data, sizeof u->data);
            if (u->seen[u->sector] && u->hash[u->sector] != h) { ++t->storage_mismatches; fail(W_USB, 4 | u->sector << 8); }
            u->seen[u->sector] = 1;
            u->hash[u->sector] = h;
            ++t->storage_reads;
            t->storage_bytes += sizeof u->data;
            raise_to(&t->storage_max_us, took);
            if (r) r->usb_reads = saturate16(r->usb_reads + 1u);
            u->sector = (u->sector + 1) % USB_SECTORS;
        }
    }
    if (!active(W_USB)) return 0;
    if (start && u->failed_row != out.rows) {
        u->started = now();
        const int got = ss_storage_read(u->sector, u->data);
        if (got == SS_USB_HOST_FAILED) { fail(W_USB, 6); return 0; }  /* the host failed: no device will attach */
        if (got == SS_USB_NO_DEVICE) u->failed_row = out.rows;
        else if (got < 0) { ++t->storage_failures; u->failed_row = out.rows; }
        else u->reading = 1;  /* a 1 here is collected by the next pass's repeated call */
    }
    {
        struct ss_input_event event;
        while (ss_input_event(&event) == 1) ++t->input_events;
    }
    if (at >= u->next_identity) {
        u->next_identity = at + 1000000u;
        struct ss_usb_serial_identity identity;
        if (ss_usb_serial_identity(&identity) == 1) {
            if (identity.attachment != u->attachment) { u->attachment = identity.attachment; ++t->serial_attachments; }
            t->serial_halts = identity.halts;
        }
    }
    {
        struct ss_usb_camera_frame frame;
        if (ss_usb_camera_acquire(&frame) == 1) {
            ++t->camera_frames;
            t->camera_bytes += frame.bytes;
            if (r) r->usb_frames = saturate16(r->usb_frames + 1u);
            if (ss_usb_camera_release(frame.token) != 1) { ++t->camera_failures; fail(W_USB, 5); }
        }
    }
    return u->reading;
}
static void usb_close(void)
{
    uint64_t dropped = 0;
    if (ss_input_dropped(&dropped) == 1) out.usb.input_dropped = clip32(dropped);
}

/* --- storage: a rolling file and the result file, once a row --------------------------------------------------- */
#define ROLL_PATH "/all-services-roll.bin"
#define RESULT_PATH "/all-services.bin"
/* The result rounded up to a sector; the rolling file is the same size, so a row writes and reads back two result-sized
 * files, each one flush. */
#define STORAGE_BYTES ((sizeof(struct result) + 511u) & ~(size_t)511u)
static uint8_t storage_buffer[STORAGE_BYTES];
static StaticTask_t storage_tcb;
/* 32 KiB stack for the storage workload task. */
#define STORAGE_STACK_WORDS (32u * 1024u / sizeof(StackType_t))
static StackType_t storage_stack[STORAGE_STACK_WORDS];
static atomic_uint storage_final, storage_final_done;

static uint8_t roll_byte(uint32_t row, size_t i) { return (uint8_t)(i * 7u + (i >> 9) * 3u + row * 151u); }
static int write_file(const char *path, const void *data, size_t bytes)
{
    const int fd = ss_file_open(path, SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    if (fd < 0) return fd;
    const long put = ss_file_write(fd, 0, data, bytes);
    const int closed = ss_file_close(fd);
    if (put < 0) return (int)put;
    if (closed) return closed;
    return put == (long)bytes ? 0 : -1;
}
static int read_file(const char *path, void *data, size_t bytes)
{
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return fd;
    const long got = ss_file_read(fd, 0, data, bytes);
    const int closed = ss_file_close(fd);
    if (got < 0) return (int)got;
    if (closed) return closed;
    return got == (long)bytes ? 0 : -1;
}
static void storage_failed(struct row *r, int error)
{
    ++out.storage.failures;
    out.storage.last_error = error;
    if (r) r->storage_failures = saturate16(r->storage_failures + 1u);
    if (out.worker[W_STORAGE].state == W_RUNNING)
        out.worker[W_STORAGE] = (struct worker){W_FAILED, (uint32_t)-error, now()};
}
static void storage_row_write(uint32_t index)
{
    struct storage_totals *t = &out.storage;
    struct row *r = &out.row[index % ROWS];
    for (size_t i = 0; i < STORAGE_BYTES; ++i) storage_buffer[i] = roll_byte(index, i);
    const uint64_t begin = now();
    int rc = write_file(ROLL_PATH, storage_buffer, STORAGE_BYTES);
    const uint64_t written = now();
    if (rc) { storage_failed(r, rc); return; }
    memset(storage_buffer, 0, STORAGE_BYTES);
    rc = read_file(ROLL_PATH, storage_buffer, STORAGE_BYTES);
    const uint64_t read = now();
    if (rc) { storage_failed(r, rc); return; }
    unsigned wrong = 0;
    for (size_t i = 0; i < STORAGE_BYTES; ++i) wrong += storage_buffer[i] != roll_byte(index, i);
    ++t->writes;
    if (wrong) ++t->mismatches;
    const uint32_t write_us = clip32(written - begin), read_us = clip32(read - written);
    raise_to(&t->write_max_us, write_us);
    raise_to(&t->read_max_us, read_us);
    log2_add(H_STORAGE, write_us);
    r->storage_writes = saturate16(r->storage_writes + 1u);
    if (wrong) r->storage_failures = saturate16(r->storage_failures + 1u);
    raise_to(&r->storage_write_us, write_us);
    raise_to(&r->storage_read_us, read_us);
    /* The result as it stands, so that a resident run that is never stopped cleanly still leaves its rows on the card. */
    if ((rc = write_file(RESULT_PATH, &out, sizeof out)) != 0) storage_failed(r, rc);
    else ++t->result_writes;
}
static void storage_main(void *unused)
{
    (void)unused;
    struct storage_totals *t = &out.storage;
    t->bytes_each = (uint32_t)STORAGE_BYTES;
    t->mounted = ss_storage_mounted();
    /* 2 writable; 1 read-only: the card has no partition the write fence can open (apps/os/sd_owner.c). */
    if (t->mounted != 2) out.worker[W_STORAGE].state = W_NOT_AVAILABLE;
    uint32_t written = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint32_t rows = atomic_load_explicit(&storage_row, memory_order_acquire);
        if (active(W_STORAGE) && rows > written && !atomic_load_explicit(&storage_final, memory_order_acquire)) {
            written = rows;
            storage_row_write(rows - 1);
        }
        if (atomic_load_explicit(&storage_final, memory_order_acquire) &&
            !atomic_load_explicit(&storage_final_done, memory_order_relaxed)) {
            unsigned done = 1;
            if (active(W_STORAGE)) {
                if (!t->writes || t->mismatches) out.worker[W_STORAGE] = (struct worker){W_FAILED, 12, now()};
                else out.worker[W_STORAGE].state = W_DONE;
                /* The status bit of a storage failure is the main task's to set; the file is written as it stands. */
                const int rc = write_file(RESULT_PATH, &out, sizeof out);
                if (rc) { t->last_error = rc; done = 2; } else ++t->result_writes;
            }
            atomic_store_explicit(&storage_final_done, done, memory_order_release);
        }
    }
}
/* FLAG_READ_BACK: the result an earlier run left on the volume; nothing else runs. */
static _Noreturn void read_back(void)
{
    if (ss_storage_mounted() < 1) ss_fail_value(0xf30, (uint32_t)-ss_storage_mounted());
    const int rc = read_file(RESULT_PATH, &out, sizeof out);
    if (rc) ss_fail_value(0xf31, (uint32_t)-rc);
    ss_finish(&out, sizeof out);
}

/* --- Wi-Fi: counters from the station worker into the rows ------------------------------------------------------ */
struct wifi_seen { uint64_t tx, rx, errors, bad; };
static void wifi_take(struct wifi_seen *seen, uint64_t at)
{
    const uint64_t tx = atomic_load_explicit(&station.tx_bytes, memory_order_relaxed),
                   rx = atomic_load_explicit(&station.rx_bytes, memory_order_relaxed),
                   errors = atomic_load_explicit(&station.errors, memory_order_relaxed),
                   bad = atomic_load_explicit(&station.bad, memory_order_relaxed);
    const uint32_t rtt = atomic_exchange_explicit(&station.rtt_max_us, 0, memory_order_relaxed);
    struct row *r = row_at(at);
    if (r) {
        r->wifi_tx_bytes += (uint32_t)(tx - seen->tx);
        r->wifi_rx_bytes += (uint32_t)(rx - seen->rx);
        r->wifi_errors = saturate16(r->wifi_errors + (uint32_t)(errors - seen->errors));
        r->wifi_bad = saturate16(r->wifi_bad + (uint32_t)(bad - seen->bad));
        raise_to(&r->wifi_rtt_max_us, rtt);
    }
    *seen = (struct wifi_seen){tx, rx, errors, bad};
    if (atomic_load_explicit(&station.state, memory_order_acquire) == ST_FAILED)
        fail(W_WIFI, 0x100 | atomic_load_explicit(&station.detail, memory_order_relaxed));
}
static int wifi_closed(void)
{
    const unsigned state = atomic_load_explicit(&station.state, memory_order_acquire);
    return state == ST_CLOSED || state == ST_FAILED;
}

void all_services_init(void)
{
    /* An A76 core of its own, below the OS's service tasks, with a 32 KiB guarded main stack.
     * The progress window is the end's need (END_US): the HFP close and the final write report no progress. */
    ss_main_task(2, 65536, SS_CORE(6));
    ss_progress_window(END_US);
}

/* One input file, whole. Small records go to the caller's buffer; the graph pack and the vectors to memory taken from
 * the ledger for their length. 0, or the negated errno of the step that failed. */
static int input_read(const char *path, void *data, size_t bytes)
{
    uint64_t size = 0;
    int directory = 0;
    const int rc = ss_file_stat(path, &size, &directory);
    if (rc) return rc;
    if (directory || size != bytes) return -1;
    return read_file(path, data, bytes);
}
static int input_load(const char *path, struct ss_span *span)
{
    uint64_t size = 0;
    int directory = 0;
    int rc = ss_file_stat(path, &size, &directory);
    if (rc) return rc;
    if (directory || !size) return -1;
    void *base = NULL;
    if (ss_memory_acquire(size, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &base) != SS_MEMORY_OK) return -2;
    if ((rc = read_file(path, base, (size_t)size)) != 0) return rc;
    *span = (struct ss_span){base, (size_t)size};
    return 0;
}

/* A login for the whole run, as apps/ssh-shell serves it: one TCP connection opening at a time, and TCP rings for the
 * network stack's 300 Mbit/s target at the 5 ms round trip of the SSH test link. The service listens once the network is
 * up, so a board without a network runs on without it, and a refusal, which the
 * service logs, leaves the other workers running. */
#define SSH_TCP_BUFFER_BYTES (300000000u / 8u / 1000u * 5u)
static void ssh_serve(void)
{
    struct ss_span keys = {0};
    const int given = !input_load("/input/authorized_keys", &keys);
    const struct ss_ssh ssh = {.pending_opens = 1, .tcp_buffer_bytes = SSH_TCP_BUFFER_BYTES, .files = 1,
        .authorized_keys = keys.base, .authorized_keys_bytes = given ? keys.bytes : 0, .card_identity = !given,
        .history_bytes = 512, .refresh_us = 250000};
    (void)ss_ssh_serve(&ssh);
}

void all_services_main(void)
{
    const uint64_t started = now();
    int rc;
    static struct config configuration;
    if ((rc = input_read("/input/config", &configuration, sizeof configuration)) != 0) ss_fail_value(0xf01, (uint32_t)-rc);
    const struct config *config = &configuration;
    if (config->magic == CONFIG_MAGIC && config->flags == FLAG_READ_BACK) read_back();
    const unsigned inputs = config->inputs;
    if (config->magic != CONFIG_MAGIC || (inputs & ~(unsigned)(INPUT_NPU | INPUT_HFP | INPUT_LAN)) ||
        ((inputs & INPUT_HFP) && !config->segment_ms) ||
        ((inputs & INPUT_LAN) && !config->wifi_period_us) || config->flags) ss_fail_value(0xf01, 1);
    static struct ss_span model_span, vector_span;
    const struct ss_span *models = NULL, *vectors = NULL;
    if (inputs & INPUT_NPU) {
        if (input_load("/input/models", &model_span) || input_load("/input/vectors", &vector_span)) ss_fail_value(0xf01, 6);
        models = &model_span; vectors = &vector_span;
    }
    static struct fixture_input peer_record;
    const struct fixture_input *peer = NULL;
    if (inputs & INPUT_HFP) {
        if (input_read("/input/hfp-peer", &peer_record, sizeof peer_record)) ss_fail_value(0xf01, 2);
        peer = &peer_record;
        if (!peer->rfcomm_channel || peer->reconnects ||
            peer->features != (SS_CLASSIC_HFP_WIDEBAND | SS_CLASSIC_HFP_VOICE_RECOGNITION)) ss_fail_value(0xf01, 3);
    }
    static struct lan_peer lan_record;
    const struct lan_peer *lan = NULL;
    if (inputs & INPUT_LAN) {
        if (input_read("/input/lan-peer", &lan_record, sizeof lan_record)) ss_fail_value(0xf01, 4);
        lan = &lan_record;
        if (!lan->port) ss_fail_value(0xf01, 5);
    }

    out.tag = RESULT_TAG;
    out.version = 4;
    out.snapshot_seconds = ROW_SECONDS;
    out.main_core = ss_main_core();
    out.capture_frames = config->capture_frames;
    /* Every worker with what it needs runs; a service that does not open marks its worker not available at its open
     * (npu_open, capture_open, dma_poll, storage_main). */
    out.worker[W_NPU].state = models ? W_RUNNING : W_NO_INPUT;
    out.worker[W_HFP].state = peer ? W_RUNNING : W_NO_INPUT;
    out.worker[W_GPU].state = W_RUNNING;
    out.worker[W_DMA].state = W_RUNNING;
    out.worker[W_CAPTURE].state = config->capture_frames ? W_RUNNING : W_NO_INPUT;
    out.worker[W_WIFI].state = lan ? W_RUNNING : W_NO_INPUT;
    out.worker[W_STORAGE].state = W_RUNNING;
    out.worker[W_USB].state = W_RUNNING;
    {
        /* An A55 core other than the service core: the task mostly waits for the card's owner. */
        const uint32_t cores = ss_worker_cores() & SS_CORES_A55 & ~SS_CORE(0);
        if (!cores) ss_fail_value(0xf02, ss_worker_cores());
        storage_task = ss_task_create_static_affinity_set(storage_main, "all-storage", STORAGE_STACK_WORDS, NULL, 2,
                                                          storage_stack, &storage_tcb, cores & (~cores + 1u));
        if (!storage_task) ss_fail_value(0xf02, 0);
    }

    ssh_serve();

    while (!ss_clock_ready()) { ss_progress(); vTaskDelay(1); }
    ss_clock_info(out.clock, sizeof out.clock);
    struct npu npu = {0};
    if (models) npu_open(&npu, models, vectors);
    struct gpu gpu = {0};
    if (active(W_GPU)) gpu_open(&gpu);
    struct capture capture = {0};
    if (active(W_CAPTURE)) capture_open(config->capture_frames, config->capture_hz);
    struct dma dma = {0};
    static struct usb usb;  /* static: its sector buffer and hashes stay off the main task's stack */
    if (active(W_USB)) usb_open(&usb);
    struct wifi_seen wifi_seen = {0};
    if (active(W_WIFI)) {
        station.peer = (uint32_t)lan->address[0] << 24 | (uint32_t)lan->address[1] << 16 |
                       (uint32_t)lan->address[2] << 8 | lan->address[3];
        station.port = lan->port;
        memcpy(station.token, lan->token, sizeof station.token);
        station.payload = STATION_PAYLOAD_BYTES;
        station.period_us = config->wifi_period_us;
        const uint32_t records = STATION_RING_US / config->wifi_period_us;
        station.ring_bytes = (records < 2 ? 2 : records) * STATION_RECORD_BYTES;
        out.wifi.period_us = station.period_us;
        out.wifi.payload_bytes = station.payload;
        out.wifi.ring_bytes = station.ring_bytes;
        atomic_store_explicit(&station.requested, 1, memory_order_release);
        const TaskHandle_t client = atomic_load_explicit(&station.client_task, memory_order_acquire);
        if (client) xTaskNotifyGive(client);
    }
    const struct ss_classic_peer policy = peer ? (struct ss_classic_peer){.allow_just_works = 1, .minimum_security = 2,
        .hfp_rfcomm_channel = peer->rfcomm_channel, .hfp_features = peer->features} : (struct ss_classic_peer){0};

    /* The run: the parts are ready. Rows start here; the HFP connection's own setup is inside the run. */
    struct hfp h = {0};
    const uint64_t window = (uint64_t)config->seconds * 1000000u, segment = (uint64_t)config->segment_ms * 1000u;
    out.begin_us = now();
    h.setup_by = out.begin_us + SETUP_US;
    rows_advance(out.begin_us);
    uint64_t next_thermal = out.begin_us, last_loop = out.begin_us, wifi_stop_by = 0, end_by = 0;
    int running = 1, hfp_done = !active(W_HFP), dma_busy = 0, capture_busy = 0, usb_busy = 0;
    for (;;) {
        const uint64_t at = now();
        if (running) {
            raise_to(&out.loop_gap_max_us, clip32(at - last_loop));
            struct row *r = row_at(at);
            if (r) raise_to(&r->loop_gap_max_us, clip32(at - last_loop));
        }
        last_loop = at;
        rows_advance(at);
        /* Snapshot times are whole rows, so a row's start wakes the task for them. */
        if (running) pools_sample(at);
        /* Only the window ends the run; with seconds 0 it runs until the OS's stop parks it. */
        if (running && window && at >= out.begin_us + window) {
            out.end_reason = END_WINDOW;
            running = 0;
            atomic_store_explicit(&station.stop, 1, memory_order_release);
            wifi_stop_by = at + WIFI_CLOSE_US;
            /* The end's bound: the HFP close is the longest step (CLOSE_US); a worker still closing then fails. */
            end_by = at + CLOSE_US;
        }
        if (at >= next_thermal) {
            sample_thermal(at);
            next_thermal += 1000000u;
            if (next_thermal <= at) next_thermal = at + 1000000u;
        }
        npu_poll(&npu, running);
        gpu_poll(&gpu, running);
        dma_busy = dma_poll(&dma, running);
        capture_busy = capture_poll(&capture, running);
        usb_busy = usb_poll(&usb, running, at);
        wifi_take(&wifi_seen, at);
        if (!hfp_done) hfp_done = hfp_poll(&h, peer, &policy, running, segment);
        if (!running && !npu.running && !gpu.running && (!dma_busy || !active(W_DMA)) && !capture_busy && !usb_busy && hfp_done &&
            (!active(W_WIFI) || wifi_closed() || at >= wifi_stop_by))
            break;
        if (!running && at >= end_by) {
            if (!hfp_done) fail(W_HFP, 0x30);
            if (gpu.running) { gpu.running = 0; fail(W_GPU, 0x30); }
            if (dma_busy) fail(W_DMA, 0x30 | dma.stage << 8);
            if (capture_busy) fail(W_CAPTURE, 0x30);
            if (usb_busy) fail(W_USB, 0x30);
            break;
        }
        ss_progress();
        /* A job in flight is polled every POLL_US; Classic events, GPU and DMA completions wake the task early. */
        uint64_t wake = (npu.running || gpu.running || dma_busy || capture_busy || usb_busy || !running) ? now() + POLL_US : now() + 100000u;
        if (next_thermal < wake) wake = next_thermal;
        const uint64_t row_end = out.begin_us + out.rows * ROW_US;
        if (row_end < wake) wake = row_end;
        if (h.segment && h.segment_at + segment < wake) wake = h.segment_at + segment;
        if (running && window && out.begin_us + window < wake) wake = out.begin_us + window;
        ss_wait_until(wake);
    }
    /* An NPU job in flight ends within its own timeout (JOB_TIMEOUT_US). */
    while (npu.running) { npu_poll(&npu, 0); ss_progress(); ss_wait_until(now() + POLL_US); }
    out.end_us = now();
    const int closed = npu_close();
    if (closed != 1 && closed != -1) fail(W_NPU, 21 | (uint32_t)closed << 8);
    if (closed == -1 && active(W_NPU)) fail(W_NPU, 22);
    if (gpu.context.generation || gpu.context.client) {
        const int rc = gpu_queue_close(gpu.context, GPU_WAIT_TICKS);
        if (rc != GPU_QUEUE_OK) fail(W_GPU, 7 | (uint32_t)rc << 8);
    }
    usb_close();
    /* Wi-Fi totals. */
    out.wifi.tx_bytes = atomic_load_explicit(&station.tx_bytes, memory_order_relaxed);
    out.wifi.rx_bytes = atomic_load_explicit(&station.rx_bytes, memory_order_relaxed);
    out.wifi.sent = atomic_load_explicit(&station.sent, memory_order_relaxed);
    out.wifi.echoed = atomic_load_explicit(&station.echoed, memory_order_relaxed);
    out.wifi.errors = clip32(atomic_load_explicit(&station.errors, memory_order_relaxed));
    out.wifi.bad = clip32(atomic_load_explicit(&station.bad, memory_order_relaxed));
    out.wifi.rtt_max_us = atomic_load_explicit(&station.rtt_max_total, memory_order_relaxed);
    out.wifi_outages = atomic_load_explicit(&station.outages, memory_order_relaxed);
    for (unsigned i = 0; i < LOG2_BINS; ++i)
        out.histogram[H_WIFI][i] = atomic_load_explicit(&station.histogram[i], memory_order_relaxed);
    if (active(W_WIFI) && !wifi_closed()) fail(W_WIFI, 0x200 | atomic_load_explicit(&station.state, memory_order_relaxed));

    /* Each running worker's checks: it did work, and nothing it checked was wrong. Lost Wi-Fi echoes and lost HFP frames
     * are measurements of the air, not failures. */
    const struct hfp_totals *t = &out.hfp;
    if (active(W_NPU) && (!out.npu.jobs || out.npu.mismatches)) fail(W_NPU, 12);
    if (active(W_HFP) && (t->encrypted != 1 || t->connected < t->outages || t->connected > t->outages + 1 ||
                          t->disconnected != 1 || !t->segments || t->tone_failed)) fail(W_HFP, 12);
    if (active(W_GPU) && (!out.gpu.jobs || out.gpu.failures || out.gpu.mismatches)) fail(W_GPU, 12);
    if (active(W_DMA) && (!out.dma.copies || out.dma.mismatches)) fail(W_DMA, 12);
    if (active(W_CAPTURE) && !out.capture.captures) fail(W_CAPTURE, 12);
    if (active(W_USB) && out.usb.storage_failures) fail(W_USB, 12);
    /* No USB device attached in the whole run: the worker measured nothing, so it is not available on this board. */
    if (active(W_USB) && !out.usb.storage_reads && !out.usb.input_events && !out.usb.serial_attachments &&
        !out.usb.camera_frames) out.worker[W_USB].state = W_NOT_AVAILABLE;
    if (active(W_WIFI) && (!out.wifi.echoed || out.wifi.errors || out.wifi.bad)) fail(W_WIFI, 12);
    for (unsigned w = 0; w < WORKERS; ++w)
        if (w != W_STORAGE && out.worker[w].state == W_RUNNING) out.worker[w].state = W_DONE;
    out.elapsed_us = now() - started;
    if (storage_task) {
        /* The storage task's final check and the result file, within the end's budget. */
        atomic_store_explicit(&storage_final, 1, memory_order_release);
        xTaskNotifyGive(storage_task);
        const uint64_t final_by = now() + STORAGE_FINAL_US;
        while (!atomic_load_explicit(&storage_final_done, memory_order_acquire) && now() < final_by) {
            ss_progress();
            ss_wait_until(now() + 10000u);
        }
        if (!atomic_load_explicit(&storage_final_done, memory_order_acquire) && out.worker[W_STORAGE].state == W_RUNNING)
            out.worker[W_STORAGE] = (struct worker){W_FAILED, 13, now()};
    }
    for (unsigned w = 0; w < WORKERS; ++w)
        if (out.worker[w].state == W_FAILED) out.status |= 1u << w;
    ss_finish(&out, sizeof out);
}
