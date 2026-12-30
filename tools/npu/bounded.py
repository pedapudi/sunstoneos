"""Lower terminal unknown-count NonZero and Compress outputs to bounded static tensors."""
from copy import deepcopy
import math

import onnx
from onnx import TensorProto as T, helper


def _static_dims(tensor_type):
    if tensor_type is None or not tensor_type.HasField('shape'):
        return None
    dims = []
    for d in tensor_type.shape.dim:
        if not d.HasField('dim_value') or d.dim_value <= 0:
            return None
        dims.append(d.dim_value)
    return tuple(dims)


def _is_dynamic_output(value_info, expected_rank, dyn_axis, fixed_dims, expected_type):
    if not value_info.type.HasField('tensor_type'):
        return False
    tt = value_info.type.tensor_type
    if tt.elem_type not in (0, expected_type):
        return False
    if not tt.HasField('shape'):
        return True
    dims = tt.shape.dim
    if len(dims) != expected_rank or dims[dyn_axis].HasField('dim_value'):
        return False
    for axis, size in fixed_dims.items():
        if dims[axis].HasField('dim_value') and dims[axis].dim_value != size:
            return False
    return True


def lower(model):
    """Rewrite terminal dynamic-axis NonZero and Compress outputs to upper-bounded
    static outputs paired with hidden UINT32 scalar counts.

    Returns (model, bounded_outputs), leaving static exact-count outputs untouched.
    """
    g = model.graph
    if not any(not n.domain and n.op_type in ('NonZero', 'Compress') for n in g.node):
        return model, {}
    if (len(model.opset_import) != 1 or model.opset_import[0].domain
            or model.functions or model.training_info or g.sparse_initializer):
        return model, {}
    version = model.opset_import[0].version
    if not 9 <= version <= onnx.defs.onnx_opset_version():
        return model, {}

    from tensor_ops import TYPES

    # Preserve strict ONNX validation before inspecting inferred shapes.
    onnx.checker.check_model(model)
    probe = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True, data_prop=True)
    pg = probe.graph
    outputs = {v.name: v for v in pg.output}
    consumed = {x for n in pg.node for x in n.input if x}
    annotated = {a.tensor_name for a in pg.quantization_annotation}
    values = {v.name: v.type.tensor_type for v in (*pg.input, *pg.value_info, *pg.output)}
    for t in pg.initializer:
        values[t.name] = helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type

    targets = {}
    for idx, n in enumerate(pg.node):
        if n.domain or n.op_type not in ('NonZero', 'Compress') or len(n.output) != 1:
            continue
        y = n.output[0]
        if y not in outputs or y in consumed or y in annotated:
            continue
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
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
            if total >= 2**31 or rank * total * 8 >= 2**32:
                continue
            if not _is_dynamic_output(outputs[y], 2, 1, {0: rank}, T.INT64):
                continue
            targets[idx] = ('NonZero', x, x_type, dims, None, total, rank, 1, [rank, total], T.INT64)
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
                expected_rank, dyn_axis, fixed = 1, 0, {}
            else:
                axis = attrs['axis']
                if not (-len(dims) if version >= 11 else 0) <= axis < len(dims):
                    continue
                axis %= len(dims)
                axis_len = dims[axis]
                outer = math.prod(dims[:axis])
                inner = math.prod(dims[axis + 1:])
                expected_rank, dyn_axis = len(dims), axis
                fixed = {i: d for i, d in enumerate(dims) if i != axis}
            capacity = min(axis_len, cdims[0])
            itemsize = helper.tensor_dtype_to_np_dtype(x_type).itemsize
            if capacity >= 2**31 or outer * capacity * inner * itemsize >= 2**32:
                continue
            if not _is_dynamic_output(outputs[y], expected_rank, dyn_axis, fixed, x_type):
                continue
            out_shape = [capacity] if axis is None else [*dims[:axis], capacity, *dims[axis + 1:]]
            targets[idx] = ('Compress', x, x_type, dims, axis, capacity, outer, inner, out_shape, x_type)

    if not targets:
        return model, {}

    result = deepcopy(model)
    result.ir_version = max(result.ir_version, 4)
    rg = result.graph
    constants = ({t.name for t in rg.initializer}
                 | {n.output[0] for n in rg.node if n.op_type == 'Constant' and n.output})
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

    def compact_indices(mask_1d, length, count_name):
        """Return (selected_indices, idx_dtype) in stable ascending order with exact UINT32 scalar count."""
        flag = emit('Cast', mask_1d, to=T.INT32)
        if version >= 11:
            # Stable bijection 0..L-1 -> 0..L-1: Trues map to 0..count-1 in order,
            # Falses map to count..L-1 in order. Zero duplicate or out-of-bounds indices.
            inclusive = emit('CumSum', flag, lit(0, T.INT32), exclusive=0)
            count_vec = slice_axis(inclusive, length - 1, length, 0)
            count_i32 = emit('Reshape', count_vec, vector([]))
            emit('Cast', count_i32, to=T.UINT32, dst=count_name)
            if length <= 65535:  # Inline a single ramp within the shader row width.
                ramp = vector(range(length), T.INT32)
            else:
                ones = emit('Expand', vector([1], T.INT32), vector([length]))
                ramp = emit('CumSum', ones, lit(0, T.INT32), exclusive=1)
            pos_true = emit('Sub', inclusive, lit(1, T.INT32))
            pos_false = emit('Add', count_i32, emit('Sub', ramp, inclusive))
            dst_idx = emit('Where', mask_1d, pos_true, pos_false)
            selected = emit('ScatterElements', ramp, dst_idx, ramp, axis=0)
            return selected, T.INT32
        count_i32 = emit('ReduceSum', flag, axes=[0], keepdims=0)
        emit('Cast', count_i32, to=T.UINT32, dst=count_name)
        scores = emit('Cast', mask_1d, to=T.FLOAT)
        top_val, selected = fresh(), fresh()
        if version < 10:
            nodes.append(helper.make_node('TopK', [scores], [top_val, selected], k=length))
        else:
            nodes.append(helper.make_node('TopK', [scores, vector([length])], [top_val, selected]))
        return selected, T.INT64

    rewritten_outputs = set()
    for idx, n in enumerate(rg.node):
        if idx not in targets:
            nodes.append(n)
            continue
        op, x, x_type, dims, axis, capacity, outer, inner, out_shape, out_dtype = targets[idx]
        y = n.output[0]
        count_name = fresh()
        rewritten_outputs.add(y)
        out_map[y].CopyFrom(helper.make_tensor_value_info(y, out_dtype, out_shape))
        rg.output.append(helper.make_tensor_value_info(count_name, T.UINT32, []))
        bounded_outputs[y] = dict(count=count_name, outer=outer, capacity=capacity, inner=inner)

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
            selected, idx_dtype = compact_indices(mask_1d, capacity, count_name)
            if len(dims) == 1:
                if idx_dtype != T.INT64:
                    selected = emit('Cast', selected, to=T.INT64)
                emit('Reshape', selected, vector([1, capacity]), dst=y)
                continue
            cur = selected if idx_dtype == T.INT32 else emit('Cast', selected, to=T.INT32)
            rows = []
            for size in reversed(dims[1:]):
                if size == 1:
                    rows.append(emit('Expand', lit(0, T.INT32), vector([1, capacity])))
                else:
                    s = lit(size, T.INT32)
                    q = emit('Div', cur, s)
                    rem = emit('Mod', cur, s) if version >= 10 else emit('Sub', cur, emit('Mul', q, s))
                    rows.append(emit('Reshape', rem, vector([1, capacity])))
                    cur = q
            rows.append(emit('Reshape', cur, vector([1, capacity])))
            rows.reverse()
            coords = emit('Concat', *rows, axis=0)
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
            selected, _ = compact_indices(mask_1d, capacity, count_name)
            if x in constants and x_type in (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL):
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
