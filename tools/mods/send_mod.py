#!/usr/bin/env python3
"""Upload a prepared mod to the Vita over Wi-Fi.

Usage: python3 tools/mods/send_mod.py <vita ip> <out>/<Name>

On the Vita: open VitaShell and press SELECT; it shows the address (ftp://<vita ip>:1337). The game must
be closed. Files that are already there with the same size are skipped, so after a break just start the
script again. It also goes on by itself when the Vita drops off for a while. --all sends every file
again (after preparing the mod a second time: a changed file can have the same size).
"""
import ftplib
import os
import sys
import threading
import time

ROOT = '/ux0:/data/warband/patch/Modules/'


def connect(ip):
    f = ftplib.FTP()
    f.encoding = 'utf-8'
    f.connect(ip, 1337, timeout=20)
    f.login()
    f.voidcmd('TYPE I')
    return f


def listing(f, folder):
    lines, out = [], {}
    try:
        f.retrlines('LIST ' + folder, lines.append)
    except ftplib.error_perm:
        return out
    for ln in lines:
        c = ln.split(None, 8)
        if len(c) == 9 and ln[0] == '-':
            out[c[8]] = int(c[4])
    return out


def main(argv):
    every = '--all' in argv
    argv = [a for a in argv if a != '--all']
    if len(argv) != 2:
        print(__doc__)
        return 2
    ip, src = argv[0], os.path.abspath(argv[1])
    if not os.path.isfile(os.path.join(src, 'module.ini')):
        print('%s has no module.ini: give the folder prepare_mod.py made' % src, file=sys.stderr)
        return 2
    base = ROOT + os.path.basename(src)
    files = {}
    for d, _, fs in os.walk(src):
        rel = os.path.relpath(d, src).replace(os.sep, '/')
        for x in fs:
            r = x if rel == '.' else rel + '/' + x
            if r != 'REPORT.md':
                files[r] = os.path.getsize(os.path.join(d, x))
    folders = sorted({os.path.dirname(r) for r in files} | {''})
    # parents first, also those that hold only folders
    folders = sorted({'/'.join(d.split('/')[:i]) for d in folders for i in range(1, d.count('/') + 2)} | {''})
    total, t0, first, sent_ok = sum(files.values()), time.time(), True, set()
    for _ in range(200):
        try:
            f = connect(ip)
            there = {}
            if first:
                for up in ('/ux0:/data/warband/patch', ROOT.rstrip('/')):
                    try:
                        f.mkd(up)
                    except ftplib.error_perm:
                        pass
                for d in folders:
                    try:
                        f.mkd(base + ('/' + d if d else ''))
                    except ftplib.error_perm:
                        pass        # there already
                first = False
            for d in folders:
                for x, size in listing(f, base + ('/' + d if d else '')).items():
                    there[d + '/' + x if d else x] = size
            f.quit()
        except (OSError, EOFError, ftplib.Error) as e:
            print('%s waiting for the Vita at %s:1337 (%s)' % (time.strftime('%H:%M:%S'), ip, e), flush=True)
            time.sleep(10)
            continue
        todo = sorted((r for r in files if there.get(r) != files[r] or (every and r not in sent_ok)),
                      key=lambda r: -files[r])
        if not todo:
            print('done: %d files, %d MB on the Vita (%d s)' % (len(files), total >> 20, time.time() - t0))
            return 0
        left, lock, state = sum(files[r] for r in todo), threading.Lock(), {'n': 0, 'b': 0, 'at': time.time()}
        print('%d files, %d MB to send' % (len(todo), left >> 20), flush=True)

        def work():
            c = None
            try:
                c = connect(ip)
                while True:
                    with lock:
                        if not todo:
                            break
                        r = todo.pop(0)
                    with open(os.path.join(src, *r.split('/')), 'rb') as h:
                        c.storbinary('STOR %s/%s' % (base, r), h, 1 << 16)
                    with lock:
                        sent_ok.add(r)
                        state['n'] += 1
                        state['b'] += files[r]
                        if time.time() - state['at'] > 10:
                            state['at'] = time.time()
                            print('  %d files, %d of %d MB' % (state['n'], state['b'] >> 20, left >> 20), flush=True)
                c.quit()
            except (OSError, EOFError, ftplib.Error) as e:
                print('  connection lost (%s), trying again' % e, flush=True)
                if c:
                    c.close()
        ts = [threading.Thread(target=work) for _ in range(2)]      # two files at a time: many are small
        for t in ts:
            t.start()
        for t in ts:
            t.join()
    print('gave up; start the script again', file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
