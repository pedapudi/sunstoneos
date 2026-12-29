#!/usr/bin/env python3
"""Translate a static UINT8 or INT8 TFLite image classifier to ONNX.

Requires NumPy, ONNX and the optional tflite schema package (tested with
tflite 2.18.0 and flatbuffers 26.12.11). Feed the original codes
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
    OP.MAX_POOL_2D: (tf.Pool2DOptions, 1),
    OP.CONCATENATION: (tf.ConcatenationOptions, None),
    OP.PAD: (tf.PadOptions, 2),
    OP.RESHAPE: (tf.ReshapeOptions, 2),
    OP.SOFTMAX: (tf.SoftmaxOptions, 1),
}


def shape(t):
    return tuple(map(int, t.ShapeAsNumpy()))


def affine(t, axis=None):
    q = t.Quantization()
    if not q or q.DetailsType() or not q.ScaleLength() or q.ScaleLength() != q.ZeroPointLength():
        raise ValueError('expected matching scales and zero points')
    if q.ScaleLength() > 1:
        if axis is None or q.QuantizedDimension() != axis or q.ScaleLength() != shape(t)[axis]:
            raise ValueError('expected one scale per output channel')
        s, z = q.ScaleAsNumpy(), q.ZeroPointAsNumpy()
        if not np.isfinite(s).all() or (s <= 0).any() or z.any():
            raise ValueError('expected symmetric channel quantization')
        return s, z
    low = -128 if t.Type() == tf.TensorType.INT8 else 0
    s, z = q.Scale(0), q.ZeroPoint(0)
    if not (math.isfinite(s) and s > 0 and low <= z <= low + 255):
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

    if not 0 <= g.Inputs(0) < g.TensorsLength():
        raise ValueError('invalid input tensor index')
    image_type = g.Tensors(g.Inputs(0)).Type()
    if image_type not in (tf.TensorType.UINT8, tf.TensorType.INT8):
        raise ValueError('expected UINT8 or INT8 images')
    signed = image_type == tf.TensorType.INT8
    code_type = np.int8 if signed else np.uint8
    onnx_type = onnx.TensorProto.INT8 if signed else onnx.TensorProto.UINT8
    lowest = np.iinfo(code_type).min

    def tensor(i, dtype=image_type):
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
        dtype = '<i4' if t.Type() == tf.TensorType.INT32 else code_type
        return buf.DataAsNumpy().view(dtype).reshape(shape(t))

    def store(name, arr):
        tensors.append(numpy_helper.from_array(np.asarray(arr), name))
        return name

    def pair(name, params):
        s, z = params
        return [store(name + '_s', np.float32(s)), store(name + '_z', code_type(z))]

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
        values.append(helper.make_tensor_value_info(name, onnx_type, dims))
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
        version = 1
        if signed and kind != OP.RESHAPE:
            version = 3 if kind in (OP.CONV_2D, OP.DEPTHWISE_CONV_2D) else 2
        if kind not in OPTIONS or code.Version() != version:
            raise ValueError(f'unsupported builtin or version at operator {i}')
        cls, count = OPTIONS[kind]
        tab = op.BuiltinOptions()
        # A two-input Reshape can specify its entire shape in the tensor.
        explicit_shape = kind == OP.RESHAPE and not tab and not op.BuiltinOptionsType()
        sources = op.InputsLength() if kind in (OP.ADD, OP.CONCATENATION) else 1
        if ((count is not None and op.InputsLength() != count) or not sources
                or any(op.Inputs(j) not in runtime for j in range(sources)) or op.OutputsLength() != 1
                or op.Outputs(0) in runtime or op.CustomOptionsLength() or op.LargeCustomOptionsSize()
                or not (explicit_shape or tab and op.BuiltinOptionsType() == getattr(tf.BuiltinOptions, cls.__name__))
                or op.MutatingVariableInputsLength() or op.BuiltinOptions2Type()):
            raise ValueError(f'expected static dataflow with standard options at operator {i}')
        opts = cls()
        if tab:
            opts.Init(tab.Bytes, tab.Pos)
        index = op.Outputs(0)
        x, src, xq = runtime[op.Inputs(0)]
        dst = 'y' if i + 1 == g.OperatorsLength() else f'v{i}'
        y = image(index, dst)
        before, after = shape(x), shape(y)
        unchanged = kind in (OP.PAD, OP.RESHAPE, OP.MAX_POOL_2D, OP.CONCATENATION)
        if unchanged and affine(x) != affine(y):
            raise ValueError('expected a code-preserving image operation')
        yq = xq if unchanged else pair(dst, affine(y))
        if kind == OP.CONCATENATION:
            parts = [runtime[op.Inputs(j)] for j in range(sources)]
            if (len(before) != 4 or opts.Axis() not in (-1, 3)
                    or opts.FusedActivationFunction() != tf.ActivationFunctionType.NONE
                    or any(shape(t)[:-1] != before[:-1] or affine(t) != affine(y) for t, _, _ in parts)
                    or after != (*before[:-1], sum(shape(t)[-1] for t, _, _ in parts))):
                raise ValueError('expected channel concatenation with identical quantization')
            nodes.append(helper.make_node('Concat', [name for _, name, _ in parts], [dst], axis=1))
        elif kind == OP.PAD:
            pads = constant(tensor(op.Inputs(1), tf.TensorType.INT32))
            if (len(before) != 4 or pads.shape != (4, 2) or (pads < 0).any()
                    or tuple(pads.sum(axis=1) + before) != after):
                raise ValueError('expected static image padding')
            # TFLite pads with real zero, represented by the input zero point.
            widths = pads[[0, 3, 1, 2]].T.flatten().astype('i8')
            nodes.append(helper.make_node('Pad', [src, store(dst + '_pads', widths), xq[1]], [dst]))
        elif kind == OP.ADD:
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
                    or dims.shape != (2,) or tuple(dims) != after):
                raise ValueError('expected a code-preserving reshape of 1x1 logits')
            nodes.append(helper.make_node('Flatten', [src], [dst], axis=1))
        elif kind == OP.SOFTMAX:
            if (dst != 'y' or opts.Beta() != 1 or after != before or len(before) != 2
                    or affine(y) != (1/256, lowest)):
                raise ValueError('expected final unit-temperature Softmax')
            nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], ['logits']),
                          helper.make_node('Softmax', ['logits'], ['scores'], axis=1),
                          helper.make_node('QuantizeLinear', ['scores', *yq], [dst])])
        else:
            stride, pad = opts.StrideH(), opts.Padding()
            # Saturation implements ReLU6 if zero maps to the lowest code
            # and six reaches the last rounding bin, 255 steps above it.
            activation = opts.FusedActivationFunction()
            scale, zero = affine(y)
            implied = zero == lowest and (
                activation == tf.ActivationFunctionType.RELU
                or activation == tf.ActivationFunctionType.RELU6 and 6 / scale >= 255 - 0.5)
            if (len(before) != 4 or len(after) != 4 or stride <= 0 or stride != opts.StrideW()
                    or (kind != OP.AVERAGE_POOL_2D and stride > 2)
                    or pad not in (tf.Padding.SAME, tf.Padding.VALID)
                    or (activation != tf.ActivationFunctionType.NONE and not implied)):
                raise ValueError('expected supported image geometry and activation implied by the output range')
            _, h, w, channels = before
            padding = dict(auto_pad='SAME_UPPER' if pad == tf.Padding.SAME else 'VALID')
            if kind == OP.MAX_POOL_2D:
                k = opts.FilterHeight()
                if k not in (2, 3) or k != opts.FilterWidth():
                    raise ValueError('expected a square 2 or 3 pixel max pool')
                nodes.append(helper.make_node('MaxPool', [src], [dst], kernel_shape=[k]*2,
                                              strides=[stride]*2, **padding))
                runtime[index] = y, dst, yq
                continue
            group = channels if kind != OP.CONV_2D else 1
            if kind == OP.AVERAGE_POOL_2D:
                if (h != w or h > 7 or (pad == tf.Padding.SAME and stride < h)
                        or affine(x) != affine(y) or (opts.FilterHeight(), opts.FilterWidth()) != (h, w)):
                    raise ValueError('expected a global mean with unchanged quantization')
                # An even window fits the next odd kernel with zero trailing taps.
                k = h | 1
                tap = 1 if signed else 255
                weights = np.zeros((channels, 1, k, k), code_type)
                weights[:, :, :h, :w] = tap
                wparams = (1 / (h*w*tap), 0)
                padding = dict(auto_pad='VALID') if k == h else dict(pads=[0, 0, k-h, k-w])
                bias = np.zeros(channels, 'i4')
                stride = 1  # A full valid window has only one origin.
            else:
                kernel, offset = tensor(op.Inputs(1)), tensor(op.Inputs(2), tf.TensorType.INT32)
                if (opts.DilationHFactor() != 1 or opts.DilationWFactor() != 1
                        or (kind == OP.DEPTHWISE_CONV_2D and opts.DepthMultiplier() != 1)):
                    raise ValueError('expected unit dilation and one depthwise filter per channel')
                axes = (0, 3, 1, 2) if kind == OP.CONV_2D else (3, 0, 1, 2)
                weights, bias = constant(kernel).transpose(axes), constant(offset)
                wparams = affine(kernel, axes[0] if signed else None)
                bs, bz = affine(offset, 0 if signed else None)
                if signed and (np.any(wparams[1]) or (weights == -128).any()):
                    raise ValueError('expected symmetric INT8 weights')
                # Input, weight and product may each have been rounded to binary32.
                units = affine(x)[0] * np.asarray(wparams[0], dtype=np.float64)
                if (np.any(bz) or np.shape(bs) != units.shape
                        or not np.allclose(bs, units, rtol=3 * 2**-24, atol=0)):
                    raise ValueError('expected int32 bias in accumulator units')
            outputs, planes, kh, kw = weights.shape
            if (kh != kw or kh not in (1, 3, 5, 7) or planes != channels // group
                    or (kind != OP.CONV_2D and outputs != channels) or bias.shape != (outputs,)):
                raise ValueError('unsupported image kernel or bias shape')
            args = [src, *xq, store(dst + '_w', weights), *pair(dst + '_w', wparams),
                    *yq, store(dst + '_b', bias)]
            nodes.append(helper.make_node('QLinearConv', args, [dst], group=group, strides=[stride]*2,
                                          **padding))
        runtime[index] = y, dst, yq
    if index != g.Outputs(0):
        raise ValueError('expected the final operator to produce the graph output')
    graph = helper.make_graph(nodes, 'image', values[:inputs], values[-1:], tensors, value_info=values[inputs:-1])
    # A graph may consist entirely of code-preserving operations. Its
    # inputs still have physical units even without a neighbouring QLinearConv.
    preserved = {x for n in nodes if n.op_type in ('MaxPool', 'Concat', 'Pad') for x in n.input}
    for i in range(inputs):
        _, name, params = runtime[g.Inputs(i)]
        if name in preserved:
            annotation = graph.quantization_annotation.add(tensor_name=name)
            for key, value in zip(('SCALE_TENSOR', 'ZERO_POINT_TENSOR'), params):
                annotation.quant_parameter_tensor_names.add(key=key, value=value)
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
