#!/usr/bin/env python3
"""Verify the PCO INT32_64 Phase 0 FTE hardware ownership and co-issue invariants.

In PowerVR Rogue main ALU groups, every INT32_64 Phase 0 instruction (main_op = 0b111:
IMADD32/IADD32/IMUL32/ADD64_32/IMADD64) executes on the 32/64-bit integer unit whose
upper-word/carry output drives the FTE feedthrough wire, overriding the IS0 -> FTE
external-source bypass. Because IMADD32 (which also encodes IADD32 and IMUL32) has no
logical FTE output, no instruction group with IMADD32 in Phase 0 may set IS0 or read
FTE downstream (e.g. via Phase 2 PCK independent S3 -> IS0 -> FTE -> IS3 co-issue).

This check compiles every compute program the SDK builds (all 12 gpu-layout shaders,
all 7 conformance compute programs, and the SDK/check OpenCL compute programs) and
verifies both the final PCO IR and the raw encoded USC instruction bytes.
"""
import argparse
from contextlib import ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]

PATCHES = (
    'sdk/mesa/pco-compute.patch',
    'sdk/mesa/pco-prefetch.patch',
    'sdk/mesa/pco-recurrence-unroll.patch',
    'sdk/mesa/pco-register-affinity.patch',
    'sdk/mesa/pco-float-groups.patch',
    'sdk/mesa/pco-shared-offsets.patch',
    'sdk/mesa/pco-general-groups.patch',
    'sdk/mesa/pco-fp16.patch',
    'sdk/mesa/pco-loop-coalesce.patch',
)

# (relative source path, compile.py profile, queue_program, inline_arguments)
PROGRAMS = (
    # All 12 GPU layout compute shaders and bandwidth probes
    ('shaders/gpu_layout_gemm_f32.cl',          4, True,  False),
    ('shaders/gpu_layout_gemm_i32_exact.cl',    4, True,  False),
    ('shaders/gpu_layout_gemm_i8_f32_exact.cl', 3, True,  False),
    ('shaders/gpu_layout_gemm_f16.cl',          3, True,  False),
    ('shaders/gpu_layout_gemm_f32_local.cl',    4, True,  False),
    ('shaders/gpu_layout_conv2d_f32.cl',        4, True,  False),
    ('shaders/gpu_layout_conv2d_i32_exact.cl',  4, True,  False),
    ('shaders/gpu_layout_conv2d_f16.cl',        4, True,  False),
    ('shaders/gpu_layout_elemwise_fma_f32.cl',  3, True,  False),
    ('shaders/gpu_layout_reduce_sum_f32.cl',    4, True,  False),
    ('shaders/gpu_layout_bw_probe.cl',          3, True,  False),
    ('shaders/gpu_layout_bw_probe_ld16.cl',     3, True,  False),
    # All 7 GPU conformance compute programs (tools/gpu-conformance.py)
    ('shaders/pvr_compute_probe.cl',            1, False, False),
    ('shaders/pvr_vector_add.cl',               1, False, False),
    ('shaders/pvr_vector_add_dispatch.cl',      2, False, False),
    ('shaders/pvr_vector_affine.cl',            1, False, False),
    ('shaders/pvr_vector_affine_dispatch.cl',   2, False, False),
    ('shaders/pvr_grid_transpose.cl',           3, False, False),
    ('shaders/pvr_grid_neighbor.cl',            3, False, False),
    # SDK/check OpenCL compute kernels exercising co-issue, FP16, prefetch, and local memory
    ('checks/pvr-compute-fp16.cl',              3, True,  False),
    ('checks/pvr-compute-fp32.cl',              3, True,  False),
    ('checks/pvr-compute-fp32-alu.cl',          3, True,  False),
    ('checks/pvr-compute-fp32-dense.cl',        3, True,  False),
    ('checks/pvr-compute-fp32-interleaved.cl',  3, True,  False),
    ('checks/pvr-compute-fp32-spaced.cl',       3, True,  False),
    ('checks/pvr-compute-integer-local.cl',     4, True,  False),
    ('checks/pvr-compute-linear-tiled.cl',      4, True,  False),
    ('checks/pvr-compute-dependent-load.cl',    3, True,  False),
    ('checks/pvr-indexed-smadd-mutation.cl',    4, True,  False),
    ('apps/accel-overlap/add4inline/vector_add4_inline.cl', 3, True, True),
)

