#!/usr/bin/env python3
"""The services a session grants: wire sizes, refused compositions and the service ids (apps/os/grants.c).

Compiles the production functions for the host and checks, for every subset of the granted services, that the thermal
record's size equals what the host session builder (apps/os/host.py) computes for the same records, that exactly the rows of
the refusal table are refused in each lifetime, that each row names a reason, and that every service has its own id in every image.
"""
import argparse
import itertools
import json
import re
import subprocess
from pathlib import Path
from harness import CLANG, environment

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ('apps/os/grants.c', 'apps/os/os.h', 'apps/os/os-services.h', 'apps/os/host.py', 'tools/sunstone_abi.py')
# The grants, records and supervised ids come from the declaration (apps/os/os-services.h): the harness prints the grant
# bits and service ids as C compiles them, and the host builder's records (apps/os/host.py) are read from the same rows.
GATE_RUNS = [['--build', '{build:sup}', '--output', '{output}']]
HARNESS = r'''
#include "os.h"
#include <stdio.h>
const struct os_session *os_session_validated(void){return NULL;}
int main(void)
{
    for(unsigned m=0;m<=8;++m)printf("W %u %u %u\n",m,os_worker_cores(m),os_first_worker(m));
#define GRANT(NAME,bit,with) printf("G %s %u %d\n",#NAME,(unsigned)OS_GRANT_##NAME,(int)OS_LINKED_##NAME);all|=OS_GRANT_##NAME;
    for(unsigned m=0;m<8;++m)printf("C %u %d\n",m,os_npu_core_granted(m,os_worker_cores(m),os_npu_queue_core()));
    printf("Q %u\n",os_npu_queue_core());
    unsigned all=0;OS_GRANT_ROWS(GRANT)
#define SERVICE(NAME,name,window,grant,with) with(printf("S %s %u %u %s\n",#NAME,(unsigned)OS_SERVICE_##NAME,(unsigned)(grant),name);)
    OS_SUPERVISED_ROWS(SERVICE)
    printf("N %u\n",(unsigned)OS_SERVICES);
    for(unsigned l=A733_LIFETIME_SUPERVISED;l<=A733_LIFETIME_RESIDENT;++l)for(unsigned g=0;g<=all;++g)if(!(g&~all)){
        const unsigned row=os_composition_refused(g,l);
        printf("%u %u %zu %u %s\n",l,g,os_session_wire_bytes(g),row,row?os_composition_reason(row):"");
    }
    return 0;
}
'''
# The admitted session is validated once: after the first success, os_session_admitted and os_granted are loads.
CACHE_HARNESS = r'''
#include "os.h"
#include <stdio.h>
static struct os_session session;
static unsigned validations,sealed;
const struct os_session *os_session_validated(void){++validations;return sealed?&session:NULL;}
int main(void)
{
    session.granted=OS_GRANT_AUDIO|OS_GRANT_RADIO;
    /* Before admission nothing is cached and nothing is granted. */
    if(os_granted(OS_GRANT_AUDIO)||os_session_admitted()||validations!=2)return 1;
    sealed=1;
    if(!os_granted(OS_GRANT_AUDIO)||validations!=3)return 2;
    for(unsigned i=0;i<100000;++i){
        if(os_session_admitted()!=&session||!os_granted(OS_GRANT_RADIO)||!os_granted(OS_GRANT_AUDIO|OS_GRANT_RADIO)||
           os_granted(OS_GRANT_NPU)||os_granted(0)||os_granted(OS_GRANT_AUDIO|OS_GRANT_NPU))return 3;
    }
    printf("%u\n",validations);
    return validations==3?0:4;
}
'''
INCLUDES = ['apps/os', 'apps/board', 'platform/a733-storage-update', 'platform/a733-smp-cached', 'drivers/usb', 'include']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--build', type=Path, required=True, help='a configured OS build directory, for its compile flags')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    flags = (args.build / 'CMakeFiles/sunstone-a733-os-core.dir/flags.make').read_text()
    defines = re.search(r'^C_DEFINES = (.*)$', flags, re.M).group(1).split()
    includes = re.search(r'^C_INCLUDES = (.*)$', flags, re.M).group(1).split()
    (args.output / 'harness.c').write_text(HARNESS)
    exe = args.output / 'grants'
    command = [CLANG, '-std=gnu11', '-O1', '-w', '-no-pie', *defines, *includes, '-I' + str(ROOT / 'apps/os'),
               str(ROOT / 'apps/os/grants.c'), str(args.output / 'harness.c'), '-o', str(exe)]
    done = subprocess.run(command, capture_output=True, text=True, env=environment())
    assert done.returncode == 0, done.stderr[-1500:]
    rows = {}
    placement = {}
    npu_granted = {}
    queue_core = None
    grants, supervised, count = {}, [], 0
    for line in subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.splitlines():
        if line.startswith('W '):
            _, main, mask, first = line.split()
            placement[int(main)] = (int(mask), int(first))
            continue
        if line.startswith('C '):
            _, main, granted = line.split()
            npu_granted[int(main)] = int(granted)
            continue
        if line.startswith('Q '):
            queue_core = int(line.split()[1])
            continue
        if line.startswith('G '):
            _, name, bit, linked = line.split()
            grants[name] = int(bit)
            continue
        if line.startswith('S '):
            _, name, number, needs, label = line.split(' ', 4)
            supervised.append((name, int(number), int(needs), label.strip('"')))
            continue
        if line.startswith('N '):
            count = int(line.split()[1])
            continue
        lifetime, granted, size, refused, reason = (line.split(' ', 4) + [''])[:5]
        rows.setdefault(int(lifetime), {})[int(granted)] = (int(size), int(refused), reason)

    (args.output / 'cache.c').write_text(CACHE_HARNESS)
    cache_exe = args.output / 'cache'
    done = subprocess.run([CLANG, '-std=gnu11', '-O1', '-w', '-no-pie', *defines, *includes, '-I' + str(ROOT / 'apps/os'),
                           str(ROOT / 'apps/os/grants.c'), str(args.output / 'cache.c'), '-o', str(cache_exe)],
                          capture_output=True, text=True, env=environment())
    assert done.returncode == 0, done.stderr[-1500:]
    done = subprocess.run([str(cache_exe)], capture_output=True, text=True)
    assert done.returncode == 0, ('the admitted session was validated again after the first success', done.returncode, done.stdout)
    # The full validation is called from nowhere else: no hot path (the thermal step, the application and USB waits, the
    # service supervisor) can reach os_session_valid or the decode again.
    callers = sorted(str(p.relative_to(ROOT)) for p in [*(ROOT / 'apps').rglob('*.c'), *(ROOT / 'drivers').rglob('*.c')]
                     if re.search(r'\bos_session_validated\(|\bos_session_valid\(|\bos_session_decode', p.read_text()))
    assert set(callers) <= {'apps/os/admission.c', 'apps/os/session.c', 'apps/os/start.c', 'apps/os/grants.c'}, callers
    # Worker placement: a main task on a Cortex-A55 core may use the other A55 cores, one on a Cortex-A76 core every other core,
    # and none without a main core; the first worker of a single extra task (the GPU peer) is in the main task's cluster before
    # any other core, and the interrupt cores 0 and 1 come last.
    bits = lambda *c: sum(1 << x for x in c)
    a55, every = bits(0, 1, 2, 3, 4, 5), bits(*range(8))
    expect = {m: ((a55 if m < 6 else every) & ~(1 << m) if m < 8 else 0) for m in range(9)}
    assert {m: mask for m, (mask, _) in placement.items()} == expect, placement
    first = {0: 2, 1: 2, 2: 3, 3: 2, 4: 2, 5: 2, 6: 7, 7: 6, 8: 8}
    assert {m: core for m, (_, core) in placement.items()} == first, placement
    # The NPU core of the grant (struct ss_grant.npu_core): the main task of an application is placed on the queue's core or the
    # queue's core is one of its worker cores, where the application creates the task, so every main core is granted it. The
    # grant and the queue's own test (apps/os/npu-queue.c on_core) use the one function.
    assert queue_core == 1, queue_core
    assert npu_granted == {m: 1 for m in range(8)}, npu_granted
    queue_source = (ROOT / 'apps/os/npu-queue.c').read_text()
    assert 'portGET_CORE_ID()==os_npu_queue_core()' in queue_source and 'OS_NPU_CORE' not in queue_source, 'the queue tests another core'
    application_source = (ROOT / 'apps/os/application.c').read_text()
    assert application_source.count('os_npu_queue_core()') == 1 and 'OS_NPU_CORE' not in application_source, 'the grant names another core'
    mutated = queue_source.replace('os_npu_queue_core()', '2u')
    assert 'portGET_CORE_ID()==os_npu_queue_core()' not in mutated      # the mutation the two assertions above refuse
    for main, (mask, _) in placement.items():
        if main < 6:
            assert not mask & bits(6, 7), main
    import importlib.util
    spec = importlib.util.spec_from_file_location('session_host', ROOT / 'apps/os/host.py')
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    # Both lifetimes (supervised 1, resident 2) cover the same subsets.
    assert sorted(rows) == [1, 2] and rows[1].keys() == rows[2].keys(), sorted(rows)
    tables = {}
    for lifetime, sets in rows.items():
        for granted, (size, refused, reason) in sets.items():
            # The size the host builder writes into the thermal record: the prefix and every service record that is present.
            expected = host.PREFIX_BYTES + host.SERVICE_BYTES[host.THERMAL] + sum(
                r['bytes'] for r in host.RECORDS.values() if granted & grants[r['grant']])
            assert size == expected, (granted, size, expected)
            assert (refused != 0) == bool(reason), (lifetime, granted, refused, reason)
        # A single service is never refused; every refused set holds at least two, and a superset of a refused set is refused.
        for granted, (_, refused, _) in sets.items():
            if bin(granted).count('1') < 2:
                assert not refused, (lifetime, granted)
            if refused:
                assert all(sets[g][1] for g in sets if g & granted == granted), (lifetime, granted)
        names = lambda g: '+'.join(n for n, b in grants.items() if g & b)
        tables[lifetime] = sorted({names(g): sets[g][2] for g in sets
                                   if sets[g][1] and not any(sets[h][1] for h in sets if h != g and h & g == h)}.items())
    # Resident CPU grants are refused beside live capture and the radio owner in the resident lifetime only.
    cpu = grants['CPU_CLOCK']
    for other in ('AUDIO', 'RADIO'):
        assert rows[2][cpu | grants[other]][1] and not rows[1][cpu | grants[other]][1], other
    # The radio owner serving the Bluetooth controller alone (RADIO without STATION) was measured beside the NPU
    # (apps/os/grants.c): admitted in both lifetimes; with the station refused in both.
    npu, station = grants['NPU'], grants['RADIO'] | grants['STATION']
    for lifetime in (1, 2):
        assert not rows[lifetime][npu | grants['RADIO']][1], lifetime
        assert rows[lifetime][npu | station][1], lifetime
    # The NPU and live I2S capture share no hardware: the NPU has its own clock client, interrupt and pool, and the I2S
    # stream has DMA0 and its pins. They are admitted together in every lifetime that admits each.
    for lifetime in (1, 2):
        assert not rows[lifetime][npu | grants['AUDIO']][1], lifetime
    # The grant bits are distinct, one per row, and every record names a grant. The supervised ids follow the application
    # (5) in row order, every row's grant is a set of declared grants, and every service has its id in every image.
    assert len(grants) == len(set(grants.values())) and all(b and not b & (b - 1) for b in grants.values()), grants
    assert all(r['grant'] in grants for r in host.RECORDS.values()), host.RECORDS
    every = sum(grants.values())
    assert [n for _, n, _, _ in supervised] == list(range(6, 6 + len(supervised))) and count == 6 + len(supervised), (supervised, count)
    assert all(not needs & ~every for _, _, needs, _ in supervised), supervised
    declared = host.abi.os_service_rows('OS_SUPERVISED_ROWS')
    assert all(row[4] == 'OS_ALWAYS' for row in declared), declared
    assert [s[0] for s in supervised] == [row[0] for row in declared]
    (args.output / 'result.json').write_text(json.dumps({'passed': True, 'subsets': len(rows[1]), 'refused_minimal_sets': {
        'supervised': dict(tables[1]), 'resident': dict(tables[2])}}, indent=2) + '\n')
    print('PASS session grants: %d subsets in each lifetime, wire sizes match the host builder, %d supervised and %d resident '
          'minimal refused compositions' % (len(rows[1]), len(tables[1]), len(tables[2])))


if __name__ == '__main__':
    main()
