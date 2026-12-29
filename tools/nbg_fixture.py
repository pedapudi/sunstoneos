"""Grow directory-format NBG test graphs while preserving alignment and CRC coverage."""
import struct
import zlib

INPUT, OUTPUT, LAYER, OPERATION, NN, PATCH, STATES, STATE_TABLE, NETWORK_INFO, CHECKSUM = 1, 2, 3, 4, 7, 10, 21, 27, 35, 40


def rewrite(data, edit):
    """Directory layout and payload CRCs follow nbg_model.c and nbg_checksum.c."""
    assert data[:8] == b'VPMN\0\0\x02\0'
    count, = struct.unpack_from('<I', data, 56)
    body = bytearray(data[:60 + 44 * count])
    sections = {}
    for at in range(60, len(body), 44):
        kind, offset, _, size = struct.unpack_from('<4I', data, at)
        sections[kind] = bytearray(data[offset:offset + size])
    edit(sections)
    sums = sections[CHECKSUM]
    for at in range(4, len(sums), 8):
        struct.pack_into('<I', sums, at, 0)
    crc = 0
    for payload in sections.values():
        crc = zlib.crc32(payload, crc)
    for at in range(0, len(sums), 8):
        kind, = struct.unpack_from('<I', sums, at)
        struct.pack_into('<I', sums, at + 4, zlib.crc32(sections[kind]))
    for at, payload in zip(range(60, len(body), 44), sections.values()):
        alignment, = struct.unpack_from('<I', body, at + 28)
        body.extend(bytes(-len(body) % (alignment or 1)))
        struct.pack_into('<III', body, at + 4, len(body), 0, len(payload))
        body.extend(payload)
    struct.pack_into('<II', body, 12, crc, len(body))
    return bytes(body)


def widen(data, inputs, outputs):
    """Extra tensors have no patches. Each adds one allocation to the loader and runtime tables."""
    def edit(s):
        for kind, want in ((INPUT, inputs), (OUTPUT, outputs)):
            have = len(s[kind]) // 112
            assert want >= have > 0
            s[kind] += s[kind][-112:] * (want - have)
        struct.pack_into('<II', s[NETWORK_INFO], 64, inputs, outputs)
    return rewrite(data, edit)


def long_graph(data, entry):
    """Repeat one NN or activation operation on the same input and output. Two half-fetch bodies require a LINK."""
    count = (1 << 15) * 8 // 32

    def edit(s):
        # One 32-byte state per operation. Keep the prefix and its patch once.
        kind, *fields = struct.unpack_from('<8I', s[OPERATION], 32)
        assert kind in (2, 7) and fields == [0, 0, 1, 1, 4, 0, 0]
        assert struct.unpack_from('<II', s[STATE_TABLE], 8) == (40, 32)
        struct.pack_into('<I', s[NETWORK_INFO], 76, count)
        struct.pack_into('<I', s[LAYER], 68, count)
        s[NN] *= count
        s[PATCH] += s[PATCH][28:] * (count - 1)
        s[STATE_TABLE] += s[STATE_TABLE][8:] * (count - 1)
        # Each operation gets a private descriptor, a state index and four patches.
        for i in range(1, count):
            s[OPERATION] += struct.pack('<8I', kind, i, 0, i + 1, 1 + 4 * i, 4, 0, i)
    # Keep the catalogue consistent with the repeated single-state body.
    for field in ('nn_operations', 'descriptor_patches', 'state_patches'):
        entry[field] *= count
    entry['command_body_bytes'] += 32 * (count - 1)
    return rewrite(data, edit)
