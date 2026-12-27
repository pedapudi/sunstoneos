#!/usr/bin/env python3
"""Prove from the linked code of the OS images that the deadline-owner bound is exact (apps/os/os-services.h).

Every task that calls sunstone_deadline_register or sunstone_deadline_register_index takes one slot of a table that the image's own tables size by
OS_DEADLINE_OWNERS (runtime/deadline.c, apps/os/image-tables.c). The bound is a sum of terms: the owners column of each
linked start entry (OS_SERVICE_ROWS), less the DMA0 pool's two tasks when both the audio and the dma entries count them,
plus the board's registering tasks, the application's, the large-region loader's, the background load's and the
latency diagnostic's precise-mode wake tasks. This check counts the registering tasks of each linked image and compares
the count with the slot count that the image's tables store (sunstone_deadline_slot_count).

From the disassembly and symbol table of each image the check builds:
- the direct call graph: bl and b to the first instruction of a function;
- every task creation: a call of xTaskCreateStatic, xTaskCreateStaticAffinitySet or one of the OS and kit wrappers
  (CREATE), with its entry function taken from the argument register (an adrp and add pair, adr or mov). A creation
  whose entry is loaded from a constant array (including the board's guarded stack records in apps/os/main.c)
  creates one task for each function in the array that no other creation in the same function names;
- the tasks that register: a creation whose entry function reaches sunstone_deadline_register through direct calls,
  without passing another task creation.

The tasks of a term are the creations reachable from its root functions, and the creations reachable from the entry
functions of those tasks: each start entry's start function (os_applications, the image's start list), the
application's preparation (os_application_prepare, which creates the main task and the GPU peer), the board's start
(a733_smp_diagnostic_start) and the latency diagnostic's task setup (latency_workload_init). Each creation is taken to
create at most one task; every creation that can register in these images uses static task storage that only one call
can hold. The exceptions are the creations of ARRAYS, each in a loop that passes one element of a static TCB array per
task: such a creation counts as many tasks as the array has elements, the array's size over the size of the main
task's TCB (main_task_state in apps/os/application.c), and must be the only creation of its entry, inside its declared function, or share the elements with a second creation there that
the OS makes for one core (ss_latency_os_task_create).

A registration can also be reached through a function pointer, such as a retirement callback that a service worker
calls. The check finds each function that calls sunstone_deadline_register and that no registering task reaches by
direct calls, and requires it in CALLBACKS with the task it runs in. A registering creation that no term reaches, or a
creation whose entry the check cannot resolve, fails the check.

The check requires, in each image: the registering tasks equal to the image's slot count, each start entry's tasks at
or below its column, and the board's at or below OS_BOARD_DEADLINE_OWNERS. Over all the images, every start entry, and
the audio and dma entries together, must be linked in some image, so that every column takes part in some equality. The
images (GATE_RUNS) are the gate's OS variants and recipes that together link every start entry: no image links all of
them, since the video decoder and encoder are linked per application and the Bluetooth controller service only in
the radio station's images, of which ret-ssh-shell is analysed. The bound of an image that links every
service is the sum of the same columns and terms.

Two mutants are run before the result, both relinked from the compile and link commands of the sup build: the RTC start
entry rebuilt with a second registering task, which the column comparison and the equality must refuse; and the image's
tables rebuilt with the RTC column raised by one and no new task, which the equality must refuse. A third lowers
OS_LATENCY_PRECISE_OWNERS by one in the header the comparison reads, which the latency term's column must refuse in the
precise latency image.
"""
import argparse
import bisect
import collections
import functools
import json
from pathlib import Path
import re
import shlex
import struct
import subprocess

import harness
from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--elf', '{elf:sup}', '--elf', '{elf:ret-gpu}', '--elf', '{elf:ret-vdec}', '--elf', '{elf:ret-venc}',
              '--elf', '{elf:ret-g2d}', '--elf', '{elf:os-deadline-owners}', '--elf', '{elf:ret-latency-bar-precise}',
              '--elf', '{elf:ret-ssh-shell}',
              '--mutant-build', '{build:sup}',
              '--output', '{output}']]
