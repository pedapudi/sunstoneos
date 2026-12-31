#!/usr/bin/env python3
"""Compile a static TFLite graph to an A733 pack or export ONNX.

Requires NumPy, ONNX and the optional tflite schema package (tested with
tflite 2.18.0 and flatbuffers 26.12.11). A variable batch is fixed at
one. Float images keep LiteRT order across explicit quantization and
dequantization. For quantized UINT8 and INT8 images, transpose to NCHW
or use --keep-rgb for interleaved input.
Use --single-round to allow faster filters with different rounding.
Use --cpu-detection to split a supported detector into a byte-output
graph and a CPU decoder configuration.
"""
import argparse
from collections import Counter
import math
from pathlib import Path
import struct
import subprocess

import numpy as np
import onnx
from onnx import helper, numpy_helper
import tflite as tf

from conv_onnx import _padding
from quantize import q31, requantize_i32


OP = tf.BuiltinOperator
BYTES = {tf.TensorType.INT8: np.int8, tf.TensorType.UINT8: np.uint8}
BINARY = (OP.ADD, OP.MUL, OP.SUB)
RELU_LIMITS = {OP.RELU: (0, None), OP.RELU6: (0, 6), OP.RELU_N1_TO_1: (-1, 1), OP.RELU_0_TO_1: (0, 1)}
ACT = tf.ActivationFunctionType
FUSED = {ACT.RELU: OP.RELU, ACT.RELU6: OP.RELU6, ACT.RELU_N1_TO_1: OP.RELU_N1_TO_1}
UNARY = {
    **dict.fromkeys(RELU_LIMITS),
    OP.ABS: tf.AbsOptions, OP.RSQRT: None, OP.EXP: tf.ExpOptions, OP.ELU: None,
    OP.LOGISTIC: None, OP.TANH: None, OP.GELU: tf.GeluOptions,
    OP.HARD_SWISH: tf.HardSwishOptions, OP.LEAKY_RELU: tf.LeakyReluOptions,
}
IMAGE = (OP.CONV_2D, OP.DEPTHWISE_CONV_2D, OP.AVERAGE_POOL_2D, OP.MAX_POOL_2D)
OPTIONS = {
    OP.CAST: (tf.CastOptions, 1),
    OP.SUB: (tf.SubOptions, 2),
    OP.SCATTER_ND: (tf.ScatterNdOptions, 3),
    OP.ADD: (tf.AddOptions, 2),
    OP.MUL: (tf.MulOptions, 2),
    **{k: (cls, 1) for k, cls in UNARY.items()},
    OP.PRELU: (None, 2),
    OP.RESIZE_BILINEAR: (tf.ResizeBilinearOptions, 2),
    OP.RESIZE_NEAREST_NEIGHBOR: (tf.ResizeNearestNeighborOptions, 2),
    OP.FULLY_CONNECTED: (tf.FullyConnectedOptions, None),
    OP.CONV_2D: (tf.Conv2DOptions, 3),
    OP.DEPTHWISE_CONV_2D: (tf.DepthwiseConv2DOptions, 3),
    OP.AVERAGE_POOL_2D: (tf.Pool2DOptions, 1),
    OP.MAX_POOL_2D: (tf.Pool2DOptions, 1),
    OP.CONCATENATION: (tf.ConcatenationOptions, None),
    OP.PAD: (tf.PadOptions, 2),
    OP.QUANTIZE: (tf.QuantizeOptions, 1),
    OP.RESHAPE: (tf.ReshapeOptions, 2),
    OP.SOFTMAX: (tf.SoftmaxOptions, 1),
    OP.STRIDED_SLICE: (tf.StridedSliceOptions, 4), OP.REVERSE_V2: (tf.ReverseV2Options, 2),
    OP.TRANSPOSE: (tf.TransposeOptions, 2),
}


def shape(t):
    return tuple(map(int, t.ShapeAsNumpy())) if t.ShapeLength() else ()


def affine(t, axis=None, *, bias_axis=None):
    q = t.Quantization()
    if not q or q.DetailsType() or not q.ScaleLength() or q.ScaleLength() != q.ZeroPointLength():
        raise ValueError('expected matching scales and zero points')
    if q.ScaleLength() > 1:
        # Some depthwise exports copy the kernel channel axis onto a
        # rank-one bias. The scale count must still match the bias length.
        dims = (axis, bias_axis) if len(shape(t)) == 1 else (axis,)
        if axis is None or q.QuantizedDimension() not in dims or q.ScaleLength() != shape(t)[axis]:
            raise ValueError('expected one scale per output channel')
        s, z = q.ScaleAsNumpy(), q.ZeroPointAsNumpy()
        if not np.isfinite(s).all() or (s <= 0).any() or z.any():
            raise ValueError('expected symmetric channel quantization')
        return s, z
    if t.Type() not in (*BYTES, tf.TensorType.INT16, tf.TensorType.INT32):
        raise ValueError('expected integer quantization')
    bounds = np.iinfo(PLAIN[t.Type()])
    s, z = q.Scale(0), q.ZeroPoint(0)
    if not (math.isfinite(s) and s > 0 and bounds.min <= z <= bounds.max):
        raise ValueError('invalid quantization parameters')
    return s, z


def read_model(data):
    if not tf.Model.ModelBufferHasIdentifier(data, 0):
        raise ValueError('expected a TFL3 file')
    model = tf.Model.GetRootAs(data)
    if model.Version() != 3 or model.SubgraphsLength() != 1:
        raise ValueError('expected a single TFLite v3 subgraph')
    g = model.Subgraphs(0)
    if not g.InputsLength() or not g.OutputsLength() or not g.OperatorsLength():
        raise ValueError('expected inputs and outputs')
    return model


def dense(model, i, dtype, *, scalar=False, batch_one=False, variable=False):
    g = model.Subgraphs(0)
    if not 0 <= i < g.TensorsLength():
        raise ValueError('invalid tensor index')
    t = g.Tensors(i)
    # Specialize a variable batch to one only on runtime tensors.
    # Constants and all other axes must have fixed dimensions.
    dims = shape(t)
    if t.ShapeSignatureLength():
        signature = tuple(t.ShapeSignatureAsNumpy())
        if signature != dims and not (batch_one and dims[:1] == (1,) and signature == (-1, *dims[1:])):
            raise ValueError(f'expected fixed tensor dimensions at {i}')
    if (t.Type() != dtype or t.IsVariable() != variable or t.Sparsity() or not scalar and not t.ShapeLength()
            or any(d <= 0 for d in dims) or t.Buffer() >= model.BuffersLength()
            or model.Buffers(t.Buffer()).Offset() or model.Buffers(t.Buffer()).Size()):
        raise ValueError(f'expected a static dense tensor of the required type at {i}')
    return t


def detector(data):
    """Return the byte outputs to compile and an application CPU decoder configuration."""
    from flatbuffers import flexbuffers
    model = read_model(data)
    g = model.Subgraphs(0)
    last = g.Operators(g.OperatorsLength() - 1)
    if (last.OpcodeIndex() >= model.OperatorCodesLength() or last.InputsLength() != 3
            or last.OutputsLength() != 4 or last.MutatingVariableInputsLength()
            or any(not 0 <= i < g.TensorsLength() for i in (*last.InputsAsNumpy(), *last.OutputsAsNumpy()))):
        raise ValueError('invalid detection operator')
    code = model.OperatorCodes(last.OpcodeIndex())
    if (code.BuiltinCode() != OP.CUSTOM or code.Version() != 1
            or code.CustomCode() != b'TFLite_Detection_PostProcess'
            or last.CustomOptionsFormat() != tf.CustomOptionsFormat.FLEXBUFFERS
            or not last.CustomOptionsLength() or last.LargeCustomOptionsSize()
            or list(last.OutputsAsNumpy()) != list(g.OutputsAsNumpy())
            or any(g.Tensors(i).Type() != tf.TensorType.FLOAT32 for i in g.OutputsAsNumpy())):
        raise ValueError('expected final TFLite_Detection_PostProcess with four float outputs')
    opts = flexbuffers.Loads(last.CustomOptionsAsNumpy().tobytes())
    if not isinstance(opts, dict):
        raise ValueError('expected detection options')
    limit, classes = opts.get('max_detections'), opts.get('num_classes')
    scales = [opts.get(k + '_scale') for k in 'yxhw']
    threshold, iou = opts.get('nms_score_threshold'), opts.get('nms_iou_threshold')
    if (opts.get('use_regular_nms') or opts.get('max_classes_per_detection') != 1
            or not all(type(v) is int and v > 0 for v in (limit, classes))
            or not all(type(v) in (int, float) and math.isfinite(v) for v in (*scales, iou))
            or type(threshold) not in (int, float) or not threshold < math.inf
            or min(scales) <= 0 or not 0 < iou <= 1):
        raise ValueError('expected fast NMS with one class per detection and valid scales and thresholds')

    # Some exports dequantize both inputs immediately before detection.
    # Keep the byte producers on the device and decode the same codes here.
    boxes, scores, anchor = map(int, last.InputsAsNumpy())
    dtype = g.Tensors(anchor).Type()
    if dtype not in (tf.TensorType.FLOAT32, tf.TensorType.UINT8):
        raise ValueError('expected float or UINT8 anchors')
    a = dense(model, anchor, dtype)
    dims = shape(a)
    count = math.prod(dims) // 4
    if dims != (count, 4) and not (dtype == tf.TensorType.FLOAT32 and dims == (count * 4,)):
        raise ValueError('expected one (y,x,h,w) anchor per box')
    buf = model.Buffers(a.Buffer())
    producers = {op.Outputs(j): op for op in map(g.Operators, range(g.OperatorsLength() - 1))
                 for j in range(op.OutputsLength())}
    if not buf.DataLength() or anchor in g.InputsAsNumpy() or anchor in producers:
        raise ValueError('expected inline anchors')
    raw = buf.DataAsNumpy()
    if dtype == tf.TensorType.FLOAT32:
        anchors = raw.view('<f4')

        def before_dequant(i):
            op = producers.get(i)
            if not op or op.OpcodeIndex() >= model.OperatorCodesLength():
                raise ValueError('missing detection input producer')
            code = model.OperatorCodes(op.OpcodeIndex())
            if (code.BuiltinCode() != OP.DEQUANTIZE or code.Version() not in (1, 2) or op.InputsLength() != 1
                    or op.OutputsLength() != 1 or op.CustomOptionsLength() or op.MutatingVariableInputsLength()
                    or not 0 <= op.Inputs(0) < g.TensorsLength()):
                raise ValueError('expected byte inputs to float detection through DEQUANTIZE')
            signed = code.Version() == 2 and g.Tensors(op.Inputs(0)).Type() == tf.TensorType.INT8
            source = dense(model, op.Inputs(0), tf.TensorType.INT8 if signed else tf.TensorType.UINT8)
            if shape(source) != shape(dense(model, i, dtype)):
                raise ValueError('expected unchanged shape through DEQUANTIZE')
            return op.Inputs(0), source

        (boxes, b), (scores, s) = map(before_dequant, (boxes, scores))
    else:
        scale, zero = affine(a)
        anchors = (raw.astype('f4') - zero) * scale
        b, s = (dense(model, i, tf.TensorType.UINT8) for i in (boxes, scores))
    anchors = anchors.reshape(count, 4)
    width = shape(s)[-1]
    if (shape(b) != (1, count, 4) or shape(s) != (1, count, width)
            or width - classes not in (0, 1) or not np.isfinite(anchors).all()
            or (anchors[:, 2:] <= 0).any()):
        raise ValueError('expected matching box, score and anchor rows with optional background')
    bs, bz = affine(b)
    ss, sz = affine(s)
    # Flipping the sign bit puts INT8 scores in ascending bucket order.
    # Use the lowest possible score for models with no cutoff (-infinity).
    score_xor = 128 if s.Type() == tf.TensorType.INT8 else 0
    sz += score_xor
    threshold = max(threshold, -sz * ss)
    # The four coordinates each have only 256 possible input codes.
    # Precompute centre offsets and half extents so the device needs no exp().
    box_type = 'i1' if b.Type() == tf.TensorType.INT8 else 'u1'
    codes = (np.arange(256, dtype='u1').view(box_type).astype('f4') - bz) * bs
    decode = codes[:, None].astype('f8') / np.asarray(scales, dtype='f4')
    decode[:, 2:] = np.exp(decode[:, 2:]) * 0.5
    if not np.isfinite(decode).all():
        raise ValueError('invalid box scale')

    def rows(values):
        return ''.join('    {' + ', '.join(float(x).hex() for x in row) + '},\n' for row in values)

    header = f'''#pragma once
#include "npu_detection.h"
enum {{ NPU_DETECTION_WORK = {count} + 256, NPU_MAX_DETECTIONS = {min(count, limit)} }};
static const float npu_anchors[][4] = {{
{rows(anchors)}}};
static const double npu_decode[][4] = {{
{rows(decode)}}};
static const struct npu_detector npu_detection_model = {{
    {count}, {width}, {width - classes}, NPU_MAX_DETECTIONS,
    {threshold}, {iou}, {ss}, {sz}, npu_anchors, npu_decode, {score_xor}
}};
'''
    return [boxes, scores], header


def scatter_span(indices, before, after):
    """Prove that every update goes to the same translated tensor interval."""
    depth = indices.shape[-1]
    axes = [i for i, (a, b) in enumerate(zip(before, after)) if a != b]
    if (len(before) != 4 or len(after) != 4 or not 1 <= depth <= 4
            or indices.shape[:-1] + after[depth:] != before or len(axes) != 1):
        raise ValueError('expected a scatter into one larger tensor axis')
    axis, = axes
    start = int(indices.flat[axis])
    end = after[axis] - start - before[axis]
    if min(start, end) < 0:
        raise ValueError('scatter span exceeds the output')
    for i, n in enumerate(before[:depth]):
        grid = np.arange(n).reshape((1,) * i + (n,) + (1,) * (depth-i-1))
        if (indices[..., i] != grid + (start if i == axis else 0)).any():
            raise ValueError('expected contiguous scatter indices in update order')
    return axis, start, end


def rounded_shift(v, bits):
    """Round ties away from zero when dividing by a power of two."""
    return (v + (1 << (bits-1)) - (v < 0)) >> bits if bits else v


def fixed_mul(v, scale, *, fractional_bits=0):
    """TFLite reference integer multiply. Round the high product before the right shift."""
    v = np.asarray(v, dtype='i8')
    q, shift = q31(scale)
    shift -= fractional_bits
    if shift < -31:
        raise ValueError('fixed-point right shift exceeds signed accumulator width')
    if (np.abs(v) > 0x7fffffff >> max(shift, 0)).any():
        raise ValueError('fixed-point multiplier would overflow a signed accumulator')
    high = ((v << max(shift, 0)) * q + (1 << 30)) >> 31
    return rounded_shift(high, max(-shift, 0))


def hard_swish(v, xs, ys):
    """TFLite byte HardSwish uses a Q15 gate and seven extra input bits."""

    def multiplier(unit):
        q, shift = q31(np.float32(xs / 128) / np.float32(unit))
        return min((q + 32768) >> 16, 32767), shift

    gain, shift = multiplier(ys)
    slope, exponent = multiplier(3 / 32768)
    if shift > 0:
        raise ValueError('expected a nonpositive HardSwish output exponent')
    v = v << 7
    scaled = (v * gain + 16384) >> 15

    # Scale to [-1, 1] with saturation. Keep the final left shift
    # after the rounded high product so the slope can reach both limits.
    gate = np.clip(v << max(exponent - 1, 0), -32768, 32767)
    gate = (gate * slope + 16384) >> 15
    gate = np.clip(gate * 2, -32768, 32767) if exponent > 0 else rounded_shift(gate, -exponent)
    gate = (gate + 32768) >> 1

    # Truncate the gated product toward zero before the output shift.
    product = np.sign(scaled) * ((np.abs(scaled) * gate) >> 15)
    return rounded_shift(product, -shift)


def rsqrt(v, xs, ys):
    """TFLite 2.14 RsqrtEvalQuantized on nonnegative INT8 inputs."""
    if (v < 0).any():
        raise ValueError('Rsqrt requires a nonnegative input domain')

    # GetInvSqrtQuantizedMultiplierExp normalizes each positive integer
    # by powers of four, then performs five Newton steps with 28 fraction bits.
    def high(a, b):
        return (a * b + (1 << 30)) >> 31

    n = np.maximum(v, 1)
    pairs = (29 - np.frexp(n)[1]) // 2
    quarter = n << (2 * pairs - 2)
    x = np.full_like(n, 1 << 28)
    for _ in range(5):
        cube = np.minimum(high(high(x, x), x) << 6, 0x7fffffff)
        x = (high(3 << 27, x) - high(quarter, cube)) << 3
    # Fold the normalization exponent into the shift to Q20.
    shift = 31 - 20 + (11 - pairs)
    q20 = (high(x, q31(math.sqrt(.5))[0]) + (1 << (shift - 1))) >> shift
    q20[n == 1] = 1 << 20
    gain = np.float64(1) / (np.sqrt(np.float32(xs)) * np.float32(ys))
    return fixed_mul(q20, gain, fractional_bits=20)


def libm(name, values):
    # TFLite fills byte tables with the scalar binary32 functions.
    # NumPy SIMD approximations can move a result across a rounding tie.
    import ctypes
    fn = getattr(ctypes.CDLL(None), name)
    fn.argtypes, fn.restype = [ctypes.c_float], ctypes.c_float
    return np.fromiter(map(fn, values), 'f4', count=len(values))


def round_codes(v):
    # Widen after scaling so the addition cannot create a halfway case.
    q = np.copysign(np.floor(np.abs(v).astype('f8') + .5), v)
    if not (np.abs(q) < 2**31).all():
        raise ValueError('activation exceeds signed quantization range')
    return q.astype('i8')


def relu_limits(kind, y):
    # QuantizedReluX and CalculateActivationRangeQuantized round the
    # endpoints in output units before adding the zero point.
    scale, zero = affine(y)
    low = np.iinfo(BYTES[y.Type()]).min
    a, b = RELU_LIMITS[kind]

    def code(value):
        with np.errstate(over='ignore'):
            return int(round_codes(np.float32(value / scale))) + zero

    return max(low, code(a)), low + 255 if b is None else min(low + 255, code(b))


def unary_codes(kind, x, y, opts):
    (xs, xz), (ys, yz) = affine(x), affine(y)
    dtype = BYTES[x.Type()]
    low = np.iinfo(dtype).min
    v = np.arange(256, dtype='u1').view(dtype).astype('i8') - xz
    if kind in (OP.ABS, OP.RSQRT, OP.EXP, OP.ELU) and dtype != np.int8:
        raise ValueError('expected signed byte input for this unary operation')
    if kind == OP.HARD_SWISH:
        v = hard_swish(v, xs, ys)
    elif kind == OP.RSQRT:
        q = rsqrt(v, xs, ys)
        v = np.where(v == 0, 127 - yz, q)
    elif kind in RELU_LIMITS or kind in (OP.ABS, OP.LEAKY_RELU):
        # QuantizedReluX rounds the rescaled input and the real bounds
        # separately, with all ratios computed in binary32.
        if kind == OP.ABS:
            v = np.abs(v)
        if kind == OP.LEAKY_RELU:
            neg = v < 0
            v[neg] = fixed_mul(v[neg], np.float32(xs * opts.Alpha()) / np.float32(ys))
            v[~neg] = fixed_mul(v[~neg], np.float32(xs / ys))
        else:
            v = fixed_mul(v, np.float32(xs / ys))
        if kind in RELU_LIMITS:
            return np.clip(v + yz, *relu_limits(kind, y)).astype(dtype)
    else:
        # LUTPopulateInt8 multiplies by a rounded reciprocal before
        # rounding ties away from zero, then adds the output zero point.
        v = v.astype('f4') * np.float32(xs)
        if kind == OP.TANH:
            if (ys, yz) != (1/128, low + 128):
                raise ValueError('expected Tanh output in units of 1/128 about the midpoint')
            v = libm('tanhf', v)
        elif kind == OP.LOGISTIC:
            if (ys, yz) != (1/256, low):
                raise ValueError('expected Logistic output in units of 1/256 from zero')
            v = 1 / (1 + libm('expf', -v))
        elif kind == OP.ELU:
            v[v < 0] = libm('expm1f', v[v < 0])
        elif kind == OP.EXP:
            v = libm('expf', v)
        elif opts.Approximate():
            u = np.float32(math.sqrt(2/math.pi)) * (v + np.float32(.044715) * v * v * v)
            v = .5 * v * (1 + libm('tanhf', u))
        else:
            v = .5 * v * libm('erfcf', v * np.float32(-math.sqrt(.5)))
        v = round_codes(v * np.float32(1 / ys))
    return np.clip(v + yz, low, low+255).astype(dtype)


def binary_codes(kind, x, left, k, right, y, limits):
    """Use the same integer arithmetic for constants and runtime byte tables."""
    (xs, xz), (ks, kz), (ys, yz) = map(affine, (x, k, y))
    dtype = BYTES[x.Type()]
    a, b = np.asarray(left, 'i8') - xz, np.asarray(right, 'i8') - kz
    if kind == OP.PRELU:
        # Alpha is a quantized operand, so its centered code participates
        # in the integer product before the negative branch is rescaled.
        neg = a < 0
        v = np.empty_like(a)
        v[~neg] = fixed_mul(a[~neg], np.float32(xs / ys))
        v[neg] = fixed_mul(a[neg] * b, np.float32(xs * ks) / np.float32(ys))
    elif kind == OP.MUL:
        # TFLite 2.14 forms the product and ratio in binary32.
        v = fixed_mul(a*b, np.float32(xs) * np.float32(ks) / np.float32(ys))
    else:
        # ADD and SUB align both inputs with twenty fractional bits
        # before summing, using a common scale to keep the sum in range.
        unit = 2 * max(xs, ks)
        a = fixed_mul(a << 20, xs/unit)
        b = fixed_mul(b << 20, ks/unit)
        v = fixed_mul(a+b if kind == OP.ADD else a-b, unit/((1 << 20)*ys))
    return np.clip(v + yz, *limits).astype(dtype)


def options(op, cls, i, *, optional, state_slots=()):
    tab = op.BuiltinOptions()
    if tab:
        valid = cls and op.BuiltinOptionsType() == getattr(tf.BuiltinOptions, cls.__name__)
    else:
        valid = not op.BuiltinOptionsType() and (cls is None or optional)
    flags = op.MutatingVariableInputsLength()
    if (flags and (not state_slots or flags != op.InputsLength() or
                   any(op.MutatingVariableInputs(j) and j not in state_slots for j in range(flags)))):
        raise ValueError(f'unexpected variable input at operator {i}')
    if not valid or op.CustomOptionsLength() or op.LargeCustomOptionsSize() or op.BuiltinOptions2Type():
        raise ValueError(f'expected static dataflow with standard options at operator {i}')
    if tab:
        opts = cls()
        opts.Init(tab.Bytes, tab.Pos)
        return opts


def check_reshape(before, after, dims):
    if (dims.shape != (len(after),) or math.prod(before) != math.prod(after)
            or (dims == -1).sum() > 1 or ((dims != -1) & (dims != after)).any()):
        raise ValueError('expected a constant reshape matching the output')


def _slice_axis(dim, begin, end, step, begin_mask, end_mask, shrink):
    if step == 0:
        raise ValueError('expected nonzero slice strides')
    if shrink:
        if step < 0:
            raise ValueError('negative stride on a shrink slice axis is unsupported')
        idx = 0 if begin_mask else (begin + dim if begin < 0 else begin)
        if not 0 <= idx < dim:
            raise ValueError('shrink slice index out of bounds')
        return idx, idx + 1, 1, 1
    # Python and LiteRT use the same half-open bounds. A missing stop
    # on a reverse slice precedes element zero, unlike an explicit -1.
    lo, hi, step = slice(None if begin_mask else begin, None if end_mask else end, step).indices(dim)
    count = len(range(lo, hi, step))
    if count <= 0:
        raise ValueError('empty slice is unsupported')
    if count == 1:
        return lo, lo + 1, 1, 1
    stop = -dim - 1 if hi < 0 else hi
    return lo, stop, step, count


