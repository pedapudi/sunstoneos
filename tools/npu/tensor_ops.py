"""Map static typed tensors to NPU commands without changing their storage silently."""
import math
from collections import Counter

from onnx import TensorProto as T, helper, numpy_helper


# A scalar is one element on a device port. Keep its logical rank for axis operations.
def shape(value, *, allow_empty=False):
    t = value.type.tensor_type
    dims = tuple(d.dim_value for d in t.shape.dim)
    if not t.HasField('shape') or any(not d.HasField('dim_value') or d.dim_value < (0 if allow_empty else 1)
                                       for d in t.shape.dim):
        kind = 'fixed' if allow_empty else 'fixed nonempty'
        raise ValueError(f'expected {kind} extents for {value.name!r}')
    return dims


TYPES = {
    T.FLOAT: 'f32', T.FLOAT16: 'f16', T.DOUBLE: 'f64', T.BFLOAT16: 'bf16', T.BOOL: 'bool',
    T.INT8: 'i8', T.INT16: 'i16', T.INT32: 'i32', T.INT64: 'i64',
    T.UINT8: 'u8', T.UINT16: 'u16', T.UINT32: 'u32', T.UINT64: 'u64',
}


_WIDE = {'i64', 'u64'}
_GATHER = {'f16', 'f32', 'i32', 'u32', 'f64'} | _WIDE
_INTEGER = {'i8', 'u8', 'i16', 'u16', 'i32', 'u32', 'bool'} | _WIDE


# Device wire codes follow nbg_format_bits, independently of ONNX enum values.
WIRE = ('f32', 'f16', 'u8', 'i8', 'u16', 'i16', 'char', 'bf16', 'i32', 'u32',
        'i64', 'u64', 'f64', None, None, None, 'bool')


def storage(value, fmt=None):
    src = value.type.tensor_type.elem_type
    if src not in TYPES:
        raise ValueError(f'unsupported device type for {value.name!r}')
    if fmt is not None and src != T.FLOAT and fmt != TYPES[src]:
        raise ValueError(f'expected {TYPES[src]} for {value.name!r}')
    return fmt or TYPES[src]


def permute(src, dst, order, fmt, affine=None):
    """Each NT pass rotates adjacent groups of axes, fixing a prefix of the order."""
    if sorted(order) != list(range(len(src))):
        raise ValueError('expected one entry per transpose axis')
    if math.prod(src) != math.prod(dst) or max(len(src), len(dst)) > 6:
        raise ValueError('expected a packed tensor and a compatible output of rank at most six')
    if affine is not None:
        op = ['compile', 'transpose-' + fmt, format(affine[0], '.9g'), str(affine[1])]
    else:
        op = ['compile', 'transpose', fmt]
    width = 1 if fmt == 'bool' else int(fmt[2:] if fmt == 'bf16' else fmt[1:]) // 8
    axes = [i for i, n in enumerate(src) if n != 1]
    order = [i for i in order if src[i] != 1]

    def extent(group):
        return math.prod(src[i] for i in group)

    commands = []
    before = src or (1,)
    dst = dst or (1,)
    for i, axis in enumerate(order):
        if axes[i] == axis:
            continue
        # Move the longest consecutive run here. A large suffix can
        # travel with the columns instead of exceeding the cell pitch.
        start = axes.index(axis)
        end = start + 1
        while end < len(axes) and axes[end] == order[i + end - start]:
            end += 1
        if extent(axes[end:]) * width > 65535:
            end = len(axes)
        planes, cols, cell = extent(axes[:i]), extent(axes[start:end]), extent(axes[end:])
        axes[i:end] = axes[start:end] + axes[i:start]
        after = dst if axes == order else tuple(src[j] for j in axes)
        cmd = [*op, str(cols), str(len(before)), *map(str, before + after)]
        if planes != 1 or cell != 1:
            cmd.extend(['blocks', str(planes), str(cell)])
        commands.append(cmd)
        before = after
    return commands or [[*op, '1', str(len(before)), *map(str, before + dst)]]


def transform(graph, ranges, fmt):
    if len(graph.input) != 1:
        raise ValueError('expected a single runtime tensor and static shape')
    x, y = graph.input[0], graph.output[0]
    src, dst = shape(x), shape(y)
    if x.type.tensor_type.elem_type != y.type.tensor_type.elem_type:
        raise ValueError('a layout operation cannot change the element type')
    if fmt.startswith('q'):
        raise ValueError('fixed-point reordering requires compatible precision')
    first = graph.node[0]
    order = tuple(range(len(src)))
    if first.op_type == 'Transpose':
        order = next((tuple(a.ints) for a in first.attribute if a.name == 'perm'), order[::-1])
    affine = ranges.get(y.name) if fmt in ('u8', 'i8') else None
    return permute(src, dst, order, fmt, affine)


def slices(graph, constants, values):
    """Split has one read per result. Keep all axes until transfer planning."""
    if not any(n.op_type in ('Split', 'Slice') for n in graph.node):
        return
    nodes, empty = [], {}
    protected = {v.name for v in graph.output}
    protected.update(a.tensor_name for a in graph.quantization_annotation)
    protected.update(p.value for a in graph.quantization_annotation for p in a.quant_parameter_tensor_names)
    for n in graph.node:
        if empty and any(x in empty for x in n.input):
            # A private zero-width Split contributes no bytes to a join
            # along its own axis. No other consumer may lose an input.
            axis = next((a.i for a in n.attribute if a.name == 'axis'), None)
            for x in n.input:
                if x in empty:
                    split, rank = empty[x]
                    if (n.op_type != 'Concat' or axis is None or not -rank <= axis < rank
                            or axis % rank != split):
                        raise ValueError('unsupported empty split consumer')
            n.input[:] = [x for x in n.input if x not in empty]
            if not n.input:
                raise ValueError('empty concatenation')
            if len(n.input) == 1:
                n.op_type = 'Identity'
                del n.attribute[:]
        if n.op_type not in ('Split', 'Slice'):
            nodes.append(n)
            continue
        x = n.input[0]
        if x not in values or x in constants:
            raise ValueError('expected a runtime tensor to slice')
        src = shape(values[x])
        rank = len(src)
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        keys = ('split',) if n.op_type == 'Split' else ('starts', 'ends', 'axes', 'steps')
        for key, name in zip(keys, n.input[1:]):
            if name:
                if name not in constants or len(constants[name].dims) != 1:
                    raise ValueError('expected constant slice vectors')
                attrs[key] = numpy_helper.to_array(constants[name]).tolist()
        if n.op_type == 'Split':
            axis = attrs.get('axis', 0)
            if not -rank <= axis < rank:
                raise ValueError('split axis outside input rank')
            axis %= rank
            sizes = []
            for y in n.output:
                dims = values[y].type.tensor_type.shape.dim
                if (len(dims) == rank and dims[axis].HasField('dim_value') and dims[axis].dim_value == 0
                        and y not in protected and all(d.HasField('dim_value') for d in dims)
                        and tuple(d.dim_value for d in dims) == src[:axis] + (0,) + src[axis+1:]):
                    empty[y] = axis, rank
                    sizes.append(0)
                else:
                    sizes.append(shape(values[y])[axis])
            if sum(sizes) != src[axis] or attrs.get('split', sizes) != sizes:
                raise ValueError('split outputs must partition the input axis')
            start = [0] * rank
            for y, size in zip(n.output, sizes):
                if not size:
                    continue
                if shape(values[y]) != src[:axis] + (size,) + src[axis+1:]:
                    raise ValueError('split changed a non-split axis')
                nodes.append(helper.make_node('Slice', [x], [y], starts=start, steps=[1]*rank))
                start[axis] += size
            continue

        starts, ends = attrs['starts'], attrs['ends']
        axes = attrs.get('axes', range(len(starts)))
        steps = attrs.get('steps', [1] * len(starts))
        if (not len(starts) == len(ends) == len(axes) == len(steps)
                or any(not -rank <= a < rank for a in axes)
                or len({a % rank for a in axes}) != len(axes) or 0 in steps):
            raise ValueError('expected nonzero slice steps on distinct axes')
        indices = [range(d) for d in src]
        for a, lo, hi, step in zip(axes, starts, ends, steps):
            indices[a] = indices[a][lo:hi:step]
        if shape(values[n.output[0]]) != tuple(map(len, indices)):
            raise ValueError('slice extents disagree with the output')
        nodes.append(helper.make_node('Slice', [x], n.output, starts=[r.start for r in indices],
                                      steps=[r.step if len(r) > 1 else 1 for r in indices]))
    del graph.node[:]
    graph.node.extend(nodes)


def pack_ranks(graph, values, constants):
    """Collapse contiguous dimensions only where no reader distinguishes them."""
    live = {x for n in graph.node for x in (*n.input, *n.output) if x} | {v.name for v in graph.output}
    logical = {x: shape(v) for x, v in values.items() if x in live and x not in constants
               and len(v.type.tensor_type.shape.dim) > 6}
    if not logical:
        return {}
    # A view preserves byte order. Gather and slice must retain each index
    # boundary. Sharing boundaries through elementwise chains avoids repacking.
    cuts = {len(s): {0, len(s)} for s in logical.values()}
    edits, permutations = [], []
    for n in graph.node:
        names = [x for x in (*n.input, *n.output) if x in logical]
        if not names or n.op_type in ('Reshape', 'Flatten', 'Squeeze', 'Unsqueeze', 'Identity'):
            continue
        src = logical[names[0]]
        rank = len(src)
        dst = logical.get(n.output[0], ())
        if n.op_type in ('Slice', 'GatherElements'):
            if len(dst) != rank or n.input[0] not in logical:
                raise ValueError('incompatible indexed tensor ranks')
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            if n.op_type == 'GatherElements':
                axis = attrs.get('axis', 0)
                if not -rank <= axis < rank or logical.get(n.input[1]) != dst:
                    raise ValueError('invalid high-rank gather indices')
                axis %= rank
                cuts[rank].update((axis, axis+1))
                attrs['axis'] = axis
            for i in range(rank):
                if src[i] != dst[i] or ('steps' in attrs and attrs['steps'][i] != 1):
                    cuts[rank].update((i, i+1))
            edits.append((n, rank, attrs))
        elif n.op_type == 'Concat':
            if len(dst) != rank or any(x not in logical or len(logical[x]) != rank for x in n.input):
                raise ValueError('incompatible concatenated tensor ranks')
            axis = next((a.i for a in n.attribute if a.name == 'axis'), 1)
            if not -rank <= axis < rank:
                raise ValueError('invalid high-rank Concat axis')
            axis %= rank
            cuts[rank].update((axis, axis + 1))
            edits.append((n, rank, {'axis': axis}))
        elif n.op_type == 'Transpose':
            if len(dst) != rank or n.input[0] not in logical:
                raise ValueError('incompatible transposed tensor ranks')
            perm = next((list(a.ints) for a in n.attribute if a.name == 'perm'),
                        list(reversed(range(rank))))
            if sorted(perm) != list(range(rank)):
                raise ValueError('expected one entry per transpose axis')
            for i in range(1, rank):
                if perm[i] != perm[i - 1] + 1:
                    cuts[rank].add(i)
            permutations.append((rank, perm))
            edits.append((n, rank, {'perm': perm}))
        elif n.op_type in _FULL | _LOGIC | _INT_OPS | {'Cast', 'BitCast'}:
            for idx_i, x in enumerate(n.input):
                if x and x not in logical:
                    dims = constants[x].dims if x in constants else shape(values[x])
                    if math.prod(dims) != 1 or (x not in constants and len(dims) > 1):
                        raise ValueError('unsupported broadcast across packed dimensions')
                    if x in constants and len(dims) > 1:
                        edits.append((n, rank, {'scalar': (idx_i, x)}))
            if any(logical[x] != dst and math.prod(logical[x]) != 1 for x in names):
                raise ValueError('incompatible packed elementwise tensors')
        else:
            raise ValueError(f'{n.op_type} needs explicit high-rank layout handling')
    # A permutation maps each packed block to one contiguous block. Propagate
    # its boundaries until all consumers can share the same packed shape.
    changed = True
    while changed:
        changed = False
        for rank, perm in permutations:
            cuts_for_rank = cuts[rank]
            before = len(cuts_for_rank)
            cuts_for_rank.update(perm[i] for i in tuple(cuts_for_rank) if i < rank)
            if len(cuts_for_rank) > 7:
                raise ValueError('transposed dimensions do not fit six device axes')
            changed |= len(cuts_for_rank) != before
    groups = {rank: sorted(indices) for rank, indices in cuts.items()}
    for name, ds in logical.items():
        bounds = groups[len(ds)]
        if len(bounds) > 7:
            raise ValueError('indexed dimensions do not fit six device axes')
        dims = values[name].type.tensor_type.shape.dim
        del dims[:]
        for a, b in zip(bounds, bounds[1:]):
            dims.add(dim_value=math.prod(ds[a:b]))
    for n, rank, attrs in edits:
        if 'scalar' in attrs:
            idx_i, src_name = attrs['scalar']
            key = src_name + '_scalar'
            while key in constants or key in values:
                key += '_'
            t = graph.initializer.add()
            t.CopyFrom(constants[src_name])
            t.name = key
            del t.dims[:]
            constants[key] = t
            n.input[idx_i] = key
            continue
        bounds = groups[rank]
        del n.attribute[:]
        if n.op_type in ('GatherElements', 'Concat'):
            n.attribute.append(helper.make_attribute('axis', bounds.index(attrs['axis'])))
        elif n.op_type == 'Transpose':
            perm = [bounds.index(attrs['perm'][a]) for a in bounds[:-1]]
            n.attribute.append(helper.make_attribute('perm', perm))
        else:
            for key in ('starts', 'steps'):
                n.attribute.append(helper.make_attribute(key, [attrs[key][i] for i in bounds[:-1]]))
    return logical


def slice_commands(graph, ranges, fmt):
    src = list(shape(graph.input[0]))
    y = graph.output[0]
    dst = shape(y)
    attrs = {a.name: a.ints for a in graph.node[0].attribute}
    start, step = attrs['starts'], attrs['steps']
    commands = []
    byte = fmt in ('i8', 'u8') and y.name in ranges
    scale, zero = ranges.get(y.name, (1, 0))
    q = [format(scale, '.9g'), str(zero)]
    # The byte image sampler can crop both spatial axes with one transfer.
    if byte and len(src) == 4 and src[0] == 1 and step[1] == 1 and min(step) > 0:
        _, c, h, w = src
        _, count, oh, ow = dst
        if count != c or (h, w) == (oh, ow):
            commands.append(['compile', 'slice-'+fmt, *map(str, (w, h, c, start[1], count)), *q])
        if (h, w) != (oh, ow):
            args = w, h, count, ow, oh, 1, 1, step[3], step[2], -start[3], -start[2]
            commands.append(['compile', 'windows-'+fmt, *map(str, args), *q, str(zero)])
        return commands
    # Shrink the largest fraction first, minimizing intermediate transfers.
    axes = [i for i, d in enumerate(dst) if d != src[i] or step[i] < 0]
    for i in sorted(axes or [0], key=lambda i: dst[i] / src[i]):
        cmd = ['compile', 'slice', fmt, *map(str, (i, start[i], dst[i], step[i], *src))]
        if byte:
            cmd.extend(['affine', *q])
        commands.append(cmd)
        src[i] = dst[i]
    return commands


_VIEWS = {'Identity', 'Transpose', 'Reshape', 'Flatten', 'Squeeze', 'Unsqueeze'}


def simplify_layout(graph, values, ranges):
    """Reuse existing tensor layouts, including on branches with public outputs."""
    public = {v.name for v in graph.output}
    aliases, orders, layouts, nodes = {}, {}, {}, []
    for n in graph.node:
        for i, name in enumerate(n.input):
            if name in aliases:
                n.input[i] = aliases[name]
        if (len(n.output) == 1 and n.input and n.input[0] in values
                and ranges.get(n.input[0]) == ranges.get(n.output[0])):
            x, y = n.input[0], n.output[0]
            if n.op_type == 'Transpose':
                src, dst = shape(values[x]), shape(values[y])
                perm = next((tuple(a.ints) for a in n.attribute if a.name == 'perm'),
                            tuple(reversed(range(len(src)))))
                # Only non-unit axes contribute to the address. A packed
                # transfer gets its final extents independently from y.
                if sorted(perm) != list(range(len(src))):
                    raise ValueError('expected one entry per transpose axis')
                active = tuple(i for i in perm if src[i] != 1)
                if x in orders:
                    x, first = orders[x]
                    axes = (i for i, d in enumerate(src) if d != 1)
                    mapping = dict(zip(axes, first, strict=True))
                    active = tuple(mapping[i] for i in active)
                    src = shape(values[x])
                    if len(src) == len(dst):
                        nonunit = iter(active)
                        unit = (i for i, d in enumerate(src) if d == 1)
                        perm = tuple(next(unit) if d == 1 else next(nonunit) for d in dst)
                    else:
                        perm = active + tuple(i for i, d in enumerate(src) if d == 1)
                    n.input[0] = x
                    del n.attribute[:]
                    if perm:
                        n.attribute.append(helper.make_attribute('perm', perm))
                orders[y] = x, active
                existing = layouts.setdefault((x, active, dst), y)
                if src == dst and active == tuple(sorted(active)):
                    existing = x
                if existing != y and y not in public:
                    aliases[y] = existing
                    continue
            elif ((n.op_type in _VIEWS or n.op_type in ('Expand', 'Cast'))
                  and not any(name in values for name in n.input[1:])):
                if values[x].type == values[y].type and shape(values[x]) == shape(values[y]):
                    if y not in public:
                        aliases[y] = x
                        continue
                    if x in orders:
                        orders[y] = orders[x]
                elif n.op_type in ('Reshape', 'Squeeze', 'Unsqueeze', 'Flatten') and x in orders:
                    src, dst = shape(values[x]), shape(values[y])
                    if [d for d in src if d != 1] == [d for d in dst if d != 1]:
                        root, active = orders[x]
                        orders[y] = root, active
                        existing = layouts.setdefault((root, active, dst), y)
                        if shape(values[root]) == dst and active == tuple(sorted(active)):
                            existing = root
                        if existing != y and y not in public:
                            aliases[y] = existing
                            continue
        nodes.append(n)
    # Folded views may have been the only readers of an earlier transfer.
    needed, keep = set(public), []
    for n in reversed(nodes):
        if needed.intersection(n.output):
            keep.append(n)
            needed.update(n.input)
    del graph.node[:]
    graph.node.extend(reversed(keep))


