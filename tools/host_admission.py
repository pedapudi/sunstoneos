#!/usr/bin/env python3
"""Host pre-flight of the EL3 admission of an OS image, run with the image's own admission code.

A returning image stops at EL3 admission (a733_smp_stop(1, detail)) when its contract or session is refused. This
tool builds, for the host, the admission code of the image under test: apps/os/admission.c (or the cpu-return
patched copy in the build tree), apps/os/session.c, apps/board/admission.c, the storage digest, the image's build
ID and its application's name, all with the compile definitions of the image's own configured build. It then runs
them on the bytes the runner will send: the session uploaded to A733_BOARD_SESSION_ADDRESS and the contract the
launcher completes (platform/a733-smp-supervised/launch.c: arming time, startup deadline, diagnostic deadline and
expiry from the image's lifetime). A refusal names the failing term as the board's stop detail does
(include/a733_admission_refusal.h, tools/a733-crumbs.py).

No device access. The build directory is the CMake build that produced the image (found from the image's path);
a queued run executes the harness frozen with its submission.
"""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[1]
CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
CLANG = Path(os.environ.get('SUNSTONE_HOST_CLANG', '/usr/bin/clang-21'))
COUNTER_HZ = 24_000_000
STARTUP_SECONDS = 1
# The counter at the EL3 check, after the launcher armed the board: the launcher's own work and the jump to EL3.
EL3_DELAY_TICKS = COUNTER_HZ // 10
CONTRACT_OFFSETS = {'magic': 0, 'armed_at': 80, 'startup_deadline': 88, 'diagnostic_deadline': 96, 'expires_at': 104}
STUBS = '#include <stdio.h>\n#include <stdlib.h>\n#define S(n) void n(void) { fprintf(stderr, "unmodelled: " #n "\\n"); exit(4); }\n'


class Unavailable(RuntimeError):
    """The host admission could not be built or run for this image; nothing was decided."""


class AdmissionRefused(ValueError):
    """The image's own admission code refuses this session; the message names the failing term."""

    def __init__(self, message, detail, term, sub):
        super().__init__(message)
        self.detail, self.term, self.sub = detail, term, sub


def load(name, path):
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(command, **kwargs):
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True, **kwargs)
    return result


def find_build(image):
    """The CMake build directory and source root of an image built there, or None."""
    for directory in Path(image).resolve().parents:
        cache = directory / 'CMakeCache.txt'
        if cache.is_file():
            home = re.search(r'^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$', cache.read_text(), re.M)
            return directory, Path(home.group(1)) if home else ROOT
    return None


def symbol_bytes(elf, name):
    table = elf.get_section_by_name('.symtab')
    found = [s for s in table.iter_symbols() if s.name == name and s['st_shndx'] != 'SHN_UNDEF'] if table else []
    if len(found) != 1:
        return None
    section = elf.get_section(found[0]['st_shndx'])
    offset = int(found[0]['st_value']) - section['sh_addr']
    return section.data()[offset:offset + int(found[0]['st_size'])]


# The start entries that apps/os/session.c tests as weak references: a session may grant a device only when the image links its
# service. The harness defines each one that the image defines, so that the decode judges the grant as the image would.
LINKED_STARTS = ('os_headset_start', 'os_video_decode_start', 'os_video_encode_start')


def linked_starts(image):
    with Path(image).open('rb') as stream:
        table = ELFFile(stream).get_section_by_name('.symtab')
        names = {s.name for s in table.iter_symbols() if s['st_shndx'] != 'SHN_UNDEF'} if table else set()
    return [name for name in LINKED_STARTS if name in names]