# The sources that create a task or register a deadline owner in the OS images, and the declaration and sizing of the
# bound: a change to one selects this check. The OS and board applications are listed as directories; a new file
# outside them that creates a registering task must be added here.
CHECK_INPUTS = ['apps/os', 'runtime/deadline.c', 'include/sunstone_deadline.h',
                'include/sunstone_deadline_slot.h', 'apps/os/image-tables.c', 'tools/gate_images.py',
                'cmake/sunstone-image.cmake', 'drivers/gpu/gpu_queue.c',
                'drivers/gpu/pvr_gpu_service.c', 'drivers/net/a733_radio_events.c', 'drivers/net/aic8800_netdev.c',
                'drivers/net/a733_radio.c', 'network', 'drivers/npu/npu_runtime_queue.c', 'drivers/npu/npu_service.c',
                'drivers/npu/a733_npu_runtime.c', 'runtime/bg_load.c', 'apps/latency/os-task.c',
                'apps/latency/workload.c', 'runtime/latency.c']
OBJDUMP = '/usr/lib/llvm-21/bin/llvm-objdump'
# The task creations: the function and the argument register that holds the new task's entry function.
CREATE = {'xTaskCreateStatic': 0, 'xTaskCreateStaticAffinitySet': 0, 'os_task_create_static': 1,
          'os_task_create_static_affinity_set': 1, 'ss_task_create_static_affinity_set': 0,
          'os_guarded_task_create_words': 0, 'os_guarded_task_create_affinity_words': 0,
          'os_guarded_task_create_runtime': 0, 'ss_latency_os_task_create': 0}
# The registration entry points: each takes one slot (runtime/deadline.c).
REGISTER = ('sunstone_deadline_register', 'sunstone_deadline_register_index')
# The roots of the terms outside the start list.
APPLICATION_ROOT = 'os_application_prepare'
BOARD_ROOT = 'a733_smp_diagnostic_start'
# Creations that belong to a term of their own wherever they are reached: the large-region loader, which reads through
# the SD0 owner (apps/os/sd_owner.c, the sd row) and so registers no deadline owner of its own.
SHARED_ENTRIES = {'large_load.c:loader': 'large-sd'}
# The latency diagnostic's precise mode (apps/latency/workload.c, OS_LATENCY_DEADLINES): its own term, whose limit is
# OS_LATENCY_PRECISE_OWNERS. latency_workload_init is reached from the application's init hook through a pointer.
LATENCY_ROOT = 'latency_workload_init'
# Creations that make one task per element of a static TCB array: entry -> (creating function, TCB array, why).
ARRAYS = {'workload.c:wake_worker': (LATENCY_ROOT, 'wake_state', 'the latency workload creates one wake task per core in '
                                     'a loop, each with its own wake_state element')}
# The static TCB of the application's main task (apps/os/application.c); its size is sizeof(StaticTask_t).
MAIN_TASK_TCB = 'main_task_state'
# Creations whose task can register but that the OS never creates, with the reason. None now: the network task runs inside
# the radio owner's event loop (drivers/net/a733_radio_events.c) and creates no task of its own.
EXCLUDED = {}
# Functions that register and that no registering task reaches by direct calls, with the task each runs in.
CALLBACKS = {}
# Creating functions reached only through a function pointer, with the term whose tasks reach that pointer: their
# registering creations belong to that term.
POINTER_CREATORS = {
    'npu_runtime_queue_power_start': ('npu', 'the EL0 queue\'s open (apps/os/npu-queue.c open_queue, a backend function of '
                                      'the ring that the npu entry\'s client task serves) starts the idle power owner'),
}


