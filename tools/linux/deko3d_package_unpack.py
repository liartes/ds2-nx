#!/usr/bin/env python3
"""ds2-nx (2026-11-19): a deko3d GLSL package (deko3d_glsl.bin, tools/deko3d_shader_package.py's format, or the one the
console's install writes) back to one <vs|ps>_<HASH>.glsl per shader, as tools/deko3d_shader_package.py takes them.

    python3 tools/linux/deko3d_package_unpack.py <deko3d_glsl.bin> <out dir>

Used to compare the console's install with the PC package, and to make mixed packages (some shaders from each) that
find the shader whose console translation draws wrong. Needs the zstd command.
"""
import os
import struct
import subprocess
import sys
import tempfile


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, out = sys.argv[1], sys.argv[2]
    blob = open(src, 'rb').read()
    magic, version, count, dict_size, table_off, data_off, _, _ = struct.unpack_from('<4sIIIIIII', blob, 0)
    if magic != b'BDKG' or version != 1:
        sys.exit(f'{src}: not a version 1 BDKG package')
    os.makedirs(out, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        dict_path = os.path.join(tmp, 'dict')
        open(dict_path, 'wb').write(blob[32:32 + dict_size])
        zdir = os.path.join(tmp, 'z')
        os.makedirs(zdir)
        names = []
        for i in range(count):
            h, off, csize, size, stage, *_mask = struct.unpack_from('<QIIII8I', blob, table_off + 56 * i)
            name = f'{"ps" if stage == 4 else "vs"}_{h:016X}.glsl'
            open(os.path.join(zdir, name + '.zst'), 'wb').write(blob[data_off + off:data_off + off + csize])
            names.append(name)
        for i in range(0, len(names), 300):
            subprocess.run(['zstd', '-d', '-q', '-f', '-D', dict_path, '--output-dir-flat', out] +
                           [os.path.join(zdir, n + '.zst') for n in names[i:i + 300]], check=True)
    print(f'{src}: {count} shaders -> {out}')


if __name__ == '__main__':
    main()