def returning_magic(profile):
    """The contract magic of the returning lifetime in an image's os_contract_profile (apps/os/admission.c).

    The profile names one magic per lifetime: supervised, resident, returning. An image built before the returning
    lifetime had its own magic has a two-word profile and returns under the supervised magic."""
    import struct
    words = struct.unpack_from('<%dQ' % (len(profile) // 8), profile)
    return words[2] if len(words) > 2 and words[2] else words[0]


def contract_magic(profile, lifetime='returning'):
    """Select a lifetime the linked image admits; zero never grants entry."""
    import struct
    if lifetime == 'returning':
        return returning_magic(profile)
    if lifetime != 'resident':
        raise ValueError('unknown OS lifetime: ' + lifetime)
    words = struct.unpack_from('<%dQ' % (len(profile) // 8), profile)
    if len(words) < 2 or words[1] != 0x415337334f524331:
        raise ValueError('the image does not admit the resident lifetime')
    return words[1]


def image_facts(image, tree=ROOT):
    """Application name, returning contract magic, admitted magics and lifetime of an OS image with an application."""
    with Path(image).open('rb') as stream:
        elf = ELFFile(stream)
        profile = symbol_bytes(elf, 'os_contract_profile')
        marker = symbol_bytes(elf, 'os_cpu_return_watchdog')
        host = load('host_admission_records', tree / 'apps/os/host.py')
        info = host.image_info(image)
        application, symbols = info['application'], info['symbols']
        if application is None or profile is None or marker is None:
            raise Unavailable('not a returning OS image with an application')
        import struct
        return {'application': application, 'contract_magic': returning_magic(profile),
                'contract_magics': profile,
                'profile': [m for m in struct.unpack_from('<%dQ' % (len(profile) // 8), profile) if m],
                'seconds': struct.unpack_from('<5Q', marker)[4],
                'session_staging': getattr(host, 'STAGING_BYTES', 1 << 16),
                'session_storage': host.session_capacity(symbols) if 'os_session_storage_bytes' in symbols else None}


def npu_data_source(image):
    """C definitions of the NPU data the admission reads from the linked image: the client model and the queue's link table. They are the image's own bytes, read from its ELF."""
    import struct
    with Path(image).open('rb') as stream:
        elf = ELFFile(stream)
        model = symbol_bytes(elf, 'os_npu_client_model')
        edges = symbol_bytes(elf, 'ss_npu_queue_edges')
    if model is None:
        raise Unavailable('the image has no NPU data (os_npu_client_model)')
    links = struct.unpack_from('<Q', edges, 8)[0] if edges is not None and len(edges) >= 16 else 0
    return ('#include "os.h"\n#include "npu.h"\n#include "sunstone_npu_queue.h"\n'
            'const unsigned os_npu_client_model = %du;\n'
            'const struct ss_npu_queue_edges ss_npu_queue_edges = {0, %du};\n'
            % (struct.unpack('<I', model[:4])[0], links))


def harness_key(image, sources):
    h = hashlib.sha256(Path(image).read_bytes())
    for path in sources:
        h.update(Path(path).read_bytes())
    return h.hexdigest()[:24]


def own_source(image, build_dir, source, *, source_tree=None, target=None):
    """Verify the CMake source path and the build ID carried by the ELF.

    A snapshot build needs the original path to relocate CMake's include flags.
    A build in the configured source tree also needs its files to exist.
    """
    cache = Path(build_dir) / 'CMakeCache.txt'
    home = re.search(r'^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$', cache.read_text(), re.M) if cache.is_file() else None
    if not home:
        raise Unavailable('the build directory %s has no CMakeCache.txt naming its source tree' % build_dir)
    tree = Path(home.group(1))
    if Path(source).resolve() != tree.resolve():
        raise Unavailable('the admission sources must come from the tree the image was built from, %s, not %s' % (tree, source))
    if source_tree is None and not (tree / 'CMakeLists.txt').is_file():
        raise Unavailable('the source tree %s of the build %s is missing or has moved; rebuild the image' % (tree, build_dir))
    with Path(image).open('rb') as stream:
        carried = symbol_bytes(ELFFile(stream), 'a733_smp_build_id')
    target = target or Path(image).stem
    recorded = Path(build_dir) / 'os-image' / ('' if target == 'sunstone-a733-os' else target) / (target + '-build-id.c')
    if carried is None or not recorded.is_file() or bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', recorded.read_text())) != carried:
        raise Unavailable('the image %s does not carry the build ID that %s recorded; it is not the image of that build' % (image, build_dir))
    return tree


# The admission units of a source tree from before apps/os/host-admission-units.txt existed.
LEGACY_UNITS = [('apps/os/session.c',), ('apps/os/grants.c',), ('drivers/storage/storage_digest.c',),
                ('drivers/clock/a733_cpu_clock.c', 'quiet'), ('apps/os/npu-declaration.c', 'quiet'),
                ('drivers/npu/npu_declaration.c', 'quiet')]


def source_units(source):
    """The admission units that the source tree lists, each a tuple of its path and its flags."""
    listed = Path(source) / 'apps/os/host-admission-units.txt'
    if not listed.is_file():
        return LEGACY_UNITS
    return [tuple(line.split()) for line in listed.read_text().splitlines() if line.strip() and not line.startswith('#')]


def snapshot_includes(flags, original, snapshot):
    """Map include directories inside the configured source tree to the corresponding copy at the submitted commit."""
    def mapped(path):
        directory = Path(path)
        return str(snapshot / directory.relative_to(original)) if directory.is_relative_to(original) else path

    result = []
    for flag in flags:
        for option in ('-I', '-isystem', '-iquote', '-idirafter'):
            if flag.startswith(option) and len(flag) > len(option):
                flag = option + mapped(flag[len(option):])
                break
        result.append(mapped(flag))
    return result


def build_harness(image, build=None, cache=None, *, source_tree=None, image_origin=None):
    """Build with the image's compile definitions and, when supplied, the immutable session checkout's sources and headers."""
    image = Path(image)
    cache = Path(cache) if cache else CACHE / 'preflight'
    # A queue entry renames its copy image.elf. Only the CMake location and target name come from the original path.
    origin = Path(image_origin) if image_origin is not None else image
    located = find_build(origin) if build is None else build
    digest = hashlib.sha256(image.read_bytes()).hexdigest()
    if source_tree is not None:
        source_tree = Path(source_tree).resolve()
        head = run(['git', '-C', source_tree, 'rev-parse', '--verify', 'HEAD^{commit}'])
        if head.returncode:
            raise Unavailable('the submitted source tree has no Git revision: %s' % source_tree)
        pinned = cache / 'sessions' / head.stdout.strip() / digest
        if not located:
            if (pinned / 'host_admission').is_file():
                return pinned / 'host_admission'
            raise Unavailable('the copied image has no admission harness for the submitted revision; supply the image from its CMake build')
    if not located:
        # An image copied out of its build (a queued submission) finds the harness built when it was submitted.
        for candidate in sorted(cache.glob(digest[:24] + '-*/host_admission'), key=lambda p: p.stat().st_mtime, reverse=True) if cache.is_dir() else []:
            return candidate
        raise Unavailable('the image is not under its CMake build directory and no harness was built at submission')
    build_dir, source = located
    target = origin.stem
    original = own_source(image, build_dir, source, source_tree=source_tree, target=target)
    source = source_tree or original
    tool_tree = source_tree or ROOT
    output = build_dir / 'os-image' / ('' if target == 'sunstone-a733-os' else target)
    flags = build_dir / 'CMakeFiles/sunstone-a733-os-core.dir/flags.make'
    build_id = output / (target + '-build-id.c')
    if not flags.is_file() or not build_id.is_file():
        raise Unavailable('the build directory has no os-image build ID or core flags for %s' % target)
    text = flags.read_text()
    defines = re.search(r'^C_DEFINES = (.*)$', text, re.M).group(1).split()
    includes = shlex.split(re.search(r'^C_INCLUDES = (.*)$', text, re.M).group(1))
    if source_tree is not None:
        includes = snapshot_includes(includes, original, source_tree)
    # A tree from before the returning lifetime became a run-time branch built returning images with
    # SUNSTONE_A733_OS_CPU_RETURN and a patched admission unit; every later image compiles apps/os/admission.c.
    returning = '-DSUNSTONE_A733_OS_CPU_RETURN=1' in defines
    admission = build_dir / 'os-image/return-admission.c' if returning else source / 'apps/os/admission.c'
    facts = image_facts(image, tool_tree)
    harness_defines = [*defines, f'-DHOST_SESSION_STAGING_BYTES={facts["session_staging"]}']
    # The image's own tree lists its admission units (apps/os/host-admission-units.txt), so the harness follows a tree that
    # adds one. A unit marked quiet is compiled without the breadcrumb writes: they are aarch64 assembly, and the host keeps
    # no failure record. The NPU declaration check runs with the image's own NPU data, read from its ELF.
    quiet = [d for d in defines if d != '-DSUNSTONE_CRUMBS=1']
    units = [(admission, defines), (build_id, defines), (tool_tree / 'tools/host_admission.c', harness_defines)]
    for unit in source_units(source):
        units.append((source / unit[0], quiet if 'quiet' in unit[1:] else defines))
    for path, _ in units:
        if not path.is_file():
            raise Unavailable('missing admission source %s' % path)
    if source_tree is None:
        key = harness_key(image, [p for p, _ in units] + [tool_tree / 'tools/host_admission_io.c',
                                                        tool_tree / 'apps/os/host.py', tool_tree / 'tools/memory_layout.py',
                                                        Path(__file__)])
        out = cache / (digest[:24] + '-' + key[:8])
    else:
        out = pinned
    binary = out / 'host_admission'
    if binary.is_file():
        return binary
    out.mkdir(parents=True, exist_ok=True)
    with (out / 'build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not binary.is_file():
            compile_harness(out, image, source, tool_tree, units, defines, includes)
    return binary


def compile_harness(out, image, source, tool_tree, units, defines, includes):
    facts = image_facts(image, tool_tree)
    cc = [CLANG, '-std=gnu11', '-O1', '-g', '-w', '-no-pie']
    objects = []
    for path, d in units:
        obj = out / (path.stem + '.o')
        done = run([*cc, *d, *includes, '-I' + str(source / 'apps/os'), '-I' + str(source / 'tools'), '-c', path, '-o', obj])
        if done.returncode:
            raise Unavailable('cannot compile %s with the image definitions: %s' % (path.name, done.stderr.strip()[:400]))
        objects.append(obj)
    (out / 'image-npu.c').write_text(npu_data_source(image))
    done = run([*cc, *defines, *includes, '-I' + str(source / 'apps/os'), '-c', out / 'image-npu.c', '-o', out / 'image-npu.o'])
    if done.returncode:
        raise Unavailable('cannot compile the image NPU data: %s' % done.stderr.strip()[:400])
    objects.append(out / 'image-npu.o')
    (out / 'application.c').write_text('#include "application.h"\n'
                                       'const struct ss_application ss_application = {"%s", 0, 0};\n' % facts['application'])
    done = run([*cc, *defines, *includes, '-I' + str(source / 'apps/os'), '-c', out / 'application.c', '-o', out / 'application.o'])
    if done.returncode:
        raise Unavailable('cannot compile the application record: %s' % done.stderr.strip()[:400])
    objects.append(out / 'application.o')
    starts = ''.join('int %s(void) { return 1; }\n' % name for name in linked_starts(image))
    if facts['session_storage'] is not None:
        starts += ('#include <stddef.h>\n'
                   f'size_t os_session_storage_bytes(void) {{ return {facts["session_storage"]}; }}\n')
    (out / 'starts.c').write_text(starts or 'typedef int none;\n')
    done = run([*cc, '-c', out / 'starts.c', '-o', out / 'starts.o'])
    if done.returncode:
        raise Unavailable('cannot compile the linked start entries: %s' % done.stderr.strip()[:400])
    objects.append(out / 'starts.o')
    done = run([*cc, '-c', tool_tree / 'tools/host_admission_io.c', '-o', out / 'io.o'])
    if done.returncode:
        raise Unavailable('cannot compile host_admission_io.c: ' + done.stderr.strip()[:400])
    objects.append(out / 'io.o')
    stubs = []
    for attempt in range(3):
        extra = []
        if stubs:
            (out / 'stubs.c').write_text(STUBS + ''.join('S(%s)\n' % n for n in stubs))
            done = run([*cc, '-c', out / 'stubs.c', '-o', out / 'stubs.o'])
            if done.returncode:
                raise Unavailable('cannot compile stubs: ' + done.stderr.strip()[:400])
            extra = [out / 'stubs.o']
        linked = out / 'host_admission.new'
        done = run([CLANG, '-no-pie', *objects, *extra, '-o', linked])
        if not done.returncode:
            linked.replace(out / 'host_admission')
            return
        missing = sorted(set(re.findall(r'undefined (?:symbol|reference to)[: ]+[`\']?([A-Za-z_][A-Za-z_0-9]*)', done.stderr)))
        if not missing or set(missing) <= set(stubs):
            break
        stubs = sorted(set(stubs) | set(missing))
    raise Unavailable('cannot link the admission code: %s' % done.stderr.strip()[:400])


def completed_contract(contract, seconds, magic, armed_at=COUNTER_HZ * 3600):
    """The contract after the launcher: the runner's bytes with the launcher's time fields and magic."""
    import struct
    raw = bytearray(contract)
    for name in ('armed_at', 'startup_deadline', 'diagnostic_deadline', 'expires_at', 'magic'):
        if struct.unpack_from('<Q', raw, CONTRACT_OFFSETS[name])[0]:
            raise ValueError('the runner\'s contract has a nonzero %s before the launcher' % name)
    struct.pack_into('<Q', raw, CONTRACT_OFFSETS['armed_at'], armed_at)
    struct.pack_into('<Q', raw, CONTRACT_OFFSETS['startup_deadline'], armed_at + STARTUP_SECONDS * COUNTER_HZ)
    resident = magic == 0x415337334f524331
    struct.pack_into('<Q', raw, CONTRACT_OFFSETS['diagnostic_deadline'], (1 << 64) - 1 if resident else armed_at + seconds * COUNTER_HZ)
    struct.pack_into('<Q', raw, CONTRACT_OFFSETS['expires_at'], armed_at + (4 if resident else seconds) * COUNTER_HZ)
    if resident:
        if any(raw[120:144]):
            raise ValueError('the runner\'s resident watchdog fields are nonzero before the launcher')
        struct.pack_into('<3Q', raw, 120, 0x41, 1, 2)
    struct.pack_into('<Q', raw, CONTRACT_OFFSETS['magic'], magic)
    return bytes(raw), armed_at + EL3_DELAY_TICKS


def evaluate(binary, session, completed, now):
    """Run the harness on a session and a completed contract; {'detail', 'decode', 'stop'}."""
    with tempfile.TemporaryDirectory(prefix='preflight-') as scratch:
        scratch = Path(scratch)
        (scratch / 'session.bin').write_bytes(bytes(session))
        (scratch / 'contract.bin').write_bytes(bytes(completed))
        done = run([binary, scratch / 'session.bin', scratch / 'contract.bin', str(now)], timeout=60)
    if done.returncode:
        raise Unavailable('the host admission code stopped (%d): %s' % (done.returncode, (done.stderr or done.stdout).strip()[:300]))
    found = re.fullmatch(r'refusal=0x([0-9a-f]+) decode=(\d+) stop=0x([0-9a-f]+)\s*', done.stdout)
    if not found:
        raise Unavailable('unexpected host admission output: ' + done.stdout.strip()[:200])
    return {'detail': int(found[1], 16), 'decode': int(found[2]), 'stop': int(found[3], 16)}


def explain(detail, image, session, seconds=None, tree=ROOT):
    """Message for a refusal: the named term and, for the lifetime terms, the run fact's numbers."""
    crumbs = load('host_admission_crumbs', tree / 'tools/a733-crumbs.py')
    named = crumbs.refusal_detail(detail)
    text = 'EL3 admission would stop the board with a733_smp_stop(1, %#x): %s' % (detail, named['meaning'] if named else 'unnamed')
    if named and named.get('sub') in ('return_reserve', 'run_deadline'):
        lifetime = load('host_admission_lifetime', tree / 'tools/session_lifetime.py')
        records = load('host_admission_records', tree / 'apps/os/host.py')
        try:
            run = records.decode_run(records.session_decode(session)['extents'])
            lifetime.check(run['run_us'], run['return_reserve_us'], seconds or image_facts(image, tree)['seconds'])
        except (lifetime.LifetimeError, ValueError) as error:
            text += '; ' + str(error)
    return text, named


def preflight(image, session, contract, seconds=None, build=None, cache=None, lifetime='returning', *,
              source_tree=None, image_origin=None, binary=None):
    """Run the image's admission on the session and the launcher-completed contract.

    Returns {'admitted': True, ...}; raises AdmissionRefused naming the term, or Unavailable when the host
    admission cannot be built (the caller decides whether that blocks)."""
    tree = Path(source_tree) if source_tree is not None else ROOT
    facts = image_facts(image, tree)
    if seconds is None:
        # A version 3 watchdog marker carries no lifetime: the session does (lifetime_seconds of the board prefix at offset 156,
        # include/a733_board_application.h).
        seconds = facts['seconds'] or int.from_bytes(session[156:160], 'little')
    if binary is None:
        binary = build_harness(image, build, cache, source_tree=source_tree, image_origin=image_origin)
    elif not Path(binary).is_file():
        raise Unavailable('the admission harness frozen with the submission is missing: %s' % binary)
    magic = contract_magic(facts['contract_magics'], lifetime)
    completed, now = completed_contract(contract, seconds, magic)
    result = evaluate(binary, session, completed, now)
    detail, decode, stop = result['detail'], result['decode'], result['stop']
    if detail != stop:
        raise Unavailable('the board stop %#x differs from the admission refusal %#x' % (stop, detail))
    report = {'admitted': detail == 0, 'detail': detail, 'decode_subterm': decode, 'lifetime_seconds': seconds, 'lifetime': lifetime,
              'harness': str(binary)}
    if detail:
        message, named = explain(detail, image, session, seconds, tree)
        raise AdmissionRefused(message, detail, named['term'] if named else None, named.get('sub') if named else None)
    return report


def main(argv=None):
    import argparse
    parser = argparse.ArgumentParser(description='Run the image\'s EL3 admission on a session and contract (no device)')
    parser.add_argument('image', type=Path)
    parser.add_argument('session', type=Path)
    parser.add_argument('contract', type=Path, help='the runner\'s contract.bin, before the launcher completes it')
    parser.add_argument('--seconds', type=int)
    parser.add_argument('--lifetime', choices=('returning', 'resident'), default='returning')
    parser.add_argument('--build', type=Path, help='the CMake build directory of the image, when it is not under it')
    args = parser.parse_args(argv)
    try:
        located = None
        if args.build:
            home = re.search(r'^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$', (args.build / 'CMakeCache.txt').read_text(), re.M)
            located = (args.build.resolve(), Path(home.group(1)))
        print(json.dumps(preflight(args.image, args.session.read_bytes(), args.contract.read_bytes(), args.seconds,
                                   build=located, lifetime=args.lifetime), indent=2))
    except AdmissionRefused as error:
        print('refused: %s' % error, file=sys.stderr)
        return 1
    except Unavailable as error:
        print('unavailable: %s' % error, file=sys.stderr)
        return 3
    return 0


if __name__ == '__main__':
    sys.exit(main())
