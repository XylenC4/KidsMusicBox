#!/usr/bin/env python3
"""Build a LittleFS image of a folder: mkfs.py <folder> <out.bin> [partition size]

The default size is the "media" partition; the "web" partition is 0x40000.
"""
import os, sys
from littlefs import LittleFS

src, out = sys.argv[1:3]
SIZE = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x9A0000  # must match partitions.csv
fs = LittleFS(block_size=4096, block_count=SIZE // 4096, read_size=128, prog_size=128, cache_size=512, lookahead_size=128, name_max=64)
for folder, _, files in os.walk(src):
    rel = os.path.relpath(folder, src)
    target = '/' if rel == '.' else '/' + rel.replace(os.sep, '/')
    if target != '/':
        fs.makedirs(target, exist_ok=True)
    for name in files:
        with open(os.path.join(folder, name), 'rb') as i, fs.open(target.rstrip('/') + '/' + name, 'wb') as o:
            o.write(i.read())
with open(out, 'wb') as f:
    f.write(fs.context.buffer)
