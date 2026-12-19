/* SPDX-License-Identifier: Apache-2.0 */
/* The inputs and the result of apps/all-services (main.c), in plain C with no OS types, so that the host check
 * (checks/all-services.py) compiles the same layout and compares it with the decoder (host.py). Little-endian, with no
 * implicit padding: every structure's size is a multiple of 8 and every 64-bit field sits on an 8-byte offset. */
#ifndef ALL_SERVICES_RESULT_H
#define ALL_SERVICES_RESULT_H
#include <stddef.h>
#include <stdint.h>

/* Bins of the Bluetooth interrupt wait (main.c asserts they are ss_bluetooth_status's). */
enum { IRQ_WAIT_BINS = 14 };

/* The workers, in the order of the result's worker table and status bits. */
enum { W_NPU, W_HFP, W_GPU, W_DMA, W_CAPTURE, W_STORAGE, W_WIFI, W_USB, WORKERS };
/* A worker's state: its service did not open on this board, or (USB) no device attached in the whole run (W_NOT_AVAILABLE); the configuration gives no input for it (the NPU graph, the HFP peer, the LAN peer or the capture frame
 * count); running; finished with its checks passed; failed. */
enum { W_NOT_AVAILABLE, W_NO_INPUT, W_RUNNING, W_DONE, W_FAILED };
/* Why the run ended: the configured window. The OS's stop (a `reboot` or `halt` command) parks the application where
 * it stands, so a stopped run records no end. END_STOP, END_FINISH and END_LIVE are no longer produced; their numbers
 * stay so that the decoder reads older results. */
enum { END_NONE, END_WINDOW, END_STOP, END_FINISH, END_LIVE };
/* Ten-second rows, as compose-measure's. ROWS is a ring of the latest 128 rows (21 min 20 s), twice the 10 minutes the
 * resident proof asks for; a longer run keeps its totals and its latest rows. */
enum { ROW_SECONDS = 10, ROWS = 128 };
/* Pool snapshots (include/sunstone_app.h ss_pool_usage) over the whole run, for its leak check (README.md): one every
 * snapshot_seconds from the run's start. When SNAPSHOTS are taken, every other one is dropped and the period doubles, so
 * 32 to 64 snapshots always span the run evenly, from one row (10 s) apart upwards. */
enum { SNAPSHOTS = 64 };
/* The NPU job latency histogram of compose-measure: 256 bins an octave from 256 us to 1 s (12 octaves), 0.27 % wide. */
enum { OCTAVES = 12, SUB = 256, LOW_US = 256 };
/* One bin an octave for the other workers' latencies: bin b holds [2^b, 2^(b+1)) us, bin 0 also 0 us. */
enum { LOG2_BINS = 32 };
enum { H_GPU, H_DMA, H_CAPTURE, H_STORAGE, H_WIFI, LOG2_HISTOGRAMS };

#define CONFIG_MAGIC 0x31534c41u            /* "ALS1" */
#define RESULT_TAG UINT64_C(0x3153454349565241) /* "ARVICES1" */
/* The inputs the configuration says follow it, in this order. */
enum { INPUT_NPU = 1, INPUT_HFP = 2, INPUT_LAN = 4 };

/* seconds: the window; 0 runs until the OS stops the application (the OS runs until stopped).
 * segment_ms: how long each HFP voice activation may last before the application ends it, as mimus does.
 * capture_hz: the I2S capture rate (mimus records speech at 16 kHz). capture_frames: the frames of each capture; 0 runs
 * no capture worker.
 * wifi_period_us: one datagram to the LAN peer every wifi_period_us.
 * flags: FLAG_READ_BACK returns the result file an earlier run left on the card (a card image), and runs nothing. */
struct config { uint32_t magic, inputs, seconds, segment_ms, capture_hz, wifi_period_us, flags, capture_frames; };
enum { FLAG_READ_BACK = 1 };
/* The LAN peer (host.py prepare-peer): its IPv4 address in network order, its UDP port, and a token that every
 * datagram of this run carries, so that the peer echoes this board's run only. Private: it stays in the input file. */
