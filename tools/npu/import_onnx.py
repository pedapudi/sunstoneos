#!/usr/bin/env python3
"""Compile one ONNX elementwise operation or convolution to an A733 network binary on stdout."""
import argparse
import os
from pathlib import Path
import subprocess

CACHE = Path(os.environ.get('SUNSTONE_CACHE', '~/.cache/sunstoneos')).expanduser()
FORMATS = {
    'Relu': ('q12,q12', 'q13,q13'),
    'Add': ('f16,f16,q12',),
    'Sub': ('f16,f16,q12',),
    'Mul': ('q13,q12,q12',),
}


def convolution(graph, shapes, affine):
    import numpy as np
    from onnx import numpy_helper

    node = graph.node[0]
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
        weights = np.rint(weights / ws) + wz
        bias = np.rint(bias / (xs * ws))
    if (bias < -2**31).any() or (bias >= 2**31).any():
        raise ValueError('quantized bias exceeds int32')
    data = weights.clip(0, 255).astype('u1').tobytes() + bias.astype('<i4').tobytes()
    command = ['compile', 'conv', str(width), str(height), str(channels), str(outputs)]
    for scale, zero in ((xs, xz), (ws, wz), (ys, yz)):
        command.extend((format(scale, '.9g'), str(zero)))
    return command, data


def compile_args(model, formats, affine=None):
    import onnx

    graph = model.graph
    if (model.functions or model.training_info or len(graph.node) != 1 or graph.sparse_initializer
            or graph.quantization_annotation or graph.value_info):
        raise ValueError('expected one node with only graph inputs, constants and outputs')
    node = graph.node[0]
    op = node.op_type
    conv = op == 'Conv'
    ir, opset = (7, 11) if conv else (8, 17)
    if (node.domain or model.ir_version != ir
            or [(o.domain, o.version) for o in model.opset_import] != [('', opset)]):
        raise ValueError(f'expected ONNX IR {ir} with the default opset {opset} only')
    if conv:
        if not affine:
            raise ValueError('Conv requires --affine XS XZ WS WZ YS YZ')
        attrs = {a.name: list(a.ints) for a in node.attribute}
        if attrs != dict(kernel_shape=[3, 3], strides=[1, 1], pads=[0, 0, 0, 0]):
            raise ValueError('expected a 3x3 Conv with unit strides and zero padding')
        if any(t.data_type != onnx.TensorProto.FLOAT or t.data_location or t.external_data
               or t.HasField('segment') for t in graph.initializer):
            raise ValueError('expected inline float32 constants')
    elif node.attribute or graph.initializer or op not in FORMATS:
        raise ValueError('expected Relu, Add, Sub or Mul without attributes, or a 3x3 Conv')
    elif formats not in FORMATS[op]:
        raise ValueError(f"{op} requires --formats {' or '.join(FORMATS[op])}")

    onnx.checker.check_model(model)
    if list(node.output) != [v.name for v in graph.output]:
        raise ValueError('node result must match the graph output')
    rank = 4 if conv else 2
    shapes = []
    for value in (*graph.input, *graph.output):
        tensor = value.type.tensor_type
        dims = tuple(d.dim_value for d in tensor.shape.dim)
        if tensor.elem_type != onnx.TensorProto.FLOAT or len(dims) != rank or min(dims) <= 0:
            raise ValueError(f'expected a static rank-{rank} float32 tensor for {value.name!r}')
        shapes.append(dims)
    if conv:
        return convolution(graph, shapes, affine)

    # The compiler binds by position. Swapping operands changes Sub and the scales of Mul.
    if list(node.input) != [v.name for v in graph.input]:
        raise ValueError('node operands must match graph inputs in order')
    if len(set(shapes)) != 1:
        raise ValueError('all tensor shapes must match without broadcasting')
    rows, cols = shapes[0]
    args = ['compile', op.lower(), str(rows), str(cols)]
    if op == 'Relu':
        args.append(formats.split(',')[0][1:])
    return args, None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('model', type=Path, help='ONNX float32 matrices (IR 8, opset 17) or Conv (IR 7, opset 11)')
    quant = parser.add_mutually_exclusive_group(required=True)
    quant.add_argument('--formats', metavar='IN[,IN],OUT',
                       help='Target formats in graph order. Relu uses q12,q12 or q13,q13, '
                            'Add and Sub use f16,f16,q12, and Mul uses q13,q12,q12. '
                            'f16 is IEEE binary16. qN represents signed int16 times 2^-N.')
    quant.add_argument('--affine', nargs=6, metavar=('XS', 'XZ', 'WS', 'WZ', 'YS', 'YZ'),
                       help='Conv UINT8 scale and zero point for input, weights and output in order.')
    parser.add_argument('--compiler', default=CACHE / 'build/npu-toolkit/npucc',
                        help='path to npucc (default %(default)s)')
    args = parser.parse_args()
    try:
        import onnx
        from google.protobuf.message import DecodeError
    except ImportError as error:
        parser.error(f'ONNX import requires the Python onnx package ({error})')
    try:
        model = onnx.load_model_from_string(args.model.read_bytes())
        command, data = compile_args(model, args.formats, args.affine)
        return subprocess.run([args.compiler, *command], input=data).returncode
    except (OSError, ValueError, FloatingPointError, DecodeError, onnx.checker.ValidationError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    raise SystemExit(main())