CHECK_INPUTS = [
    'sdk/mesa/pco-compute.patch',
    'sdk/mesa/pco-prefetch.patch',
    'sdk/mesa/pco-recurrence-unroll.patch',
    'sdk/mesa/pco-register-affinity.patch',
    'sdk/mesa/pco-float-groups.patch',
    'sdk/mesa/pco-shared-offsets.patch',
    'sdk/mesa/pco-general-groups.patch',
    'sdk/mesa/pco-fp16.patch',
    'sdk/mesa/pco-loop-coalesce.patch',
    'tools/gpu-program-compile.py',
    'docs/designs/gpu-pco-coissue.md',
    'shaders/gpu_layout_gemm_f32.cl',
    'shaders/gpu_layout_gemm_i32_exact.cl',
    'shaders/gpu_layout_gemm_i8_f32_exact.cl',
    'shaders/gpu_layout_gemm_f16.cl',
    'shaders/gpu_layout_gemm_f32_local.cl',
    'shaders/gpu_layout_conv2d_f32.cl',
    'shaders/gpu_layout_conv2d_i32_exact.cl',
    'shaders/gpu_layout_conv2d_f16.cl',
    'shaders/gpu_layout_elemwise_fma_f32.cl',
    'shaders/gpu_layout_reduce_sum_f32.cl',
    'shaders/gpu_layout_bw_probe.cl',
    'shaders/gpu_layout_bw_probe_ld16.cl',
    'shaders/pvr_compute_probe.cl',
    'shaders/pvr_vector_add.cl',
    'shaders/pvr_vector_add_dispatch.cl',
    'shaders/pvr_vector_affine.cl',
    'shaders/pvr_vector_affine_dispatch.cl',
    'shaders/pvr_grid_transpose.cl',
    'shaders/pvr_grid_neighbor.cl',
    'checks/pvr-compute-fp16.cl',
    'checks/pvr-compute-fp32.cl',
    'checks/pvr-compute-fp32-alu.cl',
    'checks/pvr-compute-fp32-dense.cl',
    'checks/pvr-compute-fp32-interleaved.cl',
    'checks/pvr-compute-fp32-spaced.cl',
    'checks/pvr-compute-integer-local.cl',
    'checks/pvr-compute-linear-tiled.cl',
    'checks/pvr-compute-dependent-load.cl',
    'checks/pvr-indexed-smadd-mutation.cl',
    'apps/accel-overlap/add4inline/vector_add4_inline.cl',
]
GATE_RUNS = [['--output', '{output}']]

COMMON_RE = re.compile(r'\bs[0-5] = (?:(?:cf|sh|po)\d+|[^\s,]+\[idx[01]\])')
INT32_64_OPS = frozenset(('imadd32', 'iadd32', 'imul32', 'add64_32', 'imadd64'))
MESA_BUILD_OPTIONS = (
    '-Dbuildtype=release', '-Dvulkan-drivers=imagination', '-Dtools=[]',
    '-Dgallium-drivers=[]', '-Dopengl=false', '-Degl=disabled', '-Dglx=disabled',
    '-Dgles1=disabled', '-Dgles2=disabled', '-Dplatforms=[]', '-Dgbm=disabled',
    '-Dglvnd=disabled', '-Dllvm=enabled', '-Dshared-llvm=enabled',
    '-Dmesa-clc=enabled', '-Dprecomp-compiler=enabled', '-Dbuild-tests=false',
    '-Dvideo-codecs=[]', '-Dshader-cache=disabled', '-Dvalgrind=disabled',
    '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dxmlconfig=disabled',
    '--wrap-mode=nodownload',
)


