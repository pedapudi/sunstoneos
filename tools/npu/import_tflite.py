#!/usr/bin/env python3
"""Translate a static UINT8 TFLite image classifier to ONNX.

Requires NumPy, ONNX and the optional tflite schema package (tested with
tflite 2.18.0 and flatbuffers 26.12.11). Feed the original UINT8 codes
transposed to NCHW or use --keep-rgb for interleaved input. Target requantization can differ from TFLite's
fixed-point rounding. This tool only produces a graph.
"""
import argparse
import math
from pathlib import Path
import struct

import numpy as np
import onnx
from onnx import helper, numpy_helper
import tflite as tf


OP = tf.BuiltinOperator
OPTIONS = {
    OP.ADD: (tf.AddOptions, 2),
    OP.CONV_2D: (tf.Conv2DOptions, 3),
    OP.DEPTHWISE_CONV_2D: (tf.DepthwiseConv2DOptions, 3),
    OP.AVERAGE_POOL_2D: (tf.Pool2DOptions, 1),
    OP.RESHAPE: (tf.ReshapeOptions, 2),
    OP.SOFTMAX: (tf.SoftmaxOptions, 1),
}


def shape(t):
    return tuple(map(int, t.ShapeAsNumpy()))


def affine(t):
    q = t.Quantization()
    if not q or q.DetailsType() or q.ScaleLength() != 1 or q.ZeroPointLength() != 1:
        raise ValueError('expected per-tensor quantization')
    s, z = q.Scale(0), q.ZeroPoint(0)
    if not (math.isfinite(s) and s > 0 and 0 <= z <= 255):
        raise ValueError('invalid quantization parameters')
    return s, z


