#!/usr/bin/env python3
"""Prove that an OS image writes the microSD card only under its session's card-write grant.

Every OS image links the SD0 owner's write path (apps/os/sd_owner.c); the build option that once left it out
(SUNSTONE_A733_OS_SD_WRITE) is gone. The owner's enable request is the one way to the native filter's write bounds,
and the gate in front of it is the session: SS_DEVICE_CARD_WRITE in the sealed device set, with the bounds as the
session's first input, whose bytes must match the sealed digest. This check compiles the production gate (the
os_sd_session_bounds and write_granted functions and the K_ENABLE case of serve) against a counted hardware enable
and runs the granted case and five refusals: a refused case that reached the hardware enable would fail. Each mutation
of the gate must then fail one case. It also requires that the session decode refuses the grant without inputs, at
EL3 (apps/os/session.c) and in the host mirror (apps/os/host.py), and that the image publishes the marker the runner
reads (tools/storage_bounds.py SESSION_GATE)."""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/sd_owner.c', 'apps/os/session.c', 'apps/os/host.py', 'include/sunstone_app.h',
                'include/sunstone_session.h', 'drivers/storage/storage_digest.c', 'tools/storage_bounds.py',
                'checks/card-write-grant.c', 'checks/card-write-grant.py', 'checks/os-quiesce-storage.py']
CASES = range(6)


def production(owner, function):
    """The gate's functions and the K_ENABLE case of serve, as a function enable(r) that returns the case's result."""
    serve = function(owner, 'serve')
    a = serve.index('    case K_ENABLE:')
    body = serve[a + len('    case K_ENABLE:'):serve.index('    case K_UNIT:', a)]
    assert body.count('break;') >= 2, 'the K_ENABLE case changed its form'
    enable = ('static int enable(struct request *r)\n{\n    int ok = 0;\n    do {\n' + body.replace('break;', 'continue;') +
              '    } while (0);\n    return ok;\n}\n')
    return '\n'.join(function(owner, n) for n in ('os_sd_session_bounds', 'write_granted')) + '\n' + enable


def build(out, text):
    out.mkdir(parents=True, exist_ok=True)
    (out/'card-write-grant-production.h').write_text(text)
    binary = out/'check'
    built = subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I'+str(out), '-I'+str(ROOT/'include'),
                            str(ROOT/'checks/card-write-grant.c'), str(ROOT/'drivers/storage/storage_digest.c'), '-o', str(binary)],
                           capture_output=True, text=True)
    (out/'build.log').write_text(built.stdout + built.stderr)
    assert built.returncode == 0, built.stderr
    return binary


def run(binary, case):
    return subprocess.run([str(binary), str(case)], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    spec = importlib.util.spec_from_file_location('owner_check', ROOT/'checks/os-quiesce-storage.py')
    owner_check = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(owner_check)
    owner = (ROOT/'apps/os/sd_owner.c').read_text()
    assert '__attribute__((used, retain)) const uint32_t os_card_write_session_gate = 1;' in owner, 'the image publishes no gate marker'
    sys.path.insert(0, str(ROOT/'tools'))
    import storage_bounds
    assert storage_bounds.SESSION_GATE == 'os_card_write_session_gate'
    header = (ROOT/'include/sunstone_app.h').read_text()
    assert 'SS_DEVICE_CARD_WRITE = 1u << 14,' in header and storage_bounds.CARD_WRITE == 1 << 14
    session = (ROOT/'apps/os/session.c').read_text()
    assert ('if((h->devices&SS_DEVICE_CARD_WRITE)&&!session_extent(raw,bytes,SS_EXTENT_INPUTS,NULL))REFUSE(A733_DECODE_EXTENT);'
            in session), 'the EL3 decode admits the card-write grant without inputs'
    assert "require(not devices & abi.DEVICES['card-write'] or INPUTS in extents," in (ROOT/'apps/os/host.py').read_text(), \
        'the host decode admits the card-write grant without inputs'

    text = production(owner, owner_check.function)
    binary = build(args.output/'current', text)
    for case in CASES:
        result = run(binary, case)
        (args.output/f'case-{case}.log').write_text(result.stdout + result.stderr)
        assert result.returncode == 0, (case, result.stdout + result.stderr)
        print(result.stdout.strip())
    gate = 'if (!write_granted(r->source, r->bytes)) { if (!os_sd_diag[0]) os_sd_diag[0] = 26; ok = 0; break; }'
    gate = gate.replace('break;', 'continue;')
    device = 'if (!(os_session_devices() & SS_DEVICE_CARD_WRITE)) return 0;'
    digest = 'if (memcmp(hash, in[0].sha256, sizeof hash)) return 0;'
    compare = 'granted_bytes == bytes && !memcmp(granted, blob, bytes)'
    mutations = {
        # The enable without the session's gate: the image writes under any bounds the application passes.
        'no-gate': (text.replace(gate, ''), 1),
        # The grant bit ignored: a session without card writes enables them with its first input.
        'no-device-bit': (text.replace(device, ''), 1),
        # The first input taken without its sealed digest.
        'no-digest': (text.replace(digest, ''), 3),
        # Any bounds of the right length.
        'no-compare': (text.replace(compare, 'granted_bytes == bytes'), 2),
        # Any bounds that the first input begins with.
        'prefix-compare': (text.replace(compare, '!memcmp(granted, blob, bytes)'), 5),
    }
    for name, (mutant, case) in mutations.items():
        assert mutant != text, name
        result = run(build(args.output/name, mutant), case)
        (args.output/f'{name}.log').write_text(result.stdout + result.stderr)
        assert result.returncode != 0, 'mutation %s passed case %d' % (name, case)
    print('PASS card-write grant: %d cases; %d gate mutations each fail a case' % (len(CASES), len(mutations)))


if __name__ == '__main__':
    main()
