#!/usr/bin/env python3
"""Check the empty-port application's exact grant: it returns for a keyboard-only grant and fails otherwise."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--build', type=Path, required=True)
parser.add_argument('--cc', default='/usr/bin/clang-21')
args = parser.parse_args()
args.build.mkdir(parents=True, exist_ok=True)
app = ROOT / 'apps/usb-empty-fail'
generated = args.build / 'generated'
generated.mkdir(parents=True, exist_ok=True)
(generated / 'FreeRTOS.h').write_text('#include <stdint.h>\ntypedef uint64_t TickType_t;\n')
(generated / 'task.h').write_text('void vTaskDelay(TickType_t);\n')
fixture = r'''
#include "sunstone_app.h"
void usb_empty_fail_main(const struct ss_grant *grant);
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
static jmp_buf end;
static unsigned mode, terminal, value;
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity)
{ (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }
int ss_live(void) { assert(!"The empty port never becomes attached."); return 0; }
_Noreturn void ss_fail(uint32_t detail) { terminal = detail; longjmp(end, 1); }
_Noreturn void ss_fail_value(uint32_t detail, uint32_t v)
{ terminal = detail; value = v; longjmp(end, 1); }
int main(int argc, char **argv)
{
 assert(argc == 2); mode = strtoul(argv[1], 0, 10);
 struct ss_grant grant = {.devices = SS_DEVICE_USB_KEYBOARD};
 if (mode == 1) grant.devices = 0;
 if (mode == 2) grant.devices |= SS_DEVICE_USB_STORAGE;
 if (mode == 3) grant.region_count = 1;
 if (!setjmp(end)) { usb_empty_fail_main(&grant); terminal = 1; }
 if (!mode) assert(terminal == 1 && !value);
 else assert(terminal == 0x791 && !value);
 return 0;
}
'''
(args.build / 'fixture.c').write_text(fixture)
binary = args.build / 'fixture'
subprocess.run([args.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-fno-sanitize-recover=all', '-I' + str(ROOT / 'include'), '-I' + str(generated),
                str(args.build / 'fixture.c'), str(app / 'main.c'), '-o', str(binary)], check=True)
for case in range(4):
    subprocess.run([str(binary), str(case)], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
result = {'cases': 4, 'physical_access': False,
          'scope': 'Exact keyboard-only grant validation; checkpoint waiting and the wake measurement are tested through the native launcher.'}
(args.build / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
print(json.dumps(result))
