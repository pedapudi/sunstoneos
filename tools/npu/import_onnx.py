#!/usr/bin/env python3
"""Compile an ONNX matrix graph, dense projection or convolution to an A733 network binary on stdout."""
import argparse
import os
from pathlib import Path
import subprocess

CACHE = Path(os.environ.get('SUNSTONE_CACHE', '~/.cache/sunstoneos')).expanduser()
FORMATS = {
    ('Sigmoid',): ('f16,q15',),
    ('Tanh',): ('f16,f16',),
    ('Sigmoid', 'Mul'): ('q13,q13',),
    ('Relu',): ('q12,q12', 'q13,q13'),
    ('Add',): ('f16,f16,q12',),
    ('Sub',): ('f16,f16,q12',),
    ('Mul',): ('q13,q12,q12',),
    ('Mul', 'Add'): ('q13,q12,f16,q12',),
    ('Add', 'Mul'): ('f16,f16,q13,q11',),
}


def convolution(graph, shapes, affine):
    import numpy as np
    from onnx import helper, numpy_helper

    node = graph.node[0]
    defaults = dict(kernel_shape=[3, 3], strides=[1, 1], pads=[0, 0, 0, 0],
                    dilations=[1, 1], group=1, auto_pad=b'NOTSET')
    if any(a.name not in defaults or helper.get_attribute_value(a) != defaults[a.name]
           for a in node.attribute):
        raise ValueError('expected a 3x3 Conv with unit strides and dilation, one group and zero padding')
    params = {t.name: t for t in graph.initializer}
    if (len(graph.input) != 1 or len(params) != 2 or node.input[0] != graph.input[0].name
            or set(node.input[1:]) != params.keys()):
        raise ValueError('Conv requires one image input and constant weights and bias')
    (batch, channels, height, width), output = shapes
    outputs = output[1]
    # Check the declared dimensions before NumPy can infer a size for a negative axis.
    kernel, offset = (params[name] for name in node.input[1:])
    if (batch != 1 or output != (1, outputs, height - 2, width - 2)
            or tuple(kernel.dims) != (outputs, channels, 3, 3) or tuple(offset.dims) != (outputs,)):
        raise ValueError('expected one NCHW image, 3x3 OIHW weights and one bias per output channel')
    weights, bias = numpy_helper.to_array(kernel), numpy_helper.to_array(offset)
    if not np.isfinite(weights).all() or not np.isfinite(bias).all():
        raise ValueError('Conv weights and bias must be finite')

    xs, ws, ys = map(np.float32, affine[::2])
    xz, wz, yz = map(int, affine[1::2])
    if (not all(np.isfinite(s) and s > 0 for s in (xs, ws, ys))
            or not all(0 <= z <= 255 for z in (xz, wz, yz))):
        raise ValueError('expected positive finite scales and UINT8 zero points')
    # Round in binary32 before adding the zero point. Bias uses the accumulator scale.
    with np.errstate(over='raise', invalid='raise', divide='raise'):
        weights = np.rint(weights / ws)
        bias = np.rint(bias / (xs * ws))
    if (weights < max(-128, -wz)).any() or (weights > min(127, 255 - wz)).any():
        raise ValueError('Conv requires UINT8 weight codes with signed INT8 offsets from the zero point')
    if (bias < -2**31).any() or (bias >= 2**31).any():
        raise ValueError('quantized bias exceeds int32')
    data = (weights + wz).astype('u1').tobytes() + bias.astype('<i4').tobytes()
    command = ['compile', 'conv', str(width), str(height), str(channels), str(outputs)]
    for scale, zero in ((xs, xz), (ws, wz), (ys, yz)):
        command.extend((format(scale, '.9g'), str(zero)))
    return command, data