struct lan_peer { uint8_t address[4]; uint16_t port, reserved; uint8_t token[8]; };
/* The HFP peer's record (tools/bluetooth_hfp_peer.py publish_input), as compose-measure takes it. */
struct fixture_input { uint8_t uuid[16], inquiry_periods, rfcomm_channel, features, reconnects; };

struct worker { uint32_t state, detail; uint64_t at_us; };  /* at_us: when it failed */

/* One row; each field has one writer (main.c names it). */
struct row {
    uint32_t index;                                     /* the row's number from the start: a ring slot names its row */
    uint32_t npu_jobs, npu_max_us;
    uint32_t hfp_gap_max_us;
    uint16_t hfp_frames, hfp_lost, hfp_markers;
    uint8_t hfp_activations, hfp_segments;
    uint32_t gpu_jobs, gpu_failures, gpu_max_us;         /* gpu_max_us: the queue's kick to done */
    uint32_t dma_copies, dma_mismatches, dma_max_us;     /* dma_max_us: submit to complete, as the task saw it */
    uint32_t capture_frames, capture_nonzero, capture_max_us;
    uint16_t captures, capture_failures;
    uint32_t storage_write_us, storage_read_us;
    uint16_t storage_writes, storage_failures;
    uint32_t wifi_tx_bytes, wifi_rx_bytes, wifi_rtt_max_us;
    uint16_t wifi_errors, wifi_bad;
    uint32_t loop_gap_max_us;                           /* the main task's longest time between passes */
    uint8_t level_max, throttled;
    int16_t temp_max[5];                                /* 0.1 C: CPUB, DDR, NPU, CPUL, GPU */
    uint16_t usb_reads, usb_frames;                     /* USB storage sectors read; USB camera frames */
};

struct npu_totals { uint32_t jobs, mismatches, min_us, max_us; uint64_t sum_us; uint32_t under, over, output_bytes, reserved; };
struct hfp_totals {
    uint32_t encrypted, bonded, connected, disconnected, rate, voice_on, voice_off, audio_configs;
    uint32_t frames, lost, markers, dropped, segments, short_segments, tone_failed, lossy_segments;
    uint64_t audio_us;
    uint32_t frame_gap_max_us, events_max, activation_audio_max_us, tone_min_per_mille;
    uint32_t outages, outage_status;
};
struct gpu_totals { uint64_t jobs; uint32_t failures, mismatches, parked, busy, kick_max_us, collect_max_us; uint64_t kick_sum_us; };
struct dma_totals { uint64_t copies, bytes; uint32_t mismatches, copy_bytes, max_us, reserved; };
struct capture_totals { uint64_t frames, nonzero; uint32_t captures, failures, rate_hz, frames_each, max_us, expected_us; };
struct storage_totals {
    uint32_t writes, mismatches, failures, bytes_each, write_max_us, read_max_us;
    int32_t mounted, last_error;
    uint32_t result_writes, reserved;
};
struct wifi_totals {
    uint64_t tx_bytes, rx_bytes, sent, echoed;
    uint32_t errors, bad, rtt_max_us, period_us, payload_bytes, ring_bytes;
};

/* The USB host classes (main.c usb_poll). reserved0: 0. A storage sector read twice must read the
 * same (the application never writes the device): storage_mismatches. Serial: attachments seen, and the halts the host
 * recovered on the latest. Camera: frames acquired and released; camera_failures counts refused releases. */
struct usb_totals {
    uint64_t storage_bytes, camera_bytes;
    uint32_t reserved0, storage_reads, storage_failures, storage_mismatches, storage_max_us;
    uint32_t input_events, input_dropped, serial_attachments, serial_halts, camera_frames, camera_failures, reserved;
};

/* at_s: seconds from the run's start. The rest are ss_pool_usage's counts at that moment. */
struct pool_snapshot {
    uint32_t at_s, tasks;
    uint64_t ledger_bytes, ledger_meta_bytes, heap_bytes, c_heap_bytes;
    uint32_t deadline_owners, files;
};

