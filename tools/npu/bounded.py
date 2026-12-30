"""Lower bounded NonZero, Compress and Unique outputs through elementwise, layout and reduction consumers."""
from copy import deepcopy
from itertools import zip_longest
import math

import onnx
from onnx import TensorProto as T, helper

from sequence import _POINTWISE
from tensor_ops import TYPES

# Each element's result depends only on the corresponding live inputs.
# Shape queries and reductions without an exact padding identity would observe padding or capacity.
_ELEMENTWISE = _POINTWISE | {
    'Identity', 'Cast', 'CastLike', 'BitCast', 'BitwiseNot', 'IsInf', 'IsNaN', 'Not',
    'And', 'BitShift', 'BitwiseAnd', 'BitwiseOr', 'BitwiseXor', 'Equal', 'Greater',
    'GreaterOrEqual', 'Less', 'LessOrEqual', 'Or', 'Where', 'Xor', 'Mod',
}
_LIVE_REDUCE = {
    'ReduceSum': 0,
    'ReduceMean': 0,
    'ReduceProd': 1,
    'ReduceL1': 0,
    'ReduceL2': 0,
    'ReduceSumSquare': 0,
}
_REDUCE = _LIVE_REDUCE.keys() | {'ReduceMax', 'ReduceMin', 'ReduceLogSum', 'ReduceLogSumExp'}
_INDEX_REDUCE = {'ArgMax', 'ArgMin'}


def _static_dims(tensor_type):
    if tensor_type is None or not tensor_type.HasField('shape'):
        return None
    dims = []
    for d in tensor_type.shape.dim:
        if not d.HasField('dim_value') or d.dim_value <= 0:
            return None
        dims.append(d.dim_value)
    return tuple(dims)


def _broadcast(a, b):
    """None inside a shape is the shared selection length, never a fixed extent."""
    if a is None or b is None:
        return None
    axes = []
    for x, y in zip_longest(reversed(a), reversed(b), fillvalue=1):
        if x != y and x != 1 and y != 1:
            return None
        axes.append(y if x == 1 else x)
    return tuple(reversed(axes))


def _const_array(name, initializers, producers):
    """Return a numpy array for a constant tensor, or None if not statically known."""
    from onnx import numpy_helper
    t = initializers.get(name)
    if t is None:
        p = producers.get(name)
        if p is not None and not p.domain and p.op_type == 'Constant' and len(p.attribute) == 1:
            a = p.attribute[0]
            if a.name == 'value':
                t = a.t
            elif a.name in ('value_int', 'value_ints'):
                import numpy as np
                return np.asarray(helper.get_attribute_value(a), dtype=np.int64)
            elif a.name in ('value_float', 'value_floats'):
                import numpy as np
                return np.asarray(helper.get_attribute_value(a), dtype=np.float32)
    if t is None or t.data_location or t.external_data or t.HasField('segment'):
        return None
    return numpy_helper.to_array(t)


def _const_int64_vector(name, initializers, producers, states, values):
    """Return a 1-D list of INT64 constants, or None if missing, dynamic or non-INT64."""
    if not name or name in states or values.get(name) is None or values[name].elem_type != T.INT64:
        return None
    arr = _const_array(name, initializers, producers)
    if arr is None or arr.ndim != 1:
        return None
    return [int(v) for v in arr.tolist()]


def _layout_axes(n, version, initializers, producers, states, values):
    """Return explicit constant axes for Squeeze/Unsqueeze, or None if missing or live."""
    attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
    if version < 13:
        axes = list(attrs['axes']) if len(n.input) == 1 and set(attrs) == {'axes'} else None
    else:
        axes = (_const_int64_vector(n.input[1], initializers, producers, states, values)
                if not attrs and len(n.input) == 2 else None)
    return axes or None


def _reshape_dims(dims, req, allowzero):
    """Map bounded dims through a static Reshape when prefix/suffix products and live axis match."""
    out = []
    dyn = None
    for i, v in enumerate(req):
        if v == -1:
            if dyn is not None:
                return None
            dyn = i
            out.append(None)
        elif v == 0:
            if allowzero or i >= len(dims):
                return None
            if dims[i] is None:
                if dyn is not None:
                    return None
                dyn = i
            out.append(dims[i])
        elif v > 0:
            out.append(v)
        else:
            return None
    if dyn is None:
        return None
    axis = dims.index(None)
    if (math.prod(out[:dyn]) != math.prod(dims[:axis])
            or math.prod(out[dyn + 1:]) != math.prod(dims[axis + 1:])):
        return None
    return tuple(out)


