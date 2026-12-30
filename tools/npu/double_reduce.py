"""Pairwise binary64 tree reductions and NaN-preserving extrema."""
import math

from onnx import TensorProto as T

from fp64 import arithmetic

_OPS = {'ReduceSum', 'ReduceMin', 'ReduceMax', 'ReduceMean', 'ReduceProd'}


def extremum(op, x, y, emit, lit):
    """Binary64 Max or Min preserving NaNs and ordering -0.0 below +0.0."""
    if op not in ('Max', 'Min'):
        raise ValueError(f'unsupported binary64 extremum {op!r}')
    if x == y:
        return emit('Identity', x)
    sign = 1 << 63
    mag = sign - 1
    inf = 2047 << 52

    def u(n):
        return lit(n, T.UINT64)

    def key(b, m):
        # Map non-NaN binary64 bit patterns strictly into UINT64 order:
        # -inf < ... < -0.0 (2^63 - 1) < +0.0 (2^63) < ... < +inf.
        return emit('Where', emit('Less', b, u(sign)),
                    emit('BitwiseOr', b, u(sign)), emit('Sub', u(mag), m))

    bx = emit('BitCast', x, to=T.UINT64)
    by = emit('BitCast', y, to=T.UINT64)
    mx = emit('BitwiseAnd', bx, u(mag))
    my = emit('BitwiseAnd', by, u(mag))
    cmp = 'Greater' if op == 'Max' else 'Less'
    best = emit('Where', emit(cmp, key(bx, mx), key(by, my)), bx, by)
    best = emit('Where', emit('Greater', my, u(inf)), by, best)
    best = emit('Where', emit('Greater', mx, u(inf)), bx, best)
    return emit('BitCast', best, to=T.DOUBLE)


def _runs(axes):
    """Merge adjacent reduced axes into maximal inclusive (lo, hi) runs."""
    runs = []
    for a in sorted(axes):
        if runs and a == runs[-1][1] + 1:
            runs[-1] = (runs[-1][0], a)
        else:
            runs.append((a, a))
    return runs


def reduction(op, x, shape, axes, keepdims, emit, lit, vector):
    """Reduce binary64 tensor x along distinct normalized axes in log2 depth."""
    if op not in _OPS:
        raise ValueError(f'unsupported binary64 reduction {op!r}')
    dims = tuple(shape)
    if any(isinstance(d, bool) or not isinstance(d, int) or d <= 0 for d in dims):
        raise ValueError('expected a positive integer reduction shape')
    axes = tuple(axes)
    if (any(isinstance(a, bool) or not isinstance(a, int) or not 0 <= a < len(dims) for a in axes)
            or len(set(axes)) != len(axes)):
        raise ValueError('expected distinct normalized reduction axes')
    if not isinstance(keepdims, int) or keepdims not in (0, 1):
        raise ValueError('expected keepdims to be 0 or 1')

    reduced = set(axes)
    out_shape = tuple(1 if i in reduced else d for i, d in enumerate(dims)
                      if keepdims or i not in reduced)

    def combine(a, b):
        if op in ('ReduceSum', 'ReduceMean'):
            return arithmetic('Add', a, b, emit, lit)
        if op == 'ReduceProd':
            return arithmetic('Mul', a, b, emit, lit)
        return extremum('Max' if op == 'ReduceMax' else 'Min', a, b, emit, lit)

    cur = x
    actual = dims
    logical = list(dims)
    # Collapse contiguous reduced axes together and shrink the largest runs
    # first so later runs operate on smaller intermediates.
    runs = sorted(_runs(reduced),
                  key=lambda r: (-math.prod(dims[r[0]:r[1] + 1]), -r[0]))
    for lo, hi in runs:
        n = math.prod(logical[lo:hi + 1])
        if n == 1:
            continue
        outer = math.prod(logical[:lo])
        inner = math.prod(logical[hi + 1:])
        target = (outer, n, inner)
        if actual != target:
            cur = emit('Reshape', cur, vector(list(target)))
        while n > 1:
            half = n // 2
            left = emit('Slice', cur, vector([0]), vector([half]), vector([1]))
            right = emit('Slice', cur, vector([half]), vector([2 * half]), vector([1]))
            merged = combine(left, right)
            if n & 1:
                tail = emit('Slice', cur, vector([2 * half]), vector([n]), vector([1]))
                if half == 1:
                    cur = combine(merged, tail)
                    n = 1
                else:
                    cur = emit('Concat', merged, tail, axis=1)
                    n = half + 1
            else:
                cur = merged
                n = half
        logical[lo:hi + 1] = [1] * (hi - lo + 1)
        actual = (outer, 1, inner)

    total = math.prod(dims[a] for a in axes)
    if op == 'ReduceMean' and total > 1:
        cur = arithmetic('Div', cur, lit(float(total), T.DOUBLE), emit, lit)
    if actual != out_shape:
        return emit('Reshape', cur, vector(list(out_shape)))
    return emit('Identity', cur) if cur == x else cur
