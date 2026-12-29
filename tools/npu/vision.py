"""Build one native image graph from lowered convolutions and plane copies."""
import struct
import subprocess


class Vision:
    def __init__(self):
        self.program = bytearray()
        self.steps = self.kernels = self.pairs = 0
        self.previous = None

    def conv(self, fields, src, dst, *, consume=True, whole=True, reuse=False):
        descriptor, coeff = fields[7], fields[24]
        if len(descriptor) != 192 or not coeff:
            raise ValueError('expected a single convolution')
        # A private edge can stay in SRAM if both images and the larger
        # kernel cache fit together. The C encoder rechecks the placement.
        lo, hi, base, end = struct.unpack_from('<4I', descriptor, 44)
        if self.previous and consume and whole:
            offset, output, prev_end, cache = self.previous
            if output == src and prev_end + end - base + max(hi - lo, cache) <= 512 * 1024:
                struct.pack_into('<I', self.program, offset + 4, 0xffffffff)
                src = 0xffffffff
                self.pairs += 1
                if reuse:
                    dst = 0
        self.previous = ((len(self.program), dst, end, hi - lo)
                         if whole and src != 0xffffffff else None)
        self.program.extend(struct.pack('<3I', src, dst, len(coeff)))
        self.program.extend(descriptor)
        self.program.extend(coeff)
        self.steps += 1
        self.kernels += 1
        return dst

    def copy(self, src, dst, count, plane, pitch):
        self.previous = None
        self.program.extend(struct.pack('<7I', src, dst, 0, count, plane, plane, pitch))
        self.steps += 1

    def compile(self, compiler, input_scale, output_scale, output_rank):
        header = struct.pack('<6I', self.steps, self.kernels, self.pairs,
                             input_scale, output_scale, output_rank)
        return subprocess.check_output([compiler, 'compile', 'vision'], input=header + self.program)