def _reduction_plan(n, sid, dims, capacity, dtype, output, states, values, initializers, producers, version):
    """Classify a reduction over a bounded tensor.

    Returns ('bounded', (sid, out_dims, capacity, out_dtype)) when the live axis
    is preserved, ('close', (sid, dims, capacity, dtype, live_axis, identity, out_shape, axes))
    when the live axis is reduced with an exact padding/empty identity, or None.
    """
    op = n.op_type
    if n.input[0] not in states:
        return None
    rank = len(dims)
    attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
    keepdims = attrs.pop('keepdims', 1)
    out_dtype = T.INT64 if op in _INDEX_REDUCE else dtype
    if keepdims not in (0, 1) or output.elem_type != out_dtype:
        return None

    noop = 0
    if op in _INDEX_REDUCE:
        axes = [attrs.pop('axis', 0)]
        if len(n.input) != 1 or (version >= 12 and attrs.pop('select_last_index', 0) not in (0, 1)):
            return None
    elif version >= (13 if op == 'ReduceSum' else 18):
        noop = attrs.pop('noop_with_empty_axes', 0)
        if len(n.input) > 2 or noop not in (0, 1):
            return None
        axes = []
        if len(n.input) == 2 and n.input[1]:
            axes = _const_int64_vector(n.input[1], initializers, producers, states, values)
        if axes is None:
            return None
    else:
        axes = list(attrs.pop('axes', ()))
        if len(n.input) != 1:
            return None

    lo = -rank if version >= 11 else 0
    if attrs or any(not lo <= axis < rank for axis in axes):
        return None
    if not axes:
        reduced = set() if noop else set(range(rank))
    else:
        reduced = {axis % rank for axis in axes}
        if len(reduced) != len(axes):
            return None

    live_axis = dims.index(None)
    out_dims = tuple(1 if i in reduced else d for i, d in enumerate(dims) if keepdims or i not in reduced)
    size = helper.tensor_dtype_to_np_dtype(out_dtype).itemsize
    if math.prod(capacity if d is None else d for d in out_dims) * size >= 2**32:
        return None
    if live_axis in reduced:
        if op == 'ReduceMean' and (dtype != T.FLOAT or version < 12):
            return None
        if op not in _LIVE_REDUCE:
            return None
        if math.prod(capacity if d is None else d for d in dims) * max(4, size) >= 2**32:
            return None
        return 'close', (sid, dims, capacity, dtype, live_axis, _LIVE_REDUCE[op], list(out_dims), sorted(reduced))
    return 'bounded', (sid, out_dims, capacity, out_dtype)


def _static_output_ok(value_info, expected_shape, expected_type):
    if not value_info.type.HasField('tensor_type'):
        return False
    tt = value_info.type.tensor_type
    if tt.elem_type not in (0, expected_type):
        return False
    if not tt.HasField('shape'):
        return True
    dims = tt.shape.dim
    return len(dims) == len(expected_shape) and all(
        not d.HasField('dim_value') or d.dim_value == target for d, target in zip(dims, expected_shape)
    )