def decode_src_block(buf, offset):
    """Return (byte_len, is0_mux_or_None) for an I_SRC block at buf[offset:]."""
    b0 = buf[offset]
    if (b0 & 0x80) == 0:
        return 1, None
    b1 = buf[offset + 1]
    sel = (b1 >> 7) & 1
    ext1 = (b1 >> 6) & 1
    if sel == 0 and ext1 == 0:
        return 3, (b1 >> 4) & 3
    if sel == 1 and ext1 == 0:
        return 2, None
    b2 = buf[offset + 2]
    ext2 = (b2 >> 7) & 1
    mux_lo = (b2 >> 5) & 3
    if sel == 1 and ext1 == 1 and ext2 == 0:
        return 3, mux_lo
    if sel == 1 and ext1 == 1 and ext2 == 1:
        b3 = buf[offset + 3]
        return 4, (((b3 >> 4) & 1) << 2) | mux_lo
    if sel == 0 and ext1 == 1 and ext2 == 0:
        return 4, mux_lo
    b4 = buf[offset + 4]
    mux3 = (((b4 >> 4) & 1) << 2) | mux_lo
    return (6 if (b4 & 0x04) else 5), mux3


def main_op_len(buf, offset):
    """Return byte length of one Main ALU Phase 0/1 instruction at buf[offset:]."""
    b0 = buf[offset]
    main_op = (b0 >> 5) & 7
    ext0 = (b0 >> 4) & 1
    if main_op <= 3:
        return 1
    if main_op == 4:  # sngl / upck / fred
        return 2 if ext0 else 1
    if main_op == 5:  # int8_16
        return 2 if ext0 else 1
    return 2 if ext0 else 1


