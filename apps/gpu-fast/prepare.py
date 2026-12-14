#!/usr/bin/env python3
"""Write the GPU benchmark's input, the file the application reads as /input/config."""
import argparse
from pathlib import Path
import struct


def main():
    p=argparse.ArgumentParser(description=__doc__)
    mode=p.add_mutually_exclusive_group(required=True)
    mode.add_argument('--jobs',type=int,choices=(0,10000))
    mode.add_argument('--dispatch',action='store_true',help='compare firmware dispatch phases')
    p.add_argument('--cache',choices=('writeback','uncached'),default='writeback')
    p.add_argument('--priority',choices=('normal','high'),default='normal')
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    a.output.mkdir(parents=True,exist_ok=True)
    cache=int(a.cache=='uncached')
    flags=int(a.dispatch) | (int(a.priority=='high') << 1)
    (a.output/'config').write_bytes(struct.pack('<4I',0x31464750,32 if a.dispatch else a.jobs,cache,flags))


if __name__=='__main__':
    main()
