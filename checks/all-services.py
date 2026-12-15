#!/usr/bin/env python3
"""Check apps/all-services on the host: the decoder against the C layout, the inputs, the LAN echo peer, and (with
--image) the storage task's declared stack against the linked image's proven call depth.

    checks/all-services.py [--image ELF]

The layout check compiles apps/all-services/result.h with the host's C compiler into a program that gives every field
of the result a distinct value, then decodes those bytes with host.py and compares field by field, so that a field
moved, resized or renamed on either side fails. The peer check runs host.py's echo loop on loopback."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import threading

CHECK_INPUTS = ('apps/all-services', 'tools/task-stack-depth.py')
ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / 'apps/all-services'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HOST = load('all_services_host', APP / 'host.py')

# Each field's value is its place in this list plus one (capped to the field's width), so a decoded value names the
# field it came from. Rows 125..127 of a 130-row run are filled, so the ring's wrap is exercised too.
FILL = r'''
#include "result.h"
#include <stdio.h>
#include <string.h>
static struct result out;
static unsigned id;
#define F(field) ((field) = (__typeof__(field))(++id))
int main(void)
{
    F(out.version); out.version = 3; out.tag = RESULT_TAG;
    F(out.status); F(out.end_reason); F(out.reserved0); F(out.main_core); F(out.capture_frames);
    out.rows = 130; F(out.loop_gap_max_us); F(out.reserved1);
    out.begin_us = 1000000; out.end_us = 61000000; F(out.elapsed_us);
    F(out.thermal_samples); F(out.level_max); F(out.throttled_samples);
    for (int i = 0; i < 3; ++i) F(out.level_seconds[i]);
    for (int i = 0; i < 5; ++i) F(out.temp_max[i]);
    strcpy(out.clock, "cpu points");
    for (int w = 0; w < WORKERS; ++w) { out.worker[w].state = W_FAILED; F(out.worker[w].detail); out.worker[w].at_us = 2000000 + w; }
    struct npu_totals *n = &out.npu; F(n->jobs); F(n->mismatches); F(n->min_us); F(n->max_us); F(n->sum_us); F(n->under);
    F(n->over); F(n->output_bytes);
    struct hfp_totals *h = &out.hfp; F(h->encrypted); F(h->bonded); F(h->connected); F(h->disconnected); F(h->rate);
    F(h->voice_on); F(h->voice_off); F(h->audio_configs); F(h->frames); F(h->lost); F(h->markers); F(h->dropped);
    F(h->segments); F(h->short_segments); F(h->tone_failed); F(h->lossy_segments); F(h->audio_us);
    F(h->frame_gap_max_us); F(h->events_max); F(h->activation_audio_max_us); F(h->tone_min_per_mille); F(h->outages);
    F(h->outage_status);
    struct gpu_totals *g = &out.gpu; F(g->jobs); F(g->failures); F(g->mismatches); F(g->parked); F(g->busy);
    F(g->kick_max_us); F(g->collect_max_us); F(g->kick_sum_us);
    struct dma_totals *d = &out.dma; F(d->copies); F(d->bytes); F(d->mismatches); F(d->copy_bytes); F(d->max_us);
    struct capture_totals *c = &out.capture; F(c->frames); F(c->nonzero); F(c->captures); F(c->failures); F(c->rate_hz);
    F(c->frames_each); F(c->max_us); F(c->expected_us);
    struct storage_totals *s = &out.storage; F(s->writes); F(s->mismatches); F(s->failures); F(s->bytes_each);
    F(s->write_max_us); F(s->read_max_us); F(s->mounted); F(s->last_error); F(s->result_writes);
    struct wifi_totals *f = &out.wifi; F(f->tx_bytes); F(f->rx_bytes); F(f->sent); F(f->echoed); F(f->errors); F(f->bad);
    F(f->rtt_max_us); F(f->period_us); F(f->payload_bytes); F(f->ring_bytes);
    struct usb_totals *u = &out.usb; F(u->storage_bytes); F(u->camera_bytes); F(u->reserved0); F(u->storage_reads);
    F(u->storage_failures); F(u->storage_mismatches); F(u->storage_max_us); F(u->input_events); F(u->input_dropped);
    F(u->serial_attachments); F(u->serial_halts); F(u->camera_frames); F(u->camera_failures);
    for (unsigned index = 2; index < 130; ++index) {
        struct row *r = &out.row[index % ROWS];
        r->index = index;
        if (index < 127) continue;
        id = 0;
        F(r->npu_jobs); F(r->npu_max_us); F(r->hfp_gap_max_us); F(r->hfp_frames); F(r->hfp_lost); F(r->hfp_markers);
        F(r->hfp_activations); F(r->hfp_segments); F(r->gpu_jobs); F(r->gpu_failures); F(r->gpu_max_us);
        F(r->dma_copies); F(r->dma_mismatches); F(r->dma_max_us); F(r->capture_frames); F(r->capture_nonzero);
        F(r->capture_max_us); F(r->captures); F(r->capture_failures); F(r->storage_write_us); F(r->storage_read_us);
        F(r->storage_writes); F(r->storage_failures); F(r->wifi_tx_bytes); F(r->wifi_rx_bytes); F(r->wifi_rtt_max_us);
        F(r->wifi_errors); F(r->wifi_bad); F(r->loop_gap_max_us); F(r->level_max); F(r->throttled);
        for (int i = 0; i < 5; ++i) F(r->temp_max[i]);
        F(r->usb_reads); F(r->usb_frames);
    }
    out.snapshots = 2; out.snapshot_seconds = 20;
    for (int i = 0; i < 2; ++i) {
        struct pool_snapshot *p = &out.snapshot[i];
        p->at_s = 20 * i; p->tasks = 100 + i; p->ledger_bytes = (UINT64_C(1) << 40) + i; p->ledger_meta_bytes = 300 + i;
        p->heap_bytes = 400 + i; p->c_heap_bytes = 700 + i; p->deadline_owners = 500 + i; p->files = 600 + i;
    }
    out.npu_histogram[3 * SUB + 10] = out.npu.jobs;  /* every job in one bin of octave 3 */
    out.histogram[H_WIFI][9] = 4;
    out.wifi_outages = 7;
    out.bluetooth_fault_detail = 0x7d001408;
    out.encryption_changes = 11; out.encryption_refreshes = 12; out.voice_refreshes = 13;
    fwrite(&out, sizeof out, 1, stdout);
    return 0;
}
'''

HEAD = ['status', 'end_reason', 'reserved0', 'main_core', 'capture_frames', 'loop_gap_max_ms', 'reserved1', 'elapsed_s']
TOTALS = [('npu', 'jobs mismatches min_ms max_ms sum under_256us over_1s output_bytes'),
          ('hfp', 'encrypted bonded connected disconnected rate voice_on voice_off audio_configs frames lost '
                  'markers dropped segments short_segments tone_failed lossy_segments audio_s frame_gap_max_us '
                  'events_max activation_audio_max_us tone_min_per_mille outages outage_status'),
          ('gpu', 'jobs failures mismatches parked busy kick_max_us collect_max_us kick_sum_us'),
          ('dma', 'copies bytes mismatches copy_bytes max_us'),
          ('capture', 'frames nonzero captures failures rate_hz frames_each max_us expected_us'),
          ('storage', 'writes mismatches failures bytes_each write_max_us read_max_us mounted last_error result_writes'),
          ('wifi', 'tx_bytes rx_bytes sent echoed errors bad rtt_max_us period_us payload_bytes ring_bytes'),
          ('usb', 'storage_bytes camera_bytes reserved0 storage_reads storage_failures storage_mismatches storage_max_us '
                  'input_events input_dropped serial_attachments serial_halts camera_frames camera_failures')]
ROW = ('npu_jobs npu_max_ms hfp_gap_max_ms hfp_frames hfp_lost hfp_markers hfp_activations hfp_segments gpu_jobs '
       'gpu_failures gpu_max_us dma_copies dma_mismatches dma_max_us capture_frames capture_nonzero capture_max_ms '
       'captures capture_failures storage_write_ms storage_read_ms storage_writes storage_failures wifi_tx_bytes '
       'wifi_rx_bytes wifi_rtt_max_ms wifi_errors wifi_bad loop_gap_max_ms level_max throttled').split()
SCALE = {'min_ms': 1e3, 'max_ms': 1e3, 'audio_s': 1e6, 'loop_gap_max_ms': 1e3, 'elapsed_s': 1e6, 'npu_max_ms': 1e3,
         'hfp_gap_max_ms': 1e3, 'capture_max_ms': 1e3, 'storage_write_ms': 1e3, 'storage_read_ms': 1e3,
         'wifi_rtt_max_ms': 1e3}


def layout(work):
    program = work / 'fill'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I', str(APP), '-x', 'c', '-', '-o', str(program)],
                   input=FILL.encode(), check=True)
    payload = subprocess.run([str(program)], check=True, capture_output=True).stdout
    assert len(payload) == HOST.SIZE, (len(payload), HOST.SIZE)
    result = HOST.decode(payload)
    expected = iter(range(1, 1000))
    next(expected)  # the version's place; the version itself is 1

    def check(value, name):
        want = next(expected)
        if name == 'end_reason':
            value = HOST.ENDS.index(value)
        got = round(value * SCALE.get(name.split('.')[-1].split()[-1], 1))
        assert got == want, '%s decoded %r, the C layout gave %d' % (name, value, want)

    for name in HEAD:
        if name.startswith('reserved'):
            next(expected)  # a zero word the decoder does not report
            continue
        check(result[name], name)
    for name, value in zip(('samples', 'level_max', 'throttled_samples'), (result['thermal'][k] for k in
                            ('samples', 'level_max', 'throttled_samples'))):
        check(value, name)
    for value in result['thermal']['level_seconds']:
        check(value, 'level_seconds')
    for value in result['thermal']['max_celsius'].values():
        assert round(value * 1000) == next(expected), 'temp_max'
    assert result['cpu_clock'] == 'cpu points'
    for name in HOST.WORKERS:
        entry = result['workers'][name]
        assert entry['detail_name']
        check(entry['detail'], name + ' detail')
        assert entry['state'] == 'failed' and abs(entry['failed_at_s'] - 1 - HOST.WORKERS.index(name) / 1e6) < 1e-9
    for part, names in TOTALS:
        decoded = dict(result[part])
        decoded['sum'] = decoded['mean_ms'] * decoded['jobs'] if part == 'npu' else None
        for name in names.split():
            if name.startswith('reserved'):
                next(expected)
                continue
            check(decoded[name] if name != 'sum' else decoded['sum'] * 1e3, part + '.' + name)
    assert result['wifi']['rtt']['count'] == 4 and result['wifi']['rtt']['p50_ms_at_most'] == 1.024
    # Octave 3 is [2048, 4096) us in 256 bins of 8 us: bin 10's middle is 2048 + 84 us.
    bins = [0] * (HOST.OCTAVES * HOST.SUB)
    bins[3 * HOST.SUB + 10] = 10
    assert HOST.npu_percentile(bins, 0, 10, 0.5) == 2.132 and HOST.npu_percentile(bins, 10, 20, 0.5) is None
    rows = result['rows']
    assert [r['t_s'] for r in rows] == [i * 10 for i in range(2, 130)], 'the ring holds rows 2..129'
    for row in rows[-3:]:
        expected = iter(range(1, 1000))
        for name in ROW:
            check(row[name], 'row ' + name)
        for value in row['max_celsius']:
            assert round(value * 10) == next(expected), 'row temp_max'
        check(row['usb_reads'], 'row usb_reads')
        check(row['usb_frames'], 'row usb_frames')
    assert result['failed'] == [n for i, n in enumerate(HOST.WORKERS) if 2 >> i & 1] and not result['passed']
    pools = result['pools']
    assert pools['snapshot_seconds'] == 20 and [s['t_s'] for s in pools['snapshots']] == [0, 20]
    for i, s in enumerate(pools['snapshots']):
        assert (s['tasks'], s['ledger_bytes'], s['ledger_meta_bytes'], s['heap_bytes'], s['c_heap_bytes'],
                s['deadline_owners'], s['files']) == (100 + i, (1 << 40) + i, 300 + i, 400 + i, 700 + i, 500 + i,
                                                      600 + i), s
    assert result['wifi']['outages'] == 7, result['wifi']
    assert [result['hfp'][k] for k in ('controller_fault_detail', 'encryption_changes', 'encryption_refreshes',
            'encryption_refreshes_in_voice')] == ['0x7d001408', 11, 12, 13], result['hfp']
    # A version-2 result (before the outages) still decodes, without them; a version-1 result without the snapshots too.
    old = bytearray(payload[:HOST.SIZE_V2])
    old[8:12] = (2).to_bytes(4, 'little')
    assert 'outages' not in HOST.decode(bytes(old))['wifi']
    old = bytearray(payload[:HOST.SIZE_V1])
    old[8:12] = (1).to_bytes(4, 'little')
    assert 'pools' not in HOST.decode(bytes(old))
    return len(payload)


# The snapshot ring over a run of many days, one call a row (10 s) as main.c's loop makes, through result.h's own
# pool_snapshot_due: the snapshots stay evenly spaced from the start and reach the latest row within one period.
SPAN = r'''
#include "result.h"
#include <stdio.h>
static struct result out;
int main(void)
{
    out.snapshot_seconds = ROW_SECONDS;
    for (uint64_t at = 0; at <= UINT64_C(400000); at += ROW_SECONDS) {
        if (!pool_snapshot_due(&out, at)) continue;
        out.snapshot[out.snapshots++].at_s = (uint32_t)at;
        if (out.snapshots < SNAPSHOTS / 2 && out.snapshot_seconds != ROW_SECONDS) return 1;
        for (unsigned i = 0; i < out.snapshots; ++i)
            if (out.snapshot[i].at_s != i * out.snapshot_seconds) return 2;
        if (at - out.snapshot[out.snapshots - 1].at_s >= out.snapshot_seconds) return 3;
    }
    printf("%u %u\n", out.snapshots, out.snapshot_seconds);
    return 0;
}
'''


def span(work):
    program = work / 'span'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I', str(APP), '-x', 'c', '-', '-o', str(program)],
                   input=SPAN.encode(), check=True)
    count, period = map(int, subprocess.run([str(program)], check=True, capture_output=True, text=True).stdout.split())
    # 400,000 s: the period doubled from 10 s while the count stayed between 32 and 64.
    assert HOST.SNAPSHOTS // 2 <= count <= HOST.SNAPSHOTS and period == 10 * 2 ** 10, (count, period)


def trend():
    """The leak judgement on made-up snapshots: a fluctuating steady pool, a slow leak inside the fluctuation, a pool that
    never changes, and a window too short to judge."""
    def run(values, name='heap_bytes'):
        snapshots = [{'t_s': 40 * i, **{p: 7 for p in HOST.POOLS}} for i in range(len(values))]
        for s, v in zip(snapshots, values):
            s[name] = v
        return HOST.pool_trend(snapshots)
    band = [1000 + (i * 37) % 200 for i in range(50)]              # steady: inside one 200-byte band
    assert run(band)['verdict'] == 'steady'
    leak = [b + 30 * i for i, b in enumerate(band)]                # 30 bytes a snapshot under 200 of jitter
    judged = run(leak)
    assert judged['verdict'] == 'climbing' and judged['pools']['heap_bytes']['verdict'] == 'climbing', judged
    assert judged['pools']['tasks']['verdict'] == 'steady'
    assert run([5] * 50, 'files')['verdict'] == 'steady'
    assert run(leak[:20])['verdict'] == 'window too short'
    # The window is the second half: a pool that grows while the run starts and then holds is steady.
    assert run([10 * i for i in range(25)] + [250] * 25)['verdict'] == 'steady'
    assert HOST.failures({'passed': True, 'pools': {'trend': judged}}) == ['pools climbing over the steady window: '
                                                                           'heap_bytes']


def inputs(work):
    class Args:
        inputs, seconds, segment_ms, capture_hz, wifi_period_us, read_back = 'npu,hfp,lan', 0, 6000, 16000, 10000, False
    config = HOST.config(Args)
    assert len(config) == 32 and HOST.CONFIG.unpack(config) == (HOST.CONFIG_MAGIC, 7, 0, 6000, 16000, 10000, 0, 0)
    peer = work / 'peer.bin'
    environment = dict(os.environ, SUNSTONE_LAN_PEER='127.0.0.1')
    subprocess.run([sys.executable, '-B', str(APP / 'host.py'), 'prepare-peer', str(peer), '--port', '0'], env=environment,
                   capture_output=True)
    assert not peer.exists(), 'port 0 is refused'
    subprocess.run([sys.executable, '-B', str(APP / 'host.py'), 'prepare-peer', str(peer)], env=environment, check=True)
    address, port, reserved, token = HOST.LAN_PEER.unpack(peer.read_bytes())
    assert address == bytes([127, 0, 0, 1]) and port == HOST.PEER_PORT and not reserved
    assert peer.stat().st_mode & 0o777 == 0o600, 'the peer input is private'
    return token


def peer(token):
    record = {'echoed': 0, 'bytes': 0, 'ignored': 0, 'short_sends': 0, 'gap_max_ms': 0.0}
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as board:
        server.bind(('127.0.0.1', 0))
        board.settimeout(2)
        board.connect(server.getsockname())
        thread = threading.Thread(target=HOST.serve, args=(server, token, 1.5, record))
        thread.start()
        board.send(bytes(8) + bytes(HOST.PAYLOAD_BYTES - 8))      # another run's token: ignored
        for number in range(3):
            datagram = token + number.to_bytes(4, 'little') + bytes(HOST.PAYLOAD_BYTES - 12)
            board.send(datagram)
            assert board.recv(HOST.PAYLOAD_BYTES + 1) == datagram, 'the echo is the datagram unchanged'
        thread.join()
    assert record['echoed'] == 3 and record['ignored'] == 1 and record['bytes'] == 3 * HOST.PAYLOAD_BYTES


def stack(image):
    """The storage task's proven call depth plus the task reservation fits its declared stack."""
    tool = load('task_stack_depth', ROOT / 'tools/task-stack-depth.py')
    elf = tool.Image(image)
    proof = tool.native_stack_proofs(elf, {'storage_main': elf.target('storage_main')})['storage_main']
    assert proof['status'] == 'proven', proof.get('errors')
    report = json.loads((image.parent / 'os-image' / image.stem / 'task-stacks.json').read_text())
    words = re.search(r'#define STORAGE_STACK_WORDS \(\((\d+)u \+ (\d+)u\) / 8u\)', (APP / 'main.c').read_text())
    declared = (int(words[1]) + int(words[2])) // 8 * 8
    needed = proof['bytes'] + report['port_reservation_bytes']
    assert needed <= declared, 'storage task needs %d bytes, declares %d' % (needed, declared)
    return needed, declared


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, help='the linked sunstone-a733-os-all-services.elf')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        size = layout(work)
        span(work)
        token = inputs(work)
    trend()
    peer(token)
    print('PASS all-services: result layout (%d bytes), pool snapshot ring and leak judgement, inputs, loopback echo peer'
          % size)
    if args.image:
        needed, declared = stack(args.image)
        print('PASS all-services: storage task stack %d of %d bytes' % (needed, declared))


if __name__ == '__main__':
    main()
