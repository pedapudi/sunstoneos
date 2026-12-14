/* SPDX-License-Identifier: Apache-2.0 */
/* compose-measure: the NPU, raised CPU clocks and the Bluetooth HFP gateway together, for as long as the
 * configuration says, with what each part did recorded as distributions (docs/designs/one-os-image.md, "The two NPU
 * rows": the measurement of the radio compositions that apps/os/grants.c once refused).
 *
 * One task does both, as mimus's main task does: it runs the session's shufflenet graph as one synchronous job after
 * another (apps/npu-soak's loop, every output compared with the linked reference) and serves the HFP gateway between
 * polls of the job. The headset (tools/bluetooth_hfp_peer.py --voice --activations 0) starts voice recognition again and
 * again; each activation is one segment of at most segment_ms, which the application ends itself (+BVRA: 0) as mimus
 * does, with a tone check of its first 32 periods. The mode picks the NPU, the HFP stream, both or neither, so the same
 * image measures each part alone; with neither the window holds only the thermal rows, for the Wi-Fi station's own
 * exchange (the radio's data stage, tools/lan_peer.py) running beside it.
 *
 * The result holds counts and distributions only: a 10 s row of NPU jobs, HFP frames and losses, the thermal level and
 * the five temperatures; a histogram of job latency (256 bins an octave from 256 us to 1 s, 0.27 % wide); and the
 * session's longest gaps. The image links the storage service: mode CARD_WRITE also writes the result to
 * /compose-measure.bin, for a resident session whose result the runner does not read, and mode CARD_READ returns that
 * file. Inputs: in a session that grants card writes (SS_DEVICE_CARD_WRITE) the write bounds first (the storage
 * service's), then the 32-byte
 * configuration, the graph pack and its input vectors (with the NPU; without MODE_NPU they start and close it with no job), and
 * last the peer's 20-byte record (with HFP; tools/bluetooth_hfp_peer.py publish_input). */
#include "sunstone_app.h"
#include "sunstone_classic.h"
#include "FreeRTOS.h"
#include "task.h"
#include "vectors.h"
#include <string.h>
#include "sunstone_storage.h"

/* The OS's measurement call (apps/os/application.c), not part of the application kit. */
uint64_t sunstone_lan_run(void);

void compose_measure_init(void);
void compose_measure_main(const struct ss_grant *grant);

/* 64 events of 255 bytes, as mimus declares: 480 ms of wideband audio between the task's polls. Two channels: the
 * gateway's SDP server and its RFCOMM listener for the peer's own connection (apps/os/bluetooth-classic.c requires
 * both for the HFP gateway, which serves for the whole session). */
SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX(1, 2, 1, 1, SS_CLASSIC_HFP_AG, 64, 6, UINT8_MAX);

enum { MODE_NPU = 1, MODE_HFP = 2, MODE_CARD_WRITE = 4, MODE_CARD_READ = 8 };
enum { TONE_HZ = 500, PERIODS = 32, ROW_SECONDS = 10, ROWS = 128, OCTAVES = 12, SUB = 256, LOW_US = 256 };
#define CONFIG_MAGIC 0x31504d43u          /* "CMP1" */
#define TAG UINT64_C(0x315341454d504d43)  /* "CMPMEAS1" */
#define PATH "/compose-measure.bin"
/* Budget one response interval each for SCO, RFCOMM/L2CAP and ACL close, as apps/bluetooth-check/classic_hfp.c. */
#define CLOSE_US (UINT64_C(6) * 1000000u)
/* Polls of a job in flight: the job's latency is known to this much; 0.1 % of a 251 ms job. */
#define POLL_US 250u
/* The longest one job may take before the run fails (the NPU's own window is 5 s, apps/os/os-services.h). */
#define JOB_TIMEOUT_US 2000000u

