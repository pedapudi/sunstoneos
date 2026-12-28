#!/usr/bin/env python3
"""Compile one ONNX elementwise operation to an A733 network binary on stdout."""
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


def compile_args(model, formats):
    import onnx

    graph = model.graph
    if model.ir_version != 8 or [(op.domain, op.version) for op in model.opset_import] != [('', 17)]:
        raise ValueError('expected ONNX IR 8 with the default opset 17 only')
    if (model.functions or model.training_info or len(graph.node) != 1 or graph.initializer
            or graph.sparse_initializer or graph.quantization_annotation or graph.value_info):
        raise ValueError('expected one node with only graph inputs and outputs')
    node = graph.node[0]
    op = node.op_type
    if node.domain or node.attribute or op not in FORMATS:
        raise ValueError('expected Relu, Add, Sub or Mul in the default domain without attributes')
    if formats not in FORMATS[op]:
        raise ValueError(f"{op} requires --formats {' or '.join(FORMATS[op])}")

    onnx.checker.check_model(model)
    # The compiler binds by position. Swapping operands changes Sub and the scales of Mul.
    if (list(node.input) != [v.name for v in graph.input]
            or list(node.output) != [v.name for v in graph.output]):
        raise ValueError('node operands and result must match graph inputs and output in order')
    shapes = set()
    for value in (*graph.input, *graph.output):
        tensor = value.type.tensor_type
        dims = tuple(d.dim_value for d in tensor.shape.dim)
        if tensor.elem_type != onnx.TensorProto.FLOAT or len(dims) != 2 or min(dims) <= 0:
            raise ValueError(f'expected a static float32 matrix for {value.name!r}')
        shapes.add(dims)
    if len(shapes) != 1:
        raise ValueError('all tensor shapes must match without broadcasting')
    rows, cols = shapes.pop()
    args = ['compile', op.lower(), str(rows), str(cols)]
    if op == 'Relu':
        args.append(formats.split(',')[0][1:])
    return args


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('model', type=Path, help='ONNX IR 8, opset 17, equal float32 matrix shapes')
    parser.add_argument('--formats', required=True, metavar='IN[,IN],OUT',
                        help='Target formats in graph order. Relu uses q12,q12 or q13,q13, '
                             'Add and Sub use f16,f16,q12, and Mul uses q13,q12,q12. '
                             'f16 is IEEE binary16. qN represents signed int16 times 2^-N.')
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
        command = compile_args(model, args.formats)
        return subprocess.run([args.compiler, *command]).returncode
    except (OSError, ValueError, DecodeError, onnx.checker.ValidationError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    raise SystemExit(main())
