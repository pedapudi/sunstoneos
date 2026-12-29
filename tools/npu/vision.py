"""Build one native image graph from lowered convolutions and plane copies."""
import struct
import subprocess


def elements(port):
    width, height, channels = struct.unpack_from('<3I', port, 4)
    return width * height * channels


class Vision:
    def __init__(self):
        self.program = bytearray()
        self.steps = self.kernels = self.links = 0
        self.previous = None
        self.residual = 0

    def conv(self, fields, src, dst, *, consume=True, whole=True, pitch=0):
        """Connect whole adjacent images in a branch with fixed pool offsets."""
        layer = Layer(fields)
        if len(fields[7]) != 192 or not fields[24]:
            raise ValueError('expected a single convolution')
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

    def _emit(self, src, dst, descriptor, coeff, *, src_pitch=0, dst_pitch=0, height=0, halo=0):
        self.program.extend(struct.pack('<7I', src, dst, len(coeff), src_pitch, dst_pitch, height, halo))
        self.program.extend(descriptor)
        self.program.extend(coeff)
        self.steps += 1
        self.kernels += 1

    def chain(self, layers, add=None):
        """Emit each private band in order. Only its two ends touch DRAM."""
        self.previous = None
        src = 0
        for first, last, height in partition(layers):
            group = layers[first:last]
            a, b = group[0], group[-1]
            final = last == len(layers)
            # Reuse the space below the input if the result fits there.
            dst = 0
            if first and not final and b.size > src:
                dst = align(src + a.image)
            if len(a.fields[7]) != 192:
                self.channels(a.fields, src, dst)
            else:
                # A residual needs the projection's input and rounded
                # result together, only for the rows of the current band.
                merge = final and add and len(group) > 1 and not b.pooled
                if merge:
                    rows = height or b.rows
                    span = min(b.height, (rows - 1) * b.stride + b.kernel) if height else b.height
                    merge = align(span * b.input_row) + align(rows * b.output_row) + b.cache <= SPACE
                self._bands(group, height, src, dst, not first, final, add if merge else None)
            src = dst

    def _bands(self, layers, height, src, dst, external_input, external_output, add=None):
        tail = layers[-1]
        # Zero keeps the original descriptors. A single clipped band
        # can produce every row when the last stride skips an input row.
        step = height or tail.rows
        for begin in range(0, tail.rows, step):
            lo, hi = begin, min(begin + step, tail.rows)
            steps = []
            for layer in reversed(layers):
                # Immediately preceding pixels that contribute to [lo, hi).
                left = lo * layer.stride - layer.pad
                right = (hi - 1) * layer.stride - layer.pad + layer.kernel
                lo, hi = max(0, left), min(layer.height, right)
                steps.append((hi - lo, (lo - left) | ((right - hi) << 1)))
            tiled = bool(height)
            for j, (layer, (span, halo)) in enumerate(zip(layers, reversed(steps))):
                first, last = j == 0, j + 1 == len(layers)
                write = last and not add
                self._emit(src + lo * layer.width if first else RING,
                           dst + begin * tail.cols if write else RING,
                           layer.fields[7], layer.fields[24],
                           src_pitch=layer.width * layer.height if first and tiled else 0,
                           dst_pitch=tail.cols * tail.rows if write and tiled else 0,
                           height=span if tiled else 0,
                           halo=(halo if tiled else 0) | (4 if first and external_input else 0)
                                | (8 if write and external_output else 0)
                                | (16 if last and add else 0))
                self.links += not write
            if add:
                self.program.extend(struct.pack('<7I', RING, begin * tail.cols, 0, 0, 0, 0, 0))
                self.program.extend(add[7])
                self.residual = 1 + struct.unpack_from('<I', add[2], 44)[0]
                self.steps += 1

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
        self.program.extend(struct.pack('<7I', src, dst, 0, count, plane, plane, pitch))
        self.steps += 1

    def compile(self, compiler, input_scale, output_scale, output_rank):
        header = struct.pack('<7I', self.steps, self.kernels, self.links,
                             input_scale, output_scale, output_rank, self.residual)
        return subprocess.check_output([compiler, 'compile', 'vision'], input=header + self.program)


