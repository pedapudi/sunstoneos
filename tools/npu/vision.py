"""Build a native image graph from convolutions, pools and plane copies."""
from collections import Counter
import struct
import subprocess

from graph_pack import sections_of


def try_encode(compiler, cmd, data):
    """An unsupported layout returns 1. Propagate process failures."""
    result = subprocess.run([compiler, *cmd], input=data, capture_output=True)
    if result.returncode == 1:
        return None
    result.check_returncode()
    return result.stdout


def elements(port):
    width, height, channels = struct.unpack_from('<3I', port, 4)
    return width * height * channels


class Vision:
    def __init__(self):
        self.program = bytearray()
        self.steps = self.kernels = self.links = self.pieces = 0
        self.previous = None
        self.residual = 0

    def conv(self, fields, src, dst, *, consume=True, whole=True, pitch=0):
        if len(fields[7]) != 192 or not fields[24]:
            raise ValueError('expected a single convolution')
        layer = Layer(fields)
        if self.previous and consume and whole:
            offset, output, previous, incoming = self.previous
            if (output == src and previous.size == layer.image and
                    fits(incoming, previous, layer)):
                struct.pack_into('<I', self.program, offset + 4, RING)
                src = RING
                self.links += 1
        incoming = layer.image if src == RING else layer.refill
        self.previous = ((len(self.program), dst, layer, incoming) if whole and not pitch else None)
        self._emit(src, dst, fields[7], fields[24], dst_pitch=pitch)
        return dst

    def _emit(self, src, dst, descriptor, coeff, *, src_pitch=0, dst_pitch=0, height=0, flags=0):
        self.program.extend(struct.pack('<7I', src, dst, len(coeff), src_pitch, dst_pitch, height, flags))
        self.program.extend(descriptor)
        self.program.extend(coeff)
        self.steps += 1
        self.kernels += bool(coeff)

    def chain(self, layers, add=None, *, secondary=False, src=0, result=0, live=None,
              external_input=True, external_output=True):
        """Emit each private band in order. Only its two ends touch DRAM."""
        self.previous = None
        if live is None:
            live = {}
        paths = partition(layers)
        resident = False
        for index, (first, last, height) in enumerate(paths):
            group = layers[first:last]
            a, b = group[0], group[-1]
            final = last == len(layers)
            dst = result if final else allocate(live, b.size)
            if len(a.fields[7]) != 192:
                self.channels(a.fields, src, dst)
            else:
                # A residual needs the projection's input and rounded
                # result together, only for the rows of the current band.
                # A linked Add verifies its projection against a single
                # complete feeder. A banked feeder has several writers.
                merge = (final and add and len(group) > 1 and not b.pooled and
                         (height or len(group) == 2 or not group[-2].groups))
                if merge:
                    rows = height or b.rows
                    span = min(b.height, (rows - 1) * b.stride + b.kernel) if height else b.height
                    merge = align(span * b.input_row) + align(rows * b.output_row) + b.cache <= SPACE
                # A tiled prefix can hand its entire result to the next
                # group if the latter can consume a complete SRAM image.
                ends = None
                if height and not final:
                    _, end, next_height = paths[index+1]
                    following = layers[last]
                    # The final reader of the assembled image frees that
                    # high ring before the next kernel needs its filters.
                    if (not next_height and end > last+1 and
                            align(b.size) + align(following.size) + following.cache <= SPACE):
                        ends = retain(group, height)
                self._bands(group, height, RING if resident else src, RING if ends else dst,
                            not first and external_input, final and external_output, add if merge else None, ends,
                            secondary=secondary)
                resident = bool(ends)
            if first:
                del live[src]
            src = dst

    def _bands(self, layers, height, src, dst, external_input, external_output, add=None, ends=None, *, secondary=False):
        tail = layers[-1]
        # Zero keeps the original descriptors. A single clipped band
        # can produce every row when the last stride skips an input row.
        step = height or tail.rows
        begin = 0
        if ends:
            self.pieces += len(ends)-1
        for stop in ends or range(step, tail.rows + step, step):
            lo, hi = begin, min(stop, tail.rows)
            steps = []
            for layer in reversed(layers):
                # Immediately preceding pixels that contribute to [lo, hi).
                left = lo * layer.stride - layer.pad
                right = (hi - 1) * layer.stride - layer.pad + layer.kernel
                lo, hi = max(0, left), min(layer.height, right)
                steps.append((hi - lo, (lo - left) | ((right - hi) << 2)))
            tiled = bool(height)
            for j, (layer, (span, halo)) in enumerate(zip(layers, reversed(steps))):
                first, last = j == 0, j + 1 == len(layers)
                if layer.groups and not (tiled or first or last):
                    for fields in layer.groups:
                        # All banks write one ring. Bits above the seven
                        # band flags hold its full size in 256-byte units.
                        self._emit(RING, RING, fields[7], fields[24],
                                   flags=align(layer.size) // 256 << 7)
                        self.links += 1
                    continue
                write = last and not add
                self._emit(src + lo * layer.width if first else RING,
                           dst + begin * tail.cols if write and dst != RING else RING,
                           layer.fields[7], layer.fields.get(24, b''),
                           src_pitch=layer.width * layer.height if first and tiled else 0,
                           dst_pitch=tail.cols * tail.rows if write and tiled else 0,
                           height=span if tiled else 0,
                           flags=(halo if tiled else 0) | (16 if first and external_input else 0)
                                | (32 if write and external_output else 0)
                                | (64 if last and add else 0)
                                | (align(tail.size) // 256 << 7 if first and ends else 0))
                self.links += not write
            if ends and stop == tail.rows:
                self.links += 1
            if add:
                self._emit(RING, begin * tail.cols, add[7], b'', flags=16 if secondary else 0)
                fmt, zero = struct.unpack_from('<I12xi', add[2], 28)
                self.residual = 1 + zero + (128 if fmt == 3 else 0)
            begin = stop

    def strips(self, point, depth, src, dst):
        """The two-filter downsampling branch in a shuffled image."""
        a = Layer(point)
        b = Layer(depth, a.rows)
        plan = partition([a, b])
        # A whole pair can also feed its successor in SRAM. Leave it
        # on conv()'s normal path, which keeps that edge available.
        if len(plan) != 1 or not plan[0][2]:
            return False
        self.previous = None
        self._bands([a, b], plan[0][2], src, dst, False, False)
        return True

    def channels(self, fields, src, dst):
        """Place a split convolution between two complete pool tensors."""
        # No single launch consumes or produces an exclusive SRAM edge.
        self.previous = None
        width, height, channels = struct.unpack_from('<3I', fields[2], 4)
        descriptors = struct.iter_unpack('192s', fields[7])
        banks = struct.iter_unpack('<2I', fields[23])
        first = 0
        for (descriptor,), (offset, size) in zip(descriptors, banks, strict=True):
            count = struct.unpack_from('<I', descriptor, 16)[0] & 16383
            self._emit(src, dst + first * width * height, descriptor, fields[24][offset:offset+size])
            first += count
        if first != channels:
            raise ValueError('incomplete convolution filter bank')
        return dst

    def copy(self, src, dst, count, plane, pitch):
        self.previous = None
        self.program.extend(struct.pack('<7I', src, dst, 0xffffffff, count, plane, plane, pitch))
        self.steps += 1

    def compile(self, compiler, input_scale, output_scale, output_rank, *, rgb=False, optional=False):
        header = struct.pack('<9I', self.steps, self.kernels, self.links,
                             input_scale, output_scale, output_rank, self.residual, self.pieces, rgb)
        data = header + self.program
        if optional:
            return try_encode(compiler, ['compile', 'vision'], data)
        return subprocess.check_output([compiler, 'compile', 'vision'], input=data)


# The target reserves the first 96 KiB of on-chip SRAM for image streaming.
SRAM_END = 512 * 1024
SPACE = SRAM_END - 96 * 1024
RING = 0xffffffff


def align(n):
    return (n + 255) & ~255


def pad_skips(compiler, stages, ports, uses):
    """Share a channel-padded skip with a private residual projection."""
    prepared = {}
    for i, (add, _) in enumerate(stages):
        if i < 3 or add[1] not in ('add-i8', 'add-u8') or add[2] == 'shape':
            continue
        signed = add[1] == 'add-i8'
        kind = 'conv-i8' if signed else 'conv'
        border = 'channels' + add[1][-3:]
        # The pad may precede or follow the projection. Expose the same
        # input to both Add and the first filter, preserving Add port order.
        end = i - (stages[i-1][0][1] == border)
        start = end
        while (start and stages[start-1][0][1] == kind and uses[ports[start-1][-1]] == 1
               and (start == end or ports[start-1][-1] == ports[start][0])):
            start -= 1
        skip = end if end < i else start-1
        if (end - start < 2 or skip < 0 or stages[skip][0][1] != border
                or stages[end-1][0][-1] in ('maxpool', 'maxpool3')):
            continue
        x, y = ports[skip]
        pad, _ = stages[skip]
        cmd, data = stages[start]
        if (uses[x] != 2 or uses[y] != 1 or ports[start][0] != x
                or set(ports[i][:-1]) != {y, ports[end-1][-1]}
                or cmd[10 if signed else 12:] != ['1', '0', '1']
                or cmd[2:5] != pad[2:5] or cmd[6:8] != pad[7:9] or pad[8] != pad[9]):
            continue
        w, h, inputs, outputs = map(int, cmd[2:6])
        left, right = map(int, pad[5:7])
        extra = left + right
        # Widening adds weights, input reads and MACs. A fused Add avoids
        # writing and reading the projected image at the end of the chain.
        cost = w*h*outputs + (outputs + w*h)*MAC_PER_BYTE
        if not extra or inputs + extra >= 1 << 14 or extra*cost >= 2*w*h*(inputs + extra)*MAC_PER_BYTE:
            continue
        # A weight at its zero point contributes nothing to either the
        # accumulator or the input-zero correction folded into the bias.
        zero = bytes([0 if signed else int(cmd[9])])
        weights = b''.join(zero*left + data[j:j+inputs] + zero*right
                           for j in range(0, inputs*outputs, inputs))
        payload = weights + data[inputs*outputs:]
        candidate = [*cmd[:4], str(inputs + extra), *cmd[5:]]
        model = try_encode(compiler, candidate, payload)
        if not model or len(sections_of(model)[7]) != 192:
            continue
        result = ports[start][-1]
        prepared[result] = model
        stages[start] = candidate, payload
        ports[start] = [y, result]
        if skip == end:
            stages.insert(start, stages.pop(skip))
            ports.insert(start, ports.pop(skip))
        uses[x], uses[y] = 1, 2
    return prepared


def padded_filter(compiler, previous, pad):
    """Absorb a border of zero-valued channels into a private producer."""
    cmd, data = previous
    signed = cmd[1] == 'conv-i8'
    start = 10 if signed else 12
    if (cmd[1] != ('conv-i8' if pad[1] == 'channels-i8' else 'conv')
            or len(cmd) != start + 3 or cmd[start:] != ['1', '0', '1']
            or cmd[2:4] != pad[2:4] or cmd[5] != pad[4]
            or cmd[start-2:start] != pad[7:9] or pad[8] != pad[9]):
        return
    w, h, inputs, outputs = map(int, cmd[2:6])
    left, right = map(int, pad[5:7])
    extra = left + right
    # Compare the extra MACs and parameter reads with exporting and
    # reading back the original activation, even before a residual Add.
    cost = w*h*inputs + (inputs + (8 if signed else 4))*MAC_PER_BYTE
    # Only a single descriptor can feed the existing SRAM chain.
    if not extra or outputs + extra >= 1 << 14 or extra*cost >= 2*w*h*outputs*MAC_PER_BYTE:
        return
    # A kernel full of its weight zero-point with zero bias produces
    # exactly the output zero code. Reuse a valid scale for empty rows.
    split = inputs*outputs
    if len(data) != split + (8 if signed else 4)*outputs:
        return
    row = bytes([0 if signed else int(cmd[9])])*inputs
    bias = data[split:split+4*outputs]
    payload = row*left + data[:split] + row*right + bytes(4*left) + bias + bytes(4*right)
    if signed:
        scales = data[split+4*outputs:]
        payload += scales[:4]*left + scales + scales[:4]*right
    candidate = [*cmd[:5], str(outputs + extra), *cmd[6:]]
    model = try_encode(compiler, candidate, payload)
    if model and len(sections_of(model)[7]) == 192:
        return (candidate, payload), model

def allocate(live, size):
    """First free span in the shared external pool."""
    base = 0
    for start, length in sorted(live.items()):
        if base + size <= start:
            break
        base = max(base, align(start + length))
    live[base] = size
    return base


def image_regions(stages, ports, chains, uses, banks):
    """Find closed regions without cutting an existing private chain."""
    # A value used outside the run can end a region or start the next
    # one. Count local readers before considering it as a private edge.
    candidates, readers = [], Counter()
    for start, end in reversed(chains):
        cmd = stages[start][0]
        conv = cmd[1] in ('conv', 'conv-i8')
        join = cmd[1] in ('concat-u8', 'concat-i8') and cmd[4:6] == ['1', '4']
        args, y = ports[start][:-1], ports[end-1][-1]
        pool = cmd[1] in ('maxpool-u8', 'maxpool-i8')
        last = stages[end-1][0][1]
        if (not (conv or join or pool or cmd[1] in ('add-i8', 'channels-i8'))
                or cmd[1] == 'add-i8' and cmd[2] == 'shape'
                or (last != cmd[1] and (cmd[1], last) != ('conv-i8', 'classifier-i8'))
                or any(i in banks for i in range(start, end))):
            readers.clear()
            continue
        candidates.append((start, end, conv, args, y, readers.pop(y, None) == uses[y]))
        readers.update(args)

    regions, live = {}, Counter()
    for start, end, conv, args, y, private in reversed(candidates):
        if not live or any(x not in live for x in args):
            live.clear()
            if not conv:
                continue
            first, begin, branched = args[0], start, False
            live[first] = 0  # The public input can always be read again.
        # An internal Add needs two resident inputs. Never trade an
        # existing terminal skip for an external branch in this region.
        if stages[start][0][1] == 'add-i8' and first in args:
            live.clear()
            continue
        for x in args:
            if x != first:
                live[x] -= 1
                if not live[x]:
                    del live[x]
        # The output may escape. Every earlier result must be private.
        branched |= not conv
        if conv and branched and len(live) == 1:
            regions[begin] = end
        if private:
            live[y] = uses[y]
        else:
            live.clear()
    return regions


def place(roots, sizes, start, stop, count):
    """Assign storage in priority order, sharing it across disjoint lifetimes."""
    address = {}
    live = [Counter() for _ in range(count)]
    for x in roots:
        steps = live[start[x]:stop[x]+1]
        busy = Counter()
        for step in steps:
            busy |= step
        address[x] = allocate(busy, sizes[x])
        for step in steps:
            step[address[x]] = sizes[x]
    return address, live


def resident_tail(plan, sizes, slices, live, start, stop):
    """Find a closed suffix that can keep every fanout in SRAM."""
    cut, joined = len(plan), False
    for i in reversed(range(1, len(plan))):
        args, y, layers = plan[i]
        if not layers:
            joined = True
            continue
        x, = args
        root, offset = slices[y]
        if (x not in sizes or offset % 64 or x == root or
                any(len(a.fields[7]) != 192 for a in layers)):
            break
        # The first operation can refill from the external pool.
        if joined and y == root and len(live[i]) == 2 and stop[x] == i:
            cut = i
        if sum(map(align, live[i].values())) > SPACE:
            break
    if cut == len(plan):
        return cut, {}

    # Allocate downward from SRAM's end. The entry must leave room for
    # the external refill area. Other large images get priority next.
    roots = [x for x in sizes if start[x] >= cut]
    roots.sort(key=lambda x: (start[x] == cut, sizes[x]), reverse=True)
    at, held = place(roots, sizes, start, stop, len(plan))
    tail = {}
    for i in range(cut, len(plan)):
        args, y, layers = plan[i]
        if not layers:
            continue
        source, = args
        root, offset = slices[y]
        busy = held[i]
        src = 0 if i == cut else at[source] + align(sizes[source])
        for j, a in enumerate(layers):
            if j + 1 < len(layers):
                end = allocate(busy, align(a.size))
                base = dst = end + align(a.size)
            elif root in sizes:
                end = at[root]
                base = end + align(sizes[root])
                dst = base - offset
            else:
                base = end = dst = 0
            cache = a.cache
            if i == cut and not j:
                cache += a.refill_cache
            if max(base + align(n) for base, n in busy.items()) + cache > SPACE:
                return len(plan), {}
            tail[i, j] = src, dst, base, end
            if j:
                del busy[src - align(a.image)]
            src = dst
    return cut, tail


def resident_pad(compiler, cmd):
    """Copy signed channels and emit their real zero using one pointwise filter."""
    w, h, inputs, left, right = map(int, cmd[2:7])
    outputs = left + inputs + right
    # The two private images would otherwise be exported and read back.
    # Charge the full dense MAC count, weights, bias and per-output scale.
    cost = w*h*inputs*outputs + outputs*(inputs+8)*MAC_PER_BYTE
    if cmd[8] != cmd[9] or cost >= 2*w*h*(inputs+outputs)*MAC_PER_BYTE:
        return None
    weights = bytearray(inputs*outputs)
    weights[left*inputs:(left+inputs)*inputs:inputs+1] = bytes([1])*inputs
    weights += bytes(4*outputs) + struct.pack('<f', 1)*outputs
    candidate = ['compile', 'conv-i8', *cmd[2:5], str(outputs), *cmd[7:9], *cmd[7:9], '1', '0', '1']
    return try_encode(compiler, candidate, weights)


def residuals(compiler, payloads, stages, ports, tensors):
    """Place whole signed planes at the high end. The first filter
    refills once. Each skip stays live through its last reader."""
    start, stop, sizes = {}, {}, {}
    fields = [sections_of(p) for p in payloads]
    for i, ((cmd, _), (*args, y), f) in enumerate(zip(stages, ports, fields, strict=True)):
        if cmd[1] == 'channels-i8':
            model = resident_pad(compiler, cmd)
            if not model:
                return None
            fields[i] = f = sections_of(model)
        elif cmd[1] not in ('conv-i8', 'add-i8', 'classifier-i8'):
            return None
        if len(f[7]) != 192 or (i + 1 < len(ports) and tensors[y]['rank'] != '4'):
            return None
        if i + 1 < len(ports):
            start[y] = i
            sizes[y] = align(int(tensors[y]['bytes']))
        for x in args:
            if i and x not in start:
                return None
            stop[x] = i
    at, held = place(sorted(sizes, key=sizes.get, reverse=True), sizes, start, stop, len(ports))
    address = {x: SRAM_END - at[x] - sizes[x] for x in sizes}
    address[ports[0][0]] = address[ports[-1][-1]] = 0
    program = Vision()
    program.residual = RING
    for i, ((*args, y), f) in enumerate(zip(ports, fields, strict=True)):
        dst = address[y]
        cache = 0
        if len(args) == 1:
            layer = Layer(f)
            cache = layer.cache + (0 if i else layer.refill_cache)
        if max(base + size for base, size in held[i].items()) + cache > SPACE:
            return None
        # A full output starts at its own ring base. On Add the
        # now redundant base field supplies the second input.
        program._emit(address[args[0]], dst, f[7], f.get(24, b''), height=RING,
                      src_pitch=address[args[1]] if len(args) == 2 else dst,
                      dst_pitch=dst + sizes.get(y, 0))
        program.links += bool(i)
    ins, = struct.unpack_from('<I', fields[0][1], 40)
    outs, = struct.unpack_from('<I', fields[-1][2], 40)
    return program.compile(compiler, ins, outs, int(tensors[y]['rank']), optional=True)


def branches(compiler, payloads, stages, ports, tensors, uses, rgb):
    """Place private writers in their joint output. Keep other DAGs as linked jobs."""
    kinds = {cmd[1] for cmd, _ in stages}
    if 'add-i8' in kinds:
        return None if rgb else residuals(compiler, payloads, stages, ports, tensors)
    if kinds & {'channels-i8', 'classifier-i8'}:
        return None
    first, last = ports[0][0], ports[-1][-1]
    # image_regions has checked every use at the chain boundaries.
    # The linked jobs already agree on tensor shapes and quantization.
    filters, joins = {}, {}
    slices = {first: (first, 0)}
    for (cmd, _), (*args, y), payload in zip(stages, ports, payloads, strict=True):
        if tensors[y]['rank'] != '4':
            return None
        slices[y] = y, 0
        if cmd[1] in ('concat-u8', 'concat-i8'):
            if first in args:
                return None  # A copy inside the graph needs two pool operands.
            joins[y] = args
        else:
            filters[y] = sections_of(payload)

    # Resolve nested joins from the outside in. Each writer can fill one
    # slice directly, even if a later filter also reads that slice. Only
    # repeated appearances in joins require actual copies.
    copies = {}
    for y in reversed(joins):
        root, offset = slices[y]
        for x in joins[y]:
            if slices[x][0] == x:
                slices[x] = root, offset
            else:
                copies.setdefault(y, []).append((x, offset))
            offset += int(tensors[x]['bytes'])

    # Collapse private chains before assigning addresses. Their intermediate
    # images use SRAM or scratch space local to a single chain.
    plan = []
    i = 0
    while i < len(ports):
        x, y = ports[i][0], ports[i][-1]
        i += 1
        if y in joins:
            plan.append((joins[y], y, None))
            continue
        layers = [Layer(filters[y])]
        while i < len(ports) and uses[y] == 1 and ports[i][:-1] == [y] and ports[i][-1] in filters:
            y = ports[i][-1]
            layers.append(Layer(filters[y]))
            i += 1
        if ((x == first and len(layers[0].fields[7]) != 192) or
                (y == last and len(layers[-1].fields[7]) != 192)):
            return None
        plan.append(([x], y, layers))

    # A joined image lives from the first write to any slice through
    # the last read of any slice. Inputs and outputs coexist at a step.
    start, stop = {}, {}
    for i, (args, y, _) in enumerate(plan):
        if y != last:
            start.setdefault(slices[y][0], i)
        for x in args:
            stop[slices[x][0]] = i
    sizes = {x: int(tensors[x]['bytes']) for x in start}

    # Place large images first to limit fragmentation.
    address, live = place(sorted(sizes, key=sizes.get, reverse=True), sizes, start, stop, len(plan))
    address[first] = address[last] = 0

    def source(x):
        root, offset = slices[x]
        return address[root] + offset

    cut, tail = (len(plan), {}) if copies else resident_tail(plan, sizes, slices, live, start, stop)
    program = Vision()
    for i, (args, y, layers) in enumerate(plan):
        if i >= cut and layers:
            # UINT32_MAX in the height field marks whole, explicitly placed images.
            for j, a in enumerate(layers):
                src, dst, base, end = tail[i, j]
                entry = i == cut and not j
                program._emit(source(args[0]) if entry else SRAM_END - src,
                              SRAM_END - dst if dst else 0,
                              a.fields[7], a.fields.get(24, b''), height=RING,
                              src_pitch=SRAM_END - base if dst else 0,
                              dst_pitch=SRAM_END - end if dst else 0)
                program.links += not entry
        elif layers:
            x, = args
            program.chain(layers, src=source(x), result=source(y), live=live[i],
                          external_input=x == first, external_output=y == last)
        else:
            for arg, offset in copies.get(y, ()):
                width, height, channels, *_ = map(int, tensors[arg]['sizes'].split(','))
                dst = address[slices[y][0]] + offset
                program.copy(source(arg), dst, channels, width * height, width * height)
    input_scale, = struct.unpack_from('<I', filters[ports[0][-1]][1], 40)
    output_scale, = struct.unpack_from('<I', filters[last][2], 40)
    return program.compile(compiler, input_scale, output_scale, 4, rgb=rgb, optional=True)


class Layer:
    """Geometry of an image operation before placing it in device memory."""
    def __init__(self, fields, height=None):
        self.fields = fields
        self.groups = ()
        self.width, rows, inputs = struct.unpack_from('<3I', fields[1], 4)
        self.cols, self.rows, channels = struct.unpack_from('<3I', fields[2], 4)
        # A flattened projection consumes all spatial positions of an
        # image as channels of one pixel. Cutting its rows loses terms.
        flattened = struct.unpack_from('<I', fields[2])[0] == 2
        if flattened:
            self.cols, channels = 1, self.cols
        self.height = height or rows
        self.short = self.height != rows
        d = struct.unpack_from('<48I', fields[7])
        self.maximum = 24 not in fields
        self.kernel = 2 + (d[0] >> 29 & 1) if self.maximum else d[0] >> 2 & 15
        self.pad = (d[31] >> 5 & 3) if self.maximum else -(d[2] >> 3) & 7
        self.stride = 1 + ((d[31] >> 2 if self.maximum else d[20] >> 30) & 1)
        self.pooled = not self.maximum and bool(d[31] & 4)
        self.band = self.kernel >= self.stride and not (self.pooled or flattened)
        if height:
            if (height - rows) % self.stride or height < rows or not self.band:
                raise ValueError('short filter bank changed stride or padding')
            self.rows += (height - rows) // self.stride
        self.input_row = self.width * inputs
        self.output_row = self.cols * channels
        self.image = self.input_row * self.height
        self.size = self.output_row * self.rows
        self.cache = d[12] - d[11]
        self.refill_cache = d[14] - d[13]
        # A one-row coefficient seed can grow to several spatial tiles.
        if self.short:
            self.cache = max(self.cache, align(len(fields[24]) + 3 * 64))
        self.cost = len(fields.get(24, b'')) + len(fields[7])
        self.work = self.output_row * self.kernel**2 * (d[0] >> 6 & 16383)
        self.refill = self.image if self.short else min(self.image, d[14] - d[13])
        if not self.short and 24 in fields and inputs == (d[0] >> 6 & 16383) and self.width * self.height > 256:
            k = self.kernel - 1 + (self.pooled and d[0] >> 29 == 7)
            area = ((d[4] >> 18 & 127) + k) * ((d[4] >> 25) + k)
            if not k:
                area = max(area, 64 * (32 // (d[0] >> 20 & 127)))
            self.refill = min(self.refill, 2 * ((area + 15) & ~15) * inputs)

    def extend_seam(self, seam, marginal):
        """Cost of a new band boundary and of each additional output row."""
        overlap = max(0, self.kernel - self.stride)
        return (seam + self.cost * MAC_PER_BYTE + overlap * marginal,
                self.stride * marginal + self.work)

    def split_filters(self, compiler, cmd, data):
        """Keep both whole planes if each natural input pass fits separately."""
        space = SPACE - align(self.image) - align(self.size)
        # Planes up to four accumulator lines may stream all weights
        # in a single spatial tile after the C encoder reshapes them.
        if (self.short or self.pooled or self.kernel != 1 or self.stride != 1 or
                self.width * self.height <= 4 * 64 or cmd[1] != 'conv' or
                len(self.fields[7]) != 192 or not 2560 <= space < self.cache):
            return
        d = struct.unpack('<48I', self.fields[7])
        inputs, outputs = map(int, cmd[4:6])
        block = 8 * (d[0] >> 20 & 127)  # one hardware pass over the input
        if (not block or block >= outputs or d[22] & (1 << 17) or
                len(data) != outputs * (inputs + 4) or self.width * self.height * block % 256):
            return
        groups = []
        cache = 0
        for start in range(0, outputs, block):
            end = min(start + block, outputs)
            weights = data[start*inputs:end*inputs]
            biases = data[inputs*outputs+4*start:inputs*outputs+4*end]
            args = [*cmd[:5], str(end-start), *cmd[6:]]
            payload = try_encode(compiler, args, weights+biases)
            if not payload:
                return
            fields = sections_of(payload)
            if len(fields[7]) != 192:
                return
            part = Layer(fields)
            if part.cache > space:
                return
            groups.append(fields)
            cache = max(cache, part.cache)
        self.groups = groups
        self.group_cache = cache


def fits(incoming, a, b):
    """A live input and output occupy opposite ends of the image cache."""
    return align(incoming) + align(a.size) + max(a.cache, b.cache) <= SPACE


def banked(layers, first):
    """Consider whole-image chains independently of the clipped alternatives.

    Only interior layers can hold both rings. The last consumer must
    fit with its ordinary cache, even if it could split further on.
    """
    extra = 0
    for j in range(first, len(layers)-1):
        a, b = layers[j:j+2]
        if a.short or b.short or len(a.fields[7]) != 192 or len(b.fields[7]) != 192:
            break
        if a.size != b.image:
            raise ValueError('mismatched convolution edge')
        free = SPACE - align(a.refill if j == first else a.image) - align(a.size)
        split = j > first and a.groups
        if (a.group_cache if split else a.cache) > free:
            break
        if split:
            extra += len(a.groups) - 1
        if free >= b.cache:
            if extra:
                yield j+2, extra
        elif not b.groups or free < b.group_cache:
            break


# Rank extra arithmetic against off-chip transfers at the architectural
# peak ratio (eight arrays, 64 lanes, dot product of three, 16-byte bus).
# This assumes one beat per NN clock. It does not predict elapsed time.
MAC_PER_BYTE = 8 * 64 * 3 // 16


def retain(layers, height):
    """Keep the result of a tiled chain above its temporary image rings.

    Fix the first row and propagate the furthest legal end through each
    convolution. The clipped first and last windows can fit more rows.
    Every new seam repeats filters and halo work. Keep a spill if it costs less.
    """
    last = layers[-1]
    space = SPACE - align(last.size)
    # The writer needs one invariant coefficient stream. Pointwise
    # filters can repack across strips as accumulator grouping changes.
    if space <= 0 or len(layers) < 2 or last.kernel == 1:
        return None
    seam = 0
    marginal = layers[0].input_row * MAC_PER_BYTE
    for a in layers:
        seam, marginal = a.extend_seam(seam, marginal)
    n = (last.rows + height - 1) // height
    ends = []
    start = 0
    while start < last.rows:
        if (len(ends)+1-n)*seam >= 2*last.size*MAC_PER_BYTE:
            return None
        left = [start]
        for a in reversed(layers):
            left.append(max(0, left[-1]*a.stride - a.pad))
        right = layers[0].height
        for j, a in enumerate(layers):
            lo, row = left[-1-j], left[-2-j]
            # The full bottom edge alone can include trailing padding.
            right = a.rows if right == a.height else (right+a.pad-a.kernel)//a.stride + 1
            if j == len(layers)-1:
                if align((min(a.height, (right-1)*a.stride-a.pad+a.kernel)-lo)*a.input_row) + a.cache > space:
                    return None
                break
            free = space - max(a.cache, layers[j+1].cache)
            # h output rows need h*stride + halo input rows.
            halo = (row-1)*a.stride - a.pad + a.kernel - lo
            if right == a.rows and align((a.height-lo)*a.input_row) + align((right-row)*a.output_row) <= free:
                continue
            h = (free - halo*a.input_row) // (a.stride*a.input_row + a.output_row)
            if align((h*a.stride+halo)*a.input_row) + align(h*a.output_row) > free:
                h = (free - 2*255 - halo*a.input_row) // (a.stride*a.input_row + a.output_row)
            right = min(right, row+h)
            if right <= row:
                return None
        if right <= start or (right == last.rows and not start):
            return None
        ends.append(right)
        start = right
    return ends


def partition(layers):
    """Choose cuts through a private chain, retaining one best path per end.

    Extend each possible start through every feasible successor. Propagate
    the largest full-width band through each receptive field. A cut costs
    a write and read. Each seam reloads filters and repeats halo work.
    """
    best = [(0, 0)] + [None] * len(layers)
    previous = [None] * len(best)
    has_banks = any(a.groups for a in layers)
    for i, layer in enumerate(layers):
        if best[i] is None:
            continue
        def offer(end, seams, commands, height):
            spill = 0 if end == len(layers) else 2 * layers[end-1].size
            cost = best[i][0] + MAC_PER_BYTE * spill + seams, best[i][1] + commands
            if best[end] is None or cost < best[end]:
                best[end] = cost
                previous[end] = i, end, height

        if has_banks:
            for end, extra in banked(layers, i):
                offer(end, 0, end - i + extra, 0)
        limit = layer.height
        bandable = True
        clipped = False
        seam = 0
        marginal = layer.input_row * MAC_PER_BYTE
        for j in range(i, len(layers)):
            a = layers[j]
            multiple = len(a.fields[7]) != 192
            if multiple and i != j:
                break
            bandable &= a.band
            clipped |= a.short or limit < a.height
            if clipped and not bandable:
                break
            # Only a complete image receives both its top and bottom pad.
            rows = a.rows
            if limit < a.height:
                if limit < a.kernel:
                    break
                rows = 1 + (limit - a.kernel) // a.stride
            # One extra output row needs stride more input rows. The
            # overlap between two bands repeats all upstream work.
            seam, marginal = a.extend_seam(seam, marginal)
            n = (a.rows + rows - 1) // rows
            if not a.short or j > i:
                offer(j+1, (n-1)*seam, n*(j+1-i), (a.rows+n-1)//n if clipped else 0)
            if multiple or j+1 == len(layers):
                break
            b = layers[j+1]
            if a.size != b.image:
                raise ValueError('mismatched convolution edge')
            # A refill window can suffice for a whole external input.
            # A band always budgets its entire clipped source and result.
            if not clipped and fits(a.refill if j == i else a.image, a, b):
                limit = a.rows
            elif bandable:
                free = SPACE - max(a.cache, b.cache) - 2*255  # two rounded rings
                overlap = a.kernel - a.stride
                limit = min(rows, (free - overlap * a.input_row) //
                            (a.stride * a.input_row + a.output_row))
            else:
                break
    path = []
    end = len(layers)
    while end:
        if not previous[end]:
            raise ValueError('no row band fits the image cache')
        path.append(previous[end])
        end = previous[end][0]
    return path[::-1]