def _consumer_state(n, states, values, initializers, producers, annotated, version):
    """Propagate a single selection count through elementwise, layout or static-axis reduction ops."""
    op = n.op_type
    if n.domain or len(n.output) != 1 or not n.output[0] or n.output[0] in annotated:
        return None
    bound = [states[x] for x in n.input if x in states]
    sid, dims, capacity, dtype = bound[0]
    output = values.get(n.output[0])
    if output is None or output.elem_type not in TYPES:
        return None
    if op == 'Transpose':
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if len(n.input) != 1 or set(attrs) - {'perm'} or output.elem_type != dtype:
            return None
        perm = list(attrs.get('perm', range(len(dims) - 1, -1, -1)))
        if sorted(perm) != list(range(len(dims))):
            return None
        return sid, tuple(dims[p] for p in perm), capacity, dtype
    if op in ('Unsqueeze', 'Squeeze'):
        if n.input[0] not in states or output.elem_type != dtype:
            return None
        axes = _layout_axes(n, version, initializers, producers, states, values)
        if axes is None:
            return None
        limit = len(dims) + len(axes) if op == 'Unsqueeze' else len(dims)
        lo = -limit if version >= 11 else 0
        if any(not lo <= a < limit for a in axes):
            return None
        changed = {a % limit for a in axes}
        if len(changed) != len(axes):
            return None
        if op == 'Unsqueeze':
            out = list(dims)
            for a in sorted(changed):
                out.insert(a, 1)
            return sid, tuple(out), capacity, dtype
        # Implicit Squeeze or squeezing the variable axis makes output rank data-dependent.
        if any(dims[a] != 1 for a in changed):
            return None
        return sid, tuple(d for i, d in enumerate(dims) if i not in changed), capacity, dtype
    if op == 'Reshape':
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        allowzero = attrs.get('allowzero', 0)
        if (len(n.input) != 2 or n.input[0] not in states or output.elem_type != dtype
                or set(attrs) - ({'allowzero'} if version >= 14 else set()) or allowzero not in (0, 1)):
            return None
        req = _const_int64_vector(n.input[1], initializers, producers, states, values)
        new_dims = None if req is None else _reshape_dims(dims, req, allowzero)
        return None if new_dims is None else (sid, new_dims, capacity, dtype)
    if op in _REDUCE or op in _INDEX_REDUCE:
        plan = _reduction_plan(n, sid, dims, capacity, dtype, output, states, values,
                               initializers, producers, version)
        return plan[1] if plan is not None and plan[0] == 'bounded' else None

    def shape(name):
        return states[name][1] if name in states else _static_dims(values.get(name))

    # A consumer must preserve exactly one selection axis. Normalization
    # and matrix contractions must see only fixed-size dimensions.
    attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
    if op in ('Pad', 'Slice'):
        # A view may change any fixed axis. Its live axis must still
        # describe exactly the same prefix, including an empty selection.
        if n.input[0] not in states or len(bound) != 1 or output.elem_type != dtype:
            return None

        def vector(pos, default=None):
            if pos >= len(n.input) or not n.input[pos]:
                return default
            arr = _const_array(n.input[pos], initializers, producers)
            if arr is None or arr.ndim != 1 or arr.dtype.kind != 'i':
                return None
            return arr.tolist()

        rank = len(dims)
        if op == 'Pad':
            pads = vector(1, attrs.get('pads'))
            axes = vector(3, range(rank))
            if pads is None or axes is None or len(pads) != 2 * len(axes):
                return None
        else:
            starts, ends = vector(1, attrs.get('starts')), vector(2, attrs.get('ends'))
            if starts is None or ends is None:
                return None
            axes = vector(3, attrs.get('axes', range(len(starts))))
            steps = vector(4, [1] * len(starts))
            if (axes is None or steps is None or 0 in steps
                    or not len(starts) == len(ends) == len(axes) == len(steps)):
                return None
        if any(not -rank <= a < rank for a in axes) or len({a % rank for a in axes}) != len(axes):
            return None
        out = list(dims)
        for i, axis in enumerate(axes):
            if op == 'Pad':
                left, right = pads[i], pads[i + len(axes)]
                if not left and not right:
                    continue
                if dims[axis] is None:
                    return None
                out[axis] += left + right
            else:
                if dims[axis] is None:
                    return None
                out[axis] = len(range(dims[axis])[starts[i]:ends[i]:steps[i]])
            if out[axis] <= 0:
                return None
        dims = tuple(out)
    elif op == 'Concat':
        axis = attrs.get('axis')
        if (len(bound) != len(n.input) or axis is None or not -len(dims) <= axis < len(dims)
                or dims[axis] is None or output.elem_type != dtype):
            return None
        axis %= len(dims)
        # Separate selections can have equal capacity but different lengths.
        if any((source, cap, kind) != (sid, capacity, dtype) or len(other) != len(dims)
               or other[:axis] != dims[:axis] or other[axis+1:] != dims[axis+1:]
               for source, other, cap, kind in bound):
            return None
        dims = dims[:axis] + (sum(b[1][axis] for b in bound),) + dims[axis+1:]
    elif op in ('Softmax', 'LogSoftmax', 'Hardmax', 'LayerNormalization', 'RMSNormalization'):
        if n.input[0] not in states or len(bound) != 1:
            return None
        rank = len(dims)
        axis = attrs.get('axis', 1 if version < 13 else -1)
        if not -rank <= axis < rank:
            return None
        axis %= rank
        suffix = version < 13 or op.endswith('Normalization')
        if dims[axis] is None or (suffix and None in dims[axis:]):
            return None
        if any(_broadcast(shape(x), dims[axis:]) != dims[axis:] for x in n.input[1:] if x):
            return None
    elif op == 'Gather' and len(bound) == 1:
        data, indices = map(shape, n.input)
        axis = attrs.get('axis', 0)
        if not data or indices is None or not -len(data) <= axis < len(data):
            return None
        axis %= len(data)
        if data[axis] is None:
            return None
        dims = data[:axis] + indices + data[axis+1:]
    elif op in ('MatMul', 'Gemm'):
        a, b = map(shape, n.input[:2])
        if not a or not b:
            return None
        if op == 'Gemm':
            if len(a) != 2 or len(b) != 2:
                return None
            if attrs.get('transA'):
                a = a[::-1]
            if attrs.get('transB'):
                b = b[::-1]
        batch = _broadcast(a[:-2], b[:-2])
        if batch is None or a[-1] is None or a[-1] != b[-2:][0]:
            return None
        dims = batch + a[-2:-1] + (b[-1:] if len(b) > 1 else ())
        if len(n.input) == 3 and n.input[2] and _broadcast(shape(n.input[2]), dims) != dims:
            return None
    elif op == 'CastLike':
        if n.input[0] not in states:
            return None
    elif op in _ELEMENTWISE:
        for x in n.input:
            if x:
                dims = _broadcast(dims, shape(x))
    else:
        return None
    size = helper.tensor_dtype_to_np_dtype(output.elem_type).itemsize
    if dims is None or dims.count(None) != 1 or math.prod(capacity if d is None else d for d in dims) * size >= 2**32:
        return None
    if op in ('Div', 'Mod', 'Pow') and TYPES.get(values[n.input[0]].elem_type, '').startswith(('i', 'u')):
        # Padding must not introduce a zero divisor, signed overflow or
        # negative exponent. A live second input offers no such guarantee.
        rhs = _const_array(n.input[1], initializers, producers)
        if rhs is None or not rhs.size:
            return None
        if op == 'Pow':
            if (rhs < 0).any():
                return None
        elif (rhs == 0).any() or (rhs.dtype.kind == 'i' and (rhs == -1).any()):
            return None
    return sid, dims, capacity, output.elem_type


