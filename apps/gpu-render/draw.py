#!/usr/bin/env python3
"""Build the colored triangle-list device input of the GPU draw profile.

This builder came from the retired standalone gpu-render image; tools/gpu-conformance.py still builds its scenes with it.
"""
import math
import struct

def vertices(rows):
    if not 3<=len(rows)<=126 or len(rows)%3:
        raise ValueError('A triangle list requires 3..126 vertices in groups of three')
    result=bytearray()
    for row in rows:
        if len(row)!=8 or not all(math.isfinite(x) for x in row):
            raise ValueError('Each vertex requires eight finite binary32 values')
        if not all(-1<=x<=1 for x in row[:2]) or row[2]!=0 or row[3]!=1 or not all(0<=x<=1 for x in row[4:]):
            raise ValueError('Vertex outside the bounded position/color profile')
        result.extend(struct.pack('<8f',*row))
    return bytes(result)
