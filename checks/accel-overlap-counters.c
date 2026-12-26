/* SPDX-License-Identifier: MIT
 * A modeled record of the accel-overlap counter build (apps/accel-overlap/result.h, struct accel_overlap_counter_result),
 * written through the C layout so that checks/accel-overlap-counters.py can decode it with apps/accel-overlap/host.py.
 * Every phase latches like the board: period k's count appears at its end and holds until the next. Job counts follow a
 * steady rate while each period's traffic grows by 0.1%, so consecutive periods differ. argv[1] is the
 * output path, argv[2] the outcome of the relu at 144 values per row with a 320-byte output stride ("a125", "beats",
 * "tile", or "none" for counts that fit no outcome), argv[3] the factor on the 176 control's write units (1 repeats run
 * 3bc9fbc0). */
#include "wake.h"
#include "../apps/vision-control/control.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PERIOD 2400000u
static struct accel_overlap_counter_result r;

struct traffic { double rq_rd, rq_wr, dt_rd, dt_wr; };
static void phase(unsigned i, uint32_t devices, uint32_t stream, uint32_t mode, double rate, int npu, struct traffic t)
{
    struct accel_overlap_large_phase *l = &r.large.phase[i];
    l->run.devices = devices; l->stream_mode = stream; l->sweep.stream_mask = stream & 0xffu;
    l->run.ticks = 13000000u;
    if (devices & ACCEL_OVERLAP_GPU) { l->slot_jobs = 4; l->run.gpu.pipelined_jobs = (uint32_t)(rate * 0.52); }
    if (devices & ACCEL_OVERLAP_NPU) l->run.npu.pipelined_jobs = (uint32_t)(rate * 0.52);
    if (devices & ACCEL_OVERLAP_STREAM) { l->run.sweeps = 40; l->run.stream_ticks = 12000000u; }
    struct accel_overlap_period_phase *p = &r.phase[i];
    p->mode = mode; p->samples = 2u * ACCEL_OVERLAP_PERIODS;
    p->begin[0][0] = 0; p->begin[0][1] = 240; p->begin[1][0] = 300; p->begin[1][1] = 540;
    p->start = 1000000u; p->first_begin = p->start + 480000u; p->end = p->first_begin + 5u * PERIOD + 100000u;
    const unsigned bank = npu ? 1u : 0u;
    double jobs_at = 0;
    uint32_t previous[6] = {0};
    for (unsigned k = 0; k < ACCEL_OVERLAP_PERIODS; ++k) {
        struct accel_overlap_period_sample *a = &p->pre[k], *b = &p->post[k];
        a->ticks = (k + 1u) * PERIOD - 72000u + 1000u;
        b->ticks = 540u + (k + 1u) * PERIOD + 48000u + 1000u;
        /* Each period differs a little from the one before, as measured periods do. */
        const double ja = rate * a->ticks / 24e6, jb = rate * b->ticks / 24e6, jobs = rate * 0.1 * (1.0 + 0.001 * k);
        jobs_at += jobs;
        *(npu ? &a->npu_jobs : &a->gpu_jobs) = (uint32_t)ja;
        *(npu ? &b->npu_jobs : &b->gpu_jobs) = (uint32_t)jb;
        const uint32_t now[6] = {(uint32_t)(t.rq_rd * jobs), (uint32_t)(t.rq_wr * jobs), (uint32_t)(t.dt_rd * jobs),
                                 (uint32_t)(t.dt_wr * jobs), (uint32_t)(t.rq_rd * jobs * 250), (uint32_t)(t.rq_wr * jobs * 48)};
        memcpy(a->value[bank], previous, sizeof(previous));
        memcpy(b->value[bank], now, sizeof(now));
        memcpy(previous, now, sizeof(now));
    }
    memcpy(p->value[bank], previous, sizeof(previous)); memcpy(p->held[bank], previous, sizeof(previous));
    (void)jobs_at;
}

/* Both sweep formats use the same phase layout. Vary the sample delay
 * and the worker rates so the decoder must distinguish every column. */