def convert(data, *, keep_rgb=False):
    if not tf.Model.ModelBufferHasIdentifier(data, 0):
        raise ValueError('expected a TFL3 file')
    model = tf.Model.GetRootAs(data)
    if model.Version() != 3 or model.SubgraphsLength() != 1:
        raise ValueError('expected a single TFLite v3 subgraph')
    g = model.Subgraphs(0)
    if not g.InputsLength() or g.OutputsLength() != 1 or not g.OperatorsLength():
        raise ValueError('expected image inputs and one output')
    nodes, tensors, values = [], [], []

    def tensor(i, dtype=tf.TensorType.UINT8):
        if not 0 <= i < g.TensorsLength():
            raise ValueError('invalid tensor index')
        t = g.Tensors(i)
        if (t.Type() != dtype or t.IsVariable() or t.Sparsity() or not t.ShapeLength()
                or min(shape(t)) <= 0 or t.Buffer() >= model.BuffersLength()
                or model.Buffers(t.Buffer()).Offset() or model.Buffers(t.Buffer()).Size()
                or (t.ShapeSignatureLength() and tuple(t.ShapeSignatureAsNumpy()) != shape(t))):
            raise ValueError(f'expected a static dense tensor of the required type at {i}')
        return t

    def constant(t):
        buf = model.Buffers(t.Buffer())
        if not buf.DataLength():
            raise ValueError('expected an inline constant')
        dtype = '<i4' if t.Type() == tf.TensorType.INT32 else 'u1'
        return buf.DataAsNumpy().view(dtype).reshape(shape(t))

    def store(name, arr):
        tensors.append(numpy_helper.from_array(np.asarray(arr), name))
        return name

    def pair(name, params):
        s, z = params
        return [store(name + '_s', np.float32(s)), store(name + '_z', np.uint8(z))]

    def image(i, name, *, rgb=False):
        t = tensor(i)
        dims = shape(t)
        if len(dims) not in (2, 4) or dims[0] != 1 or model.Buffers(t.Buffer()).DataLength():
            raise ValueError('expected a single runtime image or class vector')
        if len(dims) == 4:
            if dims[3] >= 1 << 14:  # Check the descriptor field before allocating a mean kernel.
                raise ValueError('too many image channels')
            if not rgb:
                dims = (1, dims[3], dims[1], dims[2])
        values.append(helper.make_tensor_value_info(name, onnx.TensorProto.UINT8, dims))
        return t

    # Every runtime tensor has its own affine, including skip connections.
    runtime = {}
    for i in range(g.InputsLength()):
        index = g.Inputs(i)
        name = f'x{i}' if i else 'x'
        t = image(index, name, rgb=keep_rgb)
        if index in runtime or len(shape(t)) != 4:
            raise ValueError('expected distinct NHWC inputs')
        if keep_rgb:
            if shape(t)[3] != 3:
                raise ValueError('expected an RGB input')
            # Represent the source tensor exactly in ONNX. The sequence
            # compiler folds this transpose into the first convolution.
            nodes.append(helper.make_node('Transpose', [name], [name + '_planes'], perm=[0, 3, 1, 2]))
            name += '_planes'
        runtime[index] = t, name, pair(name, affine(t))
    inputs = len(values)
    for i in range(g.OperatorsLength()):
        op = g.Operators(i)
        if op.OpcodeIndex() >= model.OperatorCodesLength():
            raise ValueError('invalid opcode index')
        code = model.OperatorCodes(op.OpcodeIndex())
        kind = code.BuiltinCode()
        if kind not in OPTIONS or code.Version() != 1:
            raise ValueError(f'unsupported builtin or version at operator {i}')
        cls, count = OPTIONS[kind]
        tab = op.BuiltinOptions()
        if (op.InputsLength() != count or op.Inputs(0) not in runtime or op.OutputsLength() != 1
                or (kind == OP.ADD and op.Inputs(1) not in runtime)
                or op.Outputs(0) in runtime or not tab or op.CustomOptionsLength() or op.LargeCustomOptionsSize()
                or op.BuiltinOptionsType() != getattr(tf.BuiltinOptions, cls.__name__)
                or op.MutatingVariableInputsLength() or op.BuiltinOptions2Type()):
            raise ValueError(f'expected static dataflow with standard options at operator {i}')
        opts = cls()
        opts.Init(tab.Bytes, tab.Pos)
        index = op.Outputs(0)
        x, src, xq = runtime[op.Inputs(0)]
        dst = 'y' if i + 1 == g.OperatorsLength() else f'v{i}'
        y = image(index, dst)
        before, after = shape(x), shape(y)
        yq = xq if kind == OP.RESHAPE else pair(dst, affine(y))
        if kind == OP.ADD:
            skip, other, oq = runtime[op.Inputs(1)]
            if (len(before) != 4 or before != after or shape(skip) != after
                    or opts.FusedActivationFunction() != tf.ActivationFunctionType.NONE):
                raise ValueError('expected equal-shaped runtime Add operands without activation')
            left, right, total = dst + '_left', dst + '_right', dst + '_sum'
            nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], [left]),
                          helper.make_node('DequantizeLinear', [other, *oq], [right]),
                          helper.make_node('Add', [left, right], [total]),
                          helper.make_node('QuantizeLinear', [total, *yq], [dst])])
        elif kind == OP.RESHAPE:
            dims = constant(tensor(op.Inputs(1), tf.TensorType.INT32))
            if (before[:3] != (1, 1, 1) or after != (1, before[-1])
                    or dims.shape != (2,) or tuple(dims) != after or affine(y) != affine(x)):
                raise ValueError('expected a code-preserving reshape of 1x1 logits')
            nodes.append(helper.make_node('Flatten', [src], [dst], axis=1))
        elif kind == OP.SOFTMAX:
            if (dst != 'y' or opts.Beta() != 1 or after != before or len(before) != 2
                    or affine(y) != (1/256, 0)):
                raise ValueError('expected final unit-temperature UINT8 Softmax')
            nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], ['logits']),
                          helper.make_node('Softmax', ['logits'], ['scores'], axis=1),
                          helper.make_node('QuantizeLinear', ['scores', *yq], [dst])])
        else:
            stride, pad = opts.StrideH(), opts.Padding()
            if (len(before) != 4 or len(after) != 4 or stride not in (1, 2) or stride != opts.StrideW()
                    or pad not in (tf.Padding.SAME, tf.Padding.VALID)
                    or opts.FusedActivationFunction() != tf.ActivationFunctionType.NONE):
                raise ValueError('expected image filters with unit or double stride and no fused activation')
            _, h, w, channels = before
            group = channels if kind != OP.CONV_2D else 1
            if kind == OP.AVERAGE_POOL_2D:
                if (h != w or h not in (1, 3, 5, 7) or pad != tf.Padding.VALID or affine(x) != affine(y)
                        or (opts.FilterHeight(), opts.FilterWidth()) != (h, w)):
                    raise ValueError('expected a valid global mean with unchanged quantization')
                # The entire odd window contributes equally. No border or half-code ties.
                weights = np.full((channels, 1, h, w), 255, 'u1')
                wparams = (1 / (h*w*255), 0)
                bias = np.zeros(channels, 'i4')
                stride = 1  # A full valid window has only one origin.
            else:
                kernel, offset = tensor(op.Inputs(1)), tensor(op.Inputs(2), tf.TensorType.INT32)
                if (opts.DilationHFactor() != 1 or opts.DilationWFactor() != 1
                        or (kind == OP.DEPTHWISE_CONV_2D and opts.DepthMultiplier() != 1)):
                    raise ValueError('expected unit dilation and one depthwise filter per channel')
                axes = (0, 3, 1, 2) if kind == OP.CONV_2D else (3, 0, 1, 2)
                weights, bias = constant(kernel).transpose(axes), constant(offset)
                wparams = affine(kernel)
                bs, bz = affine(offset)
                # Input, weight and product may each have been rounded to binary32.
                if bz or not math.isclose(bs, affine(x)[0]*wparams[0], rel_tol=3 * 2**-24):
                    raise ValueError('expected int32 bias in accumulator units')
            outputs, planes, kh, kw = weights.shape
            if (kh != kw or kh not in (1, 3, 5, 7) or planes != channels // group
                    or (kind != OP.CONV_2D and outputs != channels) or bias.shape != (outputs,)):
                raise ValueError('unsupported image kernel or bias shape')
            args = [src, *xq, store(dst + '_w', weights), *pair(dst + '_w', wparams),
                    *yq, store(dst + '_b', bias)]
            nodes.append(helper.make_node('QLinearConv', args, [dst], group=group, strides=[stride]*2,
                                          auto_pad='SAME_UPPER' if pad == tf.Padding.SAME else 'VALID'))
        runtime[index] = y, dst, yq
    if index != g.Outputs(0):
        raise ValueError('expected the final operator to produce the graph output')
    graph = helper.make_graph(nodes, 'image', values[:inputs], values[-1:], tensors, value_info=values[inputs:-1])
    result = helper.make_model(graph, opset_imports=[helper.make_opsetid('', 19)])
    onnx.checker.check_model(result, full_check=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--keep-rgb', action='store_true', help='keep NHWC input for fused RGB convolutions')
    args = parser.parse_args()
    try:
        model = convert(args.source.read_bytes(), keep_rgb=args.keep_rgb)
        args.output.write_bytes(model.SerializeToString())
    except (OSError, ValueError, IndexError, struct.error, onnx.checker.ValidationError,
            onnx.shape_inference.InferenceError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