def compile_args(model, formats, affine=None, calibration=None, weight_scales=None):
    import onnx

    graph = model.graph
    if (model.functions or model.training_info or len(graph.node) not in (1, 2) or graph.sparse_initializer
            or graph.quantization_annotation):
        raise ValueError('expected one or two nodes with graph inputs and inline constants')
    ops = tuple(node.op_type for node in graph.node)
    conv = ops == ('Conv',)
    dense = ops == ('MatMul', 'Add')
    ir, opset = (7, 11) if conv or dense else (8, 17)
    if (any(node.domain for node in graph.node) or model.ir_version != ir
            or [(o.domain, o.version) for o in model.opset_import] != [('', opset)]):
        raise ValueError(f'expected ONNX IR {ir} with the default opset {opset} only')
    if any(t.data_type != onnx.TensorProto.FLOAT or t.data_location or t.external_data
           or t.HasField('segment') for t in graph.initializer):
        raise ValueError('expected inline float32 constants')
    if not conv and any(node.attribute for node in graph.node):
        raise ValueError('only Conv accepts attributes')
    if conv:
        if not affine:
            raise ValueError('Conv requires --affine XS XZ WS WZ YS YZ')
    elif dense:
        if calibration is None:
            raise ValueError('MatMul-Add requires --calibrate FILE')
    elif graph.initializer or ops not in FORMATS:
        raise ValueError('unsupported ONNX graph')
    elif formats not in FORMATS[ops]:
        raise ValueError(f"{'-'.join(ops)} requires --formats {' or '.join(FORMATS[ops])}")

    onnx.checker.check_model(model)
    if len(graph.output) != 1 or list(graph.node[-1].output) != [graph.output[0].name]:
        raise ValueError('final result must match the graph output')
    rank = 4 if conv else 2

    def shape(value):
        tensor = value.type.tensor_type
        dims = tuple(d.dim_value for d in tensor.shape.dim)
        if tensor.elem_type != onnx.TensorProto.FLOAT or len(dims) != rank or min(dims) <= 0:
            raise ValueError(f'expected a static rank-{rank} float32 tensor for {value.name!r}')
        return dims

    shapes = [shape(v) for v in (*graph.input, *graph.output)]
    # Every supported two-node graph preserves the intermediate shape at its output.
    if graph.value_info:
        if (len(ops) != 2 or len(graph.value_info) != 1
                or graph.value_info[0].name != graph.node[0].output[0]
                or shape(graph.value_info[0]) != shapes[-1]):
            raise ValueError('expected an intermediate with the output shape and type')
    if dense:
        from quantize import linear
        return linear(graph, shapes, calibration, weight_scales)
    if conv:
        return convolution(graph, shapes, affine)

    # The compiler binds by position. Swapping operands changes Sub and the scales of Mul.
    inputs = [v.name for v in graph.input]
    op = '-'.join(ops).lower()
    if ops == ('Sigmoid', 'Mul'):
        if len(inputs) != 1 or set(graph.node[1].input) != {inputs[0], graph.node[0].output[0]}:
            raise ValueError('expected Swish x * Sigmoid(x)')
        op = 'swish'
    elif len(ops) == 2:
        if len(inputs) != 3:
            raise ValueError('a chain requires three graph inputs')
        extra = inputs.pop()
        intermediate = graph.node[0].output[0]
        operands = list(graph.node[1].input)
        if operands == [extra, intermediate]:
            op += '-rhs'
        elif ops != ('Mul', 'Add') or operands != [intermediate, extra]:
            raise ValueError('expected (x * z) + w, w + (x * z) or w * (x + z) in input order x, z, w')
    if list(graph.node[0].input) != inputs:
        raise ValueError('node operands must match graph inputs in order')
    if len(set(shapes)) != 1:
        raise ValueError('all tensor shapes must match without broadcasting')
    rows, cols = shapes[0]
    args = ['compile', op, str(rows), str(cols)]
    if op == 'relu':
        args.append(formats.split(',')[0][1:])
    return args, None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('model', type=Path,
                        help='ONNX float32 matrices (IR 8, opset 17) or Conv and MatMul-Add (IR 7, opset 11)')
    quant = parser.add_mutually_exclusive_group(required=True)
    quant.add_argument('--formats', metavar='IN[,IN[,IN]],OUT',
                       help='Target formats in graph order. Relu uses q12,q12 or q13,q13, '
                            'Sigmoid uses f16,q15, Tanh uses f16,f16 and Swish uses q13,q13. '
                            'Add and Sub use f16,f16,q12, and Mul uses q13,q12,q12. '
                            'Mul-Add uses q13,q12,f16,q12 and Add-Mul uses f16,f16,q13,q11. '
                            'Both chains store the intermediate result in q12. '
                            'f16 is IEEE binary16. qN represents signed int16 times 2^-N.')
    quant.add_argument('--affine', nargs=6, metavar=('XS', 'XZ', 'WS', 'WZ', 'YS', 'YZ'),
                       help='Conv UINT8 scale and zero point for input, weights and output in order.')
    quant.add_argument('--calibrate', type=Path, metavar='FILE',
                       help='MatMul-Add float32 calibration rows [M,K] in a .npy file.')
    parser.add_argument('--weight-scales', type=Path, metavar='FILE',
                        help='Float32 scales [N] in a .npy file for --calibrate (default per-channel max/127).')
    parser.add_argument('--compiler', default=CACHE / 'build/npu-toolkit/npucc',
                        help='path to npucc (default %(default)s)')
    args = parser.parse_args()
    if args.weight_scales and not args.calibrate:
        parser.error('--weight-scales requires --calibrate')
    try:
        import onnx
        from google.protobuf.message import DecodeError
    except ImportError as error:
        parser.error(f'ONNX import requires the Python onnx package ({error})')
    try:
        model = onnx.load_model_from_string(args.model.read_bytes())
        command, data = compile_args(model, args.formats, args.affine, args.calibrate, args.weight_scales)
        return subprocess.run([args.compiler, *command], input=data).returncode
    except (OSError, ValueError, FloatingPointError, DecodeError, onnx.checker.ValidationError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    raise SystemExit(main())