def slice_plan(kind, before, after, controls, opts):
    rank = len(before)
    if kind == OP.REVERSE_V2:
        axes, = controls
        if (axes.ndim != 1 or not axes.size or (axes < -rank).any() or (axes >= rank).any()
                or len(set(axes % rank)) != axes.size or after != before):
            raise ValueError('expected distinct reverse axes within the input rank')
        active = []
        for a in axes:
            axis = int(a) % rank
            dim = before[axis]
            if dim > 1:
                active.append((axis, dim - 1, -dim - 1, -1))
        return active, before

    start, end, step = controls
    if (opts.Offset() or start.ndim != 1 or start.shape != end.shape or start.shape != step.shape):
        raise ValueError('expected a non-offset strided slice with matching 1-D controls')
    m = start.size
    bm, em = int(opts.BeginMask()), int(opts.EndMask())
    ell, new_ax, shrink = int(opts.EllipsisMask()), int(opts.NewAxisMask()), int(opts.ShrinkAxisMask())
    if (any(mask < 0 for mask in (bm, em, ell, new_ax, shrink))
            or (ell & (ell - 1)) or (ell | new_ax | shrink) >= (1 << m)):
        raise ValueError('invalid strided slice masks')
    explicit_inputs = m - (ell | new_ax).bit_count()
    if explicit_inputs > rank:
        raise ValueError('strided slice specifies more axes than the input rank')
    fill = rank - explicit_inputs
    axis = 0
    active, sliced, out_shape = [], [], []
    for i in range(m):
        bit = 1 << i
        if ell & bit:
            for _ in range(fill):
                sliced.append(before[axis])
                out_shape.append(before[axis])
                axis += 1
        elif new_ax & bit:
            out_shape.append(1)
        else:
            dim = before[axis]
            is_shrink = bool(shrink & bit)
            lo, stop, stride, count = _slice_axis(
                dim, int(start[i]), int(end[i]), int(step[i]),
                bool(bm & bit), bool(em & bit), is_shrink)
            sliced.append(count)
            if (lo, stop, stride) != (0, dim, 1):
                active.append((axis, lo, stop, stride))
            if not is_shrink:
                out_shape.append(count)
            axis += 1
    if not ell:
        for _ in range(fill):
            sliced.append(before[axis])
            out_shape.append(before[axis])
            axis += 1
    if axis != rank or tuple(out_shape) != after:
        raise ValueError('strided slice output shape disagrees with slice parameters')
    return active, tuple(sliced)


def emit_slice(src, dst, after, layout, plan, nodes, store, *, logical):
    active, sliced = plan
    reshape = sliced != after
    cur = src
    if active:
        starts = np.asarray([lo for _, lo, _, _ in active], dtype='i8')
        ends = np.asarray([stop for _, _, stop, _ in active], dtype='i8')
        axes = np.asarray([layout[a] for a, _, _, _ in active], dtype='i8')
        steps = np.asarray([stride for _, _, _, stride in active], dtype='i8')
        args = [store(dst + key, arr) for key, arr in
                (('_starts', starts), ('_ends', ends), ('_axes', axes), ('_steps', steps))]
        cur = dst + '_slice' if reshape else dst
        nodes.append(helper.make_node('Slice', [src, *args], [cur]))
    if reshape:
        # Planar NCHW (1, C', H', W') matches NHWC (1, H', W', C') memory
        # order iff C' == 1 or H' == W' == 1. Otherwise transpose before view.
        if not logical and sliced[3] != 1 and sliced[1:3] != (1, 1):
            nhwc = dst + '_nhwc'
            nodes.append(helper.make_node('Transpose', [cur], [nhwc], perm=[0, 2, 3, 1]))
            cur = nhwc
        target = store(dst + '_shape', np.asarray(after, dtype='i8'))
        nodes.append(helper.make_node('Reshape', [cur, target], [dst]))
    elif not active:
        nodes.append(helper.make_node('Identity', [src], [dst]))