def typed(graph, ranges, formats, conversions, operands, version):
    """Lower a typed operation to a chain of single-input moves and one final command."""
    n = graph.node[0]
    if (not formats and len(graph.node) == 1 and n.op_type in ('Conv', 'AveragePool', 'MaxPool')
            and graph.input and graph.input[0].type.tensor_type.elem_type == T.FLOAT
            and len(shape(graph.input[0])) == 4):
        from windows import spatial_command
        return spatial_command(graph, shape(graph.input[0]), shape(graph.output[0]))
    if len(graph.node) == 1 and n.op_type == 'Softmax' and not formats:
        x, = graph.input
        fmt = storage(x)
        if fmt in ('f16', 'bf16', 'f32'):
            src = shape(x)
            rank = len(src)
            axis = next((a.i for a in n.attribute if a.name == 'axis'), 1 if version < 13 else -1)
            if not -rank <= axis < rank or src != shape(graph.output[0]):
                raise ValueError('invalid Softmax axis or shape')
            axis %= rank
            # Before opset 13 Softmax flattened the entire suffix into one row.
            order = list(range(rank))
            if version >= 13:
                order.append(order.pop(axis))
            dims = tuple(src[i] for i in order)
            cols = math.prod(src[axis:]) if version < 13 else src[axis]
            # The ONNX function rounds Sub, Exp and ReduceSum to the input
            # type. Keep them in one shader with FP32 ports for masked rows.
            cmd = ['compile', 'softmax-f32', *map(str, dims), f'cols={cols}']
            if fmt != 'f32':
                cmd.append('round=' + fmt)
            steps = [cmd]
            if axis != rank - 1 and version >= 13:
                restore = sorted(range(rank), key=order.__getitem__)
                steps = [*permute(src, dims, order, 'f32'), cmd, *permute(dims, src, restore, 'f32')]
            if fmt != 'f32':
                steps.insert(0, ['compile', 'cast', fmt, 'f32', *map(str, src)])
                steps.append(['compile', 'cast', 'f32', fmt, *map(str, src)])
            return steps, None
    fmt = storage(graph.input[0]) if graph.input and n.op_type == 'MatMul' else None
    if (fmt in ('f32', 'i32', 'u32')
            and all((conversions.get(v) or (formats[v] if formats else fmt)) == fmt
                    for v in (*operands, n.output[0]))
            and all(storage(v) == fmt for v in (*graph.input, *graph.output))):
        if n.input[0] != graph.input[0].name:
            raise ValueError('normalize a constant left matrix before dispatch')
        a = shape(graph.input[0])
        if len(graph.input) == 2:
            op, b, data = 'matmul-' + fmt, shape(graph.input[1]), None
        else:
            w = graph.initializer[0]
            op, b = 'linear-' + fmt, tuple(w.dims)
            data = numpy_helper.to_array(w).astype('<' + fmt[0] + '4', copy=False).tobytes()
            if len(graph.node) == 2:
                op = 'linear-bias-f32'
                data += numpy_helper.to_array(graph.initializer[-1]).astype('<f4', copy=False).tobytes()
        return [['compile', op, *map(str, a), 'x', *map(str, b)]], data
    if (len(graph.node) == 1 and n.op_type in ('Add', 'Sub')
            and len(graph.input) == 2 and graph.input[0].type.tensor_type.elem_type == T.FLOAT16
            and version >= 7 and not n.attribute):
        a, b = [shape(t) or (1,) for t in graph.input]
        return [['compile', n.op_type.lower(), *map(str, a), 'x', *map(str, b), 'f16']], None
    if not graph.input or (n.op_type not in _VIEWS and n.op_type not in REDUCTIONS
                           and n.op_type not in ('Gather', 'GatherND', 'GatherElements', 'Slice', 'Expand',
                                                 'Cast', 'BitCast', 'Concat', 'CumSum', 'CumProd', 'TopKIndices', 'Compact',
                                                 'Scatter', 'ScatterND', 'ScatterElements')):
        return
    x, y = graph.input[0], graph.output[0]

    def kind(v):
        return storage(v, formats[v.name] if formats else None)

    fmt = conversions.get(x.name) or kind(x)
    out = kind(y)
    if fmt.startswith('q') or fmt not in TYPES.values():
        return
    if len(graph.node) == 1 and n.op_type in ('Cast', 'BitCast'):
        if len(graph.input) != 1 or shape(x) != shape(y):
            raise ValueError(f'{n.op_type} must preserve tensor extents')
        if n.op_type == 'BitCast':
            if fmt != storage(x) or out != storage(y) or x.name in ranges or y.name in ranges:
                raise ValueError('BitCast requires the declared unquantized port formats')
            return [['compile', 'bitcast', fmt, out, *map(str, shape(x) or (1,))]], None
        if fmt == out:
            return permute(shape(x), shape(y), range(len(shape(x))), fmt), None
        if out == 'bf16' and fmt in ('i32', 'u32'):
            return
        types = {fmt, out}
        if types <= _INTEGER or types <= (_INTEGER - _WIDE) | {'f16', 'f32', 'bf16'}:
            cmd = ['compile', 'cast', fmt, out, *map(str, shape(x) or (1,))]
            for port, kind in ((x, fmt), (y, out)):
                if kind in ('i8', 'u8') and port.name in ranges:
                    cmd.extend(('affine', *map(str, ranges[port.name])))
                    break
            return [cmd], None
        return
    if n.op_type == 'Compact':
        if len(graph.input) != 1 or fmt != 'i32' or out != fmt or len(shape(x)) != 1 or shape(y) != shape(x):
            raise ValueError('expected a 1D INT32 mask for compaction')
        return [['compile', 'compact', str(shape(x)[0])]], None
    if n.op_type == 'TopKIndices':
        attrs = {a.name: a.i for a in n.attribute}
        axis, largest = attrs.get('axis', -1), attrs.get('largest', 1)
        dims, dst = shape(x), shape(y)
        if version < 10:
            k = attrs['k']
        else:
            arg = next((t for t in graph.initializer if t.name == n.input[1]), None)
            if arg is None or list(arg.dims) != [1] or arg.data_type != T.INT64:
                raise ValueError('expected a fixed TopK count')
            k = numpy_helper.to_array(arg).item()
        if (not -len(dims) <= axis < len(dims) or not 1 <= k <= dims[axis]
                or largest not in (0, 1) or attrs.get('sorted', 1) not in (0, 1)
                or out != 'i64' or fmt not in ('f16', 'f32', 'i32', 'u32', 'i64', 'u64')):
            raise ValueError('unsupported TopK axis, count, type or flags')
        axis %= len(dims)
        if dst != dims[:axis] + (k,) + dims[axis+1:]:
            raise ValueError('invalid TopK output shape')
        # sorted=0 also permits sorted results.
        cmds = []
        if fmt == 'f16':
            cmds.append(['compile', 'cast', fmt, 'f32', *map(str, dims)])
            fmt = 'f32'
        cmds.append(['compile', 'topk', fmt, *map(str, (axis, k, largest, *dims))])
        return cmds, None
    if len(graph.node) == 1 and n.op_type in REDUCTIONS:
        index = n.op_type in ('ArgMin', 'ArgMax')
        if out != ('i64' if index else fmt):
            return
        # FP32 exactly represents all codes up to 16 bits. Extrema only
        # select existing codes, so the return cast is also exact. Half
        # products accumulate in FP32 and round once at the output.
        extrema = index or n.op_type in ('ReduceMax', 'ReduceMin')
        if ((extrema and fmt in ('bool', 'u8', 'i8', 'u16', 'i16'))
                or (n.op_type == 'ReduceProd' and fmt == 'f16')):
            commands = [['compile', 'cast', fmt, 'f32', *map(str, shape(x) or (1,))]]
            commands.extend(reduction(graph, 'f32'))
            if not index:
                commands.append(['compile', 'cast', 'f32', fmt, *map(str, shape(y) or (1,))])
            return commands, None
        if fmt in ('f16', 'f32') or (n.op_type == 'ReduceSum' and fmt in ('i32', 'u32', 'i64', 'u64')):
            return reduction(graph, fmt), None
        return
    if fmt != out:
        return
    if all(node.op_type in _VIEWS for node in graph.node):
        return transform(graph, ranges, fmt), None
    if len(graph.node) != 1:
        return
    if n.op_type in ('CumSum', 'CumProd') and fmt in ('f16', 'bf16', 'f32', 'i32', 'u32', 'i64', 'u64'):
        arg = next((t for t in graph.initializer if t.name == n.input[1]), None)
        if len(graph.input) != 1 or arg is None or arg.dims or arg.data_type not in (T.INT32, T.INT64):
            raise ValueError('expected a constant scalar INT32 or INT64 scan axis')
        dims, axis = shape(x), numpy_helper.to_array(arg).item()
        attrs = {a.name: a.i for a in n.attribute}
        reverse, exclusive = attrs.get('reverse', 0), attrs.get('exclusive', 0)
        if (not -len(dims) <= axis < len(dims) or shape(y) != dims
                or reverse not in (0, 1) or exclusive not in (0, 1)):
            raise ValueError('invalid scan axis, shape or flags')
        acc = 'f32' if fmt in ('f16', 'bf16') else fmt
        scan = ['compile', n.op_type.lower(), acc, *map(str, (axis % len(dims), reverse, exclusive, *dims))]
        if acc != fmt:
            return [['compile', 'cast', fmt, 'f32', *map(str, dims)], scan,
                    ['compile', 'cast', 'f32', fmt, *map(str, dims)]], None
        return [scan], None
    if n.op_type == 'Slice':
        return slice_commands(graph, ranges, fmt), None
    if n.op_type == 'Expand':
        if len(graph.input) != 1 or n.input[0] != x.name or y.name in ranges or x.name in ranges:
            raise ValueError('expected an unquantized broadcast with a constant shape')
        src, dst = shape(x) or (1,), shape(y) or (1,)
        return [['compile', 'expand', fmt, str(len(src)), *map(str, src+dst)]], None
    if n.op_type == 'Concat' and fmt not in ('i8', 'u8'):
        from import_onnx import concat_args
        if formats and any(conversions.get(a, formats[a]) != fmt for a in operands):
            raise ValueError('Concat inputs require the same storage')
        cmd, data = concat_args(graph, version, None, wire=fmt)
        return [cmd], data
    if n.op_type in ('Scatter', 'ScatterND', 'ScatterElements') and fmt in ('f32', 'i32', 'u32'):
        data, indices, updates = graph.input
        src, idx = shape(data), shape(indices)
        index = storage(indices)
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if n.op_type == 'Scatter' and (version < 9 or 'reduction' in attrs):
            raise ValueError('unsupported Scatter attribute or opset')
        mode = attrs.get('reduction', b'none').decode()
        update = conversions.get(operands[2]) or storage(updates, formats[operands[2]] if formats else None)
        if not src or not idx or index not in ('i32', 'i64') or shape(y) != src or update != fmt:
            raise ValueError('incompatible scatter data, indices or updates')
        if mode not in ('none', 'add', 'mul', 'min', 'max') or (mode in ('min', 'max') and version < 18):
            raise ValueError('unsupported scatter reduction at this opset')
        if n.op_type == 'ScatterND':
            op, axis = 'scatter-nd', 0
            if idx[-1] > len(src) or shape(updates) != idx[:-1] + src[idx[-1]:]:
                raise ValueError('incompatible ScatterND tuple or update shape')
        else:
            op, axis = 'scatter-elements', attrs.get('axis', 0)
            if len(src) != len(idx) or shape(updates) != idx or not -len(src) <= axis < len(src):
                raise ValueError('incompatible ScatterElements axis, rank or update shape')
            axis %= len(src)
            if any(i != axis and size > src[i] for i, size in enumerate(idx)):
                raise ValueError('ScatterElements indices exceed a non-indexed dimension')
        return [['compile', op, fmt, index, str(axis), str(len(src)), *map(str, src + idx), mode]], None
    if n.op_type in ('GatherND', 'GatherElements') and fmt in _GATHER and len(graph.input) == 2:
        src, idx = shape(x), shape(graph.input[1])
        kind = storage(graph.input[1])
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        commands = []
        if kind not in ('i32', 'i64') or not src or not idx:
            raise ValueError('expected non-scalar data and signed INT32 or INT64 indices')
        if n.op_type == 'GatherND':
            op, axis = 'gather-nd', attrs.get('batch_dims', 0)
            if (not 0 <= axis < len(idx) or axis + idx[-1] > len(src) or idx[:axis] != src[:axis]
                    or shape(y) != idx[:-1] + src[axis+idx[-1]:]):
                raise ValueError('incompatible GatherND batch, tuple or result shape')
        else:
            op, axis = 'gather-elements', attrs.get('axis', 0)
            if len(src) != len(idx) or shape(y) != idx or not -len(src) <= axis < len(src):
                raise ValueError('incompatible GatherElements axis, rank or result shape')
            axis %= len(src)
            # Crop non-indexed dimensions to the index grid before flattening.
            for i, size in enumerate(idx):
                if i == axis or size == src[i]:
                    continue
                if size > src[i]:
                    raise ValueError('GatherElements indices exceed a non-indexed dimension')
                commands.append(['compile', 'slice', fmt, *map(str, (i, 0, size, 1, *src))])
                src = src[:i] + (size,) + src[i+1:]
        commands.append(['compile', op, fmt, kind, str(axis), str(len(src)), *map(str, src + idx)])
        return commands, None
    if n.op_type == 'Gather' and fmt in _GATHER and n.input[0] == x.name:
        if len(graph.input) == 2:
            return [gather(graph, fmt)], None
        from import_onnx import reindex
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        cmd, data = reindex(graph, (shape(x), shape(y)), attrs)
        cmd.insert(2, fmt)
        return [cmd], data


def gather(graph, fmt):
    node = graph.node[0]
    x, indices = graph.input
    src, idx = shape(x), shape(indices)
    axis = next((a.i for a in node.attribute if a.name == 'axis'), 0)
    kind = storage(indices)
    if not -len(src) <= axis < len(src) or kind not in ('i32', 'i64'):
        raise ValueError('expected INT32 or INT64 Gather indices and a valid axis')
    axis %= len(src)
    if shape(graph.output[0]) != src[:axis] + idx + src[axis+1:]:
        raise ValueError('expected Gather to replace the selected axis with the index shape')
    return ['compile', 'gather-' + kind, fmt, str(axis), str(len(src)), *map(str, src + idx)]


REDUCTIONS = {'ReduceSum': 'sum', 'ReduceProd': 'prod', 'ReduceMean': 'mean', 'ReduceMax': 'max', 'ReduceMin': 'min',
              'ArgMax': 'argmax', 'ArgMin': 'argmin'}


def reduction(graph, fmt):
    """Read one contiguous block of axes in place, packing only when necessary."""
    n = graph.node[0]
    if len(graph.input) != 1:
        raise ValueError('expected static reduction axes')
    dims = shape(graph.input[0])
    dst = shape(graph.output[0])
    attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
    op = REDUCTIONS[n.op_type]
    index = n.op_type in ('ArgMin', 'ArgMax')
    axes = attrs.get('axes', ())
    if index:
        axes = [attrs.get('axis', 0)]
        if attrs.get('select_last_index'):
            op += '-last'
    elif len(n.input) == 2 and n.input[1]:
        arg = next(t for t in graph.initializer if t.name == n.input[1])
        if len(arg.dims) != 1 or arg.data_type != T.INT64:
            raise ValueError('expected an INT64 vector of reduction axes')
        axes = numpy_helper.to_array(arg).tolist()
    rank = len(dims)
    if not axes and not attrs.get('noop_with_empty_axes'):
        axes = range(rank)
    if any(not -rank <= a < rank for a in axes):
        raise ValueError('reduction axis outside the input rank')
    reduced = {a % rank for a in axes}
    if len(reduced) != len(axes):
        raise ValueError('reduction axes must be distinct')
    keep = attrs.get('keepdims', 1)
    if dst != tuple(1 if i in reduced else d for i, d in enumerate(dims) if keep or i not in reduced):
        raise ValueError('reduction result has the wrong shape')
    if not reduced:
        return permute(dims, dst, range(rank), fmt)
    commands, packed, inner = [], dims, 1
    last = max(reduced)
    if (fmt != 'f16' or index) and last - min(reduced) + 1 == len(reduced):
        inner = math.prod(dims[last + 1:])
    else:
        order = sorted(range(rank), key=reduced.__contains__)
        if order != list(range(rank)):
            packed = tuple(dims[i] for i in order)
            commands = permute(dims, packed, order, fmt)
    if index and fmt == 'f16':
        commands.append(['compile', 'cast', 'f16', 'f32', *map(str, packed)])
        fmt = 'f32'
    commands.append(['compile', 'reduce' if fmt == 'f16' else 'reduce-' + fmt, op, *map(str, packed or (1,)),
                     'to', *map(str, dst or (1,))])
    if inner > 1:
        commands[-1].append(f'inner={inner}')
    return commands


# Half Add and Sub use the stream processor. Substituting the packed
# shader can change signed zeros and overflow.
_HALF = {'Mul', 'Max', 'Min', 'Floor', 'Neg', 'Abs', 'Relu'}
_COMPARE = {'Greater': 'gt', 'Less': 'lt', 'GreaterOrEqual': 'ge', 'LessOrEqual': 'le', 'Equal': 'eq'}
_BINARY = {'Add', 'Sub', 'Mul', 'Div', 'Min', 'Max'} | _COMPARE.keys()
_PREDICATES = _COMPARE.keys() | {'IsNaN', 'IsInf'}
_FULL = _HALF | _BINARY | _PREDICATES | {'Ceil', 'Sign', 'Where', 'Sqrt', 'Reciprocal',
                                         'Exp', 'Log', 'Erf', 'Sin', 'Cos', 'Tan', 'Mod'}
_LOGIC = {'And', 'Or', 'Xor', 'Not', 'Equal', 'Where'}
_BITS = {'BitwiseAnd', 'BitwiseOr', 'BitwiseXor', 'BitwiseNot', 'BitShift'}
_INT_OPS = _BINARY | _BITS | {'Pow', 'Mod', 'Neg', 'Abs', 'Relu', 'Sign', 'Where', 'Clz', 'ModShift'}
_TWO = _BINARY | (_BITS - {'BitwiseNot'}) | {'And', 'Or', 'Xor', 'Pow', 'Mod'}