struct result {
    uint64_t tag;
    uint32_t version, status, end_reason, reserved0;  /* status: bit w set when worker w failed; reserved0: 0 */
    uint32_t main_core, capture_frames, rows, loop_gap_max_us;
    uint64_t reserved1, begin_us, end_us, elapsed_us;   /* reserved1: 0 */
    uint32_t thermal_samples, level_max, throttled_samples, level_seconds[3];
    int32_t temp_max[5];
    uint32_t reserved;
    char clock[64];                                 /* ss_clock_info: the CPU operating points in use */
    struct worker worker[WORKERS];
    struct npu_totals npu;
    struct hfp_totals hfp;
    struct gpu_totals gpu;
    struct dma_totals dma;
    struct capture_totals capture;
    struct storage_totals storage;
    struct wifi_totals wifi;
    struct usb_totals usb;
    struct row row[ROWS];
    uint32_t npu_histogram[OCTAVES * SUB];
    uint32_t histogram[LOG2_HISTOGRAMS][LOG2_BINS];
    uint32_t snapshots, snapshot_seconds;            /* snapshot[0 .. snapshots - 1] in time order (version 2) */
    struct pool_snapshot snapshot[SNAPSHOTS];
    /* version 3: links the station lost and recovered; ss_bluetooth_status.fault_detail of a failed controller, or 0 */
    uint32_t wifi_outages, bluetooth_fault_detail;
    /* ss_bluetooth_status.encryption_changes and encryption_refreshes, and the refreshes during a voice segment */
    uint32_t encryption_changes, encryption_refreshes, voice_refreshes, reserved2;
    /* version 4: ss_bluetooth_status's interrupt wait (longest, then a count per octave), over every interrupt and over
     * those while HFP audio is configured */
    uint32_t irq_wait_max_us, irq_wait_hfp_max_us;
    uint32_t irq_wait[IRQ_WAIT_BINS], irq_wait_hfp[IRQ_WAIT_BINS];
};

/* Whether a snapshot is due at at_s seconds from the run's start, and if so make room for it: a full ring keeps the
 * snapshots at 0, 2, 4 ... periods and doubles the period, so the one due now (at SNAPSHOTS old periods, SNAPSHOTS / 2
 * new ones) follows them in step. The caller then fills snapshot[snapshots] and counts it. main.c pools_sample uses
 * it; checks/all-services.py runs it over a long run. */
static inline int pool_snapshot_due(struct result *r, uint64_t at_s)
{
    if (at_s < (uint64_t)r->snapshots * r->snapshot_seconds) return 0;
    if (r->snapshots == SNAPSHOTS) {
        for (unsigned i = 1; i < SNAPSHOTS / 2; ++i) r->snapshot[i] = r->snapshot[2 * i];
        r->snapshots = SNAPSHOTS / 2;
        r->snapshot_seconds *= 2;
    }
    return 1;
}

#ifdef __cplusplus
#define ALL_SERVICES_ASSERT static_assert
#else
#define ALL_SERVICES_ASSERT _Static_assert
#endif
ALL_SERVICES_ASSERT(sizeof(struct config) == 32, "configuration input");
ALL_SERVICES_ASSERT(sizeof(struct lan_peer) == 16, "LAN peer input");
ALL_SERVICES_ASSERT(sizeof(struct fixture_input) == 20, "HFP peer input");
ALL_SERVICES_ASSERT(sizeof(struct row) == 112, "row (host.py ROW)");
ALL_SERVICES_ASSERT(sizeof(struct hfp_totals) == 96 && sizeof(struct wifi_totals) == 56 && sizeof(struct usb_totals) == 64,
                    "totals (host.py)");
ALL_SERVICES_ASSERT(offsetof(struct result, worker) == 184 && offsetof(struct result, row) == 720, "header (host.py)");
ALL_SERVICES_ASSERT(sizeof(struct pool_snapshot) == 48, "pool snapshot (host.py SNAPSHOT)");
ALL_SERVICES_ASSERT(sizeof(struct result) == 720 + ROWS * 112 + OCTAVES * SUB * 4 + LOG2_HISTOGRAMS * LOG2_BINS * 4 + 8 +
                    SNAPSHOTS * 48 + 24 + 8 + 8 * IRQ_WAIT_BINS, "result geometry (host.py SIZE)");
#endif