def _emit_space_batch(kind, x, y, before, after, block, table, pad_zero, nodes, store):
    """Lower SPACE_TO_BATCH_ND or BATCH_TO_SPACE_ND via Reshape/Transpose and Pad/Slice."""
    rank = len(before)
    m = block.size
    if (block.ndim != 1 or not m or 1 + m > rank or (block <= 0).any()
            or table.dtype.kind != 'i' or table.shape != (m, 2) or (table < 0).any()
            or len(after) != rank or before[1+m:] != after[1+m:]):
        raise ValueError('expected valid constant block shape and nonnegative pads or crops')
    # Both directions use the same permutation. Move the block coordinates
    # to the front in row-major order, then invert the steps for cropping.
    forward = kind == OP.SPACE_TO_BATCH_ND
    space, batch = (before, after) if forward else (after, before)
    blocks = list(map(int, block))
    padded = [space[j+1] + int(lo) + int(hi) for j, (lo, hi) in enumerate(table)]
    if (batch[0] != space[0] * math.prod(blocks) or
            any(d != b * v for d, b, v in zip(padded, blocks, batch[1:]))):
        raise ValueError('inconsistent spatial block dimensions')
    cur = x
    if forward and table.any():
        widths = np.zeros((2, rank), dtype='i8')
        widths[:, 1:m+1] = table.T
        args = [x, store(y + '_pads', widths.ravel())]
        if pad_zero is not None:
            args.append(store(y + '_zero', pad_zero))
        cur = y + '_pad'
        nodes.append(helper.make_node('Pad', args, [cur]))

    # A device view has six axes. Two block coordinates fit alongside
    # the batch, their spatial groups and the contiguous suffix.
    steps = []
    active = [i for i, b in enumerate(blocks) if b > 1]
    count = space[0]
    while active:
        group, active = active[-2:], active[:-2]
        dims = [count]
        start = 0
        for j in group:
            dims.extend([math.prod(padded[start:j+1]) // blocks[j], blocks[j]])
            padded[j] //= blocks[j]
            count *= blocks[j]
            start = j + 1
        dims.append(math.prod(padded[start:]) * math.prod(space[m+1:]))
        perm = [*range(2, len(dims)-1, 2), 0, *range(1, len(dims)-1, 2), len(dims)-1]
        if not forward:
            dims = [dims[j] for j in perm]
            perm = [perm.index(j) for j in range(len(perm))]
        steps.append((dims, perm))

    for i, (dims, perm) in enumerate(steps if forward else reversed(steps)):
        tag = f'{y}_block{i}'
        nodes.append(helper.make_node('Reshape', [cur, store(tag + '_dims', np.array(dims, 'i8'))], [tag]))
        cur = tag + '_layout'
        nodes.append(helper.make_node('Transpose', [tag], [cur], perm=perm))
    crop = not forward and table.any()
    full = [space[0], *(b*d for b, d in zip(blocks, batch[1:])), *space[m+1:]] if crop else after
    expanded = y + '_full' if crop else y
    nodes.append(helper.make_node('Reshape', [cur, store(y + '_shape', np.array(full, 'i8'))], [expanded]))
    if crop:
        start = table[:, 0].astype('i8')
        args = [expanded, store(y + '_starts', start), store(y + '_ends', start + space[1:m+1]),
                store(y + '_axes', np.arange(1, m+1, dtype='i8'))]
        nodes.append(helper.make_node('Slice', args, [y]))


def checked_model(graph):
    int4 = getattr(onnx.TensorProto, 'INT4', -1)
    narrow = (any(t.data_type == int4 for t in graph.initializer) or
              any(v.type.tensor_type.elem_type == int4 for v in (*graph.input, *graph.value_info, *graph.output)))
    int16 = {v.name for v in (*graph.value_info, *graph.output)
            if v.type.tensor_type.elem_type == onnx.TensorProto.INT16}
    wide = any(n.op_type == 'QuantizeLinear' and n.output[0] in int16 for n in graph.node)
    opset = 21 if narrow or wide else 20 if any(n.op_type == 'Gelu' for n in graph.node) else 19
    result = helper.make_model(graph, opset_imports=[helper.make_opsetid('', opset)])
    onnx.checker.check_model(result, full_check=True)
    return result


# Preserve LiteRT tensor order. Only ONNX image operators need NCHW.
PLAIN = {tf.TensorType.FLOAT32: '<f4', tf.TensorType.FLOAT16: '<f2', tf.TensorType.BOOL: '?',
         tf.TensorType.INT8: 'i1', tf.TensorType.INT16: '<i2', tf.TensorType.INT32: '<i4', tf.TensorType.INT64: '<i8',
         tf.TensorType.UINT8: 'u1', tf.TensorType.UINT16: '<u2', tf.TensorType.UINT32: '<u4', tf.TensorType.UINT64: '<u8'}
if hasattr(tf.TensorType, 'INT4') and hasattr(onnx.TensorProto, 'INT4'):
    PLAIN[tf.TensorType.INT4] = helper.tensor_dtype_to_np_dtype(onnx.TensorProto.INT4)
REDUCE = {OP.MEAN: 'ReduceMean', OP.SUM: 'ReduceSum', OP.REDUCE_PROD: 'ReduceProd',
          OP.REDUCE_MAX: 'ReduceMax', OP.REDUCE_MIN: 'ReduceMin'}
UNSORTED = {OP.UNSORTED_SEGMENT_SUM: ('add', tf.UnsortedSegmentSumOptions),
            OP.UNSORTED_SEGMENT_PROD: ('mul', tf.UnsortedSegmentProdOptions),
            OP.UNSORTED_SEGMENT_MIN: ('min', tf.UnsortedSegmentMinOptions),
            OP.UNSORTED_SEGMENT_MAX: ('max', tf.UnsortedSegmentMaxOptions)}
FLOAT_OPS = {
    OP.ADD: ('Add', tf.AddOptions, 2), OP.MUL: ('Mul', tf.MulOptions, 2), OP.SUB: ('Sub', tf.SubOptions, 2),
    OP.FLOOR_DIV: ('Div', tf.FloorDivOptions, 2), OP.FLOOR_MOD: ('Mod', tf.FloorModOptions, 2),
    OP.DIV: ('Div', tf.DivOptions, 2), OP.SQUARE: ('Mul', tf.SquareOptions, 1),
    OP.SQUARED_DIFFERENCE: ('Sub', tf.SquaredDifferenceOptions, 2),
    OP.ABS: ('Abs', tf.AbsOptions, 1), OP.NEG: ('Neg', tf.NegOptions, 1),
    OP.FLOOR: ('Floor', None, 1), OP.CEIL: ('Ceil', None, 1), OP.ROUND: ('Round', None, 1),
    OP.SIGN: ('Sign', tf.SignOptions, 1),
    OP.SIN: ('Sin', None, 1), OP.COS: ('Cos', tf.CosOptions, 1),
    OP.EXP: ('Exp', tf.ExpOptions, 1), OP.SQRT: ('Sqrt', None, 1),
    OP.POW: ('Pow', tf.PowOptions, 2), OP.LOG: ('Log', None, 1), OP.RSQRT: ('Reciprocal', None, 1),
    OP.CUMSUM: ('CumSum', tf.CumsumOptions, 2),
    OP.ARG_MAX: ('ArgMax', tf.ArgMaxOptions, 2), OP.ARG_MIN: ('ArgMin', tf.ArgMinOptions, 2),
    OP.PAD: ('Pad', tf.PadOptions, 2), OP.PADV2: ('Pad', tf.PadV2Options, 3),
    OP.MIRROR_PAD: ('Pad', tf.MirrorPadOptions, 2),
    OP.RESIZE_BILINEAR: ('Resize', tf.ResizeBilinearOptions, 2),
    OP.RESIZE_NEAREST_NEIGHBOR: ('Resize', tf.ResizeNearestNeighborOptions, 2),
    OP.PACK: ('Concat', tf.PackOptions, None), OP.UNPACK: ('Split', tf.UnpackOptions, 1),
    OP.SPACE_TO_DEPTH: ('Reshape', tf.SpaceToDepthOptions, 1),
    OP.DEPTH_TO_SPACE: ('Reshape', tf.DepthToSpaceOptions, 1),
    OP.SPACE_TO_BATCH_ND: ('Reshape', tf.SpaceToBatchNDOptions, 3),
    OP.BATCH_TO_SPACE_ND: ('Reshape', tf.BatchToSpaceNDOptions, 3),
    OP.GATHER_ND: ('GatherND', tf.GatherNdOptions, 2),
    OP.SCATTER_ND: ('ScatterND', tf.ScatterNdOptions, 3),
    OP.SPARSE_TO_DENSE: ('ScatterND', tf.SparseToDenseOptions, 4),
    OP.FILL: ('Expand', tf.FillOptions, 2),
    OP.BROADCAST_TO: ('Expand', tf.BroadcastToOptions, 2),
    OP.BATCH_MATMUL: ('MatMul', tf.BatchMatMulOptions, 2),
    OP.FULLY_CONNECTED: ('MatMul', tf.FullyConnectedOptions, None),
    OP.TRANSPOSE_CONV: ('ConvTranspose', tf.TransposeConvOptions, None),
    OP.CONV_2D: ('Conv', tf.Conv2DOptions, 3),
    OP.CONV_3D: ('Conv', tf.Conv3DOptions, None),
    OP.DEPTHWISE_CONV_2D: ('Conv', tf.DepthwiseConv2DOptions, None),
    OP.AVERAGE_POOL_2D: ('AveragePool', tf.Pool2DOptions, 1),
    OP.MAX_POOL_2D: ('MaxPool', tf.Pool2DOptions, 1),
    OP.L2_POOL_2D: ('Sqrt', tf.Pool2DOptions, 1),
    OP.L2_NORMALIZATION: ('Div', tf.L2NormOptions, 1),
    OP.LOCAL_RESPONSE_NORMALIZATION: ('LRN', tf.LocalResponseNormalizationOptions, 1),
    OP.LOGISTIC: ('Sigmoid', None, 1), OP.TANH: ('Tanh', None, 1), OP.SOFTMAX: ('Softmax', tf.SoftmaxOptions, 1),
    OP.LOG_SOFTMAX: ('LogSoftmax', tf.LogSoftmaxOptions, 1),
    OP.LEAKY_RELU: ('LeakyRelu', tf.LeakyReluOptions, 1),
    OP.HARD_SWISH: ('HardSwish', tf.HardSwishOptions, 1), OP.ELU: ('Elu', None, 1),
    OP.GELU: ('Gelu', tf.GeluOptions, 1),
    OP.MINIMUM: ('Min', tf.MaximumMinimumOptions, 2), OP.MAXIMUM: ('Max', tf.MaximumMinimumOptions, 2),
    **dict.fromkeys(RELU_LIMITS, ('Relu', None, 1)),
    OP.GREATER: ('Greater', tf.GreaterOptions, 2), OP.LESS: ('Less', tf.LessOptions, 2),
    OP.GREATER_EQUAL: ('GreaterOrEqual', tf.GreaterEqualOptions, 2),
    OP.LESS_EQUAL: ('LessOrEqual', tf.LessEqualOptions, 2), OP.EQUAL: ('Equal', tf.EqualOptions, 2),
    OP.NOT_EQUAL: ('Not', tf.NotEqualOptions, 2),
    OP.LOGICAL_OR: ('Or', tf.LogicalOrOptions, 2), OP.LOGICAL_AND: ('And', tf.LogicalAndOptions, 2),
    OP.LOGICAL_NOT: ('Not', tf.LogicalNotOptions, 1),
    OP.SELECT: ('Where', tf.SelectOptions, 3), OP.SELECT_V2: ('Where', tf.SelectV2Options, 3),
    OP.WHERE: ('NonZero', tf.WhereOptions, 1),
    OP.UNIQUE: ('Unique', tf.UniqueOptions, 1),
    OP.NON_MAX_SUPPRESSION_V4: ('NMS4', tf.NonMaxSuppressionV4Options, 5),
    OP.NON_MAX_SUPPRESSION_V5: ('NMS5', tf.NonMaxSuppressionV5Options, 6),
    **{k: (name, tf.ReducerOptions, 2) for k, name in REDUCE.items()},
    OP.REDUCE_ANY: ('ReduceMax', tf.ReducerOptions, 2),
    OP.REDUCE_ALL: ('ReduceMin', tf.ReducerOptions, 2),
    OP.ADD_N: ('Add', tf.AddNOptions, None),
    OP.TILE: ('Tile', tf.TileOptions, 2),
    OP.ZEROS_LIKE: ('ConstantOfShape', tf.ZerosLikeOptions, 1),
    OP.RANK: ('Identity', tf.RankOptions, 1),
    OP.SHAPE: ('Identity', tf.ShapeOptions, 1),
    OP.BROADCAST_ARGS: ('Identity', None, 2),
    OP.SEGMENT_SUM: ('ScatterND', tf.SegmentSumOptions, 2),
    **{k: ('ScatterND', cls, 3) for k, (_, cls) in UNSORTED.items()},
    OP.RANGE: ('Range', tf.RangeOptions, 3),
    OP.TOPK_V2: ('TopK', tf.TopKV2Options, 2),
    OP.ONE_HOT: ('OneHot', tf.OneHotOptions, 4),
    OP.REVERSE_SEQUENCE: ('ReverseSequence', tf.ReverseSequenceOptions, 2),
    OP.RESHAPE: ('Reshape', tf.ReshapeOptions, None), OP.SQUEEZE: ('Squeeze', tf.SqueezeOptions, 1),
    OP.EXPAND_DIMS: ('Unsqueeze', tf.ExpandDimsOptions, 2), OP.TRANSPOSE: ('Transpose', tf.TransposeOptions, 2),
    OP.GATHER: ('Gather', tf.GatherOptions, 2), OP.EMBEDDING_LOOKUP: ('Gather', None, 2),
    OP.CONCATENATION: ('Concat', tf.ConcatenationOptions, None),
    OP.SPLIT: ('Split', tf.SplitOptions, 2), OP.SPLIT_V: ('Split', tf.SplitVOptions, 3),
    OP.REVERSE_V2: ('Slice', tf.ReverseV2Options, 2),
    OP.SLICE: ('Slice', tf.SliceOptions, 3), OP.STRIDED_SLICE: ('Slice', tf.StridedSliceOptions, 4),
    OP.CAST: ('Cast', tf.CastOptions, 1), OP.DEQUANTIZE: ('Cast', tf.DequantizeOptions, 1),
}
REQUIRED_OPTIONS = (*BINARY, OP.DIV, OP.CONCATENATION, OP.SPLIT, OP.SPLIT_V, OP.SOFTMAX, OP.LEAKY_RELU,
                    OP.STRIDED_SLICE, OP.GATHER, OP.FULLY_CONNECTED, *REDUCE, OP.REDUCE_ANY, OP.REDUCE_ALL,
                    OP.REVERSE_SEQUENCE, *IMAGE, OP.CONV_3D, OP.TRANSPOSE_CONV,
                    OP.PACK, OP.UNPACK, OP.MIRROR_PAD, OP.SPACE_TO_DEPTH, OP.DEPTH_TO_SPACE,
                    OP.L2_POOL_2D, OP.LOCAL_RESPONSE_NORMALIZATION)

# Higher builtin versions include grouped Conv and dilated depthwise Conv.
COMPARISONS = {OP.GREATER, OP.LESS, OP.GREATER_EQUAL, OP.LESS_EQUAL, OP.EQUAL, OP.NOT_EQUAL}
AFFINE_V2 = {OP.GATHER, OP.PACK, OP.UNPACK, OP.SPLIT, OP.SPLIT_V, OP.SLICE, OP.SPACE_TO_DEPTH,
             OP.DEPTH_TO_SPACE, OP.PAD, OP.MIRROR_PAD, OP.PADV2, OP.MEAN, OP.SUM, OP.REDUCE_MAX, OP.REDUCE_MIN,
             OP.MAXIMUM, OP.MINIMUM, OP.ARG_MAX, OP.ARG_MIN, OP.BATCH_MATMUL, OP.SELECT,
             OP.SQUARED_DIFFERENCE, OP.TILE, OP.TOPK_V2, *COMPARISONS}
EXTRA_VERSIONS = {
    OP.RESIZE_BILINEAR: (3,), OP.RESIZE_NEAREST_NEIGHBOR: (3,), OP.BROADCAST_TO: (2, 3), OP.FILL: (2, 3),
    OP.TRANSPOSE_CONV: (2, 3, 4), OP.CONV_2D: (2, 6), OP.DEPTHWISE_CONV_2D: (2,),
    OP.TRANSPOSE: (3, 4, 6), OP.SLICE: (5,), OP.STRIDED_SLICE: (2, 3, 4, 5, 6), OP.SELECT: (3,),
    OP.GATHER: (2, 3, 4), OP.EMBEDDING_LOOKUP: (3,), OP.NOT_EQUAL: (2, 3),
    OP.SCATTER_ND: (2, 3), OP.SUB: (2, 3), OP.MUL: (2,), OP.ADD: (2,), OP.MINIMUM: (3,), OP.MAXIMUM: (3,),
    OP.DIV: (2,), OP.FLOOR_DIV: (2, 3), OP.FLOOR_MOD: (2,), OP.PACK: (2,), OP.CONCATENATION: (2,),
    OP.DEQUANTIZE: (3,), OP.CAST: (2, 3, 4, 5), OP.FULLY_CONNECTED: (5, 6, 7, 8, 9),
    OP.TILE: (2, 3), OP.TOPK_V2: (2, 3),
    OP.SPACE_TO_BATCH_ND: (2, 3, 4), OP.BATCH_TO_SPACE_ND: (2, 3, 4), OP.L2_NORMALIZATION: (2,),
}


def unquantized(t):
    q = t.Quantization()
    return not (q and (q.DetailsType() or q.ScaleLength() or q.ZeroPointLength()))


def sparse_vector(table, kind):
    types = {tf.SparseIndexVector.Int32Vector: tf.Int32Vector,
             tf.SparseIndexVector.Uint16Vector: tf.Uint16Vector,
             tf.SparseIndexVector.Uint8Vector: tf.Uint8Vector}
    if kind not in types or table is None:
        raise ValueError('expected a sparse index vector')
    v = types[kind]()
    v.Init(table.Bytes, table.Pos)
    return v.ValuesAsNumpy() if v.ValuesLength() else np.empty(0, 'i4')


def densify_tensor(model, source, index):
    """Expand constant weights in traversal order, retaining dense trailing blocks."""
    g = model.Subgraphs(0)
    if not 0 <= source < g.TensorsLength():
        raise ValueError('invalid Densify input')
    x = g.Tensors(source)
    y = dense(model, index, x.Type())
    dims, sp = shape(x), x.Sparsity()
    if (not sp or x.IsVariable() or dims != shape(y) or x.Type() not in PLAIN
            or x.Type() == getattr(tf.TensorType, 'INT4', -1)
            or x.ShapeSignatureLength() and tuple(x.ShapeSignatureAsNumpy()) != dims
            or x.Buffer() >= model.BuffersLength() or model.Buffers(y.Buffer()).DataLength()):
        raise ValueError('expected matching static sparse and dense tensors')
    buf = model.Buffers(x.Buffer())
    dtype = np.dtype(PLAIN[x.Type()])
    if buf.Offset() or buf.Size() or math.prod(dims) * dtype.itemsize >= 2**32:
        raise ValueError('Densify requires an inline tensor within device addressing')
    if not (unquantized(x) and unquantized(y)):
        axis = x.Quantization().QuantizedDimension() if x.Quantization() else -1
        if (x.Type() not in BYTES or not 0 <= axis < len(dims) or not y.Quantization()
                or axis != y.Quantization().QuantizedDimension()
                or not all(np.array_equal(a, b) for a, b in zip(affine(x, axis), affine(y, axis)))
                or x.Type() == tf.TensorType.UINT8 and np.any(affine(x, axis)[1])):
            raise ValueError('Densify must preserve quantization')

    rank = len(dims)
    blocks = [sp.BlockMap(i) for i in range(sp.BlockMapLength())]
    order = [sp.TraversalOrder(i) for i in range(sp.TraversalOrderLength())]
    if (len(set(blocks)) != len(blocks) or any(not 0 <= i < rank for i in blocks)
            or sorted(order[:rank]) != list(range(rank))
            or sorted(order[rank:]) != list(range(rank, rank + len(blocks)))
            or sp.DimMetadataLength() != len(order)):
        raise ValueError('invalid Densify block map or traversal order')
    meta = [sp.DimMetadata(i) for i in range(len(order))]
    shape_by_axis = list(dims) + [0] * len(blocks)
    for i, m in enumerate(meta[rank:], rank):
        size, axis = m.DenseSize(), blocks[order[i] - rank]
        if m.Format() != tf.DimensionType.DENSE or size <= 0 or dims[axis] % size:
            raise ValueError('expected whole dense blocks in Densify')
        shape_by_axis[order[i]] = size
        shape_by_axis[axis] //= size

    # A CSR level has one segment for each active parent. Validate the full
    # hierarchy before allocating the dense output or expanding any indices.
    count, levels = 1, []
    for m, axis in zip(meta, order):
        size = shape_by_axis[axis]
        if m.Format() == tf.DimensionType.DENSE:
            if (m.DenseSize() != size or m.ArraySegmentsType() or m.ArrayIndicesType()
                    or m.ArraySegments() is not None or m.ArrayIndices() is not None):
                raise ValueError('invalid dense dimension in Densify')
            count *= size
            levels.append(None)
        elif m.Format() == tf.DimensionType.SPARSE_CSR:
            seg = sparse_vector(m.ArraySegments(), m.ArraySegmentsType())
            idx = sparse_vector(m.ArrayIndices(), m.ArrayIndicesType())
            if (seg.size != count + 1 or seg[0] or seg[-1] != idx.size
                    or np.any(seg[1:] < seg[:-1]) or np.any(idx < 0) or np.any(idx >= size)):
                raise ValueError('invalid Densify CSR offsets or indices')
            # Each segment is sorted independently, including empty rows.
            if idx.size:
                bad = idx[1:] <= idx[:-1]
                bad = np.flatnonzero(bad) + 1
                if bad.size and not np.isin(bad, seg).all():
                    raise ValueError('expected increasing indices in each Densify segment')
            count = idx.size
            levels.append((seg, idx))
        else:
            raise ValueError('unknown Densify dimension format')
    if buf.DataLength() != count * dtype.itemsize:
        raise ValueError('Densify payload length disagrees with sparse dimensions')

    ordered = [shape_by_axis[i] for i in order]
    values = buf.DataAsNumpy().view(dtype) if count else np.empty(0, dtype=dtype)
    i = max((i for i, level in enumerate(levels) if level is not None), default=-1)
    if i >= 0:
        # Work back from stored entries, skipping unoccupied parents. Inner
        # dense axes form one contiguous block for each sparse index.
        offsets = np.arange(levels[i][1].size)
        flat = np.zeros_like(offsets)
        stride = 1
        for j in range(i, -1, -1):
            if levels[j] is None:
                offsets, col = np.divmod(offsets, ordered[j])
            else:
                seg, idx = levels[j]
                col = idx[offsets]
                offsets = np.searchsorted(seg, offsets, side='right') - 1
            flat += col.astype(np.int64) * stride
            stride *= ordered[j]
        data = np.zeros((math.prod(ordered[:i+1]), *ordered[i+1:]), dtype=dtype)
        data[flat] = values.reshape((len(flat), *ordered[i+1:]))
        values = data
    axes = []
    for i in range(rank):
        axes.append(order.index(i))
        if i in blocks:
            axes.append(order.index(rank + blocks.index(i)))
    return values.reshape(ordered).transpose(axes).reshape(dims)


RECURRENT = {OP.SVDF: (tf.SVDFOptions, (4,)),
             OP.RNN: (tf.RNNOptions, (4,)),
             OP.UNIDIRECTIONAL_SEQUENCE_RNN: (tf.SequenceRNNOptions, (4,)),
             OP.LSTM: (tf.LSTMOptions, (18, 19)),
             OP.UNIDIRECTIONAL_SEQUENCE_LSTM: (tf.UnidirectionalSequenceLSTMOptions, (18, 19))}


def typed_ops(model, inputs, outputs, nodes, constants, values, prefix, states, cell_clips):
    """Emit standard operations in LiteRT order, on either codes or real values."""
    g = model.Subgraphs(0)
    names = {index: f'x{i or ""}' for i, index in enumerate(inputs)}
    names.update(outputs)
    dynamic = {}

    def name(j):
        return names.get(j, f'{prefix}{j}')

    def tensor(j, runtime=False):
        if not 0 <= j < g.TensorsLength() or g.Tensors(j).Type() not in PLAIN:
            raise ValueError(f'expected an unquantized tensor at {j}')
        t = dense(model, j, g.Tensors(j).Type(), scalar=True, batch_one=runtime)
        if not unquantized(t):
            raise ValueError(f'expected an unquantized tensor at {j}')
        return t

    def define(j):
        t = tensor(j, True)
        if j in values or name(j) in constants or model.Buffers(t.Buffer()).DataLength():
            raise ValueError(f'expected a distinct runtime tensor at {j}')
        dtype = helper.np_dtype_to_tensor_dtype(np.dtype(PLAIN[t.Type()]))
        values[j] = helper.make_tensor_value_info(name(j), dtype, shape(t))

    def variable_result(j, dims):
        # LiteRT resizes these tensors on invocation. The serialized extent
        # at the variable axis may be a stale allocation, even when positive.
        out = g.Tensors(j)
        if (j in values or name(j) in constants or out.Type() not in PLAIN or not unquantized(out)
                or out.IsVariable() or out.Sparsity() or out.Buffer() >= model.BuffersLength()):
            raise ValueError(f'expected an unquantized variable-length result at {j}')
        buf = model.Buffers(out.Buffer())
        if buf.Offset() or buf.Size() or buf.DataLength():
            raise ValueError('a variable-length result cannot have constant storage')
        sig = tuple(map(int, out.ShapeSignatureAsNumpy())) if out.ShapeSignatureLength() else ()
        for declared in (shape(out), sig):
            if declared and (len(declared) != len(dims) or any(
                    d < -1 or (isinstance(k, int) and d != k) for d, k in zip(declared, dims))):
                raise ValueError(f'inconsistent variable-length shape at {j}')
        dtype = helper.np_dtype_to_tensor_dtype(np.dtype(PLAIN[out.Type()]))
        values[j] = helper.make_tensor_value_info(name(j), dtype, dims)
        dynamic[j] = dims

    def store(key, array):
        constants[key] = array
        return key

    def load_constant(j):
        if j not in values and name(j) not in constants:
            t = tensor(j)
            buf = model.Buffers(t.Buffer())
            if not buf.DataLength():
                raise ValueError(f'missing producer for tensor {j}')
            data = buf.DataAsNumpy()
            if t.Type() == getattr(tf.TensorType, 'INT4', -1):
                # LiteRT and ONNX store the first code in the low nibble.
                packed = helper.make_tensor(name(j), onnx.TensorProto.INT4, shape(t), data.tobytes(), raw=True)
                store(name(j), numpy_helper.to_array(packed))
            else:
                store(name(j), data.view(PLAIN[t.Type()]).reshape(shape(t)))

    def integers(j):
        load_constant(j)
        if name(j) not in constants:
            raise ValueError(f'expected constant axes or dimensions at {j}')
        data = constants[name(j)]
        if data.dtype.kind != 'i' or data.ndim > 1:
            raise ValueError(f'expected integer axes or dimensions at {j}')
        return data.reshape(-1).astype('i8')

    def recurrent(i, op, code):
        from recurrent import lite_recurrent, lite_svdf
        kind = code.BuiltinCode()
        svdf = kind == OP.SVDF
        seq = kind in (OP.UNIDIRECTIONAL_SEQUENCE_RNN, OP.UNIDIRECTIONAL_SEQUENCE_LSTM)
        cls, slots = RECURRENT[kind]
        opts = options(op, cls, i, optional=False, state_slots=slots)
        args = list(op.InputsAsNumpy())
        j = op.Outputs(0)
        if (code.Version() != 1 or op.OutputsLength() != 1 or len(args) not in ((5,) if len(slots) == 1 else (20, 24))
                or any(k < -1 or k >= g.TensorsLength() for k in args)
                or args[0] not in values or args[0] in dynamic
                or len({args[s] for s in slots}) != len(slots)):
            raise ValueError(f'invalid recurrent operands at operator {i}')
        define(j)
        x = g.Tensors(args[0])
        if x.ShapeLength() != (3 if seq else 2) or g.Tensors(j).Type() != tf.TensorType.FLOAT32:
            raise ValueError('expected a floating recurrent input and output')
        batch = shape(x)[int(seq and opts.TimeMajor())]
        xs = []
        for slot, k in enumerate(args):
            if k == -1 and slot not in slots:
                xs.append(None)
                continue
            if k < 0:
                raise ValueError('missing recurrent state')
            state = slot in slots
            t = dense(model, k, tf.TensorType.FLOAT32, batch_one=state or slot == 0, variable=state)
            if not unquantized(t):
                raise ValueError('expected unquantized FLOAT32 recurrent tensors')
            buf = model.Buffers(t.Buffer())
            if state:
                if (k in outputs or k in values or buf.DataLength() or t.ShapeLength() != 2
                        or t.Shape(0) != batch):
                    raise ValueError('expected a private uninitialized variable [batch, state width]')
                xs.append(states.get(k, f'state{k}_in'))
            elif slot == 0:
                xs.append(name(k))
            elif name(k) in constants:
                xs.append(constants[name(k)])
            elif buf.DataLength():
                xs.append(buf.DataAsNumpy().view('<f4').reshape(shape(t)))
            else:
                raise ValueError('expected constant recurrent parameters')
        widths = {g.Tensors(args[s]).Shape(1) for s in slots}
        if len(widths) != 1:
            raise ValueError('LSTM hidden and cell widths differ')
        params = nodes, store, xs, name(j), opts, shape(x)[-1], widths.pop()
        result = (lite_svdf(*params),) if svdf else lite_recurrent(*params, sequence=seq, cell_clips=cell_clips)
        for slot, result_name in zip(slots, result, strict=True):
            states[args[slot]] = result_name

    def emit(i, op, code, aliases=None, *, accumulate=False, planar=False):
        kind = code.BuiltinCode()
        if kind in RECURRENT:
            return recurrent(i, op, code)
        if (kind not in FLOAT_OPS or code.Version() not in (1, *EXTRA_VERSIONS.get(kind, ()))
                and not (aliases and code.Version() == 2 and kind in AFFINE_V2)):
            raise ValueError(f'unsupported typed builtin or version at operator {i}')
        aliases = aliases or {}
        typ, cls, count = FLOAT_OPS[kind]
        nout = {'TopK': 2, 'Unique': 2, 'NMS4': 2, 'NMS5': 3}.get(typ, 1)
        if (not op.InputsLength() or not op.OutputsLength() or count and op.InputsLength() != count
                or typ != 'Split' and op.OutputsLength() != nout):
            raise ValueError(f'invalid operands at operator {i}')
        opts = options(op, cls, i, optional=kind not in REQUIRED_OPTIONS)
        args, results = list(op.InputsAsNumpy()), list(op.OutputsAsNumpy())
        dyn_args = [j for j in args if j in dynamic]
        live = dynamic.get(args[0])
        if dyn_args:
            # A dynamic control or two independent selections would change
            # the result extent without a single count to describe it.
            syms = {d for j in dyn_args for d in dynamic[j] if isinstance(d, str)}
            if aliases or len(syms) != 1:
                raise ValueError('expected one shared variable dimension')
            if kind in (OP.CAST, OP.TRANSPOSE, OP.EXPAND_DIMS, OP.SQUEEZE, OP.RESHAPE, OP.SLICE, *REDUCE):
                if not live or len(dyn_args) != 1:
                    raise ValueError('expected static layout and reduction controls')
            elif kind == OP.GATHER:
                if len(dyn_args) != 1:
                    raise ValueError('expected fixed Gather data or indices')
            elif kind not in (*BINARY, OP.DIV, OP.ABS, OP.NEG, OP.FLOOR, OP.CEIL, OP.ROUND, OP.SIGN,
                              OP.SQRT, OP.EXP, OP.LOG, OP.SIN, OP.COS, OP.LOGISTIC, OP.TANH,
                              OP.RELU, OP.RELU6, OP.MINIMUM, OP.MAXIMUM, *COMPARISONS,
                              OP.LOGICAL_OR, OP.LOGICAL_AND, OP.LOGICAL_NOT, OP.SELECT_V2,
                              OP.SQUARE, OP.SQUARED_DIFFERENCE):
                raise ValueError('unsupported consumer of a variable-length tensor')
        if kind == OP.FULLY_CONNECTED:
            if len(args) == 3 and args[-1] == -1:
                args.pop()
            if len(args) not in (2, 3) or opts.WeightsFormat():
                raise ValueError('expected dense weights and optional bias')
        transposed = kind == OP.TRANSPOSE_CONV
        if ((transposed and len(args) == 4 or kind == OP.CONV_3D and len(args) == 3)
                and args[-1] == -1):
            args.pop()
        for j in args:
            if j not in aliases:
                load_constant(j)
        if dyn_args:
            dims = list(live) if live else []
            live_ax = next((k for k, d in enumerate(dims) if isinstance(d, str)), None)
            if kind == OP.TRANSPOSE:
                perm = integers(args[1]).tolist()
                if sorted(perm) != list(range(len(dims))):
                    raise ValueError('expected a permutation of all input axes')
                dims = [dims[a] for a in perm]
            elif kind == OP.EXPAND_DIMS:
                axis = integers(args[1])
                if len(axis) != 1 or not -len(dims)-1 <= axis[0] <= len(dims):
                    raise ValueError('invalid expand dimension')
                dims.insert(int(axis[0]) % (len(dims)+1), 1)
            elif kind == OP.SQUEEZE:
                if not opts or not opts.SqueezeDimsLength():
                    raise ValueError('variable-length squeeze needs explicit axes')
                axes = opts.SqueezeDimsAsNumpy().tolist()
                if any(not -len(dims) <= a < len(dims) or dims[a] != 1 for a in axes):
                    raise ValueError('squeeze needs a fixed singleton dimension')
                removed = {a % len(dims) for a in axes}
                dims = [d for a, d in enumerate(dims) if a not in removed]
            elif kind == OP.RESHAPE:
                req = (integers(args[1]).tolist() if len(args) == 2 else
                       [opts.NewShape(k) for k in range(opts.NewShapeLength())] if opts else None)
                if req is None or req.count(-1) != 1 or any(v < -1 or v == 0 for v in req):
                    raise ValueError('variable-length reshape requires one -1 and positive fixed dimensions')
                dyn_pos = req.index(-1)
                if (math.prod(req[:dyn_pos]) != math.prod(live[:live_ax])
                        or math.prod(req[dyn_pos + 1:]) != math.prod(live[live_ax + 1:])):
                    raise ValueError('inconsistent variable-length reshape dimensions')
                dims = list(req)
                dims[dyn_pos] = live[live_ax]
            elif kind == OP.SLICE:
                start, size = map(integers, args[1:3])
                if (start.shape != (len(live),) or size.shape != start.shape
                        or start[live_ax] != 0 or size[live_ax] != -1):
                    raise ValueError('variable-length Slice cannot slice the variable axis')
                for a, d in enumerate(live):
                    if a == live_ax:
                        continue
                    lo, ln = int(start[a]), int(size[a])
                    if lo < 0 or lo >= d or ln < -1 or ln == 0 or (ln > 0 and lo + ln > d):
                        raise ValueError('invalid static slice bounds on variable-length tensor')
                    dims[a] = d - lo if ln == -1 else ln
            elif kind == OP.GATHER:
                if opts.BatchDims():
                    raise ValueError('batched Gather on variable-length tensor is unsupported')
                p_dims = dims if live else list(shape(g.Tensors(args[0])))
                i_dims = list(dynamic[args[1]]) if args[1] in dynamic else list(shape(g.Tensors(args[1])))
                axis = int(opts.Axis())
                if not -len(p_dims) <= axis < len(p_dims):
                    raise ValueError('Gather axis outside input rank')
                axis %= len(p_dims)
                if isinstance(p_dims[axis], str):
                    raise ValueError('cannot Gather along a variable-length axis')
                dims = p_dims[:axis] + i_dims + p_dims[axis + 1:]
            elif kind in REDUCE:
                axes = integers(args[1])
                if any(not -len(live) <= int(a) < len(live) for a in axes):
                    raise ValueError('reduction axis outside input rank')
                reduced = {int(a) % len(live) for a in axes}
                keepdims = int(opts.KeepDims())
                if live_ax in reduced:
                    if kind not in (OP.SUM, OP.MEAN, OP.REDUCE_PROD):
                        raise ValueError('unsupported reduction over a variable-length axis')
                    dims = None
                else:
                    dims = [1 if a in reduced else d for a, d in enumerate(live) if keepdims or a not in reduced]
            elif kind != OP.CAST:
                from bounded import _broadcast
                dims = ()
                for j in args:
                    cur = dynamic[j] if j in dynamic else shape(g.Tensors(j))
                    dims = _broadcast(dims, cur)
                    if dims is None:
                        raise ValueError('incompatible variable-length broadcast shapes')
            if dims is None:
                define(results[0])
            else:
                variable_result(results[0], list(dims))
        elif kind not in (OP.WHERE, OP.UNIQUE):
            for j in results:
                if j not in aliases:
                    define(j)
        if transposed:
            after = shape(g.Tensors(results[0]))
            if len(args) not in (3, 4) or len(after) != 4 or tuple(integers(args[0])) != after:
                raise ValueError('expected a constant NHWC output shape')
            args = [args[2], args[1], *args[3:]]
        xs = [aliases.get(j, name(j)) for j in args]
        ys = [aliases.get(j, name(j)) for j in results]
        x, y = xs[0], ys[0]
        before = live or shape(g.Tensors(args[0]))
        attrs = {}
        if kind in (OP.FLOOR_DIV, OP.FLOOR_MOD):
            if aliases:
                raise ValueError('expected unquantized floor division or remainder')
            if g.Tensors(args[0]).Type() == tf.TensorType.FLOAT32:
                if any(g.Tensors(j).Type() != tf.TensorType.FLOAT32 for j in (*args, *results)):
                    raise ValueError('expected FLOAT32 floor division or remainder')
                if kind == OP.FLOOR_DIV:
                    div = helper.make_node('Div', xs, [y + '_q'])
                    div.metadata_props.add(key='sunstone.rounding', value='nearest')
                    nodes.append(div)
                    typ, xs = 'Floor', [y + '_q']
                else:
                    # fmod preserves the dividend sign (including -0.0 on exact multiples).
                    # Add the divisor iff the nonzero remainder and divisor have opposite signs.
                    zero = store(y + '_zero', np.array(0, np.float32))
                    rem, shifted, d_neg = y + '_rem', y + '_shifted', y + '_dneg'
                    neg_case, pos_case = y + '_neg_case', y + '_pos_case'
                    r_pos, mid, r_neg = y + '_rpos', y + '_mid', y + '_rneg'
                    nodes.extend([helper.make_node('Mod', xs, [rem], fmod=1),
                                  helper.make_node('Add', [rem, xs[1]], [shifted]),
                                  helper.make_node('Less', [xs[1], zero], [d_neg]),
                                  helper.make_node('Where', [d_neg, rem, shifted], [neg_case]),
                                  helper.make_node('Where', [d_neg, shifted, rem], [pos_case]),
                                  helper.make_node('Greater', [rem, zero], [r_pos]),
                                  helper.make_node('Where', [r_pos, pos_case, rem], [mid]),
                                  helper.make_node('Less', [rem, zero], [r_neg])])
                    typ, xs = 'Where', [r_neg, neg_case, mid]
            else:
                dtype = np.dtype(PLAIN[g.Tensors(args[0]).Type()])
                if dtype.kind != 'i' or (kind == OP.FLOOR_DIV and dtype.itemsize == 8):
                    raise ValueError('expected a signed integer floor operation with division up to INT32')
                if kind == OP.FLOOR_DIV:
                    # Truncation rounds up exactly when the signs differ
                    # and the quotient is inexact. The product fits in the
                    # input type because its magnitude never exceeds |x|.
                    zero = store(y + '_zero', np.array(0, dtype))
                    one = store(y + '_one', np.array(1, dtype))
                    q, prod, exact = y + '_q', y + '_prod', y + '_exact'
                    signs, neg, adjust = y + '_signs', y + '_neg', y + '_adjust'
                    nodes.extend([helper.make_node('Div', xs, [q]),
                                  helper.make_node('Mul', [q, xs[1]], [prod]),
                                  helper.make_node('Equal', [prod, x], [exact]),
                                  helper.make_node('BitwiseXor', xs, [signs]),
                                  helper.make_node('Less', [signs, zero], [neg]),
                                  helper.make_node('Where', [neg, one, zero], [adjust]),
                                  helper.make_node('Where', [exact, zero, adjust], [y + '_delta'])])
                    typ, xs = 'Sub', [q, y + '_delta']
        elif kind in (OP.LEAKY_RELU, OP.HARD_SWISH, OP.ELU, OP.LOG_SOFTMAX):
            if (aliases or g.Tensors(args[0]).Type() != tf.TensorType.FLOAT32
                    or g.Tensors(results[0]).Type() != tf.TensorType.FLOAT32):
                raise ValueError('expected unquantized FLOAT32 activation or LogSoftmax')
            if kind == OP.LOG_SOFTMAX:
                if not before:
                    raise ValueError('expected non-scalar LogSoftmax input')
                attrs['axis'] = -1
            elif kind == OP.LEAKY_RELU:
                alpha = float(opts.Alpha())
                if not math.isfinite(alpha):
                    raise ValueError('expected finite LeakyRelu alpha')
                attrs['alpha'] = alpha
        elif kind == OP.GELU:
            in_t = g.Tensors(args[0]).Type()
            if (aliases or in_t not in (tf.TensorType.FLOAT32, tf.TensorType.FLOAT16)
                    or g.Tensors(results[0]).Type() != in_t or shape(g.Tensors(results[0])) != before):
                raise ValueError('expected unquantized FLOAT32 or FLOAT16 Gelu with matching shape and type')
            if opts and opts.Approximate():
                attrs['approximate'] = 'tanh'
        elif kind in IMAGE or transposed or kind == OP.CONV_3D:
            volume = kind == OP.CONV_3D
            strides = [opts.StrideH(), opts.StrideW()]
            if volume:
                strides.insert(0, opts.StrideD())
            pad = opts.Padding()
            if (len(before) != len(strides) + 2 or min(strides) <= 0 or pad not in (tf.Padding.SAME, tf.Padding.VALID)
                    or args[0] not in aliases and g.Tensors(args[0]).Type() not in (tf.TensorType.FLOAT32, tf.TensorType.FLOAT16)):
                raise ValueError('expected a floating channels-last tensor and positive strides')
            if typ == 'Conv' or transposed:
                if len(args) not in (2, 3) or g.Tensors(args[1]).ShapeLength() != len(before):
                    raise ValueError('expected filter and input of equal rank')
                # LiteRT filters use DHWIO for volumes and OHWI for images.
                depthwise = kind == OP.DEPTHWISE_CONV_2D
                axes = [4, 3, 0, 1, 2] if volume else [3, 0, 1, 2] if depthwise else [0, 3, 1, 2]
                weights = shape(g.Tensors(args[1]))
                out, planes, *kernel = (weights[a] for a in axes)
                channels = before[-1]
                groups = channels if depthwise else channels // planes
                if transposed:
                    axes = [3, 0, 1, 2]
                dilation = [1, 1] if transposed else [opts.DilationHFactor(), opts.DilationWFactor()]
                if volume:
                    dilation.insert(0, opts.DilationDFactor())
                if (not groups or channels != groups * planes or out % groups or min(dilation) <= 0
                        or transposed and groups != 1):
                    raise ValueError('invalid convolution groups or dilation')
                attrs.update(group=groups, dilations=dilation)
                extent = [(k-1)*d+1 for k, d in zip(kernel, dilation)]
                if xs[1] in constants:
                    store(y + '_weights', constants[xs[1]].transpose(axes))
                else:
                    nodes.append(helper.make_node('Transpose', [xs[1]], [y + '_weights'], perm=axes))
                xs[1] = y + '_weights'
                if len(args) == 3 and shape(g.Tensors(args[2])) != (out,):
                    if depthwise or math.prod(shape(g.Tensors(args[2]))) != out:
                        raise ValueError('expected one bias per output channel')
                    dims = store(y + '_shape', np.array([out], 'i8'))
                    nodes.append(helper.make_node('Reshape', [xs[2], dims], [y + '_bias']))
                    xs[2] = y + '_bias'
            else:
                extent = attrs['kernel_shape'] = [opts.FilterHeight(), opts.FilterWidth()]
                if min(extent) <= 0:
                    raise ValueError('expected positive pool dimensions')
            mode = b'SAME_UPPER' if pad == tf.Padding.SAME else b'VALID'
            spatial = (after if transposed else before)[1:-1]
            pads = _padding(dict(auto_pad=mode), spatial, extent, strides)
            if transposed:
                # Invert the forward windows. A trailing partial stride
                # selects the extra output elements on each axis.
                extra = [d + pads[i] + pads[i+2] - (before[i+1]-1)*s - k
                         for i, (d, k, s) in enumerate(zip(spatial, extent, strides))]
                if any(not 0 <= e < s for e, s in zip(extra, strides)):
                    raise ValueError('inconsistent transpose convolution shape')
                attrs.update(output_padding=extra)
            last = len(before)-1
            nodes.append(helper.make_node('Transpose', [x], [y + '_input'], perm=[0, last, *range(1, last)]))
            xs[0] = y + '_input'
            nodes.append(helper.make_node(typ, xs, [y + '_planes'], strides=strides, pads=pads, **attrs))
            typ, xs, attrs = 'Transpose', [y + '_planes'], dict(perm=[0, *range(2, last+1), 1])
        elif kind == OP.POW and any(g.Tensors(j).Type() != tf.TensorType.FLOAT32 for j in args + results):
            raise ValueError('expected FLOAT32 power operands and result')
        elif typ == 'Pad':
            pads = constants.get(xs[1])
            if pads is not None:
                if pads.dtype.kind != 'i' or pads.shape != (len(before), 2) or (pads < 0).any():
                    raise ValueError('expected constant nonnegative pad lengths per axis')
                xs[1] = store(y + '_pads', pads.T.astype('i8').ravel())
                if kind == OP.MIRROR_PAD:
                    if opts.Mode() != tf.MirrorPadMode.REFLECT or (pads.T >= before).any():
                        raise ValueError('expected reflection within the input extent')
                    attrs['mode'] = 'reflect'
            else:
                p_t = g.Tensors(args[1]).Type()
                if (args[1] in aliases or p_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                        or shape(g.Tensors(args[1])) != (len(before), 2)
                        or len(shape(g.Tensors(results[0]))) != len(before)):
                    raise ValueError('expected integer pad lengths of shape [rank, 2]')
                if kind == OP.MIRROR_PAD:
                    if opts.Mode() != tf.MirrorPadMode.REFLECT:
                        raise ValueError('expected reflect mirror padding')
                    attrs['mode'] = 'reflect'
                cur = xs[1]
                if p_t == tf.TensorType.INT32:
                    nodes.append(helper.make_node('Cast', [cur], [y + '_pads64'], to=onnx.TensorProto.INT64))
                    cur = y + '_pads64'
                nodes.append(helper.make_node('Transpose', [cur], [y + '_pads_t'], perm=[1, 0]))
                nodes.append(helper.make_node(
                    'Reshape', [y + '_pads_t', store(y + '_pads_shape', np.array([2 * len(before)], 'i8'))],
                    [y + '_pads']))
                xs[1] = y + '_pads'
            if kind == OP.PAD and aliases:
                _, zero = affine(g.Tensors(args[0]))
                if zero:
                    xs.append(store(y + '_zero', np.float32(zero)))
        elif typ == 'Resize':
            size = integers(args[1])
            align, half = opts and opts.AlignCorners(), opts and opts.HalfPixelCenters()
            if len(before) != 4 or size.shape != (2,) or min(size) <= 0 or align and half:
                raise ValueError('expected a valid NHWC resize with constant height and width')
            xs = [x, '', '', store(y + '_size', size)]
            coord = 'align_corners' if align else 'half_pixel' if half else 'asymmetric'
            attrs.update(axes=[1, 2], coordinate_transformation_mode=coord)
            if kind == OP.RESIZE_BILINEAR:
                attrs['mode'] = 'linear'
            else:
                # floor((j + .5) / scale) rounds half-pixel ties upward.
                attrs['nearest_mode'] = 'round_prefer_ceil' if align or half else 'floor'
        elif kind in (OP.SPACE_TO_DEPTH, OP.DEPTH_TO_SPACE):
            # Isolate block rows and columns, move them together ahead of
            # channels, then collapse. DepthToSpace uses the inverse order.
            pack = kind == OP.SPACE_TO_DEPTH
            after = shape(g.Tensors(results[0]))
            b = opts.BlockSize()
            if len(before) != 4 or len(after) != 4 or b <= 0:
                raise ValueError('expected NHWC tensors and a positive block size')
            n, h, w, c = before if pack else after
            if h % b or w % b or (n, h//b, w//b, c*b*b) != (after if pack else before):
                raise ValueError('inconsistent spatial blocks and channels')
            spatial = [n, h//b, b, w//b, b, c]
            perm = [0, 1, 3, 2, 4, 5]
            dims = spatial if pack else [spatial[a] for a in perm]
            dims = store(y + '_dims', np.array(dims, 'i8'))
            nodes.append(helper.make_node('Reshape', [x, dims], [y + '_blocks']))
            nodes.append(helper.make_node('Transpose', [y + '_blocks'], [y + '_layout'], perm=perm))
            xs = [y + '_layout', store(y + '_shape', np.array(after, 'i8'))]
        elif kind in (OP.SPACE_TO_BATCH_ND, OP.BATCH_TO_SPACE_ND):
            if aliases and (args[0] not in aliases or results[0] not in aliases):
                raise ValueError('expected matching quantization for spatial block transform')
            block, table = constants.get(xs[1]), constants.get(xs[2])
            if block is None or block.dtype.kind != 'i' or table is None:
                raise ValueError('expected constant integer block shape and pads or crops')
            pad_zero = None
            if kind == OP.SPACE_TO_BATCH_ND and aliases:
                _, zero = affine(g.Tensors(args[0]))
                if zero:
                    pad_zero = np.float32(zero)
            _emit_space_batch(kind, x, y, before, shape(g.Tensors(results[0])),
                              block, table, pad_zero, nodes, store)
            return
        elif kind == OP.L2_POOL_2D:
            strides = [opts.StrideH(), opts.StrideW()]
            extent = [opts.FilterHeight(), opts.FilterWidth()]
            pad = opts.Padding()
            after = shape(g.Tensors(results[0]))
            if (aliases or g.Tensors(args[0]).Type() != tf.TensorType.FLOAT32
                    or g.Tensors(results[0]).Type() != tf.TensorType.FLOAT32
                    or len(before) != 4 or len(after) != 4 or min(*strides, *extent) <= 0
                    or pad not in (tf.Padding.SAME, tf.Padding.VALID)):
                raise ValueError('expected a FLOAT32 NHWC image and positive L2 pool geometry')
            mode = b'SAME_UPPER' if pad == tf.Padding.SAME else b'VALID'
            pads = _padding(dict(auto_pad=mode), before[1:3], extent, strides)
            if (before[1] + pads[0] + pads[2] < extent[0] or before[2] + pads[1] + pads[3] < extent[1]
                    or after != (before[0],
                                 (before[1] + pads[0] + pads[2] - extent[0]) // strides[0] + 1,
                                 (before[2] + pads[1] + pads[3] - extent[1]) // strides[1] + 1,
                                 before[3])):
                raise ValueError('inconsistent L2_POOL_2D output shape')
            nodes.append(helper.make_node('Mul', [x, x], [y + '_sq']))
            nodes.append(helper.make_node('Transpose', [y + '_sq'], [y + '_input'], perm=[0, 3, 1, 2]))
            nodes.append(helper.make_node('AveragePool', [y + '_input'], [y + '_mean'],
                                          kernel_shape=extent, strides=strides, pads=pads))
            nodes.append(helper.make_node('Transpose', [y + '_mean'], [y + '_nhwc'], perm=[0, 2, 3, 1]))
            xs = [y + '_nhwc']
        elif kind == OP.L2_NORMALIZATION:
            if (aliases or g.Tensors(args[0]).Type() != tf.TensorType.FLOAT32
                    or g.Tensors(results[0]).Type() != tf.TensorType.FLOAT32
                    or not before or shape(g.Tensors(results[0])) != before):
                raise ValueError('expected a non-scalar FLOAT32 L2_NORMALIZATION tensor')
            # LiteRT clamps the L2 norm at 1e-6 (unlike ONNX LpNormalization,
            # which rescales tiny nonzero rows to unit norm).
            axes = store(y + '_axes', np.array([-1], 'i8'))
            eps = store(y + '_eps', np.array(1e-6, np.float32))
            nodes.extend([
                helper.make_node('Mul', [x, x], [y + '_sq']),
                helper.make_node('ReduceSum', [y + '_sq', axes], [y + '_sum'], keepdims=1),
                helper.make_node('Sqrt', [y + '_sum'], [y + '_norm']),
                helper.make_node('Max', [y + '_norm', eps], [y + '_denom']),
            ])
            xs = [x, y + '_denom']
        elif kind == OP.LOCAL_RESPONSE_NORMALIZATION:
            radius = int(opts.Radius())
            bias, alpha, beta = float(opts.Bias()), float(opts.Alpha()), float(opts.Beta())
            size = 2 * radius + 1
            with np.errstate(over='ignore'):
                scaled = float(np.float32(alpha * size))
            if (aliases or g.Tensors(args[0]).Type() != tf.TensorType.FLOAT32
                    or g.Tensors(results[0]).Type() != tf.TensorType.FLOAT32
                    or len(before) != 4 or shape(g.Tensors(results[0])) != before
                    or radius < 0 or not all(math.isfinite(v) for v in (bias, alpha, beta, scaled))):
                raise ValueError('expected a FLOAT32 NHWC image with valid LRN parameters')
            nodes.append(helper.make_node('Transpose', [x], [y + '_input'], perm=[0, 3, 1, 2]))
            nodes.append(helper.make_node('LRN', [y + '_input'], [y + '_planes'],
                                          size=size, alpha=scaled, beta=beta, bias=bias))
            typ, xs, attrs = 'Transpose', [y + '_planes'], dict(perm=[0, 2, 3, 1])
        elif kind == OP.GATHER_ND and g.Tensors(args[1]).Type() == tf.TensorType.INT32:
            nodes.append(helper.make_node('Cast', [xs[1]], [y + '_indices'], to=onnx.TensorProto.INT64))
            xs[1] = y + '_indices'
        elif kind == OP.SCATTER_ND:
            idx_t, upd_t = g.Tensors(args[0]).Type(), g.Tensors(args[1]).Type()
            after = shape(g.Tensors(results[0]))
            rank = len(after)
            dims = integers(args[2])
            if (aliases or idx_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or upd_t not in (tf.TensorType.FLOAT32, tf.TensorType.INT32, tf.TensorType.UINT32)
                    or g.Tensors(results[0]).Type() != upd_t
                    or constants[name(args[2])].ndim != 1 or tuple(dims) != after
                    or not 1 <= rank <= 6 or not before):
                raise ValueError('expected unquantized ScatterND with integer indices, constant shape and matching updates')
            depth = before[-1]
            if not 1 <= depth <= rank or shape(g.Tensors(args[1])) != before[:-1] + after[depth:]:
                raise ValueError('inconsistent ScatterND index, update or output shape')
            if xs[0] in constants:
                idx_arr = constants[xs[0]].astype('i8')
                if any((idx_arr[..., d] < 0).any() or (idx_arr[..., d] >= after[d]).any() for d in range(depth)):
                    raise ValueError('ScatterND index out of bounds')
                idx_arg = store(y + '_indices', idx_arr)
            elif idx_t == tf.TensorType.INT32:
                nodes.append(helper.make_node('Cast', [xs[0]], [y + '_indices'], to=onnx.TensorProto.INT64))
                idx_arg = y + '_indices'
            else:
                idx_arg = xs[0]
            dtype = np.dtype(PLAIN[upd_t])
            nodes.append(helper.make_node(
                'Expand', [store(y + '_zero', np.zeros((1,), dtype)), store(y + '_shape', np.asarray(after, 'i8'))],
                [y + '_zeros']))
            xs = [y + '_zeros', idx_arg, xs[1]]
            attrs['reduction'] = 'add'
        elif kind == OP.SPARSE_TO_DENSE:
            idx_t = g.Tensors(args[0]).Type()
            shape_t = g.Tensors(args[1]).Type()
            val_t = g.Tensors(args[2]).Type()
            after = shape(g.Tensors(results[0]))
            rank = len(after)
            dims = integers(args[1])
            narrow = (tf.TensorType.INT8, tf.TensorType.UINT8, tf.TensorType.INT16,
                      tf.TensorType.UINT16, tf.TensorType.BOOL)
            direct = (tf.TensorType.FLOAT32, tf.TensorType.FLOAT16, tf.TensorType.INT32, tf.TensorType.UINT32)
            if (aliases or idx_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or shape_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or val_t not in direct + narrow
                    or g.Tensors(args[3]).Type() != val_t or g.Tensors(results[0]).Type() != val_t
                    or constants[name(args[1])].ndim != 1 or tuple(dims) != after
                    or not 1 <= rank <= 6 or shape(g.Tensors(args[3]))):
                raise ValueError('expected unquantized SparseToDense with integer indices, constant shape and matching scalar default')
            if not ((len(before) < 2 and rank == 1) or (len(before) == 2 and before[1] == rank)):
                raise ValueError('inconsistent SparseToDense index and output rank')
            num_indices = before[0] if before else 1
            val_shape = shape(g.Tensors(args[2]))
            if val_shape not in ((), (1,), (num_indices,)):
                raise ValueError('expected scalar or per-index SparseToDense values')
            if xs[0] in constants:
                idx_arr = constants[xs[0]].astype('i8').reshape(num_indices, rank)
                if any((idx_arr[:, d] < 0).any() or (idx_arr[:, d] >= after[d]).any() for d in range(rank)):
                    raise ValueError('SparseToDense index out of bounds')
                if opts and opts.ValidateIndices() and num_indices > 1:
                    diff = np.diff(idx_arr, axis=0)
                    first = np.argmax(diff != 0, axis=1)
                    if ((diff == 0).all(axis=1) | (diff[np.arange(len(diff)), first] < 0)).any():
                        raise ValueError('SparseToDense indices must be strictly increasing')
                idx_arg = store(y + '_indices', idx_arr)
            else:
                idx_arg = xs[0]
                if idx_t == tf.TensorType.INT32:
                    nodes.append(helper.make_node('Cast', [idx_arg], [y + '_idx64'], to=onnx.TensorProto.INT64))
                    idx_arg = y + '_idx64'
                if len(before) < 2:
                    nodes.append(helper.make_node(
                        'Reshape', [idx_arg, store(y + '_idx_shape', np.array([num_indices, 1], 'i8'))],
                        [y + '_indices']))
                    idx_arg = y + '_indices'
            widen = val_t in narrow

            def prepare(src, tag):
                if not widen:
                    return src
                if src in constants:
                    return store(tag, constants[src].astype('i4'))
                nodes.append(helper.make_node('Cast', [src], [tag], to=onnx.TensorProto.INT32))
                return tag

            default_src = prepare(xs[3], y + '_def32')
            nodes.append(helper.make_node(
                'Expand', [default_src, store(y + '_shape', np.asarray(after, 'i8'))], [y + '_default']))
            upd_arg = prepare(xs[2], y + '_val32')
            if val_shape != (num_indices,):
                nodes.append(helper.make_node(
                    'Expand', [upd_arg, store(y + '_upd_shape', np.array([num_indices], 'i8'))], [y + '_updates']))
                upd_arg = y + '_updates'
            if widen:
                nodes.append(helper.make_node('ScatterND', [y + '_default', idx_arg, upd_arg], [y + '_scattered']))
                typ, xs, attrs = 'Cast', [y + '_scattered'], dict(to=values[results[0]].type.tensor_type.elem_type)
            else:
                xs = [y + '_default', idx_arg, upd_arg]
        elif kind == OP.FILL:
            dims = integers(args[0])
            after = shape(g.Tensors(results[0]))
            val_t = g.Tensors(args[1]).Type()
            if (args[0] in aliases or (args[1] in aliases) != (results[0] in aliases)
                    or g.Tensors(args[0]).Type() not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or constants[name(args[0])].ndim != 1 or tuple(dims) != after
                    or shape(g.Tensors(args[1])) or val_t == getattr(tf.TensorType, 'INT4', -1)
                    or g.Tensors(results[0]).Type() != val_t):
                raise ValueError('expected Fill with constant 1-D integer dims and matching scalar value')
            xs = [xs[1], store(y + '_shape', dims)]
        elif typ == 'Expand':
            dims = integers(args[1])
            if tuple(dims) != shape(g.Tensors(results[0])):
                raise ValueError('expected broadcast shape matching the output')
            xs[1] = store(y + '_shape', dims)
        elif kind == OP.CUMSUM:
            if xs[1] in constants:
                xs[1] = store(y + '_axis', integers(args[1]).reshape(()))
            elif shape(g.Tensors(args[1])) not in ((), (1,)):
                raise ValueError('CumSum expects a single runtime axis')
            if opts:
                attrs.update(reverse=int(opts.Reverse()), exclusive=int(opts.Exclusive()))
        elif kind in (OP.ARG_MAX, OP.ARG_MIN):
            out = g.Tensors(results[0]).Type()
            if out not in (tf.TensorType.INT32, tf.TensorType.INT64) or opts and opts.OutputType() != out:
                raise ValueError('expected matching integer index type')
            attrs.update(axis=integers(args[1]).item(), keepdims=0)
            xs = [x]
            if out == tf.TensorType.INT32:
                nodes.append(helper.make_node(typ, xs, [y + '_index'], **attrs))
                typ, xs, attrs = 'Cast', [y + '_index'], dict(to=onnx.TensorProto.INT32)
        elif kind == OP.BATCH_MATMUL:
            for k in range(2):
                rank = g.Tensors(args[k]).ShapeLength()
                if rank < 2:
                    raise ValueError('expected matrices for BATCH_MATMUL')
                if opts and (opts.AdjY() if k else opts.AdjX()):
                    dst = f'{y}_transpose{k}'
                    nodes.append(helper.make_node('Transpose', [xs[k]], [dst],
                                                  perm=[*range(rank-2), rank-1, rank-2]))
                    xs[k] = dst
        elif kind == OP.FULLY_CONNECTED:
            weights = shape(g.Tensors(args[1]))
            if (len(weights) != 2 or not before or (opts.KeepNumDims() and before[-1] != weights[1])
                    or len(args) == 3 and shape(g.Tensors(args[2])) != weights[:1]):
                raise ValueError('inconsistent FULLY_CONNECTED dimensions')
            if not opts.KeepNumDims() and before != (math.prod(before)//weights[1], weights[1]):
                dims = store(y + '_shape', np.array([-1, weights[1]], 'i8'))
                nodes.append(helper.make_node('Reshape', [x, dims], [y + '_rows']))
                xs[0] = y + '_rows'
            nodes.append(helper.make_node('Transpose', [xs[1]], [y + '_weights'], perm=[1, 0]))
            xs[1] = y + '_weights'
            if len(xs) == 3:
                nodes.append(helper.make_node('MatMul', xs[:2], [y + '_product']))
                typ, xs = 'Add', [y + '_product', xs[2]]
        elif kind == OP.RSQRT:
            nodes.append(helper.make_node('Sqrt', xs, [y + '_sqrt']))
            xs = [y + '_sqrt']
        elif kind == OP.SQUARE:
            xs = [x, x]
        elif kind == OP.SQUARED_DIFFERENCE:
            nodes.append(helper.make_node('Sub', xs, [y + '_diff']))
            typ, xs = 'Mul', [y + '_diff'] * 2
        elif kind == OP.SOFTMAX and opts.Beta() != 1:
            beta = store(y + '_beta', np.array(opts.Beta(), np.float32 if aliases else PLAIN[g.Tensors(args[0]).Type()]))
            nodes.append(helper.make_node('Mul', [x, beta], [y + '_logits']))
            xs = [y + '_logits']
        elif kind == OP.SELECT and before and before != shape(g.Tensors(args[1])):
            # Legacy SELECT applies a vector mask to leading rows. SELECT_V2
            # instead uses trailing-axis broadcasting, like ONNX Where.
            if len(before) != 1 or before[0] != g.Tensors(args[1]).Shape(0):
                raise ValueError('expected one condition per row')
            row = before + (1,) * (g.Tensors(args[1]).ShapeLength()-1)
            nodes.append(helper.make_node('Reshape', [x, store(y + '_row', np.array(row, 'i8'))], [y + '_mask']))
            xs[0] = y + '_mask'
        elif kind == OP.WHERE:
            j = results[0]
            in_t = g.Tensors(args[0]).Type()
            if (aliases or not before or in_t == getattr(tf.TensorType, 'INT4', -1)
                    or g.Tensors(j).Type() != tf.TensorType.INT64):
                raise ValueError('expected unquantized Where with an INT64 output')
            variable_result(j, [f'{y}_nnz', len(before)])
            nodes.append(helper.make_node('NonZero', [x], [y + '_nz']))
            typ, xs, attrs = 'Transpose', [y + '_nz'], dict(perm=[1, 0])
        elif kind in (OP.NON_MAX_SUPPRESSION_V4, OP.NON_MAX_SUPPRESSION_V5):
            from nms import lite_nms
            v5 = kind == OP.NON_MAX_SUPPRESSION_V5
            f, i32 = tf.TensorType.FLOAT32, tf.TensorType.INT32
            types = [f, f, i32, f, f, f, i32, f, i32] if v5 else [f, f, i32, f, f, i32, i32]
            if (aliases or len(before) != 2 or before[1] != 4 or shape(g.Tensors(args[1])) != before[:1]
                    or any(shape(g.Tensors(k)) for k in args[2:])
                    or [g.Tensors(k).Type() for k in (*args, *results)] != types
                    or xs[2] not in constants or (v5 and xs[5] not in constants)):
                raise ValueError('expected float boxes and scores with constant NMS limit and sigma')
            if any(g.Tensors(k).ShapeSignatureLength()
                   and tuple(map(int, g.Tensors(k).ShapeSignatureAsNumpy())) != shape(g.Tensors(k))
                   for k in results):
                raise ValueError('NMS outputs must have fixed padded shapes')
            limit = int(constants[xs[2]])
            sigma = float(constants[xs[5]]) if v5 else 0.0
            shapes = [(limit,), (limit,), ()] if v5 else [(limit,), ()]
            if (limit <= 0 or limit * 4 >= 2**32 or not np.isfinite(sigma) or sigma < 0
                    or [shape(g.Tensors(k)) for k in results] != shapes):
                raise ValueError('invalid NMS output shapes or sigma')
            lite_nms(nodes, store, [*xs[:2], *xs[3:5]], ys, before[0], limit, sigma)
            return
        elif kind == OP.UNIQUE:
            y_idx, inv_idx = results
            in_t = g.Tensors(args[0]).Type()
            if y_idx == inv_idx:
                raise ValueError('Unique requires two distinct outputs')
            if (aliases or len(before) != 1 or in_t == getattr(tf.TensorType, 'INT4', -1)
                    or g.Tensors(y_idx).Type() != in_t):
                raise ValueError('expected unquantized 1-D Unique with a matching-type output')
            variable_result(y_idx, [f'{ys[0]}_unique'])
            define(inv_idx)
            idx_t = g.Tensors(inv_idx).Type()
            idx_opt = opts.IdxOutType() if opts else tf.TensorType.INT32
            if (idx_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or idx_t != idx_opt or shape(g.Tensors(inv_idx)) != before):
                raise ValueError('invalid Unique inverse output type or shape')
            inv_out = ys[1] + '_i64' if idx_t == tf.TensorType.INT32 else ys[1]
            nodes.append(helper.make_node('Unique', [x], [ys[0], '', inv_out], sorted=0))
            if idx_t == tf.TensorType.INT32:
                values[inv_out] = helper.make_tensor_value_info(inv_out, onnx.TensorProto.INT64, before)
                nodes.append(helper.make_node('Cast', [inv_out], [ys[1]], to=onnx.TensorProto.INT32))
            return
        elif kind in REDUCE or kind == OP.EXPAND_DIMS:
            axes = integers(args[1])
            if planar:
                if np.any((axes < -4) | (axes >= 4)):
                    raise ValueError('invalid planar reduction axes')
                axes = np.array([0, 2, 3, 1], 'i8')[axes]
            xs[1] = store(y + '_axes', axes)
            if kind in REDUCE:
                attrs['keepdims'] = int(opts.KeepDims())
                if accumulate:
                    typ = 'ReduceSum'
        elif kind == OP.RESHAPE:
            if len(args) == 2:
                dims = integers(args[1])
            elif len(args) == 1 and opts:
                dims = np.array([opts.NewShape(k) for k in range(opts.NewShapeLength())], 'i8')
            else:
                raise ValueError('expected static reshape dimensions')
            if live:
                xs = [x, store(y + '_shape', dims)]
            else:
                after = shape(g.Tensors(results[0]))
                check_reshape(before, after, dims)
                xs = [x, store(y + '_shape', np.asarray(after, 'i8'))]
        elif kind == OP.SQUEEZE and opts and opts.SqueezeDimsLength():
            xs.append(store(y + '_axes', opts.SqueezeDimsAsNumpy().astype('i8')))
        elif kind == OP.TRANSPOSE:
            xs, attrs['perm'] = [x], integers(args[1]).tolist()
            if sorted(attrs['perm']) != list(range(len(before))):
                raise ValueError('expected a permutation of all input axes')
        elif kind == OP.CONCATENATION:
            attrs['axis'] = opts.Axis()
        elif kind == OP.EMBEDDING_LOOKUP:
            idx_t, table_t = g.Tensors(args[0]).Type(), g.Tensors(args[1]).Type()
            table_shape = shape(g.Tensors(args[1]))
            after = shape(g.Tensors(results[0]))
            if (args[0] in aliases or (args[1] in aliases) != (results[0] in aliases)
                    or idx_t != tf.TensorType.INT32 or len(before) != 1
                    or table_t in (tf.TensorType.BOOL, getattr(tf.TensorType, 'INT4', -1))
                    or g.Tensors(results[0]).Type() != table_t
                    or len(table_shape) < 2
                    or after != (before[0], *table_shape[1:])):
                raise ValueError('expected INT32 1-D lookup indices and matching dense numeric table')
            if xs[0] in constants:
                idx_arr = constants[xs[0]]
                if (idx_arr < 0).any() or (idx_arr >= table_shape[0]).any():
                    raise ValueError('EmbeddingLookup index out of bounds')
            xs, attrs['axis'] = [xs[1], xs[0]], 0
        elif kind == OP.GATHER:
            rank_p = len(before)
            axis = int(opts.Axis())
            if not -rank_p <= axis < rank_p:
                raise ValueError('Gather axis outside input rank')
            axis %= rank_p
            idx_shape = shape(g.Tensors(args[1]))
            rank_i = len(idx_shape)
            batch_dims = int(opts.BatchDims())
            if batch_dims < 0:
                batch_dims += rank_i
            if not 0 <= batch_dims <= rank_i:
                raise ValueError('Gather batch_dims outside index rank')
            if not batch_dims:
                attrs['axis'] = axis
            else:
                idx_t, data_t = g.Tensors(args[1]).Type(), g.Tensors(args[0]).Type()
                after = shape(g.Tensors(results[0]))
                expected = before[:axis] + idx_shape[batch_dims:] + before[axis + 1:]
                if (args[1] in aliases or idx_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                        or (not aliases and (g.Tensors(results[0]).Type() != data_t
                            or data_t not in (tf.TensorType.FLOAT32, tf.TensorType.FLOAT16,
                                              tf.TensorType.INT32, tf.TensorType.UINT32,
                                              tf.TensorType.INT64, tf.TensorType.UINT64)))
                        or batch_dims > axis or before[:batch_dims] != idx_shape[:batch_dims]
                        or after != expected or max(rank_p, rank_i + 1, len(after)) > 6):
                    raise ValueError('invalid batched Gather operands, types or output shape')
                if xs[1] in constants:
                    idx_arr = constants[xs[1]].astype('i8')
                    if (idx_arr < 0).any() or (idx_arr >= before[axis]).any():
                        raise ValueError('Gather index out of bounds')
                    idx_nd = store(y + '_indices', idx_arr[..., None])
                else:
                    idx_cur = xs[1]
                    if idx_t == tf.TensorType.INT32:
                        nodes.append(helper.make_node('Cast', [idx_cur], [y + '_idx64'], to=onnx.TensorProto.INT64))
                        idx_cur = y + '_idx64'
                    nodes.append(helper.make_node(
                        'Unsqueeze', [idx_cur, store(y + '_unsq', np.array([-1], 'i8'))], [y + '_indices']))
                    idx_nd = y + '_indices'
                if axis == batch_dims:
                    typ, xs, attrs = 'GatherND', [x, idx_nd], dict(batch_dims=batch_dims)
                else:
                    perm_in = [*range(batch_dims), axis, *range(batch_dims, axis), *range(axis + 1, rank_p)]
                    nodes.append(helper.make_node('Transpose', [x], [y + '_in'], perm=perm_in))
                    k, m = rank_i - batch_dims, axis - batch_dims
                    if not k:
                        typ, xs, attrs = 'GatherND', [y + '_in', idx_nd], dict(batch_dims=batch_dims)
                    else:
                        nodes.append(helper.make_node('GatherND', [y + '_in', idx_nd], [y + '_gathered'],
                                                      batch_dims=batch_dims))
                        perm_out = [*range(batch_dims), *range(batch_dims + k, batch_dims + k + m),
                                    *range(batch_dims, batch_dims + k), *range(batch_dims + k + m, len(after))]
                        typ, xs, attrs = 'Transpose', [y + '_gathered'], dict(perm=perm_out)
        elif kind in (OP.PACK, OP.UNPACK):
            axis = opts.Axis()
            rank = len(before) + (kind == OP.PACK)
            if not -rank <= axis < rank:
                raise ValueError('invalid packing axis')
            axes = store(y + '_axes', np.array([axis], 'i8'))
            if kind == OP.PACK:
                if opts.ValuesCount() != len(xs):
                    raise ValueError('expected one input per packed element')
                for k, src in enumerate(xs):
                    xs[k] = f'{y}_item{k}'
                    nodes.append(helper.make_node('Unsqueeze', [src, axes], [xs[k]]))
                attrs['axis'] = axis
            else:
                if opts.Num() != len(ys) or before[axis] != len(ys):
                    raise ValueError('expected one output per unpacked element')
                items = [dst + '_item' for dst in ys]
                nodes.append(helper.make_node('Split', [x], items, axis=axis, num_outputs=len(ys)))
                for src, dst in zip(items, ys):
                    nodes.append(helper.make_node('Squeeze', [src, axes], [dst]))
                return
        elif typ == 'Split':
            axis, data = (args[0], args[1]) if kind == OP.SPLIT else (args[2], args[0])
            a = attrs['axis'] = integers(axis).item()
            if not -g.Tensors(data).ShapeLength() <= a < g.Tensors(data).ShapeLength():
                raise ValueError('split axis outside input rank')
            extent = shape(g.Tensors(data))[a]
            if opts.NumSplits() != len(ys):
                raise ValueError('expected one result per split')
            if kind == OP.SPLIT:
                if extent % len(ys):
                    raise ValueError('expected equal splits')
                sizes = np.full(len(ys), extent // len(ys), 'i8')
            else:
                sizes = integers(args[1])
                if sizes.size != len(ys) or (sizes == -1).sum() > 1 or (sizes < -1).any():
                    raise ValueError('invalid split lengths')
                sizes[sizes == -1] = extent - sizes[sizes >= 0].sum()
                if (sizes <= 0).any() or sizes.sum() != extent:
                    raise ValueError('expected split lengths covering the input')
            xs = [aliases.get(data, name(data)), store(y + '_sizes', sizes)]
        elif typ == 'Slice':
            if kind == OP.SLICE:
                if live:
                    s_axes = [a for a in range(len(live)) if a != live_ax]
                    if not s_axes:
                        typ, xs = 'Identity', [x]
                    else:
                        starts = start[s_axes]
                        ends = starts + np.asarray([dims[a] for a in s_axes], 'i8')
                        xs = [x, store(y + '_start', starts), store(y + '_end', ends),
                              store(y + '_axes', np.asarray(s_axes, 'i8'))]
                elif xs[1] in constants and xs[2] in constants:
                    start, end = map(integers, args[1:3])
                    if (start.shape != (len(before),) or end.shape != start.shape or (start < 0).any()
                            or (end < -1).any()):
                        raise ValueError('expected one valid start and length per axis')
                    if (start >= before).any() or (end > before - start).any():
                        raise ValueError('slice exceeds the input')
                    end = np.where(end == -1, before, start + end)
                    xs = [x, store(y + '_start', start), store(y + '_end', end)]
                else:
                    after = shape(g.Tensors(results[0]))
                    b_t, s_t = g.Tensors(args[1]).Type(), g.Tensors(args[2]).Type()
                    if (args[1] in aliases or args[2] in aliases
                            or b_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                            or s_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                            or shape(g.Tensors(args[1])) != (len(before),)
                            or shape(g.Tensors(args[2])) != (len(before),)
                            or len(after) != len(before)
                            or any(m > d for d, m in zip(before, after))):
                        raise ValueError('expected integer 1-D slice starts and sizes within input rank')
                    if xs[1] in constants:
                        start_v = integers(args[1])
                        if (start_v < 0).any() or (start_v >= before).any():
                            raise ValueError('slice start out of bounds')
                        begin = store(y + '_start', start_v)
                    elif b_t == tf.TensorType.INT32:
                        nodes.append(helper.make_node('Cast', [xs[1]], [y + '_start'], to=onnx.TensorProto.INT64))
                        begin = y + '_start'
                    else:
                        begin = xs[1]
                    if xs[2] in constants:
                        size_v = integers(args[2])
                        if (size_v < -1).any():
                            raise ValueError('invalid slice size')
                        if (size_v >= 0).all():
                            nodes.append(helper.make_node(
                                'Add', [begin, store(y + '_size', size_v)], [y + '_end']))
                        else:
                            nodes.append(helper.make_node(
                                'Add', [begin, store(y + '_size', np.where(size_v == -1, 0, size_v))], [y + '_sum']))
                            nodes.append(helper.make_node(
                                'Where', [store(y + '_rest', size_v == -1),
                                          store(y + '_dims', np.asarray(before, 'i8')), y + '_sum'], [y + '_end']))
                    else:
                        size = xs[2]
                        if s_t == tf.TensorType.INT32:
                            nodes.append(helper.make_node('Cast', [size], [y + '_size64'], to=onnx.TensorProto.INT64))
                            size = y + '_size64'
                        nodes.append(helper.make_node('Equal', [size, store(y + '_neg1', np.int64(-1))], [y + '_rest']))
                        nodes.append(helper.make_node('Add', [begin, size], [y + '_sum']))
                        nodes.append(helper.make_node(
                            'Where', [y + '_rest', store(y + '_dims', np.asarray(before, 'i8')), y + '_sum'], [y + '_end']))
                    xs = [x, begin, y + '_end']
            else:
                controls = [integers(j) for j in args[1:]]
                if any(constants[name(j)].ndim != 1 for j in args[1:]):
                    raise ValueError('expected 1-D constant slice controls')
                after = shape(g.Tensors(results[0]))
                plan = slice_plan(kind, before, after, controls, opts)
                emit_slice(x, y, after, range(len(before)), plan, nodes, store, logical=True)
                return
        elif typ == 'Cast':
            a, b = g.Tensors(args[0]).Type(), g.Tensors(results[0]).Type()
            if kind == OP.DEQUANTIZE and (a, b) != (tf.TensorType.FLOAT16, tf.TensorType.FLOAT32):
                raise ValueError('expected FLOAT16 to FLOAT32 conversion')
            if kind == OP.DEQUANTIZE and x in constants and results[0] not in outputs:
                # LiteRT stores some FLOAT32 weights as half constants followed
                # by exact widening. Keep them as initializers in ONNX.
                if before != shape(g.Tensors(results[0])):
                    raise ValueError('expected unchanged shape through DEQUANTIZE')
                store(y, constants[x].astype('f4'))
                del values[results[0]]
                return
            if kind == OP.CAST and opts and (opts.InDataType(), opts.OutDataType()) != (a, b):
                raise ValueError('Cast options disagree with tensor types')
            attrs['to'] = values[results[0]].type.tensor_type.elem_type
        elif kind == OP.NOT_EQUAL:
            a_t, b_t = g.Tensors(args[0]).Type(), g.Tensors(args[1]).Type()
            if (results[0] in aliases or g.Tensors(results[0]).Type() != tf.TensorType.BOOL
                    or a_t != b_t or a_t == getattr(tf.TensorType, 'INT4', -1)
                    or (not dyn_args and np.broadcast_shapes(before, shape(g.Tensors(args[1]))) != shape(g.Tensors(results[0])))):
                raise ValueError('expected matching NotEqual operands and broadcast BOOL output')
            nodes.append(helper.make_node('Equal', xs, [y + '_eq']))
            typ, xs = 'Not', [y + '_eq']
        elif kind in (OP.LOGICAL_OR, OP.LOGICAL_AND, OP.LOGICAL_NOT):
            if aliases or any(g.Tensors(j).Type() != tf.TensorType.BOOL for j in (*args, *results)):
                raise ValueError('expected unquantized BOOL logical operands and result')
        elif kind == OP.ROUND:
            a, b = g.Tensors(args[0]).Type(), g.Tensors(results[0]).Type()
            if (aliases or a not in (tf.TensorType.FLOAT32, tf.TensorType.FLOAT16)
                    or b != a or (not dyn_args and shape(g.Tensors(results[0])) != before)):
                raise ValueError('expected unquantized floating-point Round with matching shape and type')
        elif kind == OP.TILE:
            repeats = integers(args[1])
            after = shape(g.Tensors(results[0]))
            if ((args[0] in aliases) != (results[0] in aliases)
                    or constants[name(args[1])].ndim != 1 or repeats.shape != (len(before),)
                    or (repeats <= 0).any() or g.Tensors(results[0]).Type() != g.Tensors(args[0]).Type()
                    or tuple(b * int(r) for b, r in zip(before, repeats)) != after):
                raise ValueError('expected positive 1-D Tile multiples matching the output')
            xs[1] = store(y + '_repeats', repeats)
        elif kind == OP.ZEROS_LIKE:
            if ((args[0] in aliases) != (results[0] in aliases)
                    or shape(g.Tensors(results[0])) != before
                    or g.Tensors(results[0]).Type() != g.Tensors(args[0]).Type()):
                raise ValueError('expected ZerosLike output matching the input shape and type')
            dtype = np.float32 if aliases else np.dtype(PLAIN[g.Tensors(results[0]).Type()])
            if before:
                typ = 'Expand'
                xs = [store(y + '_zero', np.zeros((1,), dtype)), store(y + '_shape', np.asarray(before, 'i8'))]
            else:
                typ, xs = 'Identity', [store(y + '_zero', np.zeros((), dtype))]
        elif kind == OP.SEGMENT_SUM or kind in UNSORTED:
            after = shape(g.Tensors(results[0]))
            t = g.Tensors(args[0]).Type()
            id_shape = shape(g.Tensors(args[1]))
            if (aliases or not id_shape or before[:len(id_shape)] != id_shape
                    or t not in (tf.TensorType.INT32, tf.TensorType.FLOAT32) or g.Tensors(results[0]).Type() != t
                    or g.Tensors(args[1]).Type() != tf.TensorType.INT32):
                raise ValueError('expected INT32 segment ids indexing a prefix of FLOAT32 or INT32 data')
            ids = constants.get(xs[1])
            if kind == OP.SEGMENT_SUM:
                if (ids is None or ids.ndim != 1 or ids[0] != 0 or (ids < 0).any()
                        or (np.diff(ids).astype('u4') > 1).any()):
                    raise ValueError('expected fixed sorted contiguous segment ids starting at zero')
                count, mode = int(ids[-1]) + 1, 'add'
            else:
                size = integers(args[2])
                if size.size != 1 or g.Tensors(args[2]).Type() != tf.TensorType.INT32:
                    raise ValueError('expected one fixed INT32 segment count')
                count, mode = int(size[0]), UNSORTED[kind][0]
            if count <= 0 or after != (count, *before[len(id_shape):]) or (ids is not None and (ids >= count).any()):
                raise ValueError('inconsistent segment count, ids or output shape')
            # LiteRT skips negative ids. ScatterND wraps them, so redirect
            # those updates into one extra row and discard it after reduction.
            skip = ids is None or (ids < 0).any()
            if ids is not None:
                index = store(y + '_ids', np.where(ids < 0, count, ids).astype('i8')[..., None])
            else:
                nodes.append(helper.make_node('Max', [xs[1], store(y + '_minus1', np.int32(-1))], [y + '_index']))
                nodes.append(helper.make_node('Cast', [y + '_index'], [y + '_wide'], to=onnx.TensorProto.INT64))
                index = y + '_ids'
                nodes.append(helper.make_node('Unsqueeze', [y + '_wide', store(y + '_axis', np.array([-1], 'i8'))], [index]))
            limits = np.finfo('f4') if t == tf.TensorType.FLOAT32 else np.iinfo('i4')
            initial = {'add': 0, 'mul': 1, 'max': limits.min, 'min': limits.max}[mode]
            base = store(y + '_initial', np.array(initial, dtype=PLAIN[t]))
            dims = store(y + '_dims', np.asarray((count + int(skip), *after[1:]), 'i8'))
            nodes.append(helper.make_node('Expand', [base, dims], [y + '_base']))
            xs = [y + '_base', index, x]
            attrs['reduction'] = mode
            if skip:
                nodes.append(helper.make_node('ScatterND', xs, [y + '_all'], **attrs))
                typ, attrs = 'Slice', {}
                xs = [y + '_all', store(y + '_start', np.array([0], 'i8')), store(y + '_end', np.array([count], 'i8'))]
        elif kind in (OP.RANK, OP.SHAPE, OP.BROADCAST_ARGS):
            out = g.Tensors(results[0])
            if results[0] in aliases or out.Type() not in (tf.TensorType.INT32, tf.TensorType.INT64):
                raise ValueError('expected integer shape result')
            if kind == OP.BROADCAST_ARGS:
                if any(k not in constants or constants[k].ndim != 1 or
                       constants[k].dtype != PLAIN[out.Type()] or (constants[k] < 0).any() for k in xs):
                    raise ValueError('BroadcastArgs requires fixed nonnegative shape vectors')
                data = np.broadcast_shapes(*[tuple(constants[k]) for k in xs])
            elif kind == OP.SHAPE:
                if opts and opts.OutType() != out.Type():
                    raise ValueError('Shape output type disagrees with its options')
                data = before
            else:
                if out.Type() != tf.TensorType.INT32:
                    raise ValueError('expected INT32 Rank output')
                data = len(before)
            result = np.asarray(data, PLAIN[out.Type()])
            if result.shape != shape(out):
                raise ValueError('incorrect shape result dimensions')
            if results[0] not in outputs:
                store(y, result)
                del values[results[0]]
                return
            xs = [store(y + '_shape', result)]
        elif kind == OP.RANGE:
            t_code = g.Tensors(args[0]).Type()
            after = shape(g.Tensors(results[0]))
            if (aliases or t_code not in (tf.TensorType.FLOAT32, tf.TensorType.INT16,
                                          tf.TensorType.INT32, tf.TensorType.INT64)
                    or any(g.Tensors(j).Type() != t_code for j in (*args, *results))
                    or any(shape(g.Tensors(j)) for j in args) or len(after) != 1):
                raise ValueError('expected unquantized scalar Range inputs and a 1-D output of matching type')
            if xs[2] in constants:
                step = constants[xs[2]].item()
                if not math.isfinite(step) or not step:
                    raise ValueError('expected finite nonzero Range delta')
                if xs[0] in constants and xs[1] in constants:
                    start_v, limit_v = constants[xs[0]].item(), constants[xs[1]].item()
                    if not (math.isfinite(start_v) and math.isfinite(limit_v)):
                        raise ValueError('expected finite Range bounds')
                    if t_code == tf.TensorType.FLOAT32:
                        span = np.float32(np.float32(limit_v) - np.float32(start_v)) / np.float32(step)
                        if not np.isfinite(span):
                            raise ValueError('Range span overflows FLOAT32')
                        count = max(0, math.ceil(float(span)))
                    else:
                        count = max(0, -((int(start_v) - int(limit_v)) // int(step)))
                    if count != after[0]:
                        raise ValueError('Range output length disagrees with constant bounds')
        elif kind in (OP.REDUCE_ANY, OP.REDUCE_ALL):
            if aliases or g.Tensors(args[0]).Type() != tf.TensorType.BOOL or g.Tensors(results[0]).Type() != tf.TensorType.BOOL:
                raise ValueError('expected unquantized BOOL logical reduction input and output')
            axes = integers(args[1])
            if any(not -len(before) <= int(a) < len(before) for a in axes):
                raise ValueError('logical reduction axis outside input rank')
            unique = sorted({int(a) % len(before) for a in axes})
            keepdims = int(opts.KeepDims())
            expected = tuple(1 if ax in unique else d for ax, d in enumerate(before) if keepdims or ax not in unique)
            if shape(g.Tensors(results[0])) != expected:
                raise ValueError('logical reduction output shape disagrees with axes and keepdims')
            if not unique:
                typ, xs = 'Identity', [x]
            else:
                nodes.append(helper.make_node('Cast', [x], [y + '_f'], to=onnx.TensorProto.FLOAT))
                nodes.append(helper.make_node(typ, [y + '_f', store(y + '_axes', np.asarray(unique, 'i8'))],
                                              [y + '_value'], keepdims=keepdims))
                typ, xs, attrs = 'Cast', [y + '_value'], dict(to=onnx.TensorProto.BOOL)
        elif kind == OP.ADD_N:
            t_code = g.Tensors(args[0]).Type()
            if (aliases or t_code == tf.TensorType.BOOL
                    or any(g.Tensors(j).Type() != t_code or shape(g.Tensors(j)) != before for j in (*args, *results))):
                raise ValueError('expected unquantized numeric AddN tensors of equal shape and type')
            if len(xs) == 1:
                typ, xs = 'Identity', [x]
            else:
                acc = x
                for k, rhs in enumerate(xs[1:-1], 1):
                    nxt = f'{y}_sum{k}'
                    nodes.append(helper.make_node('Add', [acc, rhs], [nxt]))
                    acc = nxt
                typ, xs = 'Add', [acc, xs[-1]]
        elif kind == OP.TOPK_V2:
            k_arr = integers(args[1])
            if not before or k_arr.size != 1 or (args[0] in aliases) != (results[0] in aliases) or results[1] in aliases:
                raise ValueError('expected non-scalar TopKV2 input, scalar k and unquantized indices')
            k = int(k_arr.item())
            expected = before[:-1] + (k,)
            idx_type = g.Tensors(results[1]).Type()
            if (not 1 <= k <= before[-1] or g.Tensors(results[0]).Type() != g.Tensors(args[0]).Type()
                    or idx_type not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or shape(g.Tensors(results[0])) != expected or shape(g.Tensors(results[1])) != expected):
                raise ValueError('invalid TopKV2 k, output shape or index type')
            k_const = store(y + '_k', np.array([k], 'i8'))
            idx_out = ys[1] + '_i64' if idx_type == tf.TensorType.INT32 else ys[1]
            nodes.append(helper.make_node('TopK', [x, k_const], [ys[0], idx_out], axis=-1, largest=1, sorted=1))
            if idx_type == tf.TensorType.INT32:
                nodes.append(helper.make_node('Cast', [idx_out], [ys[1]], to=onnx.TensorProto.INT32))
            return
        elif kind == OP.ONE_HOT:
            idx_t, out_t = g.Tensors(args[0]).Type(), g.Tensors(results[0]).Type()
            depth_arr = integers(args[1])
            if (aliases or idx_t not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or constants[name(args[1])].ndim or depth_arr.size != 1
                    or g.Tensors(args[2]).Type() != out_t or g.Tensors(args[3]).Type() != out_t
                    or shape(g.Tensors(args[2])) or shape(g.Tensors(args[3]))):
                raise ValueError('expected unquantized OneHot with integer indices, scalar depth and matching scalar on/off values')
            depth = int(depth_arr.item())
            axis = opts.Axis() if opts else -1
            rank = len(before) + 1
            if not 1 <= depth < 2**31 or rank > 6 or not -rank <= axis < rank:
                raise ValueError('invalid OneHot depth, rank or axis')
            axis %= rank
            if shape(g.Tensors(results[0])) != before[:axis] + (depth,) + before[axis:]:
                raise ValueError('OneHot output shape disagrees with depth and axis')
            # TFLite maps every negative index to off_value; ONNX opset 11+ wraps [-depth, -1].
            idx_dtype = np.dtype(PLAIN[idx_t])
            zero = store(y + '_zero', np.array(0, idx_dtype))
            oob = store(y + '_oob', np.array(depth, idx_dtype))
            nodes.extend([helper.make_node('Less', [x, zero], [y + '_neg']),
                          helper.make_node('Where', [y + '_neg', oob, x], [y + '_idx'])])
            if xs[2] in constants and xs[3] in constants:
                pair = store(y + '_values', np.array([constants[xs[3]].item(), constants[xs[2]].item()], PLAIN[out_t]))
            else:
                axes0 = store(y + '_axes0', np.array([0], 'i8'))
                nodes.extend([helper.make_node('Unsqueeze', [xs[3], axes0], [y + '_off']),
                              helper.make_node('Unsqueeze', [xs[2], axes0], [y + '_on']),
                              helper.make_node('Concat', [y + '_off', y + '_on'], [y + '_values'], axis=0)])
                pair = y + '_values'
            xs = [y + '_idx', store(y + '_depth', np.int64(depth)), pair]
            attrs['axis'] = axis
        elif kind == OP.REVERSE_SEQUENCE:
            rank = len(before)
            t_ax, b_ax = opts.SeqDim(), opts.BatchDim()
            seq_t = g.Tensors(args[1]).Type()
            if ((args[0] in aliases) != (results[0] in aliases) or args[1] in aliases
                    or rank < 2 or not -rank <= t_ax < rank or not -rank <= b_ax < rank
                    or seq_t not in (tf.TensorType.INT32, tf.TensorType.INT64)):
                raise ValueError('invalid ReverseSequence rank, axes or sequence length type')
            t_ax, b_ax = t_ax % rank, b_ax % rank
            if (t_ax == b_ax or shape(g.Tensors(args[1])) != (before[b_ax],)
                    or shape(g.Tensors(results[0])) != before
                    or g.Tensors(results[0]).Type() != g.Tensors(args[0]).Type()):
                raise ValueError('invalid ReverseSequence axes, lengths or output shape')
            if xs[1] in constants:
                lens = constants[xs[1]].astype('i8')
                if (lens < 0).any() or (lens > before[t_ax]).any():
                    raise ValueError('invalid ReverseSequence length')
                xs[1] = store(y + '_lens', lens)
            elif seq_t == tf.TensorType.INT32:
                nodes.append(helper.make_node('Cast', [xs[1]], [y + '_lens'], to=onnx.TensorProto.INT64))
                xs[1] = y + '_lens'
            if {b_ax, t_ax} == {0, 1}:
                attrs.update(batch_axis=b_ax, time_axis=t_ax)
            else:
                perm = [b_ax, t_ax, *(k for k in range(rank) if k not in (b_ax, t_ax))]
                inv = [perm.index(k) for k in range(rank)]
                nodes.append(helper.make_node('Transpose', [x], [y + '_in'], perm=perm))
                nodes.append(helper.make_node('ReverseSequence', [y + '_in', xs[1]], [y + '_rev'],
                                              batch_axis=0, time_axis=1))
                typ, xs, attrs = 'Transpose', [y + '_rev'], dict(perm=inv)

        activation = opts.FusedActivationFunction() if hasattr(opts, 'FusedActivationFunction') else ACT.NONE
        if activation and activation not in FUSED:
            raise ValueError('unsupported fused activation')
        if accumulate and kind in BINARY:
            # Apply the activation in output codes after the integer sum/product.
            nodes.append(helper.make_node(typ, xs, ys))
            return activation
        if kind not in RELU_LIMITS:
            nodes.append(helper.make_node(typ, xs, [y + '_raw'] if activation else ys, **attrs))
            x = y + '_raw'
        if activation or kind in RELU_LIMITS:
            lo, hi = RELU_LIMITS[FUSED[activation] if activation else kind]
            dtype = np.float32 if aliases else PLAIN[g.Tensors(results[0]).Type()]
            lower = y if hi is None else y + '_lower'
            if lo == 0:
                nodes.append(helper.make_node('Relu', [x], [lower]))
            else:
                nodes.append(helper.make_node('Max', [x, store(y + '_lo', np.array(lo, dtype))], [lower]))
            if hi is not None:
                nodes.append(helper.make_node('Min', [lower, store(y + '_hi', np.array(hi, dtype))], [y]))

    return define, emit, integers


def convert(data, *, keep_rgb=False, input_tensors=None, output_tensors=None, int8_rounding=True):
    model = read_model(data)
    g = model.Subgraphs(0)
    outputs = list(g.OutputsAsNumpy() if output_tensors is None else output_tensors)
    if (not outputs or len(set(outputs)) != len(outputs)
            or any(not 0 <= i < g.TensorsLength() for i in outputs)):
        raise ValueError('expected distinct output tensor indices')
    names = {index: f'y{i or ""}' for i, index in enumerate(outputs)}
    # Only an explicit request may omit part of the model. Work backwards
    # from the requested tensors, retaining every producer at a branch.
    operations = range(g.OperatorsLength())
    inputs = list(g.InputsAsNumpy())
    if input_tensors is not None or output_tensors is not None:
        # Explicit inputs replace the entire interface. Stop traversal there
        # so callers can supply the original byte codes after preprocessing.
        if input_tensors is not None:
            inputs = list(input_tensors)
        boundary = set(inputs)
        needed, selected = set(outputs), []
        for i in reversed(operations):
            op = g.Operators(i)
            # A later recurrent operator may read a state updated here,
            # even if this step's ordinary output has no consumers.
            kind = model.OperatorCodes(op.OpcodeIndex()).BuiltinCode()
            writes = RECURRENT[kind][1] if kind in RECURRENT else ()
            if (any(op.Outputs(j) in needed and op.Outputs(j) not in boundary
                    for j in range(op.OutputsLength()))
                    or any(j < op.InputsLength() and op.Inputs(j) in needed for j in writes)):
                selected.append(i)
                needed.update(op.Inputs(j) for j in range(op.InputsLength()))
        operations = reversed(selected)
        if input_tensors is None:
            inputs = [i for i in inputs if i in needed]
        elif not boundary <= needed or (set(g.InputsAsNumpy()) & needed) - boundary:
            raise ValueError('supply exactly the inputs needed by the requested outputs')
    if not inputs or set(outputs).intersection(inputs):
        raise ValueError('expected outputs computed from inputs')
    if any(not 0 <= i < g.TensorsLength() for i in inputs):
        raise ValueError('invalid input tensor index')
    nodes, tensors, values = [], [], []
    plain, constants = {}, {}
    # Preserve the fused raw UINT8 -> CAST -> QUANTIZE image path.
    byte_ports = (all(g.Tensors(j).Type() in BYTES for j in inputs)
                  and all(not unquantized(g.Tensors(j)) for j in outputs))

    # Byte intermediates use operator numbers, plain ones use tensor numbers.
    # Keep the original names at both homogeneous interfaces.
    states, cell_clips = {}, {}
    prefix = 't' if byte_ports else 'v'
    define, emit, integers = typed_ops(model, inputs, names, nodes, constants, plain, prefix, states, cell_clips)

    def typed_name(j):
        return names.get(j, f'{prefix}{j}')

    def byte_name(index, i):
        return names.get(index, f'v{i}' if byte_ports else f'b{i}')

    def tensor(i, dtype):
        return dense(model, i, dtype)

    def constant(t):
        buf = model.Buffers(t.Buffer())
        if not buf.DataLength():
            raise ValueError('expected an inline constant')
        dtype = PLAIN[t.Type()]
        return buf.DataAsNumpy().view(dtype).reshape(shape(t))

    folded = {}

    def codes(i, t):
        return folded[i] if i in folded else constant(t)

    def store(name, arr):
        tensors.append(numpy_helper.from_array(np.asarray(arr), name))
        return name

    def pair(name, params, dtype):
        s, z = params
        return [store(name + '_s', np.float32(s)), store(name + '_z', BYTES[dtype](z))]

    def quantize(src, params, dst):
        # LiteRT rounds half away from zero before adding the zero point.
        node = helper.make_node('QuantizeLinear', [src, *params], [dst])
        node.metadata_props.add(key='sunstone.rounding', value='away')
        nodes.append(node)

    def requantize(src, xq, dst, yq):
        real = dst + '_real'
        nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], [real]),
                      helper.make_node('QuantizeLinear', [real, *yq], [dst])])
        return dst

    def quantize_bytes(y):
        # Raw UINT8 widens exactly. LiteRT rounds positive halfway
        # values up before adding the zero point and saturating.
        scale, zero = affine(y)
        vals = np.arange(256, dtype='f4') / np.float32(scale)
        low = np.iinfo(BYTES[y.Type()]).min
        q = np.floor(vals.astype('f8') + .5) + zero
        return np.clip(q, low, low+255).astype(BYTES[y.Type()])

    def table_nodes(src, dst, table):
        # Negative INT8 indices wrap to the same raw bytes at the end.
        indices = dst + '_indices'
        return [helper.make_node('Cast', [src], [indices], to=onnx.TensorProto.INT32),
                helper.make_node('Gather', [store(dst + '_table', table), indices], [dst])]

    def channel_values(data, dims, logical):
        # Folded constants can already be expanded over the image. Look
        # at the values, not just the extents, before choosing a kernel.
        if (data == data.flat[0]).all():
            return data.reshape(-1)[:1], None
        rank = len(dims)
        if not rank or data.ndim > rank:
            return None, None
        aligned = data.reshape((1,) * (rank - data.ndim) + data.shape)
        varying = [ax for ax, a in enumerate(aligned.shape)
                   if a > 1 and not (aligned == np.take(aligned, [0], axis=ax)).all()]
        if len(varying) != 1:
            return None, None
        ax = varying[0]
        vals = np.moveaxis(aligned, ax, 0).reshape(aligned.shape[ax], -1)[:, 0]
        storage_axis = ax if logical else (0, 2, 3, 1)[ax]
        return vals, storage_axis

    def constant_binary(kind, source, k, vals, axis, reverse, index, limits):
        # A scalar map applies to every raw input code. Its arithmetic
        # and rounding must be independent of the preceding producer.
        x, src, _ = runtime[source]
        y, dst, _ = runtime[index]
        domain = np.arange(256, dtype='u1').view(BYTES[x.Type()])

        def table(v):
            if reverse:
                return binary_codes(kind, k, v, x, domain, y, limits)
            return binary_codes(kind, x, domain, k, v, y, limits)

        if len(vals) == 1:
            lookup(index, source, table(vals[0]))
            return
        annotated.update((source, index))
        ends = [0, *(np.flatnonzero(vals[1:] != vals[:-1]) + 1), len(vals)]
        parts = []
        for a, b in zip(ends, ends[1:]):
            part = f'{dst}_part{a}'
            bounds = [store(part + name, np.array([value], 'i8'))
                      for name, value in (('_start', a), ('_end', b), ('_axis', axis))]
            nodes.append(helper.make_node('Slice', [src, *bounds], [part + '_slice']))
            nodes.extend(table_nodes(part + '_slice', part, table(vals[a])))
            parts.append(part)
        nodes.append(helper.make_node('Concat', parts, [dst], axis=axis))

    def control_tensor(j):
        if not 0 <= j < g.TensorsLength():
            raise ValueError('invalid tensor index')
        dtype = g.Tensors(j).Type()
        if dtype not in (tf.TensorType.INT32, tf.TensorType.INT64):
            raise ValueError(f'expected an INT32 or INT64 control tensor at {j}')
        t = dense(model, j, dtype, scalar=True)
        if j in folded:
            return folded[j].astype('i8')
        buf = model.Buffers(t.Buffer())
        if not buf.DataLength():
            raise ValueError('expected an inline constant')
        return buf.DataAsNumpy().view(PLAIN[dtype]).reshape(shape(t)).astype('i8')

    def byte_tensor(i, *, scalar=False, batch_one=False):
        if not 0 <= i < g.TensorsLength() or g.Tensors(i).Type() not in BYTES:
            raise ValueError(f'expected an INT8 or UINT8 tensor at {i}')
        return dense(model, i, g.Tensors(i).Type(), scalar=scalar, batch_one=batch_one)

    def runtime_value(i, name, *, rgb=False, boundary=False):
        t = byte_tensor(i, scalar=boundary, batch_one=True)
        dims = shape(t)
        if model.Buffers(t.Buffer()).DataLength():
            raise ValueError('expected a runtime tensor')
        if not rgb and boundary and (len(dims) != 4 or dims[0] != 1):
            rows.add(i)
        if i not in rows:
            if len(dims) != 4 or dims[0] != 1:
                raise ValueError('expected a batch of one vector, sequence or image')
            if not rgb:
                dims = (1, dims[3], dims[1], dims[2])
        onnx_type = onnx.TensorProto.INT8 if t.Type() == tf.TensorType.INT8 else onnx.TensorProto.UINT8
        values.append(helper.make_tensor_value_info(name, onnx_type, dims))
        return t

    # Every runtime tensor has its own affine, including skip connections.
    runtime = {}
    raw, casts, tables, annotated = set(), {}, {}, set()

    def lookup(index, source, table):
        # Compose in raw byte order. Each incoming table already includes
        # that operation's quantization, including rounding and saturation.
        if source in tables:
            _, source, prior = tables[source]
            table = table[prior.view('u1')]
        tables[index] = len(nodes), source, table

    def publish():
        runtime[index] = y, output, yq
        if dst != output:
            # A private pre-clamp value has an ONNX name but no TFLite
            # index. Make its table composable with subsequent unary ops.
            runtime[dst] = y, dst, yq
            domain = np.arange(256, dtype='u1').view(code_type)
            lookup(index, dst, np.clip(domain, *limits).astype(code_type))

    # Keep controls (indices, axes, masks) in their declared types. A
    # reordering needs no arithmetic on quantized data. Widening exactly to FP32
    # gives it the same Gather, Split and broadcast paths as floating data.
    moves = (OP.RESHAPE, OP.GATHER, OP.GATHER_ND, OP.EMBEDDING_LOOKUP, OP.SLICE, OP.SPLIT, OP.SPLIT_V, OP.PACK,
             OP.UNPACK, OP.SQUEEZE, OP.EXPAND_DIMS, OP.FILL, OP.BROADCAST_TO, OP.SPACE_TO_DEPTH,
             OP.DEPTH_TO_SPACE, OP.SPACE_TO_BATCH_ND, OP.BATCH_TO_SPACE_ND, OP.PAD, OP.MIRROR_PAD, OP.PADV2,
             OP.SELECT, OP.SELECT_V2,
             OP.REDUCE_MAX, OP.REDUCE_MIN, OP.MINIMUM, OP.MAXIMUM, OP.TILE, OP.TOPK_V2,
             OP.REVERSE_SEQUENCE)
    decoded, nhwc = {}, {}
    private_casts = set()

    def row_view(j):
        if j not in nhwc:
            src = runtime[j][1]
            nhwc[j] = src if j in rows else src + '_rows'
            if j not in rows:
                nodes.append(helper.make_node('Transpose', [src], [nhwc[j]], perm=[0, 2, 3, 1]))
        return nhwc[j]

    def typed_affine(i, op, code, args, results):
        kind = code.BuiltinCode()
        q = {j: byte_tensor(j, scalar=True, batch_one=True) for j in (*args, *results)
             if j >= 0 and not unquantized(g.Tensors(j))}
        units = {(t.Type(), *affine(t)) for t in q.values()}
        if kind in moves and len(units) != 1:
            raise ValueError('a byte reorder must preserve scale, zero point and type')
        copy = kind in (OP.ARG_MAX, OP.ARG_MIN) or kind in moves
        accumulate = kind in (*BINARY, OP.BATCH_MATMUL, OP.MEAN, OP.SUM)
        if accumulate:
            data = args[:1] if kind in (OP.MEAN, OP.SUM) else args
            if (not all(j in q for j in (*data, *results)) or len(results) != 1
                    or len({q[j].Type() for j in q}) != 1):
                raise ValueError('expected byte inputs and output of the same type')
        compare = kind in COMPARISONS
        if compare and (not all(j in q for j in args) or len({t.Type() for t in q.values()}) != 1):
            raise ValueError('expected two affine comparison inputs of the same type')
        align = kind in (OP.ADD, OP.SUB)
        if align:
            unit = 2 * max(affine(q[j])[0] for j in args)
        representation = 'cmp' if compare else 'i32' if accumulate else 'wide' if copy else 'real'
        if align:
            representation = f'align{i}'  # The input unit depends on both operands.
        # Removing axes preserves planar order when C or both spatial
        # dimensions disappear. Otherwise retain the LiteRT row view.
        planar = False
        if (kind in (OP.MEAN, OP.SUM, OP.REDUCE_MAX, OP.REDUCE_MIN)
                and len(args) == 2 and len(results) == 1
                and args[0] in runtime and args[0] in q and results[0] in q
                and args[0] not in rows):
            if len(shape(q[results[0]])) == 4:
                planar = results[0] not in rows
            else:
                reduced = set(integers(args[1]) % 4)
                planar = 3 in reduced or {1, 2} <= reduced
        if planar:
            representation += '_planes'
        aliases = {}
        for j in args:
            if j not in q or j in aliases:
                continue
            key = (j, representation)
            if key not in decoded:
                scale, zero = affine(q[j])
                name = f'typed{j}_{representation}'
                if compare or align:
                    # Tabulate both integer rounding steps before broadcasting.
                    # Comparisons have eight fractional bits, sums have twenty.
                    domain = np.arange(256, dtype='u1').view(BYTES[q[j].Type()])
                    bits, gain = (20, scale / unit) if align else (8, scale)
                    table = fixed_mul((domain.astype('i8') - zero) << bits, gain).astype('i4')
                    if j in runtime:
                        nodes.extend(table_nodes(row_view(j), name, table))
                        annotated.add(j)
                    else:
                        constants[name] = table[codes(j, q[j]).view('u1')]
                elif j in runtime:
                    src = runtime[j][1] if planar else row_view(j)
                    params = runtime[j][2]
                    if accumulate:
                        wide = name + '_raw' if zero else name
                        nodes.append(helper.make_node('Cast', [src], [wide], to=onnx.TensorProto.INT32))
                        if zero:
                            bias = store(name + '_zp', np.int32(zero))
                            nodes.append(helper.make_node('Sub', [wide, bias], [name]))
                    elif copy:
                        nodes.append(helper.make_node('Cast', [src], [name], to=onnx.TensorProto.FLOAT))
                    else:
                        nodes.append(helper.make_node('DequantizeLinear', [src, *params], [name]))
                    if accumulate or copy:
                        annotated.add(j)
                else:
                    data = codes(j, q[j])
                    if accumulate:
                        data = data.astype('i4') - zero
                    else:
                        data = data.astype('f4') if copy else (data.astype('f4') - zero) * np.float32(scale)
                    constants[name] = data
                decoded[key] = name
            aliases[j] = decoded[key]

        for j in results:
            if j in runtime or j in folded or j in casts or j in plain:
                raise ValueError('expected a distinct result')
            if j in q:
                aliases[j] = f'typed{j}'
        activation = emit(i, op, code, aliases, accumulate=accumulate, planar=planar)
        for j in results:
            if j not in q:
                continue
            dst = names.get(j, f'byte{j}')
            t = runtime_value(j, dst, boundary=True)
            params = pair(dst, affine(t), t.Type())
            runtime[j] = t, dst, params
            row = dst
            if not planar:
                row = nhwc[j] = dst if j in rows else dst + '_nhwc'
            if accumulate:
                scale, zero = affine(t)
                x = q[args[0]]
                gain = affine(x)[0] / scale
                if align:
                    gain = unit / ((1 << 20) * scale)
                elif kind in (OP.MUL, OP.BATCH_MATMUL):
                    a, b = (affine(q[v])[0] for v in args)
                    gain = (np.float32(a) * np.float32(b) / np.float32(scale)
                            if kind == OP.MUL else a * b / scale)
                divisor = math.prod(shape(x)) // math.prod(shape(t)) if kind == OP.MEAN else 1
                limits = relu_limits(FUSED[activation], t) if activation else None
                requantize_i32(nodes, constants, aliases[j], row, gain, zero,
                               BYTES[t.Type()], divisor=divisor, limits=limits)
                annotated.add(j)
            elif copy:
                annotated.add(j)
                if kind in (OP.PAD, OP.PADV2, OP.MIRROR_PAD, OP.SLICE):
                    values.append(helper.make_tensor_value_info(aliases[j], onnx.TensorProto.FLOAT, shape(t)))
                dtype = helper.np_dtype_to_tensor_dtype(np.dtype(BYTES[t.Type()]))
                nodes.append(helper.make_node('Cast', [aliases[j]], [row], to=dtype))
                if not planar:
                    decoded[j, 'wide'] = aliases[j]
                    private_casts.add(j)
            else:
                quantize(aliases[j], params, row)
            if not planar and j not in rows:
                nodes.append(helper.make_node('Transpose', [row], [dst], perm=[0, 3, 1, 2]))

    # Wide affine tensors retain LiteRT order and feed integer operations
    # directly. Keep them separate from the unquantized tensor path.
    wide = {}

    def wide_value(j, name):
        t = dense(model, j, g.Tensors(j).Type(), scalar=True, batch_one=True)
        if (t.Type() not in (tf.TensorType.INT16, tf.TensorType.INT32)
                or model.Buffers(t.Buffer()).DataLength() or j in wide or j in plain):
            raise ValueError('expected a wide runtime integer tensor')
        dtype = helper.np_dtype_to_tensor_dtype(np.dtype(PLAIN[t.Type()]))
        values.append(helper.make_tensor_value_info(name, dtype, shape(t)))
        wide[j] = name
        return t

    def wide_quantize():
        options(op, tf.QuantizeOptions, i, optional=True)
        x, y = g.Tensors(source), g.Tensors(index)
        if (code.Version() not in (1, 2) or op.InputsLength() != 1 or op.OutputsLength() != 1
                or x.Type() != tf.TensorType.INT16 or shape(x) != shape(y)
                or index in runtime or index in plain or index in folded or index in casts):
            raise ValueError(f'invalid INT16 quantization at operator {i}')
        xs, xz = affine(x)
        ys, yz = affine(y)
        dst = byte_name(index, i)
        if y.Type() in BYTES:
            rows.add(index)
            runtime_value(index, dst, boundary=True)
            runtime[index] = y, dst, pair(dst, (ys, yz), y.Type())
            annotated.add(index)
        else:
            wide_value(index, dst)
        src = dst + '_i32'
        nodes.append(helper.make_node('Cast', [wide[source]], [src], to=onnx.TensorProto.INT32))
        if xz:
            nodes.append(helper.make_node('Sub', [src, store(dst + '_xz', np.int32(xz))], [dst + '_center']))
            src = dst + '_center'
        gain = xs / ys
        if y.Type() == tf.TensorType.INT32:
            # The Q31 multiply shifts centered codes in a signed word.
            _, shift = q31(gain)
            if max(32768 + xz, 32767 - xz) << max(shift, 0) > 0x7fffffff:
                raise ValueError('INT16 codes can overflow the INT32 multiplier input')
        requantize_i32(nodes, constants, src, dst, gain, yz, PLAIN[y.Type()])

    def integer_svdf():
        from recurrent import lite_svdf
        opts = options(op, tf.SVDFOptions, i, optional=False, state_slots=(4,))
        if (op.InputsLength() != 5 or op.OutputsLength() != 1 or code.Version() not in (3, 4)
                or opts.AsymmetricQuantizeInputs()
                or index in runtime or index in plain or index in folded or index in casts):
            raise ValueError(f'invalid integer SVDF at operator {i}')
        _, f, w, b, state = (int(k) for k in op.InputsAsNumpy())
        if not (0 <= state < g.TensorsLength()):
            raise ValueError('invalid integer SVDF state tensor')
        state_type = g.Tensors(state).Type()
        if state_type not in (tf.TensorType.INT16, tf.TensorType.INT8):
            raise ValueError('expected INT16 or INT8 SVDF state')
        x = runtime[source][0]
        feature = tensor(f, tf.TensorType.INT8)
        time = tensor(w, state_type)
        history = dense(model, state, state_type, batch_one=True, variable=True)
        dst = byte_name(index, i)
        y = runtime_value(index, dst, boundary=True)
        if (x.Type() != tf.TensorType.INT8 or y.Type() != tf.TensorType.INT8
                or len(shape(x)) != 2 or len(shape(time)) != 2 or opts.Rank() <= 0
                or shape(time)[0] % opts.Rank()
                or shape(history) != (shape(x)[0], math.prod(shape(time)))
                or shape(y) != (shape(x)[0], shape(time)[0] // opts.Rank())
                or model.Buffers(history.Buffer()).DataLength()
                or state in names or state in runtime or state in plain or state in wide or b < -1):
            raise ValueError('inconsistent integer SVDF shapes or state')
        xs, xz = affine(x)
        fs, fz = affine(feature)
        ts, tz = affine(time)
        ss, sz = affine(history)
        ys, yz = affine(y)
        # Integer SVDF saturates to the full code range. ReLU is equivalent
        # only when real zero is the minimum code. INT16 state is symmetric;
        # INT8 state may carry an asymmetric zero point (saturated after adding
        # sz rather than wrapping as in TFLM's pre-addition clamp).
        activation = opts.FusedActivationFunction()
        if (fz or tz or (state_type == tf.TensorType.INT16 and sz)
                or not (activation == ACT.NONE or activation == ACT.RELU and yz == -128)):
            raise ValueError('unsupported integer SVDF zero point or activation')
        bias = None
        if b >= 0:
            offset = tensor(b, tf.TensorType.INT32)
            bias = codes(b, offset)
            if not unquantized(offset):
                bs, bz = affine(offset)
                if bz or not math.isclose(bs, ss * ts, rel_tol=1e-5):
                    raise ValueError('inconsistent SVDF bias scale')
        gain1 = np.float32(xs) * np.float32(fs) / np.float32(ss)
        gain2 = np.float32(ss) * np.float32(ts) / np.float32(ys)
        state_dtype = np.int16 if state_type == tf.TensorType.INT16 else np.int8
        args = (row_view(source), codes(f, feature), codes(w, time), bias,
                states.get(state, f'state{state}_in'))
        states[state] = lite_svdf(nodes, store, args, dst, opts, shape(x)[1], shape(history)[1],
                                  quant=(constants, xz, gain1, sz, state_dtype, gain2, yz))
        runtime[index] = y, dst, pair(dst, (ys, yz), y.Type())
        annotated.update((source, index))

    # Walk consumers before producers. Spatial kernels require NHWC, but
    # a channel-moving transpose can make the public input planar already.
    # Keep unconnected rank-four ports on the usual NHWC convention.
    operations = list(operations)
    image_tensors, rows = set(), set()
    for i in reversed(operations):
        op = g.Operators(i)
        if (op.OpcodeIndex() >= model.OperatorCodesLength() or not op.InputsLength()
                or op.OutputsLength() != 1):
            continue
        kind = model.OperatorCodes(op.OpcodeIndex()).BuiltinCode()
        source, index = op.Inputs(0), op.Outputs(0)
        if kind in IMAGE or kind in (OP.RESIZE_NEAREST_NEIGHBOR, OP.RESIZE_BILINEAR):
            image_tensors.update((source, index))
            continue
        if index not in image_tensors and index not in rows:
            continue
        target = image_tensors if index in image_tensors else rows
        if kind == OP.TRANSPOSE and op.InputsLength() == 2:
            control = op.Inputs(1)
            if not 0 <= control < g.TensorsLength():
                continue
            ct = g.Tensors(control)
            if (ct.Type() not in (tf.TensorType.INT32, tf.TensorType.INT64)
                    or ct.Buffer() >= model.BuffersLength()
                    or not model.Buffers(ct.Buffer()).DataLength()):
                continue
            perm = constant(dense(model, control, ct.Type(), scalar=True))
            if perm.shape != (4,) or perm[0] != 0:
                continue
            if perm[3] != 3:
                if target is rows:
                    continue
                target = rows
        elif kind not in (OP.PAD, OP.QUANTIZE, OP.CAST, *UNARY, *BINARY, OP.CONCATENATION):
            continue
        count = op.InputsLength() if kind in (*BINARY, OP.CONCATENATION) else 1
        for k in range(count):
            j = op.Inputs(k)
            if 0 <= j < g.TensorsLength() and len(shape(g.Tensors(j))) == 4:
                target.add(j)
    rows.difference_update(image_tensors)

    for i, index in enumerate(inputs):
        name = f'x{i}' if i else 'x'
        if g.Tensors(index).Type() == tf.TensorType.INT16 and not unquantized(g.Tensors(index)):
            if keep_rgb:
                raise ValueError('--keep-rgb requires RGB byte inputs')
            affine(wide_value(index, name))
            continue
        if not byte_ports and unquantized(g.Tensors(index)):
            t = g.Tensors(index)
            if keep_rgb and (t.Type() != tf.TensorType.UINT8 or len(shape(t)) != 4 or shape(t)[3] != 3):
                raise ValueError('--keep-rgb requires RGB byte inputs')
            define(index)
            values.append(plain[index])
            continue
        if keep_rgb and index in rows:
            raise ValueError('--keep-rgb requires NHWC RGB byte inputs')
        t = runtime_value(index, name, rgb=keep_rgb, boundary=True)
        if index in runtime:
            raise ValueError('expected distinct inputs')
        if keep_rgb:
            if shape(t)[3] != 3:
                raise ValueError('expected an RGB input')
            # Represent the source tensor exactly in ONNX. The sequence
            # compiler folds this transpose into the first convolution.
            nodes.append(helper.make_node('Transpose', [name], [name + '_planes'], perm=[0, 3, 1, 2]))
            name += '_planes'
        if t.Type() == tf.TensorType.UINT8 and unquantized(t):
            raw.add(index)
        runtime[index] = t, name, pair(name, (1, 0) if index in raw else affine(t), t.Type())
    for i in operations:
        op = g.Operators(i)
        if op.OpcodeIndex() >= model.OperatorCodesLength():
            raise ValueError('invalid opcode index')
        code = model.OperatorCodes(op.OpcodeIndex())
        kind = code.BuiltinCode()
        if not op.InputsLength() or not op.OutputsLength() or not 0 <= op.Outputs(0) < g.TensorsLength():
            raise ValueError(f'invalid operands at operator {i}')
        source, index = op.Inputs(0), op.Outputs(0)
        if kind == OP.DENSIFY:
            options(op, tf.DensifyOptions, i, optional=True)
            if (code.Version() != 1 or op.InputsLength() != 1 or op.OutputsLength() != 1
                    or source in inputs or source in runtime or source in plain
                    or source in folded or source in casts
                    or index in inputs or index in runtime or index in plain
                    or index in folded or index in casts or typed_name(index) in constants):
                raise ValueError(f'invalid Densify operands at operator {i}')
            arr = densify_tensor(model, source, index)
            folded[index] = arr
            if unquantized(g.Tensors(index)):
                if index in names:
                    define(index)
                    y = plain[index].name
                    constants[y + '_dense'] = arr
                    nodes.append(helper.make_node('Identity', [y + '_dense'], [y]))
                else:
                    constants[typed_name(index)] = arr
            elif index in names:
                dst = names[index]
                y = runtime_value(index, dst, boundary=True)
                params = pair(dst, affine(y), y.Type())
                runtime[index] = y, dst, params
                annotated.add(index)
                data = arr if index in rows else arr.transpose(0, 3, 1, 2)
                nodes.append(helper.make_node('Identity', [store(dst + '_dense', data)], [dst]))
            continue
        if kind == OP.QUANTIZE and source in wide:
            wide_quantize()
            continue
        if kind == OP.SOFTMAX and g.Tensors(index).Type() == tf.TensorType.INT16:
            opts = options(op, tf.SoftmaxOptions, i, optional=False)
            dst = byte_name(index, i)
            y = wide_value(index, dst)
            ys, yz = affine(y)
            if (not int8_rounding or code.Version() not in (2, 3) or opts.Beta() != 1
                    or op.InputsLength() != 1 or op.OutputsLength() != 1 or source not in runtime
                    or runtime[source][0].Type() != tf.TensorType.INT8 or shape(runtime[source][0]) != shape(y)
                    or not shape(y) or yz != -32768 or ys not in (np.float32(1/65535), 1/65536)):
                raise ValueError('expected signed Q31 Softmax with INT16 probability codes')
            logits, scores = dst + '_logits', dst + '_scores'
            nodes.extend([helper.make_node('DequantizeLinear', [row_view(source), *runtime[source][2]], [logits]),
                          helper.make_node('Softmax', [logits], [scores], axis=-1),
                          helper.make_node('QuantizeLinear', [scores, store(dst + '_s', np.float32(ys)),
                                                              store(dst + '_z', np.int16(yz))], [dst])])
            nodes[-2].metadata_props.add(key='sunstone.rounding', value='q31')
            continue
        if kind == OP.SVDF and source in runtime and source not in raw:
            integer_svdf()
            continue
        encode = kind == OP.QUANTIZE and source in plain
        decode = kind == OP.DEQUANTIZE and source in runtime
        if encode or decode:
            cls = tf.QuantizeOptions if encode else tf.DequantizeOptions
            options(op, cls, i, optional=True)
            if (code.Version() not in (1, 2) or op.InputsLength() != 1 or op.OutputsLength() != 1
                    or index in runtime or index in folded or index in casts or source in raw
                    or (encode and any(d.HasField('dim_param')
                                       for d in plain[source].type.tensor_type.shape.dim))):
                raise ValueError(f'invalid affine conversion at operator {i}')
            a, b = g.Tensors(source), g.Tensors(index)
            if shape(a) != shape(b) or (a if encode else b).Type() != tf.TensorType.FLOAT32:
                raise ValueError('expected a shape-preserving FLOAT32 conversion')
            # Float images stay NHWC. Move bytes on both sides of a planar
            # region so a transpose never needs a second float image.
            if encode:
                dst = byte_name(index, i)
                y = runtime_value(index, dst, boundary=True)
                params = pair(dst, affine(y), y.Type())
                runtime[index] = y, dst, params
                if source in casts:
                    # Mixed graphs expose raw inputs in LiteRT order. Put
                    # the byte view in the result layout before composing
                    # lookups. Other readers keep the original float Cast.
                    j = casts[source]
                    name = plain[j].name
                    src = name if index in rows else name + '_planes'
                    if src not in runtime:
                        if src != name:
                            nodes.append(helper.make_node('Transpose', [name], [src], perm=[0, 3, 1, 2]))
                        runtime[src] = g.Tensors(j), src, pair(src, (1, 0), tf.TensorType.UINT8)
                    lookup(index, src, quantize_bytes(y))
                    continue
                annotated.add(index)
                result = nhwc[index] = dst if index in rows else dst + '_nhwc'
                quantize(plain[source].name, params, result)
                if index not in rows:
                    nodes.append(helper.make_node('Transpose', [result], [dst], perm=[0, 3, 1, 2]))
            else:
                define(index)
                annotated.add(source)
                src, params = row_view(source), runtime[source][2]
                dst = plain[index].name
                nodes.append(helper.make_node('DequantizeLinear', [src, *params], [dst]))
            continue
        # Use a dedicated image operation where it applies. Other affine
        # operators share their typed translation, including mixed outputs.
        live_pad = (kind == OP.PAD and op.InputsLength() == 2
                    and 0 <= op.Inputs(1) < g.TensorsLength()
                    and op.Inputs(1) not in folded
                    and not model.Buffers(g.Tensors(op.Inputs(1)).Buffer()).DataLength())
        if kind in FLOAT_OPS and (kind not in OPTIONS or kind == OP.RESHAPE and op.InputsLength() == 1 or live_pad):
            args, results = list(op.InputsAsNumpy()), list(op.OutputsAsNumpy())
            if any(not -1 <= j < g.TensorsLength() for j in args) or any(
                    not 0 <= j < g.TensorsLength() for j in results):
                raise ValueError(f'invalid tensor at operator {i}')
            if any(j >= 0 and not unquantized(g.Tensors(j)) for j in (*args, *results)):
                typed_affine(i, op, code, args, results)
                continue
        if unquantized(g.Tensors(index)) and not (kind == OP.CAST and source in raw):
            emit(i, op, code)
            if (kind == OP.CAST and source in plain and g.Tensors(source).Type() == tf.TensorType.UINT8
                    and shape(g.Tensors(source)) and shape(g.Tensors(source)) == shape(g.Tensors(index))):
                casts[index] = source
            continue
        if kind not in OPTIONS:
            raise ValueError(f'unsupported builtin or version at operator {i}')
        cls, count = OPTIONS[kind]
        if count is not None and op.InputsLength() != count:
            raise ValueError(f'invalid input count at operator {i}')
        binary = kind in BINARY or kind == OP.PRELU
        # Only data operands participate in layout and affine checks.
        if binary or kind == OP.CONCATENATION:
            args = list(op.InputsAsNumpy())
        else:
            args = [op.Inputs(1 if kind == OP.SCATTER_ND else 0)]
        if raw.intersection(args) and kind != OP.CAST:
            raise ValueError('expected CAST of unquantized input bytes')
        cast = kind == OP.QUANTIZE and args[0] in casts
        if cast:
            args = [casts[args[0]]]
        sources = [j for j in args if j in runtime]
        if kind == OP.PRELU and sources != [args[0]]:
            raise ValueError('expected PReLU with constant slope')
        if len(sources) != len(args) and not (binary or kind in (OP.SCATTER_ND, OP.CONCATENATION)):
            raise ValueError(f'expected a computed input at operator {i}')
        if kind == OP.CONCATENATION and not sources:
            raise ValueError(f'expected at least one computed Concat input at operator {i}')
        if sources:
            x, src, xq = runtime[sources[0]]
        else:
            x = byte_tensor(args[0], scalar=binary)
        signed = x.Type() == tf.TensorType.INT8
        code_type = BYTES[x.Type()]
        lowest = np.iinfo(code_type).min
        version = 1
        if kind == OP.RESIZE_BILINEAR:
            version = 3  # Half-pixel centers on byte input.
        elif kind in (OP.RELU, OP.GELU):
            version = 2  # Both byte types.
        elif signed and kind not in (OP.RESHAPE, OP.HARD_SWISH, OP.SCATTER_ND, OP.ELU,
                                     OP.PRELU, OP.RELU_0_TO_1, OP.RELU_N1_TO_1, OP.REVERSE_V2):
            version = {OP.CONV_2D: 3, OP.DEPTHWISE_CONV_2D: 3, OP.FULLY_CONNECTED: 4}.get(kind, 2)
        versions = (1, version) if kind in (OP.QUANTIZE, OP.LEAKY_RELU) else (version,)
        if kind in (OP.CONV_2D, OP.DEPTHWISE_CONV_2D, OP.STRIDED_SLICE, OP.FULLY_CONNECTED):
            versions += EXTRA_VERSIONS[kind]
        if kind == OP.SUB:
            versions += (3,)  # Broadcast across more than four dimensions.
        if code.Version() not in versions:
            raise ValueError(f'unsupported builtin or version at operator {i}')
        if op.OutputsLength() != 1 or op.Outputs(0) in runtime or op.Outputs(0) in folded or op.Outputs(0) in casts:
            raise ValueError(f'expected a distinct result at operator {i}')
        opts = options(op, cls, i, optional=kind in (
            OP.CAST, OP.RESHAPE, OP.QUANTIZE, OP.ABS, OP.EXP, OP.HARD_SWISH, OP.TRANSPOSE, OP.REVERSE_V2))
        if kind == OP.CAST:
            t = dense(model, index, tf.TensorType.FLOAT32, batch_one=True)
            if (sources[0] not in raw or shape(t) != shape(x) or model.Buffers(t.Buffer()).DataLength()
                    or opts and (opts.InDataType() != x.Type() or opts.OutDataType() != t.Type())):
                raise ValueError('expected raw UINT8 input cast to float32')
            casts[index] = sources[0]
            continue
        dst = byte_name(index, i)
        logical = bool(sources) and sources[0] in rows
        if binary and sources:
            # Equal images, channel gates and scalar tables have compact byte
            # kernels. Use integer tensor arithmetic for all other broadcasts.
            dims = [shape(byte_tensor(j, scalar=True, batch_one=True)) for j in args]
            out = shape(g.Tensors(index))
            if np.broadcast_shapes(*dims) != out:
                raise ValueError('invalid binary output shape')
            if len(sources) == 1:
                j = args[1] if sources[0] == args[0] else args[0]
                k = dense(model, j, x.Type(), scalar=True)
                vals, val_axis = channel_values(codes(j, k), out, logical)
                general = shape(x) != out or vals is None
                if general and kind == OP.PRELU:
                    raise ValueError('expected a scalar or channel slope')
            else:
                gate = (kind == OP.MUL and len(out) == 4 and not logical and
                        out in dims and (1, 1, 1, out[-1]) in dims)
                general = (kind == OP.SUB and sources[0] != sources[1] or
                           dims[0] != dims[1] and not gate or (sources[1] in rows) != logical)
            if general:
                typed_affine(i, op, code, args, [index])
                continue
        mixed_concat = kind == OP.CONCATENATION and any((j in rows) != logical for j in sources)
        if mixed_concat:
            if (index in image_tensors
                    and all(len(shape(runtime[j][0])) == 4 and shape(runtime[j][0])[0] == 1 for j in sources)):
                logical = False
            else:
                logical = True
        elif logical and (kind in IMAGE or kind in (OP.RESIZE_NEAREST_NEIGHBOR, OP.RESIZE_BILINEAR)
                          or kind == OP.PAD and index in image_tensors):
            if len(shape(x)) != 4 or shape(x)[0] != 1:
                raise ValueError('expected a single image after reshape')
            nodes.append(helper.make_node('Transpose', [src], [dst + '_planes'], perm=[0, 3, 1, 2]))
            src = dst + '_planes'
            logical = False
        elif (any((j in rows) != logical for j in sources)
                or logical and not binary and kind not in UNARY and kind not in (
                    OP.RESHAPE, OP.CONCATENATION, OP.QUANTIZE, OP.SOFTMAX, OP.FULLY_CONNECTED,
                    OP.SCATTER_ND, OP.STRIDED_SLICE, OP.REVERSE_V2, OP.TRANSPOSE, OP.PAD)):
            raise ValueError('incompatible image and reshaped tensor layouts')
        plan = None
        if kind in (OP.STRIDED_SLICE, OP.REVERSE_V2):
            controls = [control_tensor(j) for j in op.InputsAsNumpy()[1:]]
            after_dims = shape(byte_tensor(index, scalar=kind == OP.STRIDED_SLICE, batch_one=True))
            plan = slice_plan(kind, shape(x), after_dims, controls, opts)
            if plan[1] != after_dims:
                rows.add(index)
        if kind == OP.TRANSPOSE:
            if index not in image_tensors:
                rows.add(index)
        elif logical or kind in (OP.RESHAPE, OP.FULLY_CONNECTED, OP.SOFTMAX):
            rows.add(index)
        if sources:
            y = runtime_value(index, dst, boundary=kind == OP.STRIDED_SLICE)
        else:
            y = dense(model, index, x.Type(), scalar=binary)
            if model.Buffers(y.Buffer()).DataLength():
                raise ValueError('expected an output without inline data')
        before, after = shape(x), shape(y)
        # Map a TFLite axis to the ONNX tensor's storage order.
        layout = range(len(before)) if logical else (0, 2, 3, 1)
        if kind != OP.QUANTIZE and any(runtime[j][0].Type() != y.Type() for j in sources):
            raise ValueError('only Quantize may change the image code type')
        unchanged = kind in (OP.PAD, OP.RESHAPE, OP.MAX_POOL_2D, OP.RESIZE_BILINEAR,
                             OP.RESIZE_NEAREST_NEIGHBOR, OP.SCATTER_ND, OP.STRIDED_SLICE, OP.REVERSE_V2, OP.TRANSPOSE)
        if unchanged and affine(x) != affine(y):
            raise ValueError('expected a code-preserving image operation')
        if sources:
            reuse = unchanged or kind == OP.CONCATENATION and affine(x) == affine(y)
            yq = xq if reuse else pair(dst, affine(y), y.Type())
        output = dst
        limits = lowest, lowest + 255
        if kind in BINARY or kind in IMAGE or kind in (OP.FULLY_CONNECTED, OP.CONCATENATION):
            activation = opts.FusedActivationFunction()
            if activation != ACT.NONE:
                if activation not in FUSED:
                    raise ValueError('unsupported fused activation')
                limits = relu_limits(FUSED[activation], y)
                # Scalar and channel constants fold the clamp into their
                # own tables. Byte saturation already handles full ranges.
                if limits != (lowest, lowest + 255) and not (binary and len(sources) < 2):
                    dst += '_unclamped'
        # TFLite flattens NHWC storage and normalizes contiguous rows.
        flatten = kind in (OP.RESHAPE, OP.FULLY_CONNECTED) and before[1:3] != (1, 1)
        if not logical and (kind == OP.SOFTMAX or flatten):
            nodes.append(helper.make_node('Transpose', [src], [dst + '_nhwc'], perm=[0, 2, 3, 1]))
            src = dst + '_nhwc'
        if kind == OP.CONCATENATION:
            axis = opts.Axis()
            if not -len(before) <= axis < len(before):
                raise ValueError('expected equal-rank concatenation with a valid axis')
            axis = layout[axis]
            parts = []
            for k_idx, j in enumerate(args):
                if j in runtime:
                    t, part_name, q = runtime[j]
                    if len(shape(t)) != len(before):
                        raise ValueError('expected equal-rank concatenation')
                    if logical and j not in rows:
                        part_name = row_view(j)
                    elif not logical and j in rows:
                        planed = f'{dst}_planes{k_idx}'
                        nodes.append(helper.make_node('Transpose', [part_name], [planed], perm=[0, 3, 1, 2]))
                        part_name = planed
                else:
                    t = byte_tensor(j)
                    if len(shape(t)) != len(before) or t.Type() != y.Type():
                        raise ValueError('expected equal-rank concatenation of matching byte type')
                    arr = codes(j, t)
                    if not logical:
                        arr = arr.transpose(0, 3, 1, 2)
                    part_name = store(f'{dst}_const{k_idx}', arr)
                    q = pair(part_name, affine(t), t.Type())
                parts.append((t, part_name, q))
            # Each input reaches the output scale before its bytes are copied.
            concat_in = [name if affine(t) == affine(y) else requantize(name, q, f'{dst}_part{j}', yq)
                         for j, (t, name, q) in enumerate(parts)]
            nodes.append(helper.make_node('Concat', concat_in, [dst], axis=axis))
        elif kind == OP.QUANTIZE:
            if before != after:
                raise ValueError('expected equal requantization shapes')
            if cast:
                lookup(index, sources[0], quantize_bytes(y))
            elif int8_rounding and y.Type() == x.Type():
                # QUANTIZE computes the scale ratio in binary64 before Q31 conversion.
                (xs, xz), (ys, yz) = affine(x), affine(y)
                v = np.arange(256, dtype='u1').view(code_type).astype('i8') - xz
                table = np.clip(fixed_mul(v, xs / ys) + yz, lowest, lowest+255).astype(code_type)
                lookup(index, sources[0], table)
            else:
                requantize(src, xq, dst, yq)
        elif kind == OP.TRANSPOSE:
            perm = control_tensor(op.Inputs(1))
            if (perm.shape != (len(before),) or sorted(perm) != list(range(len(before)))
                    or tuple(before[a] for a in perm) != after):
                raise ValueError('expected a constant permutation matching the output')
            # Compose input storage layout, TFLite permutation and output storage layout.
            # Keep an explicit stage only when mapping a graph input directly to an output.
            out_inv = tuple(range(len(after))) if index in rows else (0, 3, 1, 2)
            order = [layout[perm[k]] for k in out_inv]
            if order == list(range(len(before))) and not (op.Inputs(0) in inputs and index in names):
                nodes.append(helper.make_node('Identity', [src], [dst]))
            else:
                nodes.append(helper.make_node('Transpose', [src], [dst], perm=order))
        elif kind in (OP.STRIDED_SLICE, OP.REVERSE_V2):
            emit_slice(src, dst, after, layout, plan, nodes, store, logical=logical)
        elif kind in (OP.RESIZE_NEAREST_NEIGHBOR, OP.RESIZE_BILINEAR):
            size = control_tensor(op.Inputs(1))
            linear = kind == OP.RESIZE_BILINEAR
            if (size.shape != (2,) or tuple(size) != after[1:3] or before[::3] != after[::3]
                    or opts.AlignCorners() or opts.HalfPixelCenters() != linear):
                raise ValueError('expected asymmetric nearest or half-pixel bilinear resize')
            sizes = store(dst + '_size', size.astype('i8'))
            if linear:
                if after[1:3] != tuple(2*n for n in before[1:3]):
                    raise ValueError('expected twofold bilinear upsampling')
                # Half-pixel weights are exact quarters here. TFLite rounds
                # raw codes away from zero on ties, while Cast truncates.
                f, r, sign, bias, v = (dst + k for k in ('_f', '_r', '_sign', '_bias', '_v'))
                half = store(dst + '_half', np.float32(.5))
                dtype = onnx.TensorProto.INT8 if signed else onnx.TensorProto.UINT8
                nodes.extend([helper.make_node('Cast', [src], [f], to=onnx.TensorProto.FLOAT),
                              helper.make_node('Resize', [f, '', '', sizes], [r], axes=[2, 3],
                                               mode='linear', coordinate_transformation_mode='half_pixel'),
                              helper.make_node('Sign', [r], [sign]),
                              helper.make_node('Mul', [sign, half], [bias]),
                              helper.make_node('Add', [r, bias], [v]),
                              helper.make_node('Cast', [v], [dst], to=dtype)])
                annotated.update((sources[0], index))
            else:
                nodes.append(helper.make_node('Resize', [src, '', '', sizes], [dst], axes=[2, 3],
                                              mode='nearest', coordinate_transformation_mode='asymmetric',
                                              nearest_mode='floor'))
        elif kind == OP.PAD:
            pads = control_tensor(op.Inputs(1))
            if (pads.shape != (len(before), 2) or (pads < 0).any()
                    or tuple(pads.sum(axis=1) + before) != after
                    or (not logical and len(before) != 4)):
                raise ValueError('expected static image padding')
            # TFLite pads with real zero, represented by the input zero point.
            order = list(range(len(before))) if logical else [0, 3, 1, 2]
            widths = pads[order].T.flatten().astype('i8')
            nodes.append(helper.make_node('Pad', [src, store(dst + '_pads', widths), xq[1]], [dst]))
        elif kind == OP.SCATTER_ND:
            indices, dims = [control_tensor(op.Inputs(j)) for j in (0, 2)]
            if dims.shape != (len(after),) or tuple(dims) != after:
                raise ValueError('expected a constant scatter output shape')
            axis, start, end = scatter_span(indices, before, after)
            # ScatterND initializes untouched bytes to raw zero, even
            # when the zero point for the tensor is nonzero.
            if not sources:
                pads = [(0, 0)] * 4
                pads[axis] = (start, end)
                folded[index] = np.pad(codes(args[0], x), pads)
                continue
            if layout[axis] != 1:
                raise ValueError('expected a scatter into consecutive image channels')
            widths = np.array([0, start, 0, 0, 0, end, 0, 0], 'i8')
            nodes.append(helper.make_node('Pad', [src, store(dst + '_pads', widths)], [dst]))
        elif binary:
            if not sources:
                other = dense(model, args[1], x.Type(), scalar=True)
                if np.broadcast_shapes(before, shape(other)) != after:
                    raise ValueError('expected broadcastable constants')
                folded[index] = binary_codes(kind, x, codes(args[0], x), other, codes(args[1], other), y, limits)
                continue
            if len(sources) == 2 and sources[0] == sources[1]:
                domain = np.arange(256, dtype='u1').view(code_type)
                runtime[index] = y, output, yq
                lookup(index, sources[0], binary_codes(kind, x, domain, x, domain, y, limits))
                continue
            if len(sources) == 1:
                reverse = args[0] != sources[0]
                runtime[index] = y, dst, yq
                constant_binary(kind, sources[0], k, vals, val_axis, reverse, index, limits)
                continue
            else:
                if kind == OP.SUB:
                    raise ValueError('expected Add or Mul on two byte tensors')
                if before != after:
                    sources.reverse()
                    x, src, xq = runtime[sources[0]]
                skip, other, oq = runtime[sources[1]]
                gate = tuple(d if a == 1 else 1 for d, a in zip(after, layout))
                if shape(x) != after or (shape(skip) != after and
                        (len(after) != 4 or logical or kind != OP.MUL or shape(skip) != gate)):
                    raise ValueError('expected equal images or one multiplier per channel')
                left, right, total = dst + '_left', dst + '_right', dst + '_result'
                join = helper.make_node('Add' if kind == OP.ADD else 'Mul', [left, right], [total])
                if int8_rounding:
                    join.metadata_props.add(key='sunstone.rounding', value='q31')
                nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], [left]),
                              helper.make_node('DequantizeLinear', [other, *oq], [right]),
                              join, helper.make_node('QuantizeLinear', [total, *yq], [dst])])
        elif kind == OP.RESHAPE:
            dims = control_tensor(op.Inputs(1))
            check_reshape(before, after, dims)
            if not logical and before[1:3] == (1, 1) and after == (1, before[-1]):
                nodes.append(helper.make_node('Flatten', [src], [dst], axis=1))
            else:
                target = store(dst + '_shape', np.asarray(after, dtype='i8'))
                nodes.append(helper.make_node('Reshape', [src, target], [dst]))
        elif kind in UNARY:
            if before != after:
                raise ValueError('expected an activation with unchanged shape')
            try:
                with np.errstate(over='raise', invalid='raise', divide='raise'):
                    lookup(index, sources[0], unary_codes(kind, x, y, opts))
            except FloatingPointError as exc:
                raise ValueError('invalid activation scale or range') from exc
        elif kind == OP.SOFTMAX:
            if before != after or opts.Beta() != 1 or affine(y) != (1/256, lowest):
                raise ValueError('expected unit-temperature Softmax with probability codes')
            logits, scores = dst + '_logits', dst + '_scores'
            nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], [logits]),
                          helper.make_node('Softmax', [logits], [scores], axis=-1),
                          helper.make_node('QuantizeLinear', [scores, *yq], [dst])])
            if int8_rounding:
                nodes[-2].metadata_props.add(key='sunstone.rounding', value='q31')
        else:
            projection = kind == OP.FULLY_CONNECTED
            fc_rows = 1
            if projection:
                if (op.InputsLength() not in (2, 3)
                        or opts.WeightsFormat() != tf.FullyConnectedOptionsWeightsFormat.DEFAULT
                        or opts.AsymmetricQuantizeInputs() or opts.QuantizedBiasType()):
                    raise ValueError('expected a dense projection with standard weights')
                w_shape = shape(tensor(op.Inputs(1), x.Type()))
                if len(w_shape) != 2 or math.prod(before) % w_shape[1]:
                    raise ValueError('inconsistent dense projection weight shape')
                out_ch, channels = w_shape
                fc_rows = math.prod(before) // channels
                if ((opts.KeepNumDims() and (before[-1] != channels or after != (*before[:-1], out_ch)))
                        or (not opts.KeepNumDims() and after != (fc_rows, out_ch))):
                    raise ValueError('expected a supported dense projection shape')
                # Each row dot product is a 1x1 convolution pixel with
                # one input channel per feature in TFLite storage order.
                if fc_rows == 1:
                    target = store(dst + '_shape', np.array([1, channels, 1, 1], 'i8'))
                    nodes.append(helper.make_node('Reshape', [src, target], [dst + '_features']))
                    src = dst + '_features'
                else:
                    target = store(dst + '_shape', np.array([1, fc_rows, 1, channels], 'i8'))
                    nodes.append(helper.make_node('Reshape', [src, target], [dst + '_rows']))
                    nodes.append(helper.make_node('Transpose', [dst + '_rows'], [dst + '_features'], perm=[0, 3, 1, 2]))
                    src = dst + '_features'
                strides, pad = [1, 1], tf.Padding.VALID
                axes = (0, 1)
            else:
                strides, pad = [opts.StrideH(), opts.StrideW()], opts.Padding()
                if (len(before) != 4 or len(after) != 4 or min(strides) <= 0
                        or (kind == OP.MAX_POOL_2D and max(strides) > 2)
                        or pad not in (tf.Padding.SAME, tf.Padding.VALID)):
                    raise ValueError('expected supported image geometry')
                _, h, w, channels = before
                axes = (0, 3, 1, 2) if kind == OP.CONV_2D else (3, 0, 1, 2)
            padding = dict(auto_pad='SAME_UPPER' if pad == tf.Padding.SAME else 'VALID')
            if kind == OP.MAX_POOL_2D:
                k = opts.FilterHeight()
                if k not in (2, 3) or k != opts.FilterWidth():
                    raise ValueError('expected a square 2 or 3 pixel max pool')
                nodes.append(helper.make_node('MaxPool', [src], [dst], kernel_shape=[k]*2,
                                              strides=strides, **padding))
                publish()
                continue
            group = channels if kind in (OP.DEPTHWISE_CONV_2D, OP.AVERAGE_POOL_2D) else 1
            if kind == OP.AVERAGE_POOL_2D:
                if ((pad == tf.Padding.SAME and (strides[0] < h or strides[1] < w))
                        or after != (1, 1, 1, channels) or (opts.FilterHeight(), opts.FilterWidth()) != (h, w)):
                    raise ValueError('expected a global mean')
                if int8_rounding and affine(x) != affine(y):
                    raise ValueError('integer average requires equal affines')
                if int8_rounding or h != w or h > 7 or channels >= 1 << 14 or affine(x) != affine(y):
                    real, mean = dst + '_real', dst + '_mean'
                    pool = helper.make_node('GlobalAveragePool', [real], [mean])
                    if int8_rounding:
                        pool.metadata_props.add(key='sunstone.rounding', value='away')
                    nodes.extend([helper.make_node('DequantizeLinear', [src, *xq], [real]), pool,
                                  helper.make_node('QuantizeLinear', [mean, *yq], [dst])])
                    publish()
                    continue
                # An even window fits the next odd kernel with zero trailing taps.
                k = h | 1
                tap = 1 if signed else 255
                weights = np.zeros((channels, 1, k, k), code_type)
                weights[:, :, :h, :w] = tap
                wparams = (1 / (h*w*tap), 0)
                padding = dict(auto_pad='VALID') if k == h else dict(pads=[0, 0, k-h, k-w])
                bias = np.zeros(channels, 'i4')
                strides = [1, 1]  # A full valid window has only one origin.
            else:
                kernel = tensor(op.Inputs(1), x.Type())
                has_bias = not projection or (op.InputsLength() == 3 and op.Inputs(2) >= 0)
                if not projection and (opts.DilationHFactor(), opts.DilationWFactor()) != (1, 1):
                    padding['dilations'] = [opts.DilationHFactor(), opts.DilationWFactor()]
                weights = codes(op.Inputs(1), kernel).transpose(axes)
                if projection:
                    weights = weights[:, :, None, None]
                wparams = affine(kernel, axes[0] if signed else None)
                if signed and np.any(wparams[1]):
                    raise ValueError('expected zero-centered INT8 weights')
                if has_bias:
                    offset = tensor(op.Inputs(2), tf.TensorType.INT32)
                    bias = codes(op.Inputs(2), offset)
                    bs, bz = affine(offset, 0 if signed else None, bias_axis=axes[0] if signed else None)
                    if np.any(bz) or np.shape(bs) != np.shape(wparams[0]):
                        raise ValueError('expected symmetric bias quantization matching the filters')
                    # INT8 kernels add raw bias codes before scaling by xs * ws / ys.
                    # A shared bias can have scale metadata from a different layer.
                    # UINT8 checks the product, allowing for binary32 rounding.
                    if not signed and not np.isclose(bs, affine(x)[0] * wparams[0], rtol=3 * 2**-24, atol=0):
                        raise ValueError('expected int32 bias in accumulator units')
                else:
                    bias = np.zeros(weights.shape[0], 'i4')
            # Keep both spatial extents and strides. The ONNX compiler
            # checks which filter geometries the device can execute.
            outputs, planes, _, _ = weights.shape
            if kind == OP.CONV_2D:
                group = channels // planes
            if (channels != group * planes or outputs % group
                    or (kind == OP.DEPTHWISE_CONV_2D and outputs != channels * opts.DepthMultiplier())
                    or outputs != after[-1] or bias.shape != (outputs,)):
                raise ValueError('unsupported image kernel or bias shape')
            args = [src, *xq, store(dst + '_w', weights), *pair(dst + '_w', wparams, x.Type()),
                    *yq, store(dst + '_b', bias)]
            result = dst + '_codes' if projection else dst
            conv = helper.make_node('QLinearConv', args, [result], group=group, strides=strides, **padding)
            if int8_rounding:
                conv.metadata_props.add(key='sunstone.rounding', value='q31')
            nodes.append(conv)
            if projection:
                if fc_rows == 1 and len(after) == 2:
                    nodes.append(helper.make_node('Flatten', [result], [dst], axis=1))
                else:
                    flat_src = result
                    if fc_rows > 1:
                        nodes.append(helper.make_node('Transpose', [result], [dst + '_out_nhwc'], perm=[0, 2, 3, 1]))
                        flat_src = dst + '_out_nhwc'
                    nodes.append(helper.make_node(
                        'Reshape', [flat_src, store(dst + '_out_shape', np.asarray(after, 'i8'))], [dst]))
        publish()
    if not runtime and keep_rgb:
        raise ValueError('--keep-rgb applies to quantized graphs')
    if names.keys() - runtime.keys() - plain.keys() - wide.keys():
        raise ValueError('missing output producer')
    info = {v.name: v for v in values[len(inputs):]}
    info.update((v.name, v) for j, v in plain.items() if j not in inputs)
    # Emit a lookup only for an observed intermediate or a table result
    # consumed outside its scalar chain. Insert backwards to keep positions valid.
    used = set(names.values()) | {v for node in nodes for v in node.input}
    unused = set()
    for index, (pos, source, table) in reversed(tables.items()):
        _, dst, params = runtime[index]
        if dst not in used:
            del info[dst]
            unused.update(params)
            continue
        src = runtime[source][1]
        used.add(src)
        annotated.update((source, index))
        nodes[pos:pos] = table_nodes(src, dst, table)
    # Consecutive exact moves share widened codes. Store bytes only
    # at an observable result or when a reader needs their affine.
    drop = {plain[j].name for j in casts.keys() & plain.keys() if plain[j].name not in used}
    if private_casts or drop:
        for name in drop:
            del info[name]
        # A planar view is the sole implicit reader of the NHWC bytes.
        readers = Counter(x for n in nodes for x in n.input)
        for j in private_casts:
            _, name, params = runtime[j]
            if name not in used:
                drop.add(name)
                if j not in rows and readers[nhwc[j]] == 1:
                    drop.add(nhwc[j])
                annotated.discard(j)
                del info[name]
                unused.update(params)
        nodes = [n for n in nodes if n.output[0] not in drop]
    # A private pre-clamp value shares the output's affine. Its
    # producer may still need it even when the clamp has no readers.
    unused.difference_update(used)
    for index in annotated.union(runtime.keys() & inputs):
        unused.difference_update(runtime[index][2])
    tensors = [t for t in tensors if t.name not in unused]
    results = [info.pop(name) for name in names.values()]
    tensors.extend(numpy_helper.from_array(v, k) for k, v in constants.items() if k in used)
    ports = values[:len(inputs)]
    for index, value in states.items():
        t = g.Tensors(index)
        dims = shape(t)
        dtype = helper.np_dtype_to_tensor_dtype(np.dtype(PLAIN[t.Type()]))
        if f'state{index}_in' in used:
            ports.append(helper.make_tensor_value_info(f'state{index}_in', dtype, dims))
        out = f'state{index}_out'
        nodes.append(helper.make_node('Identity', [value], [out]))
        results.append(helper.make_tensor_value_info(out, dtype, dims))
        if t.Type() in BYTES and not unquantized(t):
            runtime[index] = t, out, pair(out, affine(t), t.Type())
            annotated.add(index)
    graph = helper.make_graph(nodes, 'image' if runtime else 'tflite', ports, results, tensors,
                              value_info=info.values())
    # A graph may consist entirely of code-preserving operations. Its
    # inputs still have physical units even without a neighbouring QLinearConv.
    copies = ('MaxPool', 'Concat', 'Pad', 'Reshape', 'Flatten', 'Transpose', 'Resize', 'Slice', 'Identity')
    preserved = {x for n in nodes if n.op_type in copies for x in n.input}
    for index, (_, name, params) in runtime.items():
        if index in annotated or (index in inputs and name in preserved):
            annotation = graph.quantization_annotation.add(tensor_name=name)
            for key, value in zip(('SCALE_TENSOR', 'ZERO_POINT_TENSOR'), params):
                annotation.quant_parameter_tensor_names.add(key=key, value=value)
    result = checked_model(graph)
    if cell_clips:
        from recurrent import lower_recurrent
        # ONNX has no cell-state clip. Expand affected layers before export.
        result = onnx.shape_inference.infer_shapes(result, check_type=True, strict_mode=True)
        for i in reversed(range(len(result.graph.node))):
            node = result.graph.node[i]
            if node.op_type == 'LSTM' and node.output[1] in cell_clips:
                lower_recurrent(result, i, cell_clip=cell_clips[node.output[1]])
        onnx.checker.check_model(result, full_check=True)
    return result


