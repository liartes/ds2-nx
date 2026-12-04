#!/usr/bin/env python3
"""Writes app/src/ds2_game_files_list.inc: the name, size and SHA-256 of the game's files, which the console compares the player's copy
with at the first start (app/src/ds2_game_files.cpp, Verify). Only names and checksums: nothing of the files themselves.

Usage: python3 tools/make_file_list.py [--game-root assets/game_root] [--content-root assets/dlc_content]
"""
import argparse
import hashlib
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TITLE = '465307E4'
# On the disc, but not read by the port: a player may leave them out.
UNUSED = ('$SystemUpdate/', 'AvatarAssetPack', 'nxeart', 'movie/Thumbs.db')


def rows(top, skip=()):
    found = []
    for folder, _, names in os.walk(top, followlinks=True):
        for name in names:
            path = os.path.join(folder, name)
            rel = os.path.relpath(path, top).replace(os.sep, '/')
            if rel.startswith(skip) if skip else False:
                continue
            with open(path, 'rb') as f:
                digest = hashlib.file_digest(f, 'sha256').hexdigest()
            found.append((rel, os.path.getsize(path), digest))
    if not found:
        raise SystemExit(f'{top}: no files')
    return sorted(found)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--game-root', default=os.path.join(ROOT, 'assets', 'game_root'))
    ap.add_argument('--content-root', default=os.path.join(ROOT, 'assets', 'dlc_content'))
    a = ap.parse_args()
    packages = os.path.join(a.content_root, '0000000000000000', TITLE, '00000002')
    names = os.listdir(packages)
    if len(names) != 1:
        raise SystemExit(f'{packages}: one package expected, found {names}')
    out = ['// Made by tools/make_file_list.py: {package, name, size, SHA-256}.']
    for package, found in ((False, rows(a.game_root, UNUSED)), (True, rows(os.path.join(packages, names[0])))):
        for rel, size, digest in found:
            out.append('{%s, "%s", %d, "%s"},' % ('true' if package else 'false', rel, size, digest))
    path = os.path.join(ROOT, 'app', 'src', 'ds2_game_files_list.inc')
    with open(path, 'w', newline='\n') as f:
        f.write('\n'.join(out) + '\n')
    print(f'{path}: {len(out) - 1} files')


if __name__ == '__main__':
    main()