struct config { uint32_t magic, mode, seconds, segment_ms, reserved[4]; };
struct fixture_input { uint8_t uuid[16], inquiry_periods, rfcomm_channel, features, reconnects; };  /* reconnects: 0 here */
struct row {
    uint16_t jobs, frames, lost, markers;
    uint8_t level_max, throttled, activations, segments;
    int16_t temp_max[5], reserved;
    uint32_t job_max_us, frame_gap_max_us;
};
struct result {
    uint64_t tag;
    uint32_t version, mode, status, detail;
    uint64_t begin_us, end_us, elapsed_us;
    /* NPU */
    uint32_t jobs, mismatches, job_min_us, job_max_us;
    uint64_t job_sum_us;
    uint32_t under, over, output_bytes, outages;  /* outages: the gateway's reconnections (HFP) */
    /* HFP */
    uint32_t encrypted, bonded, connected, disconnected, rate, voice_on, voice_off, audio_configs;
    uint32_t frames, lost, markers, dropped, segments, short_segments, tone_failed, lossy_segments;
    uint64_t audio_us;
    uint32_t frame_gap_max_us, events_max, activation_audio_max_us, tone_min_per_mille;
    /* the task, the thermal policy */
    uint32_t loop_gap_max_us, thermal_samples, level_max, throttled_samples;
    int32_t temp_max[5];
    uint32_t level_seconds[3], rows, outage_status;  /* the status of the last outage's end */
    struct row row[ROWS];
    uint32_t histogram[OCTAVES * SUB];
    uint64_t epoch;  /* the run the LAN ask names (sunstone_lan_run), to compare with the run a LAN peer paired with */
};
_Static_assert(sizeof(struct config) == 32, "configuration input");
_Static_assert(sizeof(struct fixture_input) == 20, "peer input");
_Static_assert(sizeof(struct row) == 32, "row");
_Static_assert(sizeof(struct result) == 232 + ROWS * 32 + OCTAVES * SUB * 4 + 8, "result geometry (compose-measure host.py)");

static struct result out;
static uint8_t output[64];

static uint64_t now(void) { return ss_counter_ticks() / 24u; }
static uint64_t word(const uint8_t *at, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)at[i] << (8 * i);
    return v;
}
static unsigned magnitude(int32_t value) { return (unsigned)(value < 0 ? -value : value); }
static void stop(uint32_t status, uint32_t detail) { if (!out.status) { out.status = status; out.detail = detail; } }
static uint16_t saturate16(uint32_t v) { return v > UINT16_MAX ? UINT16_MAX : (uint16_t)v; }

static struct row *row_at(uint64_t at)
{
    const uint64_t index = at > out.begin_us ? (at - out.begin_us) / (ROW_SECONDS * 1000000u) : 0;
    if (index >= ROWS) return NULL;
    if (index + 1 > out.rows) out.rows = (uint32_t)index + 1;
    return &out.row[index];
}

/* Octave o holds [LOW_US << o, LOW_US << (o + 1)), split into SUB equal bins. */
static void record_job(uint32_t us, uint64_t at)
{
    ++out.jobs;
    out.job_sum_us += us;
    if (!out.job_min_us || us < out.job_min_us) out.job_min_us = us;
    if (us > out.job_max_us) out.job_max_us = us;
    if (us < LOW_US) ++out.under;
    else {
        unsigned octave = 0;
        while (octave < OCTAVES && us >= ((uint32_t)LOW_US << (octave + 1))) ++octave;
        if (octave == OCTAVES) ++out.over;
        else ++out.histogram[octave * SUB + (unsigned)(((uint64_t)(us - (LOW_US << octave)) * SUB) >> (octave + 8))];
    }
    struct row *r = row_at(at);
    if (r) {
        r->jobs = saturate16(r->jobs + 1u);
        if (us > r->job_max_us) r->job_max_us = us;
    }
}

static void sample_thermal(uint64_t at)
{
    struct ss_thermal_status t;
    ss_thermal_status(&t);
    ++out.thermal_samples;
    const unsigned level = t.level < 3 ? t.level : 2;
    ++out.level_seconds[level];
    if (level > out.level_max) out.level_max = level;
    if (ss_throttled()) ++out.throttled_samples;
    struct row *r = row_at(at);
    for (unsigned i = 0; i < 5; ++i) {
        if (t.millicelsius[i] > out.temp_max[i]) out.temp_max[i] = t.millicelsius[i];
        if (r && t.millicelsius[i] / 100 > r->temp_max[i]) r->temp_max[i] = (int16_t)(t.millicelsius[i] / 100);
    }
    if (r) {
        if (level > r->level_max) r->level_max = (uint8_t)level;
        if (ss_throttled() && r->throttled < UINT8_MAX) ++r->throttled;
    }
}

