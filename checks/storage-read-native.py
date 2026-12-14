#!/usr/bin/env python3
"""Layout reader for the standalone image checks that load this file by path: Image is checks/harness.py's Image.

The SD0 machine this file held went with the standalone SD read image (deleted 2026-12-13). New code should load
checks/harness.py directly. No device access; importing it runs nothing.
"""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness
Image = harness.Image

if __name__ == '__main__':
    print(__doc__.splitlines()[0])