def check_binary_groups(code, label):
    """Decode raw USC instruction groups and enforce INT32_64 FTE + packet bounds."""
    violations = []
    offset = 0
    gid = 0
    while offset < len(code):
        b0 = code[offset]
        da = (b0 >> 4) & 0xf
        words = (b0 & 0xf) or 16
        gbytes = words * 2
        if offset + gbytes > len(code):
            violations.append(f'{label} grp {gid}: truncated group at offset {offset}')
            break
        grp = code[offset:offset + gbytes]
        # Skip trailing 8-byte alignment padding sentinel (0xfN, 0xff, ...) emitted by pco_encode_align.
        if (b0 & 0xf0) == 0xf0 and len(grp) >= 2 and grp[1] == 0xff:
            offset += gbytes
            continue
        if gbytes > 32 or da > 15:
            violations.append(f'{label} grp {gid}: packet bounds len={gbytes} da={da}')

        ext = (grp[1] >> 7) & 1
        hdr_len = 3 if ext else 2
        alutype = ((grp[2] >> 5) & 3) if (ext and len(grp) >= 3) else 0
        if alutype == 0:  # PCO_ALUTYPE_MAIN
            oporg = (grp[1] >> 4) & 7
            # oporg: 0=p0, 1=p2, 2=be, 3=p0_p1, 4=p0_p2, 5=p0_p1_p2, 6=p0_p2_be, 7=p0_p1_p2_be
            has_p0 = oporg in (0, 3, 4, 5, 6, 7)
            has_p1 = oporg in (3, 5, 7)
            has_p2 = oporg in (1, 4, 5, 6, 7)
            has_be = oporg in (2, 6, 7)
            if has_p0:
                pos = da
                if has_p1:
                    pos += main_op_len(grp, pos)
                p0_b0 = grp[pos]
                p0_main_op = (p0_b0 >> 5) & 7
                p0_len = main_op_len(grp, pos)
                # I_INT32_64: main_op == 0b111, int32_64_op == bits[1:0] (0b10 = madd32)
                if p0_main_op == 7 and (p0_b0 & 3) == 2:
                    lo_off = pos + p0_len
                    lo_len, is0_mux = decode_src_block(grp, lo_off)
                    if is0_mux is not None and is0_mux != 0:
                        violations.append(
                            f'{label} grp {gid} (@0x{offset:x}): binary IMADD32 in Phase 0 with '
                            f'nonzero IS0 mux ({is0_mux}) in {grp.hex(" ")}'
                        )
                    # Check ISS byte if no backend op complicates upper-src presence
                    if not has_be:
                        cur = lo_off + lo_len
                        has_up = has_p1 or (is0_mux in (1, 2, 3))
                        if has_up and cur < len(grp):
                            up_len, _ = decode_src_block(grp, cur)
                            cur += up_len
                        if cur < len(grp):
                            iss = grp[cur]
                            is5 = (iss >> 6) & 3
                            is4 = (iss >> 4) & 3
                            is3 = (iss >> 2) & 3
                            is2 = (iss >> 1) & 1
                            is1 = iss & 1
                            if is5 == 3 or is4 == 3 or is3 == 3 or is2 == 1 or is1 == 1:
                                violations.append(
                                    f'{label} grp {gid} (@0x{offset:x}): binary IMADD32 in Phase 0 with '
                                    f'ISS=0x{iss:02x} reading FTE in {grp.hex(" ")}'
                                )
                    # Check Phase 2 ops (between hdr_len and da) for PCK_PROG or MOVC reading FTE
                    if has_p2 and not has_be:
                        p2_pos = hdr_len
                        while p2_pos < da:
                            op_b = grp[p2_pos]
                            mop = (op_b >> 5) & 7
                            e0 = (op_b >> 4) & 1
                            if mop == 6:  # MOVC / MOVWM
                                movw1 = (op_b >> 2) & 3
                                movw0 = op_b & 3
                                if movw0 == 3 or movw1 == 3:
                                    violations.append(
                                        f'{label} grp {gid} (@0x{offset:x}): binary IMADD32 in Phase 0 '
                                        f'with MOVC reading FTE in {grp.hex(" ")}'
                                    )
                                p2_pos += 2 if e0 else 1
                            elif mop == 7:  # TST
                                p2_pos += 2 if e0 else 1
                            elif mop == 4:  # PCK (2 bytes: byte 0 = 0x9c, byte 1 bit 7 = prog)
                                if p2_pos + 1 < da and ((grp[p2_pos + 1] >> 7) & 1):
                                    violations.append(
                                        f'{label} grp {gid} (@0x{offset:x}): binary IMADD32 in Phase 0 '
                                        f'with PCK_PROG reading FTE in {grp.hex(" ")}'
                                    )
                                p2_pos += 2
                            else:
                                break
        offset += gbytes
        gid += 1
    return gid, violations