/* --- the NPU: one synchronous job after another ------------------------------------------------------------------ */
struct npu {
    int on, running;
    unsigned model;
    const uint8_t *input;
    size_t input_bytes;
    uint64_t started;
};
static void npu_open(struct npu *n, const struct ss_span *models, const struct ss_span *vectors)
{
    const uint8_t *const pack = models->base;
    const uint64_t bytes = models->bytes;
    if (bytes < 32 || word(pack, 4) != 0x4c444d4eu || word(pack + 4, 4) != 1 || word(pack + 8, 8) != 1) ss_fail_value(0xf02, 0);
    const uint64_t offset = word(pack + 16, 8), graph_bytes = word(pack + 24, 8);
    if (!graph_bytes || offset < 32 || offset > bytes || graph_bytes > bytes - offset) ss_fail_value(0xf03, 0);
    const uint64_t begin = now();
    int registered;
    while ((registered = ss_npu_register_graph(pack + offset, (size_t)graph_bytes, &n->model)) == 0) {
        if (now() - begin > 10000000u) ss_fail_value(0xf04, 0);
        ss_progress(); vTaskDelay(1);
    }
    if (registered != 1) ss_fail_value(0xf05, (uint32_t)registered);
    struct ss_npu_model model;
    int described;
    while ((described = ss_npu_model_info(n->model, &model)) == 0) {
        if (now() - begin > 10000000u) ss_fail_value(0xf06, 0);
        ss_progress(); vTaskDelay(1);
    }
    if (described != 1 || model.output_bytes != cpu_npu_reference_bytes || cpu_npu_reference_bytes > sizeof output ||
        model.input_bytes > vectors->bytes) ss_fail_value(0xf07, 0);
    out.output_bytes = (uint32_t)model.output_bytes;
    n->input = vectors->base;
    n->input_bytes = model.input_bytes;
    n->on = 1;
}
/* Close the NPU mailbox: 1 closed, -1 when the session grants no NPU. A granted NPU that ran nothing (mode HFP, CARD_READ)
 * is closed too: the OS retires only a closed mailbox at ss_finish, and a returning session waits for that retirement. */
static int npu_close(void)
{
    int closed;
    while ((closed = ss_npu_close()) == 0) { ss_progress(); vTaskDelay(1); }
    return closed;
}
/* One poll: start a job, or collect the one in flight and start the next. */
/* Back to back: a job that completes is followed at once by the next while start holds, so the NPU idles only for the
 * comparison and the submission, not until the task's next wake. */
static void npu_poll(struct npu *n, int start)
{
    if (!n->on) return;
    for (;;) {
        if (!n->running) {
            if (!start || out.status) return;
            memset(output, 0xa5, sizeof output);
            n->started = now();
            n->running = 1;
        }
        const int ran = ss_npu_run(n->model, n->input, n->input_bytes, output, out.output_bytes, JOB_TIMEOUT_US);
        if (!ran) return;
        const uint64_t done = now();
        n->running = 0;
        if (ran != 1) { stop(20, (uint32_t)ran); return; }
        const uint64_t took = done - n->started;
        record_job(took > UINT32_MAX ? UINT32_MAX : (uint32_t)took, done);
        if (memcmp(output, cpu_npu_reference, out.output_bytes)) ++out.mismatches;
    }
}

