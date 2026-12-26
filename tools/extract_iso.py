#!/usr/bin/env python3
"""
Zero-dependency ISO-9660 / Joliet extractor for Smart Games CD-ROM dumps.
Allows users to build recomps directly from .iso images without admin rights
or external tools (7-Zip, Mount-DiskImage, etc.).

Usage:
    python tools/extract_iso.py <image.iso> <output_dir>
    python tools/extract_iso.py --list <image.iso>
"""

import os
import sys
import struct

SECTOR_SIZE = 2048


def read_sector(f, lba):
    f.seek(lba * SECTOR_SIZE)
    return f.read(SECTOR_SIZE)


def find_root_descriptor(f):
    """Return (root_record_bytes, is_joliet) preferring Joliet SVD over PVD."""
    pvd_root = None
    joliet_root = None
    for sec in range(16, 48):
        buf = read_sector(f, sec)
        if len(buf) < SECTOR_SIZE or buf[1:6] != b'CD001':
            break
        vtype = buf[0]
        if vtype == 255:
            break
        if vtype == 1 and pvd_root is None:
            pvd_root = buf[156:156 + 34]
        elif vtype == 2 and buf[88:91] in (b'%/@', b'%/C', b'%/E'):
            joliet_root = buf[156:156 + 34]
    if joliet_root is not None:
        return joliet_root, True
    if pvd_root is not None:
        return pvd_root, False
    raise ValueError('Not a valid ISO-9660 image (missing CD001 volume descriptor)')


def parse_dir_records(f, lba, size, is_joliet):
    """Yield (name, is_dir, extent_lba, data_len) for entries in a directory extent."""
    f.seek(lba * SECTOR_SIZE)
    data = f.read(size)
    pos = 0
    while pos < len(data):
        rec_len = data[pos]
        if rec_len == 0:
            # Advance to next 2048-byte sector boundary
            next_sec = ((pos // SECTOR_SIZE) + 1) * SECTOR_SIZE
            if next_sec >= len(data):
                break
            pos = next_sec
            continue
        if pos + 33 > len(data):
            break
        ext_lba = struct.unpack_from('<I', data, pos + 2)[0]
        data_len = struct.unpack_from('<I', data, pos + 10)[0]
        flags = data[pos + 25]
        name_len = data[pos + 32]
        raw_name = data[pos + 33:pos + 33 + name_len]
        pos += rec_len

        # Skip '.' (0x00) and '..' (0x01)
        if raw_name in (b'\x00', b'\x01'):
            continue

        if is_joliet:
            name = raw_name.decode('utf-16-be', errors='replace')
        else:
            name = raw_name.decode('latin1', errors='replace')

        # Strip ISO-9660 version number ';1' and trailing dot on extensionless files
        if ';' in name:
            name = name.split(';', 1)[0]
        if name.endswith('.'):
            name = name[:-1]
        if not name or name in ('.', '..'):
            continue

        is_dir = (flags & 0x02) != 0
        yield name, is_dir, ext_lba, data_len


def walk_iso(f, root_rec, is_joliet):
    root_lba = struct.unpack_from('<I', root_rec, 2)[0]
    root_len = struct.unpack_from('<I', root_rec, 10)[0]

    stack = [('', root_lba, root_len)]
    while stack:
        rel_dir, lba, length = stack.pop()
        for name, is_dir, elba, elen in parse_dir_records(f, lba, length, is_joliet):
            rel_path = os.path.join(rel_dir, name) if rel_dir else name
            if is_dir:
                stack.append((rel_path, elba, elen))
            else:
                yield rel_path, elba, elen


def extract_iso(iso_path, out_dir, list_only=False):
    with open(iso_path, 'rb') as f:
        root_rec, is_joliet = find_root_descriptor(f)
        count = 0
        total_bytes = 0
        for rel_path, elba, elen in walk_iso(f, root_rec, is_joliet):
            if list_only:
                print(f'{elen:10d}  {rel_path}')
            else:
                # Guard against path traversal
                norm = os.path.normpath(rel_path)
                if norm.startswith('..') or os.path.isabs(norm):
                    continue
                dst = os.path.join(out_dir, norm)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                f.seek(elba * SECTOR_SIZE)
                rem = elen
                with open(dst, 'wb') as out_f:
                    while rem > 0:
                        chunk = f.read(min(rem, 1024 * 1024))
                        if not chunk:
                            break
                        out_f.write(chunk)
                        rem -= len(chunk)
            count += 1
            total_bytes += elen
    if not list_only:
        print(f'Extracted {count} files ({total_bytes / (1024 * 1024):.2f} MB) from {os.path.basename(iso_path)} -> {out_dir}')
    return count


def main():
    args = sys.argv[1:]
    if not args or args[0] in ('-h', '--help'):
        print(__doc__.strip())
        sys.exit(0)
    if args[0] == '--list':
        if len(args) < 2:
            sys.exit('Usage: extract_iso.py --list <image.iso>')
        extract_iso(args[1], '', list_only=True)
    else:
        if len(args) < 2:
            sys.exit('Usage: extract_iso.py <image.iso> <output_dir>')
        extract_iso(args[0], args[1], list_only=False)


if __name__ == '__main__':
    main()
