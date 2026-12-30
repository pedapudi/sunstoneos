"""Lower ONNX ai.onnx.ml TreeEnsemble (v5) to compact ordinary tensor ops."""
import math

import numpy as np
from onnx import TensorProto as T, helper, numpy_helper

_REQUIRED = (
    'nodes_featureids', 'nodes_splits', 'nodes_modes',
    'nodes_truenodeids', 'nodes_falsenodeids',
    'nodes_trueleafs', 'nodes_falseleafs',
    'leaf_targetids', 'leaf_weights', 'tree_roots',
)
_OPTIONAL = (
    'aggregate_function', 'post_transform', 'n_targets',
    'nodes_missing_value_tracks_true', 'membership_values', 'nodes_hitrates',
)
_ALLOWED = frozenset(_REQUIRED + _OPTIONAL)


def _read_1d(attrs, name, expected_dtype=None):
    tp = attrs[name]
    if (tp.data_location or tp.external_data or tp.HasField('segment')
            or len(tp.dims) != 1 or (expected_dtype is not None and tp.data_type != expected_dtype)):
        raise ValueError(f'TreeEnsemble {name} must be an inline 1-D tensor of matching type')
    return numpy_helper.to_array(tp)


def _post_transform(score, post, dtype, emit, literal, reduce_sum, reduce_ext, dst):
    if post == 0:
        return emit('Identity', score, dst=dst) if dst else score
    if post == 1:
        return emit('Softmax', score, axis=1, dst=dst)
    if post == 2:
        if dtype != T.DOUBLE:
            return emit('Sigmoid', score, dst=dst)
        tail = emit('Exp', emit('Neg', emit('Abs', score)))
        num = emit('Where', emit('Less', score, literal(0.0, dtype)), tail, literal(1.0, dtype))
        return emit('Div', num, emit('Add', tail, literal(1.0, dtype)), dst=dst)
    if post == 3:
        v_max = reduce_ext('ReduceMax', score, 1, keepdims=1)
        nz = emit('Greater', emit('Abs', score), literal(1e-7, dtype))
        # The near-zero branch is evaluated eagerly. Its scale matters
        # only when the maximum is at least -1e-7.
        scale = emit('Exp', emit('Neg', emit('Max', v_max, literal(-1e-7, dtype))))
        t = emit('Where', nz, emit('Exp', emit('Sub', score, v_max)),
                 emit('Mul', score, scale))
        s = reduce_sum(t, 1, keepdims=1)
        zero_s = emit('Equal', s, literal(0.0, dtype))
        safe_s = emit('Where', zero_s, literal(1.0, dtype), s)
        return emit('Where', zero_s, literal(0.5, dtype), emit('Div', t, safe_s), dst=dst)

    # PROBIT (4): sqrt(2) * erf_inv(2 * score - 1), matching ONNX Winitzki approximation.
    def sqrt_pos(u):
        if dtype != T.DOUBLE:
            return emit('Sqrt', u)
        pos = emit('Greater', u, literal(0.0, dtype))
        safe = emit('Where', pos, u, literal(1.0, dtype))
        return emit('Where', pos, emit('Exp', emit('Mul', literal(0.5, dtype), emit('Log', safe))), literal(0.0, dtype))

    u = emit('Sub', emit('Mul', score, literal(2.0, dtype)), literal(1.0, dtype))
    z = emit('Mul', emit('Mul', literal(4.0, dtype), score), emit('Sub', literal(1.0, dtype), score))
    zero_z = emit('Equal', z, literal(0.0, dtype))
    in_dom = emit('Greater', z, literal(0.0, dtype))
    log_z = emit('Log', emit('Where', in_dom, z, literal(1.0, dtype)))
    # Near the midpoint log(1-u²) loses the entire correction to rounding.
    # Its series starts with -u². Below sqrt(epsilon) the next term is
    # smaller than one rounding unit relative to the first.
    u2 = emit('Mul', u, u)
    eps = np.finfo(helper.tensor_dtype_to_np_dtype(dtype)).eps
    log_z = emit('Where', emit('Less', u2, literal(math.sqrt(eps), dtype)), emit('Neg', u2), log_z)
    v = emit('Add', literal(2.0 / (math.pi * 0.147), dtype), emit('Mul', literal(0.5, dtype), log_z))
    v2 = emit('Mul', literal(1.0 / 0.147, dtype), log_z)
    rad1 = emit('Max', literal(0.0, dtype), emit('Sub', emit('Mul', v, v), v2))
    root = sqrt_pos(rad1)
    # Rationalize the difference when v is positive to avoid cancellation.
    denom = emit('Add', root, emit('Max', v, literal(0.0, dtype)))
    v3 = emit('Where', emit('Greater', v, literal(0.0, dtype)),
              emit('Div', emit('Neg', v2), denom), emit('Sub', root, v))
    sgn = emit('Where', emit('Less', u, literal(0.0, dtype)), literal(-1.0, dtype), literal(1.0, dtype))
    val = emit('Mul', literal(math.sqrt(2.0), dtype), emit('Mul', sgn, sqrt_pos(v3)))
    return emit('Where', in_dom, val, emit('Where', zero_z, literal(0.0, dtype), emit('Log', z)), dst=dst)