def _coefficients(params, constants, dims, fmt, selected=()):
    """Keep scalars and repeated trailing blocks compact. Only materialize
    irregular broadcasts when the shader cannot index them directly."""
    import numpy as np

    dtype = '?' if fmt == 'bool' else '<' + fmt[0] + str(int(fmt[1:]) // 8)
    total = math.prod(dims)
    row = None
    sizes, data = [], []
    for x in params:
        v = numpy_helper.to_array(constants[x]).astype(dtype, copy=False)
        if not np.isfinite(v).all() and (fmt != 'f32' or np.isposinf(v).any()
                                         or (x not in selected and np.isnan(v).any())):
            raise ValueError(f'nonfinite constant in expression input {x!r}')
        tail = v.shape
        # A row repeats iff the non-leading-singleton suffix is contiguous.
        while tail and tail[0] == 1:
            tail = tail[1:]
        if v.size not in (1, total):
            # Both image extents are 16-bit. Pair complete rows until
            # the height fits, keeping the coefficient period intact.
            width = v.size
            while total // width > 65535 and total % (2 * width) == 0:
                width *= 2
            if (tail == dims[-len(tail):] and row in (None, width)
                    and max(width, total // width) <= 65535):
                row = width
                if width != v.size:
                    v = np.tile(v.ravel(), width // v.size)
            else:
                if total > (2**32-1) // v.itemsize:
                    raise ValueError('broadcast constant exceeds the addressable tensor size')
                v = np.broadcast_to(v, dims)
        sizes.append(str(v.size))
        data.append(v.tobytes())
    return ['const', *sizes], b''.join(data)


def _expression(groups, start, values, constants, formats, conversions, uses, version, fuse):
    """Form a closed, same-result-shape expression. Read external scalars,
    rows and tensors by their own shapes. Never hide an observable result."""
    from numpy import broadcast_shapes

    def output(x):
        return storage(values[x], formats.get(x) if formats else None)

    def read(x):
        return conversions.get(x) or output(x)

    first = groups[start]
    if len(first) == 1 and first[0].op_type == 'ScaleInteger':
        x, gain = first[0].input
        y, = first[0].output
        if shape(values[x]) != shape(values[y]):
            raise ValueError('gain must broadcast to the product shape')
        dims = shape(values[x]) or (1,)
        args = [x] if gain in constants else [x, gain]
        prefix, data = _coefficients([gain], constants, dims, 'f32') if gain in constants else ([], None)
        cmd = ['compile', 'expression-i32-scale', str(len(args)), str(len(dims)), *map(str, dims),
               *prefix, 'mul', '0', '1']
        return 1, args, y, (cmd, data), 'f32', dims
    if len(first) != 1 or first[0].op_type not in _FULL | _LOGIC | _INT_OPS:
        return
    first = first[0]
    x = next((x for x in first.input[1 if first.op_type == 'Where' else 0:] if x in values), None)
    if x is None and first.op_type != 'Where':
        return
    fmt = read(x) if x is not None else output(first.output[0])
    if fmt not in ('f16', 'f32') and fmt not in _INTEGER:
        return
    allowed = _HALF if fmt == 'f16' else _FULL if fmt == 'f32' else _LOGIC if fmt == 'bool' else _INT_OPS
    limit = 5 if fmt in _WIDE else 10
    if first.op_type not in allowed:
        return
    dims = shape(values[first.output[0]])
    if len(dims) > 6:
        return
    external, remaining, ops = {}, {}, []
    choice = None
    for pos in range(start, len(groups)):
        group = groups[pos]
        if len(group) != 1:
            break
        n = group[0]
        op = n.op_type
        y = n.output[0]
        code = _COMPARE.get(op, op.removeprefix('Bitwise').lower())
        if op == 'Div' and fmt == 'f32' and any(t.key == 'sunstone.rounding' and t.value == 'nearest'
                                                 for t in n.metadata_props):
            code = 'div-rn'
        if op == 'IsInf':
            flags = {a.name: a.i for a in n.attribute}
            pos, neg = flags.get('detect_positive', 1), flags.get('detect_negative', 1)
            if pos not in (0, 1) or neg not in (0, 1):
                raise ValueError('expected binary IsInf flags')
            code = 'isinf' if pos and neg else 'isposinf' if pos else 'isneginf'
        elif op == 'BitShift':
            if len(n.attribute) != 1 or n.attribute[0].name != 'direction':
                break
            code = {b'LEFT': 'shl', b'RIGHT': 'shr'}.get(n.attribute[0].s)
        elif op == 'Mod':
            attr = n.attribute[0] if n.attribute else None
            if attr and (len(n.attribute) != 1 or attr.name != 'fmod' or attr.i not in (0, 1)):
                raise ValueError('Mod expects fmod=0 or 1')
            if attr and attr.i:
                code = 'fmod'
            elif fmt == 'f32':
                if version < 28:
                    raise ValueError('floating Mod before opset 28 requires fmod=1')
                code = 'floor-mod'
        elif n.attribute:
            break
        # Opset 7 introduced multidirectional broadcasting for binary ops.
        if (op not in allowed or not code or (version < 7 and op in _TWO)
                or len(n.input) != (3 if op in ('Where', 'ModShift') else 2 if op in _TWO else 1)
                or shape(values[y]) != dims or output(y) != ('bool' if op in _PREDICATES else fmt)
                or any(a not in values and a not in constants for a in n.input)
                or any(read(a) != ('bool' if op == 'Where' and i == 0 else fmt)
                       for i, a in enumerate(n.input) if a in values)):
            break
        if op in ('Div', 'Mod') and fmt in _INTEGER and n.input[1] in constants:
            if not numpy_helper.to_array(constants[n.input[1]]).all():
                raise ValueError(f'{op} requires nonzero integer divisors')
        shapes = [tuple(constants[a].dims) if a in constants else shape(values[a]) for a in n.input]
        if broadcast_shapes(*shapes) != dims:
            raise ValueError(f'{op} arguments disagree with the broadcast result')
        for a in n.input:
            if a in remaining:
                remaining[a] -= 1
                if not remaining[a]:
                    del remaining[a]
            else:
                external[a] = None
        if len(external) > min(8, limit) or len(external) + len(ops) >= 256:
            break
        ops.append((code, tuple(n.input), y))
        if not remaining:
            choice = len(ops), list(external), op in _PREDICATES
            if not fuse:
                break
        if y in conversions or not uses[y]:
            break
        remaining[y] = uses[y]
    if choice is None:
        return
    count, args, mask = choice
    params = [x for x in args if x in constants]
    args = [x for x in args if x not in constants]
    if not args:
        return
    # A fused shader loads all external operands up front.
    index = {x: str(i) for i, x in enumerate(args + params)}
    codes = []
    last = Counter(x for _, xs, _ in ops[:count] for x in xs)
    live = len(index)
    for op, xs, y in ops[:count]:
        codes.append(op)
        for x in xs:
            codes.append(index[x])
            last[x] -= 1
            live -= not last[x]
        live += 1
        if live > limit:
            return _expression([groups[start]], 0, values, constants, formats, conversions, uses, version, False)
        index[y] = str(len(index))
    # A NaN literal can be a Where alternative, never an arithmetic operand.
    selected = set(params) - {x for op, xs, _ in ops[:count] for x in (xs[:1] if op == 'where' else xs)}
    prefix, data = _coefficients(params, constants, dims, fmt, selected) if params else ([], None)
    kernel = 'expression' if fmt == 'f16' else 'expression-' + fmt
    if mask and fmt == 'f32':
        kernel += '-bool'
    physical = dims or (1,)
    cmd = ['compile', kernel, str(len(args)), str(len(physical)), *map(str, physical), *prefix, *codes]
    return count, args, y, (cmd, data), fmt, physical


def _linear_bias(first, second, values, constants, uses):
    import numpy as np

    # A single shared matrix leaves its bias at the next row for every batch.
    if len(first) != 1 or len(second) != 1:
        return False
    mul, add = first[0], second[0]
    if mul.op_type != 'MatMul' or add.op_type != 'Add' or add.attribute:
        return False
    x = mul.output[0]
    w = constants.get(mul.input[1])
    if (uses[x] != 1 or x not in add.input or w is None or w.data_type != T.FLOAT
            or len(w.dims) < 2 or math.prod(w.dims[:-2]) != 1):
        return False
    c = constants.get(add.input[1] if add.input[0] == x else add.input[0])
    return (c is not None and c.data_type == T.FLOAT and len(c.dims) and c.dims[-1] == w.dims[-1]
            and math.prod(c.dims[:-1]) == 1 and len(c.dims) <= len(shape(values[x]))
            and np.isfinite(numpy_helper.to_array(c)).all())


def regions(stages, values, constants, formats, conversions, uses, version, fuse):
    """Preserve specialized lowering whenever it already owns a group."""
    groups = list(stages)
    i = 0
    while i < len(groups):
        if (fuse and formats is None and version >= 7 and i + 1 < len(groups)
                and _linear_bias(groups[i], groups[i+1], values, constants, uses)):
            yield groups[i] + groups[i+1], None
            i += 2
            continue
        expr = _expression(groups, i, values, constants, formats, conversions, uses, version, fuse)
        if expr is None:
            yield groups[i], None
            i += 1
        else:
            yield None, expr[1:]
            i += expr[0]

# ONNX function bodies with a dynamic axis loop or a numerically fragile
# intermediate can use a simpler definition when the rank is already known.
_WINDOWS = {'MaxRoiPool', 'Conv', 'ConvTranspose', 'AveragePool', 'MaxPool', 'LpPool', 'GlobalLpPool', 'MaxUnpool',
            'Pad', 'CenterCropPad', 'Col2Im', 'LRN'}
_NORMALIZE = {'BatchNormalization', 'InstanceNormalization', 'MeanVarianceNormalization',
              'LayerNormalization', 'RMSNormalization', 'GroupNormalization', 'LpNormalization'}
_INDEXING = {'OneHot', 'Trilu', 'ReverseSequence', 'Tile', 'Range', 'Compress', 'NonZero', 'EyeLike', 'Hardmax',
             'TensorScatter'}
_TAPERS = {'HannWindow', 'HammingWindow', 'BlackmanWindow'}
_COMPOSITES = _INDEXING | _TAPERS | _WINDOWS | _NORMALIZE | {'GlobalAveragePool', 'GlobalMaxPool', 'MatMul', 'Gemm', 'Einsum',
                          'Resize', 'Upsample', 'GridSample', 'RoiAlign', 'DeformConv', 'AffineGrid', 'Det',
                          'DepthToSpace', 'SpaceToDepth',
                          'LogSoftmax', 'ReduceLogSumExp', 'ReduceL2', 'Atan', 'Asin', 'Acos',
                          'Acosh', 'Atanh', 'Asinh', 'Sinh', 'Cosh', 'Expm1', 'Log1p', 'Pow', 'Sigmoid', 'Softplus', 'Tanh', 'Swish',
                          'Celu', 'Elu', 'Sum', 'Mean', 'Min', 'Max', 'Round', 'DFT', 'STFT', 'MelWeightMatrix', 'Clip'}


def matrices(dims, attrs):
    a, b = dims

    def indices(shape, axes, transpose):
        if len(shape) == 1:
            return ('k',)
        return tuple(range(2 - len(shape), 0)) + (axes[::-1] if transpose else axes)

    x = indices(a, ('m', 'k'), attrs.get('transA'))
    y = indices(b, ('k', 'n'), attrs.get('transB'))
    if not a or not b or a[x.index('k')] != b[y.index('k')]:
        raise ValueError('incompatible matrix product')
    batch = tuple(range(2 - max(len(a), len(b)), 0))
    return [x, y], batch + tuple(i for i in ('m', 'n') if i in x or i in y)


def equation(text, dims):
    import re
    expr, sep, output = text.replace(' ', '').partition('->')
    operands = expr.split(',')
    if len(operands) != len(dims):
        raise ValueError('Einsum needs one term for each tensor')

    def axes(s, width):
        if not re.fullmatch(r'[a-zA-Z]*(?:\.\.\.[a-zA-Z]*)?', s) or width < 0:
            raise ValueError('invalid Einsum equation')
        before, dots, after = s.partition('...')
        if not dots and width:
            raise ValueError('Einsum term does not match tensor rank')
        return tuple(before) + tuple(range(-width, 0)) + tuple(after)

    terms = [axes(s, len(d) - len(s.replace('...', ''))) for s, d in zip(operands, dims)]
    counts = Counter(i for term in terms for i in term)
    ellipsis = sorted(i for i in counts if isinstance(i, int))
    if sep:
        result = axes(output, len(ellipsis) if '...' in output else 0)
        if len(set(result)) != len(result) or not set(result) <= counts.keys():
            raise ValueError('invalid Einsum result indices')
    else:
        result = tuple(ellipsis + sorted(i for i, n in counts.items() if n == 1 and isinstance(i, str)))
    return terms, result


_QPRODUCT = {'MatMulInteger', 'QLinearMatMul', 'ConvInteger', 'QLinearConv'}
_QUANT = {'QuantizeLinear', 'DequantizeLinear', 'DequantizePacked'} | _QPRODUCT
_BF16_ONLY = {'ReduceProd', 'ArgMax', 'ArgMin', 'TopK',
              'Gather', 'GatherElements', 'GatherND'}
_PROMOTE = _FULL | _COMPOSITES | _BF16_ONLY | {'Softmax', 'ReduceSum', 'ReduceMean', 'ReduceMin', 'ReduceMax',
                                               'Scatter', 'ScatterElements', 'ScatterND'}


def quant_layout(src, params, attrs, version):
    """Validate scale extents before expanding blocks or broadcasting channels."""
    axis, block = attrs.get('axis', 1), attrs.get('block_size', 0)
    if block < 0 or (block and version < 21):
        raise ValueError('invalid quantization block size or opset')
    if not block and list(params) in ([], [1]):
        return axis, 0, []
    if not -len(src) <= axis < len(src):
        raise ValueError('invalid quantization axis')
    axis %= len(src)
    size = src[axis]
    if block:
        expected = list(src)
        expected[axis] = (size + block - 1) // block
        if list(params) != expected:
            raise ValueError('invalid blocked shape')
        return axis, block, expected
    if version < 13 or list(params) != [size]:
        raise ValueError('per-axis quantization requires one scale per channel')
    broadcast = [1] * len(src)
    broadcast[axis] = size
    return axis, 0, broadcast


def lower_math(model, scale_casts, byte, private_ops, counts):
    """Use ordinary ONNX nodes so these formulas share broadcasting, fusion and reductions."""
    import numeric
    version = model.opset_import[0].version
    g = model.graph
    values = {v.name: v.type.tensor_type for v in (*g.input, *g.value_info, *g.output)}
    constants = {t.name: t for t in g.initializer}
    values.update({t.name: helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type
                   for t in g.initializer})
    taken = set(values) | {x for n in g.node for x in n.output}
    result, literals = [], {}

    def fresh():
        k = len(taken)
        while (name := f'_v{k}') in taken:
            k += 1
        taken.add(name)
        return name

    def lit(v, dtype=T.FLOAT):
        key = ('scalar', dtype, v)
        if key not in literals:
            literals[key] = fresh()
            g.initializer.append(helper.make_tensor(literals[key], dtype, [], [v]))
        return literals[key]

    def emit(op, *args, dst=None, **attrs):
        dst = dst or fresh()
        if op in ('Clz', 'ModShift'):
            # Borrow UINT64 schemas with the same broadcast semantics.
            schema = 'BitwiseNot' if op == 'Clz' else 'Max'
            private_ops[dst] = (schema, op)
            op = schema
        result.append(helper.make_node(op, args, [dst], **attrs))
        return dst

    def vector(axes, dtype=T.INT64):
        key = tuple(axes) if dtype == T.INT64 else (dtype, tuple(axes))
        if key not in literals:
            literals[key] = fresh()
            g.initializer.append(helper.make_tensor(literals[key], dtype, [len(axes)], axes))
        return literals[key]

    def reduce(op, x, axes, *, keep=1, dst=None):
        attrs = dict(keepdims=keep, dst=dst)
        if version < (13 if op == 'ReduceSum' else 18):
            return emit(op, x, axes=axes, **attrs)
        return emit(op, x, vector(axes), **attrs)

    def normalize(n, a, dims, axis):
        op, x, y = n.op_type, n.input[0], n.output[0]
        rank = len(dims)
        if op == 'LpNormalization':
            p = a.get('p', 2)
            if p not in (1, 2):
                raise ValueError('expected L1 or L2 normalization')

            def nonzero(z):
                return emit('Where', emit('Equal', z, lit(0)), lit(1), z)

            # Scale before squaring to keep large and tiny finite rows in range.
            largest = reduce('ReduceMax', emit('Abs', x), [axis])
            x = emit('Div', x, nonzero(largest))
            norm = reduce('ReduceSum', emit('Abs', x) if p == 1 else emit('Mul', x, x), [axis])
            emit('Div', x, nonzero(norm if p == 1 else emit('Sqrt', norm)), dst=y)
            return
        if op == 'MeanVarianceNormalization':
            axes = a.get('axes', [0, 2, 3]) or list(range(rank))
            if any(not -rank <= i < rank for i in axes) or len({i % rank for i in axes}) != len(axes):
                raise ValueError('invalid normalization axes')
            axes = [i % rank for i in axes]
            eps = lit(a.get('epsilon', 1e-9))
            if not axes:
                emit('Div', emit('Sub', x, x), eps, dst=y)
                return
            count = math.prod(dims[i] for i in axes)
            # Shift by the axis midpoint before centering so constant and
            # near-constant inputs do not amplify mean rounding by 1/epsilon.
            lo = reduce('ReduceMin', x, axes)
            hi = reduce('ReduceMax', x, axes)
            mid = emit('Add', emit('Mul', lo, lit(0.5)), emit('Mul', hi, lit(0.5)))
            anchor = emit('Where', emit('Greater', hi, lo), mid, lo)
            u = emit('Sub', x, anchor)
            mean_u = quotient(reduce('ReduceSum', u, axes), lit(float(count))) if count > 1 else u
            d = emit('Sub', u, mean_u)
            scale = reduce('ReduceMax', emit('Abs', d), axes)
            safe_scale = emit('Where', emit('Greater', scale, lit(0)), scale, lit(1))
            scaled = quotient(d, safe_scale)
            var_s = (quotient(reduce('ReduceSum', emit('Mul', scaled, scaled), axes), lit(float(count)))
                     if count > 1 else emit('Mul', scaled, scaled))
            std = emit('Mul', scale, emit('Sqrt', var_s))
            quotient(d, emit('Add', std, eps))
            result[-1].output[0] = y
            return
        layer = op == 'LayerNormalization'
        batch = op == 'BatchNormalization'
        group = op == 'GroupNormalization'
        axes = list(range(axis, rank))
        gamma = bias = None
        if layer or op == 'RMSNormalization':
            gamma = n.input[1]
            bias = n.input[2] if len(n.input) > 2 else None
            if values[gamma].elem_type != T.FLOAT or (bias and values[bias].elem_type != T.FLOAT):
                raise ValueError(f'{op} requires FP32-representable scale and bias')
        else:
            if batch and (a.get('training_mode') or any(n.output[1:])):
                raise ValueError('only inference BatchNormalization has fixed statistics')
            if not rank or (not batch and rank < 3):
                raise ValueError(f'invalid {op} input rank')
            channels = dims[1] if rank > 1 else 1
            size = channels
            extra = rank - 2
            if group:
                groups = a['num_groups']
                if groups <= 0 or channels % groups or min(dims) <= 0:
                    raise ValueError('expected a whole number of channels per group')
                x = emit('Reshape', x, vector([dims[0], groups, math.prod(dims[1:]) // groups]))
                if version < 21:
                    size, extra = groups, 1

            def param(name):
                t = values[name]
                if t.elem_type != T.FLOAT or not t.HasField('shape') or [d.dim_value for d in t.shape.dim] != [size]:
                    raise ValueError(f'invalid {op} channel parameter')
                return emit('Reshape', name, vector([size] + [1] * extra)) if extra > 0 else name

            gamma, bias = map(param, n.input[1:3])
            axes = [2] if group else list(range(2, rank))
        if batch:
            mean, variance = map(param, n.input[3:])
            x = emit('Sub', x, mean)
        else:
            if op != 'RMSNormalization':
                mean = reduce('ReduceMean', x, axes, dst=n.output[1] if layer and len(n.output) > 1 else None)
                x = emit('Sub', x, mean)
            # E[x^2] - E[x]^2 loses the variance for large common offsets.
            variance = reduce('ReduceMean', emit('Mul', x, x), axes)
        eps = lit(a.get('epsilon', 1e-5))
        sigma = emit('Sqrt', emit('Add', variance, eps))
        inv = emit('Reciprocal', sigma, dst=n.output[2] if layer and len(n.output) > 2 else None)
        x = emit('Mul', x, inv)
        if group and version >= 21:
            x = emit('Reshape', x, vector(dims))
        x = emit('Mul', x, gamma, dst=None if bias else y)
        if bias:
            legacy = group and version < 21
            x = emit('Add', x, bias, dst=None if legacy else y)
            if legacy:
                emit('Reshape', x, vector(dims), dst=y)

    def double_sum(x, src, axes, dst):
        import fp64

        reduced = tuple(axes)
        if not reduced:
            return x if src == dst else emit('Reshape', x, vector(dst))
        if max(reduced) - min(reduced) + 1 == len(reduced):
            first, last = min(reduced), max(reduced) + 1
            outer = math.prod(src[:first])
            k = math.prod(src[first:last])
            inner = math.prod(src[last:])
            cur = src
        else:
            kept = tuple(i for i in range(len(src)) if i not in reduced)
            order = kept + reduced
            x = emit('Transpose', x, perm=list(order))
            cur = tuple(src[i] for i in order)
            outer = math.prod(src[i] for i in kept)
            k = math.prod(src[i] for i in reduced)
            inner = 1
        if k == 1:
            return x if cur == dst else emit('Reshape', x, vector(dst))
        flat, axis = (outer, k, inner), 1
        if cur != flat:
            x = emit('Reshape', x, vector(flat))
        carry = None
        length = k
        while length > 1:
            if length & 1:
                tail = emit('Slice', x, vector([length - 1]), vector([length]), vector([axis]))
                carry = tail if carry is None else fp64.arithmetic('Add', carry, tail, emit, lit)
            half = length // 2
            lo = emit('Slice', x, vector([0]), vector([half]), vector([axis]))
            hi = emit('Slice', x, vector([half]), vector([2 * half]), vector([axis]))
            x = fp64.arithmetic('Add', lo, hi, emit, lit)
            length = half
        if carry is not None:
            x = fp64.arithmetic('Add', x, carry, emit, lit)
        return x if (outer, 1, inner) == dst else emit('Reshape', x, vector(dst))

    def product(n, attrs):
        from numpy import broadcast_shapes

        # Use the same contraction for dot products, matrix products, batched
        # GEMM and Einstein notation. Axis names are local to this equation.
        args = list(n.input[:2] if n.op_type == 'Gemm' else n.input)
        if not all(x in values and values[x].HasField('shape') for x in args):
            result.append(n)  # Shape folding can resolve these before dispatch.
            return
        is_double = values[args[0]].elem_type == T.DOUBLE
        if is_double:
            if (version < 26 or any(values[x].elem_type != T.DOUBLE for x in (*n.input, n.output[0]) if x)):
                raise ValueError(f'{n.op_type} DOUBLE lowering requires opset 26 and matching DOUBLE ports')
            import fp64
        dims = [tuple(d.dim_value for d in values[x].shape.dim) for x in args]
        if any(any(d <= 0 for d in s) for s in dims):
            raise ValueError(f'{n.op_type} needs known, nonempty dimensions')
        if n.op_type == 'Gemm' and len(n.input) > 2 and n.input[2]:
            bias = values[n.input[2]]
            out = tuple(d.dim_value for d in values[n.output[0]].shape.dim)
            add = tuple(d.dim_value for d in bias.shape.dim)
            if not bias.HasField('shape') or broadcast_shapes(add, out) != out:
                raise ValueError('Gemm bias must broadcast to the product shape')
        if not is_double and n.op_type == 'MatMul' and min(map(len, dims)) >= 2 and args[0] not in constants:
            a, b = (s[:-2] for s in dims)
            batch = math.prod(broadcast_shapes(a, b))
            if all(math.prod(s) in (1, batch) for s in (a, b)):
                result.append(n)
                return
        if n.op_type == 'Einsum':
            labels, target = equation(attrs['equation'].decode('ascii'), dims)
        else:
            labels, target = matrices(dims, attrs)

        def reshape(x, old, new):
            return x if old == new else emit('Reshape', x, vector(new))

        def reorder(x, axes, order):
            if axes != order:
                return emit('Transpose', x, perm=[axes.index(i) for i in order])
            return x

        # Reuse an embedded right table by swapping sides and restoring
        # output order. Constant transposes fold before device dispatch.
        if len(args) == 2 and args[0] in constants and args[1] not in constants:
            args.reverse()
            labels.reverse()
            dims.reverse()
        extents = {}
        for axes, sizes in zip(labels, dims):
            for i, d in zip(axes, sizes, strict=True):
                if i in extents and d != extents[i] and min(d, extents[i]) != 1:
                    raise ValueError('incompatible contraction dimensions')
                extents[i] = max(extents.get(i, 1), d)

        def sizes(axes):
            return tuple(extents[i] for i in axes)

        def matrix_shape(batches, rows, cols):
            leading = (math.prod(sizes(batches)),) if batches else ()
            return leading + (math.prod(sizes(rows)), math.prod(sizes(cols)))

        def pack(x, axes, batches, rows, cols):
            order = batches + rows + cols
            return reshape(reorder(x, axes, order), sizes(order), matrix_shape(batches, rows, cols))

        ports = []
        for x, axes, shape in zip(args, labels, dims):
            local = dict(zip(axes, shape))
            if len(local) != len(axes):
                # Group equal labels and flatten each group. The diagonal
                # spans the first and last element in d-1 equal steps.
                if any(local[i] != d for i, d in zip(axes, shape)):
                    raise ValueError('Einsum diagonal dimensions must agree')
                order = tuple(j for i in local for j, a in enumerate(axes) if a == i)
                x = reorder(x, tuple(range(len(axes))), order)
                flat = tuple(d ** axes.count(i) for i, d in local.items())
                x = reshape(x, shape, flat)
                axes, shape = tuple(local), tuple(local.values())
                if flat != shape:
                    steps = [(n - 1) // (d - 1) if d > 1 else 1 for n, d in zip(flat, shape)]
                    x = emit('Slice', x, vector([0] * len(flat)), vector(flat), '', vector(steps))
            # Singleton axes contribute no address term. Drop broadcast
            # singletons so one-sided batch axes become rows or columns.
            axes = tuple(i for i, d in zip(axes, shape) if d == extents[i])
            ports.append((reshape(x, shape, sizes(axes)), axes))
        while ports:
            z, left = ports.pop(0)
            needed = set(target).union(*(a for _, a in ports[1:]))

            def reduce_unused(x, axes, other):
                unused = [j for j, i in enumerate(axes) if i not in needed and i not in other]
                kept = tuple(i for j, i in enumerate(axes) if j not in unused)
                if unused:
                    if is_double:
                        x = double_sum(x, sizes(axes), unused, sizes(kept))
                    else:
                        x = reduce('ReduceSum', x, unused, keep=0)
                return x, kept

            z, left = reduce_unused(z, left, ports[0][1] if ports else ())
            if not ports:
                break
            w, right = reduce_unused(*ports.pop(0), left)
            common = tuple(i for i in left if i in right)
            batch = tuple(i for i in common if i in needed)
            inner = tuple(i for i in common if i not in needed)
            rows = tuple(i for i in left if i not in right)
            cols = tuple(i for i in right if i not in left)
            z = pack(z, left, batch, rows, inner)
            w = pack(w, right, batch, inner, cols)
            order = batch + rows + cols
            flat = matrix_shape(batch, rows, cols)
            if is_double:
                prefix = (math.prod(sizes(batch)),) if batch else ()
                m_size, k_size, n_size = math.prod(sizes(rows)), math.prod(sizes(inner)), math.prod(sizes(cols))
                prod_shape = prefix + (m_size, k_size, n_size)
                if math.prod(prod_shape) * 8 >= 2**32:
                    raise ValueError('DOUBLE contraction exceeds device addressing')
                z_exp = reshape(z, prefix + (m_size, k_size), prefix + (m_size, k_size, 1))
                w_exp = reshape(w, prefix + (k_size, n_size), prefix + (1, k_size, n_size))
                prod = fp64.arithmetic('Mul', z_exp, w_exp, emit, lit)
                z = double_sum(prod, prod_shape, [len(prefix) + 1], sizes(order))
            else:
                z = reshape(emit('MatMul', z, w), flat, sizes(order))
            ports.insert(0, (z, order))
        z = reorder(z, left, target)
        if attrs.get('alpha', 1) != 1:
            if is_double:
                z = fp64.arithmetic('Mul', z, lit(float(attrs['alpha']), T.DOUBLE), emit, lit)
            else:
                z = emit('Mul', z, lit(attrs['alpha']))
        if n.op_type == 'Gemm' and len(n.input) > 2 and n.input[2] and attrs.get('beta', 1) != 0:
            c = n.input[2]
            if attrs.get('beta', 1) != 1:
                if is_double:
                    c = fp64.arithmetic('Mul', c, lit(float(attrs['beta']), T.DOUBLE), emit, lit)
                else:
                    c = emit('Mul', c, lit(attrs['beta']))
            if is_double:
                z = fp64.arithmetic('Add', z, c, emit, lit)
            else:
                z = emit('Add', z, c)
        if z in args:
            emit('Identity', z, dst=n.output[0])
        else:
            result[-1].output[0] = n.output[0]

    def round_even(x, dst=None):
        # Binary32 spacing is one on [2^23, 2^24). The add rounds once,
        # ties to even, and subtracting the offset is exact.
        mag = emit('Abs', x)
        offset = lit(2**23)
        rounded = emit('Sub', emit('Add', mag, offset), offset)
        signed = emit('Where', emit('Less', x, lit(0)), emit('Neg', rounded), rounded)
        return emit('Where', emit('Less', mag, offset), signed, x, dst=dst)

    def encode(q, zero, code, y):
        import numpy as np

        # Both callers round first. Odd zero points change the parity at ties.
        if zero:
            q = emit('Add', q, zero)
        if code in numeric.INTEGER:
            bits, signed = numeric.INTEGER[code]
            bound = 1 << (bits - signed)
            q = emit('Min', emit('Max', q, lit(-bound if signed else 0)), lit(bound - 1))
            numeric.integer(emit('Cast', q, to=T.INT32), code, True, emit, lit)
            result[-1].output[0] = y
            return
        limits = np.iinfo(helper.tensor_dtype_to_np_dtype(code))
        q = emit('Min', emit('Max', q, lit(limits.min)), lit(limits.max))
        emit('Cast', q, to=code, dst=y)

    def quotient(x, scale):
        # The last bit of the quotient decides which code a tie rounds to.
        q = emit('Div', x, scale)
        result[-1].metadata_props.add(key='sunstone.rounding', value='nearest')
        return q

    def scatter_mean(n, attrs):
        op = n.op_type
        data, indices, updates = n.input
        y = n.output[0]
        dtype = values[data].elem_type
        if version < 29 or dtype not in (T.FLOAT, T.INT32, T.UINT32, T.INT64, T.UINT64):
            raise ValueError(f'unsupported {op} mean type or opset')

        def extents(v):
            t = values[v]
            if not t.HasField('shape') or any(not d.HasField('dim_value') or d.dim_value <= 0 for d in t.shape.dim):
                raise ValueError(f'{op} requires static nonempty extents')
            return tuple(d.dim_value for d in t.shape.dim)

        src, idx, upd, out = extents(data), extents(indices), extents(updates), extents(y)
        if not src or not idx or out != src:
            raise ValueError(f'incompatible {op} shapes')
        scatter_attrs = {}
        if op == 'ScatterElements':
            axis = attrs.get('axis', 0)
            if (len(src) != len(idx) or upd != idx or not -len(src) <= axis < len(src)
                    or any(i != axis % len(src) and s > d for i, (s, d) in enumerate(zip(idx, src)))):
                raise ValueError('incompatible ScatterElements axis, rank or update shape')
            scatter_attrs['axis'] = axis % len(src)
            count_shape, ones_shape, broadcast_shape = src, idx, src
        else:
            depth = idx[-1]
            if depth > len(src) or upd != idx[:-1] + src[depth:]:
                raise ValueError('incompatible ScatterND tuple or update shape')
            # Every element inside an updated slice receives the same hit count.
            count_shape = src[:depth]
            ones_shape = idx[:-1]
            broadcast_shape = src[:depth] + (1,) * (len(src) - depth)

        def fill(value, kind, dims):
            scalar = lit(value, kind)
            return emit('Expand', scalar, vector(dims)) if dims else scalar

        def scatter(x, u):
            return emit(op, x, indices, u, reduction='add', **scatter_attrs)

        hits = scatter(fill(1, T.UINT32, count_shape), fill(1, T.UINT32, ones_shape))
        if count_shape != broadcast_shape:
            hits = emit('Reshape', hits, vector(broadcast_shape))
        if dtype == T.FLOAT:
            total = scatter(data, updates)
            mean = quotient(total, emit('Cast', hits, to=T.FLOAT))
            emit('Where', emit('IsNaN', total), total, mean, dst=y)
            return

        # Shifting every signed value by the same bias shifts its mean by
        # that bias, including for negative means rounded toward -infinity.
        bits = 64 if dtype in (T.INT64, T.UINT64) else 32
        unsigned = T.UINT64 if bits == 64 else T.UINT32
        sign = lit(1 << (bits - 1), unsigned)

        def biased(x):
            if dtype == unsigned:
                return x
            return emit('BitwiseXor', emit('BitCast', x, to=unsigned), sign)

        # Sum unsigned digits in the existing 32-bit scatter shader. Choose
        # the largest radix for which even all updates to one cell fit.
        bound = 1 + (idx[axis] if op == 'ScatterElements' else math.prod(ones_shape))
        digit = (((1 << 32) - 1) // bound + 1).bit_length() - 1
        if not digit:
            raise ValueError('scatter indices exceed device addressing')
        denom = emit('Cast', hits, to=T.UINT64)
        data, updates = biased(data), biased(updates)
        q = rem = None
        for shift in reversed(range(0, bits, digit)):
            def part(x):
                if shift:
                    x = emit('BitShift', x, lit(shift, unsigned), direction='RIGHT')
                x = emit('BitwiseAnd', x, lit((1 << digit) - 1, unsigned))
                return emit('Cast', x, to=T.UINT32) if bits == 64 else x

            def append(hi, lo):
                if hi is None:
                    return lo
                return emit('Add', emit('BitShift', hi, lit(digit, T.UINT64), direction='LEFT'), lo)

            # Long division. The sum of the low digits can carry into q.
            value = append(rem, emit('Cast', scatter(part(data), part(updates)), to=T.UINT64))
            chunk = emit('Div', value, denom)
            q = append(q, chunk)
            if shift:
                rem = emit('Sub', value, emit('Mul', chunk, denom))
        if bits == 32:
            q = emit('Cast', q, to=T.UINT32)
        if dtype != unsigned:
            emit('BitCast', emit('BitwiseXor', q, sign), to=dtype)
        result[-1].output[0] = y

    def quantized_product(n):
        import numpy as np

        conv = n.op_type in ('ConvInteger', 'QLinearConv')
        scaled = n.op_type in ('QLinearMatMul', 'QLinearConv')
        y = n.output[0]
        if scaled:
            a, sa, za, b, sb, zb, sy, zy = n.input[:8]
            scale_type = values[sa].elem_type
            if (scale_type not in (T.FLOAT, T.FLOAT16, T.BFLOAT16)
                    or any(values[s].elem_type != scale_type for s in (sb, sy))):
                raise ValueError(f'{n.op_type} requires matching FP32, FP16 or BF16 scales')
            if conv:
                from conv_onnx import packed_conv
                shape = values[a].shape.dim
                if (len(shape) == 4 and shape[0].dim_value == 1 and a not in constants
                        and scale_type == T.FLOAT
                        and values[a].elem_type == values[b].elem_type == values[y].elem_type
                        and all(not x or x in constants for x in n.input[1:])
                        and all(list(constants[s].dims) == list(constants[z].dims)
                                for s, z in ((sa, za), (sb, zb), (sy, zy)))
                        and packed_conv(n, constants, values[a])):
                    result.append(n)
                    return
                if any(p.key == 'sunstone.rounding' for p in n.metadata_props):
                    raise ValueError('runtime convolution requires standard ONNX rounding')
        else:
            a, b, za, zb = list(n.input) + [''] * (4 - len(n.input))
        if any(values[x].elem_type not in (T.INT8, T.UINT8) for x in ([a, b, y] if scaled else [a, b])):
            raise ValueError(f'{n.op_type} requires signed or unsigned byte codes')

        def dims(x):
            t = values[x]
            if not t.HasField('shape') or any(d.dim_value <= 0 for d in t.shape.dim):
                raise ValueError(f'{n.op_type} needs known, nonempty dimensions')
            return tuple(d.dim_value for d in t.shape.dim)

        def convert(x, dtype, shape):
            if x in constants:
                data = coefficient(x).astype(helper.tensor_dtype_to_np_dtype(dtype)).reshape(shape)
                if scaled and x in (sa, sb, sy) and (not np.isfinite(data).all() or (data < np.finfo(np.float32).tiny).any()):
                    raise ValueError('expected positive normal scales')
                name = fresh()
                g.initializer.append(numpy_helper.from_array(data, name))
                constants[name] = g.initializer[-1]
                return name
            v = x if values[x].elem_type == dtype else emit('Cast', x, to=dtype)
            return v if dims(x) == shape else emit('Reshape', v, vector(shape))

        def parameter(x, z, left):
            if not z or math.prod(dims(z)) == 1:
                return ()
            shape = dims(x)
            if conv:
                if left or dims(z) != shape[:1]:
                    raise ValueError('expected scalar input and scalar or per-filter weight zero points')
                return shape[:1] + (1,) * (len(shape) - 1)
            if len(shape) < 2:
                raise ValueError('a vector product requires a scalar zero point')
            axis = -2 if left else -1
            expected = shape[:-2] + ((shape[-2], 1) if left else (1, shape[-1]))
            if dims(z) not in ((shape[axis],), expected):
                raise ValueError('expected a scalar, per-row or per-column zero point')
            return expected if len(dims(z)) > 1 else expected[-2:]

        def center(x, z, shape):
            if x in constants and z in constants:
                data = coefficient(x).astype(np.int32) - coefficient(z).astype(np.int32).reshape(shape)
                v = fresh()
                g.initializer.append(numpy_helper.from_array(data, v))
                constants[v] = g.initializer[-1]
            else:
                v = convert(x, T.INT32, dims(x))
                if z:
                    v = emit('Sub', v, convert(z, T.INT32, shape))
            values[v] = helper.make_tensor_type_proto(T.INT32, dims(x)).tensor_type
            return v

        rows, cols = parameter(a, za, True), parameter(b, zb, False)
        operands = [center(a, za, rows), center(b, zb, cols)]
        total = fresh() if scaled else y
        if conv:
            from windows import window
            if len(n.input) == 9 and n.input[8]:
                operands.append(n.input[8])
            values[total] = helper.make_tensor_type_proto(T.INT32, dims(y)).tensor_type
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            node = helper.make_node('Conv', operands, [total])
            window(node, attrs, values, emit, vector, lit, reduce, constants)
        else:
            product(helper.make_node('MatMul', operands, [total]), {})
        if not scaled:
            return

        # The integer accumulation ends here. Broadcast the gain in output order.
        def scalar_or_same(s, z):
            ds, dz = dims(s), dims(z)
            return ds == dz or (len(ds) <= 1 and len(dz) <= 1 and math.prod(ds) == math.prod(dz) == 1)

        if any(not scalar_or_same(s, z) for s, z in ((sa, za), (sb, zb), (sy, zy))):
            raise ValueError('expected matching scale and zero point shapes')
        if conv:
            if math.prod(dims(sy)) != 1:
                raise ValueError('expected scalar convolution output scale')
            # Filter axis zero becomes output axis one.
            cols = cols[:-1]
        if rows and len(dims(b)) == 1:
            rows = rows[:-1]
        if cols and len(dims(a)) == 1:
            cols = cols[:-2] + cols[-1:]
        out = dims(sy) if math.prod(dims(sy)) > 1 else ()

        # Round each gain operation to the declared scale type.
        def precision(v):
            dtype = values[sa].elem_type
            return v if dtype == T.FLOAT else emit('Cast', emit('Cast', v, to=dtype), to=T.FLOAT)

        gain = precision(emit('Mul', convert(sa, T.FLOAT, rows), convert(sb, T.FLOAT, cols)))
        gain = precision(quotient(gain, convert(sy, T.FLOAT, out)))
        cast = emit('Cast', total, to=T.FLOAT)
        scale_casts[cast] = total
        q = emit('Mul', cast, gain)
        encode(q, convert(zy, T.FLOAT, out), values[y].elem_type, y)

    def coefficient(x):
        t = constants[x]
        if t.data_location or t.external_data or t.HasField('segment'):
            raise ValueError('expected inline constants')
        return numpy_helper.to_array(t)

    views = {n.output[0]: n.input[0] for n in g.node
             if n.op_type in ('Identity', 'Flatten', 'Squeeze', 'Unsqueeze', 'Reshape')}
    public = {v.name for v in g.input}

    def require_count(x, count, limit, step=False):
        # Pure views preserve both the count and the order of selected values.
        while x in views:
            x = views[x]
        if x not in public:
            raise ValueError('cannot check a data-dependent length on an internal tensor')
        t = values[x]
        floating = t.elem_type in (T.FLOAT, T.DOUBLE, T.FLOAT16, T.BFLOAT16)
        check = dict(elements=math.prod(d.dim_value for d in t.shape.dim), floating=floating,
                     count=count, limit=limit)
        if step and floating:
            check['step'] = T.DataType.Name(t.elem_type)
        if x in counts and counts[x]['count'] != count:
            raise ValueError(f'inconsistent nonzero counts for {x!r}')
        if x in counts:
            check['limit'] = min(limit, counts[x]['limit'])
            check = counts[x] | check
        counts[x] = check

    def indexing(n, a):
        op, x, y = n.op_type, n.input[0], n.output[0]

        def shape(v):
            if v not in values or not values[v].HasField('shape'):
                raise ValueError(f'{op} requires known shapes')
            dims = [d.dim_value for d in values[v].shape.dim]
            if any(d <= 0 for d in dims) or len(dims) > 6:
                raise ValueError(f'{op} requires nonempty device tensors')
            return dims

        def ramp(size, dtype, target, axis=0):
            # Keep vectors up to the 16-bit image row limit as packed
            # constants. Above that, build 0..size-1 on device with an
            # exclusive scan of ones so host memory stays O(1) in size.
            if size <= 65535:
                row = vector(range(size), dtype)
                return row if target == [size] else emit('Reshape', row, vector(target))
            if version < 11:
                raise ValueError('coordinate ramp above 65535 requires opset 11 or later')
            ones = emit('Expand', vector([1], dtype), vector(target))
            return emit('CumSum', ones, lit(axis, T.INT32), exclusive=1)

        def coordinates(dims, axis, dtype=T.INT64):
            # Keep at most one coordinate row in the model and broadcast on
            # the device so neither folding nor coefficient packing builds a
            # dense grid.
            size = dims[axis]
            width = helper.tensor_dtype_to_np_dtype(dtype).itemsize
            total = math.prod(dims)
            if total * width >= 2**32:
                raise ValueError('index grid exceeds the tensor address limit')
            if total == size:
                return ramp(size, dtype, dims, axis)
            row = ramp(size, dtype, [size] + [1] * (len(dims) - axis - 1))
            return emit('Expand', row, vector(dims))

        dims = shape(x)
        arg = n.input[1] if len(n.input) > 1 else ''
        if op == 'Hardmax':
            if version < 9:
                raise ValueError('Hardmax requires opset 9 or later')
            rank = len(dims)
            if not rank or shape(y) != dims:
                raise ValueError('Hardmax requires matching nonempty static shapes')
            dtype = values[x].elem_type
            if dtype != T.FLOAT or values[y].elem_type != dtype:
                raise ValueError('Hardmax requires FP32, FP16 or BF16 tensors')
            axis = a.get('axis', -1 if version >= 13 else 1)
            if not (-rank if version >= 11 else 0) <= axis < rank:
                raise ValueError('invalid Hardmax axis')
            axis %= rank
            flatten = version < 13 and axis + 1 < rank
            work_dims = [math.prod(dims[:axis]), math.prod(dims[axis:])] if flatten else dims
            work_axis = 1 if flatten else axis
            size = work_dims[work_axis]
            total = math.prod(work_dims)
            if total * 4 >= 2**32 or (total // size) * 8 >= 2**32:
                raise ValueError('Hardmax exceeds the tensor address limit')
            src = emit('Reshape', x, vector(work_dims)) if flatten else x
            index = emit('Cast', emit('ArgMax', src, axis=work_axis, keepdims=1), to=T.INT32)
            inner = math.prod(work_dims[work_axis + 1:])
            outer = total // (size * inner)
            # Compare against one packed row when the expression can broadcast it.
            if size == 1 or (size <= 65535 and (total == size or (inner == 1 and outer <= 65535))):
                coords = ramp(size, T.INT32, [size] + [1] * (len(work_dims) - work_axis - 1))
            else:
                coords = coordinates(work_dims, work_axis, T.INT32)
            mask = emit('Equal', index, coords)
            if flatten:
                emit('Reshape', emit('Cast', mask, to=dtype), vector(dims), dst=y)
            else:
                emit('Cast', mask, to=dtype, dst=y)
            return
        if op == 'Range':
            # Limit determines only the length. Start and delta still
            # determine every sample of the declared output.
            target = shape(y)
            if len(target) != 1 or any(shape(v) for v in n.input):
                raise ValueError('Range requires scalars and a fixed output length')
            step = n.input[2]
            if step in constants:
                delta = coefficient(step).item()
                if not delta or not math.isfinite(delta):
                    raise ValueError('Range delta must be finite and nonzero')
                if all(v in constants for v in n.input):
                    start, limit = (coefficient(v).item() for v in n.input[:2])
                    if isinstance(delta, int):
                        length = -((start - limit) // delta)
                    else:
                        import numpy as np
                        length = math.ceil(float((np.float32(limit) - np.float32(start)) / np.float32(delta)))
                    if length != target[0]:
                        raise ValueError('Range constants disagree with result length')
            else:
                require_count(step, 1, 1, step=True)
            axis = lit(0, T.INT32)
            dtype = values[x].elem_type
            if dtype == T.FLOAT and a.get('stash_type', T.FLOAT) == T.FLOAT:
                # Avoid accumulation error in a floating progression.
                ones = emit('Expand', vector([1], T.INT32), vector(target))
                j = emit('CumSum', ones, axis, exclusive=1)
                offsets = emit('Mul', emit('Cast', j, to=T.FLOAT), step)
            elif dtype in (T.INT16, T.INT32, T.INT64):
                if dtype == T.INT16:
                    x, step = emit('Cast', x, to=T.INT32), emit('Cast', step, to=T.INT32)
                offsets = emit('CumSum', emit('Expand', step, vector(target)), axis, exclusive=1)
            else:
                raise ValueError('unsupported Range arithmetic')
            if dtype == T.INT16:
                emit('Cast', emit('Add', x, offsets), to=T.INT16, dst=y)
            else:
                emit('Add', x, offsets, dst=y)
            return
        if op in ('Compress', 'NonZero'):
            # The declared length is the exact true count. TopK breaks
            # ties by input position, preserving the original order.
            if op == 'Compress':
                if 'axis' not in a:
                    dims = [math.prod(dims)]
                    x = emit('Reshape', x, vector(dims))
                axis = a.get('axis', 0)
                if not -len(dims) <= axis < len(dims) or len(shape(arg)) != 1:
                    raise ValueError('invalid Compress axis or condition rank')
                axis %= len(dims)
                mask, length = arg, shape(arg)[0]
                if mask in constants:
                    import numpy as np
                    selected = np.flatnonzero(coefficient(mask))
                    if not selected.size or selected[-1] >= dims[axis]:
                        raise ValueError('expected a nonempty Compress selection within the axis')
                    index = fresh()
                    g.initializer.append(numpy_helper.from_array(selected.astype('int64', copy=False), index))
                    emit('Gather', x, index, axis=axis, dst=y)
                    return
                dst = shape(y)
                if len(dst) != len(dims) or dst[:axis] + dst[axis+1:] != dims[:axis] + dims[axis+1:]:
                    raise ValueError('Compress changed a non-selected dimension')
                count = dst[axis]
                length = min(length, dims[axis])
            else:
                if x in constants:
                    import numpy as np
                    coords = np.asarray(np.nonzero(coefficient(x)), dtype=np.int64)
                    if not coords.size:
                        raise ValueError('expected nonempty NonZero coordinates')
                    g.initializer.append(numpy_helper.from_array(coords, y))
                    return
                dst = shape(y)
                if len(dst) != 2 or dst[0] != len(dims):
                    raise ValueError('NonZero needs one row per input dimension')
                count, length = dst[1], math.prod(dims)
                mask = x if values[x].elem_type == T.BOOL else emit('Cast', x, to=T.BOOL)
            if count > length:
                raise ValueError(f'{op} result exceeds the number of positions')
            require_count(arg if op == 'Compress' else x, count, length)
            scores = emit('Cast', mask, to=T.FLOAT)
            if op == 'NonZero' and len(dims) != 1:
                scores = emit('Reshape', scores, vector([length]))
            index = fresh()
            args = [scores, vector([count])] if version >= 10 else [scores]
            result.append(helper.make_node('TopK', args, [fresh(), index], **({'k': count} if version < 10 else {})))
            if op == 'Compress':
                emit('Gather', x, index, axis=axis, dst=y)
                return
            # Unravel just the selected flat positions, from the last axis.
            rows = []
            for size in reversed(dims[1:]):
                rows.append(emit('Mod', index, vector([size])))
                index = emit('Div', index, vector([size]))
            flat = emit('Concat', index, *reversed(rows), axis=0) if rows else index
            emit('Reshape', flat, vector(dst), dst=y)
            return
        if op in ('Tile', 'OneHot'):
            if arg not in constants:
                raise ValueError(f'{op} requires a fixed shape parameter')
            param = coefficient(arg)
        if op == 'Tile':
            if param.shape != (len(dims),) or param.dtype.kind != 'i' or (param <= 0).any():
                raise ValueError('expected a positive Tile repeat count per axis')
            width = helper.tensor_dtype_to_np_dtype(values[x].elem_type).itemsize
            # Repeat whole contiguous suffixes, starting with the smallest.
            for axis in reversed(range(len(dims))):
                copies = int(param[axis])
                if copies == 1:
                    continue
                outer, inner = math.prod(dims[:axis]), math.prod(dims[axis:])
                if outer * copies * inner * width >= 2**32:
                    raise ValueError('Tile result exceeds the address limit')
                view = emit('Reshape', x, vector([outer, 1, inner]))
                x = emit('Expand', view, vector([outer, copies, inner]))
                dims[axis] *= copies
            emit('Reshape', x, vector(dims), dst=y)
            return
        if op == 'OneHot':
            axis, rank = a.get('axis', -1), len(dims)+1
            pair = n.input[2]
            raw = param.item() if param.shape in ((), (1,)) else None
            if (rank > 6 or not -rank <= axis < rank or shape(pair) != [2]
                    or raw is None or param.dtype.kind not in 'iuf'
                    or not math.isfinite(raw) or not 1 <= raw < 2**31):
                raise ValueError('invalid OneHot axis, depth or values')
            axis %= rank
            depth = int(raw)
            dtype = values[x].elem_type
            # Compare wide unsigned indices at their original width.
            # Narrowing could turn an invalid index into a real class.
            if dtype not in (T.INT64, T.INT32, T.UINT64, T.UINT32):
                if dtype == T.DOUBLE:
                    invalid = numeric.double('IsNaN', [x], {}, emit, lit)
                    x = numeric.cast(x, dtype, T.INT32, {}, emit, lit)
                else:
                    if dtype == T.FLOAT16:
                        x = emit('Cast', x, to=T.FLOAT)
                    invalid = emit('IsNaN', x) if dtype in (T.FLOAT, T.FLOAT16) else None
                    x = emit('Cast', x, to=T.INT32)
                dtype = T.INT32
                if invalid:
                    x = emit('Where', invalid, vector([depth], dtype), x)
            if version >= 11 and dtype in (T.INT32, T.INT64):
                negative = emit('Less', x, vector([0], dtype))
                x = emit('Add', x, emit('Where', negative, vector([depth], dtype), vector([0], dtype)))
            dims.insert(axis, 1)
            x = emit('Reshape', x, vector(dims))
            dims[axis] = depth
            out_width = helper.tensor_dtype_to_np_dtype(values[pair].elem_type).itemsize
            if math.prod(dims) * out_width >= 2**32:
                raise ValueError('OneHot output exceeds the tensor address limit')
            # A trailing class vector can be read as one repeated row.
            # Keep other axes on device to avoid a dense constant grid.
            if axis == rank - 1 and depth <= 65535 and math.prod(dims[:-1]) <= 65535:
                classes = ramp(depth, dtype, [depth])
            else:
                classes = coordinates(dims, axis, dtype)
            mask = emit('Equal', x, classes)

            def entry(i):
                if version < 10:
                    return emit('Slice', pair, starts=[i], ends=[i+1])
                return emit('Slice', pair, vector([i]), vector([i+1]))

            emit('Where', mask, entry(1), entry(0), dst=y)
            return
        if len(dims) < 2:
            raise ValueError(f'{op} requires rank two or higher')
        if op == 'TensorScatter':
            if version < 24:
                raise ValueError('TensorScatter requires opset 24 or later')
            if len(n.input) not in (2, 3) or not n.input[1] or len(n.output) != 1:
                raise ValueError('TensorScatter requires past_cache, update and optional write_indices')
            if set(a) - {'axis', 'mode'}:
                raise ValueError('unsupported TensorScatter attribute')
            mode = a.get('mode', b'linear')
            if mode not in (b'linear', b'circular'):
                raise ValueError('TensorScatter mode must be linear or circular')
            rank = len(dims)
            axis = a.get('axis', -2)
            if not -rank <= axis < rank:
                raise ValueError('invalid TensorScatter axis')
            axis %= rank
            if axis == 0:
                raise ValueError('TensorScatter axis cannot be the batch axis')
            update = n.input[1]
            u_dims = shape(update)
            dtype = values[x].elem_type
            if (dtype not in (T.FLOAT, T.INT32, T.UINT32)
                    or values[update].elem_type != dtype or values[y].elem_type != dtype):
                raise ValueError('TensorScatter requires matching FP32, FP16, BF16, INT32 or UINT32 tensors')
            if (len(u_dims) != rank or shape(y) != dims
                    or any(d != u for i, (d, u) in enumerate(zip(dims, u_dims)) if i != axis)
                    or u_dims[axis] > dims[axis]):
                raise ValueError('incompatible TensorScatter cache, update or output shape')
            batch, capacity, steps = dims[0], dims[axis], u_dims[axis]
            if max(math.prod(dims) * 4, batch * steps * (8 if batch == 1 else 16)) >= 2**32:
                raise ValueError('TensorScatter cache or indices exceed the tensor address limit')
            offsets = n.input[2] if len(n.input) > 2 else ''
            grid = [batch, steps]
            if offsets:
                if shape(offsets) != [batch] or values[offsets].elem_type != T.INT64:
                    raise ValueError('TensorScatter write_indices must be INT64 of length batch')
                if mode == b'circular':
                    # Reduce before adding the ramp to avoid INT64 overflow.
                    offsets = emit('Mod', offsets, lit(capacity, T.INT64))
                pos = emit('Reshape', offsets, vector([batch, 1]))
                if steps > 1:
                    pos = emit('Add', pos, ramp(steps, T.INT64, [1, steps], 1))
                    if mode == b'circular':
                        cap = lit(capacity, T.INT64)
                        pos = emit('Where', emit('GreaterOrEqual', pos, cap), emit('Sub', pos, cap), pos)
            else:
                pos = coordinates(grid, 1)

            # One index tuple per updated cache row. ScatterND copies the
            # entire remaining suffix. A single batch needs no batch index.
            index = emit('Reshape', pos, vector([steps, 1] if batch == 1 else grid + [1]))
            if batch > 1:
                batches = emit('Reshape', coordinates(grid, 0), vector(grid + [1]))
                index = emit('Concat', batches, index, axis=2)
            perm = [0, axis, *range(1, axis), *range(axis + 1, rank)]
            if axis != 1:
                x = emit('Transpose', x, perm=perm)
                update = emit('Transpose', update, perm=perm)
            layout = [dims[i] for i in perm]
            prefix = [batch] if batch > 1 else []
            tail = [math.prod(layout[2:])] if rank > 2 else []
            if batch == 1 or rank > 3:
                x = emit('Reshape', x, vector(prefix + [capacity] + tail))
                update = emit('Reshape', update, vector(prefix + [steps] + tail))
            z = emit('ScatterND', x, index, update)
            if batch == 1 or rank > 3:
                z = emit('Reshape', z, vector(layout))
            if axis != 1:
                emit('Transpose', z, perm=sorted(range(rank), key=perm.__getitem__))
            result[-1].output[0] = y
            return
        if op == 'EyeLike':
            if len(dims) != 2:
                raise ValueError('EyeLike requires a matrix')
            diagonal = emit('Sub', coordinates(dims, 1), coordinates(dims, 0))
            mask = emit('Equal', diagonal, vector([a.get('k', 0)]))
            emit('Cast', mask, to=values[y].elem_type, dst=y)
            return
        if op == 'Trilu':
            upper = a.get('upper', 1)
            if upper not in (0, 1) or (arg and shape(arg)):
                raise ValueError('expected a scalar diagonal and a boolean Trilu flag')
            matrix = dims[-2:]
            diagonal = emit('Sub', coordinates(matrix, 1), coordinates(matrix, 0))
            keep = emit('GreaterOrEqual' if upper else 'LessOrEqual', diagonal, arg or vector([0]))
            emit('Where', keep, x, vector([0], values[x].elem_type), dst=y)
            return
        time, batch = a.get('time_axis', 0), a.get('batch_axis', 1)
        if version < 12 or {time, batch} != {0, 1} or shape(arg) != [dims[batch]]:
            raise ValueError('ReverseSequence needs opset 12 or later, distinct leading axes and one length per batch')
        b, t = dims[batch], dims[time]
        if arg in constants:
            lengths = coefficient(arg)
            if (lengths < 0).any() or (lengths > t).any():
                raise ValueError('invalid ReverseSequence length')
        # One index per frame, even when each frame is a multidimensional tensor.
        perm = [1, 0, *range(2, len(dims))]
        if time == 0:
            x = emit('Transpose', x, perm=perm)
        lengths = emit('Expand', emit('Reshape', arg, vector([b, 1])), vector([b, t]))
        pos = coordinates([b, t], 1)
        back = emit('Sub', emit('Sub', lengths, vector([1])), pos)
        index = emit('Where', emit('Less', pos, lengths), back, pos)
        index = emit('Reshape', index, vector([b, t, 1]))
        z = emit('GatherND', x, index, batch_dims=1, dst=y if time else None)
        if time == 0:
            emit('Transpose', z, perm=perm, dst=y)

    def quantize(n, a):
        import numpy as np

        x, scale = n.input[:2]
        zero = n.input[2] if len(n.input) > 2 else ''
        y = n.output[0]
        if any(v and v not in values for v in (*n.input, y)):
            raise ValueError(f'{n.op_type} requires inferred tensor types')
        encoding = n.op_type == 'QuantizeLinear'
        floats = (T.FLOAT, T.FLOAT16, T.BFLOAT16)
        code = values[y if encoding else x].elem_type
        scale_type = values[scale].elem_type
        if encoding:
            x_type = values[x].elem_type
            prec = a.get('precision', 0)
            if (code not in (*numeric.CODES, T.UINT8, T.INT8, T.UINT16, T.INT16)
                    or x_type not in floats or scale_type not in floats
                    or prec not in (0, *floats)
                    or a.get('output_dtype', 0) not in (0, code)
                    or a.get('saturate', 1) not in (0, 1)
                    or (zero and values[zero].elem_type != code)):
                raise ValueError('QuantizeLinear requires FP32/FP16/BF16 values and 8/16-bit integer codes')
            if version < 23 and x_type != scale_type:
                raise ValueError('QuantizeLinear requires matching types before opset 23')
            calc = prec or scale_type
        else:
            y_type = values[y].elem_type
            if (code not in (*numeric.CODES, T.UINT8, T.INT8, T.UINT16, T.INT16, T.INT32)
                    or scale_type not in floats or y_type != scale_type
                    or a.get('precision', 0) != 0
                    or (zero and values[zero].elem_type != code)):
                raise ValueError('DequantizeLinear requires 8/16-bit or INT32 codes and matching FP32/FP16/BF16 scale and output')
            calc = scale_type

        def dims(v):
            t = values[v]
            if not t.HasField('shape') or any(d.dim_value <= 0 for d in t.shape.dim):
                raise ValueError(f'{n.op_type} requires static nonempty tensors')
            return [d.dim_value for d in t.shape.dim]

        src, orig_params = dims(x), dims(scale)
        if zero and dims(zero) != orig_params and not (
                dims(zero) in ([], [1]) and orig_params in ([], [1]) and code in numeric.CODES):
            raise ValueError('quantization scale and zero point shapes must agree')
        if code == T.INT32 and zero:
            if zero not in constants or coefficient(zero).any():
                raise ValueError('INT32 DequantizeLinear requires zero offset')
            zero = ''
        axis, block, params = quant_layout(src, orig_params, a, version)
        expand_blocks = bool(block and 1 < params[axis] < src[axis])
        if expand_blocks and math.prod(src) >= 2**30:
            raise ValueError('expanded FP32 quantization tensor exceeds address limit')

        def decode(v):
            if v in constants and code in numeric.CODES:
                name = fresh()
                g.initializer.append(numpy_helper.from_array(coefficient(v).astype('f4'), name))
                return name
            if code in numeric.SMALL:
                return numeric.floating(v, code, T.FLOAT, emit, lit)
            if code in numeric.INTEGER:
                v = numeric.integer(v, code, False, emit, lit)
            return emit('Cast', v, to=T.FLOAT)

        def parameter(v):
            if v in constants:
                data = coefficient(v)
                if v == scale:
                    f32 = data.astype(np.float32, copy=False)
                    if not np.isfinite(f32).all() or (f32 <= 0).any():
                        raise ValueError('expected positive finite quantization scales')
                    if encoding and values[v].elem_type != calc:
                        f32 = f32.astype(helper.tensor_dtype_to_np_dtype(calc)).astype(np.float32, copy=False)
                    if not np.isfinite(f32).all() or (f32 < np.finfo(np.float32).tiny).any():
                        raise ValueError('expected positive normal FP32-representable quantization scales')
                    data = f32
                else:
                    data = data.astype(np.float32, copy=False)
                if expand_blocks:
                    data = data.take(np.arange(src[axis]) // block, axis=axis)
                elif not block:
                    data = data.reshape(params)
                if (v == scale and values[v].elem_type == T.FLOAT and calc == T.FLOAT
                        and data.shape == tuple(constants[v].dims) and not expand_blocks):
                    return v
                name = fresh()
                g.initializer.append(numpy_helper.from_array(data, name))
                return name
            if v == zero:
                v = decode(v)
            else:
                if encoding and values[v].elem_type != calc:
                    v = emit('Cast', v, to=calc)
                if calc != T.FLOAT:
                    v = emit('Cast', v, to=T.FLOAT)
            if expand_blocks:
                batch, cols = math.prod(src[:axis]), math.prod(src[axis+1:])
                if batch * src[axis] <= 65535 and cols <= 65535:
                    return emit('Gather', v, vector([i // block for i in range(src[axis])]), axis=axis)
                blocks = params[axis]
                expanded = blocks * block
                if batch * expanded * cols >= 2**30:
                    raise ValueError('expanded FP32 quantization tensor exceeds address limit')
                v = emit('Reshape', v, vector([batch, blocks, 1, cols]))
                v = emit('Expand', v, vector([batch, blocks, block, cols]))
                if expanded == src[axis]:
                    return emit('Reshape', v, vector(src))
                v = emit('Reshape', v, vector([batch, expanded, cols]))
                v = emit('Slice', v, vector([0]), vector([src[axis]]), vector([1]))
                return emit('Reshape', v, vector(src))
            if not block:
                if not params:
                    return emit('Reshape', v, vector([])) if not src and (orig_params or code in numeric.CODES) else v
                if orig_params != params:
                    return emit('Reshape', v, vector(params))
            return v

        scale = parameter(scale)
        if zero:
            zero = parameter(zero)
        if encoding:
            if x_type != calc:
                x = emit('Cast', x, to=calc)
            if calc != T.FLOAT:
                x = emit('Cast', x, to=T.FLOAT)
            q = quotient(x, scale)
            # FP32 div-rn followed by narrow cast avoids double rounding
            # for both binary16 (2*11+1 <= 24) and bfloat16 (2*8+1 <= 24).
            if calc != T.FLOAT:
                q = emit('Cast', emit('Cast', q, to=calc), to=T.FLOAT)
            if code in numeric.SMALL:
                if zero:
                    q = emit('Add', q, zero)
                numeric.floating(q, T.FLOAT, code, emit, lit, a.get('saturate', 1))
                result[-1].output[0] = y
                return
            if zero and any(t.key == 'sunstone.rounding' and t.value == 'shifted' for t in n.metadata_props):
                q, zero = round_even(emit('Add', q, zero)), None
            elif any(t.key == 'sunstone.rounding' and t.value == 'away' for t in n.metadata_props):
                # LiteRT rounds halfway cases away from zero, before the zero point.
                # Differences above the full code range always saturate.
                mag = emit('Min', emit('Abs', q), lit(2**(8 * np.dtype(helper.tensor_dtype_to_np_dtype(code)).itemsize)))
                base = emit('Floor', mag)
                down = emit('Less', emit('Sub', mag, base), lit(.5))
                rounded = emit('Where', down, base, emit('Add', base, lit(1)))
                q = emit('Where', emit('Less', q, lit(0)), emit('Neg', rounded), rounded)
            else:
                q = round_even(q)
            encode(q, zero, code, y)
        else:
            q = decode(x)
            out = emit('Mul', emit('Sub', q, zero) if zero else q, scale,
                       dst=y if y_type == T.FLOAT else None)
            if y_type != T.FLOAT:
                emit('Cast', out, to=y_type, dst=y)

    def expm1(x, dst=None):
        # Subtracting one loses precision near zero. At |x| < 1/8
        # the relative Taylor remainder is below exp(1/4)/(8^6 * 7!).
        # Restrict the polynomial input since both branches execute.
        original = x
        x = emit('Where', emit('IsNaN', x), lit(1), x)
        near = emit('Less', emit('Abs', x), lit(1/8))
        t = emit('Where', near, x, lit(1))
        p = lit(1/720)
        for k in (120, 24, 6, 2, 1):
            p = emit('Add', lit(1/k), emit('Mul', t, p))
        # A multiply by one would flush a subnormal t.
        small = emit('Where', emit('Equal', p, lit(1)), t, emit('Mul', t, p))
        value = emit('Where', near, small, emit('Sub', emit('Exp', x), lit(1)))
        # Recompute the mask to fit all seven coefficients and the
        # polynomial in ten live registers.
        return emit('Where', emit('IsNaN', original), original, value, dst=dst)

    def log1p(x, dst=None):
        # u is the rounded 1+x. Recover the lost low part of x before
        # taking the logarithm. At u == 1 this returns x exactly.
        u = emit('Add', x, lit(1))
        inc = emit('Sub', u, lit(1))
        correction = emit('Sub', x, inc)
        value = emit('Add', emit('Log', u), emit('Div', correction, u))
        # A selected input retains the sign of zero and any subnormal bits.
        # Floating Equal requires opset 11. Greater also works in opset 9.
        if version >= 11:
            return emit('Where', emit('Equal', u, lit(1)), x, value, dst=dst)
        return emit('Where', emit('Greater', emit('Abs', inc), lit(0)), value, x, dst=dst)

    # Promote an operator as a unit. Comparisons stay boolean and
    # normalization statistics stay FP32. The row shader handles its
    # own Softmax rounding. Half Add, Sub and mask reductions reject -inf.
    wide = {}
    narrow = {x: t.elem_type for x, t in values.items() if t.elem_type in (T.FLOAT16, T.BFLOAT16)}

    def widened(x):
        from copy import copy
        name = fresh()
        values[name] = copy(values[x])
        values[name].elem_type = T.FLOAT
        return name

    def reduction_axes(n, a, rank):
        axes = a.get('axes')
        if len(n.input) > 1 and n.input[1]:
            param = next((v for v in g.initializer if v.name == n.input[1]), None)
            if param is None:
                raise ValueError('expected static reduction axes')
            axes = numpy_helper.to_array(param).tolist()
        if not axes:
            if a.get('noop_with_empty_axes') or not rank:
                return []
            axes = list(range(rank))
        if any(not -rank <= i < rank for i in axes) or len({i % rank for i in axes}) != len(axes):
            raise ValueError(f'invalid {n.op_type} axes')
        return [i % rank for i in axes]

    def integer_reduction(n, dims):
        # Preserve all bits, including ties above the exact FP32 range.
        op, x, y = n.op_type, n.input[0], n.output[0]
        rank = len(dims)
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        keep = attrs.get('keepdims', 1)
        if keep not in (0, 1):
            raise ValueError(f'invalid {op} keepdims')

        def extreme(src, axis):
            val, idx = fresh(), fresh()
            result.append(helper.make_node('TopK', [src, vector([1])], [val, idx],
                                           axis=axis, largest=int(op.endswith('Max'))))
            return val, idx

        if op in ('ArgMax', 'ArgMin'):
            axis = attrs.get('axis', 0)
            last = attrs.get('select_last_index', 0)
            if not -rank <= axis < rank or last not in (0, 1):
                raise ValueError(f'invalid {op} axis or tie mode')
            axis %= rank
            length = dims[axis]
            if last:
                x = emit('Slice', x, vector([length - 1]), vector([-length - 1]), vector([axis]), vector([-1]))
            _, idx = extreme(x, axis)
            if last:
                idx = emit('Sub', lit(length - 1, T.INT64), idx)
            if keep:
                emit('Identity', idx, dst=y)
            else:
                emit('Reshape', idx, vector(dims[:axis] + dims[axis+1:]), dst=y)
            return

        axes = sorted(reduction_axes(n, attrs, rank))
        if not axes:
            emit('Identity', x, dst=y)
            return
        dst = [1 if i in axes else d for i, d in enumerate(dims) if keep or i not in axes]
        if axes[-1] - axes[0] + 1 != len(axes):
            order = [i for i in range(rank) if i not in axes] + axes
            x = emit('Transpose', x, perm=order)
            dims = [dims[i] for i in order]
            axes = list(range(rank - len(axes), rank))
        length = math.prod(dims[i] for i in axes)
        x = emit('Reshape', x, vector([math.prod(dims[:axes[0]]), length, math.prod(dims[axes[-1]+1:])]))
        if op == 'ReduceProd':
            def span(src, lo, hi):
                if version < 10:
                    return emit('Slice', src, starts=[lo], ends=[hi], axes=[1])
                return emit('Slice', src, vector([lo]), vector([hi]), vector([1]))

            # Pair halves and retain each unpaired element exactly once.
            carry = None
            while length > 1:
                if length & 1:
                    tail = span(x, length - 1, length)
                    carry = tail if carry is None else emit('Mul', carry, tail)
                length //= 2
                x = emit('Mul', span(x, 0, length), span(x, length, 2 * length))
            if carry is not None:
                x = emit('Mul', x, carry)
        else:
            x, _ = extreme(x, 1)
        emit('Reshape', x, vector(dst), dst=y)

    def noop_reduction(n):
        if n.op_type not in ('ReduceSum', 'ReduceMean', 'ReduceProd', 'ReduceMax', 'ReduceMin'):
            return False
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if not attrs.get('noop_with_empty_axes'):
            return False
        if len(n.input) > 1 and n.input[1]:
            return n.input[1] in constants and not math.prod(constants[n.input[1]].dims)
        return not attrs.get('axes')

    used = None
    for n in g.node:
        op = n.op_type
        # Only a data movement or explicit conversion may consume raw codes.
        if op not in _VIEWS | {'Gather', 'GatherElements', 'GatherND', 'Where', 'Concat',
                               'Slice', 'Expand', 'Shape', 'Size', 'Cast', 'QuantizeLinear', 'DequantizeLinear',
                               'DepthToSpace', 'SpaceToDepth'}:
            if any(x in values and values[x].elem_type in numeric.CODES for x in (*n.input, *n.output)):
                raise ValueError(f'unsupported arithmetic on narrow codes in {op}')
        if op == 'Dropout':
            # At inference the ratio has no effect. Preserve every input bit,
            # even for a narrow type, and materialize only an observed mask.
            mode = n.input[2] if len(n.input) > 2 else ''
            if mode and (mode not in constants or constants[mode].dims or coefficient(mode).item()):
                raise ValueError('Dropout requires a fixed false training_mode')
            emit('Identity', n.input[0], dst=n.output[0])
            if len(n.output) > 1:
                if used is None:
                    used = {x for node in g.node for x in node.input} | {v.name for v in g.output}
                mask = n.output[1]
                if mask and mask in used:
                    if version < 9:
                        raise ValueError('Dropout mask requires opset 9 or later')
                    value = helper.make_tensor('', values[mask].elem_type, [1], [1])
                    emit('ConstantOfShape', emit('Shape', n.input[0]), value=value, dst=mask)
            continue
        if op in _TAPERS or op == 'MelWeightMatrix':
            from spectral import mel_weight_matrix, window
            tensor = (mel_weight_matrix(n, constants, version)
                      if op == 'MelWeightMatrix' else window(n, constants, version))
            g.initializer.append(tensor)
            constants[n.output[0]] = tensor
            values[n.output[0]] = helper.make_tensor_type_proto(tensor.data_type, tensor.dims).tensor_type
            if tensor.data_type in (T.FLOAT16, T.BFLOAT16):
                narrow[n.output[0]] = tensor.data_type
            continue
        if op == 'MaxPool' and values[n.input[0]].elem_type in (T.UINT8, T.INT8) and n.output[0] not in byte:
            from windows import byte_pool
            x, y = n.input[0], n.output[0]
            dims = tuple(d.dim_value for d in values[x].shape.dim)
            if not byte_pool(n, dims):
                # Every byte is exactly representable in FP32 and max
                # always selects an existing code.
                n.input[0], n.output[0] = widened(x), widened(y)
                emit('Cast', x, to=T.FLOAT, dst=n.input[0])
                result.append(n)
                emit('Cast', n.output[0], to=values[y].elem_type, dst=y)
                continue
        if (n.output[0] in byte or op not in _PROMOTE or op in ('Tile', 'Softmax', 'EyeLike', 'DepthToSpace', 'SpaceToDepth')
                or any(values[x].elem_type == T.DOUBLE for x in (*n.input, *n.output) if x and x in values)
                or (op in _NORMALIZE and any(a.name == 'stash_type' and a.i != T.FLOAT for a in n.attribute))
                or (op in ('Resize', 'Upsample') and narrow.get(n.input[0]) != T.BFLOAT16
                    and all(x not in narrow for x in n.input[1:]))
                or (op in (_BF16_ONLY | {'ReverseSequence'}) and narrow.get(n.input[0]) != T.BFLOAT16)
                or (narrow.get(n.input[0]) == T.FLOAT16 and noop_reduction(n))
                or narrow.keys().isdisjoint(n.input)
                or (op in _HALF and all(narrow.get(x) == T.FLOAT16 for x in n.input)
                    and all(narrow.get(y) == T.FLOAT16 for y in n.output)
                    and len(n.input) == (2 if op in _BINARY else 1))):
            result.append(n)
            continue
        for i, x in enumerate(n.input):
            if x in narrow:
                if x not in wide:
                    wide[x] = widened(x)
                    if x in constants:
                        # Widen each initializer once. Keep the source
                        # for readers that still require its original type.
                        g.initializer.append(numpy_helper.from_array(coefficient(x).astype('f4'), wide[x]))
                        constants[wide[x]] = g.initializer[-1]
                    else:
                        emit('Cast', x, to=T.FLOAT, dst=wide[x])
                        views[wide[x]] = x  # Promotion preserves zero and nonzero values.
                n.input[i] = wide[x]
        result.append(n)
        for i, y in enumerate(n.output):
            if y in narrow:
                n.output[i] = widened(y)
                emit('Cast', n.output[i], to=narrow[y], dst=y)

    nodes, result = result, []
    byte_indices = {n.output[0] for n in nodes if n.op_type == 'Cast' and
                    n.input[0] in values and values[n.input[0]].elem_type in (T.INT8, T.UINT8)}
    for n in nodes:
        op = n.op_type
        if n.output[0] in byte:
            result.append(n)
            continue
        if op in ('Gather', 'GatherElements', 'GatherND') and n.input[0] in values:
            dtype = values[n.input[0]].elem_type
            table = constants.get(n.input[0])
            lookup = (op == 'Gather' and n.input[1] in byte_indices and table is not None
                      and dtype in (T.INT8, T.UINT8)
                      and list(table.dims) == [256])
            if dtype in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL) and not lookup:
                # A byte data port cannot be bound to the word-addressed
                # Gather shader. Preserve every code through an integer lane.
                n.input[0] = emit('Cast', n.input[0], to=T.INT32)
                y, n.output[0] = n.output[0], fresh()
                result.append(n)
                emit('Cast', n.output[0], to=dtype, dst=y)
                continue
        if op == 'TopK' and n.input[0] in values and values[n.input[0]].elem_type in (T.INT8, T.UINT8, T.INT16, T.UINT16):
            dtype = values[n.input[0]].elem_type
            n.input[0] = emit('Cast', n.input[0], to=T.INT32)
            y0 = n.output[0]
            if y0:
                n.output[0] = fresh()
            result.append(n)
            if y0:
                emit('Cast', n.output[0], to=dtype, dst=y0)
            continue
        if op in ('Scatter', 'ScatterElements', 'ScatterND') and n.input[0] in values:
            dtype = values[n.input[0]].elem_type
            if dtype in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL):
                mode = next((a.s for a in n.attribute if a.name == 'reduction'), b'none')
                if mode in (b'none', b'min', b'max'):
                    n.input[0] = emit('Cast', n.input[0], to=T.INT32)
                    n.input[2] = emit('Cast', n.input[2], to=T.INT32)
                    y, n.output[0] = n.output[0], fresh()
                    result.append(n)
                    emit('Cast', n.output[0], to=dtype, dst=y)
                    continue
        if (op in ('ArgMax', 'ArgMin', 'ReduceMax', 'ReduceMin', 'ReduceProd')
                and n.input[0] in values and values[n.input[0]].elem_type in (T.INT32, T.UINT32, T.INT64, T.UINT64)):
            t = values[n.input[0]]
            if t.HasField('shape') and all(d.dim_value > 0 for d in t.shape.dim):
                integer_reduction(n, [d.dim_value for d in t.shape.dim])
                continue
        if (op in ('Min', 'Max', 'Sum', 'Mean', 'ReduceMax', 'ReduceMin', 'ReduceMean',
                   'ReduceSum', 'ReduceProd', 'ReduceLogSumExp', 'LogSoftmax', 'Softmax')
                and n.input[0] in values and values[n.input[0]].elem_type == T.DOUBLE):
            import fp64
            z = fp64.aggregate(n, values, constants, emit, lit, vector)
            emit('Identity', z, dst=n.output[0])
            continue
        if op == 'ReduceL2' and n.input[0] in values and values[n.input[0]].elem_type == T.DOUBLE:
            import double_reduce
            x, y = n.input[0], n.output[0]
            t = values[x]
            if (values[y].elem_type != T.DOUBLE or not t.HasField('shape')
                    or any(d.dim_value <= 0 for d in t.shape.dim)):
                raise ValueError('ReduceL2 requires fixed positive DOUBLE extents')
            dims = tuple(d.dim_value for d in t.shape.dim)
            a = {attr.name: helper.get_attribute_value(attr) for attr in n.attribute}
            z = double_reduce.l2(x, dims, reduction_axes(n, a, len(dims)), a.get('keepdims', 1), emit, lit, vector)
            emit('Identity', z, dst=y)
            continue
        if (op == 'MeanVarianceNormalization' and n.input[0] in values
                and values[n.input[0]].elem_type == T.DOUBLE):
            import double_reduce
            x, y = n.input[0], n.output[0]
            t = values[x]
            if (values[y].elem_type != T.DOUBLE or not t.HasField('shape')
                    or any(d.dim_value <= 0 for d in t.shape.dim)):
                raise ValueError('MeanVarianceNormalization requires fixed positive DOUBLE extents')
            dims = tuple(d.dim_value for d in t.shape.dim)
            rank = len(dims)
            a = {attr.name: helper.get_attribute_value(attr) for attr in n.attribute}
            axes = a.get('axes', [0, 2, 3]) or list(range(rank))
            if any(not -rank <= i < rank for i in axes) or len({i % rank for i in axes}) != len(axes):
                raise ValueError('invalid normalization axes')
            z = double_reduce.mvn(x, dims, [i % rank for i in axes], a.get('epsilon', 1e-9), emit, lit, vector)
            emit('Identity', z, dst=y)
            continue
        if op in ('CumSum', 'CumProd') and values[n.input[0]].elem_type == T.DOUBLE:
            import fp64
            from import_onnx import _check_unroll
            x, axis = n.input
            attrs = {a.name: a.i for a in n.attribute}
            dims = [d.dim_value for d in values[x].shape.dim]
            if (axis not in constants or coefficient(axis).shape or not dims or min(dims) < 1
                    or any(v not in (0, 1) for v in attrs.values())):
                raise ValueError('expected a static binary64 scan with a scalar axis')
            axis = int(coefficient(axis))
            if not -len(dims) <= axis < len(dims):
                raise ValueError('scan axis outside tensor rank')
            axis %= len(dims)
            count = dims[axis]
            _check_unroll(count)
            reverse, exclusive = attrs.get('reverse', 0), attrs.get('exclusive', 0)
            combine, identity = ('Add', 0.) if op == 'CumSum' else ('Mul', 1.)
            order = range(count-1, -1, -1) if reverse else range(count)
            prefixes = []
            if exclusive:
                dims[axis] = 1
                prefixes.append(emit('Expand', lit(identity, T.DOUBLE), vector(dims)))
            acc = None
            for i in order[:count-exclusive]:
                item = emit('Slice', x, vector([i]), vector([i+1]), vector([axis]))
                acc = item if acc is None else fp64.arithmetic(combine, acc, item, emit, lit)
                prefixes.append(acc)
            if reverse:
                prefixes.reverse()
            if len(prefixes) > 1:
                emit('Concat', *prefixes, axis=axis)
            result[-1].output[0] = n.output[0]
            continue
        if op in ('ScatterElements', 'ScatterND'):
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            if attrs.get('reduction') == b'mean':
                scatter_mean(n, attrs)
                continue
        if op in numeric.DOUBLE_OPS:
            data = n.input[1:] if op == 'Where' else n.input
            unary = op in numeric.DOUBLE_MATH or op in ('Abs', 'Neg', 'IsNaN', 'IsInf')
            expected = 3 if op == 'Where' else 1 if unary else 2
            if (len(n.input) == expected and len(n.output) == 1
                    and all(x in values for x in (*n.input, n.output[0]))
                    and values[data[0]].elem_type == T.DOUBLE):
                out_type = T.BOOL if op in _PREDICATES else T.DOUBLE
                if ((op == 'Where' and values[n.input[0]].elem_type != T.BOOL)
                        or any(values[x].elem_type != T.DOUBLE for x in data)
                        or values[n.output[0]].elem_type != out_type):
                    raise ValueError(f'incompatible {op} operand or output types')
                attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
                if op == 'Mod' and version < 28 and not attrs.get('fmod'):
                    raise ValueError('floating Mod before opset 28 requires fmod=1')
                numeric.double(op, n.input, attrs, emit, lit)
                result[-1].output[0] = n.output[0]
                continue
        if op == 'IsInf' and len(n.attribute) == 2 and all(a.i == 0 for a in n.attribute):
            inf = emit('IsInf', n.input[0])
            emit('Xor', inf, inf, dst=n.output[0])
            continue
        if op == 'Cast' and n.input[0] in values:
            src = values[n.input[0]].elem_type
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            dst = attrs['to']
            if src in numeric.CODES or dst in numeric.CODES or T.DOUBLE in (src, dst) or numeric.wide_cast(src, dst):
                numeric.cast(n.input[0], src, dst, attrs, emit, lit)
                result[-1].output[0] = n.output[0]
                continue
        if op in _QPRODUCT:
            quantized_product(n)
            continue
        if op == 'DequantizePacked':
            t = values[n.input[0]]
            if t.elem_type != T.UINT8 or not t.HasField('shape') or len(t.shape.dim) != 1:
                raise ValueError('DequantizePacked requires a vector of bytes')
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            numeric.packed(n.input[0], attrs, t.shape.dim[0].dim_value, emit, vector, lit)
            result[-1].output[0] = n.output[0]
            continue
        if op in _QUANT:
            quantize(n, {a.name: a.i for a in n.attribute})
            continue
        if (op in ('Slice', 'Pad') and version >= 11
                and any(x and x not in constants for i, x in enumerate(n.input[1:], 1)
                        if op == 'Slice' or i != 2)):
            from windows import dynamic_window
            dynamic_window(n, values, constants, emit, vector, version=version)
            result[-1].output[0] = n.output[0]
            continue
        if op not in _COMPOSITES or not n.input or n.input[0] not in values:
            result.append(n)
            continue
        x, y = n.input[0], n.output[0]
        t = values[x]
        a = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if op == 'Clip':
            # ONNX applies the lower bound first, even if min exceeds max.
            if version < 11:
                lo, hi = (lit(a[k], t.elem_type) if k in a else '' for k in ('min', 'max'))
            else:
                lo, hi = (list(n.input[1:]) + ['', ''])[:2]
                for bound in (lo, hi):
                    if bound and (values[bound].elem_type != t.elem_type or
                                  not values[bound].HasField('shape') or values[bound].shape.dim):
                        raise ValueError('Clip bounds must be scalars of the input type')
            if lo:
                x = emit('Max', x, lo, dst=None if hi else y)
            if hi:
                emit('Min', x, hi, dst=y)
            elif not lo:
                emit('Identity', x, dst=y)
            continue
        if op in ('DepthToSpace', 'SpaceToDepth'):
            if (len(n.input) != 1 or len(n.output) != 1 or y not in values
                    or values[y].elem_type != t.elem_type or not t.HasField('shape')
                    or len(t.shape.dim) != 4 or any(d.dim_value <= 0 for d in t.shape.dim)):
                raise ValueError(f'{op} requires a static 4D tensor with matching output type')
            bs = a.get('blocksize', 0)
            if not isinstance(bs, int) or isinstance(bs, bool) or bs <= 0:
                raise ValueError(f'{op} requires a positive integer blocksize')
            n_dim, c_dim, h_dim, w_dim = (d.dim_value for d in t.shape.dim)
            if op == 'DepthToSpace':
                mode = a.get('mode', b'DCR')
                if mode not in (b'DCR', b'CRD') or c_dim % (bs * bs):
                    raise ValueError('DepthToSpace requires DCR or CRD mode and channels divisible by blocksize^2')
                out_dims = [n_dim, c_dim // (bs * bs), h_dim * bs, w_dim * bs]
                if mode == b'DCR':
                    expanded, order = [n_dim, bs, bs, out_dims[1], h_dim, w_dim], [0, 3, 4, 1, 5, 2]
                else:
                    expanded, order = [n_dim, out_dims[1], bs, bs, h_dim, w_dim], [0, 1, 4, 2, 5, 3]
            else:
                if h_dim % bs or w_dim % bs:
                    raise ValueError('SpaceToDepth requires spatial dimensions divisible by blocksize')
                out_dims = [n_dim, c_dim * bs * bs, h_dim // bs, w_dim // bs]
                expanded, order = [n_dim, c_dim, out_dims[2], bs, out_dims[3], bs], [0, 3, 5, 1, 2, 4]
            if bs == 1:
                emit('Identity', x, dst=y)
            else:
                z = emit('Transpose', emit('Reshape', x, vector(expanded)), perm=order)
                emit('Reshape', z, vector(out_dims), dst=y)
            continue
        if op in _INDEXING:
            indexing(n, a)
            continue
        if ((op in ('MatMul', 'Gemm', 'Einsum') and t.elem_type in (T.FLOAT, T.DOUBLE))
                or (op in ('MatMul', 'Einsum') and t.elem_type in (T.INT32, T.UINT32))):
            product(n, a)
            continue
        if op in ('Resize', 'Upsample') and t.elem_type in (
                T.FLOAT, T.FLOAT16, T.INT32, T.UINT32, T.INT64, T.UINT64, T.DOUBLE,
                T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL):
            if (op == 'Resize' and t.elem_type in (T.INT8, T.UINT8) and t.HasField('shape')
                    and len(t.shape.dim) == 4 and t.shape.dim[0].dim_value == 1 and x not in constants
                    and a.get('mode', b'nearest') == b'nearest'
                    and a.get('coordinate_transformation_mode') == b'asymmetric'
                    and a.get('nearest_mode') == b'floor'
                    and all(not arg or arg in constants for arg in n.input[1:])):
                from import_onnx import reindex
                sub = helper.make_graph([n], 'resize', [helper.make_tensor_value_info(x, t.elem_type, [d.dim_value for d in t.shape.dim])],
                                        [helper.make_tensor_value_info(y, values[y].elem_type, [d.dim_value for d in values[y].shape.dim])],
                                        [constants[arg] for arg in n.input[1:] if arg])
                try:
                    reindex(sub, (tuple(d.dim_value for d in t.shape.dim), tuple(d.dim_value for d in values[y].shape.dim)), dict(a))
                except ValueError:
                    pass
                else:
                    result.append(n)
                    continue
            from resample import resize
            narrow_resize = t.elem_type in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL)
            if narrow_resize:
                if a.get('mode', b'nearest') != b'nearest' or a.get('coordinate_transformation_mode', b'half_pixel') == b'tf_crop_and_resize':
                    raise ValueError('weighted Resize requires floating point data')
                bridged = emit('Cast', x, to=T.INT32)
                values[bridged] = helper.make_tensor_type_proto(T.INT32, [d.dim_value for d in t.shape.dim]).tensor_type
                rn = helper.make_node(op, [bridged, *n.input[1:]], [y])
                rn.attribute.extend(n.attribute)
                out = resize(rn, a, values, constants, emit, vector, lit, reduce, quotient, version)
                emit('Cast', out, to=t.elem_type, dst=y)
            elif resize(n, a, values, constants, emit, vector, lit, reduce, quotient, version) == x:
                emit('Reshape', x, vector([d.dim_value for d in t.shape.dim]), dst=y)
            else:
                result[-1].output[0] = y
            continue
        if op == 'Pow' and t.elem_type in (T.INT32, T.INT64):
            exponent = n.input[1]
            et = values[exponent].elem_type
            if et in (T.FLOAT, T.DOUBLE) and exponent in constants:
                # A fixed integral power can use exponentiation by squaring.
                # Never truncate a live or fractional exponent to fit the kernel.
                import numpy as np
                data = coefficient(exponent)
                if not ((data >= 0) & (data < 2**63) & (np.trunc(data) == data)).all():
                    raise ValueError('integer Pow needs nonnegative integral exponents below 2^63')
                et = T.INT64 if t.elem_type == T.INT64 or (data >= 2**31).any() else T.INT32
                exponent = fresh()
                g.initializer.append(numpy_helper.from_array(data.astype(helper.tensor_dtype_to_np_dtype(et)), exponent))
            elif TYPES.get(et) not in _INTEGER or et in (T.UINT64, T.BOOL):
                raise ValueError('integer Pow needs an integer exponent or a fixed integral value')
            if exponent in constants and (coefficient(exponent) < 0).any():
                raise ValueError('integer Pow requires nonnegative exponents')
            # Widen the product when needed to keep all exponent bits.
            # Narrowing the low word commutes with integer multiplication.
            dtype = T.INT64 if et in (T.INT64, T.UINT32) else t.elem_type
            if et != dtype:
                exponent = emit('Cast', exponent, to=dtype)
            if dtype != t.elem_type:
                x = emit('Cast', x, to=dtype)
                emit('Cast', emit('Pow', x, exponent), to=t.elem_type, dst=y)
            else:
                emit('Pow', x, exponent, dst=y)
            continue
        if op in _NORMALIZE and a.get('stash_type', T.FLOAT) != T.FLOAT:
            raise ValueError(f'{op} requires FLOAT stash_type')
        integer = (op in ('Min', 'Max', 'Pad', 'CenterCropPad') and TYPES.get(t.elem_type) in _INTEGER
                   or (op in ('Pad', 'CenterCropPad') and t.elem_type == T.DOUBLE)
                   or (op == 'Col2Im' and t.elem_type in (T.INT32, T.UINT32, T.INT64, T.UINT64)))
        if (op == 'Pad' and t.elem_type in (T.INT8, T.UINT8) and len(t.shape.dim) == 4
                and t.shape.dim[0].dim_value == 1 and x not in constants):
            from sequence import _image_pad
            try:
                _image_pad(n, constants, t.elem_type)
            except ValueError:
                pass  # General integer padding handles non-image layouts.
            else:
                result.append(n)
                continue
        if ((t.elem_type != T.FLOAT and not integer) or not t.HasField('shape')
                or a.get('stash_type', T.FLOAT) != T.FLOAT):
            result.append(n)
            continue
        rank = len(t.shape.dim)
        axis = a.get('axis', -1 if op != 'LogSoftmax' or version >= 13 else 1)
        if op in ('DFT', 'STFT'):
            from spectral import fourier
            fourier(n, a, values, constants, version, emit, vector, g, fresh)
            continue
        if op == 'AffineGrid':
            from resample import affine_grid
            affine_grid(n, a, values, constants, emit, vector, lit)
            continue
        if op == 'Det':
            if version < 11 or a or len(n.input) != 1 or len(n.output) != 1:
                raise ValueError('Det requires opset 11 or later, one input and no attributes')
            dims = [d.dim_value for d in t.shape.dim]
            if (len(dims) < 2 or dims[-2] != dims[-1] or any(d <= 0 for d in dims)
                    or not all(d.HasField('dim_value') for d in t.shape.dim)):
                raise ValueError('Det requires static nonempty square matrices')
            batch, size = dims[:-2], dims[-1]
            if (y in values and values[y].HasField('shape')
                    and [d.dim_value for d in values[y].shape.dim] != batch):
                raise ValueError('Det output shape disagrees with input batch')
            if math.prod(dims) * 4 >= 2**32:
                raise ValueError('Det matrix exceeds device addressing')
            if size == 1:
                emit('Reshape', x, vector(batch), dst=y)
                continue
            b = math.prod(batch)

            def det2(u):
                flat = emit('Reshape', u, vector([b, 4]))
                a00, a01, a10, a11 = (emit('Slice', flat, vector([i]), vector([i + 1]), vector([1])) for i in range(4))
                return emit('Sub', emit('Mul', a00, a11), emit('Mul', a01, a10))

            if size == 2:
                emit('Reshape', det2(x), vector(batch), dst=y)
                continue
            if size == 3:
                flat = emit('Reshape', x, vector([b, 9]))
                e = [emit('Slice', flat, vector([i]), vector([i + 1]), vector([1])) for i in range(9)]
                m0 = emit('Sub', emit('Mul', e[4], e[8]), emit('Mul', e[5], e[7]))
                m1 = emit('Sub', emit('Mul', e[3], e[8]), emit('Mul', e[5], e[6]))
                m2 = emit('Sub', emit('Mul', e[3], e[7]), emit('Mul', e[4], e[6]))
                det = emit('Add', emit('Sub', emit('Mul', e[0], m0), emit('Mul', e[1], m1)), emit('Mul', e[2], m2))
                emit('Reshape', det, vector(batch), dst=y)
                continue
            # Partial-pivoted Gaussian elimination on flattened batches [B, m, m].
            u = x if dims == [b, size, size] else emit('Reshape', x, vector([b, size, size]))
            det = None
            zero_i64 = lit(0, T.INT64)
            for m in range(size, 2, -1):
                col = emit('Slice', u, vector([0]), vector([1]), vector([2]))
                p = emit('ArgMax', emit('Abs', col), axis=1, keepdims=1)
                pivot_row = emit('GatherElements', u, emit('Expand', p, vector([b, 1, m])), axis=1)
                top_row = emit('Slice', u, vector([0]), vector([1]), vector([1]))
                rest = emit('Slice', u, vector([1]), vector([m]), vector([1]))
                key = ('det_rows', m)
                if key not in literals:
                    literals[key] = fresh()
                    g.initializer.append(helper.make_tensor(literals[key], T.INT64, [1, m - 1, 1], list(range(1, m))))
                is_pivot = emit('Equal', literals[key], p)
                swapped_rest = emit('Where', is_pivot, top_row, rest)
                pivot = emit('Slice', pivot_row, vector([0]), vector([1]), vector([2]))
                pivot_tail = emit('Slice', pivot_row, vector([1]), vector([m]), vector([2]))
                swapped = emit('Greater', p, zero_i64)
                signed_pivot = emit('Where', swapped, emit('Neg', pivot), pivot)
                det = signed_pivot if det is None else emit('Mul', det, signed_pivot)
                rest_col = emit('Slice', swapped_rest, vector([0]), vector([1]), vector([2]))
                rest_tail = emit('Slice', swapped_rest, vector([1]), vector([m]), vector([2]))
                safe_pivot = emit('Where', emit('Equal', pivot, lit(0)), lit(1), pivot)
                factor = quotient(rest_col, safe_pivot)
                u = emit('Sub', rest_tail, emit('Mul', factor, pivot_tail))
            det = emit('Mul', emit('Reshape', det, vector([b, 1])), det2(u))
            emit('Reshape', det, vector(batch), dst=y)
            continue
        if op == 'DeformConv':
            from resample import deform_conv
            deform_conv(n, a, values, emit, vector, lit, reduce, round_even, version)
            continue
        if op == 'RoiAlign':
            from resample import roi_align
            roi_align(n, a, values, emit, vector, lit, reduce, version)
            continue
        if op == 'GridSample':
            from resample import grid_sample
            grid_sample(n, a, values, emit, vector, lit, reduce, round_even, version)
            continue
        if op in _WINDOWS:
            from windows import window
            window(n, a, values, emit, vector, lit, reduce, constants)
            continue
        if op in ('GlobalAveragePool', 'GlobalMaxPool'):
            reduce('ReduceMean' if op == 'GlobalAveragePool' else 'ReduceMax', x, list(range(2, rank)), dst=y)
            continue
        if op in ('LayerNormalization', 'RMSNormalization', 'LpNormalization', 'LogSoftmax'):
            lo = -rank if op != 'LogSoftmax' or version >= 11 else 0
            if not lo <= axis < rank:
                raise ValueError(f'invalid {op} axis')
            axis %= rank
        if op in _NORMALIZE:
            normalize(n, a, tuple(d.dim_value for d in t.shape.dim), axis)
        elif op in ('LogSoftmax', 'ReduceLogSumExp', 'ReduceL2'):
            ls_flatten = op == 'LogSoftmax' and version < 13 and axis + 1 < rank
            if ls_flatten:
                ls_dims = [d.dim_value for d in t.shape.dim]
                x = emit('Reshape', x, vector([math.prod(ls_dims[:axis]), math.prod(ls_dims[axis:])]))
                axes = [1]
            else:
                axes = [axis] if op == 'LogSoftmax' else reduction_axes(n, a, rank)
            if not axes:
                emit('Abs' if op == 'ReduceL2' else 'Identity', x, dst=y)
                continue
            keep = a.get('keepdims', 1)
            if op == 'ReduceL2':
                scale = reduce('ReduceMax', emit('Abs', x), axes)
                finite_pos = emit('And', emit('Greater', scale, lit(0)),
                                  emit('Not', emit('Greater', scale, lit(3.4028234663852886e+38))))
                safe = emit('Where', finite_pos, scale, lit(1))
                safe_x = emit('Where', finite_pos, x, lit(0))
                scaled = emit('Div', safe_x, safe)
                total = reduce('ReduceSum', emit('Mul', scaled, scaled), axes)
                norm = emit('Mul', safe, emit('Sqrt', total))
                arg = emit('Where', finite_pos, norm, scale, dst=y if keep else None)
                if not keep:
                    if version >= 13:
                        emit('Squeeze', arg, vector(axes), dst=y)
                    else:
                        emit('Squeeze', arg, axes=axes, dst=y)
                continue
            maximum = reduce('ReduceMax', x, axes)
            shifted = emit('Sub', x, maximum)
            # Account for one leading 1 separately. Rounding the full sum
            # to binary32 before Log loses small negative log probabilities.
            top = (emit('Equal', shifted, lit(0)) if version >= 11 else
                   emit('And', emit('Not', emit('IsNaN', shifted)), emit('Not', emit('Less', shifted, lit(0)))))
            rest = emit('Where', top, lit(0), emit('Exp', shifted))
            peaks = emit('Where', top, lit(1), lit(0))
            extra = emit('Sub', reduce('ReduceSum', peaks, axes), lit(1))
            norm = log1p(emit('Add', extra, reduce('ReduceSum', rest, axes)))
            if op == 'LogSoftmax':
                if ls_flatten:
                    emit('Reshape', emit('Sub', shifted, norm), vector(ls_dims), dst=y)
                else:
                    emit('Sub', shifted, norm, dst=y)
            elif keep:
                emit('Add', maximum, norm, dst=y)
            else:
                arg = emit('Add', maximum, norm)
                if version >= 13:
                    emit('Squeeze', arg, literals[tuple(axes)], dst=y)
                else:
                    emit('Squeeze', arg, axes=axes, dst=y)
        elif op == 'Round':
            round_even(x, dst=y)
        elif op == 'Expm1':
            expm1(x, dst=y)
        elif op in ('Celu', 'Elu'):
            alpha = a.get('alpha', 1.0)
            if not math.isfinite(alpha) or (op == 'Celu' and alpha == 0):
                raise ValueError(f'{op} requires a finite{" nonzero" if op == "Celu" else ""} alpha')
            clean = emit('Where', emit('IsNaN', x), lit(0), x)
            neg = emit('Less', clean, lit(0))
            if alpha == 0:
                emit('Where', neg, lit(0), x, dst=y)
            else:
                # Keep the unused exponential branch bounded for positive inputs.
                z = emit('Where', neg, x, lit(0))
                if op == 'Celu' and alpha != 1:
                    z = emit('Div', z, lit(alpha))
                scaled = expm1(z)
                if alpha != 1:
                    scaled = emit('Mul', lit(alpha), scaled)
                emit('Where', neg, scaled, x, dst=y)
        elif op == 'Pow':
            et = values[n.input[1]].elem_type
            if et != T.FLOAT and (TYPES.get(et) not in _INTEGER or et == T.BOOL):
                result.append(n)
                continue
            # Expand each live input once so all predicates and arithmetic
            # share a shape and can fuse. Constants already broadcast in loads.
            dims = values[y].shape
            x, exponent = (v if v in constants or values[v].shape == dims else
                           emit('Expand', v, vector([d.dim_value for d in dims.dim])) for v in n.input)
            # Only odd powers preserve a negative sign, including -0.
            # Read parity before binary32 conversion loses low bits.
            if et == T.FLOAT:
                parity = exponent
            elif exponent in constants:
                data = coefficient(exponent)
                exponent, parity = fresh(), fresh()
                g.initializer.append(numpy_helper.from_array(data.astype('f4'), exponent))
                g.initializer.append(numpy_helper.from_array((data & 1).astype('f4'), parity))
            else:
                low = None
                if et in (T.INT32, T.UINT32, T.INT64, T.UINT64):
                    low = emit('Cast', exponent, to=T.UINT8)
                if et in (T.INT64, T.UINT64):
                    # At 2^31 even the closest non-unit binary32 magnitude
                    # has overflowed or underflowed. (1 - 2^-24)^(2^31) < exp(-128).
                    def bound(v):
                        name = fresh()
                        g.initializer.append(helper.make_tensor(name, et, [], [v]))
                        return name

                    exponent = emit('Min', exponent, bound(2**31 - 1))
                    if et == T.INT64:
                        exponent = emit('Max', exponent, bound(-2**31))
                    exponent = emit('Cast', exponent, to=T.INT32)
                exponent = emit('Cast', exponent, to=T.FLOAT)
                parity = emit('Cast', low, to=T.FLOAT) if low else exponent
            half = emit('Mul', parity, lit(.5))
            odd = emit('Equal', emit('Sub', half, emit('Floor', half)), lit(.5))
            # Negative bases require integral exponents. Leave invalid
            # bases outside the domain of Log. For 0^0 use 1^0.
            base = emit('Abs', x)
            if et == T.FLOAT:
                integral = emit('Equal', exponent, emit('Floor', exponent))
                base = emit('Where', integral, base, x)
            zero = emit('Equal', x, lit(0))
            # Select on the base so constant exponent tests only need
            # boolean masks. A negative exponent must still reject zero.
            nonzero = emit('Where', zero, lit(1), base)
            base = emit('Where', emit('Less', exponent, lit(0)), base, nonzero)
            power = emit('Exp', emit('Mul', exponent, emit('Log', base)))
            signed = emit('Where', emit('Less', x, lit(0)), emit('Neg', power), power)
            signed = emit('Where', zero, x, signed)
            even = emit('Where', emit('Equal', exponent, lit(0)), lit(1), emit('Where', zero, lit(0), power))
            value = emit('Where', odd, signed, even)
            # Avoid a lossy Log/Exp round trip for the identity.
            emit('Where', emit('Equal', exponent, lit(1)), x, value, dst=y)
        elif op == 'Log1p':
            # Both sides of Where execute. Keep invalid operands away from
            # Log and the correction, including +inf - +inf and 0/0.
            x = emit('Where', emit('IsNaN', x), lit(-math.inf), x)
            bounded = emit('Where', emit('IsInf', x), lit(-1), x)
            valid = emit('Greater', bounded, lit(-1))
            value = log1p(emit('Where', valid, bounded, lit(0)))
            pole = emit('Where', emit('Equal', x, lit(-1)), lit(-math.inf), lit(math.nan))
            special = emit('Where', emit('Greater', x, lit(-1)), x, pole)
            emit('Where', valid, value, special, dst=y)
        elif op in ('Sinh', 'Cosh', 'Asinh'):
            original = x
            x = emit('Where', emit('IsNaN', x), lit(0), x)
            a = emit('Abs', x)
            if op == 'Asinh':
                # Use log(2a) once the correction is below 2^-26. Keep both
                # arms in range, even at zero, since both execute eagerly.
                bound = lit(2**12)
                m = emit('Min', a, bound)
                m2 = emit('Mul', m, m)
                q = emit('Add', m, emit('Div', m2, emit('Add', lit(1), emit('Sqrt', emit('Add', lit(1), m2)))))
                small = log1p(q)
                large = emit('Add', emit('Log', emit('Max', a, bound)), lit(math.log(2)))
            else:
                # Past 10 the discarded exponential contributes less than
                # 2^-28. Halve the exponent to avoid premature overflow.
                bound, one, half = lit(10), lit(1), lit(.5)
                t = expm1(emit('Min', a, bound))
                fraction = emit('Div', t, emit('Add', t, one))
                if op == 'Sinh':
                    small = emit('Mul', half, emit('Add', t, fraction))
                else:
                    small = emit('Add', one, emit('Mul', half, emit('Mul', t, fraction)))
                e = emit('Exp', emit('Mul', a, half))
                large = emit('Mul', emit('Mul', e, half), e)
            mag = emit('Where', emit('Less', a, bound), small, large)
            if op != 'Cosh':
                # Below 2^-12 both odd functions round to x, including -0.
                mag = emit('Where', emit('Less', a, lit(2**-12)), x, emit('Mul', emit('Sign', x), mag))
            emit('Where', emit('IsNaN', original), original, mag, dst=y)
        elif op == 'Acosh':
            # Factor x²-1 at x=1. For x >= 2^12 the correction to
            # log(2x) is below 2^-25. Bound the eager square as well.
            bound = lit(2**12)
            t = emit('Sub', emit('Min', x, bound), lit(1))
            root = emit('Sqrt', emit('Mul', t, emit('Add', t, lit(2))))
            small = log1p(emit('Add', t, root))
            large = emit('Add', emit('Log', x), lit(math.log(2)))
            emit('Where', emit('Less', x, bound), small, large, dst=y)
        elif op == 'Atanh':
            # For m=|x|, atanh(m) = log1p(2m/(1-m))/2. The distance
            # to one is exact near either pole. Avoid eager division by zero.
            m = emit('Abs', x)
            gap = emit('Sub', lit(1), m)
            finite = emit('Greater', emit('Abs', gap), lit(0))
            t = emit('Div', emit('Add', m, m), emit('Where', finite, gap, lit(1)))
            neg = emit('Where', finite, emit('Mul', lit(-.5), log1p(t)), lit(-math.inf))
            pos = emit('Where', emit('Greater', x, lit(0)), emit('Neg', neg), x)
            emit('Where', emit('Less', x, lit(0)), neg, pos, dst=y)
        elif op in ('Atan', 'Asin', 'Acos'):
            # Reduce to atan(t) on [0,1]. Factor 1-x² to retain the
            # distance to each endpoint of the inverse trig functions.
            m, one = emit('Abs', x), lit(1)
            if op == 'Atan':
                t = emit('Div', emit('Min', one, m), emit('Max', one, m))
            else:
                plus, minus = emit('Add', one, m), emit('Sub', one, m)
                if op == 'Asin':
                    t = emit('Div', m, emit('Add', one, emit('Sqrt', emit('Mul', plus, minus))))
                else:
                    t = emit('Sqrt', emit('Div', minus, plus))
            # Halve three times. t <= tan(pi/32), so even after rescaling the
            # alternating series remainder is at most 16*t^9/9 < 2e-9.
            for _ in range(3):
                t = emit('Div', t, emit('Add', one, emit('Sqrt', emit('Add', one, emit('Mul', t, t)))))
            z = emit('Mul', t, t)
            scale = 8 if op == 'Atan' else 16
            p = lit(scale / -7)
            for k in (5, -3, 1):
                p = emit('Add', lit(scale / k), emit('Mul', z, p))
            angle = emit('Mul', t, p)
            if op == 'Acos':
                emit('Where', emit('Less', x, m), emit('Sub', lit(math.pi), angle), angle, dst=y)
            else:
                if op == 'Atan':
                    angle = emit('Where', emit('Greater', m, one), emit('Sub', lit(math.pi/2), angle), angle)
                emit('Mul', emit('Sign', x), angle, dst=y)
        elif op == 'Tanh':
            # Avoid exp overflow and near-zero cancellation in 1-exp(-2|x|).
            # On |x| <= 1/8 the omitted term relative to x is <= (62/2835)/8^8 < 1.31e-9.
            mag, bound, one = emit('Abs', x), lit(1/8), lit(1)
            m = emit('Min', mag, bound)
            z = emit('Mul', m, m)
            p = lit(-17/315)
            for c in (2/15, -1/3, 1):
                p = emit('Add', lit(c), emit('Mul', z, p))
            # A multiply by one would flush a subnormal x. On |x| <= 1/8, p <= 1.
            small = emit('Where', emit('Less', p, one), emit('Mul', x, p), x)
            tail = emit('Exp', emit('Neg', emit('Add', mag, mag)))
            ratio = emit('Div', emit('Sub', one, tail), emit('Add', one, tail))
            large = emit('Mul', emit('Sign', x), ratio)
            emit('Where', emit('Greater', mag, bound), large, small, dst=y)
        elif op in ('Sigmoid', 'Softplus', 'Swish'):
            z = emit('Mul', x, lit(a['alpha'])) if 'alpha' in a else x
            tail = emit('Exp', emit('Neg', emit('Abs', z)))
            if op == 'Softplus':
                emit('Add', emit('Relu', x), log1p(tail), dst=y)
                continue
            num = emit('Where', emit('Less', z, lit(0)), tail, lit(1))
            p = emit('Div', num, emit('Add', tail, lit(1)), dst=y if op == 'Sigmoid' else None)
            if op == 'Swish':
                emit('Mul', x, p, dst=y)
        elif len(n.input) == 1:
            emit('Identity', x, dst=y)
        else:
            for i, v in enumerate(n.input[1:], 2):
                x = emit(op if op in ('Min', 'Max') else 'Add', x, v,
                         dst=y if i == len(n.input) and op != 'Mean' else None)
            if op == 'Mean':
                emit('Div', x, lit(len(n.input)), dst=y)
    for v in (*g.input, *g.output, *g.value_info):
        if v.type.tensor_type.elem_type in numeric.CODES:
            v.type.tensor_type.elem_type = T.UINT8
    for t in g.initializer:
        if t.data_type in numeric.CODES:
            t.CopyFrom(numpy_helper.from_array(coefficient(t.name).view('u1'), t.name))
    del g.node[:]
    g.node.extend(result)
    return model