def check_ir_groups(usc_text, label):
    """Verify PCO final IR groups for INT32_64 FTE ownership and co-issue safety."""
    if 'shader ir after passes:\n' not in usc_text:
        return 0, [f'{label}: missing "shader ir after passes:" in usc.log']
    ir = usc_text.rsplit('shader ir after passes:\n', 1)[1]
    for stop in ('\nCS shader:', '\nSUNSTONE_META', '\nshader ir '):
        if stop in ir:
            ir = ir.split(stop, 1)[0]
    lines = [l.strip() for l in ir.splitlines() if re.match(r'^\s+\d{4}:', l)]
    if not lines:
        return 0, [f'{label}: no grouped IR instructions found']

    violations = []
    for line in lines:
        if 'p0:' not in line:
            continue
        prefix = line.split(' p0:', 1)[0]

        # 1. INT32_64 Phase 0 FTE ownership invariant
        m_p0 = re.search(r'\bp0:\s*([a-z0-9_.]+)\s+([^;]+);', line)
        if m_p0:
            p0_base = m_p0.group(1).split('.')[0]
            if p0_base in INT32_64_OPS:
                declares_fte = bool(re.search(r'\bfte\b', m_p0.group(2)))
                uses_is0 = bool(re.search(r'\bis0\s*=', prefix))
                reads_fte = (
                    bool(re.search(r'\bis[1-5]\s*=\s*fte\b', prefix))
                    or bool(re.search(r'\b(?:p2_pck|p2_tst|p2_mov):[^;]*\bfte\b', line))
                )
                if not declares_fte and (uses_is0 or reads_fte):
                    violations.append(
                        f'{label}: IR INT32_64 Phase 0 ({m_p0.group(1)}) clobbers IS0/FTE in {line}'
                    )

        # 2. Multi-phase co-issue port and aliasing invariants
        is_multi = ('p1:' in line) or (
            'p2_pck:' in line and 'p2_tst:' not in line and 'p2_mov:' not in line
        )
        if not is_multi:
            continue
        if len(COMMON_RE.findall(prefix)) > 1:
            violations.append(f'{label}: >1 common-store/indexed source in {line}')
        wm = re.search(r'w0 = (r\d+), w1 = (r\d+)', line)
        if wm and 'p2_tst:' not in line and 'p2_mov:' not in line:
            w0, w1 = wm.groups()
            if w0 == w1:
                violations.append(f'{label}: duplicate writeback dest {w0} in {line}')
            regs = dict(re.findall(r'\b(s[0-5]) = (r\d+)\b', prefix))
            if 'p1:' in line and 'p2_pck:' not in line:
                if w0 in {regs.get(s) for s in ('s0', 's1', 's2')}:
                    violations.append(f'{label}: w0 ({w0}) aliases P0 source in {line}')
                if w1 in {regs.get(s) for s in ('s3', 's4', 's5')}:
                    violations.append(f'{label}: w1 ({w1}) aliases P1 source in {line}')
            elif 'p2_pck:' in line and 'is3 = fte' in prefix:
                if w0 in {regs.get(s) for s in ('s0', 's1', 's2')}:
                    violations.append(f'{label}: p2_pck w0 ({w0}) aliases P0 source in {line}')
                if w1 == regs.get('s3'):
                    violations.append(f'{label}: p0 w1 ({w1}) aliases p2_pck s3 in {line}')
    return len(lines), violations


def self_test_detectors():
    """Verify both binary and IR detectors reject the exact grp 0496 miscompile."""
    bad_ir = (
        'shader ir after passes:\n'
        '    0496: { s0 = r56, s1 = sc1, s2 = r13, s3 = r14, is0 = s3, is3 = fte, '
        'is4 = ft2, is5 = ft0 p0: imadd32 ft0, s0, s1, s2, _; '
        'p2_pck: pck.roundzero.s32 ft2, is3; w0 = r14, w1 = r56 }\n'
    )
    _, ir_v = check_ir_groups(bad_ir, 'selftest')
    assert ir_v, 'IR detector failed to reject synthetic IMADD32+FTE group'

    # Exact 14-byte USC encoding of grp 0496 from gemm_i8_f32_exact
    bad_bin = bytes.fromhex('57 c6 00 9c 47 e2 f8 41 20 4d 4e 2c 8e 78')
    _, bin_v = check_binary_groups(bad_bin, 'selftest')
    assert len(bin_v) >= 2, f'Binary detector expected both IS0 and ISS FTE errors, got {bin_v}'

    # Valid grp 0481: p0: fadd + p2_pck (is0=s3, is3=fte) must pass both checkers
    good_ir = (
        'shader ir after passes:\n'
        '    0481: { s0 = r29, s1 = sc64, s3 = r10, is0 = s3, is3 = fte, '
        'is4 = ft2, is5 = ft0 p0: fadd ft0, s0.flr, s1; '
        'p2_pck: pck.roundzero.s32 ft2, is3; w0 = r10, w1 = r24 }\n'
    )
    _, ir_ok = check_ir_groups(good_ir, 'selftest-ok')
    assert not ir_ok, f'IR detector rejected valid fadd+p2_pck: {ir_ok}'

    # Valid p0_p1_p2: imadd32 + p1: mbyp + p2_pck (is3=ft1, prog=0, no FTE) must pass
    good_imadd_pck = bytes.fromhex('58 d6 00 9c 47 87 e2 f5 41 00 42 5e 24 84 75 ff')
    _, bin_ok = check_binary_groups(good_imadd_pck, 'selftest-imadd-p1-pck')
    assert not bin_ok, f'Binary detector rejected valid imadd32+p1:mbyp+p2:pck (prog=0): {bin_ok}'

    # Invalid p0_p1_p2: same group with PCK_PROG bit (byte 1 bit 7 = 1 -> 0xc7) must fail
    bad_pck_prog = bytes.fromhex('58 d6 00 9c c7 87 e2 f5 41 00 42 5e 24 84 75 ff')
    _, bin_prog_v = check_binary_groups(bad_pck_prog, 'selftest-imadd-pck-prog')
    assert bin_prog_v, 'Binary detector failed to reject IMADD32 with PCK_PROG (byte 1 bit 7 = 1)'
    good_bin = bytes.fromhex('57 c6 00 9c 47 01 dd c0 22 4a 2c 8a 58 ff')
    _, bin_ok = check_binary_groups(good_bin, 'selftest-ok')
    assert not bin_ok, f'Binary detector rejected valid fadd+p2_pck: {bin_ok}'