/* --- the HFP gateway: segments of voice-activated audio ---------------------------------------------------------- */
struct tone { int32_t in_phase, quadrature; uint32_t absolute, samples; uint8_t low, partial, done; };
struct hfp {
    int requested, closing, segment, ending, lossy;
    uint64_t segment_at, activated_at, last_frame_at;
    struct tone tone;
};
static void tone_add(struct tone *t, const uint8_t *data, size_t length)
{
    const unsigned period = out.rate / TONE_HZ, wanted = period * PERIODS;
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
        if (!out.tone_min_per_mille || per_mille < out.tone_min_per_mille) out.tone_min_per_mille = per_mille;
        if (per_mille < 700 || t->absolute / wanted < 16) ++out.tone_failed;
    }
}
static void segment_end(struct hfp *h, uint64_t at)
{
    if (!h->segment) return;
    h->segment = 0;
    ++out.segments;
    out.audio_us += at - h->segment_at;
    if (h->lossy) ++out.lossy_segments;
    if (!h->tone.done) ++out.short_segments;
    struct row *r = row_at(at);
    if (r && r->segments < UINT8_MAX) ++r->segments;
}
static void hfp_event(struct hfp *h, const struct ss_classic_event *event, unsigned features, uint64_t at)
{
    struct row *r = row_at(at);
    switch (event->type) {
    /* The gateway serves for the whole session (sunstone_classic.h): a connection that ends gives DISCONNECTED with
     * restored SS_CLASSIC_RECONNECTING, then ENCRYPTED with the session's key (restored 1) and CONNECTED again. */
    case SS_CLASSIC_ENCRYPTED:
        if (event->status || (event->restored && !out.outages)) stop(4, event->status);
        else if (!event->restored) ++out.encrypted;
        break;
    case SS_CLASSIC_BONDED:
        if (event->status || event->length != sizeof(struct ss_classic_bond)) stop(5, event->status); else ++out.bonded;
        break;
    case SS_CLASSIC_CONNECTED:
        if (event->status || out.encrypted != 1 || out.connected != out.outages) stop(6, event->status); else ++out.connected;
        break;
    case SS_CLASSIC_HFP_VOICE:
        if (!(features & SS_CLASSIC_HFP_VOICE_RECOGNITION) || event->status > 1 ||
            event->status != (out.voice_on == out.voice_off)) { stop(13, event->status); break; }
        if (event->status) {
            ++out.voice_on;
            h->activated_at = at;
            if (r && r->activations < UINT8_MAX) ++r->activations;
        } else {
            ++out.voice_off;
            segment_end(h, at);
            h->ending = 0;
        }
        break;
    case SS_CLASSIC_AUDIO_CONFIG:
        if (out.connected != out.outages + 1 || (event->status != 8000 && event->status != 16000) ||
            (out.rate && out.rate != event->status) || out.voice_on != out.voice_off + 1) { stop(14, event->status); break; }
        out.rate = event->status;
        ++out.audio_configs;
        if (at - h->activated_at > out.activation_audio_max_us) out.activation_audio_max_us = (uint32_t)(at - h->activated_at);
        h->segment = 1;
        h->segment_at = h->last_frame_at = at;
        h->lossy = 0;
        h->tone = (struct tone){0};
        break;
    case SS_CLASSIC_HFP_PCM:
        if (out.connected != out.outages + 1 || !out.rate || (!event->status && !event->length)) { stop(7, event->status); break; }
        if (!h->segment) break;   /* audio after the application ended the segment, before the close */
        if (at - h->last_frame_at > out.frame_gap_max_us) out.frame_gap_max_us = (uint32_t)(at - h->last_frame_at);
        if (r && at - h->last_frame_at > r->frame_gap_max_us) r->frame_gap_max_us = (uint32_t)(at - h->last_frame_at);
        h->last_frame_at = at;
        if (event->status) {
            h->lossy = 1;
            if (!event->length) {
                ++out.markers;
                out.dropped += event->restored;
                if (r) r->markers = saturate16(r->markers + 1u);
            } else {
                ++out.lost;
                if (r) r->lost = saturate16(r->lost + 1u);
            }
            /* The tone check wants contiguous audio: start it again. */
            if (!h->tone.done) h->tone = (struct tone){0};
            break;
        }
        ++out.frames;
        if (r) r->frames = saturate16(r->frames + 1u);
        tone_add(&h->tone, event->data, event->length);
        break;
    case SS_CLASSIC_DISCONNECTED:
        segment_end(h, at);
        if (event->restored == SS_CLASSIC_RECONNECTING && out.connected == out.outages + 1) {
            /* An outage: the activation in progress ends with the connection. */
            ++out.outages;
            out.outage_status = event->status;
            if (out.voice_on != out.voice_off) ++out.voice_off;
            h->ending = 0;
        } else if (event->status || event->restored) stop(8, event->status);
        else ++out.disconnected;
        break;
    default:
        stop(9, event->type);
        break;
    }
}