class Image:
    """The symbols, direct call graph and task creations of one linked image."""

    def __init__(self, path):
        self.path = Path(path)
        self.elf = ELFFile(open(path, 'rb'))
        self.funcs, objects, self.byname = {}, {}, collections.defaultdict(list)
        current = None
        for s in self.elf.get_section_by_name('.symtab').iter_symbols():
            kind = s['st_info']['type']
            if kind == 'STT_FILE':
                current = s.name
                continue
            if s['st_shndx'] in ('SHN_UNDEF', 'SHN_ABS'):
                continue
            if kind == 'STT_FUNC' and s['st_value'] not in self.funcs:
                local = s['st_info']['bind'] == 'STB_LOCAL'
                self.funcs[s['st_value']] = (s.name, (current + ':' + s.name) if local and current else s.name)
                self.byname[s.name].append(s['st_value'])
            elif kind == 'STT_OBJECT' and s['st_size']:
                objects[s['st_value']] = s['st_size']
        self.symbols = {s.name: s for s in self.elf.get_section_by_name('.symtab').iter_symbols()
                        if s['st_info']['type'] in ('STT_OBJECT', 'STT_FUNC')}
        okeys = sorted(objects)

        def named(address):
            i = bisect.bisect_right(okeys, address) - 1
            return i >= 0 and address < okeys[i] + objects[okeys[i]]
        self.calls = collections.defaultdict(set)
        self.sites = []                  # (address, creating function, entry or None, [array candidates])
        create = {a: CREATE[n] for n in CREATE for a in self.byname.get(n, ())}
        anonymous = collections.defaultdict(set)
        board_stacks = self.symbols.get('board_tasks')
        board_start = set(self.byname.get(BOARD_ROOT, ()))
        board_references_stacks = False
        text = subprocess.run([OBJDUMP, '-d', '--no-show-raw-insn', str(path)], capture_output=True, text=True,
                              check=True).stdout
        function_line = re.compile(r'^([0-9a-f]+) <.+>:$')
        instruction = re.compile(r'^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$')
        current, regs = None, {}
        for line in text.splitlines():
            m = function_line.match(line)
            if m:
                start = int(m.group(1), 16)
                current, regs = (start if start in self.funcs else None), {}
                continue
            m = instruction.match(line)
            if not m or current is None:
                continue
            here, op, operands = int(m.group(1), 16), m.group(2), m.group(3)
            args = [a.strip() for a in re.split(r',\s*', operands.split('<')[0].split('//')[0])] if operands else []
            if op in ('bl', 'b') and args and re.fullmatch(r'0x[0-9a-f]+|[0-9a-f]+', args[0]):
                target = int(args[0], 16)
                if target in self.funcs and self.funcs[target][0].startswith('__AArch64AbsLongThunk_'):
                    load, branch, target = struct.unpack('<IIQ', self.read(target, 16))
                    # ld.lld's absolute range-extension thunk loads its literal target into x16.
                    assert (load, branch) == (0x58000050, 0xd61f0200), (self.path, hex(here))
                if target in self.funcs and target != current:
                    self.calls[current].add(target)
                    if op == 'bl' and target in create and current not in create:
                        value = regs.get('x%d' % create[target])
                        entry = value if value in self.funcs else None
                        self.sites.append((here, current, entry))
                if op == 'bl':      # a call keeps the callee-saved registers x19 to x28 only
                    regs = {r: v for r, v in regs.items() if r[1:].isdigit() and 19 <= int(r[1:]) <= 28}
                continue
            if not args or not re.fullmatch(r'[xw]\d+|sp', args[0]):
                continue
            destination = 'x' + args[0][1:]
            value = None
            if op == 'adrp' and len(args) >= 2:
                regs[destination] = ('page', int(args[1], 16))
                continue
            if op == 'adr' and len(args) >= 2:
                value = int(args[1], 16)
            elif (op == 'add' and len(args) >= 3 and args[2].startswith('#') and isinstance(regs.get('x' + args[1][1:]), tuple)
                  and regs['x' + args[1][1:]][0] == 'page'):
                value = regs['x' + args[1][1:]][1] + int(args[2][1:], 0)
            elif op == 'mov' and len(args) == 2 and args[1].startswith('x') and args[1] in regs:
                regs[destination] = regs[args[1]]
                continue
            else:
                regs.pop(destination, None)
                continue
            regs[destination] = value
            if (board_stacks is not None and current in board_start and
                    board_stacks['st_value'] <= value < board_stacks['st_value'] + board_stacks['st_size']):
                board_references_stacks = True
            if value not in self.funcs and not named(value):
                anonymous[current].add(value)
        # A creation whose entry is loaded covers the entries of the array
        # referenced by the creator, excluding entries already named directly.
        named_entries = collections.defaultdict(set)
        for _, function, entry in self.sites:
            if entry:
                named_entries[function].add(entry)
        board_loops = sum(function in board_start and entry is None for _, function, entry in self.sites)
        resolved = []
        for here, function, entry in self.sites:
            candidates = []
            if entry is None:
                if function in board_start and board_stacks is not None:
                    if board_references_stacks and board_loops == 1:
                        candidates = [f for f in self.stack_entries(board_stacks) if f not in named_entries[function]]
                else:
                    for address in sorted(anonymous[function]):
                        run = self.pointer_run(address)
                        if len(run) >= 2:
                            candidates += [f for f in run if f not in named_entries[function] and f not in candidates]
            resolved.append((here, function, entry, candidates))
        self.sites = resolved
        self.stop = set(create)
        self.register = {a for name in REGISTER for a in self.byname.get(name, ())}
        self.peer_entries = self.gpu_peer_entries(objects)
        # The OS calls these entries through the immutable linked application declarations.
        main = struct.unpack('<3Q', self.read(self.symbols['ss_application']['st_value'], 24))[2]
        for entry in self.byname.get('main_entry', ()):
            if main:
                assert main in self.funcs
                self.calls[entry].add(main)
        for entry in self.byname.get('peer_entry', ()):
            assert all(peer in self.funcs for peer in self.peer_entries)
            self.calls[entry].update(self.peer_entries)
        self.reached = {}

    def read(self, address, size):
        for section in self.elf.iter_sections():
            if section['sh_type'] == 'SHT_PROGBITS' and section['sh_addr'] <= address < section['sh_addr'] + section['sh_size']:
                return section.data()[address - section['sh_addr']:address - section['sh_addr'] + size]
        return b''

    def pointer_run(self, address):
        """The function addresses stored one after another from address, in a read-only section."""
        for section in self.elf.iter_sections():
            if (section['sh_type'] == 'SHT_PROGBITS' and section['sh_flags'] & 2 and not section['sh_flags'] & 5 and
                    section['sh_addr'] <= address < section['sh_addr'] + section['sh_size']):
                data, offset, run = section.data(), address - section['sh_addr'], []
                while offset + 8 <= len(data):
                    value = struct.unpack_from('<Q', data, offset)[0]
                    if value not in self.funcs:
                        break
                    run.append(value)
                    offset += 8
                return run
        return []

    def stack_entries(self, table):
        """Read the entry pointers in a linked read-only table of {name, entry, words, priority} board task records."""
        section = self.elf.get_section(table['st_shndx'])
        assert section['sh_flags'] & 7 == 2, table.name
        layout = struct.Struct('<8xQI4x')
        size = table['st_size']
        data = self.read(table['st_value'], size)
        assert size and size % layout.size == 0 and len(data) == size, table.name
        entries = []
        for entry, declared in layout.iter_unpack(data):
            assert declared and entry in self.funcs and entry not in entries, table.name
            entries.append(entry)
        return entries

    def name(self, address):
        return self.funcs[address][1]

    def reach(self, start, boundary=frozenset()):
        """The functions that start reaches by direct calls without passing a task creation or a boundary function."""
        key = (start, boundary)
        if key not in self.reached:
            seen, todo = set(), [start]
            while todo:
                n = todo.pop()
                if n in seen or n in self.stop or (n in boundary and n != start):
                    continue
                seen.add(n)
                todo += self.calls.get(n, ())
            self.reached[key] = seen
        return self.reached[key]

    def registers(self, entry):
        return bool(self.reach(entry) & self.register)

    def tcb_size(self):
        """sizeof(StaticTask_t): the size of the application main task's TCB."""
        return self.symbols[MAIN_TASK_TCB]['st_size']

    def word(self, symbol, size=4):
        s = self.symbols[symbol]
        return int.from_bytes(self.read(s['st_value'], size), 'little')

    def start_list(self):
        """(name, start function) of each entry of the image's start list (os_applications)."""
        table, rows = self.symbols['os_applications'], []
        raw = self.read(table['st_value'], table['st_size'])
        for i in range(table['st_size'] // 24):
            name, _pins, start = struct.unpack_from('<3Q', raw, 24 * i)
            text = self.read(name, 64)
            rows.append((text[:text.index(0)].decode(), start))
        return rows

    def gpu_peer_entries(self, objects):
        """Read every declared peer callback from the linked record array."""
        share = self.symbols.get('ss_gpu_shares')
        if not share or not share['st_value']:
            return []
        header = struct.Struct('<QI4x')  # struct ss_gpu_share_set
        assert share['st_size'] == header.size, 'invalid GPU peer set size'
        records, count = header.unpack(self.read(share['st_value'], header.size))
        layout = struct.Struct('<QIIQQ')  # struct ss_gpu_share, include/sunstone_app.h
        assert count and count * layout.size <= objects.get(records, 0), 'invalid GPU peer array or count'
        raw = self.read(records, count * layout.size)
        assert len(raw) == count * layout.size, 'GPU peer declarations span more than linked application data'
        return [row[3] for row in layout.iter_unpack(raw)]

    def tasks(self, roots, boundary=frozenset()):
        """The registering tasks created from roots and from the tasks those create: {(creation, entry)}. The search
        does not enter a boundary function: the root of another term."""
        by_function = collections.defaultdict(list)
        for site in self.sites:
            by_function[site[1]].append(site)
        found, todo, seen = set(), list(roots), set()
        unresolved = []
        while todo:
            root = todo.pop()
            if root in seen:
                continue
            seen.add(root)
            for function in self.reach(root, boundary):
                for here, _, entry, candidates in by_function.get(function, ()):
                    entries = [entry] if entry else candidates
                    if not entries:
                        unresolved.append(here)
                    for e in entries:
                        todo.append(e)
                        if self.registers(e):
                            found.add((here, e))
        return found, unresolved


@functools.lru_cache(maxsize=None)
def columns(text, python_linked):
    """Expand the rows with the same interpreter selection as the linked image."""
    declarations = text + '''
#define COUNT_ROW(NAME, name, prefix, start, with, owners, class) SS_CHECK_ROW(name, owners)
OS_SERVICE_ROWS(COUNT_ROW)
SS_CHECK_BOARD(OS_BOARD_DEADLINE_OWNERS)
SS_CHECK_LATENCY(OS_LATENCY_PRECISE_OWNERS)
'''
    flags = ['-DSUNSTONE_MICROPYTHON=1'] if python_linked else []
    expanded = subprocess.run([harness.CLANG, '-E', '-P', '-x', 'c', *flags, '-'], input=declarations,
                              text=True, capture_output=True, check=True).stdout
    rows = {name: int(count.rstrip('uU')) for name, count in
            re.findall(r'SS_CHECK_ROW\("([^"]+)",\s*([^)]+)\)', expanded)}
    assert rows, 'no OS_SERVICE_ROWS in preprocessed service declaration'
    def value(name):
        return int(re.search(r'SS_CHECK_%s\((\d+)[uU]?\)' % name, expanded).group(1))
    return rows, value('BOARD'), value('LATENCY')


def analyse(image):
    """What one image links and registers, per term."""
    rows = image.start_list()
    starts = {name: start for name, start in rows if image.name(start) != 'os_application_start'}
    application_roots = [image.byname[APPLICATION_ROOT][0]] + [start for _, start in rows if image.name(start) == 'os_application_start']
    terms, unresolved = {}, []
    latency_roots = image.byname.get(LATENCY_ROOT, [])[:1]
    # The mount owner calls these after reading boot.txt. Their tasks still belong to their device.
    launches = {name: image.byname.get('os_' + name + '_launch', []) for name in starts}
    boundary = frozenset(list(starts.values()) + application_roots + latency_roots +
                         [addr for group in launches.values() for addr in group])
    named_terms = [('application', application_roots), ('board', image.byname[BOARD_ROOT][:1])]
    if latency_roots:
        named_terms.append(('latency', latency_roots))
    for name, start in list(starts.items()) + [(n, None) for n, _ in named_terms]:
        roots = [start] + launches[name] if start else dict(named_terms)[name]
        found, missing = image.tasks(roots, boundary)
        terms[name] = found
        unresolved += missing
    for creator, (term, _) in POINTER_CREATORS.items():
        for here, function, entry, candidates in image.sites:
            if term in terms and image.name(function) == creator:
                terms[term] |= {(here, e) for e in ([entry] if entry else candidates) if image.registers(e)}
    everything = set().union(*terms.values())
    shared, excluded = collections.defaultdict(set), set()
    for task in everything:
        key = image.name(task[1])
        if key in SHARED_ENTRIES:
            shared[SHARED_ENTRIES[key]].add(task)
        if key in EXCLUDED:
            excluded.add(task)
    for name in terms:
        terms[name] -= excluded | set().union(*shared.values())
    # Every registering creation of the image must lie in a term, unless excluded.
    unattributed = []
    for here, function, entry, candidates in image.sites:
        for e in ([entry] if entry else candidates):
            if image.registers(e) and (here, e) not in everything:
                unattributed.append('%s creates %s at %#x' % (image.name(function), image.name(e), here))
    callers = {f for f, targets in image.calls.items() if targets & image.register}
    covered = set()
    for _, e in everything:
        covered |= image.reach(e)
    # The tasks of each registering creation: one, or the elements of its TCB array.
    counts, arrays = {}, []
    peers = len(image.peer_entries)
    for here, e in everything:
        counts[(here, e)] = 1
        key = image.name(e)
        if image.funcs[e][0] == 'peer_entry':
            counts[(here, e)] = peers
        if key in ARRAYS:
            function, array, _ = ARRAYS[key]
            sites = [site for site in image.sites if e in ([site[2]] if site[2] else site[3])]
            # The array's elements are shared by the sites: a creation for the cores the application's tasks run on and one
            # for a core whose task the OS creates (ss_latency_os_task_create) each take some elements of wake_state, so the
            # first site counts the whole array and the others none.
            if not sites or any(image.name(site[1]) != function for site in sites):
                arrays.append('%s is created at %d sites (%s), not only in %s' % (
                    key, len(sites), ', '.join(image.name(site[1]) for site in sites), function))
                continue
            size, tcb = image.symbols[array]['st_size'], image.tcb_size()
            if size % tcb:
                arrays.append('%s is %d bytes, not a whole number of %d-byte TCBs' % (array, size, tcb))
                continue
            counts[(here, e)] = size // tcb if here == min(site[0] for site in sites) else 0
    return {'starts': starts, 'terms': terms, 'shared': shared, 'excluded': excluded,
            'unresolved': unresolved, 'unattributed': unattributed + arrays,
            'uncovered': sorted(image.name(f) for f in callers - covered), 'counts': counts,
            'tasks': sum(counts[t] for t in everything - excluded), 'slots': image.word('sunstone_deadline_slot_count')}


def compare(results, text):
    """The refusals of the columns in text against the analysed images; an empty list proves them."""
    refusals = []
    declared = set()
    for path, r in results.items():
        rows, board, latency = columns(text, r['python_linked'])
        declared.update(rows)
        image = Path(path).parent.name + '/' + Path(path).name
        for name in r['starts']:
            if name not in rows:
                refusals.append('%s: start entry "%s" has no row in OS_SERVICE_ROWS' % (image, name))
        limits = {name: rows.get(name, 0) for name in r['starts']}
        limits['board'] = board
        limits['latency'] = latency
        for name, found in r['terms'].items():
            count = sum(r['counts'][t] for t in found)
            if name in limits and count > limits[name]:
                refusals.append('%s: %s creates %d registering tasks (%s), its column is %d' % (
                    image, name, count, ', '.join(sorted(r['names'][t] for t in found)), limits[name]))
        if r['tasks'] != r['slots']:
            refusals.append('%s: %d registering tasks for %d slots' % (image, r['tasks'], r['slots']))
        for note in r['unresolved']:
            refusals.append('%s: a task creation at %#x whose entry function the check cannot resolve' % (image, note))
        for note in r['unattributed']:
            refusals.append('%s: a registering task outside every term: %s' % (image, note))
        for name in r['uncovered']:
            if name not in CALLBACKS:
                refusals.append('%s: %s registers but no registering task reaches it by direct calls' % (image, name))
    for name in declared:
        if not any(name in r['starts'] for r in results.values()):
            refusals.append('start entry "%s" is linked in no analysed image' % name)
    if not any('audio' in r['starts'] and 'dma' in r['starts'] for r in results.values()):
        refusals.append('no analysed image links both the audio and the dma start entries')
    seen_uncovered = set().union(*(set(r['uncovered']) for r in results.values()))
    for name in CALLBACKS:
        if name not in seen_uncovered:
            refusals.append('CALLBACKS names %s, which no analysed image holds as an uncovered registration' % name)
    seen_excluded = {key for r in results.values() for key in r['excluded_names']}
    for key in EXCLUDED:
        if key not in seen_excluded:
            refusals.append('EXCLUDED names %s, which no analysed image creates' % key)
    return refusals


def summarize(image, r):
    r['python_linked'] = 'os_python_command' in image.symbols
    names = {}
    for found in list(r['terms'].values()) + list(r['shared'].values()) + [r['excluded']]:
        for here, e in found:
            names[(here, e)] = image.name(e)
    r['names'] = names
    r['excluded_names'] = sorted({image.name(e) for _, e in r['excluded']})
    return r


def mutant_image(build, elf, output, tag, chosen, mutate):
    """The image of build relinked with one object recompiled: the source that chosen selects among the objects linked
    into elf, rewritten by mutate."""
    links = [p for p in (build / 'CMakeFiles').glob('*.dir/link.txt') if (' -o ' + elf.name + ' ') in p.read_text() or
             p.read_text().rstrip().endswith(' -o ' + elf.name)]
    assert len(links) == 1, 'no single link command writes %s' % elf.name
    link = shlex.split(next(l for l in links[0].read_text().splitlines() if ' -o ' in l))
    entries = []
    for e in json.loads((build / 'compile_commands.json').read_text()):
        command = shlex.split(e['command'])
        obj = command[command.index('-o') + 1]
        if chosen(Path(e['file'])) and any(a.endswith(obj) for a in link):
            entries.append((e, command, obj))
    assert len(entries) == 1, 'the link of %s takes %d objects of the chosen source' % (elf.name, len(entries))
    entry, command, obj = entries[0]
    source = Path(entry['file'])
    if not source.is_absolute():
        source = Path(entry['directory']) / source
    copy = output / ('%s%s' % (tag, source.suffix))
    copy.write_text(mutate(source.read_text()))
    command[command.index('-o') + 1] = str(output / (tag + '.o'))
    command[command.index('-c') + 1] = str(copy)
    command[1:1] = ['-iquote', str(source.parent)]
    done = subprocess.run(command, cwd=entry['directory'], capture_output=True, text=True)
    assert done.returncode == 0, 'the mutant %s does not compile:\n%s' % (source.name, done.stderr)
    relative = [i for i, a in enumerate(link) if a.endswith(obj)]
    assert len(relative) == 1, 'the link command does not name %s once' % obj
    link[relative[0]] = str(output / (tag + '.o'))
    link[link.index('-o') + 1] = str(output / (tag + '.elf'))
    link = [a for a in link if not a.startswith('-Wl,-Map,')]
    done = subprocess.run(link, cwd=build, capture_output=True, text=True)
    assert done.returncode == 0, 'the mutant image does not link:\n' + done.stderr[-2000:]
    return output / (tag + '.elf')


def second_rtc_task(text):
    """apps/os/rtc.c with a second registering task created in its start entry."""
    start = 'int os_rtc_start(void)\n{'
    creation = 'owner.task=os_guarded_task_create_affinity(rtc_task,"os-rtc",'
    assert text.count(start) == text.count(creation) == 1, 'apps/os/rtc.c no longer creates its owner as expected'
    text = text.replace(start, 'static StaticTask_t second_tcb;\n' + start, 1)
    return text.replace(creation, '(void)os_guarded_task_create_affinity(rtc_task,"os-rtc-2",2048,NULL,4,'
                        '&second_tcb,1);\n    ' + creation, 1)


def raised_rtc_column(text):
    """apps/os/os-services.h with the RTC column raised by one."""
    raised = re.sub(r'(X\(RTC, "rtc", os_rtc, os_rtc_start, OS_ALWAYS, )1(, OS_OPTIONAL\))', r'\g<1>2\2', text)
    assert raised != text, 'apps/os/os-services.h no longer has the RTC row the mutant raises'
    return raised


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--elf', type=Path, action='append', required=True)
    parser.add_argument('--mutant-build', type=Path, required=True, help='the build whose ELF is the first --elf')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    text = (ROOT / 'apps/os/os-services.h').read_text()
    results = {}
    for path in args.elf:
        image = Image(path)
        results[str(path)] = summarize(image, analyse(image))
    refusals = compare(results, text)
    def mutated(elf, header):
        image = Image(elf)
        changed = dict(results)
        changed[str(args.elf[0])] = summarize(image, analyse(image))
        return compare(changed, header)
    first = '%s/%s' % (args.elf[0].parent.name, args.elf[0].name)
    # Mutant 1: a second registering task in the RTC entry, column unchanged.
    elf = mutant_image(args.mutant_build, args.elf[0], args.output, 'mutant-rtc',
                       lambda p: p.match('apps/os/rtc.c'), second_rtc_task)
    caught = [r for r in mutated(elf, text) if 'rtc creates 2 registering tasks' in r]
    assert caught, 'the mutant with a second registering RTC task passed the comparison'
    # Mutant 2: the image's tables built with the RTC column raised by one, no new task.
    raised = raised_rtc_column(text)
    # The raised copy is included first; its include guard then keeps the tables' own include of the header out.
    header = args.output / 'raised-os-services.h'
    header.write_text(raised)
    elf = mutant_image(args.mutant_build, args.elf[0], args.output, 'mutant-tables', lambda p: p.name == 'image-tables.c',
                       lambda source: '#include "%s"\n' % header + source)
    caught_raised = [r for r in mutated(elf, raised) if r.startswith(first + ':') and 'registering tasks for' in r]
    assert caught_raised, 'the tables with a raised RTC column passed the comparison'
    # Mutant 3: the latency diagnostic's column lowered by one, the precise image unchanged.
    assert any(r['terms'].get('latency') for r in results.values()), 'no analysed image has the precise latency term'
    lowered = re.sub(r'^(#define OS_LATENCY_PRECISE_OWNERS )(\d+)u$', lambda m: '%s%du' % (m.group(1), int(m.group(2)) - 1),
                     text, flags=re.M)
    assert lowered != text, 'apps/os/os-services.h no longer defines OS_LATENCY_PRECISE_OWNERS as the mutant expects'
    caught_latency = [r for r in compare(results, lowered) if 'latency creates' in r]
    assert caught_latency, 'the lowered latency column passed the comparison'
    report = {'images': {p: {'slots': r['slots'], 'tasks': r['tasks'], 'starts': sorted(r['starts']),
                             'terms': {n: sorted(r['names'][t] for t in found) for n, found in r['terms'].items()},
                             'shared': {n: sorted(r['names'][t] for t in found) for n, found in r['shared'].items()},
                             'uncovered_registrations': r['uncovered']} for p, r in results.items()},
              'mutants': {'second-rtc-task': caught, 'raised-rtc-column': caught_raised,
                          'lowered-latency-column': caught_latency},
              'refusals': refusals, 'passed': not refusals, 'physical_access': False}
    (args.output / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    assert not refusals, 'the deadline-owner bound differs from the linked code:\n  ' + '\n  '.join(refusals)
    for path, r in results.items():
        print('  %-60s %2d registering tasks, %2d slots' % (Path(path).parent.name + '/' + Path(path).name, r['tasks'], r['slots']))
    print('PASS deadline-owners: %d images; the three mutants refused' % len(results))


if __name__ == '__main__':
    main()
