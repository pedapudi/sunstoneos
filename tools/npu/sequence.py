"""Lower static ONNX dataflow to existing SunstoneOS queue edges."""
from collections import Counter
import json
import math
import re
import struct
import subprocess
from tempfile import TemporaryDirectory
from pathlib import Path

from graph_pack import PAGE, inspect, sections_of, write_pack
from vision import (Layer, SPACE, Vision, branches, image_regions, pad_skips, padded_filter,
                    partition, try_encode)


def _matrix_pair(nodes, i, values, conversions):
    first, second = nodes[i-1], nodes[i]
    x = first.output[0]
    # Standalone Add takes two halves. An unconverted product needs
    # mixed Add, so preserve that pairing even in Add -> Mul -> Add.
    if first.op_type == 'Mul':
        return second.op_type == 'Add' and x in second.input
    if first.op_type != 'Add' or second.op_type != 'Mul' or x not in second.input:
        return False
    y = second.output[0]
    if (y not in conversions and i + 1 < len(nodes)
            and nodes[i+1].op_type == 'Add' and y in nodes[i+1].input):
        return False

    # Add -> Mul can stay linked for broadcasts or when the ring
    # and one tile cannot fit. Match the 16-bit tile in sp.c.
    shape = values[x].type.tensor_type.shape
    if not 1 <= len(shape.dim) <= 6 or any(
            a not in values or values[a].type.tensor_type.shape != shape
            for a in (*first.input, *second.input, y)):
        return False
    *outer, cols = (d.dim_value for d in shape.dim)
    rows = math.prod(outer)
    if not 1 <= rows <= 8191 or not 1 <= cols <= 8191:
        return False
    width = min(cols, 127)
    height = min(rows, 127, 320 // width)
    return 2 * rows * cols <= SPACE - ((2 * width * height + 255) & ~255)


def _schedule(nodes, uses, formats, conversions, selecting):
    """Delay private chains until their consumer, keeping shared values in source order."""
    from tensor_ops import _FULL, _INT_OPS, _LOGIC

    expr_ops = _FULL | _LOGIC | _INT_OPS
    producer = {}
    consumers = {}
    for i, node in enumerate(nodes):
        if len(node.output) != 1:
            if selecting:
                continue  # Multi-output nodes such as Split are lowered later.
            raise ValueError(f'expected a single result from {node.op_type}')
        x = node.output[0]

        # Explicit arithmetic fusion needs the unconverted fixed-point
        # operand next to its reader, even if the half operand came later.
        if uses[x] == 1 and (formats is None or (x not in conversions and formats[x].startswith('q'))):
            producer[x] = i

    if formats is None:
        for i, node in enumerate(nodes):
            if node.op_type in expr_ops:
                for x in node.input:
                    consumers.setdefault(x, []).append(i)

    # A private producer can move to its sole reader without crossing a
    # dependency. At joins keep the last incoming chain next to the join,
    # while keeping closed elementwise cones together so unrelated branches
    # do not split expression fusion. Keep both dequantizations with the
    # join, but leave their image producers in separate chains.
    end = list(range(len(nodes)))
    for i in reversed(range(len(nodes))):
        node = nodes[i]
        # Every use must lie in this expression, including duplicate
        # operands. A public output contributes an extra use.
        if len(node.output) == 1 and node.op_type in expr_ops:
            x = node.output[0]
            readers = consumers.get(x)
            if readers and len(readers) == uses[x] and all(end[c] == end[readers[0]] for c in readers):
                end[i] = end[readers[0]]
        parents = [producer[x] for x in node.input if x in producer]
        if not parents:
            continue
        if node.op_type == 'DequantizeLinear' and nodes[parents[0]].op_type not in ('Flatten', 'Reshape'):
            continue
        if node.op_type in ('Add', 'Mul') and all(nodes[j].op_type == 'DequantizeLinear' for j in parents):
            for j in parents:
                end[j] = end[i]
        else:
            end[max(parents)] = end[i]
    return [nodes[i] for i in sorted(range(len(nodes)), key=end.__getitem__)]


def stages(graph, formats, conversions, uses, values, fuse, *, calibrated=False, selecting=False):
    from conv_onnx import q31_rounding
    from onnx import TensorProto
    # Do not erase an observable value or move an intermediate rounding point.
    constants = {t.name for t in graph.initializer}
    outputs = {v.name for v in graph.output}
    nodes = _schedule(graph.node, uses, formats, conversions, selecting)
    i = 0
    while i < len(nodes):
        node = nodes[i]
        x = node.output[0]
        i += 1
        if formats is None:
            if node.op_type == 'Cast' and uses[x] == 1 and i < len(nodes):
                if (nodes[i].op_type == 'Gather' and nodes[i].input[1] == x
                        and nodes[i].input[0] in constants and node.input[0] in values
                        and values[nodes[i].output[0]].type.tensor_type.elem_type in
                        (TensorProto.UINT8, TensorProto.INT8)
                        and values[node.input[0]].type.tensor_type.elem_type in
                        (TensorProto.UINT8, TensorProto.INT8)):
                    yield [node, nodes[i]]
                    i += 1
                    continue
                # TFLite rounds half codes away from zero. All intermediate
                # values, including the two reads of Resize, must be private.
                group = nodes[i-1:i+5]
                if ([n.op_type for n in group[1:]] == ['Resize', 'Sign', 'Mul', 'Add', 'Cast']
                        and [uses[n.output[0]] for n in group[:-1]] == [1, 2, 1, 1, 1]):
                    yield group
                    i += 5
                    continue
            # Explicit quantization boundaries are observable. A private
            # DQ -> Softmax -> Q sequence can be lowered as one SP graph.
            row = node.op_type in ('Flatten', 'Reshape')
            if row or node.op_type == 'DequantizeLinear':
                group = nodes[i-1:i+2+row]
                if ([n.op_type for n in group[row:]] == ['DequantizeLinear', 'Softmax', 'QuantizeLinear']
                        and all(uses[a.output[0]] == 1 and a.output[0] == b.input[0]
                                for a, b in zip(group, group[1:]))):
                    yield group
                    i += len(group) - 1
                    continue
            if node.op_type == 'DequantizeLinear':
                # Follow one private value up to the next rounding boundary.
                # Its position matters for operations such as scalar minus tensor.
                if uses[x] == 1:
                    q = i
                    while (q < len(nodes) and nodes[q].op_type not in ('QuantizeLinear', 'DequantizeLinear')
                           and uses[nodes[q].output[0]] == 1
                           and [k for k in nodes[q].input if k and k not in constants] == [nodes[q-1].output[0]]):
                        q += 1
                    if (q < len(nodes) and nodes[q].op_type == 'QuantizeLinear'
                            and nodes[q].input[0] == nodes[q-1].output[0]):
                        yield nodes[i-1:q+1]
                        i = q+1
                        continue
                group = nodes[i-1:i+3]
                if (len(group) == 4 and group[1].op_type == 'DequantizeLinear'
                        and group[2].op_type in ('Add', 'Mul') and group[3].op_type == 'QuantizeLinear'
                        and all(uses[n.output[0]] == 1 for n in group[:3])
                        and {n.output[0] for n in group[:2]} == set(group[2].input)
                        and group[2].output[0] == group[3].input[0]):
                    # Add rounds its two ports differently. Take port order
                    # from the reader, independent of the DQ schedule. A
                    # broadcast multiplier must occupy the second port.
                    op = group[2]
                    first = group[0].output[0]
                    swap = first != op.input[0]
                    if op.op_type == 'Mul':
                        swap = values[first].type.tensor_type.shape != values[op.output[0]].type.tensor_type.shape
                    if swap:
                        group = [group[1], group[0], *group[2:]]
                    yield group
                    i += 3
                    continue
            if (node.op_type == 'QLinearConv' and uses[x] == 1 and i < len(nodes)
                    and not q31_rounding(node, values[x].type.tensor_type.elem_type)):
                flat = nodes[i]
                if (flat.op_type == 'Flatten' and flat.input[0] == x
                        and flat.output[0] in outputs and uses[flat.output[0]] == 1):
                    yield [node, flat]
                    i += 1
                    continue
            group = [node]
            if node.op_type in ('Flatten', 'Reshape', 'Transpose') and uses[x] == 1 and i < len(nodes):
                product = nodes[i]
                if (node.op_type == 'Transpose' and product.op_type == 'Reshape'
                        and product.input[0] == x and node.input[0] not in constants):
                    yield [node, product]
                    i += 1
                    continue
                if (calibrated and node.op_type != 'Transpose' and product.op_type == 'Softmax'
                        and product.input[0] == x):
                    yield [node, product]
                    i += 1
                    continue
                if calibrated and ((node.op_type == 'Flatten' and product.op_type in ('Gemm', 'MatMul')
                     and product.input[0] == x and product.input[1] in constants)
                    or (node.op_type == 'Transpose' and node.input[0] in constants
                        and product.op_type == 'MatMul' and product.input[1] == x)):
                    group.append(product)
                    i += 1
                    node, x = product, product.output[0]
            if calibrated and node.op_type == 'Conv':
                for op in ('Relu', 'MaxPool'):
                    if i == len(nodes) or uses[x] != 1:
                        break
                    after = nodes[i]
                    if after.op_type == op and after.input[0] == x:
                        group.append(after)
                        x = after.output[0]
                        i += 1
            elif calibrated and node.op_type == 'MatMul' and i < len(nodes) and uses[x] == 1:
                after = nodes[i]
                if ((node.input[1] in constants or len(group) == 2)
                        and after.op_type == 'Add' and x in after.input
                        and any(name in constants for name in after.input)):
                    group.append(after)
                    i += 1
            yield group
            continue
        if i < len(nodes) and uses[x] == 1 and x not in conversions:
            after = nodes[i]
            if ((node.op_type == 'MatMul' and formats[x].startswith('q')
                 and after.op_type == 'Relu' and list(after.input) == [x]
                 and formats[x] == formats[after.output[0]])
                    or (fuse and formats[x].startswith('q') and formats[after.output[0]].startswith('q')
                        and _matrix_pair(nodes, i, values, conversions))):
                yield [node, after]
                i += 1
                continue
        yield [node]


def _samples(path, inputs):
    import numpy as np

    data = np.load(path, allow_pickle=False)
    if isinstance(data, np.ndarray):
        if len(inputs) != 1:
            raise ValueError('supply an .npz archive keyed by ONNX input name')
        arrays = {next(iter(inputs)): data}
    else:
        with data:
            if set(data.files) != set(inputs):
                raise ValueError('expected one calibration array per input')
            arrays = {name: data[name] for name in inputs}
    if any(x.dtype != np.float32 or not x.size or not np.isfinite(x).all() for x in arrays.values()):
        raise ValueError('expected finite float32 calibration samples')
    return arrays


def _softmax(fragment, samples, *, half=False, propagate=False):
    from conv_onnx import _affine, scalar_affine, q31_rounding
    from import_onnx import softmax_width
    from onnx import TensorProto

    # A private Flatten or constant Reshape presents a single contiguous
    # row. Keep the original shape on the incoming device link.
    graph = fragment.graph
    if len(graph.input) != 1:
        raise ValueError('expected one logits tensor and constant parameters')
    source = graph.input[0]
    dims = tuple(d.dim_value for d in source.type.tensor_type.shape.dim)
    result = tuple(d.dim_value for d in graph.output[0].type.tensor_type.shape.dim)
    row = graph.node[0].op_type in ('Flatten', 'Reshape')
    encoded = graph.node[-1].op_type == 'QuantizeLinear'
    op = graph.node[-2 if encoded else -1]
    version = fragment.opset_import[0].version
    axis = next((a.i for a in op.attribute if a.name == 'axis'), 1 if version < 13 else -1)
    dtype = source.type.tensor_type.elem_type
    out_dtype = graph.output[0].type.tensor_type.elem_type
    signed = dtype == TensorProto.INT8
    q31 = encoded and q31_rounding(op, dtype)
    wide = version >= 21 and signed and q31 and out_dtype == TensorProto.INT16
    allowed = (TensorProto.UINT8, TensorProto.INT8) if encoded else (TensorProto.FLOAT,)
    if (dtype not in allowed or (out_dtype != dtype and not wide)
            or not dims or min(dims) <= 0 or result != ((1, math.prod(dims)) if row else dims)):
        raise ValueError('expected Softmax preserving the logits or a single contiguous row')
    cols = softmax_width(result, axis, version)
    if row and cols != result[1]:
        raise ValueError('expected a reduction over the entire row')
    if encoded:
        constants = {t.name: t for t in graph.initializer}

        def affine(node, code_type):
            if (len(node.input) != 3 or any(x not in constants for x in node.input[1:])
                    or any(a.name != 'axis' for a in node.attribute)):
                raise ValueError('expected fixed scalar Softmax quantization')
            return scalar_affine(*(constants[x] for x in node.input[1:]), dtype=code_type)

        scale, zero = affine(graph.node[-3], dtype)
        out_scale, out_zero = affine(graph.node[-1], out_dtype)
        if wide:
            import numpy as np
            if (out_zero != -32768
                    or np.float32(out_scale) not in (np.float32(1/65535), np.float32(1/65536))):
                raise ValueError('expected INT16 Softmax probability codes with scale 1/65535 or 1/65536 and zero point -32768')
        elif (out_scale, out_zero) != (1/256, -128 if signed else 0):
            raise ValueError('expected Softmax probability codes with scale 1/256 and the lowest code as zero point')
    elif not half:
        scale, zero = _affine(samples[source.name])
    if propagate:
        import numpy as np
        # Axis zero can contain multiple examples. Normalize each contiguous
        # reduction independently, retaining the ONNX output shape per example.
        logits = samples[source.name].reshape(-1, cols)
        exp = np.exp(logits - logits.max(axis=1, keepdims=True))
        probabilities = exp / exp.sum(axis=1, keepdims=True)
        samples[graph.output[0].name] = probabilities.reshape(-1, *result[1:])
    byte = 'i8' if signed else 'u8'
    cmd = ['compile', 'softmax' if half else 'softmax-' + byte, *map(str, dims)]
    if not half:
        cmd.extend((format(scale, '.9g'), str(zero)))
    cmd.append('row' if row else f'cols={cols}')
    if encoded:
        cmd.append('i16' if wide else byte)
        if q31:
            cmd.append('q31')
    return cmd, None


def _split_joins(graph, constants, values, formats):
    """Reduce wide joins in order so the planner sees the same typed subtrees."""
    from import_onnx import CONCAT_INPUTS
    from onnx import helper

    for i in reversed(range(len(graph.node))):
        n = graph.node[i]
        if n.op_type != 'Concat' or len(n.input) <= CONCAT_INPUTS:
            continue
        axis = next((a.i for a in n.attribute if a.name == 'axis'), 1)
        y = n.output[0]
        out = values[y].type.tensor_type
        shape = [d.dim_value for d in out.shape.dim]
        if not -len(shape) <= axis < len(shape) or any(x in constants for x in n.input):
            raise ValueError('expected a valid axis and runtime Concat inputs')
        inputs, parts = list(n.input), []
        while len(inputs) > CONCAT_INPUTS:
            # Each full group eliminates N-1 ports. Stop as soon as
            # the next join can read all remaining inputs directly.
            level = []
            pos = 0
            while pos+1 < len(inputs) and len(level) + len(inputs) - pos > CONCAT_INPUTS:
                extra = len(level) + len(inputs) - pos - CONCAT_INPUTS
                group = inputs[pos:pos+min(CONCAT_INPUTS, extra+1)]
                pos += len(group)
                name = f'{y}_join{len(parts)}'
                while name in values or name in constants:
                    name += '_'
                shape[axis] = sum(values[x].type.tensor_type.shape.dim[axis].dim_value for x in group)
                values[name] = helper.make_tensor_value_info(name, out.elem_type, shape)
                if formats is not None:
                    formats[name] = formats[y]
                parts.append(helper.make_node('Concat', group, [name], axis=axis))
                level.append(name)
            inputs = level + inputs[pos:]
        n.input[:] = inputs
        for part in reversed(parts):
            graph.node.insert(i, part)


def _code_ranges(graph, constants, values, literals):
    """A code-preserving operation unifies the affines on all its edges."""
    from conv_onnx import scalar_affine
    from onnx import TensorProto

    links, scales = {}, {}

    def bind(name, params):
        if len(params) != 2 or not all(t in constants for t in params):
            raise ValueError(f'expected constant image quantization on {name!r}')
        scale, zero = (constants[t] for t in params)
        dtype = values[name].type.tensor_type.elem_type if name in values else None
        if dtype not in (TensorProto.UINT8, TensorProto.INT8):
            raise ValueError(f'expected a byte tensor on {name!r}')
        pair = scalar_affine(scale, zero, dtype)
        if scales.setdefault(name, pair) != pair:
            raise ValueError(f'conflicting quantization on {name!r}')

    for n in graph.node:
        if n.op_type in ('Cast', 'Gather'):
            # Input and output codes may have independent affines.
            if n.op_type == 'Cast':
                links.setdefault(n.input[0], [])
            links.setdefault(n.output[0], [])
        if n.op_type in ('MaxPool', 'Concat', 'Identity', 'Flatten', 'Reshape', 'Pad', 'Transpose', 'Resize', 'Slice'):
            for x in n.input if n.op_type == 'Concat' else n.input[:1]:
                links.setdefault(x, []).append(n.output[0])
                links.setdefault(n.output[0], []).append(x)
    # A constant can be both an embedded operand and a public byte port.
    # Its original name carries the annotation after folding Identity.
    for port, t in literals.items():
        if t.data_type in (TensorProto.INT8, TensorProto.UINT8):
            links.setdefault(t.name, []).append(port)
            links.setdefault(port, []).append(t.name)
    for a in graph.quantization_annotation:
        params = {e.key: e.value for e in a.quant_parameter_tensor_names}
        if (a.tensor_name not in links or len(a.quant_parameter_tensor_names) != 2
                or set(params) != {'SCALE_TENSOR', 'ZERO_POINT_TENSOR'}):
            raise ValueError('expected scale and zero point annotations')
        bind(a.tensor_name, [params['SCALE_TENSOR'], params['ZERO_POINT_TENSOR']])
    if not links:
        return scales
    for n in graph.node:
        if n.op_type in ('QLinearConv', 'DequantizeLinear') and n.input[0] in links:
            bind(n.input[0], n.input[1:3])
        if n.op_type == 'QLinearConv' and n.output[0] in links:
            bind(n.output[0], n.input[6:8])
        elif (n.op_type == 'QuantizeLinear' and n.output[0] in links
              and n.output[0] in values
              and values[n.output[0]].type.tensor_type.elem_type in (TensorProto.UINT8, TensorProto.INT8)):
            bind(n.output[0], n.input[1:3])
    # Image kernels need a scale even for raw bytes. Propagate real units
    # throughout each connected component before assigning neutral units.
    pending = [n.output[0] for n in graph.node if n.op_type in ('MaxPool', 'Concat', 'Resize', 'Pad')
               and values[n.output[0]].type.tensor_type.elem_type in (TensorProto.INT8, TensorProto.UINT8)]
    pending.extend(scales)
    while pending:
        x = pending.pop()
        scales.setdefault(x, (1, 0))
        for y in links.get(x, ()):
            if y not in scales:
                pending.append(y)
            if scales.setdefault(y, scales[x]) != scales[x]:
                raise ValueError(f'incompatible quantization across {x!r} and {y!r}')
    return scales


def _image_pad(node, params, dtype):
    from onnx import helper, numpy_helper

    attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    if (attrs.pop('mode', b'constant') != b'constant' or attrs
            or len(node.input) not in (2, 3) or any(x and x not in params for x in node.input[1:])):
        raise ValueError('expected constant image padding')
    pads = numpy_helper.to_array(params[node.input[1]])
    fill = params.get(node.input[2]) if len(node.input) == 3 else None
    if (pads.shape != (8,) or pads[[0, 4]].any()
            or (fill is not None and (fill.dims or fill.data_type != dtype))):
        raise ValueError('expected channel or spatial padding and a scalar code')
    if (pads[1] or pads[5]) and (any(pads[[2, 3, 6, 7]]) or min(pads) < 0):
        raise ValueError('expected spatial or nonnegative channel padding')
    return [int(p) for p in pads], 0 if fill is None else numpy_helper.to_array(fill).item()


def _push_unsigned_cast(graph, constants, values):
    """Preserve low bits through private integer arithmetic and remove redundant casts."""
    import numpy as np
    from onnx import TensorProto, helper, numpy_helper

    pairs = {TensorProto.INT32: (TensorProto.UINT32, np.uint32),
             TensorProto.INT64: (TensorProto.UINT64, np.uint64)}
    readers = Counter(x for n in graph.node for x in n.input)
    readers.update(v.name for v in graph.output)
    taken = set(values) | set(constants) | {y for n in graph.node for y in n.output}
    by_out = {n.output[0]: n for n in graph.node if len(n.output) == 1}
    rewritten = {}

    def unsigned(const, src_type, dst_type):
        t_const = constants[const]
        key = (const, dst_type)
        if key not in rewritten:
            name = f'{const}_u'
            while name in taken:
                name += '_'
            taken.add(name)
            arr = numpy_helper.to_array(t_const).view(pairs[src_type][1])
            tensor = numpy_helper.from_array(arr, name)
            graph.initializer.append(tensor)
            constants[name] = tensor
            rewritten[key] = name
        return rewritten[key]

    def move_past_constant(n, mid, src, dst):
        p = by_out.get(mid)
        if (p is None or p.domain or readers[mid] != 1 or p.op_type not in ('Add', 'Sub', 'Mul')
                or p.attribute or p.metadata_props
                or len(p.input) != 2):
            return False
        a, b = p.input
        if (a in constants) == (b in constants):
            return False
        live, const = (b, a) if a in constants else (a, b)
        t_const = constants[const]
        if (live not in values or values[live].type.tensor_type.elem_type != src
                or not values[live].type.tensor_type.HasField('shape')
                or not values[mid].type.tensor_type.HasField('shape')
                or t_const.data_type != src
                or t_const.data_location or t_const.external_data or t_const.HasField('segment')):
            return False
        live_dims = [d.dim_value for d in values[live].type.tensor_type.shape.dim]
        mid_dims = [d.dim_value for d in values[mid].type.tensor_type.shape.dim]
        if live_dims != mid_dims:
            return False
        u_const = unsigned(const, src, dst)
        op_type = p.op_type
        p_inputs = [mid if x == live else u_const for x in p.input]
        p.op_type = 'Cast'
        p.input[:] = [live]
        del p.attribute[:]
        p.attribute.append(helper.make_attribute('to', dst))
        values[mid].type.tensor_type.elem_type = dst
        n.op_type = op_type
        n.input[:] = p_inputs
        del n.attribute[:]
        return True

    # Integer addition, subtraction and multiplication preserve the low
    # bits. Follow private operands back to a cast that can supply those
    # bits directly. Never move a producer ahead of one of its inputs.
    removed = set()
    for root in reversed(graph.node):
        if root.op_type != 'Cast' or root.domain or root.metadata_props or root.output[0] in removed:
            continue
        mid = root.input[0]
        if mid not in values:
            continue
        src = values[mid].type.tensor_type.elem_type
        dst = next((a.i for a in root.attribute if a.name == 'to'), None)
        if src not in pairs or pairs[src][0] != dst:
            continue
        if move_past_constant(root, mid, src, dst):
            continue
        pending, chain = [mid], []
        while pending:
            name = pending.pop()
            p = by_out.get(name)
            if (readers[name] != 1 or p is None or p.domain or p.metadata_props or
                    name not in values or values[name].type.tensor_type.elem_type != src):
                break
            if p.op_type == 'Cast':
                x = p.input[0]
                if x not in values or values[x].type.tensor_type.elem_type not in (
                        TensorProto.INT8, TensorProto.INT16, TensorProto.INT32, TensorProto.INT64,
                        TensorProto.UINT8, TensorProto.UINT16, TensorProto.UINT32, TensorProto.UINT64):
                    break
                chain.append((p, []))
                continue
            if p.op_type == 'ReduceSum':
                args = p.input[:1]
            elif p.op_type in ('Add', 'Sub', 'Mul') or p.op_type == 'MatMul' and src == TensorProto.INT32:
                args = p.input
            else:
                break
            if any(x in constants and (constants[x].data_type != src or constants[x].data_location or
                   constants[x].external_data or constants[x].HasField('segment')) for x in args):
                break
            chain.append((p, args))
            pending.extend(x for x in args if x not in constants)
        else:
            for p, args in chain:
                if p.op_type == 'Cast':
                    del p.attribute[:]
                    p.attribute.append(helper.make_attribute('to', dst))
                for i, x in enumerate(args):
                    if x in constants:
                        p.input[i] = unsigned(x, src, dst)
                values[p.output[0]].type.tensor_type.elem_type = dst
            chain[0][0].output[0] = root.output[0]
            removed.add(mid)
    if removed:
        kept = [n for n in graph.node if not (n.op_type == 'Cast' and n.input[0] in removed)]
        del graph.node[:]
        graph.node.extend(kept)


def _fold_image_padding(graph, constants, values, ranges):
    """A private border of real zeros can be part of the filter's read window."""
    from conv_onnx import _padding
    from onnx import helper

    pads = {n.output[0]: n for n in graph.node if n.op_type == 'Pad'}
    if not pads:
        return
    reads = Counter(x for n in graph.node for x in n.input)
    reads.update(v.name for v in graph.output)
    removed = set()
    for conv in graph.node:
        if conv.op_type != 'QLinearConv' or conv.input[0] not in pads:
            continue
        name = conv.input[0]
        pad = pads[name]
        if reads[name] != 1 or conv.input[3] not in constants:
            continue
        x = values[name].type.tensor_type
        widths, code = _image_pad(pad, constants, x.elem_type)
        if widths[1] or widths[5] or min(widths) < 0 or code != ranges[name][1]:
            continue
        attrs = {a.name: helper.get_attribute_value(a) for a in conv.attribute}
        steps = attrs.get('strides', [1, 1])
        shape = [d.dim_value for d in x.shape.dim]
        kernel = constants[conv.input[3]].dims
        if (len(shape) != 4 or len(kernel) != 4 or len(steps) != 2 or min(steps) <= 0
                or attrs.get('dilations', [1, 1]) != [1, 1]):
            continue
        border = _padding(attrs, shape[2:], kernel[2:], steps)
        if len(border) != 4 or 'pads' in attrs or min(border) < 0:
            continue
        combined = [a + widths[i] for a, i in zip(border, (2, 3, 6, 7))]
        if max(combined) > min(kernel[2:]) // 2:
            continue
        conv.input[0] = pad.input[0]
        del conv.attribute[:]
        conv.attribute.extend(helper.make_attribute(k, v) for k, v in dict(attrs, pads=combined).items())
        removed.add(name)
    if removed:
        kept = [n for n in graph.node if n.output[0] not in removed]
        del graph.node[:]
        graph.node.extend(kept)


# ONNX has no locality flag. Even a shape-preserving unary operation
# can read other elements (Hardmax) or generate random values.
_POINTWISE = {
    'Abs', 'Acos', 'Acosh', 'Add', 'Asin', 'Asinh', 'Atan', 'Atanh', 'Ceil', 'Celu',
    'Clip', 'Cos', 'Cosh', 'Div', 'Elu', 'Erf', 'Exp', 'Expm1', 'Floor', 'Gelu',
    'HardSigmoid', 'HardSwish', 'LeakyRelu', 'Log', 'Log1p', 'Max', 'Mean', 'Min',
    'Mish', 'Mul', 'Neg', 'Pow', 'PRelu', 'Reciprocal', 'Relu', 'Round', 'Selu',
    'Shrink', 'Sigmoid', 'Sign', 'Sin', 'Sinh', 'Softplus', 'Softsign', 'Sqrt',
    'Sub', 'Sum', 'Swish', 'Tan', 'Tanh', 'ThresholdedRelu',
}


def byte_regions(graph, version):
    """Keep private byte operations intact while lowering the surrounding math."""
    from onnx import TensorProto

    constants = {t.name: t for t in graph.initializer}
    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    readers = Counter(x for n in graph.node for x in n.input)
    readers.update(v.name for v in graph.output)

    def scalar_port(n, types=(TensorProto.INT8, TensorProto.UINT8)):
        x = n.input[0] if n.op_type == 'DequantizeLinear' else n.output[0]
        return (len(n.input) == 3 and x in values
                and values[x].type.tensor_type.elem_type in types
                and all(k in constants and not constants[k].dims for k in n.input[1:])
                and all(a.name == 'axis' for a in n.attribute))

    keep = set()
    for group in stages(graph, None, {}, readers, values, False, selecting=True):
        if len(group) <= 1:
            continue
        if group[0].op_type == 'Cast':
            # In particular, preserve the rounding after a byte image resize.
            keep.update(n.output[0] for n in group)
            continue
        if group[-1].op_type != 'QuantizeLinear' or any(p.key == 'sunstone.rounding'
                                                       for p in group[-1].metadata_props):
            continue
        dq = [n for n in group if n.op_type == 'DequantizeLinear']
        if not dq:
            continue
        ops = group[group.index(dq[0])+1:-1]
        q31 = any(t.key == 'sunstone.rounding' for n in group for t in n.metadata_props)
        softmax = len(dq) == 1 and len(ops) == 1 and ops[0].op_type == 'Softmax'
        out_types = ((TensorProto.INT8, TensorProto.UINT8, TensorProto.INT16)
                     if softmax and q31 else (TensorProto.INT8, TensorProto.UINT8))
        if not (all(map(scalar_port, dq)) and scalar_port(group[-1], out_types)):
            if q31:
                raise ValueError('expected scalar quantization for Q31 byte operation')
            continue
        if len(dq) == 2 or (len(ops) == 1 and ops[0].op_type in ('Softmax', 'GlobalAveragePool')):
            # Use the same layout, broadcast and scale checks as emission.
            # An unsupported shape can still run as individual typed operations.
            from onnx import helper
            local = {x for n in group for x in n.output}
            args = [x for n in group for x in n.input if x and x not in local]
            part = helper.make_graph(group, 'byte', [values[x] for x in args if x not in constants],
                                     [values[group[-1].output[0]]],
                                     [constants[x] for x in dict.fromkeys(args) if x in constants])
            try:
                _encoded(helper.make_model(part, opset_imports=[helper.make_opsetid('', version)]), values, {})
            except ValueError:
                if q31:
                    raise
                continue
        elif any(n.op_type not in _POINTWISE or
                 any(k in constants and math.prod(constants[k].dims) != 1 for k in n.input) for n in ops):
            continue
        keep.update(n.output[0] for n in group)
    return keep


def _byte_unary(graph, version):
    """Lower one quantization interval, retaining every observed rounding boundary."""
    import numpy as np
    from onnx import TensorProto, helper, numpy_helper
    from conv_onnx import scalar_affine

    const = {t.name: t for t in graph.initializer}

    def port(value, node):
        t = value.type.tensor_type
        if (t.elem_type not in (TensorProto.UINT8, TensorProto.INT8)
                or len(node.input) != 3 or any(a.name != 'axis' for a in node.attribute)
                or any(v not in const for v in node.input[1:])):
            raise ValueError('expected byte tensors with constant scalar quantization')
        s, z = scalar_affine(*(const[v] for v in node.input[1:]), dtype=t.elem_type)
        return ('i8' if t.elem_type == TensorProto.INT8 else 'u8'), [format(s, '.9g'), str(z)]

    if len(graph.input) != 1:
        raise ValueError('expected one byte input')
    src, dst = [[d.dim_value for d in p.type.tensor_type.shape.dim] for p in (graph.input[0], graph.output[0])]
    x, before = port(graph.input[0], graph.node[0])
    y, after = port(graph.output[0], graph.node[-1])
    ops = graph.node[1:-1]
    if len(ops) == 1 and ops[0].op_type == 'GlobalAveragePool':
        if len(src) != 4 or src[0] != 1 or dst != [*src[:2], 1, 1] or x != y or ops[0].attribute:
            raise ValueError('expected a global mean on one byte image')
        rounding = [p.value for p in ops[0].metadata_props if p.key == 'sunstone.rounding']
        if rounding:
            if rounding != ['away'] or before != after:
                raise ValueError('expected average pooling with equal quantization')
            return ['compile', 'avgpool-'+x, *map(str, src[:0:-1]), *before], None
        return ['compile', 'mean-'+x, *map(str, src[:0:-1]), *before, *after], None
    if any(p.key == 'sunstone.rounding' for n in graph.node for p in n.metadata_props):
        raise ValueError('expected ONNX rounding in a byte expression')
    if src != dst or not src or min(src) <= 0:
        raise ValueError('expected a shape-preserving quantization interval')
    if x == y and not ops:
        return ['compile', 'join-'+x, *after, '0', str(len(src)), *before, *map(str, src)], None
    if (len(ops) == 1 and ops[0].op_type == 'Sigmoid' and x == y
            and after == ['0.00390625', '-128' if y == 'i8' else '0']):
        return ['compile', 'sigmoid-'+x, *before, *map(str, src)], None

    # A byte has a finite domain. Compile the actual expression for each
    # raw byte, then round once at QuantizeLinear. No samples are needed.
    v = np.arange(256, dtype='u1').view('i1' if x == 'i8' else 'u1').astype('f4')
    v = (v - int(before[1])) * np.float32(before[0])
    if ops:
        from onnx.reference import ReferenceEvaluator

        feeds = {graph.node[0].output[0]: v}
        for op in ops:
            if op.op_type not in _POINTWISE or op.domain:
                raise ValueError(f'unsupported byte operation {op.op_type}')
            if op.op_type in ('Clip', 'PRelu') and op.input[0] in const:
                raise ValueError(f'expected runtime data as the first input of {op.op_type}')
            for name in op.input:
                if name in const:
                    t = const[name]
                    if t.data_type != TensorProto.FLOAT or math.prod(t.dims) != 1:
                        raise ValueError('expected a scalar float32 constant')
                    feeds[name] = numpy_helper.to_array(t).reshape(())
        if any(not np.isfinite(a).all() for a in feeds.values()):
            raise ValueError('expected finite byte expression inputs')
        # A standalone NodeProto uses the latest opset, which would lose
        # older semantics such as Clip bounds supplied as attributes.
        expr = helper.make_graph(ops, 'pointwise', [], [])
        with np.errstate(all='ignore'):
            results = ReferenceEvaluator(expr, opsets={'': version}).run([n.output[0] for n in ops], feeds)
        if any(a.shape != (256,) or a.dtype != np.float32 or not np.isfinite(a).all() for a in results):
            raise ValueError('expected a finite float32 value per byte')
        v = results[-1]
    lower = -128 if y == 'i8' else 0
    codes = np.clip(np.rint(v / np.float32(after[0])) + int(after[1]), lower, lower+255)
    data = codes.astype('i1' if y == 'i8' else 'u1').tobytes()
    return ['compile', 'lookup', x, *before, y, *after, *map(str, src)], data


def _byte_cast(graph, ranges):
    from conv_onnx import _codes_fit
    from onnx import TensorProto, helper, numpy_helper

    def attrs(n):
        return {a.name: helper.get_attribute_value(a) for a in n.attribute}

    def byte(v):
        t = v.type.tensor_type
        if t.elem_type not in (TensorProto.INT8, TensorProto.UINT8):
            raise ValueError('expected a byte tensor')
        scale, zero = ranges.get(v.name, (1, 0))
        return ['i8' if t.elem_type == TensorProto.INT8 else 'u8', format(scale, '.9g'), str(zero)]

    if len(graph.input) != 1:
        raise ValueError('expected one runtime byte input')
    x, y = graph.input[0], graph.output[0]
    before, after = byte(x), byte(y)
    src, dst = [[d.dim_value for d in v.type.tensor_type.shape.dim] for v in (x, y)]
    params = {t.name: t for t in graph.initializer}
    first, second = graph.node[:2]
    if second.op_type == 'Gather':
        # ONNX negative indices select the last 128 entries in a 256-entry
        # table. The raw byte bit pattern already gives the correct index.
        table = params.get(second.input[0])
        if (not src or min(src) <= 0 or src != dst or table is None or list(table.dims) != [256]
                or not _codes_fit(table, y.type.tensor_type.elem_type)
                or attrs(first).get('to') not in (TensorProto.INT32, TensorProto.INT64)
                or attrs(second).get('axis', 0) not in (0, -1)):
            raise ValueError('expected a 256-entry byte table indexed by input codes')
        return ['compile', 'lookup', *before, *after, *map(str, src)], numpy_helper.to_array(table).tobytes()

    # sign(r)*0.5 followed by truncation preserves both positive and
    # negative ties, including those far from the quantization zero.
    cast, resize, sign, mul, add, out = graph.node
    half = params.get(mul.input[1])
    if (len(src) != 4 or src[0] != 1 or min(src) <= 0 or dst != [1, src[1], 2*src[2], 2*src[3]]
            or before != after or attrs(cast).get('to') != TensorProto.FLOAT
            or attrs(resize) != dict(axes=[2, 3], mode=b'linear', coordinate_transformation_mode=b'half_pixel')
            or len(resize.input) != 4 or list(resize.input[:3]) != [cast.output[0], '', '']
            or resize.input[3] not in params or numpy_helper.to_array(params[resize.input[3]]).tolist() != dst[2:]
            or list(sign.input) != list(resize.output) or mul.input[0] != sign.output[0]
            or half is None or half.dims or numpy_helper.to_array(half).item() != 0.5
            or list(add.input) != [resize.output[0], mul.output[0]] or out.input[0] != add.output[0]):
        raise ValueError('expected a 2x half-pixel resize with ties away from zero')
    return ['compile', 'bilinear-'+before[0], *map(str, src[:0:-1]+dst[:1:-1]), *before[1:]], None


def _encoded(fragment, values, ranges):
    from import_onnx import compile_args
    from onnx import TensorProto, helper

    graph = fragment.graph
    node = graph.node[0]
    if node.op_type == 'Cast' and len(graph.node) > 1:
        return _byte_cast(graph, ranges)
    if node.op_type == 'Pad' and len(graph.node) == 1:
        x = graph.input[0].type.tensor_type
        dims = [d.dim_value for d in x.shape.dim]
        if (len(graph.input) != 1 or len(dims) != 4 or dims[0] != 1 or min(dims) <= 0
                or x.elem_type not in (TensorProto.INT8, TensorProto.UINT8)):
            raise ValueError('expected one byte image')
        pads, value = _image_pad(node, {t.name: t for t in graph.initializer}, x.elem_type)
        scale, zero = ranges.get(node.output[0], (1, 0))
        suffix = '-i8' if x.elem_type == TensorProto.INT8 else '-u8'
        _, c, h, w = dims
        if not pads[1] and not pads[5]:
            cmd = 'windows'
            shape = (w, h, c, w+pads[3]+pads[7], h+pads[2]+pads[6], 1, 1, 1, 1, pads[3], pads[2])
        else:
            cmd, shape = 'channels', (w, h, c, pads[1], pads[5])
        return ['compile', cmd+suffix, *map(str, shape), format(scale, '.9g'), str(zero), str(value)], None
    if node.op_type == 'Concat' and len(graph.node) == 1:
        from import_onnx import concat_args
        return concat_args(graph, fragment.opset_import[0].version, None, ranges.get(node.output[0], (1, 0)))
    if node.op_type in ('MaxPool', 'Resize') and len(graph.node) == 1:
        dims = [tuple(d.dim_value for d in v.type.tensor_type.shape.dim) for v in (*graph.input, *graph.output)]
        if len(graph.input) != 1 or node.input[0] != graph.input[0].name:
            raise ValueError('expected one runtime image')
        dtype = graph.input[0].type.tensor_type.elem_type
        if (len(dims) != 2 or dtype not in (TensorProto.INT8, TensorProto.UINT8)
                or graph.output[0].type.tensor_type.elem_type != dtype
                or any(len(d) != 4 or min(d) <= 0 for d in dims)):
            raise ValueError('expected statically shaped byte images')
        suffix = '-i8' if dtype == TensorProto.INT8 else '-u8'
        # Raw ONNX integer tensors have no implicit rescaling.
        scale, zero = ranges.get(node.output[0], (1, 0))
        q = [format(scale, '.9g'), str(zero)]
        if node.op_type == 'Resize':
            from import_onnx import reindex
            attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
            cmd, _ = reindex(graph, dims, attrs)
            return ['compile', 'resize'+suffix, *cmd[2:], *q], None
        from windows import byte_pool
        pool = byte_pool(node, dims[0])
        if not pool:
            raise ValueError('expected a square byte max pool with stride one or two')
        _, c, h, w = dims[0]
        return ['compile', 'maxpool'+suffix, str(w), str(h), str(c), *map(str, pool), *q], None
    if graph.node[-1].op_type == 'QuantizeLinear':
        if (len(graph.node) >= 3 and graph.node[-3].op_type == 'DequantizeLinear'
                and graph.node[-2].op_type == 'Softmax'):
            return _softmax(fragment, None)
        if len(graph.node) == 4 and graph.node[1].op_type == 'DequantizeLinear':
            return compile_args(fragment, None)
        if node.op_type == 'DequantizeLinear':
            return _byte_unary(graph, fragment.opset_import[0].version)
    if graph.node[0].op_type != 'QLinearConv':
        types = ', '.join(TensorProto.DataType.Name(v.type.tensor_type.elem_type) for v in graph.input)
        ops = ' -> '.join(n.op_type for n in graph.node)
        raise ValueError(f'no native lowering for {ops} ({types}) producing {graph.output[0].name!r}')
    if len(graph.node) == 1:
        return compile_args(fragment, None, packed=True)
    # A terminal Flatten may expose the logits of a pointwise projection
    # as a vector. Retain the original NCHW storage at the incoming link.
    target = graph.output[0].type.tensor_type
    logits = values[graph.node[0].output[0]]
    shape = [d.dim_value for d in logits.type.tensor_type.shape.dim]
    if (shape[2:] != [1, 1] or [d.dim_value for d in target.shape.dim] != shape[:2]):
        raise ValueError('expected one output vector of class codes')
    del graph.node[-1]
    graph.output[0].CopyFrom(logits)
    cmd, data = compile_args(fragment, None)
    signed = cmd[1] == 'conv-i8'
    end = 10 if signed else 12
    if cmd[2:4] != ['1', '1'] or cmd[end:] != ['1', '0', '1']:
        raise ValueError('expected a pointwise projection of a single pixel')
    return ['compile', 'classifier-i8' if signed else 'classifier', *cmd[2:end]], data


def _calibrated(fragment, operands, samples, positions, storage, propagate, half_output):
    """Return the command and the input and output storage kinds of the stage."""
    import numpy as np
    from conv_onnx import _affine
    from import_onnx import compile_args
    from quantize import fraction

    graph = fragment.graph
    op = graph.node[0].op_type
    y = graph.output[0].name
    if not operands:
        raise ValueError('expected a runtime operand')
    if graph.node[-1].op_type == 'Softmax':
        half = storage.get(operands[0], 'u8') != 'u8'
        stage = _softmax(fragment, samples, half=half, propagate=propagate)
        return stage, 'f16' if half else 'u8', 'f16'
    if op in ('Flatten', 'Conv', 'AveragePool', 'GlobalAveragePool'):
        return compile_args(fragment, None, calibration=samples), 'u8', 'u8'
    for x in operands:
        if op not in ('Add', 'Sub') and x not in positions:
            positions[x] = fraction(samples[x])
    if op in ('Gemm', 'Transpose') or (op == 'MatMul' and len(operands) == 1):
        return compile_args(fragment, None, calibration=samples, positions=positions), 'q', 'q'
    if op == 'Relu':
        x = operands[0]
        samples[y] = np.maximum(samples[x], 0)
        positions[y] = positions[x]
    elif op in ('MatMul', 'Mul', 'Add', 'Sub') and len(operands) == 2:
        a, b = operands
        left, right = samples[a], samples[b]
        # Calibration concatenates examples along axis zero. Restore their
        # boundaries before broadcasting, keeping the sample axis outermost
        # even when ONNX right-aligns operands of different ranks.
        rank = max(left.ndim, right.ndim)
        rows = [v.type.tensor_type.shape.dim[0].dim_value for v in graph.input]

        def examples(data, count):
            if not count or len(data) % count:
                raise ValueError(f'{op} calibration needs complete tensors')
            padding = (1,) * (rank - data.ndim)
            return data.reshape(-1, *padding, count, *data.shape[1:])

        with np.errstate(over='raise', invalid='raise'):
            operation = {'MatMul': np.matmul, 'Mul': np.multiply, 'Add': np.add, 'Sub': np.subtract}[op]
            # Independent rows need no complete batch when paired one to
            # one or multiplied by a single shared matrix.
            paired = (left.ndim == right.ndim and rows[0] == rows[1] and len(left) == len(right)
                      and (op != 'MatMul' or rank > 2))
            if paired or (op == 'MatMul' and right.ndim == 2 and len(right) == rows[1]):
                samples[y] = operation(left, right)
            else:
                result = operation(examples(left, rows[0]), examples(right, rows[1]))
                samples[y] = result.reshape(-1, *result.shape[2:])
        if op in ('Add', 'Sub'):
            # A residual between byte images can stay on the native Add path.
            dims = [tuple(d.dim_value for d in v.type.tensor_type.shape.dim) for v in graph.input]
            if (op == 'Add' and dims[0] == dims[1] and len(dims[0]) == 4 and dims[0][0] == 1
                    and any(storage.get(x) == 'u8' for x in operands)):
                cmd = ['compile', 'add-u8', *map(str, dims[0][:0:-1])]
                for x in (a, b, y):
                    scale, zero = _affine(samples[x])
                    cmd.extend((format(scale, '.9g'), str(zero)))
                return (cmd, None), 'u8', 'u8'
            # A large negative mask must not determine the precision of
            # every unmasked score. Softmax accepts the half sum directly.
            if any(np.abs(samples[x]).max() >= 65520 for x in ((a, b, y) if half_output else (a, b))):
                raise ValueError(f'{op} calibration exceeds finite binary16 range')
            if half_output:
                return compile_args(fragment, 'f16,f16,f16'), 'f16', 'f16'
            positions[y] = fraction(samples[y])
            return compile_args(fragment, f'f16,f16,q{positions[y]}'), 'f16', 'q'
        positions[y] = fraction(samples[y])
        if op == 'MatMul':
            positions[y] = min(positions[y], positions[a] + positions[b])
    else:
        raise ValueError(f'unsupported calibrated stage {op}')
    return compile_args(fragment, ','.join(f'q{positions[x]}' for x in operands + [y])), 'q', 'q'


def _direct_cast(first, last):
    """A cast through a wider integer preserves the low bits of the final code."""
    from tensor_ops import _INTEGER
    a, b, c = first[2], first[3], last[3]
    if b != last[2] or a == c or not {a, b, c} <= _INTEGER - {'bool'}:
        return None
    wa, wb, wc = (int(t[1:]) for t in (a, b, c))
    if wb < max(wa, wc) or (wa < wc < wb and a[0] != b[0]):
        return None
    # One optional affine describes the byte endpoint of the direct cast.
    i = first.index('affine') if 'affine' in first else len(first)
    j = last.index('affine') if 'affine' in last else len(last)
    if first[4:i] != last[4:j]:
        return None
    if i < len(first) and (wa != 8 or wc == 8 or j < len(last)):
        return None
    if j < len(last) and (wc != 8 or wa == 8):
        return None
    return ['compile', 'cast', a, c, *first[4:], *last[j:]]


def _promote_unsigned(stages, ports, uses, public, protected=()):
    """Move a sign flip through a private region when every edge permits it."""
    from quantize import SIGN_FLIP

    # Each operation below can change all of its byte ports together.
    # The indices name zero points in the compiler command.
    offsets = {'channels-i8': (8, 9), 'maxpool-i8': (9,), 'resize-i8': (8,),
               'slice-i8': (8,),
               'transpose-i8': (3,), 'concat-i8': (3,)}
    stores = {'depthwise-i8', 'depthwise5-i8', 'dot-i8'}
    requant = {'requant-i8': 6, 'conv-requant-i8': 17}
    blocked = set(public).union(protected)
    saving, links, outputs = set(), {}, set()
    for (cmd, data), args in zip(stages, ports, strict=True):
        op, y = cmd[1], args[-1]
        outputs.add(y)
        if op in offsets or op in ('add-i8-q31', 'mul-i8-q31'):
            # A star connects all operands in linear space, even for Concat.
            for x in args[:-1]:
                links.setdefault(x, []).append(y)
                links.setdefault(y, []).append(x)
        elif op == 'lookup' and data is not None and len(data) == 256:
            x = args[0]
            if cmd[2] != 'i8':
                blocked.add(x)
            if cmd[5] != 'i8':
                blocked.add(y)
            if (cmd[2] == 'i8' and cmd[5] == 'u8' and data == SIGN_FLIP
                    and cmd[3] == cmd[6] and int(cmd[4]) + 128 == int(cmd[7])
                    and y not in public and uses.get(y, 0)):
                saving.add(x)
        else:
            blocked.update(args[:-1])
            if op not in requant and (op not in stores or cmd[-1] == 'out-u8'):
                blocked.add(y)

    keep, seen = set(), set()
    for root in saving:
        if root in seen:
            continue
        group, stack = set(), [root]
        while stack:
            x = stack.pop()
            if x not in group:
                group.add(x)
                stack.extend(links.get(x, ()))
        seen.update(group)
        if group <= outputs and group.isdisjoint(blocked):
            keep.update(group)

    if not keep:
        return stages
    updated = list(stages)
    for i, ((cmd, data), args) in enumerate(zip(stages, ports, strict=True)):
        if not any(x in keep for x in args):
            continue
        cmd = list(cmd)
        op = cmd[1]
        if op == 'lookup':
            if args[0] in keep:
                cmd[2], cmd[4] = 'u8', str(int(cmd[4]) + 128)
                data = data[128:] + data[:128]
            if args[-1] in keep:
                cmd[5], cmd[7] = 'u8', str(int(cmd[7]) + 128)
                data = data.translate(SIGN_FLIP)
        elif op in stores:
            cmd[-1:] = [str(int(cmd[-1]) + 128), 'out-u8']
        else:
            cmd[1] = op.replace('-i8', '-u8')
            if op in requant:
                positions = (requant[op],)
            elif op in offsets:
                positions = offsets[op]
            else:
                end = len(cmd) - (cmd[-1] == 'channel')
                positions = (end - 5, end - 3, end - 1)
            for j in positions:
                cmd[j] = str(int(cmd[j]) + 128)
        updated[i] = cmd, data
    return updated


def _combine(compiler, stages, ports, uses, public=(), protected=()):
    """Keep the linked operations if the device declines a combined job."""
    from quantize import SIGN_FLIP
    stages = _promote_unsigned(stages, ports, uses, public, protected)
    identity = bytes(range(256))
    result, names, encoded, conversions, aliases = [], [], {}, {}, {}
    for (cmd, data), args in zip(stages, ports, strict=True):
        if aliases:
            args = [aliases.get(x, x) for x in args[:-1]] + [args[-1]]
        # A signed filter or requantize followed by an exact sign-bit flip can
        # use the unsigned store directly. Fan-out and public outputs keep their bytes.
        if (cmd[1:3] == ['lookup', 'i8'] and cmd[5] == 'u8' and result and result[-1]
                and names[-1][-1] == args[0] and uses[args[0]] == 1
                and cmd[3] == cmd[6] and int(cmd[4]) + 128 == int(cmd[7]) and data == SIGN_FLIP):
            previous, weights = result[-1]
            if previous[1] in ('depthwise-i8', 'depthwise5-i8', 'dot-i8') and previous[-2:] == cmd[3:5]:
                result[-1] = ([*previous[:-2], *cmd[6:8], 'out-u8'], weights)
                names[-1] = [names[-1][0], args[-1]]
                continue
            if previous[1] in ('requant-i8', 'conv-requant-i8'):
                scale = 5 if previous[1] == 'requant-i8' else 16
                if previous[scale:scale+2] == cmd[3:5]:
                    store = previous.copy()
                    store[1] = store[1].replace('-i8', '-u8')
                    store[scale:scale+2] = cmd[6:8]
                    result[-1] = (store, weights)
                    names[-1] = [names[-1][0], args[-1]]
                    continue
        # Compose consecutive private 256-entry byte lookups into one table,
        # eliding private identity lookups when opposite sign flips cancel.
        if (cmd[1] == 'lookup' and result and result[-1] and names[-1][-1] == args[0]
                and uses[args[0]] == 1 and result[-1][0][1] == 'lookup'
                and result[-1][0][5:8] == cmd[2:5] and result[-1][0][8:] == cmd[8:]
                and result[-1][1] is not None and data is not None
                and len(result[-1][1]) == 256 and len(data) == 256):
            prev_cmd, prev_table = result.pop()
            cmd, data = [*prev_cmd[:5], *cmd[5:]], prev_table.translate(data)
            args = [names.pop()[0], args[-1]]
        if (cmd[1] == 'lookup' and cmd[2:5] == cmd[5:8] and data == identity
                and args[-1] not in public):
            aliases[args[-1]] = args[0]
            uses[args[0]] += uses[args[-1]] - 1
            continue
        if (cmd[1] == 'cast' and result and result[-1] and names[-1][-1] == args[0]
                and uses[args[0]] == 1 and result[-1][0][1] == 'cast'):
            direct = _direct_cast(result[-1][0], cmd)
            if direct:
                result[-1] = (direct, None)
                names[-1] = [names[-1][0], args[-1]]
                continue
        # A shape-only move changes the public extents of the adjacent NT
        # command. Its tile geometry depends only on the packed element count.
        if cmd[1] in ('transpose', 'transpose-i8', 'transpose-u8'):
            p = 3 if cmd[1] == 'transpose' else 4
            if (result and result[-1] and names[-1][-1] == args[0]
                    and uses[args[0]] == 1 and result[-1][0][1:p] == cmd[1:p]):
                prev = result[-1][0]
                before, after = p + 2 + int(prev[p + 1]), p + 2 + int(cmd[p + 1])
                stop = prev.index('blocks') if 'blocks' in prev else len(prev)
                reshape_prev = prev[p] == '1' and 'blocks' not in prev
                reshape_next = cmd[p] == '1' and 'blocks' not in cmd
                if prev[before:stop] == cmd[p + 2:after] and (reshape_prev or reshape_next):
                    if reshape_prev:
                        cmd = [*cmd[:p + 1], *prev[p + 1:before], *cmd[after:]]
                    else:
                        cmd = [*prev[:before], *cmd[after:], *prev[stop:]]
                    args = [names.pop()[0], args[-1]]
                    result.pop()
            after = p + 2 + int(cmd[p + 1])
            if (cmd[p] == '1' and 'blocks' not in cmd and cmd[p + 2:after] == cmd[after:]
                    and args[-1] not in public):
                aliases[args[-1]] = args[0]
                uses[args[0]] += uses[args[-1]] - 1
                continue
        # Write each private conversion directly to its final range.
        # A shared value must retain its own rounded buffer.
        if cmd[1] in ('join-u8', 'join-i8') and uses[args[-1]] == 1:
            conversions[args[-1]] = len(result)
        if cmd[1] in ('concat-u8', 'concat-i8') and any(x in conversions for x in args[:-1]):
            axis, rank = map(int, cmd[4:6])
            candidate = ['compile', 'join'+cmd[1][-3:], *cmd[2:6]]
            sources = []
            removed = []
            for i, x in enumerate(args[:-1]):
                dims = cmd[6+i*rank:6+(i+1)*rank]
                before = cmd[2:4]
                if x in conversions:
                    j = conversions[x]
                    source = result[j][0]
                    if source[2:4] != before or source[8:] != dims:
                        raise ValueError('incompatible conversion before concatenation')
                    before, x = source[6:8], names[j][0]
                    removed.append(j)
                candidate.extend([*before, *dims])
                sources.append(x)
            if all(d == '1' for d in cmd[6:6+axis]):
                model = try_encode(compiler, candidate, None)
                if model:
                    for j in removed:
                        result[j] = None
                    cmd, args = candidate, [*sources, args[-1]]
                    encoded[len(result)] = model
        if (cmd[1] in ('channels-i8', 'channels-u8') and result and result[-1]
                and names[-1][-1] == args[0] and uses[args[0]] == 1):
            merged = padded_filter(compiler, result[-1], cmd)
            if merged:
                result[-1], encoded[len(result)-1] = merged
                names[-1] = [names[-1][0], args[-1]]
                continue
        # A positive affine preserves order through rounding and saturation.
        if (cmd[1] == 'maxpool-u8' and result and names[-1][-1] == args[0]
                and uses[args[0]] == 1 and result[-1][0][1] == 'conv'):
            previous, weights = result[-1]
            mode = {('2', '2', '0'): 'maxpool', ('3', '2', '1'): 'maxpool3'}.get(tuple(cmd[5:8]))
            if mode and (len(previous) == 12 or len(previous) == 15 and previous[14] == '1'):
                geometry = previous[12:] or ['3', '0', '1']
                candidate = [*previous[:12], *geometry, '1', mode]
                model = try_encode(compiler, candidate, weights)
                if model:
                    result[-1] = (candidate, weights)
                    names[-1] = [names[-1][0], args[-1]]
                    encoded[len(result)-1] = model
                    continue
        result.append((cmd, data))
        names.append(args)
    kept = [i for i, stage in enumerate(result) if stage is not None]
    return ([result[i] for i in kept], [names[i] for i in kept],
            {k: encoded[i] for k, i in enumerate(kept) if i in encoded})


def _images(compiler, stages, start, encoded):
    """Prefer a single launch, then a shared row band over channel splits."""
    payloads, banks, splits = [], {}, {}
    for i, (cmd, data) in enumerate(stages):
        if start + i in encoded:
            payloads.append(encoded.pop(start + i))
            continue
        if cmd[1] not in ('conv', 'conv-i8') or cmd[-1] in ('maxpool', 'maxpool3'):
            payloads.append(subprocess.check_output([compiler, *cmd], input=data))
            continue
        height = int(cmd[3])
        geometry = cmd[10 if cmd[1] == 'conv-i8' else 12:]
        kernel, stride = (int(geometry[0]), int(geometry[2])) if geometry else (3, 1)
        model = try_encode(compiler, cmd, data)
        if kernel in (1, 3) and kernel >= stride and (not model or len(sections_of(model)[7]) > 192):
            # Remove only whole strides, retaining the real bottom pad.
            rows = kernel + (height - kernel) % stride
            short = rows < height and try_encode(compiler, [*cmd[:3], str(rows), *cmd[4:]], data)
            if short and len(sections_of(short)[7]) == 192:
                if model:
                    splits[i] = model
                banks[i] = (height - rows, (height - rows) // stride)
                model = short
        if not model:
            raise ValueError('cannot encode convolution or its filter window')
        payloads.append(model)

    # A row bank needs a private neighbour. Keep the legal full-plane
    # splits if no such partition exists, without re-encoding them.
    if splits:
        layers = [Layer(sections_of(p), int(stages[i][0][3]) if i in banks else None)
                  for i, p in enumerate(payloads)]
        try:
            partition(layers)
        except ValueError:
            for i, full in splits.items():
                payloads[i] = full
                del banks[i]
    return payloads, banks


def _ports(compiler, payloads, operands, banks=()):
    """Compare every named tensor as the runtime does, ignoring local port names."""
    tensors = {}
    compact = []
    # Inspect each binary once. Check its bindings separately at every use.
    unique = dict.fromkeys(payloads)
    data = b''.join(part for p in unique for part in (struct.pack('<I', len(p)), p))
    reports = subprocess.check_output([compiler, 'inspect'], input=data).decode('ascii').split('\n\n')
    by_model = dict(zip(unique, reports, strict=True))
    for i, (names, model) in enumerate(zip(operands, payloads, strict=True)):
        report = by_model[model]
        for name, line in zip(names, report.splitlines()[1:], strict=True):
            fields = dict(field.split('=') for field in line.split()[1:])
            if i in banks:
                sizes = fields['sizes'].split(',')
                # The source bank removed one stride per output row.
                sizes[1] = str(int(sizes[1]) + banks[i][name != names[0]])
                fields['sizes'] = ','.join(sizes)
                fields['bytes'] = str(math.prod(map(int, sizes)))
                del fields['allocation']
                compact.append((name, fields))
                continue
            if 'allocation' not in fields or tensors.setdefault(name, fields) != fields:
                raise ValueError(f'incompatible device tensor for {name!r}')
    # A short depthwise bank supplies filters only. The adjacent full
    # tensors must still agree on every dimension and the exact affine.
    for name, fields in compact:
        if not fields.items() <= tensors.setdefault(name, fields).items():
            raise ValueError(f'incompatible strip tensor for {name!r}')
    return tensors


def _fuse(compiler, payloads, ports, tensors, x, y, banks, add, stages, rgb):
    """Keep a single image chain inside the device. No value may escape early."""
    previous = x
    fmt = tensors[x]['format']
    for names in ports:
        if names[:-1] != [previous] or fmt not in ('2', '3') or tensors[names[-1]]['format'] != fmt:
            raise ValueError('fusion requires a linear chain of images with the same byte type')
        previous = names[-1]
    if previous != y:
        raise ValueError('fusion requires the final stage to be the model output')
    layers = []
    for i, payload in enumerate(payloads):
        fields = sections_of(payload)
        height = int(tensors[ports[i][0]]['sizes'].split(',')[1]) if i in banks else None
        layers.append(Layer(fields, height))
    for i in range(1, len(layers)-1):
        layers[i].split_filters(compiler, *stages[i])
    program = Vision()
    if len(layers) == 1:
        program.conv(layers[0].fields, 0, 0)
    else:
        program.chain(layers, add and add[1], secondary=bool(add and add[2]))
    if program.residual:
        y = add[0]
    input_scale, = struct.unpack_from('<I', layers[0].fields[1], 40)
    output = add[1] if program.residual else layers[-1].fields
    output_scale, = struct.unpack_from('<I', output[2], 40)
    result = program.compile(compiler, input_scale, output_scale, int(tensors[y]['rank']),
                             rgb=rgb, optional=not (banks or rgb))
    return result, y


def _external(compiler, result, tensors, x, y, rgb):
    if x in rgb:
        # The graph exposes NHWC. Inspect reports dimensions fastest first.
        w, h, c, *rest = tensors[x]['sizes'].split(',')
        tensors[x]['sizes'] = ','.join((c, w, h, *rest))
    for name, actual in _ports(compiler, [result], [[x, y]]).items():
        if not tensors[name].items() <= actual.items():
            raise ValueError('fusion changed the external image format')
        tensors[name] = actual
    if x in rgb:
        original = rgb.pop(x)
        tensors[original] = tensors.pop(x)
        x = original
    return [x, y]


def _lower(compiler, stages, ports, uses, fuse, rgb, compiled, public=()):
    """Join only private image edges. Preserve fan-out and typed queue ports."""
    encoded = {}
    if fuse:
        stages, ports, uses = stages.copy(), ports.copy(), uses.copy()
        prepared = pad_skips(compiler, stages, ports, uses)
        stages, ports, encoded = _combine(compiler, stages, ports, uses, public, prepared)
        encoded.update((i, prepared[p[-1]]) for i, p in enumerate(ports) if p[-1] in prepared)
    payloads, banks, chains = [], {}, []
    start = 0
    while start < len(stages):
        end = start + 1
        kind = stages[start][0][1]
        if fuse and kind in ('conv', 'conv-i8'):
            classifier = 'classifier' if kind == 'conv' else 'classifier-i8'
            while (end < len(stages) and stages[end][0][1] in (kind, classifier)
                   and uses[ports[end-1][-1]] == 1 and ports[end][0] == ports[end-1][-1]):
                end += 1
        if end == start + 1 and start in encoded:
            payloads.append(encoded.pop(start))
        elif kind in ('add-i8', 'add-u8'):
            cmd, data = stages[start]
            model = try_encode(compiler, cmd, data)
            if model is None:
                # Only port A centers exactly. If B's correction cannot
                # encode the zero, move both its affine and its binding.
                cmd[-6:-2] = cmd[-4:-2] + cmd[-6:-4]
                ports[start][:2] = ports[start][1::-1]
                model = subprocess.check_output([compiler, *cmd], input=data)
            payloads.append(model)
        elif end == start + 1:
            cmd, data = stages[start]
            # Recurrent steps often share code but read different tensors.
            # Commands already own the immutable coefficients for this call.
            key = tuple(cmd), data
            if key not in compiled:
                compiled[key] = subprocess.check_output([compiler, *cmd], input=data)
            payloads.append(compiled[key])
        else:
            models, compact = _images(compiler, stages[start:end], start, encoded)
            payloads.extend(models)
            banks.update((start+i, size) for i, size in compact.items())
        chains.append((start, end))
        start = end
    compiled.clear()
    tensors = _ports(compiler, payloads, ports, banks) if payloads else {}
    merged, names = [], []
    # Placement is optional. Try each image region once, after constructing
    # and validating the unfused graph, so a visible branch remains usable.
    regions = image_regions(stages, ports, chains, uses, banks) if fuse else {}
    covered = 0
    chains = iter(chains)
    for start, end in chains:
        if start < covered:
            continue
        if start in regions:
            region = slice(start, regions[start])
            x, y = ports[start][0], ports[region.stop-1][-1]
            result = branches(compiler, payloads[region], stages[region], ports[region],
                              tensors, uses, x in rgb)
            if result is not None:
                names.append(_external(compiler, result, tensors, x, y, rgb))
                merged.append(result)
                covered = region.stop
                continue
        # A filter bank can write a pool slice inside a graph. Keep split
        # boundary stages as their own graphs with full external ports.
        left, right = start, end
        while left + 1 < right and len(sections_of(payloads[left])[7]) > 192:
            left += 1
        while left + 1 < right and len(sections_of(payloads[right-1])[7]) > 192:
            right -= 1
        if any(i in banks and not (left <= i < right and left + 1 < right)
               for i in range(start, end)):
            raise ValueError('a short filter bank needs a fused image chain')
        single_rgb = (left + 1 == right and ports[left][0] in rgb and stages[left][0][1] == 'conv'
                      and len(sections_of(payloads[left])[7]) == 192)
        if left + 1 >= right and not single_rgb:
            merged.extend(payloads[start:end])
            names.extend(ports[start:end])
            continue
        merged.extend(payloads[start:left])
        names.extend(ports[start:left])
        x, y = ports[left][0], ports[right-1][-1]
        compact = {i-left for i in banks if left <= i < right}
        # The two Add ports use different correction fields. Consume a
        # private projection in place, preserving its original port.
        add = None
        if right == end < len(stages) and uses[y] == 1 and stages[end][0][1] in ('add-u8', 'add-i8'):
            operands = ports[end][:-1]
            if operands in ([y, x], [x, y]):
                add = ports[end][-1], sections_of(payloads[end]), operands[1] == y
        result, output = _fuse(compiler, payloads[left:right], ports[left:right], tensors, x, y,
                               compact, add, stages[left:right], x in rgb)
        if result is None:
            merged.extend(payloads[left:end])
            names.extend(ports[left:end])
            continue
        if output != y:
            next(chains)  # Add is now part of the preceding image graph.
        merged.append(result)
        names.append(_external(compiler, result, tensors, x, output, rgb))
        merged.extend(payloads[right:end])
        names.extend(ports[right:end])
    if rgb:
        raise ValueError('packed RGB needs a fused input convolution')
    return merged, names, tensors


def _distinct_inputs(compiler, payloads, ports, tensors, inputs):
    """The loader requires disjoint buffers within one job. Share a copy
    across later jobs that need the same producer twice. Application inputs
    already have distinct storage for every binding.
    """
    models, names, copies = [], [], set()
    for model, (*args, y) in zip(payloads, ports, strict=True):
        seen = Counter()
        for i, x in enumerate(args):
            seen[x] += 1
            if x in inputs or seen[x] == 1:
                continue
            alias = args[i] = ('copy', x, seen[x])
            if alias in copies:
                continue
            t = tensors[x]
            cmd = {'1': 'concat-axis', '2': 'concat-u8', '3': 'concat-i8', '5': 'concat-q'}.get(t['format'])
            dims = t['sizes'].split(',')[:int(t['rank'])]
            params = [t[k] for k in ('scale', 'zero', 'fraction') if k in t]
            if not params:
                from tensor_ops import WIRE
                cmd, params = 'concat', [WIRE[int(t['format'])]]
            copy = subprocess.check_output([compiler, 'compile', cmd, *params, '0', t['rank'], *dims[::-1]])
            if _ports(compiler, [copy], [[x, alias]]) != {x: t, alias: t}:
                raise ValueError(f'copy changed device tensor for {x!r}')
            copies.add(alias)
            models.append(copy)
            names.append([x, alias])
        models.append(model)
        names.append([*args, y])
    return models, names


def _scatter_axis(indices, shape):
    """A full ScatterND tuple that preserves all but one coordinate
    needs to search only the updates on that axis. Their order is unchanged.
    """
    import numpy as np
    from onnx import numpy_helper
    rank = len(shape)
    if (not rank or min(shape) <= 0 or len(indices.dims) != rank + 1 or indices.dims[-1] != rank
            or min(indices.dims) <= 0):
        return
    grid = numpy_helper.to_array(indices)
    axis = None
    for i, size in enumerate(grid.shape[:-1]):
        expected = np.arange(size).reshape((1,)*i + (size,) + (1,)*(rank-i-1))
        if size > shape[i] or np.any(grid[..., i] != expected):
            if axis is not None:
                return
            axis = i
    if axis is None:
        axis = min(range(rank), key=grid.shape.__getitem__)
    return axis, grid[..., axis]


def _literal_ports(graph, constants, values):
    """Give a constant a device port only where the consumer needs one.
    Keep the initializer for readers that embed the same value directly.
    """
    from onnx import TensorProto, helper
    from import_onnx import CONCAT_INPUTS

    aliases = {}

    def alias(x):
        if x not in aliases:
            y = x + '_port'
            while y in constants or y in values:
                y += '_'
            aliases[x] = y
            if x in constants:
                t = constants[x]
                values[y] = helper.make_tensor_value_info(y, t.data_type, t.dims)
            else:
                values[y] = helper.make_value_info(y, values[x].type)
                graph.node.append(helper.make_node('Identity', [x], [y]))
        return aliases[x]

    # A constant producer stores both the source and its output. Keep
    # embedding small matrices and pairs of uses to avoid an extra graph.
    matrices = Counter(n.input[1] for n in graph.node if n.op_type == 'MatMul'
                       and n.input[0] not in constants and n.input[1] in constants)
    shared = {x for x, count in matrices.items() if count > 2 and constants[x].data_type == TensorProto.FLOAT
              and len(constants[x].dims) == 2 and math.prod(constants[x].dims) * 4 >= PAGE}
    for n in graph.node:
        if not n.input:
            continue
        if n.op_type == 'MatMul':
            # Shape folding can expose a constant left operand after normalization.
            if n.input[0] in constants:
                n.input[0] = alias(n.input[0])
            elif n.input[1] in shared:
                n.input[1] = alias(n.input[1])
        if n.op_type == 'ScatterND' and n.input[1] in constants:
            from onnx import numpy_helper
            data = n.input[0]
            dims = (constants[data].dims if data in constants else
                    [d.dim_value for d in values[data].type.tensor_type.shape.dim])
            reduced = _scatter_axis(constants[n.input[1]], dims)
            if reduced is not None:
                axis, column = reduced
                key = n.input[1] + '_axis'
                while key in constants or key in values:
                    key += '_'
                constants[key] = numpy_helper.from_array(column, key)
                n.input[1] = key
                n.op_type = 'ScatterElements'
                n.attribute.append(helper.make_attribute('axis', axis))
        # Gather accepts embedded indices. Byte lookups also embed their table.
        if (n.op_type in ('GatherND', 'GatherElements', 'ScatterND', 'ScatterElements') or
                (n.op_type == 'Concat' and len(n.input) > CONCAT_INPUTS)):
            for i, x in enumerate(n.input):
                if x in constants:
                    n.input[i] = alias(x)
        elif ((n.op_type == 'Gather' and n.input[0] in constants
               and constants[n.input[0]].data_type not in (TensorProto.INT8, TensorProto.UINT8))
              or (n.input[0] and all(x in constants for x in n.input if x))):
            i = 1 if n.op_type == 'Where' else 0
            n.input[i] = alias(n.input[i])
    inputs = {v.name: v for v in graph.input}
    for v in graph.output:
        if v.name in constants or v.name in inputs:
            v.name = alias(v.name)
    values.update(inputs)  # A public input and its output can share the original name.
    return {y: constants[x] for x, y in aliases.items() if x in constants}


def _expression_views(cmd, dims, sources):
    """Read compatible runtime broadcasts directly on one 2-D dispatch.

    A scalar, row or column needs only a different coordinate swizzle.
    More complex strides still use the general expansion path.
    """
    rank = len(dims)
    first = 4 + rank
    if cmd[1] in ('expression', 'expression-i64', 'expression-u64', 'expression-i32-scale'):
        return
    total = math.prod(dims)
    width = None
    if cmd[first] == 'const':
        for param in cmd[first+1:]:
            if not param.isdecimal():
                break
            if int(param) not in (1, total):
                width = int(param)
    for src in sources:
        size = math.prod(src)
        if size in (1, total):
            continue
        shape = (1,) * (rank-len(src)) + src
        axes = [(a, b) for a, b in zip(shape, dims) if b != 1]
        kept = [a == b for a, b in axes]
        if sum(m != n for m, n in zip(kept, kept[1:])) != 1:
            return
        row = size if kept[-1] else total // size
        if width not in (None, row) or max(row, total // row) > 65535:
            return
        width = row
    cmd[first:first] = ['read', *(str(d) for src in sources for d in (len(src), *src))]
    return True


def _empty_outputs(model):
    """Infer empty results from the specialized inputs and node semantics."""
    from copy import deepcopy
    from numeric import CODES
    from onnx import TensorProto, checker, helper, shape_inference
    from tensor_ops import TYPES

    def static_dims(t):
        if t is None or not t.HasField('shape'):
            return None
        dims = [d.dim_value for d in t.shape.dim if d.HasField('dim_value') and d.dim_value >= 0]
        return dims if len(dims) == len(t.shape.dim) else None

    def same_tensor(a, b):
        da, db = static_dims(a), static_dims(b)
        return da is not None and da == db and bool(a.elem_type) and a.elem_type == b.elem_type

    g = model.graph
    if all((dims := static_dims(v.type.tensor_type)) is not None and 0 not in dims for v in g.output):
        return model, {}
    supported = TYPES.keys() | CODES
    if (model.training_info or model.functions or g.sparse_initializer or g.quantization_annotation
            or len(model.opset_import) != 1 or model.opset_import[0].domain
            or any(n.domain or any(a.HasField('g') or a.graphs for a in n.attribute) for n in g.node)
            or any(t.data_location or t.external_data or t.HasField('segment') for t in g.initializer)
            or any(not v.type.HasField('tensor_type') or v.type.tensor_type.elem_type not in supported
                   or static_dims(v.type.tensor_type) is None for v in g.input)):
        return model, {}
    checker.check_model(model, full_check=True)
    # Apply the same shape specialization as the normal importer before
    # proving empty outputs. Only single-use, unambiguous controls bind.
    from import_onnx import _canonical_graph, _fold_shapes, _shape_parameters, bind_inputs
    version = model.opset_import[0].version
    fixed, _ = _shape_parameters(g, version)
    specialized = bind_inputs(model, fixed) if fixed else model
    proof = deepcopy(specialized)
    del proof.graph.value_info[:]
    for v in proof.graph.output:
        v.ClearField('type')
    canon = _canonical_graph(proof.graph, keep_outputs=True)
    if canon is not proof.graph:
        proof.graph.CopyFrom(canon)

    def infer_proof(proof):
        proof = shape_inference.infer_shapes(proof, check_type=True, strict_mode=True, data_prop=True)
        try:
            folded = _fold_shapes(proof, proof.graph)
        except ValueError:
            # A live control on a different branch may prevent constant folding.
            folded = proof.graph
        if folded is not proof.graph:
            proof.graph.CopyFrom(folded)
        pg = proof.graph
        info = {v.name: v.type.tensor_type for v in (*pg.input, *pg.value_info, *pg.output)
                if v.type.HasField('tensor_type')}
        for t in pg.initializer:
            info.setdefault(t.name, helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type)
        return proof, info, {t.name: t for t in pg.initializer}

    graph_inputs = {v.name for v in proof.graph.input}
    proof, inferred, initializers = infer_proof(proof)

    def const_ints(name):
        t_info = inferred.get(name)
        if (t_info is not None and t_info.elem_type in (TensorProto.INT32, TensorProto.INT64)
                and static_dims(t_info) == [0]):
            return []
        t = None if name in graph_inputs else initializers.get(name)
        if (t is None or t.data_type not in (TensorProto.INT32, TensorProto.INT64) or len(t.dims) != 1
                or t.data_location or t.external_data or t.HasField('segment')):
            return None
        from onnx import numpy_helper
        return numpy_helper.to_array(t).tolist()

    def norm_axes(axes, rank):
        if axes is None or any(not -rank <= a < rank for a in axes):
            return None
        norm = [a % rank for a in axes]
        return norm if len(set(norm)) == len(norm) else None

    def window_shape(n):
        if not n.input or not n.input[0]:
            return None
        xt = inferred.get(n.input[0])
        src = static_dims(xt)
        if src is None or xt.elem_type not in supported:
            return None
        rank = len(src)
        if n.op_type == 'Pad':
            mode = next((a.s for a in n.attribute if a.name == 'mode'), b'constant')
            if mode not in (b'constant', b'edge', b'reflect', b'wrap'):
                return None
            if version < 11:
                pads = next((list(a.ints) for a in n.attribute if a.name in ('pads', 'paddings')), None)
                axes = range(rank)
            else:
                pads = const_ints(n.input[1]) if len(n.input) >= 2 and n.input[1] else None
                axes = const_ints(n.input[3]) if len(n.input) > 3 and n.input[3] else range(rank)
            axes = norm_axes(axes, rank)
            if pads is None or axes is None or len(pads) != 2 * len(axes):
                return None
            k, dst = len(axes), list(src)
            for j, a in enumerate(axes):
                surviving = src[a] + min(0, pads[j]) + min(0, pads[j + k])
                d = surviving + max(0, pads[j]) + max(0, pads[j + k])
                if surviving < 0 or d >= 1 << 63 or (mode != b'constant' and d > 0 and surviving == 0):
                    return None
                dst[a] = d
            return xt.elem_type, dst
        if version < 10:
            starts = next((list(a.ints) for a in n.attribute if a.name == 'starts'), None)
            ends = next((list(a.ints) for a in n.attribute if a.name == 'ends'), None)
            if starts is None or ends is None or len(starts) != len(ends):
                return None
            axes = norm_axes(next((list(a.ints) for a in n.attribute if a.name == 'axes'), list(range(len(starts)))), rank)
            if axes is None or len(axes) != len(starts):
                return None
            steps, same_bounds = [1] * len(starts), False
        else:
            if len(n.input) < 3 or not n.input[1] or not n.input[2]:
                return None
            sd, ed = static_dims(inferred.get(n.input[1])), static_dims(inferred.get(n.input[2]))
            if sd is None or len(sd) != 1 or sd != ed or sd[0] > rank:
                return None
            k = sd[0]
            ax_in = n.input[3] if len(n.input) > 3 else ''
            st_in = n.input[4] if len(n.input) > 4 else ''
            if (ax_in and static_dims(inferred.get(ax_in)) != [k]) or (st_in and static_dims(inferred.get(st_in)) != [k]):
                return None
            if k == 0:
                return xt.elem_type, list(src)
            starts, ends, same_bounds = const_ints(n.input[1]), const_ints(n.input[2]), n.input[1] == n.input[2]
            steps = const_ints(st_in) if st_in else [1] * k
            if steps is not None and (len(steps) != k or any(s == 0 for s in steps)):
                return None
            axes = const_ints(ax_in) if ax_in else list(range(k))
            if axes is None:
                return (xt.elem_type, list(src)) if k <= rank and all(d == 0 for d in src) else None
            axes = norm_axes(axes, rank)
            if axes is None or len(axes) != k:
                return None
        dst = list(src)
        for j, a in enumerate(axes):
            d = src[a]
            # In a reverse slice ONNX clamps the start to 0 and the end
            # to -1. Equal live bounds below -d can still select element 0.
            if d == 0 or (same_bounds and steps is not None and steps[j] > 0):
                dst[a] = 0
                continue
            if starts is None or ends is None or steps is None:
                return None
            start = max(starts[j], -d) if steps[j] < 0 else starts[j]
            dst[a] = len(range(d)[start:ends[j]:steps[j]])
        return xt.elem_type, dst

    # Propagate facts that ONNX inference misses, including equal live
    # bounds. Each pass must resolve a previously unknown window.
    resolved = set()
    while True:
        info = {v.name: v for v in (*proof.graph.value_info, *proof.graph.output)}
        previous = len(resolved)
        for n in proof.graph.node:
            if n.op_type not in ('Pad', 'Slice'):
                continue
            y = n.output[0]
            if y in resolved or static_dims(inferred.get(y)) is not None:
                continue
            deduced = window_shape(n)
            if deduced is None:
                continue
            t = helper.make_tensor_type_proto(*deduced)
            v = info.get(y)
            if v is None:
                v = proof.graph.value_info.add(name=y)
            v.type.CopyFrom(t)
            inferred[y] = v.type.tensor_type
            resolved.add(y)
        if len(resolved) == previous:
            break
        proof, inferred, initializers = infer_proof(proof)

    declared = {v.name: v.type.tensor_type for v in g.output}
    consumed = {x for n in proof.graph.node for x in n.input if x}
    producers = {y: n for n in proof.graph.node for y in n.output if y}

    def const_bool(name):
        if name in graph_inputs:
            return None
        t = initializers.get(name)
        if t is None:
            p = producers.get(name)
            if p is not None and p.op_type == 'Constant':
                t = next((a.t for a in p.attribute if a.name == 'value'), None)
        if t is None or t.data_location or t.external_data or t.HasField('segment'):
            return None
        from onnx import numpy_helper
        return numpy_helper.to_array(t)

    def terminal_empty(name):
        n = producers.get(name)
        if n is None or n.op_type not in ('NonZero', 'Compress', 'Unique'):
            return None
        if any(y in consumed for y in n.output if y):
            return None
        xt = inferred.get(n.input[0])
        xd = static_dims(xt)
        if xd is None:
            return None
        if n.op_type == 'NonZero':
            return (TensorProto.INT64, [len(xd), 0]) if xd and 0 in xd and xt.elem_type in supported else None
        if xt.elem_type not in TYPES:
            return None
        axis = next((a.i for a in n.attribute if a.name == 'axis'), None)
        if axis is not None and not (-len(xd) if version >= 11 else 0) <= axis < len(xd):
            return None
        if n.op_type == 'Compress':
            cd = static_dims(inferred.get(n.input[1]))
            if cd is None or len(cd) != 1:
                return None
            if axis is None:
                limit, out_dims = math.prod(xd), [0]
            else:
                axis %= len(xd)
                limit, out_dims = xd[axis], [*xd[:axis], 0, *xd[axis+1:]]
            if limit == 0 or cd[0] == 0:
                return xt.elem_type, out_dims
            mask = const_bool(n.input[1])
            if mask is not None and not mask[:limit].any():
                return xt.elem_type, out_dims
            return None
        if (axis is None and 0 in xd) or (axis is not None and xd[axis] == 0):
            slot = list(n.output).index(name)
            return (TensorProto.INT64 if slot else xt.elem_type), ([0] if slot or axis is None else list(xd))
        return None
    empty = {}
    for v in proof.graph.output:
        t = inferred.get(v.name)
        dims = static_dims(t)
        if t is not None and t.elem_type in TYPES and dims is not None and 0 in dims:
            elem_type = t.elem_type
        else:
            derived = terminal_empty(v.name)
            if derived is None:
                continue
            elem_type, dims = derived
        orig = declared[v.name]
        if ((orig.elem_type and orig.elem_type != elem_type)
                or (orig.HasField('shape') and (
                    len(orig.shape.dim) != len(dims)
                    or any(d.HasField('dim_value') and d.dim_value != size
                           for d, size in zip(orig.shape.dim, dims))))):
            return model, {}
        empty[v.name] = dict(shape=dims, onnx_type=TensorProto.DataType.Name(elem_type))
    if not empty:
        return model, {}
    result = specialized if fixed else deepcopy(model)
    g = result.graph
    from import_onnx import _new_nodes
    nodes, _, literal, emit = _new_nodes(g)
    live = {v.name for v in g.output if v.name not in empty}
    dead_ok = set(empty)
    for i in reversed(range(len(g.node))):
        n = g.node[i]
        if live.isdisjoint(n.output):
            if not dead_ok.isdisjoint(n.output):
                dead_ok.update(x for x in n.input if x)
                del g.node[i]
            continue
        if n.op_type == 'Split' and any(y in empty for y in n.output):
            # A zero-length interval consumes no input. Retain all other
            # intervals, including positive-sized ones without consumers.
            axis = next((a.i for a in n.attribute if a.name == 'axis'), 0)
            dims = [static_dims(inferred.get(y)) for y in n.output]
            if all(d and -len(d) <= axis < len(d) for d in dims):
                kept = [(y, d[axis]) for y, d in zip(n.output, dims) if d[axis] or y in live]
                if kept and len(kept) < len(n.output):
                    x = n.input[0]
                    names, sizes = zip(*kept)
                    if len(kept) == 1:
                        split = helper.make_node('Identity', [x], names)
                    elif version >= 13:
                        result.ir_version = max(result.ir_version, 4)
                        split = helper.make_node('Split', [x, literal(sizes)], names, axis=axis)
                    else:
                        split = helper.make_node('Split', [x], names, axis=axis, split=sizes)
                    n.CopyFrom(split)
        if n.op_type in ('LinearAttention', 'CausalConvWithState') and len(n.output) >= 2:
            # With no time steps the final state is exactly the initial state.
            # With a unit kernel, each channel needs only a scale and bias.
            out, state = n.output[:2]
            length = 1 if n.op_type == 'LinearAttention' else 2
            x_dims = static_dims(inferred.get(n.input[0]))
            if (out not in live and state in live and len(n.input) > 3 and n.input[3]
                    and live.isdisjoint(n.output[2:])
                    and x_dims is not None and len(x_dims) == 3 and x_dims[length] == 0
                    and same_tensor(inferred.get(state), inferred.get(n.input[3]))):
                dead_ok.update(x for x in n.input if x and x != n.input[3])
                n.CopyFrom(helper.make_node('Identity', [n.input[3]], [state]))
            elif (n.op_type == 'CausalConvWithState' and out in live and state not in live
                  and live.isdisjoint(n.output[2:])):
                w_dims = static_dims(inferred.get(n.input[1]))
                has_bias = len(n.input) > 2 and bool(n.input[2])
                b_dims = static_dims(inferred.get(n.input[2])) if has_bias else None
                activation = next((a.s for a in n.attribute if a.name == 'activation'), b'none')
                if (x_dims is None or len(x_dims) != 3 or x_dims[1] <= 0
                        or w_dims != [x_dims[1], 1, 1] or (has_bias and b_dims != [x_dims[1]])
                        or activation not in (b'none', b'silu', b'swish')):
                    live.update(x for x in n.input if x)
                    continue
                columns = literal((1, -1, 1))
                z = emit('Mul', n.input[0], emit('Reshape', n.input[1], columns))
                if has_bias:
                    z = emit('Add', z, emit('Reshape', n.input[2], columns))
                if activation != b'none':
                    emit('Mul', z, emit('Sigmoid', z))
                nodes[-1].output[0] = out
                dead_ok.update(x for x in n.input[3:] if x)
                live.update(x for x in n.input[:3] if x)
                del g.node[i]
                for node in reversed(nodes):
                    g.node.insert(i, node)
                nodes.clear()
                continue
        live.update(x for x in n.input if x)
    existing = {v.name for v in g.value_info}
    produced = {y for n in g.node for y in n.output if y}
    for i in reversed(range(len(g.output))):
        name = g.output[i].name
        if name in empty:
            if name in produced and name not in live:
                del empty[name]
                continue
            if name in produced and name not in existing:
                dtype = TensorProto.DataType.Value(empty[name]['onnx_type'])
                g.value_info.append(helper.make_tensor_value_info(name, dtype, empty[name]['shape']))
                existing.add(name)
            del g.output[i]
    if not empty or (not g.output and g.node):
        return model, {}
    return result, empty


def compile_sequence(model, formats, compiler, directory, calibration=None, *, fuse=False):
    from onnx import TensorProto, helper
    from import_onnx import checked_graph, compile_args, expand_standard, inline_functions, normalize_containers
    from tensor_ops import pack_ranks, regions, shape as extents, simplify_layout, slices, typed, storage as wire_type

    if directory.exists():
        raise ValueError('choose a new sequence directory')
    original = model.graph
    if {t.name for t in original.initializer}.intersection(v.name for v in original.input):
        raise ValueError('overridable initializers are unsupported')
    model = normalize_containers(inline_functions(model))
    scale_casts = {}
    private_ops, counts = {}, {}
    empty, bounded = {}, {}
    if formats is None and calibration is None:
        model, empty = _empty_outputs(model)
        if empty and not model.graph.output:
            plan = dict(inputs={}, input_bytes={}, outputs={}, edges=[], input_formats={},
                        output_formats={}, empty_outputs=empty)
            with TemporaryDirectory(dir=directory.parent) as tmp:
                root = Path(tmp)
                (root / 'plan.json').write_text(json.dumps(plan, indent=2) + '\n')
                root.rename(directory)
            return
        import bounded as selections
        import nms
        model, bounded = selections.lower(nms.lower(model), private_ops)
        model = expand_standard(model, scale_casts, private_ops, counts)
    graph = checked_graph(model, infer=True, private_ops=private_ops)
    if scale_casts:
        # The inferred float product shapes also describe a single-round
        # integer scale. Only bypass the private casts from QLinearMatMul.
        keep = []
        for n in graph.node:
            if n.output[0] in scale_casts:
                continue
            if n.input and n.input[0] in scale_casts:
                n.input[0] = scale_casts[n.input[0]]
                n.op_type = 'ScaleInteger'
            keep.append(n)
        del graph.node[:]
        graph.node.extend(keep)
    version = model.opset_import[0].version
    if any(t.data_location or t.external_data or t.HasField('segment') for t in graph.initializer):
        raise ValueError('sequence compilation requires inline constants')
    if graph.quantization_annotation and (formats is not None or calibration is not None):
        raise ValueError('cannot override annotated image formats')
    constants = {t.name: t for t in graph.initializer}
    inputs = {v.name: [] for v in graph.input}
    if formats is None and calibration is None:
        from conv_onnx import lower_windows, wide_conv
    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    if formats is None and calibration is None and not graph.quantization_annotation:
        from windows import tile_projections
        tile_projections(graph, constants, values)
    if formats is None and calibration is None and any(n.op_type == 'TopK' for n in graph.node):
        # Queue slots have one output. Select indices once and gather only
        # when the values are observable. The index result may also be public.
        used = {x for n in graph.node for x in n.input} | {v.name for v in graph.output}
        nodes = []
        for n in graph.node:
            nodes.append(n)
            if n.op_type == 'TopK':
                y, index = n.output
                axis = next((a.i for a in n.attribute if a.name == 'axis'), -1)
                if y in used:
                    nodes.append(helper.make_node('GatherElements', [n.input[0], index], [y], axis=axis))
                n.op_type = 'TopKIndices'
                del n.output[0]
        del graph.node[:]
        graph.node.extend(nodes)
    literals = _literal_ports(graph, constants, values) if formats is None and calibration is None else {}
    names = list(inputs) + [x for n in graph.node for x in n.output]
    if (not graph.node and not literals) or any(x not in values for x in names):
        raise ValueError('expected statically inferred sequence tensors')
    dtype = None
    converted = {}
    if formats is not None:
        if calibration is not None:
            raise ValueError('choose calibration samples or explicit formats')
        parts = formats.split(',')
        if len(parts) != len(names):
            raise ValueError('expected a format for each tensor in order ' + ', '.join(names))
        dtype = dict(zip(names, parts))
        for x, fmt in dtype.items():
            if values[x].type.tensor_type.elem_type != TensorProto.FLOAT:
                wire_type(values[x], fmt)
            elif '>' in fmt:
                if not re.fullmatch(r'f16>q-?[0-9]+|q-?[0-9]+>f16', fmt):
                    raise ValueError(f'expected f16>qN or qN>f16 for {x!r}')
                dtype[x], converted[x] = fmt.split('>')
            elif not re.fullmatch(r'f16|f32|q-?[0-9]+', fmt):
                raise ValueError(f'expected f32, f16 or qN for {x!r}')
    elif calibration is not None:
        samples = _samples(calibration, inputs)
        for name, data in samples.items():
            shape = tuple(d.dim_value for d in values[name].type.tensor_type.shape.dim)
            if not shape or not data.ndim or data.shape[1:] != shape[1:]:
                raise ValueError(f'calibration shape does not match {name!r}')
        from conv_onnx import _affine
        from quantize import fraction

        positions, storage = {}, {}
        remaining = Counter(x for node in graph.node for x in node.input)
        logits = {n.input[0] for n in graph.node if n.op_type == 'Softmax'}

        def bind(x, kind):
            # Preserve the producer's native port for every other reader,
            # including graph outputs. Convert once per requested representation.
            source = storage.setdefault(x, kind)
            if kind == source:
                return x
            alias = (x, kind)
            if alias not in produced:
                # Only fixed point connects to both half and affine bytes.
                via = x
                if 'q' not in (source, kind):
                    via, source = bind(x, 'q'), 'q'
                if x not in positions:
                    positions[x] = fraction(samples[x])
                fixed = [f'q{positions[x]}']
                other = ['f16']
                if 'u8' in (source, kind):
                    scale, zero = _affine(samples[x])
                    other = ['u8', format(scale, '.9g'), str(zero)]
                dims = [str(d.dim_value) for d in values[x].type.tensor_type.shape.dim]
                args = fixed + other if source == 'q' else other + fixed
                commands.append((['compile', 'convert', *dims, *args], None))
                ports.append([via, alias])
                produced.add(alias)
            return alias
    produced, commands, ports = set(), [], []
    prepared = {}
    compiled = {}

    def plan_conv(pair):
        # The accumulator is still private here. Try the final program
        # first. Only encode a standalone producer when the tiles spill
        # or when depthwise conv-acc uses a separate requantize stage.
        (conv, weights), (requant, table), rebase = pair
        candidates = [(conv, weights)]
        if len(conv) == 15:
            fused = ['compile', 'conv-' + requant[1], *conv[2:], *requant[4:]]
            candidates.insert(0, (fused, weights + table))
        for cmd, data in candidates:
            key = tuple(cmd), data
            if key not in compiled:
                compiled[key] = try_encode(compiler, cmd, data)
            if compiled[key]:
                if rebase:
                    prepare(*rebase)
                if cmd is not conv:
                    return cmd, data
                prepare(conv, weights)
                return requant, table
        return None

    def prepare(cmd, payload=None):
        source = ports[-1][0]
        if source in rgb:
            raise ValueError('gathered filters require planar input')
        # Branches can require the same packed input. The full
        # preparation command includes the layout and affine.
        key = source, tuple(cmd), payload
        if fuse and key in prepared:
            intermediate = prepared[key]
            readers[source] -= 1
        else:
            intermediate = prepared[key] = (y, len(commands))
            commands.append((cmd, payload))
            ports.insert(-1, [source, intermediate])
        ports[-1][0] = intermediate
        readers[intermediate] += 1

    def convert(x):
        if x in relu_inputs:
            return
        # Publish one converted output for all readers, including graph outputs.
        dims = [str(d.dim_value) for d in values[x].type.tensor_type.shape.dim]
        commands.append((['compile', 'convert', *dims, dtype[x], converted[x]], None))
        # A tuple cannot collide with an ONNX name during port checks.
        ports.append([x, (x,)])
        produced.add(x)

    def reader(x):
        return (x,) if x in converted else x

    ranges = {}
    logical = {}
    if calibration is None:
        _split_joins(graph, constants, values, dtype)
        slices(graph, constants, values)
    if dtype is None and calibration is None:
        logical = pack_ranks(graph, values, constants)
        ranges = _code_ranges(graph, constants, values, literals)
        if ranges:
            _fold_image_padding(graph, constants, values, ranges)
        if fuse:
            simplify_layout(graph, values, ranges)
            _push_unsigned_cast(graph, constants, values)
    readers = Counter(x for node in graph.node for x in node.input)
    readers.update(v.name for v in graph.output)
    # A private converted input can be clamped before rounding. Keep
    # shared codes (including graph outputs) unchanged for other readers.
    relu_inputs = {n.input[0] for n in graph.node if n.op_type == 'Relu'
                   and n.input[0] in converted and readers[n.input[0]] == 1
                   and converted[n.input[0]] == dtype[n.output[0]] != 'f16'}
    rgb = {}
    # Q31 gathers planar windows before the dot and cannot absorb RGB strides.
    conv_inputs = {n.input[0] for n in graph.node if n.op_type == 'QLinearConv'
                   and not any(p.key == 'sunstone.rounding' for p in n.metadata_props)}
    parts = stages(graph, dtype, converted, readers, values, fuse, calibrated=calibration is not None)
    runtime = {k: v for k, v in values.items() if k not in constants}
    if calibration is None:
        parts = regions(parts, runtime, constants, dtype, converted, readers, version, fuse)
        expanded = {}
    else:
        parts = ((group, None) for group in parts)
    for nodes, expression in parts:
        if expression:
            args, y, command, fmt, dims = expression
            shapes = [extents(values[k]) or (1,) for k in args]
            direct = any(src != dims for src in shapes) and _expression_views(command[0], dims, shapes)
            sources = []
            for x in args:
                if x in converted and x not in produced:
                    convert(x)
                source = reader(x)
                src = extents(values[x]) or (1,)
                if fmt != 'bool' and values[x].type.tensor_type.elem_type == TensorProto.BOOL:
                    alias = ('mask', source, fmt)
                    if alias not in produced:
                        commands.append((['compile', 'cast', 'bool', fmt, *map(str, src)], None))
                        ports.append([source, alias])
                        produced.add(alias)
                    source = alias
                    readers[source] += 1
                if src != dims and not direct:
                    key = (source, dims)
                    if key not in expanded:
                        alias = ('expand', source, dims)
                        cmd = ['compile', 'expand', fmt, str(len(src)), *map(str, src+dims)]
                        commands.append((cmd, None))
                        ports.append([source, alias])
                        expanded[key] = alias
                    source = expanded[key]
                    readers[source] += 1
                sources.append(source)
            ports.append([*sources, y])
            commands.append(command)
            produced.add(y)
            if y in converted:
                convert(y)
            continue
        # A private NHWC -> NCHW permutation can be absorbed into the
        # first filter's source strides. Never change a shared tensor.
        n = nodes[0]
        if (fuse and formats is None and calibration is None and len(nodes) == 1 and n.op_type == 'Transpose'
                and n.input[0] in inputs and readers[n.input[0]] == readers[n.output[0]] == 1
                and n.output[0] in conv_inputs and values[n.input[0]].type.tensor_type.elem_type == TensorProto.UINT8
                and len(src := extents(values[n.input[0]])) == 4 and src[-1] == 3
                and extents(values[n.output[0]]) == (src[0], 3, *src[1:3])
                and any(a.name == 'perm' and list(a.ints) == [0, 3, 1, 2] for a in n.attribute)):
            rgb[n.output[0]] = n.input[0]
            continue
        local = {x for n in nodes for x in n.output}
        args = [x for n in nodes for x in n.input if x and x not in local]
        operands = [x for x in args if x not in constants]
        y = nodes[-1].output[0]
        for x in operands:
            if x in converted and x not in produced:
                convert(x)
        # Runtime operands may repeat, but ONNX graph parameters must be unique.
        # Resolve physical copies after lowering, when port types are known.
        part = helper.make_graph(nodes, y, [values[x] for x in operands], [values[y]],
                                 [constants[x] for x in dict.fromkeys(args) if x in constants])
        uses = ((n, i) for n in part.node for i, x in enumerate(n.input)
                if x and x not in local and x not in constants)
        for port, (node, i) in enumerate(uses):
            x = operands[port]
            if x not in operands[:port]:
                continue
            alias = f'{x}_copy{port}'
            while alias in values or alias in constants:
                alias += '_'
            part.input[port].name = node.input[i] = alias
        if calibration is None:
            ports.append([reader(x) for x in operands] + [y])
        prepares = []
        lower = None if calibration is not None else typed(part, ranges, dtype, converted, operands, version)
        if not lower:
            fragment = helper.make_model(part, ir_version=model.ir_version, opset_imports=model.opset_import)
        if lower:
            (*prepares, cmd), data = lower
        elif calibration is None and dtype is None:
            # The NN encoder decides whether the compressed filters fit.
            # Keep the exact dot product when a lossless window cannot be placed.
            pair = wide_conv(part) if fuse else None
            if pair and (plan := plan_conv(pair)):
                cmd, data = plan
            else:
                prepares = lower_windows(fragment.graph)
                cmd, data = _encoded(fragment, values, ranges)
        elif dtype is not None:
            stage_formats = [converted.get(x, dtype[x]) for x in operands] + [dtype[y]]
            if len(nodes) == 2 and nodes[0].op_type in ('Mul', 'Add'):
                stage_formats.insert(-1, dtype[nodes[0].output[0]])
            if (len(nodes) == 1 and nodes[0].op_type == 'Relu' and len(operands) == 1
                    and stage_formats[0] == stage_formats[-1] != 'f16'):
                x = operands[0]
                if x in relu_inputs:
                    stage_formats[0] = dtype[x]
                    ports[-1][0] = x
                elif y in converted:
                    stage_formats[-1] = converted[y]
                    ports[-1][-1] = reader(y)
            cmd, data = compile_args(fragment, ','.join(stage_formats))
        else:
            (cmd, data), kind, storage[y] = _calibrated(fragment, operands, samples, positions,
                                                        storage, remaining[y], y in logits)
            ports.append([bind(x, kind) for x in operands] + [y])
            for name in operands:
                remaining[name] -= 1
                if not remaining[name]:
                    del samples[name]
        for step in prepares:
            prepare(step)
        commands.append((cmd, data))
        produced.add(y)
        if y in converted and ports[-1][-1] == y:
            convert(y)

    outputs = [v.name for v in graph.output]
    if any(x not in produced and x not in literals for x in outputs):
        raise ValueError('sequence outputs must come from a compiled stage')
    payloads, ports, tensors = _lower(compiler, commands, ports, readers, fuse, rgb, compiled,
                                      {reader(x) for x in outputs})
    if literals:
        # Each embedded tensor needs one producer. A byte consumer can
        # require an affine even when the ONNX initializer has none.
        from onnx import numpy_helper
        copies, names = [], []
        for x, t in literals.items():
            if x not in tensors and x not in outputs:
                continue
            cmd = [compiler, 'compile', 'constant', wire_type(values[x]), *map(str, extents(values[x]) or (1,))]
            spec = tensors.get(x, {})
            if 'scale' in spec:
                cmd.extend(['affine', spec['scale'], spec['zero']])
            elif x in ranges:
                cmd.extend(['affine', *map(str, ranges[x])])
            copies.append(subprocess.check_output(cmd, input=numpy_helper.to_array(t).tobytes()))
            names.append([x])
        if copies:
            for x, spec in _ports(compiler, copies, names).items():
                if tensors.setdefault(x, spec) != spec:
                    raise ValueError(f'incompatible device tensor for {x!r}')
            payloads, ports = copies + payloads, names + ports
    if fuse:
        # Device graphs are pure. Compare the actual program, constants and
        # bound inputs after fusion so neither rounding nor layouts can change.
        # Public outputs still need distinct bindings.
        public = {reader(x) for x in outputs}
        aliases, seen = {}, {}
        kept, bindings = [], []
        for payload, (*args, y) in zip(payloads, ports, strict=True):
            args = tuple(aliases.get(x, x) for x in args)
            key = payload, args
            if y not in public and key in seen:
                aliases[y] = seen[key]
                continue
            seen[key] = y
            kept.append(payload)
            bindings.append([*args, y])
        payloads, ports = kept, bindings
    payloads, ports = _distinct_inputs(compiler, payloads, ports, tensors, inputs)
    # Build links after fusion, preserving order for branches and shared inputs.
    sources, edges = {}, []
    for slot, (*args, y) in enumerate(ports):
        for port, x in enumerate(args):
            if x in sources:
                edges.append([sources[x], 0, slot, port])
            else:
                inputs[x].append([slot, port])
        sources[y] = slot
    # Shape, Size and CastLike can use an input's type without reading its
    # contents on the device. Only expose actual runtime bindings.
    inputs = {x: bindings for x, bindings in inputs.items() if bindings}
    outputs = {v.name: [sources[reader(y.name)], 0] for v, y in zip(model.graph.output, graph.output)}
    sizes = {x: int(tensors[x]['bytes']) for x in inputs}
    plan = dict(inputs=inputs, input_bytes=sizes, outputs=outputs, edges=edges,
                input_formats={x: tensors[x] for x in inputs},
                output_formats={v.name: tensors[reader(y.name)] for v, y in zip(model.graph.output, graph.output)})
    if empty:
        plan['empty_outputs'] = empty
    if bounded:
        plan['bounded_outputs'] = bounded
    if counts:
        plan['nonzero'] = {x: check for x, check in counts.items() if x in inputs}
    for name in inputs.keys() & logical.keys():
        plan['input_formats'][name] = dict(tensors[name], onnx_shape=logical[name])
    for public, port in zip(model.graph.output, graph.output, strict=True):
        if port.name in logical:
            fmt = plan['output_formats'][public.name]
            plan['output_formats'][public.name] = dict(fmt, onnx_shape=logical[port.name])
    # Narrow codes travel as one byte per element, even for sub-byte types.
    from numeric import CODES
    for direction, ports in (('input_formats', original.input), ('output_formats', original.output)):
        for v in ports:
            dtype = v.type.tensor_type.elem_type
            if dtype in CODES and v.name in plan[direction]:
                plan[direction][v.name] = dict(plan[direction][v.name], onnx_type=TensorProto.DataType.Name(dtype))
    # A physical [1] port can also carry one logical scalar.
    for direction, ports in (('inputs', model.graph.input), ('outputs', model.graph.output)):
        scalars = [v.name for v in ports if v.name in plan[direction] and v.type.tensor_type.HasField('shape')
                   and not v.type.tensor_type.shape.dim]
        if scalars:
            plan['scalar_' + direction] = scalars
    count = len(payloads)
    # Registrations retain independent slots and links. Identical binaries
    # need only one copy of the program and its read-only coefficients.
    first = {}
    for slot, payload in enumerate(payloads):
        original = first.setdefault(payload, slot)
        if original != slot:
            payloads[slot] = original
    with TemporaryDirectory(dir=directory.parent) as tmp:
        root = Path(tmp)
        path = root / 'models.region'
        with path.open('wb') as stream:
            write_pack(stream, count, payloads)
        sizes = inspect(compiler, path)
        npu = dict(slots=count, graphs=count, links=len(edges), sequences=int(count > 1), in_flight=2)
        for key in ('graph_bytes', 'tensor_bytes'):
            npu[key] = -(-sizes[key] // PAGE) * PAGE
        for name, content in [('npu', npu), ('plan', plan)]:
            (root / (name + '.json')).write_text(json.dumps(content, indent=2) + '\n')
        if edges:
            rows = ''.join('    {' + ', '.join(map(str, edge)) + '},\n' for edge in edges)
            (root / 'edges.c').write_text(
                '#include "sunstone_npu_queue.h"\n'
                'static const struct ss_npu_queue_edge edges[] = {\n' + rows + '};\n'
                'const struct ss_npu_queue_edges ss_npu_queue_edges = {edges, sizeof edges / sizeof *edges};\n')
        root.rename(directory)


def emulate(directory, compiler, inputs, *, steps=None):
    """Run the emitted pack with raw input bytes by ONNX name, returning named output bytes."""
    plan = json.loads((directory / 'plan.json').read_text())
    if extra := inputs.keys() - plan['inputs'].keys():
        raise ValueError(f'inputs outside the compiled plan: {sorted(extra)}')
    empty = dict.fromkeys(plan.get('empty_outputs', {}), b'')
    if empty and not plan['outputs']:
        return empty
    path = directory / 'models.region'
    count = inspect(compiler, path)['registrations']
    header_bytes = 16 + 16 * count
    with path.open('rb') as stream:
        header = stream.read(header_bytes)
    if len(header) != header_bytes or struct.unpack_from('<4sIQ', header, 0) != (b'NMDL', 2, count):
        raise ValueError('expected a valid graph index header')
    ports = [{} for _ in range(count)]

    def bind(slot, port, value):
        if not 0 <= slot < count or port < 0 or port in ports[slot]:
            raise ValueError('invalid or duplicate input binding')
        ports[slot][port] = value

    for name, destinations in plan['inputs'].items():
        # NumPy can serialize BF16, which has no Python buffer format.
        value = inputs.get(name)
        data = value.tobytes() if hasattr(value, 'tobytes') else value
        if data is None or memoryview(data).nbytes != plan['input_bytes'][name]:
            raise ValueError(f'expected {plan["input_bytes"][name]} bytes for {name!r}')
        if check := plan.get('nonzero', {}).get(name):
            from bindings import selection
            _, width, mask, infinity, limit, expected = selection(plan, name, check)
            words = struct.iter_unpack('<' + {1: 'B', 2: 'H', 4: 'I', 8: 'Q'}[width], data)
            selected = 0
            for i, (v,) in enumerate(words):
                if infinity and (v & mask) >= infinity:
                    raise ValueError(f'nonfinite Range step for {name!r}')
                if v & mask:
                    if i >= limit:
                        raise ValueError(f'out-of-range selection for {name!r}')
                    selected += 1
            if selected != expected:
                raise ValueError(f'invalid nonzero count or position for {name!r}')
        for slot, port in destinations:
            bind(slot, port, data)
    last = {}
    for src, output, dst, port in plan['edges']:
        if output or not 0 <= src < dst:
            raise ValueError('expected a forward link from output 0')
        bind(dst, port, src)
        last[src] = max(last.get(src, 0), dst)
    for slot, port in plan['outputs'].values():
        if port or not 0 <= slot < count:
            raise ValueError('expected a stage output at port 0')
        last[slot] = count
    results = {}
    mode = ['emulate'] if steps is None else ['emulate-binary', str(steps)]
    for slot, args in enumerate(ports):
        offset, size = struct.unpack_from('<QQ', header, 16 + slot * 16)
        if not size:
            if offset >= slot:
                raise ValueError('expected a graph alias referencing an earlier slot')
            offset, size = struct.unpack_from('<QQ', header, 16 + offset * 16)
        if not size or set(args) != set(range(len(args))):
            raise ValueError('expected one complete graph with contiguous input ports per stage')
        data = b''.join(results[x] if isinstance(x, int) else x for _, x in sorted(args.items()))
        for x in args.values():
            if isinstance(x, int) and last[x] == slot:
                results.pop(x, None)
        value = subprocess.check_output([compiler, *mode, path, str(offset), str(size)], input=data)
        if slot in last:
            results[slot] = value
    outputs = {name: results[slot] for name, (slot, _) in plan['outputs'].items()}
    bounded = plan.get('bounded_outputs', {})
    hidden = {spec['count'] for spec in bounded.values()}
    counts = {key: struct.unpack('<I', outputs.pop(key))[0] for key in hidden}
    for name, spec in bounded.items():
        count = counts[spec['count']]
        rows, capacity = spec['outer'], spec['capacity']
        data = outputs[name]
        width, rest = divmod(len(data), rows * capacity)
        if not width or rest or count > capacity or count != spec.get('expected', count):
            raise ValueError(f'invalid bounded result for {name!r}')
        stride = capacity * width
        if count < capacity:
            outputs[name] = b''.join(data[i:i + count * width] for i in range(0, len(data), stride)) if count else b''
    return empty | outputs
