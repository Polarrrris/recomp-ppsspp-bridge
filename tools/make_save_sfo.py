#!/usr/bin/env python3
"""Write a PARAM.SFO next to a plain (unencrypted) PSP save, so PPSSPP's savedata
module accepts it: the recomp's own HLE stores DATA.BIN without one.
usage: make_save_sfo.py <save dir, e.g. .../PSP/SAVEDATA/ULUS10041S0> [title]"""
import os, struct, sys

def sfo(entries):
    # entries: list of (key, fmt, data_bytes, max_len); PSF keys must be sorted.
    entries = sorted(entries, key=lambda e: e[0])
    keys = b''
    key_offsets = []
    for k, *_ in entries:
        key_offsets.append(len(keys))
        keys += k.encode() + b'\0'
    while len(keys) % 4:
        keys += b'\0'
    header_size = 20 + 16 * len(entries)
    key_table = header_size
    data_table = key_table + len(keys)
    index = b''
    data = b''
    for (k, fmt, value, max_len), ko in zip(entries, key_offsets):
        index += struct.pack('<HHIII', ko, fmt, len(value), max_len, len(data))
        data += value.ljust(max_len, b'\0')
    return struct.pack('<4sIIII', b'\0PSF', 0x0101, key_table, data_table, len(entries)) + index + keys + data

def text(s, max_len):
    return (s.encode() + b'\0', max_len)

d = sys.argv[1]
title = sys.argv[2] if len(sys.argv) > 2 else 'Grand Theft Auto: Liberty City Stories'
name = os.path.basename(os.path.normpath(d))
files = b''
for f in sorted(os.listdir(d)):
    if f.upper() == 'DATA.BIN':
        files += f.encode().ljust(13, b'\0') + b'\0' * 16 + b'\0' * 3   # name, hash (none: unencrypted), pad
entries = [
    ('CATEGORY', 0x0204, *text('MS', 4)),
    ('PARENTAL_LEVEL', 0x0404, struct.pack('<I', 1), 4),
    ('SAVEDATA_DETAIL', 0x0204, *text('Imported from the recompiled port', 1024)),
    ('SAVEDATA_DIRECTORY', 0x0204, *text(name, 64)),
    ('SAVEDATA_FILE_LIST', 0x0004, files.ljust(3168, b'\0'), 3168),
    ('SAVEDATA_PARAMS', 0x0004, b'\0' * 128, 128),   # all zero: not encrypted
    ('SAVEDATA_TITLE', 0x0204, *text('Saved game', 128)),
    ('TITLE', 0x0204, *text(title, 128)),
]
out = os.path.join(d, 'PARAM.SFO')
if os.path.exists(out):
    sys.exit('PARAM.SFO already exists, not overwriting: ' + out)
open(out, 'wb').write(sfo(entries))
print('wrote', out)
