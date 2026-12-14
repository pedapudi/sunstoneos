#!/usr/bin/env python3
"""Prepare the launch bundle of a supervised RAM-only image: the SRAM launcher (platform/a733-smp-supervised/launch.c),
the launch request, the contract and the image's segments. apps/cpu-runtime-qualification,
tools/run-native-startup-probe.py and tools/prepare-board-bundles.py build their bundles with these helpers; this tool
launches nothing, and the runner refuses a standalone image."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import secrets
import shutil
import struct
import subprocess
import sys
ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('smp_observe_base', ROOT / 'tools/check-a733-smp.py')
base = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(base)  # Library import; the old tool's main guard stays inactive.
require, digest, artifact, save_json = base.require, base.digest, base.artifact, base.save_json
image_parts, module, sync_file = base.image_parts, base.module, base.sync_file
CONTRACT = base.CONTRACT
REQUEST_MAGIC = 0x4153373353554c33
CONTRACT_MAGIC = 0x4153373353554333

def request_bytes(build_address, build_id, epoch, generation, lease, reservation, admission_digest):
    require(len(build_id) == 32 and all(type(x) is int and 0 < x < 2**64 for x in (epoch, generation, lease)), 'Invalid launch identity.')
    require(type(reservation) is int and 0 < reservation < 2**64 and len(admission_digest)==32 and any(admission_digest), 'Native reservation and admission digest required.')
    request = struct.pack('<8Q', REQUEST_MAGIC, 3, 128, epoch, generation, generation ^ (2**64-1), lease, build_address) + build_id + admission_digest
    contract = struct.pack('<6Q', 0, 3, 224, epoch, generation, generation ^ (2**64-1)) + build_id
    contract += struct.pack('<14Q', 0, 0, 0, 0, lease, 0, 0, 0, 0, 0, 0, 0, reservation, 0) + admission_digest
    require(len(request) == 128 and len(contract) == 224, 'Internal ABI mismatch.')
    return request, contract + bytes(4096 - len(contract))


def prepare(image, manifest_path, admission_path, output, clang, lld):
    require('#ifndef A733_SMP_CONTRACT_MAGIC' in (ROOT/'platform/a733-smp-cached/boot.h').read_text(), 'Guarded observer contract header missing.')
    segments, build_address, build_id = image_parts(image)
    admission = {'reservation': secrets.randbits(64) or 1}
    admission_digest = secrets.token_bytes(32)
    output = base.artifact_directory(output)
    for name in ('launch.S', 'launch.c', 'launch.ld'):
        source=ROOT/('platform/a733-smp-supervised' if name=='launch.c' else 'platform/a733-smp-observe')/name
        shutil.copy2(source, output / name)
    shutil.copy2(ROOT/'platform/a733-smp-cached/boot.h',output/'boot.h')
    commands = []
    flags = ['-DA733_SMP_CONTRACT_MAGIC=0x4153373353554333ULL', '--target=arm-none-eabi', '-march=armv8-a', '-marm', '-mfloat-abi=soft', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-Os', '-g', '-Wall', '-Wextra', '-Werror', '-I' + str(output)]
    def run(command):
        commands.append([str(x) for x in command]); result = subprocess.run(command, capture_output=True, text=True)
        with (output / 'build.log').open('a') as stream: stream.write(result.stdout + result.stderr)
        save_json(output / 'commands.json', commands); require(result.returncode == 0, 'Launcher build failed; inspect build.log.')
    for source, target in [('launch.S', 'entry.o'), ('launch.c', 'launch.o')]: run([clang, *flags, '-c', output / source, '-o', output / target])
    run([lld, '-T', output / 'launch.ld', output / 'entry.o', output / 'launch.o', '-o', output / 'launch.elf'])
    run(['/usr/lib/llvm-21/bin/llvm-objcopy', '-O', 'binary', output / 'launch.elf', output / 'launch.bin'])
    require(0 < (output / 'launch.bin').stat().st_size <= 0xc00, 'Launcher exceeds SRAM reservation.')
    shutil.copy2(image, output / 'image.elf')
    payloads = []
    for index, segment in enumerate(segments):
        if segment['data']:
            name = f'segment-{index}.bin'; (output / name).write_bytes(segment['data'])
            payloads.append({'name': name, 'address': segment['address']})
    epoch, generation, lease = (secrets.randbits(64) or 1 for _ in range(3))
    request, contract = request_bytes(build_address, build_id, epoch, generation, lease, admission['reservation'], admission_digest)
    for name, data in [('request.bin', request), ('contract.bin', contract), ('result-zero.bin', bytes(16384)), ('report-zero.bin', bytes(128))]: (output / name).write_bytes(data)
    record = {'reservation':admission['reservation'], 'admission_sha256':admission_digest.hex(), 'schema': 'a733-smp-supervised-bundle-v1', 'image_sha256': digest(image), 'launcher_sha256': digest(output / 'launch.bin'), 'build_id': build_id.hex(),
              'epoch': epoch, 'generation': generation, 'lease': lease, 'segments': payloads,
              'reservations': [{k:v for k,v in s.items() if k != 'data'} for s in segments],
              'files': {f.name: digest(f) for f in output.iterdir() if f.is_file()}, 'physical_access': False, 'output': str(output)}
    save_json(output / 'prepared.json', record)
    return record


def validate_bundle(bundle):
    metadata = (bundle / 'prepared.json').read_bytes()
    prepared = json.loads(metadata)
    require(prepared.get('schema') == 'a733-smp-supervised-bundle-v1' and prepared.get('physical_access') is False, 'Unsupported prepared bundle.')
    sizes = {}; frozen = {}
    required_files = {'image.elf', 'launch.bin', 'request.bin', 'contract.bin', 'result-zero.bin', 'report-zero.bin'} | {item['name'] for item in prepared['segments']}
    require(required_files <= prepared['files'].keys(), 'Native transfer inputs are incomplete.')
    for name in required_files:
        expected = prepared['files'][name]
        require(Path(name).name == name, 'Invalid prepared filename.')
        data = (bundle / name).read_bytes()
        require(hashlib.sha256(data).hexdigest() == expected, 'Prepared input changed.')
        sizes[name] = len(data); frozen[name] = data
    segments, address, identity = image_parts(bundle / 'image.elf')
    expected_segments = []
    for index, segment in enumerate(segments):
        if segment['data']:
            name = f'segment-{index}.bin'
            require((bundle / name).read_bytes() == segment['data'], 'Segment bytes differ from ELF.')
            expected_segments.append({'name': name, 'address': segment['address']})
    require(prepared['segments'] == expected_segments and prepared['image_sha256'] == digest(bundle / 'image.elf') and
            prepared['build_id'] == identity.hex(), 'Prepared ELF metadata differs.')
    request, contract = request_bytes(address, identity, prepared['epoch'], prepared['generation'], prepared['lease'], prepared['reservation'], bytes.fromhex(prepared['admission_sha256']))
    for name, expected in [('request.bin', request), ('contract.bin', contract), ('result-zero.bin', bytes(16384)), ('report-zero.bin', bytes(128))]:
        require((bundle / name).read_bytes() == expected, 'Prepared launch input differs: ' + name)
    require(0 < (bundle / 'launch.bin').stat().st_size <= 0xc00 and prepared['launcher_sha256'] == digest(bundle / 'launch.bin'), 'Invalid launcher identity or size.')
    prepared['_sizes'] = sizes
    base.require_upload_bounds(prepared)
    prepared['_frozen'] = frozen
    prepared['_prepared_sha256'] = hashlib.sha256(metadata).hexdigest()
    return prepared


def validate_admission(value, image_hash, identity=None, port=None):
    """Validate a bundle's admission record: the native reservation, and the image, USB instance and port when the
    record names them. The reservation is sent to native code."""
    require(type(value.get('reservation')) is int and 0 < value['reservation'] < 2**64,
            'Invalid native reservation identity.')
    if 'image_sha256' in value:
        require(value['image_sha256'] == image_hash, 'The admission record names another image.')
    if identity is not None and 'identity' in value:
        require(value['identity'] == identity, 'The admission record names another USB instance.')
    if port is not None and 'port' in value:
        require(value['port'] == port, 'The admission record names another port.')


def main(argv=None):
    parser=argparse.ArgumentParser(description=__doc__); sub=parser.add_subparsers(dest='operation',required=True)
    prep=sub.add_parser('prepare')
    for name in ('image','output'): prep.add_argument('--'+name,type=Path,required=True)
    for name in ('image-manifest','admission'): prep.add_argument('--'+name,type=Path,help=argparse.SUPPRESS)
    prep.add_argument('--clang',default='clang-21')
    prep.add_argument('--lld',type=Path,default=Path.home()/'.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld')
    args=parser.parse_args(argv)
    result=prepare(args.image,args.image_manifest,args.admission,args.output.resolve(),args.clang,args.lld)
    print(json.dumps(result,indent=2)); return 0


if __name__=='__main__':
    try: sys.exit(main())
    except (OSError,ValueError,RuntimeError,struct.error) as error: sys.exit(f'Stopped: {error}')
