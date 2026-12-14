#!/usr/bin/env python3
"""An application may reference the public kit and its breadcrumb header, never a private OS symbol."""
import argparse
import copy
import importlib.util
import json
import shutil
from pathlib import Path
import struct
import subprocess
from harness import CLANG, environment, refused

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--image', '{elf:sup}', '--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    spec = importlib.util.spec_from_file_location('image_symbols', ROOT / 'tools/sunstone-image-link.py')
    link = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(link)
    source = args.output / 'crumb.c'
    source.write_text('#define SUNSTONE_CRUMBS 1\n#define SUNSTONE_A733_OS 1\n'
                      '#include "sunstone_crumb.h"\n'
                      'void progress(void){sunstone_crumb(SUNSTONE_CRUMB_RECOGNITION_END,0);}\n')
    obj = args.output / 'crumb.o'
    subprocess.run([str(CLANG), '--target=aarch64-none-elf', '-O2', '-ffreestanding',
                    '-I', str(ROOT / 'include'), '-c', str(source), '-o', str(obj)],
                   check=True, env=environment(), capture_output=True)
    elf = link.Elf(args.image.read_bytes())
    def check(image, object_path=obj):
        return link.application_symbols(image, [object_path], [], [], '/usr/bin/llvm-nm-21')
    result = check(elf)
    assert result['gpu_program_bytes'] == 0
    # The OS build compiles the progress breadcrumb out (include/sunstone_crumb.h), so the public header references no
    # OS symbol.
    cases = ['empty-os-without-application', 'public-header-breadcrumb-references-nothing']
    # A private OS object for the refusals below: the stop record (apps/os/cpu-return.h), which no kit header declares.
    PRIVATE = 'os_stop_record'
    assert any(s['name'] == PRIVATE and s['shndx'] != 0 for s in elf.symbols), 'the image does not define ' + PRIVATE
    private = args.output / 'private.c'
    private.write_text('extern unsigned %s[];unsigned private_read(void){return %s[0];}\n' % (PRIVATE, PRIVATE))
    private_obj = args.output / 'private.o'
    subprocess.run([str(CLANG), '--target=aarch64-none-elf', '-O2', '-ffreestanding',
                    '-c', str(private), '-o', str(private_obj)], check=True, capture_output=True)
    refused(lambda: check(elf, private_obj), 'private OS symbols: ' + PRIVATE, kind=AssertionError)
    cases.append('private-object-reference-refused')
    # The public calls are the kit's ss_ and gpu_queue_ declarations plus one named measurement call. A sunstone_
    # declaration in a kit header stays private: a copy of the tool reads a kit whose sunstone_app.h declares one.
    tree = args.output / 'kit-tree'
    (tree / 'tools').mkdir(parents=True)
    shutil.copytree(ROOT / 'include', tree / 'include')
    shutil.copyfile(ROOT / 'tools/sunstone-image-link.py', tree / 'tools/sunstone-image-link.py')
    with (tree / 'include/sunstone_app.h').open('a') as stream:
        stream.write('\nint sunstone_internal_probe(void);\n')
    spec = importlib.util.spec_from_file_location('image_symbols_kit', tree / 'tools/sunstone-image-link.py')
    kit_link = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(kit_link)
    def kit_check(name, call):
        source, output = args.output / (name + '.c'), args.output / (name + '.o')
        source.write_text(call)
        subprocess.run([str(CLANG), '--target=aarch64-none-elf', '-O2', '-ffreestanding',
                        '-c', str(source), '-o', str(output)], check=True, capture_output=True)
        return lambda image=elf: kit_link.application_symbols(image, [output], [], [], '/usr/bin/llvm-nm-21')
    refused(kit_check('kit-private', 'int sunstone_internal_probe(void);int f(void){return sunstone_internal_probe();}\n'),
            'private OS symbols: sunstone_internal_probe', kind=AssertionError)
    cases.append('sunstone-prefixed-kit-declaration-refused')
    kit_check('kit-tlbi', 'struct s;int sunstone_tlbi_sample(struct s *);int f(void){return sunstone_tlbi_sample(0);}\n')()
    cases.append('named-measurement-call-admitted')
    weak = kit_check('weak-dispatch', 'extern unsigned %s[] __attribute__((weak));\n'
                     'unsigned f(void){return %s ? %s[0] : 0;}\n' % (PRIVATE, PRIVATE, PRIVATE))
    refused(weak, 'private OS symbols: ' + PRIVATE, kind=AssertionError)
    cases.append('resolved-private-weak-reference-refused')
    local = copy.deepcopy(elf)
    next(s for s in local.symbols if s['name'] == PRIVATE)['bind'] = 0
    weak(local)
    cases.append('local-definition-does-not-resolve-weak-reference')
    local.symbols = [s for s in local.symbols if s['name'] != PRIVATE]
    weak(local)
    cases.append('absent-weak-reference-admitted')
    (args.output / 'result.json').write_text(json.dumps({'passed': True, 'cases': cases}, indent=2) + '\n')
    print(f'PASS application breadcrumb symbol: {len(cases)} cases')


if __name__ == '__main__':
    main()
