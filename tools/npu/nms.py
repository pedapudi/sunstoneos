"""Lower terminal ONNX NonMaxSuppression to fixed-shape tensor ops and a final Compress."""
import math

from onnx import TensorProto as T, checker, defs, helper, numpy_helper, shape_inference

from import_onnx import _canonical_graph, _check_unroll, _new_nodes
from tensor_ops import shape as static_shape


def _box_geometry(emit, literal, boxes_name, axis, coord_shape, flat_count, center=0):
    """Normalize [y1, x1, y2, x2] or center-point boxes and pack [ymin, ymax, xmin, xmax, area]."""
    coords = [
        emit('Reshape',
             emit('Slice', boxes_name, literal((k,)), literal((k + 1,)), literal((axis,))),
             literal(coord_shape))
        for k in range(4)
    ]
    if center == 0:
        y_min = emit('Min', coords[0], coords[2])
        y_max = emit('Max', coords[0], coords[2])
        x_min = emit('Min', coords[1], coords[3])
        x_max = emit('Max', coords[1], coords[3])
    else:
        half = literal(0.5, T.FLOAT)
        half_w = emit('Mul', coords[2], half)
        half_h = emit('Mul', coords[3], half)
        x_min = emit('Sub', coords[0], half_w)
        x_max = emit('Add', coords[0], half_w)
        y_min = emit('Sub', coords[1], half_h)
        y_max = emit('Add', coords[1], half_h)
    area = emit('Mul', emit('Sub', y_max, y_min), emit('Sub', x_max, x_min))
    packed = emit(
        'Concat',
        *(emit('Reshape', t, literal((flat_count, 1))) for t in (y_min, y_max, x_min, x_max, area)),
        axis=1,
    )
    return y_min, y_max, x_min, x_max, area, packed


def _iou(nodes, emit, zero_f, one_f, wy_min, wy_max, wx_min, wx_max, w_area,
         y_min, y_max, x_min, x_max, area):
    """Return (pos_inter, raw_iou); raw_iou equals inter/union when pos_inter holds."""
    ih = emit('Max', zero_f, emit('Sub', emit('Min', wy_max, y_max), emit('Max', wy_min, y_min)))
    iw = emit('Max', zero_f, emit('Sub', emit('Min', wx_max, x_max), emit('Max', wx_min, x_min)))
    inter = emit('Mul', ih, iw)
    pos_inter = emit('And',
                     emit('And', emit('Greater', w_area, zero_f), emit('Greater', area, zero_f)),
                     emit('Greater', inter, zero_f))
    union = emit('Sub', emit('Add', w_area, area), inter)
    iou = emit('Div', inter, emit('Where', pos_inter, union, one_f))
    # A rounded-down ratio can cross the strict overlap threshold.
    nodes[-1].metadata_props.add(key='sunstone.rounding', value='nearest')
    return pos_inter, iou


def _static_cap(graph, name):
    """A constant upper bound avoids unrolling every possible winner."""
    if not name:
        return 0
    if any(v.name == name for v in graph.input):
        return None
    tensor = next((t for t in graph.initializer if t.name == name), None)
    if (tensor is None or tensor.data_type != T.INT64 or math.prod(tensor.dims) != 1
            or tensor.data_location or tensor.external_data or tensor.HasField('segment')):
        return None
    return int(numpy_helper.to_array(tensor).item())


def lower(model):
    """Replace a terminal NonMaxSuppression with fixed-shape selection and a final Compress."""
    if not any(not n.domain and n.op_type == 'NonMaxSuppression' for n in model.graph.node):
        return model
    if (model.functions or model.training_info or model.graph.sparse_initializer
            or model.graph.quantization_annotation or len(model.opset_import) != 1
            or model.opset_import[0].domain
            or not 10 <= model.opset_import[0].version <= defs.onnx_opset_version()):
        raise ValueError('NonMaxSuppression requires a single standard ONNX opset 10 or later')

    checker.check_model(model)
    model = shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
    model.ir_version = max(model.ir_version, 4)
    graph = _canonical_graph(model.graph, keep_outputs=True)
    for idx in reversed(range(len(graph.node))):
        n = graph.node[idx]
        if not n.domain and n.op_type == 'NonMaxSuppression':
            _lower_one(graph, idx)
    if graph is not model.graph:
        model.graph.CopyFrom(graph)
    return model