static int sweep(const char *path, const char *mode)
{
    const int sustained = strcmp(mode, "sweep") != 0;
    const uint32_t second = 24000000u, masks[] = {0, 1, 7, 31, 16};
    struct accel_overlap_sustained_result run = {0};
    struct accel_overlap_result *base = &run.sweep.base;
    base->magic = ACCEL_OVERLAP_MAGIC;
    base->version = sustained ? ACCEL_OVERLAP_SUSTAINED_VERSION : ACCEL_OVERLAP_SWEEP_VERSION;
    base->bytes = sustained ? ACCEL_OVERLAP_READ_BYTES : sizeof(run.sweep);
    base->phases = ACCEL_OVERLAP_PHASES;
    base->stream_workers = 5;
    base->stream_bytes_per_worker = 4u << 20;
    for (unsigned i = 0; i < base->phases; ++i) {
        base->phase[i].devices = ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU | (masks[i] ? ACCEL_OVERLAP_STREAM : 0);
        base->phase[i].ticks = second;
        run.sweep.sweep[i].stream_mask = masks[i];
    }
    struct accel_overlap_phase *p = &base->phase[3];
    const int loopback = !strcmp(mode, "loopback");
    const int pi = loopback || !strcmp(mode, "pi");
    const int registers = pi || !strcmp(mode, "registers");
    if (registers) {
        if (register_batch(base->stream_bytes_per_worker / 8) != 524288) return 1;
        base->version = ACCEL_OVERLAP_REGISTER_VERSION;
        run.sweep.sweep[3].stream_mask = 15;
    }
    if (pi) {
        base->version = ACCEL_OVERLAP_PI_VERSION;
        base->bytes = sizeof(run);
        struct pi_state state = {0};
        /* Both command limits, integral clamps and recovery. */
        const uint16_t levels[] = {2048, 4095, 112, 2049};
        for (unsigned i = 0; i < ACCEL_OVERLAP_RELEASES; ++i)
            run.pi[i] = pi_step(&state, i, levels[i / 1000 % 4]);
        if (loopback) {
            static struct control_report c = {
                .core=CONTROL_CORE, .opened=1, .closed=1, .samples=ACCEL_OVERLAP_RELEASES,
                .min_code=112, .max_code=4095, .store_max_ticks=2400, .loopback=1,
                .edges=ACCEL_OVERLAP_RELEASES, .edge_late=1, .edge_max_ticks=24000};
            memcpy(c.pi, run.pi, sizeof(c.pi));
            FILE *f = fopen(path, "wb");
            return !f || fwrite(&c, sizeof(c), 1, f) != 1 || fclose(f);
        }
    }
    unsigned seconds = sustained ? ACCEL_OVERLAP_SECONDS : 1;
    for (unsigned k = 1; k <= seconds; ++k) {
        struct accel_overlap_progress *s = &run.progress[k - 1];
        s->ticks = second * k + (k == seconds ? 48000 : k % 2 * 240);
        s->gpu = k * 20000;
        s->npu = k * 30000;
        for (unsigned w = 0; w < 5; ++w) s->completed[w] = k * (100 + w);
    }
    p->gpu.pipelined_ticks = seconds * second - 120;
    p->npu.pipelined_ticks = seconds * second + 120;
    p->gpu.pipelined_jobs = seconds * 20000;
    p->npu.pipelined_jobs = seconds * 30000;
    p->sweeps = seconds * (registers ? 406 : 510);
    p->stream_ticks = p->ticks = seconds * second + 50000;
    if (!strcmp(mode, "v7")) {
        base->version = 7;
        base->bytes = offsetof(struct accel_overlap_sustained_result, control);
    }
    if (!strcmp(mode, "v9")) {
        base->version = 9;
        base->bytes = offsetof(struct accel_overlap_sustained_result, trace);
    }
    run.control = (struct accel_overlap_control){
        .core = base->version == 9 ? 4 : 7, .min_code = 112, .max_code = 4095, .wake_over_10us = 3,
        .wake_p9999 = 201, .response_p9999 = 615,
        .wake = {ACCEL_OVERLAP_RELEASES, 0, 0, 24, 49, 97, 151, 241},
        .response = {ACCEL_OVERLAP_RELEASES, 0, 0, 280, 305, 421, 505, 23999},
    };
    /* Exercise the reader's actual accumulation with ties, unsorted
     * outliers, a stale timer, a missing return, a second selection and
     * vector stamps outside the release-to-dispatch interval. */
    const unsigned wakes[] = {200, 240, 241, 200, 241, 241, 220, 221};
    for (unsigned i = 0; i < ACCEL_OVERLAP_RELEASES; ++i) {
        const uint64_t due = (uint64_t)(i + 1u) * 24000u;
        unsigned wake = i < sizeof(wakes) / sizeof(*wakes) ? wakes[i] : 48;
        const struct wake_stamps stamps = {
            .vector = i == 10 ? due - 1 : i == 11 ? due + 13 : due + 5,
            .dispatch = i == 1 ? due - 1 : due + 12, .serviced = due + 15,
            .saved = i == 9 ? UINT64_MAX : due + 21, .selected = due + 30,
            .resumed = i == 8 ? 0 : due + 36,
        };
        record_wake(&run.trace, i + 1u, due, &stamps, due + wake);
    }
    FILE *f = fopen(path, "wb");
    return !f || fwrite(&run, base->bytes, 1, f) != 1 || fclose(f);
}