def main():
    from graph_pack import native_compiler

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument('output', nargs='?', type=Path, help='write the intermediate ONNX model')
    target.add_argument('--sequence', type=Path, metavar='DIR', help='compile directly to a fused device pack')
    parser.add_argument('--compiler', type=Path, help='path to npucc for --sequence')
    parser.add_argument('--keep-rgb', action='store_true', help='keep NHWC input for fused RGB convolutions')
    parser.add_argument('--single-round', action='store_true',
                        help='allow faster byte kernels that can change integer model results')
    parser.add_argument('--input-tensors', type=int, nargs='+', metavar='INDEX',
                        help='replace the model inputs with these tensors, in input order')
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--cpu-detection', metavar='HEADER', type=Path,
                       help='export byte box and score rows and write a CPU fast NMS header')
    group.add_argument('--output-tensors', type=int, nargs='+', metavar='INDEX',
                       help='compile only the producers of these TFLite tensors, in output order')
    args = parser.parse_args()
    if args.compiler and not args.sequence:
        parser.error('--compiler requires --sequence')
    target = args.output or args.sequence
    if args.source.resolve() == target.resolve():
        parser.error('choose separate paths for input and output')
    try:
        data = args.source.read_bytes()
        outputs = args.output_tensors
        if args.cpu_detection:
            if args.cpu_detection.resolve() in (args.source.resolve(), target.resolve()):
                parser.error('use separate paths for the source, graph and detector header')
            if args.sequence and args.cpu_detection.resolve().is_relative_to(target.resolve()):
                parser.error('keep the header outside the generated sequence directory')
            outputs, header = detector(data)
        model = convert(data, keep_rgb=args.keep_rgb, input_tensors=args.input_tensors, output_tensors=outputs,
                        int8_rounding=not args.single_round)
        if args.sequence:
            from sequence import compile_sequence
            compile_sequence(model, None, native_compiler(args.compiler), args.sequence, fuse=True)
        else:
            args.output.write_bytes(model.SerializeToString())
        if args.cpu_detection:
            args.cpu_detection.write_text(header)
    except (OSError, ValueError, IndexError, struct.error, subprocess.CalledProcessError, onnx.checker.ValidationError,
            onnx.shape_inference.InferenceError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