def _lower_one(graph, idx):
    node = graph.node[idx]
    if len(node.output) != 1 or not node.output[0] or not 2 <= len(node.input) <= 5:
        raise ValueError('invalid NonMaxSuppression signature')
    y_name = node.output[0]
    out_value = next((v for v in graph.output if v.name == y_name), None)
    if out_value is None or any(y_name in n.input for n in graph.node):
        raise ValueError('NonMaxSuppression must be a terminal graph output')

    attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    center = attrs.pop('center_point_box', 0)
    if attrs or center not in (0, 1):
        raise ValueError('invalid NonMaxSuppression attributes')

    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    values.update({t.name: helper.make_tensor_value_info(t.name, t.data_type, t.dims)
                   for t in graph.initializer})

    args = list(node.input) + [''] * (5 - len(node.input))
    boxes_name, scores_name, cap_name, iou_name, score_name = args
    if not boxes_name or not scores_name or boxes_name not in values or scores_name not in values:
        raise ValueError('NonMaxSuppression requires typed boxes and scores')

    boxes_v, scores_v = values[boxes_name], values[scores_name]
    if (boxes_v.type.tensor_type.elem_type != T.FLOAT
            or scores_v.type.tensor_type.elem_type != T.FLOAT):
        raise ValueError('NonMaxSuppression requires FLOAT boxes and scores')
    b_dims, s_dims = static_shape(boxes_v), static_shape(scores_v)
    if len(b_dims) != 3 or b_dims[2] != 4 or len(s_dims) != 3 or s_dims[0] != b_dims[0] or s_dims[2] != b_dims[1]:
        raise ValueError('expected boxes [B,N,4] and scores [B,C,N] with positive extents')
    batches, classes, boxes = s_dims
    groups = batches * classes

    def check_param(name, dtype, label):
        if not name:
            return None
        if name not in values:
            raise ValueError(f'untyped NonMaxSuppression {label}')
        v = values[name]
        dims = static_shape(v)
        if v.type.tensor_type.elem_type != dtype or dims not in ((), (1,)):
            raise ValueError(f'expected scalar or length-1 {label}')
        return dims

    cap_dims = check_param(cap_name, T.INT64, 'max_output_boxes_per_class')
    iou_dims = check_param(iou_name, T.FLOAT, 'iou_threshold')
    score_dims = check_param(score_name, T.FLOAT, 'score_threshold')

    out_type = out_value.type.tensor_type
    if out_type.elem_type and out_type.elem_type != T.INT64:
        raise ValueError('NonMaxSuppression output must be INT64')
    if out_type.HasField('shape'):
        dims = out_type.shape.dim
        if len(dims) != 2 or (dims[1].HasField('dim_value') and dims[1].dim_value != 3):
            raise ValueError('NonMaxSuppression output must have shape [*, 3]')

    static_cap = _static_cap(graph, cap_name)
    if static_cap is not None:
        steps = max(0, min(boxes, static_cap))
        live_cap = False
    else:
        steps = boxes
        live_cap = True

    # Each selection depends on the previous ArgMax. Actual storage for
    # the intervening operations is checked after fusion by the planner.
    _check_unroll(steps)

    nodes, fresh, literal, emit = _new_nodes(graph)

    def const(data, dims, dtype=T.INT64):
        name = fresh()
        graph.initializer.append(helper.make_tensor(name, dtype, list(dims), data))
        return name

    def scalar(name, dims):
        return emit('Reshape', name, literal(())) if dims else name

    if steps == 0:
        rows = emit('Expand', literal(0, T.INT64), literal((1, 3)))
        mask = emit('Expand', literal(False, T.BOOL), literal((1,)))
    else:
        zero_f = literal(0.0, T.FLOAT)
        one_f = literal(1.0, T.FLOAT)
        neg_inf = literal(-math.inf, T.FLOAT)
        cap_scalar = scalar(cap_name, cap_dims) if live_cap else None
        iou_thresh = scalar(iou_name, iou_dims) if iou_name else zero_f
        score_thresh = scalar(score_name, score_dims) if score_name else None

        # Precompute normalized box geometry only when at least one suppression runs.
        if steps > 1:
            y_min, y_max, x_min, x_max, area, packed_boxes = _box_geometry(
                emit, literal, boxes_name, 2, (batches, 1, boxes), batches * boxes, center=center)
            box_ids = const(list(range(boxes)), (1, 1, boxes))
            batch_box_off = const([b * boxes for b in range(batches)], (batches, 1)) if batches > 1 else None

        group_off = (const([g * boxes for g in range(groups)], (batches, classes))
                     if groups > 1 and (score_thresh is not None or steps > 1) else None)
        active = emit('Greater', scores_name, score_thresh) if score_thresh is not None else None
        sel_boxes, sel_masks = [], []

        for step in range(steps):
            if active is None:
                # Step 0 with no score_threshold: every group has N >= 1 active boxes.
                best = emit('ArgMax', scores_name, axis=2, keepdims=0)
                has_active = emit('Expand', literal(True, T.BOOL), literal((batches, classes)))
            else:
                masked = emit('Where', active, scores_name, neg_inf)
                best = emit('ArgMax', masked, axis=2, keepdims=0)
                active_f = emit('Cast', active, to=T.FLOAT)
                active_flat = emit('Reshape', active_f, literal((groups * boxes,)))

                def is_active_at(index):
                    flat = emit('Add', group_off, index) if group_off is not None else index
                    flat = emit('Reshape', flat, literal((groups,)))
                    gathered = emit('Gather', active_flat, flat, axis=0)
                    return emit('Reshape', emit('Greater', gathered, zero_f), literal((batches, classes)))

                picked = is_active_at(best)
                if score_thresh is None:
                    # Without score_threshold, active -inf scores tie with the -inf
                    # sentinel. Fall back to the lowest-index remaining active box.
                    first = emit('ArgMax', active_f, axis=2, keepdims=0)
                    first_ok = is_active_at(first)
                    best = emit('Where', picked, best, first)
                    has_active = emit('Or', picked, first_ok)
                else:
                    has_active = picked

            sel_boxes.append(emit('Reshape', best, literal((groups, 1))))
            sel_masks.append(emit('Reshape', has_active, literal((groups, 1))))

            if step + 1 == steps:
                break

            flat_box = emit('Add', batch_box_off, best) if batch_box_off is not None else best
            flat_box = emit('Reshape', flat_box, literal((groups,)))
            win = emit('Gather', packed_boxes, flat_box, axis=0)
            wy_min, wy_max, wx_min, wx_max, w_area = (
                emit('Reshape',
                     emit('Slice', win, literal((k,)), literal((k + 1,)), literal((1,))),
                     literal((batches, classes, 1)))
                for k in range(5)
            )
            pos_inter, iou = _iou(nodes, emit, zero_f, one_f,
                                  wy_min, wy_max, wx_min, wx_max, w_area,
                                  y_min, y_max, x_min, x_max, area)
            overlap = emit('And', pos_inter, emit('Greater', iou, iou_thresh))
            is_winner = emit('Equal', box_ids, emit('Reshape', best, literal((batches, classes, 1))))
            keep = emit('Not', emit('Or', is_winner, overlap))
            active = keep if active is None else emit('And', active, keep)

        boxes_gk = sel_boxes[0] if steps == 1 else emit('Concat', *sel_boxes, axis=1)
        masks_gk = sel_masks[0] if steps == 1 else emit('Concat', *sel_masks, axis=1)
        if live_cap:
            step_ids = const(list(range(steps)), (1, steps))
            masks_gk = emit('And', masks_gk, emit('Less', step_ids, cap_scalar))
        total_rows = groups * steps
        batch_ids = const(list(range(batches)), (batches, 1, 1))
        class_ids = const(list(range(classes)), (1, classes, 1))
        batch_col = emit('Reshape', emit('Expand', batch_ids, literal((batches, classes, steps))),
                         literal((total_rows, 1)))
        class_col = emit('Reshape', emit('Expand', class_ids, literal((batches, classes, steps))),
                         literal((total_rows, 1)))
        box_col = emit('Reshape', boxes_gk, literal((total_rows, 1)))
        rows = emit('Concat', batch_col, class_col, box_col, axis=1)
        mask = emit('Reshape', masks_gk, literal((total_rows,)))

    nodes.append(helper.make_node('Compress', [rows, mask], [y_name], axis=0))
    kept = list(graph.node[:idx]) + list(graph.node[idx + 1:])
    del graph.node[:]
    graph.node.extend(kept)
    graph.node.extend(nodes)

    for i in range(len(graph.value_info) - 1, -1, -1):
        if graph.value_info[i].name == y_name:
            del graph.value_info[i]
    out_value.type.CopyFrom(helper.make_tensor_type_proto(T.INT64, [None, 3]))


