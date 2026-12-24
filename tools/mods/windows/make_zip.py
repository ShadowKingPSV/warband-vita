#!/usr/bin/env python3
"""Builds the Windows package of the mod tool (runs on Linux, needs 7z for the 7-Zip installer).

Usage: python3 tools/mods/windows/make_zip.py <work folder> <out.zip> [translations folder]

Downloads the parts once into <work folder>, checks their SHA-256, and puts them together with tools/mods.
The translations folder holds <mod name of known.py>/<language>/*.csv, the tool adds them to that mod.
"""
import hashlib
import os
import subprocess
import sys
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
TOP = 'WarbandModTool/'
FF = 'ffmpeg-n8.1-latest-win64-lgpl-shared-8.1'
PARTS = {
    'python.zip': ('https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip', '4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3'),
    'pillow.whl': ('https://files.pythonhosted.org/packages/ff/cd/73a79ecdc822076002eb24b5e1e4a530b0bb5310fcb6d239abbec877110b/'
                   'pillow-13.0.0-cp312-cp312-win_amd64.whl', 'ff3fe9eb621fbb9db4c4be33ab946f6bac5f98ab50ca8d3260503653656c961b'),
    # a rolling build: when the hash changes, look at the new one and write it here
    'ffmpeg.zip': ('https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/%s.zip' % FF,
                   '3d95eb0f3caa68f98f71eddc4e31ef2328db7ba62f85e50d49a363f68556bf6e'),
    '7zip.exe': ('https://github.com/ip7z/7zip/releases/download/26.06/7z2606-x64.exe',
                 '9b697f65ecc2d9b0152f5ee96d72dde522a7827690349d9307935dacf40f42ec'),
}


def fetch(folder):
    os.makedirs(folder, exist_ok=True)
    for name, (url, want) in PARTS.items():
        p = os.path.join(folder, name)
        if not os.path.exists(p):
            print('downloading', url)
            urllib.request.urlretrieve(url, p + '.part')
            os.replace(p + '.part', p)
        with open(p, 'rb') as f:
            got = hashlib.file_digest(f, 'sha256').hexdigest()
        if got != want:
            sys.exit('%s: SHA-256 is %s, expected %s' % (p, got, want))


def main(argv):
    if len(argv) not in (2, 3):
        print(__doc__)
        return 2
    work, out = argv[:2]
    fetch(work)
    with zipfile.ZipFile(out + '.part', 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        def add(name, data):
            z.writestr(zipfile.ZipInfo(TOP + name, (2026, 1, 1, 0, 0, 0)), data, zipfile.ZIP_DEFLATED, 9)

        def add_file(name, path):
            with open(path, 'rb') as f:
                add(name, f.read())
        for f in ('Start.bat', 'READ ME.txt'):
            add_file(f, os.path.join(HERE, f))
        tools = os.path.join(REPO, 'tools', 'mods')
        for f in sorted(os.listdir(tools)):
            if f.endswith(('.py', '.txt', '.md')):
                add_file('app/tools/mods/' + f, os.path.join(tools, f))
        for f in ('make_obbman.py', 'make_vtex.py'):        # what tools/mods imports from there
            add_file('app/extras/scripts/' + f, os.path.join(REPO, 'extras', 'scripts', f))
        for d, ds, fs in os.walk(argv[2]) if len(argv) == 3 else ():
            ds.sort()
            for f in sorted(fs):
                rel = os.path.relpath(os.path.join(d, f), argv[2]).replace(os.sep, '/')
                add_file('translations/' + rel, os.path.join(d, f))
        add_file('licenses/warband-vita.txt', os.path.join(REPO, 'LICENSE'))
        with zipfile.ZipFile(os.path.join(work, 'python.zip')) as p:
            for n in p.namelist():
                if n.endswith('._pth'):         # the search path of the embedded Python
                    add('python/' + n, 'python312.zip\r\n.\r\nsite-packages\r\n')
                else:
                    add('python/' + n, p.read(n))
        with zipfile.ZipFile(os.path.join(work, 'pillow.whl')) as p:
            for n in p.namelist():
                add('python/site-packages/' + n, p.read(n))
                if n.endswith('/LICENSE'):
                    add('licenses/Pillow.txt', p.read(n))
        with zipfile.ZipFile(os.path.join(work, 'ffmpeg.zip')) as p:
            for n in p.namelist():
                f = n.rsplit('/', 1)[-1]
                if '/bin/' in n and f and f != 'ffplay.exe':
                    add('ffmpeg/' + f, p.read(n))
                elif f == 'LICENSE.txt':
                    add('licenses/FFmpeg.txt', p.read(n))
        for f, to in (('7z.exe', '7zip/7z.exe'), ('7z.dll', '7zip/7z.dll'), ('License.txt', 'licenses/7-Zip.txt')):
            add(to, subprocess.run(['7z', 'e', '-so', os.path.join(work, '7zip.exe'), f], check=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout)
        add('licenses/SOURCES.txt', 'Unchanged builds from:\r\n' + ''.join(
            '%s\r\n' % u for u, _ in PARTS.values()) +
            'FFmpeg source: https://github.com/FFmpeg/FFmpeg (branch release/8.1), '
            'build scripts: https://github.com/BtbN/FFmpeg-Builds\r\n7-Zip source: https://github.com/ip7z/7zip\r\n')
    os.replace(out + '.part', out)
    print(out, os.path.getsize(out) >> 20, 'MB')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
