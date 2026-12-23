#!/usr/bin/env python3
"""The Android game's files for prepare_mod.py, taken out of the two OBB files.

ready(game) returns the folder with main/ and patch/: <game> itself when both are there already, else
they are extracted into it from main.40.com.taleworlds.mbwarband.obb and patch.60... in the same
folder (825 MB, once). The OBBs are FAT disk images; 7-Zip opens only the patch one. The FAT reader is
the one the port's installer data is made with (extras/scripts/make_obbman.py).
"""
import mmap
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'extras', 'scripts'))
import make_obbman   # noqa: E402

NEED = {'main': (('CommonRes',), ('Textures',)), 'patch': (('Modules', 'Native', 'module.ini'),)}


def have(game, slot):
    return all(os.path.exists(os.path.join(game, slot, *p)) for p in NEED[slot])


def find_obb(game, slot):
    want = make_obbman.KNOWN[slot][0].lower()
    for x in sorted(os.listdir(game)):
        if x.lower() == want or (x.lower().startswith(slot + '.') and x.lower().endswith('.obb')):
            return os.path.join(game, x)
    return None


def extract(obb, dst):
    """Every file of the image into dst (through a .part folder, so a stopped run starts again)."""
    part = dst + '.part'
    if os.path.exists(dst):
        raise ValueError('%s is there but not complete: delete it and start again' % dst)
    with open(obb, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        try:
            fat = make_obbman.Fat(m, len(m))
            fat.walk(fat.root_clus, '')
        except (SystemExit, Exception) as e:    # the reader stops with SystemExit
            raise ValueError('%s is not one of the game\'s OBB files (%s)' % (obb, e))
        done = 0
        for path, off, size in fat.files:
            names = path.split('/')
            if any(n in ('', '.', '..') or '\\' in n or ':' in n for n in names):
                raise ValueError('%s: odd file name %r' % (obb, path))
            p = os.path.join(part, *names)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, 'wb') as o:
                for at in range(off, off + size, 1 << 22):
                    o.write(m[at:min(at + (1 << 22), off + size)])
            done += size
    os.rename(part, dst)
    return len(fat.files), done


def ready(game, say=print):
    if not os.path.isdir(game):
        raise ValueError('%s is not a folder' % game)
    for slot in ('main', 'patch'):
        if have(game, slot):
            continue
        obb = find_obb(game, slot)
        if not obb:
            raise ValueError('%s holds neither %s nor an extracted %s/ folder' % (
                game, make_obbman.KNOWN[slot][0], slot))
        say('extracting %s (once)' % os.path.basename(obb))
        n, size = extract(obb, os.path.join(game, slot))
        say('  %d files, %d MB' % (n, size >> 20))
        if not have(game, slot):
            raise ValueError('%s: the game\'s files are not in it' % obb)
    return game


if __name__ == '__main__':
    if len(sys.argv) != 2:
        print('usage: gamefiles.py <folder with the two OBB files>', file=sys.stderr)
        sys.exit(2)
    try:
        ready(os.path.abspath(sys.argv[1]))
    except ValueError as e:
        print('gamefiles: %s' % e, file=sys.stderr)
        sys.exit(2)