def _output_length(value_info, expected_dims, expected_type, capacity):
    """Validate a bounded output tensor type and return (ok, expected_length_or_None)."""
    if not value_info.type.HasField('tensor_type'):
        return False, None
    tt = value_info.type.tensor_type
    if tt.elem_type not in (0, expected_type):
        return False, None
    if not tt.HasField('shape'):
        return True, None
    dims = tt.shape.dim
    if len(dims) != len(expected_dims):
        return False, None
    declared = None
    for d, target in zip(dims, expected_dims):
        if not d.HasField('dim_value'):
            continue
        if target is None:
            if not 0 <= d.dim_value <= capacity:
                return False, None
            declared = d.dim_value
        elif d.dim_value != target:
            return False, None
    return True, declared


def _is_inverse_type(tt, length):
    if tt is None or tt.elem_type not in (0, T.INT64):
        return False
    if not tt.HasField('shape'):
        return True
    dims = tt.shape.dim
    return len(dims) == 1 and (not dims[0].HasField('dim_value') or dims[0].dim_value == length)


def lower(model, private_ops):
    """Rewrite bounded NonZero, Compress and Unique outputs (including through
    shape-preserving, count-invariant consumers) to upper-bounded static
    outputs paired with hidden UINT32 scalar counts.

    Returns (model, bounded_outputs), recording declared static lengths as
    'expected' while preserving symbolic outputs without 'expected'.
    """
    g = model.graph
    if not any(not n.domain and n.op_type in ('NonZero', 'Compress', 'Unique') for n in g.node):
        return model, {}
    if (len(model.opset_import) != 1 or model.opset_import[0].domain
            or model.functions or model.training_info or g.sparse_initializer):
        return model, {}
    version = model.opset_import[0].version
    if not 9 <= version <= onnx.defs.onnx_opset_version():
        return model, {}

    # Preserve strict ONNX validation before inspecting inferred shapes.
    onnx.checker.check_model(model)
    probe = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True, data_prop=True)
    pg = probe.graph
    outputs = {v.name: v for v in pg.output}
    consumers = {}
    producers = {}
    for idx, n in enumerate(pg.node):
        for x in n.input:
            if x:
                consumers.setdefault(x, []).append(idx)
        for y in n.output:
            if y:
                producers[y] = n
    from import_onnx import _subgraph_refs
    # Captured values have implicit readers outside this topological walk.
    annotated = _subgraph_refs(pg) | {a.tensor_name for a in pg.quantization_annotation}
    annotated.update(p.value for a in pg.quantization_annotation for p in a.quant_parameter_tensor_names)
    initializers = {t.name: t for t in pg.initializer}
    values = {v.name: v.type.tensor_type for v in (*pg.input, *pg.value_info, *pg.output)}
    for t in pg.initializer:
        values[t.name] = helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type

    # Record the capacity and variable axis of each selection.
    candidates = {}
    cand_drop = {}
    cand_seeds = {}
    for idx, n in enumerate(pg.node):
        if n.domain or n.op_type not in ('NonZero', 'Compress', 'Unique'):
            continue
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if n.op_type == 'Unique':
            if version < 11 or len(n.input) != 1 or not n.input[0] or not 1 <= len(n.output) <= 4:
                continue
            if not any(n.output) or set(attrs) - {'sorted', 'axis'}:
                continue
            is_sorted = attrs.get('sorted', 1)
            if is_sorted not in (0, 1):
                continue
            x = n.input[0]
            dims = _static_dims(values.get(x))
            axis = attrs.get('axis')
            if dims is None or (axis is not None and not -len(dims) <= axis < len(dims)):
                continue
            if axis is not None:
                axis %= len(dims)
            x_type = values[x].elem_type
            if x_type not in TYPES or (x_type == T.DOUBLE and version < 26):
                continue
            shape = (math.prod(dims),) if axis is None else dims
            pos = axis or 0
            total = shape[pos]
            if math.prod(shape) * 8 >= 2**32:
                raise ValueError('selection exceeds the 32-bit device address space')
            outs = tuple(n.output) + ('',) * (4 - len(n.output))
            seeds = {}
            for slot, name in enumerate(outs):
                if not name:
                    continue
                if slot == 2:  # The inverse always has the original axis length.
                    if name in outputs:
                        tt = outputs[name].type.tensor_type if outputs[name].type.HasField('tensor_type') else None
                        if name in annotated or not _is_inverse_type(tt, total):
                            break
                    elif name in values and not _is_inverse_type(values[name], total):
                        break
                    continue
                if name in annotated or (name not in outputs and name not in consumers):
                    break
                slot_dims = (None,) if slot else (*shape[:pos], None, *shape[pos + 1:])
                seeds[name] = (idx, slot_dims, total, T.INT64 if slot else x_type)
            else:
                candidates[idx] = ('Unique', x, x_type, shape, axis, is_sorted, total, outs)
                cand_seeds[idx] = seeds
            continue
        if len(n.output) != 1 or not n.output[0]:
            continue
        target = idx
        y = n.output[0]
        if y in annotated:
            continue
        # LiteRT Where returns coordinates as rows. Fuse a private NonZero
        # followed by a single Transpose([1, 0]), allowing downstream consumers.
        if n.op_type == 'NonZero' and y not in outputs and len(consumers.get(y, ())) == 1:
            t_idx = consumers[y][0]
            t = pg.node[t_idx]
            if not t.domain and t.op_type == 'Transpose' and len(t.output) == 1 and t.output[0] and t.output[0] not in annotated:
                perm = helper.get_attribute_value(t.attribute[0]) if t.attribute else [1, 0]
                if list(perm) == [1, 0]:
                    target = t_idx
                    y = t.output[0]
        if y in annotated or (y not in outputs and y not in consumers):
            continue
        if n.op_type == 'NonZero':
            if len(n.input) != 1 or not n.input[0] or attrs:
                continue
            x = n.input[0]
            dims = _static_dims(values.get(x))
            if dims is None or not dims:
                continue
            x_type = values[x].elem_type
            if x_type not in TYPES:
                continue
            rank, total = len(dims), math.prod(dims)
            if rank * total * 8 >= 2**32:
                continue
            dyn_dims = (rank, None) if target == idx else (None, rank)
            out_shape = [rank, total] if target == idx else [total, rank]
            candidates[target] = ('NonZero', x, x_type, dims, None, total, out_shape)
            cand_seeds[target] = {y: (target, dyn_dims, total, T.INT64)}
            if target != idx:
                cand_drop[target] = idx
        else:
            if len(n.input) != 2 or not n.input[0] or not n.input[1] or set(attrs) - {'axis'}:
                continue
            x, cond = n.input
            dims = _static_dims(values.get(x))
            cdims = _static_dims(values.get(cond))
            if dims is None or not dims or cdims is None or len(cdims) != 1:
                continue
            x_type = values[x].elem_type
            if x_type not in TYPES or values[cond].elem_type != T.BOOL:
                continue
            if 'axis' not in attrs:
                axis = None
                axis_len = math.prod(dims)
                outer, inner = 1, 1
                dyn_dims = (None,)
            else:
                axis = attrs['axis']
                if not (-len(dims) if version >= 11 else 0) <= axis < len(dims):
                    continue
                axis %= len(dims)
                axis_len = dims[axis]
                outer = math.prod(dims[:axis])
                inner = math.prod(dims[axis + 1:])
                dyn_dims = (*dims[:axis], None, *dims[axis + 1:])
            capacity = min(axis_len, cdims[0])
            itemsize = helper.tensor_dtype_to_np_dtype(x_type).itemsize
            # Compaction stores a 32-bit index per candidate in one image.
            if max(4, outer * inner * itemsize) * capacity >= 2**32:
                raise ValueError('selection exceeds the 32-bit device address space')
            out_shape = [capacity if d is None else d for d in dyn_dims]
            candidates[idx] = ('Compress', x, x_type, dims, axis, capacity, out_shape)
            cand_seeds[idx] = {y: (idx, dyn_dims, capacity, x_type)}

    if not candidates:
        return model, {}

    # Reject a selection if any branch could observe the padded tail.
    states = {}
    sid_tensors = {sid: list(seeds) for sid, seeds in cand_seeds.items()}
    closures = {}
    closed = set()
    invalid = set()
    fused_drops = set(cand_drop.values())
    for idx, n in enumerate(pg.node):
        sources = {states[x][0] for x in n.input if x in states}
        if idx in candidates or idx in fused_drops:
            invalid.update(sources)
            states.update(cand_seeds.get(idx, {}))
        elif sources:
            if len(sources) > 1 or not sources.isdisjoint(invalid):
                invalid.update(sources)
                continue
            if (not n.domain and n.op_type in _LIVE_REDUCE and len(n.output) == 1
                    and n.output[0] and n.output[0] not in annotated and n.input[0] in states):
                sid, dims, capacity, dtype = states[n.input[0]]
                output = values.get(n.output[0])
                plan = (None if output is None or output.elem_type not in TYPES else
                        _reduction_plan(n, sid, dims, capacity, dtype, output, states, values,
                                        initializers, producers, version))
                if plan is not None and plan[0] == 'close':
                    out_name = n.output[0]
                    out_shape = plan[1][6]
                    if out_name in outputs and not _static_output_ok(outputs[out_name], out_shape, dtype):
                        invalid.update(sources)
                    else:
                        closures[idx] = plan[1]
                        closed.add(sid)
                    continue
            state = _consumer_state(n, states, values, initializers, producers, annotated, version)
            if state is None:
                invalid.update(sources)
            else:
                states[n.output[0]] = state
                sid_tensors[state[0]].append(n.output[0])

    # Every public branch shares the same count, including checks on a
    # declared length. Reject conflicting declarations before rewriting.
    targets, drop = {}, set()
    for sid, spec in candidates.items():
        if sid in invalid:
            continue
        obs, expected = [], None
        for name in sid_tensors[sid]:
            if name not in outputs:
                continue
            _, dims, capacity, dtype = states[name]
            ok, declared = _output_length(outputs[name], dims, dtype, capacity)
            if not ok or declared is not None and expected not in (None, declared):
                break
            if declared is not None:
                expected = declared
            axis = dims.index(None)
            shape = [capacity if d is None else d for d in dims]
            obs.append((name, shape, dtype, math.prod(shape[:axis]), capacity, math.prod(shape[axis + 1:])))
        else:
            if obs or sid in closed or spec[0] == 'Unique' and spec[7][2]:
                targets[sid] = spec, obs, expected
                if sid in cand_drop:
                    drop.add(cand_drop[sid])

    if not targets:
        return model, {}

    result = deepcopy(model)
    result.ir_version = max(result.ir_version, 4)
    rg = result.graph
    from import_onnx import _new_nodes
    nodes, fresh, literal, emit = _new_nodes(rg)
    out_map = {v.name: v for v in rg.output}
    bounded_outputs = {}

    def lit(v, dtype=T.INT32):
        return literal(v, dtype)

    def vector(vals, dtype=T.INT64):
        return literal(tuple(vals), dtype)

    def slice_axis(src, start, end, axis, *, dst=None):
        if version < 10:
            return emit('Slice', src, starts=[start], ends=[end], axes=[axis], dst=dst)
        return emit('Slice', src, vector([start]), vector([end]), vector([axis]), dst=dst)

    def compact_indices(mask_1d, count_name):
        """Return ascending INT32 indices and emit their UINT32 count."""
        flag = emit('Cast', mask_1d, to=T.INT32)
        if version >= 13:
            count = emit('ReduceSum', flag, vector([0]), keepdims=0)
        else:
            count = emit('ReduceSum', flag, axes=[0], keepdims=0)
        emit('Cast', count, to=T.UINT32, dst=count_name)
        selected = emit('Sign', flag)
        private_ops[selected] = ('Sign', 'Compact')
        return selected

    def topk_asc(data, length, *, keep_values=False):
        vals, order = fresh(), fresh()
        nodes.append(helper.make_node('TopK', [data, vector([length])], [vals, order],
                                      axis=0, largest=0, sorted=1))
        return (vals, order) if keep_values else order

    rewritten_outputs = set()
    count_of = {}
    valid_masks = {}
    float_types = (T.FLOAT, T.FLOAT16, T.DOUBLE, T.BFLOAT16)

    def valid_mask(sid, dims, capacity, live_axis):
        idx_shape = tuple(capacity if i == live_axis else 1 for i in range(len(dims)))
        key = (sid, idx_shape)
        if key not in valid_masks:
            import numpy as np
            pos = fresh()
            positions = np.arange(capacity, dtype=np.uint32).reshape(idx_shape)
            rg.initializer.append(onnx.numpy_helper.from_array(positions, pos))
            valid_masks[key] = emit('Less', pos, count_of[sid])
        return valid_masks[key]

    for idx, n in enumerate(rg.node):
        if not n.domain and n.op_type == 'Gather' and n.input[1] in states:
            sid, dims, capacity, dtype = states[n.input[1]]
            if sid in targets:
                # An unselected index can be out of range even for a valid graph.
                mask = valid_mask(sid, dims, capacity, dims.index(None))
                n.input[1] = emit('Where', mask, n.input[1], lit(0, dtype))
        if idx in drop:
            rewritten_outputs.add(n.output[0])
            continue
        if idx in closures and closures[idx][0] in targets:
            sid, dims, capacity, dtype, live_axis, identity, out_shape, axes = closures[idx]
            mask = valid_mask(sid, dims, capacity, live_axis)
            fill = float(identity) if dtype in float_types else int(identity)
            n.input[0] = emit('Where', mask, n.input[0], lit(fill, dtype))
            out_name = n.output[0]
            if n.op_type == 'ReduceMean':
                keep = next((a.i for a in n.attribute if a.name == 'keepdims'), 1)
                if version >= 13:
                    total = emit('ReduceSum', n.input[0], vector(axes), keepdims=keep)
                else:
                    total = emit('ReduceSum', n.input[0], axes=axes, keepdims=keep)
                count = count_of[sid]
                divisor = emit('Cast', count, to=dtype)
                fixed = math.prod(dims[i] for i in axes if i != live_axis)
                if fixed != 1:
                    divisor = emit('Mul', divisor, lit(float(fixed), dtype))
                # Never issue a division by zero, even for an empty selection.
                empty = emit('Equal', count, lit(0, T.UINT32))
                quotient = emit('Div', total, emit('Where', empty, lit(1., dtype), divisor))
                emit('Where', empty, lit(math.nan, dtype), quotient, dst=out_name)
            else:
                nodes.append(n)
            rewritten_outputs.add(out_name)
            if out_name in out_map:
                out_map[out_name].CopyFrom(helper.make_tensor_value_info(out_name, dtype, out_shape))
            continue
        if idx not in targets:
            nodes.append(n)
            continue
        target, obs, expected = targets[idx]
        rewritten_outputs.update(sid_tensors[idx])
        count_name = None
        if obs or idx in closed or (target[0] == 'Unique' and cand_seeds[idx]):
            count_name = fresh()
            count_of[idx] = count_name
        if obs:
            rg.output.append(helper.make_tensor_value_info(count_name, T.UINT32, []))
            for name, out_shape, out_dtype, outer, capacity, inner in obs:
                out_map[name].CopyFrom(helper.make_tensor_value_info(name, out_dtype, out_shape))
                spec = dict(count=count_name, outer=outer, capacity=capacity, inner=inner)
                if expected is not None:
                    spec['expected'] = expected
                bounded_outputs[name] = spec

        if target[0] == 'Unique':
            _, x, x_type, dims, axis, is_sorted, total, outs = target
            out_y, out_idx, out_inv, out_cnt = outs
            pos = axis or 0
            outer, inner = math.prod(dims[:pos]), math.prod(dims[pos+1:])
            if out_inv:
                rewritten_outputs.add(out_inv)
                if out_inv in out_map:
                    out_map[out_inv].CopyFrom(helper.make_tensor_value_info(out_inv, T.INT64, [total]))

            x_1d = x if axis is not None else emit('Reshape', x, vector(dims))
            if total == 1:
                if count_name:
                    emit('Identity', lit(1, T.UINT32), dst=count_name)
                for name, data in zip(outs, (x_1d, vector([0]), vector([0]), vector([1]))):
                    if name:
                        emit('Identity', data, dst=name)
                continue

            if x_type in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL):
                key = emit('Cast', x_1d, to=T.INT32)
            elif x_type in (T.FLOAT16, T.BFLOAT16):
                key = emit('Cast', x_1d, to=T.FLOAT)
            elif x_type == T.DOUBLE:
                # Monotonic UINT64 key for non-NaN binary64 with -0 and +0 both at 2^63.
                sign_u64 = lit(1 << 63, T.UINT64)
                raw = emit('BitCast', x_1d, to=T.UINT64)
                mag = emit('BitwiseAnd', raw, lit((1 << 63) - 1, T.UINT64))
                key = emit('Where', emit('Less', raw, sign_u64),
                           emit('BitwiseOr', raw, sign_u64), emit('Sub', sign_u64, mag))
            else:
                key = x_1d

            def gather_x(indices, dst):
                if x_type in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL, T.BFLOAT16):
                    emit('Cast', emit('Gather', key, indices, axis=pos), to=x_type, dst=dst)
                else:
                    emit('Gather', x_1d, indices, axis=pos, dst=dst)

            if len(dims) == 1:
                sorted_key, order = topk_asc(key, total, keep_values=True)
            else:
                # Stable sorts from the last component to the first give a
                # lexicographic order without comparing every pair of rows.
                from import_onnx import _check_unroll
                _check_unroll(outer * inner * 2)
                perm = [pos, *(i for i in range(len(dims)) if i != pos)]
                rows = emit('Transpose', key, perm=perm) if pos else key
                rows = emit('Reshape', rows, vector([total, outer * inner]))
                order = None
                for j in reversed(range(outer * inner)):
                    col = emit('Gather', rows, lit(j, T.INT64), axis=1)
                    if order is None:
                        order = topk_asc(col, total)
                    else:
                        step = topk_asc(emit('Gather', col, order), total)
                        order = emit('Gather', order, step)
                sorted_key = emit('Gather', rows, order)
            prev_vals = slice_axis(sorted_key, 0, total - 1, 0)
            next_vals = slice_axis(sorted_key, 1, total, 0)
            diff_i32 = emit('Cast', emit('Not', emit('Equal', prev_vals, next_vals)), to=T.INT32)
            if len(dims) > 1:
                if version >= 13:
                    changes = emit('ReduceSum', diff_i32, vector([1]), keepdims=0)
                else:
                    changes = emit('ReduceSum', diff_i32, axes=[1], keepdims=0)
                diff_i32 = emit('Sign', changes)
            head_i32 = emit('Concat', vector([1], T.INT32), diff_i32, axis=0)

            if count_name:
                if version >= 13:
                    count_i32 = emit('ReduceSum', head_i32, vector([0]), keepdims=0)
                else:
                    count_i32 = emit('ReduceSum', head_i32, axes=[0], keepdims=0)
                emit('Cast', count_i32, to=T.UINT32, dst=count_name)

            need_compact = bool(out_y or out_idx or out_cnt or not is_sorted)
            if need_compact:
                head_pos = emit('Sign', head_i32)
                private_ops[head_pos] = ('Sign', 'Compact')
            if out_y or out_idx or not is_sorted:
                sorted_first = emit('Gather', order, head_pos, axis=0,
                                    dst=out_idx if is_sorted and out_idx else None)
            if out_cnt or not is_sorted:
                pos_tail = slice_axis(head_pos, 1, total, 0)
            if out_cnt:
                # Strictly increasing head_pos[0..K-1] has zeros only in the unused tail K..N-1.
                shifted = emit('Concat', pos_tail, vector([total], T.INT32), axis=0)
                end_pos = emit('Where', emit('Equal', shifted, lit(0, T.INT32)), lit(total, T.INT32), shifted)
                counts_sorted_i32 = emit('Sub', end_pos, head_pos)
            if out_inv:
                group_sorted = emit('Sub', emit('CumSum', head_i32, lit(0, T.INT32)), lit(1, T.INT32))
                inv_order = topk_asc(emit('Cast', order, to=T.INT32), total)

            if is_sorted:
                if out_y:
                    gather_x(sorted_first, out_y)
                if out_cnt:
                    emit('Cast', counts_sorted_i32, to=T.INT64, dst=out_cnt)
                if out_inv:
                    emit('Cast', emit('Gather', group_sorted, inv_order, axis=0), to=T.INT64, dst=out_inv)
            else:
                # Rank active unique groups by first occurrence and mask unused tail slots to total.
                active = emit('Greater', emit('Concat', vector([1], T.INT32), pos_tail, axis=0), lit(0, T.INT32))
                rank_key = emit('Where', active, emit('Cast', sorted_first, to=T.INT32), lit(total, T.INT32))
                perm = topk_asc(rank_key, total)
                if out_y or out_idx:
                    unsorted_first = emit('Gather', sorted_first, perm, axis=0, dst=out_idx or None)
                    if out_y:
                        gather_x(unsorted_first, out_y)
                if out_cnt:
                    emit('Cast', emit('Gather', counts_sorted_i32, perm, axis=0), to=T.INT64, dst=out_cnt)
                if out_inv:
                    inv_perm = topk_asc(emit('Cast', perm, to=T.INT32), total)
                    group_unsorted = emit('Gather', inv_perm, group_sorted, axis=0)
                    emit('Gather', group_unsorted, inv_order, axis=0, dst=out_inv)
            continue

        op, x, x_type, dims, axis, capacity, out_shape = target
        y = n.output[0]

        if op == 'NonZero':
            if x_type == T.BOOL:
                mask = x
            elif x_type == T.DOUBLE:
                mask = emit('Not', emit('Equal', x, lit(0.0, T.DOUBLE)))
            else:
                mask = emit('Cast', x, to=T.BOOL)
            mask_1d = mask if len(dims) == 1 else emit('Reshape', mask, vector([capacity]))
            if capacity == 1:
                flag = emit('Cast', mask_1d, to=T.INT32)
                emit('Cast', emit('Reshape', flag, vector([])), to=T.UINT32, dst=count_name)
                zeros = fresh()
                rg.initializer.append(helper.make_tensor(zeros, T.INT64, out_shape, [0] * len(dims)))
                emit('Identity', zeros, dst=y)
                continue
            selected = compact_indices(mask_1d, count_name)
            if len(dims) == 1:
                selected = emit('Cast', selected, to=T.INT64)
                emit('Reshape', selected, vector(out_shape), dst=y)
                continue
            transposed = n.op_type == 'Transpose'
            part_shape = [capacity, 1] if transposed else [1, capacity]
            cur = selected
            parts = []
            for size in reversed(dims[1:]):
                if size == 1:
                    parts.append(emit('Expand', lit(0, T.INT32), vector(part_shape)))
                else:
                    s = lit(size, T.INT32)
                    q = emit('Div', cur, s)
                    rem = emit('Mod', cur, s) if version >= 10 else emit('Sub', cur, emit('Mul', q, s))
                    parts.append(emit('Reshape', rem, vector(part_shape)))
                    cur = q
            parts.append(emit('Reshape', cur, vector(part_shape)))
            parts.reverse()
            coords = emit('Concat', *parts, axis=1 if transposed else 0)
            emit('Cast', coords, to=T.INT64, dst=y)
        else:
            cond = n.input[1]
            cond_len = _static_dims(values[cond])[0]
            if axis is None:
                axis_len = math.prod(dims)
                src = x if len(dims) == 1 else emit('Reshape', x, vector([axis_len]))
                gather_axis = 0
            else:
                axis_len = dims[axis]
                src = x
                gather_axis = axis
            mask_1d = slice_axis(cond, 0, capacity, 0) if cond_len > capacity else cond
            if capacity == 1:
                flag = emit('Cast', mask_1d, to=T.INT32)
                emit('Cast', emit('Reshape', flag, vector([])), to=T.UINT32, dst=count_name)
                if axis_len == 1:
                    emit('Identity', src, dst=y)
                else:
                    slice_axis(src, 0, 1, gather_axis, dst=y)
                continue
            selected = compact_indices(mask_1d, count_name)
            if x_type in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL):
                gathered = emit('Gather', emit('Cast', src, to=T.INT32), selected, axis=gather_axis)
                emit('Cast', gathered, to=x_type, dst=y)
            else:
                emit('Gather', src, selected, axis=gather_axis, dst=y)

    keep_vi = [v for v in rg.value_info if v.name not in rewritten_outputs]
    del rg.value_info[:]
    rg.value_info.extend(keep_vi)
    del rg.node[:]
    rg.node.extend(nodes)
    onnx.checker.check_model(result)
    return result, bounded_outputs
