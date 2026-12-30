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


_WIRE_BYTES = {
    '0': 4, '1': 2, '2': 1, '3': 1, '4': 2, '5': 2, '6': 1, '7': 2,
    '8': 4, '9': 4, '10': 8, '11': 8, '12': 8, '16': 1,
}


def header(directory):
    plan = json.loads((directory / 'plan.json').read_text())
    empty = plan.get('empty_outputs', {})
    bounded = plan.get('bounded_outputs', {})
    if not isinstance(bounded, dict):
        raise ValueError('invalid bounded_outputs table')
    slots = 0 if empty and not plan['outputs'] else int(json.loads((directory / 'npu.json').read_text())['slots'])

    def escaped(name):
        # Preserve UTF-8 bytes without treating model names as C identifiers.
        return ''.join(chr(c) if 32 <= c < 127 and c not in b'"\\?' else f'\\{c:03o}'
                       for c in name.encode())

    def positive(value, label):
        if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
            raise ValueError(f'invalid {label}')
        return value

    def address_of(address, label):
        slot, port = map(int, address)
        if not (0 <= slot < slots and port >= 0):
            raise ValueError(f'invalid {label}')
        return slot, port

    def binding(name, address, size, kind):
        slot, port = map(int, address)
        size = int(size)
        if '\0' in name or (name not in empty and not (0 <= slot < slots and port >= 0 and size > 0)):
            raise ValueError(f'invalid {kind} binding for {name!r}')
        return f'    {{"{escaped(name)}", {slot}, {port}, {size}, SS_NPU_{kind}}},'

    bounded_rows = []
    hidden = set()
    count_expected = {}
    has_any_expected = False
    for name, spec in bounded.items():
        if (not isinstance(name, str) or '\0' in name or not isinstance(spec, dict)
                or name not in plan['outputs'] or name not in plan['output_formats']
                or name in plan['inputs'] or name in empty):
            raise ValueError(f'invalid bounded output {name!r}')
        count_name = spec.get('count')
        if (not isinstance(count_name, str) or '\0' in count_name
                or count_name not in plan['outputs'] or count_name not in plan['output_formats']
                or count_name in plan['inputs'] or count_name in empty or count_name in bounded):
            raise ValueError(f'invalid bounded count for {name!r}')
        slot, port = address_of(plan['outputs'][name], f'bounded output {name!r}')
        cslot, cport = address_of(plan['outputs'][count_name], f'bounded count {count_name!r}')
        if (slot, port) == (cslot, cport):
            raise ValueError(f'bounded output {name!r} shares port with its count')
        cfmt = plan['output_formats'][count_name]
        if int(cfmt['bytes']) != 4 or ('format' in cfmt and str(cfmt['format']) != '9'):
            raise ValueError(f'bounded count {count_name!r} must be a 4-byte UINT32 scalar')
        outer = positive(spec.get('outer'), f'outer for {name!r}')
        capacity = positive(spec.get('capacity'), f'capacity for {name!r}')
        inner = positive(spec.get('inner'), f'inner for {name!r}')
        if capacity >= 0xffffffff:
            raise ValueError(f'bounded capacity exceeds UINT32 limit for {name!r}')
        if 'expected' in spec:
            expected = spec['expected']
            if isinstance(expected, bool) or not isinstance(expected, int) or not 0 <= expected <= capacity:
                raise ValueError(f'invalid expected count for {name!r}')
            has_any_expected = True
        else:
            expected = 0xffffffff
        if count_name in count_expected and count_expected[count_name] != expected:
            raise ValueError(f'conflicting expected counts for {count_name!r}')
        count_expected[count_name] = expected
        dfmt = plan['output_formats'][name]
        size = int(dfmt['bytes'])
        itemsize, remainder = divmod(size, outer * capacity * inner)
        if size <= 0 or remainder or itemsize not in (1, 2, 4, 8):
            raise ValueError(f'incompatible bounded output size for {name!r}')
        if 'format' in dfmt and _WIRE_BYTES.get(str(dfmt['format'])) != itemsize:
            raise ValueError(f'bounded output format disagrees with item size for {name!r}')
        item_bytes = inner * itemsize
        stride_bytes = capacity * item_bytes
        hidden.add(count_name)
        bounded_rows.append(
            f'    {{"{escaped(name)}", {slot}, {port}, {cslot}, {cport}, '
            f'{size}, {outer}, {capacity}, {item_bytes}, {stride_bytes}, {expected}u}},')

    excluded = bounded.keys() | hidden
    rows = [binding(k, addr, plan['input_bytes'][k], 'INPUT')
            for k, addrs in plan['inputs'].items() for addr in addrs]
    rows += [binding(k, addr, plan['output_formats'][k]['bytes'], 'OUTPUT')
             for k, addr in plan['outputs'].items() if k not in excluded]
    for k, spec in empty.items():
        if k in plan['inputs'] or k in plan['outputs'] or 0 not in spec['shape']:
            raise ValueError(f'invalid empty output {k!r}')
        rows.append(binding(k, (0, 0), 0, 'OUTPUT'))
    null_guard = ''
    if not rows and bounded_rows:
        rows = ['    {NULL, 0, 0, 0, SS_NPU_OUTPUT},']
        null_guard = '!b->name || '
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
    extra = ''
    expected_guard = ''
    if bounded_rows:
        expected_fn = ''
        if has_any_expected:
            expected_fn = """
static inline int npu_model_expected_ok(struct ss_npu_queue *q, const ss_npu_handle *parts)
{
    if (!parts) return 0;
    for (size_t i = 0; i < sizeof npu_model_bounded / sizeof *npu_model_bounded; ++i) {
        const struct npu_model_bounded *b = &npu_model_bounded[i];
        uint32_t valid = 0;
        if (b->expected != 0xffffffffu && !npu_model_count(q, parts, b, &valid)) return 0;
    }
    return 1;
}
"""
            expected_guard = '    if (!npu_model_expected_ok(q, parts)) return 0;\n'
        extra = """
struct npu_model_rows {
    const void *data;
    size_t rows, count, item_bytes, stride_bytes;
};

static const struct npu_model_bounded {
    const char *name;
    unsigned slot, port, count_slot, count_port;
    size_t bytes, rows, capacity, item_bytes, stride_bytes;
    uint32_t expected;
} npu_model_bounded[] = {
%s
};

static inline int npu_model_count(struct ss_npu_queue *q, const ss_npu_handle *parts,
                                  const struct npu_model_bounded *b, uint32_t *valid)
{
    struct ss_npu_tensor count;
    if (!ss_npu_queue_tensor(q, parts[b->count_slot], SS_NPU_OUTPUT, b->count_port, &count)
        || count.bytes != 4 || !count.data) return 0;
    memcpy(valid, count.data, sizeof *valid);
    return *valid <= b->capacity && (b->expected == 0xffffffffu || *valid == b->expected);
}
%s
/* Borrow a bounded output after acquisition; each row holds count valid items. */
static inline int npu_model_rows(struct ss_npu_queue *q, const ss_npu_handle *parts,
                                 const char *name, struct npu_model_rows *out)
{
    if (!name || !parts || !out) return 0;
%s    for (size_t i = 0; i < sizeof npu_model_bounded / sizeof *npu_model_bounded; ++i) {
        const struct npu_model_bounded *b = &npu_model_bounded[i];
        if (strcmp(name, b->name)) continue;
        struct ss_npu_tensor data;
        uint32_t valid = 0;
        if (!ss_npu_queue_tensor(q, parts[b->slot], SS_NPU_OUTPUT, b->port, &data)
            || data.bytes != b->bytes || !data.data
            || !npu_model_count(q, parts, b, &valid)) return 0;
        out->data = data.data;
        out->rows = b->rows;
        out->count = valid;
        out->item_bytes = b->item_bytes;
        out->stride_bytes = b->stride_bytes;
        return 1;
    }
    return 0;
}
""" % ('\n'.join(bounded_rows), expected_fn, expected_guard)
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
%s
/* Supply every input before submission. A shared input can occupy several ports. */
static inline int npu_model_input(struct ss_npu_queue *q, const ss_npu_handle *parts,
                                  const char *name, const void *data, size_t bytes)
{
    if (!name || !data || !parts) return 0;
%s    int found = 0;
    for (size_t i = 0; i < sizeof npu_model_bindings / sizeof *npu_model_bindings; ++i) {
        const struct npu_model_binding *b = &npu_model_bindings[i];
        if (%sb->kind != SS_NPU_INPUT || strcmp(name, b->name)) continue;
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
%s    for (size_t i = 0; i < sizeof npu_model_bindings / sizeof *npu_model_bindings; ++i) {
        const struct npu_model_binding *b = &npu_model_bindings[i];
        if (%sb->kind != SS_NPU_OUTPUT || strcmp(name, b->name)) continue;
        if (!b->bytes) {
            memset(result, 0, sizeof *result);
            return 1;
        }
        return parts && ss_npu_queue_tensor(q, parts[b->slot], b->kind, b->port, result)
               && result->bytes == b->bytes;
    }
    return 0;
}
""" % (slots, '\n'.join(rows), extra, ''.join(checks), null_guard, expected_guard, null_guard)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pack', type=Path)
    print(header(parser.parse_args().pack), end='')