def build_patched_mesa(scratch, out, host, env):
    """Build Mesa and the two compiler tools in private scratch."""
    archive = host['MESA_ARCHIVE']
    src = scratch / 'src'
    bld = scratch / 'build'
    src.mkdir()
    with archive.open('rb') as stream:
        archive_hash = hashlib.file_digest(stream, 'sha256').hexdigest()
        if archive_hash != host['MESA_SHA256']:
            raise RuntimeError(f'Mesa archive SHA-256 mismatch: {archive}')
        stream.seek(0)
        with tarfile.open(fileobj=stream) as tf:
            for member in tf:
                parts = Path(member.name).parts[1:]
                if parts:
                    member.name = str(Path(*parts))
                    tf.extract(member, src, filter='data')

    venv = host['PRODUCER_VENV']
    log_path = out / 'mesa-build.log'
    try:
        with log_path.open('w', buffering=1) as log:
            log.write(f'{archive_hash}  {archive}\n')
            for patch in PATCHES:
                data = (ROOT / patch).read_bytes()
                log.write(f'{hashlib.sha256(data).hexdigest()}  {patch}\n')
                subprocess.run(['patch', '--batch', '--forward', '--fuzz=0', '-p1'],
                               input=data, cwd=src, env=env, check=True, stdout=log, stderr=subprocess.STDOUT)
            subprocess.run([str(venv / 'bin/meson'), 'setup', str(bld), str(src), *MESA_BUILD_OPTIONS],
                           env=env, check=True, stdout=log, stderr=subprocess.STDOUT)
            subprocess.run([str(venv / 'bin/ninja'), '-C', str(bld), '-j5',
                            'src/compiler/clc/mesa_clc', 'src/imagination/pco/uscgen/pco_clc'],
                           env=env, check=True, stdout=log, stderr=subprocess.STDOUT)
    except subprocess.CalledProcessError as error:
        meson_log = bld / 'meson-logs/meson-log.txt'
        if meson_log.is_file():
            shutil.copyfile(meson_log, out / 'mesa-configure.log')
        raise RuntimeError(f'Mesa build failed. See {log_path}') from error
    return src, bld


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--mesa', type=Path, help='Optional existing Mesa source tree to test')
    parser.add_argument('--build', type=Path, help='Optional existing Mesa build tree to test')
    args = parser.parse_args()

    self_test_detectors()

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    host = runpy.run_path(str(ROOT / 'tools/gpu-vulkan.py'))
    venv = host['PRODUCER_VENV']
    env = {**host['producer_env'](), 'TMPDIR': tempfile.gettempdir(), 'PYTHONDONTWRITEBYTECODE': '1'}

    if bool(args.mesa) != bool(args.build):
        raise SystemExit('Specify both --mesa and --build, or neither')
    compile_program = runpy.run_path(str(ROOT / 'tools/gpu-program-compile.py'))['compile_program']
    with ExitStack() as stack:
        lock = os.open(out, os.O_RDONLY | os.O_DIRECTORY)
        stack.callback(os.close, lock)
        fcntl.flock(lock, fcntl.LOCK_EX)
        if args.mesa:
            mesa_src, mesa_bld = args.mesa.resolve(), args.build.resolve()
        else:
            scratch = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='sunstoneos-pco-mesa-')))
            mesa_src, mesa_bld = build_patched_mesa(scratch, out, host, {**env, 'TMPDIR': str(scratch)})
        check_env = {**env, 'PCO_COLOR': '0', 'PCO_DEBUG_PRINT': 'cs,internal'}
        return check_programs(out, mesa_src, mesa_bld, venv / 'bin/ninja', check_env, compile_program)


