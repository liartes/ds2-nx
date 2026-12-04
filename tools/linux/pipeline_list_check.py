#!/usr/bin/env python3
"""Renut's pipeline_list.bin, read as the console's loader reads it (app/src/renut_engine/gpu/render/pipeline.cpp
LoadList / DecodeRecord, ds2-nx 2026-11-24 evening), and optionally merged and rewritten.

    tools/linux/pipeline_list_check.py FILE...                    count the whole records of each file, say where one breaks
    tools/linux/pipeline_list_check.py --merge OUT FILE...        write OUT: one header, every whole record of the files
                                                                  in order (a broken one skipped: the next whole record is
                                                                  looked for after it), each key once

A record: u32 size, then the stored PipelineKey (key_size bytes), 16 x (u8 used 0/1, u32 stride), u32 count (<= 64),
count x (u8 length, name, u32 index, location, format, slot (<= 16, 16 = the zero stream), offset); a whole record parses
to exactly its size. Little-endian (the console's own file).
"""
import struct
import sys

STREAMS = 16
ZERO_SLOT = 16


def header_of(data):
    if len(data) < 16 or data[:4] != b'RNPL':
        return None
    version, key_size, streams = struct.unpack_from('<III', data, 4)
    return version, key_size, streams


def decode(rec, key_size):
    """True when rec (the record's bytes, without its size) parses to exactly its length."""
    at = key_size
    if len(rec) < at:
        return False
    for _ in range(STREAMS):
        if len(rec) - at < 5:
            return False
        used = rec[at]
        if used > 1:
            return False
        at += 5
    if len(rec) - at < 4:
        return False
    count, = struct.unpack_from('<I', rec, at)
    at += 4
    if count > 64:
        return False
    for _ in range(count):
        if len(rec) - at < 1:
            return False
        length = rec[at]
        at += 1 + length
        if len(rec) - at < 20:
            return False
        _index, _location, _format, slot, _offset = struct.unpack_from('<IIIII', rec, at)
        at += 20
        if slot > ZERO_SLOT:
            return False
    return at == len(rec)


def records(data, key_size, resync):
    """Yields (offset, record bytes) of the whole records; with resync, a broken one is skipped by looking for the next
    offset where a whole record starts."""
    at = 16
    while len(data) - at >= 4:
        size, = struct.unpack_from('<I', data, at)
        rec = data[at + 4:at + 4 + size]
        if len(rec) == size and decode(rec, key_size):
            yield at, rec
            at += 4 + size
            continue
        if not resync:
            print('  broken or cut record at offset %d (size field %d, %d bytes left)' % (at, size, len(data) - at))
            return
        nxt = at + 1
        while len(data) - nxt >= 4:
            s2, = struct.unpack_from('<I', data, nxt)
            r2 = data[nxt + 4:nxt + 4 + s2]
            if 0 < s2 < 65536 and len(r2) == s2 and decode(r2, key_size):
                break
            nxt += 1
        print('  skipped %d bytes at offset %d (a broken record), going on at %d' % (nxt - at, at, nxt))
        at = nxt


def main():
    args = sys.argv[1:]
    out = None
    if args and args[0] == '--merge':
        out, args = args[1], args[2:]
    header = None
    seen = set()
    merged = []
    for path in args:
        data = open(path, 'rb').read()
        h = header_of(data)
        if not h:
            print('%s: not a pipeline list' % path)
            continue
        version, key_size, streams = h
        if header is None:
            header = data[:16]
        elif data[:16] != header:
            print('%s: another header (version %d, key %d): skipped' % (path, version, key_size))
            continue
        n = new = 0
        for _at, rec in records(data, key_size, resync=out is not None):
            n += 1
            key = rec[:key_size]
            if key not in seen:
                seen.add(key)
                merged.append(rec)
                new += 1
        print('%s: %d bytes, version %d, key %d bytes: %d whole records (%d new keys)' % (path, len(data), version,
                                                                                          key_size, n, new))
    if out and header is not None:
        with open(out, 'wb') as f:
            f.write(header)
            for rec in merged:
                f.write(struct.pack('<I', len(rec)))
                f.write(rec)
        print('%s: %d records' % (out, len(merged)))


if __name__ == '__main__':
    main()
