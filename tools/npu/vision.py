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

    def conv(self, fields, src, dst, *, consume=True, whole=True, reuse=False, pitch=0):
        descriptor, coeff = fields[7], fields[24]
        if len(descriptor) != 192 or not coeff:
            raise ValueError('expected a single convolution')
        # A private edge can stay in SRAM if both images and the larger
        # kernel cache fit together. The C encoder rechecks the placement.
        lo, hi, base, end = struct.unpack_from('<4I', descriptor, 44)
        if self.previous and consume and whole:
            offset, output, size, prev_end, cache = self.previous
            # Flatten can change the view of the same bytes. A partial
            # producer, such as one branch of a join, cannot feed a ring.
            fits = prev_end + end - base + max(hi - lo, cache) <= 512 * 1024
            if output == src and size == elements(fields[1]) and fits:
                struct.pack_into('<I', self.program, offset + 4, 0xffffffff)
                src = 0xffffffff
                self.links += 1
                if reuse:
                    dst = 0
        self.previous = ((len(self.program), dst, elements(fields[2]), end, hi - lo)
                         if whole and not pitch else None)
        self._emit(src, dst, descriptor, coeff, dst_pitch=pitch)
        return dst

    def _emit(self, src, dst, descriptor, coeff, *, src_pitch=0, dst_pitch=0, height=0, skip_top=False):
        self.program.extend(struct.pack('<7I', src, dst, len(coeff), src_pitch, dst_pitch, height, skip_top))
        self.program.extend(descriptor)
        self.program.extend(coeff)
        self.steps += 1
        self.kernels += 1

    @staticmethod
    def strip_size(point, depth, *, linear=False):
        """Output rows per strip, or zero to keep whole images."""
        width, height, inputs = struct.unpack_from('<3I', point[1], 4)
        channels, = struct.unpack_from('<I', point[2], 12)
        if (width | height) & 1:
            return 0
        if (struct.unpack_from('<3I', point[2], 4) != (width, height, channels)
                or struct.unpack_from('<3I', depth[1], 4) not in
                ((width, height, channels), (width, 3, channels))):
            raise ValueError('mismatched pointwise and depthwise strip geometry')
        # Two independent 256-byte allocations round up by at most 255 each.
        caches = [hi - lo for lo, hi in
                  (struct.unpack_from('<2I', f[7], 44) for f in (point, depth))]
        space = 416*1024
        rows = (space - max(caches) - 2*255) // (width * (inputs + channels))
        hidden = width * height * channels
        image = width * height * inputs
        whole = ((image + 255) & ~255) + ((hidden + 255) & ~255)
        if whole + max(caches) <= space or rows < 3:
            return 0
        outputs = height // 2
        # Balance strips after reserving the extra row at each interior seam.
        limit = (rows - 1) // 2
        count = (outputs + limit - 1) // limit
        if linear and hidden + caches[1] <= space:
            # Strips trade one hidden write/read for up to two lost SRAM
            # edges plus an extra halo read and filter reload per seam.
            edges = image + hidden // 4
            extra = width * inputs + len(point[24]) + len(depth[24])
            if 2 * (hidden - edges) <= (count - 1) * extra:
                return 0
        return (outputs + count - 1) // count

    def strips(self, point, depth, src, dst):
        """Lower an internal pointwise expansion and 3x3 depthwise downsample.

        The caller supplies stride two and one leading pad on each axis.
        Each strip recomputes its upper halo so it needs no previous ring.
        """
        size = self.strip_size(point, depth)
        if not size:
            return False
        width, height = struct.unpack_from('<2I', point[1], 4)
        outputs = height // 2
        # Output rows [a,b) read [max(0,2a-1),2b).
        self.previous = None
        for start in range(0, outputs, size):
            end = min(start + size, outputs)
            top = max(0, 2*start - 1)
            span = 2*end - top
            self._emit(src + top*width, 0xffffffff, point[7], point[24],
                       src_pitch=width*height, height=span)
            self._emit(0xffffffff, dst + start*(width//2), depth[7], depth[24],
                       dst_pitch=outputs*(width//2), height=span, skip_top=start != 0)
            self.links += 1
        return True

    def copy(self, src, dst, count, plane, pitch):
        self.previous = None
        self.program.extend(struct.pack('<7I', src, dst, 0, count, plane, plane, pitch))
        self.steps += 1

    def compile(self, compiler, input_scale, output_scale, output_rank):
        header = struct.pack('<6I', self.steps, self.kernels, self.links,
                             input_scale, output_scale, output_rank)
        return subprocess.check_output([compiler, 'compile', 'vision'], input=header + self.program)