def check_programs(out, mesa_src, mesa_bld, ninja, env, compile_program):
    adapters = {}
    all_violations = []
    summary = {}
    total_ir_groups = 0
    total_bin_groups = 0

    for rel, profile, queue_prog, inline_args in PROGRAMS:
        src_path = ROOT / rel
        name = src_path.stem
        prog_out = out / 'programs' / name
        try:
            compile_program(src_path, mesa_src, mesa_bld, prog_out, ninja, profile,
                            queue_program=queue_prog, inline_arguments=inline_args,
                            env=env, adapters=adapters)
        except Exception as error:
            all_violations.append(f'{name}: compilation failed: {error}')
            continue

        usc_text = (prog_out / 'usc.log').read_text()
        ir_cnt, ir_v = check_ir_groups(usc_text, name)

        raw = (prog_out / 'program.bin').read_bytes()
        # compile.py always writes an 8-byte precompiled header before the USC code.
        if len(raw) < 12 or len(raw) != 8 + int.from_bytes(raw[5:7], 'little') * 4:
            all_violations.append(f'{name}: invalid precompiled header length ({len(raw)} B)')
            continue
        code = raw[8:]
        bin_cnt, bin_v = check_binary_groups(code, name)
        if ir_cnt != bin_cnt:
            bin_v.append(f'{name}: IR group count ({ir_cnt}) != binary group count ({bin_cnt})')

        total_ir_groups += ir_cnt
        total_bin_groups += bin_cnt
        all_violations.extend(ir_v)
        all_violations.extend(bin_v)
        summary[name] = {
            'source': rel,
            'profile': profile,
            'ir_groups': ir_cnt,
            'binary_groups': bin_cnt,
            'code_bytes': len(code),
            'violations': len(ir_v) + len(bin_v),
        }

    report = {
        'schema': 'sunstone-pvr-pco-fte-invariant-v1',
        'physical_access': False,
        'programs_checked': len(PROGRAMS),
        'total_ir_groups': total_ir_groups,
        'total_binary_groups': total_bin_groups,
        'violation_count': len(all_violations),
        'passed': not all_violations,
        'programs': summary,
    }
    (out / 'result.json').write_text(json.dumps(report, indent=2) + '\n')

    if all_violations:
        for v in all_violations[:25]:
            print('FAIL:', v, file=sys.stderr)
        if len(all_violations) > 25:
            print(f'FAIL: ... and {len(all_violations) - 25} more violation(s)', file=sys.stderr)
        return 1

    print(
        f'PASS pvr-pco-fte-invariant: {len(PROGRAMS)} compute programs '
        f'({total_ir_groups} IR groups, {total_bin_groups} binary groups) verified; '
        f'0 INT32_64 FTE/IS0 or co-issue violations'
    )
    return 0


if __name__ == '__main__':
    sys.exit(main())
