#!/usr/bin/env python3
"""
Pack compiled .gxp shader binaries into a single RAM-loadable archive (shaders.pack)
for O(log N) binary-search lookup in glutil.c, eliminating hundreds of slow ux0:/app0:
sceIoOpen syscalls during gameplay and level loading.

Binary format ("LGXP" v1):
  Header (16 bytes):
    uint32 magic    = 0x5058474C ('L','G','X','P')
    uint32 version  = 1
    uint32 count    = N
    uint32 reserved = 0
  Entry table (N * 16 bytes, sorted ascending by uint64 hash):
    uint64 hash     (XXH3_64bits of original GLSL source, matching hex filename)
    uint32 offset   (byte offset from start of file, 16-byte aligned)
    uint32 size     (byte length of .gxp binary)
  Data payload:
    16-byte aligned GXP blobs
"""

import glob
import os
import struct
import sys

MAGIC = 0x5058474C  # "LGXP"
VERSION = 1


def align16(val: int) -> int:
    return (val + 15) & ~15


def main():
    base_dir = os.path.dirname(os.path.abspath(__file__))
    gxp_glob = os.path.join(base_dir, "gxp", "*", "*.gxp")
    out_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(base_dir, "shaders.pack")

    files = sorted(glob.glob(gxp_glob))
    if not files:
        print(f"No compiled .gxp files found in {gxp_glob}; skipping shaders.pack generation.")
        return

    items = []
    for path in files:
        stem = os.path.splitext(os.path.basename(path))[0]
        try:
            h = int(stem, 16)
        except ValueError:
            print(f"Skipping non-hex shader file: {path}", file=sys.stderr)
            continue
        with open(path, "rb") as f:
            blob = f.read()
        if blob:
            items.append((h, blob))

    # Sort by uint64 hash for binary search
    items.sort(key=lambda x: x[0])

    header_size = 16
    table_size = len(items) * 16
    cur_offset = align16(header_size + table_size)

    table_bytes = bytearray()
    payload_bytes = bytearray()

    for h, blob in items:
        pad = cur_offset - (header_size + table_size + len(payload_bytes))
        if pad > 0:
            payload_bytes.extend(b"\x00" * pad)
        table_bytes.extend(struct.pack("<QII", h, cur_offset, len(blob)))
        payload_bytes.extend(blob)
        cur_offset = align16(cur_offset + len(blob))

    header = struct.pack("<IIII", MAGIC, VERSION, len(items), 0)
    with open(out_path, "wb") as f:
        f.write(header)
        f.write(table_bytes)
        f.write(payload_bytes)

    total_kb = os.path.getsize(out_path) / 1024.0
    print(f"Packed {len(items)} GXP shaders into {out_path} ({total_kb:.1f} KB)")


if __name__ == "__main__":
    main()
