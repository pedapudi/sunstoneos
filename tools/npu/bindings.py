"""Emit a C header for the public tensors of a compiled sequence."""
import argparse
import json
from pathlib import Path


def selection(plan, name, check):
    size = int(plan['input_bytes'][name])
    elements = int(check['elements'])
    limit, expected = int(check['limit']), int(check['count'])
    if not 0 < expected <= limit <= elements:
        raise ValueError(f'invalid selection for {name!r}')
    width, remainder = divmod(size, elements)
    if remainder or width not in (1, 2, 4, 8):
        raise ValueError(f'invalid element width for {name!r}')
    mask = (1 << (8 * width - bool(check['floating']))) - 1
    infinity = {'FLOAT': 0x7f800000, 'FLOAT16': 0x7c00, 'BFLOAT16': 0x7f80}.get(check.get('step'))
    return size, width, mask, infinity, limit, expected


def header(directory):
    plan = json.loads((directory / 'plan.json').read_text())
    empty = plan.get('empty_outputs', {})
    slots = 0 if empty and not plan['outputs'] else int(json.loads((directory / 'npu.json').read_text())['slots'])

    def escaped(name):
        # Preserve UTF-8 bytes without treating model names as C identifiers.
        return ''.join(chr(c) if 32 <= c < 127 and c not in b'"\\?' else f'\\{c:03o}'
                       for c in name.encode())

    def binding(name, address, size, kind):
        slot, port = map(int, address)
        size = int(size)
        if '\0' in name or (name not in empty and not (0 <= slot < slots and port >= 0 and size > 0)):
            raise ValueError(f'invalid {kind} binding for {name!r}')
        return f'    {{"{escaped(name)}", {slot}, {port}, {size}, SS_NPU_{kind}}},'

    rows = [binding(k, addr, plan['input_bytes'][k], 'INPUT')
            for k, addrs in plan['inputs'].items() for addr in addrs]
    rows += [binding(k, addr, plan['output_formats'][k]['bytes'], 'OUTPUT')
             for k, addr in plan['outputs'].items()]
    for k, spec in empty.items():
        if k in plan['inputs'] or k in plan['outputs'] or 0 not in spec['shape']:
            raise ValueError(f'invalid empty output {k!r}')
        rows.append(binding(k, (0, 0), 0, 'OUTPUT'))
    checks = []
    for name, check in plan.get('nonzero', {}).items():
        size, width, mask, infinity, limit, expected = selection(plan, name, check)
        finite = f'if ((word & {mask:#x}ULL) >= {infinity:#x}ULL) return 0;\n            ' if infinity else ''
        checks.append(f'''    if (!strcmp(name, "{escaped(name)}")) {{
        if (bytes != {size}) return 0;
        size_t count = 0;
        for (size_t i = 0; i < bytes; i += {width}) {{
            uint64_t word = 0;
            memcpy(&word, (const unsigned char *)data + i, {width});
            {finite}if (word & {mask:#x}ULL) {{
                if (i >= {limit * width}) return 0;
                ++count;
            }}
        }}
        if (count != {expected}) return 0;
    }}
''')
    return """/* Generated from plan.json. Link the pack's edges.c once if present. */
#pragma once
#include "sunstone_npu_queue.h"
#include <string.h>

enum { NPU_MODEL_SLOTS = %d };
static const struct npu_model_binding {
    const char *name;
    unsigned slot, port;
    size_t bytes;
    enum ss_npu_tensor_kind kind;
} npu_model_bindings[] = {
%s
};

/* Supply every input before submission. A shared input can occupy several ports. */
static inline int npu_model_input(struct ss_npu_queue *q, const ss_npu_handle *parts,
                                  const char *name, const void *data, size_t bytes)
{
    if (!name || !data || !parts) return 0;
%s    int found = 0;
    for (size_t i = 0; i < sizeof npu_model_bindings / sizeof *npu_model_bindings; ++i) {
        const struct npu_model_binding *b = &npu_model_bindings[i];
        if (b->kind != SS_NPU_INPUT || strcmp(name, b->name)) continue;
        struct ss_npu_tensor t;
        if (bytes != b->bytes || !ss_npu_queue_tensor(q, parts[b->slot], b->kind, b->port, &t)
            || t.bytes != bytes) return 0;
        memcpy(t.data, data, bytes);
        if (!ss_npu_queue_dirty(q, parts[b->slot], b->kind, b->port, 0, bytes)) return 0;
        found = 1;
    }
    return found;
}

/* Borrow after acquisition and consume before the next submit. */
static inline int npu_model_output(struct ss_npu_queue *q, const ss_npu_handle *parts,
                                   const char *name, struct ss_npu_tensor *result)
{
    if (!name || !result) return 0;
    for (size_t i = 0; i < sizeof npu_model_bindings / sizeof *npu_model_bindings; ++i) {
        const struct npu_model_binding *b = &npu_model_bindings[i];
        if (b->kind != SS_NPU_OUTPUT || strcmp(name, b->name)) continue;
        if (!b->bytes) {
            memset(result, 0, sizeof *result);
            return 1;
        }
        return parts && ss_npu_queue_tensor(q, parts[b->slot], b->kind, b->port, result)
               && result->bytes == b->bytes;
    }
    return 0;
}
""" % (slots, '\n'.join(rows), ''.join(checks))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pack', type=Path)
    print(header(parser.parse_args().pack), end='')