# Native graphs reserve the low 96 KiB for the command processor.
SPACE = (512 - 96) * 1024
RING = 0xffffffff


def align(n):
    return (n + 255) & ~255


class Layer:
    """Geometry of a convolution before placing it in device memory."""
    def __init__(self, fields, height=None):
        self.fields = fields
        self.width, rows, inputs = struct.unpack_from('<3I', fields[1], 4)
        self.cols, self.rows, channels = struct.unpack_from('<3I', fields[2], 4)
        if not channels:  # A flattened projection is a vector of channel codes.
            self.cols, channels = 1, self.cols
        self.height = height or rows
        self.short = self.height != rows
        d = struct.unpack_from('<48I', fields[7])
        self.kernel = d[0] >> 2 & 15
        self.pad = -(d[2] >> 3) & 7
        self.stride = 1 + (d[20] >> 30 & 1)
        self.pooled = bool(d[31] & 4)
        self.band = self.kernel in (1, 3) and self.kernel >= self.stride and not self.pooled
        if height:
            if (height - rows) % self.stride or height < rows or not self.band:
                raise ValueError('short filter bank changed stride or padding')
            self.rows += (height - rows) // self.stride
        self.input_row = self.width * inputs
        self.output_row = self.cols * channels
        self.image = self.input_row * self.height
        self.size = self.output_row * self.rows
        self.cache = d[12] - d[11]
        # A one-row coefficient seed can grow to several spatial tiles.
        if self.short:
            self.cache = max(self.cache, align(len(fields[24]) + 3 * 64))
        self.cost = len(fields[24]) + len(fields[7])
        self.work = self.output_row * self.kernel**2 * (d[0] >> 6 & 16383)
        self.refill = self.image
        if not self.short and inputs == (d[0] >> 6 & 16383) and self.width * self.height > 256:
            k = self.kernel - 1
            area = ((d[4] >> 18 & 127) + k) * ((d[4] >> 25) + k)
            if not k:
                area = max(area, 64 * (32 // (d[0] >> 20 & 127)))
            self.refill = min(self.image, 2 * ((area + 15) & ~15) * inputs)


def fits(incoming, a, b):
    """A live input and output occupy opposite ends of the image cache."""
    return align(incoming) + align(a.size) + max(a.cache, b.cache) <= SPACE


# Rank extra arithmetic against off-chip transfers at the architectural
# peak ratio (eight arrays, 64 lanes, dot product of three, 16-byte bus).
# This assumes one beat per NN clock. It does not predict elapsed time.
MAC_PER_BYTE = 8 * 64 * 3 // 16


def partition(layers):
    """Choose cuts through a private chain, retaining one best path per end.

    Extend each possible start through every feasible successor. Propagate
    the largest full-width band through each receptive field. A cut costs
    a write and read. Each seam reloads filters and repeats halo work.
    """
    best = [(0, 0)] + [None] * len(layers)
    previous = [None] * len(best)
    for i, layer in enumerate(layers):
        if best[i] is None:
            continue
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
            overlap = max(0, a.kernel - a.stride)
            seam += MAC_PER_BYTE * a.cost + overlap * marginal
            marginal = a.stride * marginal + a.work
            n = (a.rows + rows - 1) // rows
            if not a.short or j > i:
                spill = 0 if j+1 == len(layers) else 2 * a.size
                cost = (best[i][0] + MAC_PER_BYTE * spill + (n - 1) * seam,
                        best[i][1] + n * (j + 1 - i))
                if best[j+1] is None or cost < best[j+1]:
                    best[j+1] = cost
                    previous[j+1] = i, j+1, (a.rows + n - 1) // n if clipped else 0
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