static void card_write(void)
{
    if (ss_storage_mounted() != 2) { stop(30, (uint32_t)ss_storage_mounted()); return; }
    int rc = ss_storage_files(1, 32768);
    if (rc) { stop(31, (uint32_t)rc); return; }
    const int fd = ss_file_open(PATH, SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    if (fd < 0) { stop(32, (uint32_t)fd); return; }
    const long put = ss_file_write(fd, 0, &out, sizeof out);
    rc = ss_file_close(fd);
    if (put != (long)sizeof out || rc) stop(33, put != (long)sizeof out ? (uint32_t)put : (uint32_t)rc);
}
static void card_read(const struct ss_grant *grant, unsigned first)
{
    /* The image links the NPU, so the session grants it; a returning session retires only an NPU that started and closed. */
    struct npu n = {0};
    if (grant->region_count == first + 3) npu_open(&n, &grant->regions[first + 1], &grant->regions[first + 2]);
    const int closed = npu_close();
    if (closed != 1 && closed != -1) ss_fail_value(0xf34, (uint32_t)closed);
    if (ss_storage_mounted() < 1) ss_fail_value(0xf30, (uint32_t)ss_storage_mounted());
    if (ss_storage_files(1, 4096)) ss_fail_value(0xf31, 0);
    const int fd = ss_file_open(PATH, SS_FILE_READ);
    if (fd < 0) ss_fail_value(0xf32, (uint32_t)fd);
    const long got = ss_file_read(fd, 0, &out, sizeof out);
    if (ss_file_close(fd) || got != (long)sizeof out) ss_fail_value(0xf33, (uint32_t)got);
    ss_finish(&out, sizeof out);
}

void compose_measure_init(void)
{
    /* As apps/npu-soak: an A76 core of its own, below the OS's service tasks. */
    ss_main_task(2, 16384, SS_CORE(6));
    ss_progress_window(2000000);
}

void compose_measure_main(const struct ss_grant *grant)
{
    /* The card's write bounds come first in a session that grants card writes. */
    const unsigned first = grant && (grant->devices & SS_DEVICE_CARD_WRITE) ? 1 : 0;
    if (!grant || grant->region_count <= first || grant->regions[first].bytes != sizeof(struct config)) ss_fail_value(0xf01, 0);
    const struct config *config = grant->regions[first].base;
    const unsigned mode = config->mode;
    if (config->magic != CONFIG_MAGIC) ss_fail_value(0xf01, 1);
    if (mode == MODE_CARD_READ) card_read(grant, first);
    const unsigned npu_on = mode & MODE_NPU, hfp_on = (mode & MODE_HFP) != 0;
    /* The graph pack and vectors may come without MODE_NPU: the NPU then starts and closes with no job (mode HFP's
     * baseline), since a returning session retires only an NPU that started. */
    const unsigned npu_inputs = npu_on || grant->region_count == first + 3 + hfp_on;
    const unsigned regions = first + 1 + (npu_inputs ? 2 : 0) + hfp_on;
    if ((mode & ~(MODE_NPU | MODE_HFP | MODE_CARD_WRITE)) || !config->seconds ||
        grant->region_count != regions || (hfp_on && !(grant->devices & SS_DEVICE_BLUETOOTH)) ||
        (hfp_on && !config->segment_ms)) ss_fail_value(0xf01, 2);
    if ((mode & MODE_CARD_WRITE) && !first) ss_fail_value(0xf01, 3);
    out.tag = TAG;
    out.version = 2;
    out.epoch = sunstone_lan_run();
    out.mode = mode;
    const uint64_t started = now();
    while (!ss_clock_ready()) { ss_progress(); vTaskDelay(1); }

    struct npu npu = {0};
    if (npu_inputs) npu_open(&npu, &grant->regions[first + 1], &grant->regions[first + 2]);
    const struct fixture_input *peer = hfp_on ? grant->regions[regions - 1].base : NULL;
    if (hfp_on && (grant->regions[regions - 1].bytes != sizeof *peer || !peer->rfcomm_channel ||
                   peer->features != (SS_CLASSIC_HFP_WIDEBAND | SS_CLASSIC_HFP_VOICE_RECOGNITION) || peer->reconnects)) ss_fail_value(0xf01, 4);
    const struct ss_classic_peer policy = hfp_on ? (struct ss_classic_peer){.allow_just_works = 1, .minimum_security = 2,
        .hfp_rfcomm_channel = peer->rfcomm_channel, .hfp_features = peer->features} : (struct ss_classic_peer){0};

    /* The measured window starts once the parts are ready: the graph registered, and with HFP the connection's
     * first activation (the inquiry and pairing before it are setup, not load). */
    struct hfp h = {0};
    const uint64_t window = (uint64_t)config->seconds * 1000000u, segment = (uint64_t)config->segment_ms * 1000u;
    uint64_t end = 0, next_thermal = 0, last_loop = 0;
    int window_open = 0;  /* the previous pass ran inside the window: the loop gap covers the window, not the close */
    int measuring = !hfp_on;
    if (measuring) { out.begin_us = now(); end = out.begin_us + window; }
    const uint64_t setup_by = started + 120000000u;
    for (;;) {
        const uint64_t at = now();
        if (window_open && at - last_loop > out.loop_gap_max_us) out.loop_gap_max_us = (uint32_t)(at - last_loop);
        last_loop = at;
        if (grant->finish_by_us && at + CLOSE_US >= grant->finish_by_us) stop(16, 0);
        if (!measuring && at > setup_by) stop(17, 0);
        if (measuring && at >= next_thermal) {
            sample_thermal(at);
            next_thermal = (next_thermal ? next_thermal : at) + 1000000u;
        }
        int running = measuring && at < end && !out.status;
        npu_poll(&npu, running && npu_on);
        if (hfp_on) {
            struct ss_bluetooth_status controller = {0};
            if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED)
                /* The failed step (enum fault in apps/os/bluetooth.c) in the top byte, its detail below: every detail the
                 * service records fits 24 bits (F_HCI's is fault reason << 16 | state << 8 | stage). */
                stop(2, controller.fault << 24 | (controller.fault_detail & 0xffffffu));
            else out.events_max = controller.events_max;
            if (!h.requested && !out.status) {
                h.requested = ss_classic_connect_discovered(peer->uuid, peer->inquiry_periods, &policy, SS_CLASSIC_HFP_AG,
                                                            NULL, 0, 0, 60000000u);
                if (h.requested < 0) stop(3, (uint32_t)h.requested);
            }
            const struct ss_classic_event *event;
            while (h.requested > 0 && (event = ss_classic_event()) != NULL) {
                hfp_event(&h, event, peer->features, now());
                if (ss_classic_event_release(event) != 1) stop(10, 0);
            }
            /* The window opens at the first activation, inside this pass: what follows sees it running. */
            if (!measuring && out.voice_on) {
                measuring = 1; out.begin_us = h.activated_at; end = out.begin_us + window; running = !out.status;
            }
            /* End a segment after segment_ms, as mimus ends an activation after five seconds; at the end of the
             * window end the one open and then the connection. */
            if (h.segment && !h.ending && (now() - h.segment_at >= segment || !running)) h.ending = 1;
            if (h.ending == 1) {
                static const uint8_t off = 0;
                const int sent = ss_classic_send(&off, 1, CLOSE_US);
                if (sent < 0) stop(15, (uint32_t)sent);
                else if (sent) h.ending = 2;
            }
            /* The window is over: not before it starts (running is 0 until the first activation too). */
            if (measuring && !running && !h.closing && !h.segment && !h.ending && h.requested > 0 && out.connected &&
                out.voice_on == out.voice_off) {
                h.closing = ss_classic_disconnect(CLOSE_US);
                if (h.closing != 1) stop(11, (uint32_t)h.closing);
            }
            if (out.disconnected) break;
            if (out.status && (!h.requested || !out.connected || h.closing)) break;
            if (out.status && !h.closing && h.requested > 0) {
                h.closing = ss_classic_disconnect(CLOSE_US);
                if (h.closing != 1) break;
            }
        } else if (!running && !npu.running) break;
        window_open = running;
        ss_progress();
        /* Classic events wake the task early; a job in flight is polled every POLL_US. */
        uint64_t wake = npu.running ? now() + POLL_US : (running ? end : now() + 100000u);
        /* A window that opened in this pass has no thermal sample yet (next_thermal 0): take it in a pass a poll later. */
        if (measuring && next_thermal < wake) wake = next_thermal ? next_thermal : now() + POLL_US;
        if (h.segment && h.segment_at + segment < wake) wake = h.segment_at + segment;
        ss_wait_until(wake);
    }
    while (npu.running) { npu_poll(&npu, 0); ss_progress(); ss_wait_until(now() + POLL_US); }
    out.end_us = now();
    const int closed = npu_close();
    if (closed != 1 && (npu.on || closed != -1)) stop(21, (uint32_t)closed);
    if (!out.status && ((npu_on && (!out.jobs || out.mismatches)) ||
        (hfp_on && (out.encrypted != 1 || out.connected < out.outages || out.connected > out.outages + 1 ||
                    out.disconnected != 1 || !out.segments || out.tone_failed))))
        stop(12, 0);
    out.elapsed_us = now() - started;
    if (mode & MODE_CARD_WRITE) card_write();
    ss_finish(&out, sizeof out);
}