def lite_nms(nodes, store, xs, ys, boxes, limit, sigma):
    """Lower padded LiteRT NMS. V5 also returns the selected scores."""
    import numpy as np

    scale_val = np.float32(-0.5 / sigma) if sigma > 0 else None
    if scale_val is not None and not np.isfinite(scale_val):
        raise ValueError('Soft-NMS sigma underflows float32 scale')

    boxes_name, scores_name, iou_thresh, score_thresh = xs
    indices_name, *scores_out, valid_name = ys
    steps = min(boxes, limit)
    _check_unroll(steps)

    prefix = indices_name
    counter = 0
    literals = {}

    def fresh():
        nonlocal counter
        counter += 1
        return f'{prefix}_n{counter}'

    def emit(op, *args, dst=None, **attrs):
        dst = dst or fresh()
        nodes.append(helper.make_node(op, args, [dst], **attrs))
        return dst

    def literal(val, dtype=T.INT64):
        key = (dtype, val)
        if key not in literals:
            np_dtype = {T.FLOAT: np.float32, T.INT32: np.int32, T.INT64: np.int64}[dtype]
            arr = np.asarray(val, dtype=np_dtype)
            literals[key] = store(f'{prefix}_c{len(literals)}', arr)
        return literals[key]

    zero_f = literal(0.0, T.FLOAT)
    one_f = literal(1.0, T.FLOAT)
    neg_inf = literal(-math.inf, T.FLOAT)
    zero_i32 = literal(0, T.INT32)
    scale_f = literal(float(scale_val), T.FLOAT) if scale_val is not None else None

    if steps > 1:
        y_min, y_max, x_min, x_max, area, packed_boxes = _box_geometry(
            emit, literal, boxes_name, 1, (boxes,), boxes, center=0)
        box_ids = store(f'{prefix}_box_ids', np.arange(boxes, dtype=np.int64))

    cur_scores = scores_name
    # Strict '>' excludes both <= score_threshold and -inf/NaN, so every active
    # candidate strictly exceeds the -inf sentinel used for ArgMax masking.
    active = emit('Greater', cur_scores, score_thresh)
    sel_indices, sel_scores, sel_valid = [], [], []
    direct_out = steps == 1 and limit == 1

    for step in range(steps):
        masked = emit('Where', active, cur_scores, neg_inf)
        best = emit('ArgMax', masked, axis=0, keepdims=1)
        best_score = emit('Gather', masked, best, axis=0)
        has_active = emit('Greater', best_score, score_thresh)

        idx_dst = indices_name if direct_out else None
        sel_indices.append(emit('Where', has_active, emit('Cast', best, to=T.INT32), zero_i32, dst=idx_dst))
        if scores_out:
            sel_scores.append(emit('Where', has_active, best_score, zero_f,
                                   dst=scores_out[0] if direct_out else None))
        sel_valid.append(emit('Cast', has_active, to=T.INT32))

        if step + 1 == steps:
            break

        win = emit('Reshape', emit('Gather', packed_boxes, best, axis=0), literal((5,)))
        wy_min, wy_max, wx_min, wx_max, w_area = (
            emit('Slice', win, literal((k,)), literal((k + 1,)), literal((0,)))
            for k in range(5)
        )
        pos_inter, raw_iou = _iou(nodes, emit, zero_f, one_f,
                                  wy_min, wy_max, wx_min, wx_max, w_area,
                                  y_min, y_max, x_min, x_max, area)
        iou = emit('Where', pos_inter, raw_iou, zero_f)
        # LiteRT uses an inclusive cutoff even for Gaussian suppression.
        overlap = emit('GreaterOrEqual', iou, iou_thresh)
        is_winner = emit('Equal', box_ids, best)
        keep = emit('Not', emit('Or', is_winner, overlap))
        if scale_f is not None:
            decay = emit('Exp', emit('Mul', emit('Mul', scale_f, iou), iou))
            weight = emit('Where', pos_inter, decay, one_f)
            cur_scores = emit('Mul', cur_scores, weight)
            active = emit('And', emit('And', active, keep), emit('Greater', cur_scores, score_thresh))
        else:
            active = emit('And', active, keep)

    if not direct_out:
        if steps < limit:
            pad = literal((limit - steps,))
            sel_indices.append(emit('Expand', zero_i32, pad))
            if scores_out:
                sel_scores.append(emit('Expand', zero_f, pad))
        emit('Concat', *sel_indices, axis=0, dst=indices_name)
        if scores_out:
            emit('Concat', *sel_scores, axis=0, dst=scores_out[0])

    if steps == 1:
        emit('Squeeze', sel_valid[0], literal((0,)), dst=valid_name)
    else:
        valid_vec = emit('Concat', *sel_valid, axis=0)
        emit('ReduceSum', valid_vec, literal((0,)), keepdims=0, dst=valid_name)