static int thermal(const char *path)
{
    struct accel_overlap_thermal_result r = {.base = {
        .magic = ACCEL_OVERLAP_MAGIC, .version = ACCEL_OVERLAP_THERMAL_VERSION,
        .bytes = sizeof(r), .phases = 2, .initial_top = 1, .final_top = 1,
        .stream_workers = 5, .stream_bytes_per_worker = 4u << 20},
        .trip_mc = 44000, .refused_us = 5000000, .gpu_accepted = 10000, .gpu_pending = 3,
        .sweeps = {100, 101, 102, 103, 104}};
    for (unsigned i = 0; i < 2; ++i) {
        struct accel_overlap_phase *p = &r.base.phase[i];
        p->devices = i ? 3 : 7;
        p->throttled = !i;
        p->ticks = p->gpu.pipelined_ticks = p->npu.pipelined_ticks = i ? 2400000 : 98400000;
        p->gpu.pipelined_jobs = i ? 800 : 10000;
        p->npu.pipelined_jobs = i ? 4000 : 120000;
        p->overlap = i ? 3000 : 110000;
    }
    r.base.phase[0].stream_ticks = r.base.phase[0].ticks;
    r.base.phase[0].sweeps = 510;
    /* CPU-B clears first and warms again while CPU-L cools. */
    const uint32_t masks[] = {0, 9, 8, 0}, jobs[] = {0, 119980, 119990, 120000};
    const uint64_t times[] = {1000000, 5000002, 5050000, 7000000};
    for (unsigned i = 0; i < THERMAL_MARKS; ++i) {
        struct accel_overlap_thermal_sample *m = &r.mark[i];
        m->us = times[i]; m->sequence = i + 1; m->seen = 31;
        m->passive = masks[i]; m->level = m->cause = masks[i] != 0;
        m->cpu_b_mc = i == GPU_REFUSED ? 44500 : i == CPU_RECOVERED ? 43000 : 41000;
        m->cpu_l_mc = masks[i] ? 44500 : 41500;
        m->npu_jobs = jobs[i];
        const uint64_t transitions = i < CPU_STEP ? 3 : i == CPU_STEP ? 6 : 9;
        m->clock[0] = (transitions << 40) | (i == CPU_STEP ? 1196u | 1404u << 16 : 1794u | 2002u << 16);
        m->clock[1] = i == CPU_STEP ? 800u | 800u << 16 | UINT64_C(910) << 32 :
                                     1000u | 1050u << 16 | UINT64_C(1274) << 32;
    }
    FILE *f = fopen(path, "wb");
    return !f || fwrite(&r, sizeof(r), 1, f) != 1 || fclose(f);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[2], "thermal")) return thermal(argv[1]);
    if (argc == 3) return sweep(argv[1], argv[2]);
    if (argc != 4) return 2;
    const char *form = argv[2];
    const double control = atof(argv[3]);
    struct accel_overlap_large_result *g = &r.large;
    g->magic = ACCEL_OVERLAP_MAGIC; g->version = ACCEL_OVERLAP_COUNTERS_VERSION; g->bytes = sizeof(r);
    g->phases = ACCEL_OVERLAP_COUNTER_PHASES; g->initial_top = g->final_top = 1;
    g->gpu_elements = 262144; g->npu_tensor_bytes = 524288;
    phase(0, 0, 0, 0, 0, 0, (struct traffic){0});
    /* Both GPU modes and the NPU at 176, 128 and 256 values per row repeat run 3bc9fbc0 per job. */
    phase(1, ACCEL_OVERLAP_GPU, 0, 1, 699.9, 0, (struct traffic){102767, 32800, 201687, 131107});
    phase(2, ACCEL_OVERLAP_GPU, 0, 0, 1080.2, 0, (struct traffic){37219, 32797, 136118, 131096});
    phase(3, ACCEL_OVERLAP_NPU, 0, 0, 10189, 1, (struct traffic){3228, 2688, 36145, 32765 * control});
    phase(4, ACCEL_OVERLAP_NPU, 0, 1, 14654, 1, (struct traffic){3100, 2048, 24884, 20480});
    /* The stride graph: 180 units per 8 rows (a125), 192 units in 24 requests (beats), or the compiled 144 graph's 208
     * units at its 12,189 jobs/s (tile); "none" writes 200 units per 8 rows. Alignment rates follow the job-time fit,
     * 14.3 us + 2.63 ns per write unit. */
    double rq = 2304, dt = 128.0 * 200, rate = 0;
    if (!strcmp(form, "a125")) { rq = 2304; dt = 23040; }
    else if (!strcmp(form, "beats")) { rq = 3072; dt = 24576; }
    else if (!strcmp(form, "tile")) { rq = 2304; dt = 26623; rate = 12189; }
    if (!rate) rate = 1e6 / (14.3 + 0.00263 * dt);
    phase(5, ACCEL_OVERLAP_NPU, 0, 2, rate, 1, (struct traffic){2844, rq, 30003, dt});
    phase(6, ACCEL_OVERLAP_NPU, 0, 3, 8189, 1, (struct traffic){5149, 4097, 45373, 40968});
    phase(7, ACCEL_OVERLAP_STREAM, 0x01, 0, 0, 0, (struct traffic){0});
    FILE *f = fopen(argv[1], "wb");
    if (!f || fwrite(&r, sizeof(r), 1, f) != 1 || fclose(f)) return 1;
    return 0;
}