def lower_tree_ensemble(node, x, y, dtype, src, dst, attrs, ml_version, core_version, emit, literal, add_tensor):
    """Lower numeric ai.onnx.ml::TreeEnsemble v5 into level-by-level tensor gathers."""
    if ml_version < 5:
        raise ValueError('TreeEnsemble requires ai.onnx.ml opset 5 or later')
    if core_version < 11:
        raise ValueError('TreeEnsemble requires core opset 11 or later')
    if len(node.input) != 1 or len(node.output) != 1 or not x or not y:
        raise ValueError('TreeEnsemble requires one input and one output')
    if dtype not in (T.FLOAT, T.FLOAT16, T.DOUBLE):
        raise ValueError('TreeEnsemble requires float, float16 or double input')
    if not src.HasField('shape') or len(src.shape.dim) != 2:
        raise ValueError('TreeEnsemble requires a rank-2 input tensor [N, F]')
    n_dim, f_dim = src.shape.dim
    if not f_dim.HasField('dim_value') or f_dim.dim_value <= 0:
        raise ValueError('TreeEnsemble requires a static positive feature dimension')
    n_features = f_dim.dim_value
    n_rows = n_dim.dim_value if n_dim.HasField('dim_value') else None
    if n_rows is not None and n_rows <= 0:
        raise ValueError('TreeEnsemble requires a positive batch dimension')

    missing_req = [k for k in _REQUIRED if k not in attrs]
    if missing_req:
        raise ValueError(f'TreeEnsemble missing required attribute {missing_req[0]}')
    unknown = set(attrs) - _ALLOWED
    if unknown:
        raise ValueError(f'unsupported TreeEnsemble attribute {sorted(unknown)[0]}')

    np_dtype = helper.tensor_dtype_to_np_dtype(dtype)
    splits = _read_1d(attrs, 'nodes_splits', dtype)
    modes = _read_1d(attrs, 'nodes_modes', T.UINT8).tolist()
    leaf_weights = _read_1d(attrs, 'leaf_weights', dtype)
    if not np.isfinite(leaf_weights).all():
        raise ValueError('TreeEnsemble requires finite leaf weights')
    featureids = list(attrs['nodes_featureids'])
    truenodeids = list(attrs['nodes_truenodeids'])
    falsenodeids = list(attrs['nodes_falsenodeids'])
    trueleafs = list(attrs['nodes_trueleafs'])
    falseleafs = list(attrs['nodes_falseleafs'])
    leaf_targetids = list(attrs['leaf_targetids'])
    tree_roots = list(attrs['tree_roots'])

    n_nodes = len(featureids)
    n_leaves = len(leaf_targetids)
    n_trees = len(tree_roots)
    if (n_nodes <= 0 or n_leaves <= 0 or n_trees <= 0
            or len(splits) != n_nodes or len(modes) != n_nodes
            or len(truenodeids) != n_nodes or len(falsenodeids) != n_nodes
            or len(trueleafs) != n_nodes or len(falseleafs) != n_nodes
            or len(leaf_weights) != n_leaves):
        raise ValueError('TreeEnsemble node, leaf or root attribute lengths are invalid')
    if 'nodes_hitrates' in attrs and len(_read_1d(attrs, 'nodes_hitrates')) != n_nodes:
        raise ValueError('TreeEnsemble nodes_hitrates length disagrees with nodes')
    if 'nodes_missing_value_tracks_true' in attrs:
        miss_true = list(attrs['nodes_missing_value_tracks_true'])
        if len(miss_true) != n_nodes or any(v not in (0, 1) for v in miss_true):
            raise ValueError('TreeEnsemble nodes_missing_value_tracks_true must be binary per node')
    else:
        miss_true = [0] * n_nodes

    agg = int(attrs.get('aggregate_function', 1))
    post = int(attrs.get('post_transform', 0))
    if agg not in (0, 1, 2, 3) or post not in (0, 1, 2, 3, 4):
        raise ValueError('unsupported TreeEnsemble aggregate_function or post_transform')
    if any(v not in (0, 1) for v in trueleafs) or any(v not in (0, 1) for v in falseleafs):
        raise ValueError('TreeEnsemble nodes_trueleafs and nodes_falseleafs must be 0 or 1')
    if any(not 0 <= m <= 6 for m in modes):
        raise ValueError('TreeEnsemble nodes_modes contains an unknown branch mode')
    if any(not 0 <= r < n_nodes for r in tree_roots):
        raise ValueError('TreeEnsemble tree_roots index out of range')

    if 'n_targets' in attrs:
        n_targets = int(attrs['n_targets'])
        if n_targets <= 0:
            raise ValueError('TreeEnsemble n_targets must be positive')
    elif (dst is not None and dst.HasField('shape') and len(dst.shape.dim) == 2
          and dst.shape.dim[1].HasField('dim_value') and dst.shape.dim[1].dim_value > 0):
        n_targets = dst.shape.dim[1].dim_value
    else:
        if any(t < 0 for t in leaf_targetids):
            raise ValueError('TreeEnsemble leaf_targetids must be nonnegative')
        n_targets = max(leaf_targetids) + 1

    if any(not 0 <= t < n_targets for t in leaf_targetids):
        raise ValueError('TreeEnsemble leaf_targetids out of range')
    if dst is not None:
        if dst.elem_type not in (0, dtype):
            raise ValueError('TreeEnsemble output type disagrees with input type')
        if dst.HasField('shape'):
            if len(dst.shape.dim) != 2:
                raise ValueError('TreeEnsemble output must have rank 2')
            if dst.shape.dim[1].HasField('dim_value') and dst.shape.dim[1].dim_value != n_targets:
                raise ValueError('TreeEnsemble output target dimension disagrees with n_targets')
            if n_rows is not None and dst.shape.dim[0].HasField('dim_value') and dst.shape.dim[0].dim_value != n_rows:
                raise ValueError('TreeEnsemble output batch dimension disagrees with input')

    # Parse BRANCH_MEMBER sets in nodes_modes index order (never DFS order),
    # splitting strictly on NaN so 0.0 and empty sets are preserved.
    member_nodes = [u for u, m in enumerate(modes) if m == 6]
    member_sets = {}
    if not member_nodes:
        if 'membership_values' in attrs and _read_1d(attrs, 'membership_values', dtype).size != 0:
            raise ValueError('unexpected TreeEnsemble membership_values without BRANCH_MEMBER nodes')
    else:
        if 'membership_values' not in attrs:
            raise ValueError('TreeEnsemble BRANCH_MEMBER requires membership_values')
        mv = _read_1d(attrs, 'membership_values', dtype)
        sets, cur_set = [], []
        for v in mv:
            if np.isnan(v):
                sets.append(cur_set)
                cur_set = []
            else:
                cur_set.append(v)
        if cur_set or len(sets) != len(member_nodes):
            raise ValueError('TreeEnsemble membership_values must provide one NaN-delimited set per BRANCH_MEMBER node')
        member_sets = dict(zip(member_nodes, sets))

    # Validate child bounds across all interior nodes.
    for u in range(n_nodes):
        t_lim = n_leaves if trueleafs[u] else n_nodes
        f_lim = n_leaves if falseleafs[u] else n_nodes
        if not 0 <= truenodeids[u] < t_lim or not 0 <= falsenodeids[u] < f_lim:
            raise ValueError('TreeEnsemble child node or leaf index out of range')

    def is_degenerate(u):
        return bool(trueleafs[u] and falseleafs[u] and truenodeids[u] == falsenodeids[u])

    # Iterative 3-color DFS from every root: reject cycles, validate reachable
    # feature indices, collapse degenerate leaf-nodes and compute tree depths.
    color = [0] * n_nodes
    height = [0] * n_nodes
    active_set = set()
    for r in tree_roots:
        if color[r] == 2:
            continue
        stack = [(r, 0)]
        while stack:
            u, stage = stack.pop()
            if stage == 0:
                if color[u] == 2:
                    continue
                if is_degenerate(u):
                    color[u] = 2
                    height[u] = 0
                    continue
                if not 0 <= featureids[u] < n_features:
                    raise ValueError('TreeEnsemble nodes_featureids out of range')
                color[u] = 1
                stack.append((u, 1))
                for is_leaf, cid in ((falseleafs[u], falsenodeids[u]), (trueleafs[u], truenodeids[u])):
                    if not is_leaf:
                        if color[cid] == 1:
                            raise ValueError('TreeEnsemble topology contains a cycle')
                        if color[cid] == 0:
                            stack.append((cid, 0))
            else:
                th = 0 if trueleafs[u] else height[truenodeids[u]]
                fh = 0 if falseleafs[u] else height[falsenodeids[u]]
                height[u] = 1 + max(th, fh)
                color[u] = 2
                active_set.add(u)

    max_depth = max(height[r] for r in tree_roots)
    from import_onnx import _check_unroll
    _check_unroll(max_depth)

    itemsize = np_dtype.itemsize
    if (n_rows or 1) * max(n_trees, n_targets) * max(4, itemsize) >= 2**32:
        raise ValueError('TreeEnsemble working tensor exceeds 32-bit device address space')

    def unsqueeze(v, axis):
        return emit('Unsqueeze', v, literal((axis,))) if core_version >= 13 else emit('Unsqueeze', v, axes=[axis])

    def squeeze(v, axis):
        return emit('Squeeze', v, literal((axis,))) if core_version >= 13 else emit('Squeeze', v, axes=[axis])

    def reduce_sum(v, axis, keepdims=0, dst=None):
        if core_version >= 13:
            return emit('ReduceSum', v, literal((axis,)), keepdims=keepdims, dst=dst)
        return emit('ReduceSum', v, axes=[axis], keepdims=keepdims, dst=dst)

    def reduce_ext(op, v, axis, keepdims=0, dst=None):
        if core_version >= 18:
            return emit(op, v, literal((axis,)), keepdims=keepdims, dst=dst)
        return emit(op, v, axes=[axis], keepdims=keepdims, dst=dst)

    def target_shape_2d():
        if n_rows is not None:
            return literal((n_rows, n_targets))
        n_vec = emit('Slice', emit('Shape', x), literal((0,)), literal((1,)))
        return emit('Concat', n_vec, literal((n_targets,)), axis=0)

    feature_np_dtype = np_dtype
    # A finite FP16 average may have a sum outside FP16 range. Keep the
    # accumulation and transform in FP32 until the final output cast.
    cast_result = dtype == T.FLOAT16 and (agg in (0, 1) or post != 0)
    output = y
    if cast_result:
        dtype, np_dtype = T.FLOAT, np.dtype('float32')
        y = None

    # Degenerate ensemble where every tree resolves immediately to a fixed leaf.
    if max_depth == 0:
        if agg in (0, 1):
            row = np.zeros((1, n_targets), dtype=np_dtype)
            for r in tree_roots:
                l_id = truenodeids[r]
                row[0, leaf_targetids[l_id]] = np_dtype.type(row[0, leaf_targetids[l_id]] + leaf_weights[l_id])
            if agg == 0:
                row = (row / np_dtype.type(n_trees)).astype(np_dtype)
        else:
            fill = np.finfo(np_dtype).max if agg == 2 else np.finfo(np_dtype).min
            row = np.full((1, n_targets), fill, dtype=np_dtype)
            for r in tree_roots:
                l_id = truenodeids[r]
                tid = leaf_targetids[l_id]
                w_val = leaf_weights[l_id]
                row[0, tid] = min(row[0, tid], w_val) if agg == 2 else max(row[0, tid], w_val)
        row_t = add_tensor(row)
        out_row = _post_transform(row_t, post, dtype, emit, literal, reduce_sum, reduce_ext,
                                  dst=y if n_rows == 1 else None)
        if n_rows != 1:
            out_row = emit('Expand', out_row, target_shape_2d(), dst=y)
        if cast_result:
            emit('Cast', out_row, to=T.FLOAT16, dst=output)
        return

    # Unified state table: [0, n_leaves) are absorbing leaf states;
    # [n_leaves, n_leaves + len(active)) are reachable non-degenerate interior nodes.
    active = sorted(active_set)
    state_of = {u: n_leaves + i for i, u in enumerate(active)}
    n_states = n_leaves + len(active)

    def resolve_node(u):
        return truenodeids[u] if is_degenerate(u) else state_of[u]

    def resolve_child(is_leaf, cid):
        return cid if is_leaf else resolve_node(cid)

    feat_arr = np.zeros(n_states, dtype=np.int32)
    split_arr = np.zeros(n_states, dtype=feature_np_dtype)
    mode_arr = np.zeros(n_states, dtype=np.int32)
    miss_arr = np.zeros(n_states, dtype=np.int32)
    true_arr = np.arange(n_states, dtype=np.int32)
    false_arr = np.arange(n_states, dtype=np.int32)

    active_member_states = []
    for u in active:
        s = state_of[u]
        feat_arr[s] = featureids[u]
        m = modes[u]
        mode_arr[s] = m
        miss_arr[s] = miss_true[u]
        split_arr[s] = 0.0 if m == 6 else splits[u]
        true_arr[s] = resolve_child(trueleafs[u], truenodeids[u])
        false_arr[s] = resolve_child(falseleafs[u], falsenodeids[u])
        if m == 6:
            active_member_states.append((s, member_sets[u]))

    root_states = [resolve_node(r) for r in tree_roots]

    # Per-depth reachability determines which modes and NaN guards are needed at each level.
    depth_modes, depth_miss, depth_member_empty = [], [], []
    layer = set(root_states)
    empty_member_states = {s for s, vals in active_member_states if not vals}
    for _ in range(max_depth):
        non_leaf = [s for s in layer if s >= n_leaves]
        depth_modes.append({int(mode_arr[s]) for s in non_leaf})
        depth_miss.append({int(miss_arr[s]) for s in non_leaf})
        depth_member_empty.append(any(s in empty_member_states for s in non_leaf))
        layer = {int(t[s]) for s in non_leaf for t in (true_arr, false_arr)}

    # Build compact membership table only when BRANCH_MEMBER is reachable.
    member_width = max((len(vals) for _, vals in active_member_states), default=0)
    member_slot_arr = np.zeros(n_states, dtype=np.int32)
    member_table_arr = None
    member_nonempty_arr = None
    if active_member_states and member_width > 0:
        if max((n_rows or 1) * n_trees, len(active_member_states)) * member_width * max(4, itemsize) >= 2**32:
            raise ValueError('TreeEnsemble membership comparison exceeds 32-bit device address space')
        member_table_arr = np.zeros((len(active_member_states), member_width), dtype=feature_np_dtype)
        member_nonempty_arr = np.zeros(len(active_member_states), dtype=np.int32)
        for slot, (s, vals) in enumerate(active_member_states):
            member_slot_arr[s] = slot
            if vals:
                # Pad with vals[0] so no NaN sentinel enters constant expression tables.
                member_table_arr[slot, :len(vals)] = vals
                member_table_arr[slot, len(vals):] = vals[0]
                member_nonempty_arr[slot] = 1

    # Root indices are known. Fold their gathers directly and materialize each
    # shared table only when a deeper level reads it.
    tables = {}

    def lookup(table, indices=None):
        if cur is None:
            rows = root_states if indices is None else indices
            return add_tensor(table[rows][None, ...])
        key = id(table)
        if key not in tables:
            tables[key] = add_tensor(table)
        return emit('Gather', tables[key], cur if indices is None else indices, axis=0)

    def cmp_mode(m, val, thr, m_vals, m_ne, has_empty):
        if m == 0:
            if core_version >= 12:
                return emit('LessOrEqual', val, thr)
            return emit('Or', emit('Less', val, thr), emit('Equal', val, thr))
        if m == 1:
            return emit('Less', val, thr)
        if m == 2:
            if core_version >= 12:
                return emit('GreaterOrEqual', val, thr)
            return emit('Or', emit('Greater', val, thr), emit('Equal', val, thr))
        if m == 3:
            return emit('Greater', val, thr)
        if m == 4:
            return emit('Equal', val, thr)
        if m == 5:
            return emit('Not', emit('Equal', val, thr))
        # BRANCH_MEMBER (6)
        if member_width == 0:
            return emit('Not', emit('Equal', val, val))
        eq = emit('Equal', unsqueeze(val, 2), m_vals)
        if member_width == 1:
            hit = squeeze(eq, 2)
        else:
            hit = emit('Greater', reduce_sum(emit('Cast', eq, to=T.INT32), 2, keepdims=0), literal(0, T.INT32))
        if has_empty:
            hit = emit('And', hit, emit('Equal', m_ne, literal(1, T.INT32)))
        return hit

    cur = None
    for d in range(max_depth):
        modes_d, miss_d, has_empty = depth_modes[d], depth_miss[d], depth_member_empty[d]
        if d == 0:
            val = emit('Gather', x, add_tensor(feat_arr[root_states]), axis=1)
        else:
            val = emit('GatherElements', x, lookup(feat_arr), axis=1)
        thr = lookup(split_arr) if modes_d - {6} else None
        mode_at = lookup(mode_arr) if len(modes_d) > 1 else None
        m_vals = m_ne = None
        if 6 in modes_d and member_width:
            slots = member_slot_arr[root_states] if d == 0 else lookup(member_slot_arr)
            m_vals = lookup(member_table_arr, slots)
            if has_empty:
                m_ne = lookup(member_nonempty_arr, slots)

        ordered = sorted(modes_d)
        cond = cmp_mode(ordered[0], val, thr, m_vals, m_ne, has_empty)
        for m in ordered[1:]:
            cond = emit('Where', emit('Equal', mode_at, literal(m, T.INT32)),
                        cmp_mode(m, val, thr, m_vals, m_ne, has_empty), cond)

        # Ordered comparisons already take the false edge on NaN. NE needs
        # an explicit override, as do nodes that take the true edge on NaN.
        if miss_d == {1}:
            cond = emit('Or', emit('IsNaN', val), cond)
        elif miss_d == {0}:
            if 5 in modes_d or 6 in modes_d and not member_width:
                cond = emit('And', emit('Not', emit('IsNaN', val)), cond)
        else:
            missing = emit('Equal', lookup(miss_arr), literal(1, T.INT32))
            cond = emit('Where', emit('IsNaN', val), missing, cond)
        cur = emit('Where', cond, lookup(true_arr), lookup(false_arr))

    # Every state in cur is now a leaf index in [0, n_leaves).
    w = emit('Gather', add_tensor(leaf_weights.astype(np_dtype, copy=False)), cur, axis=0)
    final_dst = y if post == 0 else None

    if n_targets == 1:
        if n_trees == 1:
            score = emit('Identity', w, dst=final_dst) if final_dst else w
        elif agg == 1:
            score = reduce_sum(w, 1, keepdims=1, dst=final_dst)
        elif agg == 0:
            score = emit('Div', reduce_sum(w, 1, keepdims=1), literal(float(n_trees), dtype), dst=final_dst)
        else:
            score = reduce_ext('ReduceMin' if agg == 2 else 'ReduceMax', w, 1, keepdims=1, dst=final_dst)
    else:
        tid = emit('Gather', add_tensor(np.asarray(leaf_targetids, dtype=np.int32)), cur, axis=0)
        use_scatter = (dtype in (T.FLOAT, T.FLOAT16)
                       and ((agg in (0, 1) and core_version >= 16) or (agg in (2, 3) and core_version >= 18)))
        if use_scatter:
            init_val = (0.0 if agg in (0, 1) else
                        (float(np.finfo(np_dtype).max) if agg == 2 else float(np.finfo(np_dtype).min)))
            init_buf = emit('Expand', literal(init_val, dtype), target_shape_2d())
            red = {0: 'add', 1: 'add', 2: 'min', 3: 'max'}[agg]
            score = emit('ScatterElements', init_buf, tid, w, axis=1, reduction=red,
                         dst=final_dst if agg != 0 else None)
            if agg == 0:
                score = emit('Div', score, literal(float(n_trees), dtype), dst=final_dst)
        else:
            if n_rows is not None and n_rows * n_trees * n_targets * max(4, itemsize) >= 2**32:
                raise ValueError('TreeEnsemble target aggregation exceeds 32-bit device address space')
            mask = emit('Equal', unsqueeze(tid, 2),
                        add_tensor(np.arange(n_targets, dtype=np.int32).reshape(1, 1, n_targets)))
            w3 = unsqueeze(w, 2)
            if agg in (0, 1):
                masked = emit('Where', mask, w3, literal(0.0, dtype))
                score = reduce_sum(masked, 1, keepdims=0, dst=final_dst if agg == 1 else None)
                if agg == 0:
                    score = emit('Div', score, literal(float(n_trees), dtype), dst=final_dst)
            else:
                fill = float(np.finfo(np_dtype).max) if agg == 2 else float(np.finfo(np_dtype).min)
                masked = emit('Where', mask, w3, literal(fill, dtype))
                score = reduce_ext('ReduceMin' if agg == 2 else 'ReduceMax', masked, 1, keepdims=0, dst=final_dst)

    if post != 0:
        score = _post_transform(score, post, dtype, emit, literal, reduce_sum, reduce_ext, dst=y)
    if cast_result:
        emit('Cast', score, to=T.FLOAT16, dst=output)
