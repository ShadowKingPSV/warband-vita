#!/usr/bin/env python3
"""Upload a prepared mod to the Vita over Wi-Fi.

Usage: python3 tools/mods/send_mod.py <vita ip> <out>/<Name>

On the Vita: open VitaShell and press SELECT; it shows the address (ftp://<vita ip>:1337). The game must
be closed. Files that are already there are skipped, so after a break just start the script again. It also
goes on by itself when the Vita drops off for a while. When an older version of the mod is there, only the
files that changed are sent and those it does not have any more are deleted.
"""
import ftplib
import io
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import filelist     # noqa: E402

PORT = 1337
GAME = '/ux0:/data/warband'
ROOT = GAME + '/patch/Modules'
NO_GAME, NO_ROOM = 3, 4     # exit codes wizard.py has a text for
LOST = (OSError, EOFError, ftplib.Error)


def connect(ip):
    f = ftplib.FTP()
    f.encoding = 'utf-8'
    f.connect(ip, PORT, timeout=20)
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


def make_folders(f, base, folders):
    """False when the game's own folder is not there"""
    try:
        f.cwd(GAME)
        f.cwd('/')
    except ftplib.error_perm:
        return False
    for d in [GAME + '/patch', ROOT] + [base + ('/' + d if d else '') for d in folders]:
        try:
            f.mkd(d)
        except ftplib.error_perm:
            pass        # there already
    return True


def look(f, base, folders):
    """{lower-case path: (size, path)}: the Vita's card does not tell upper and lower case apart"""
    out = {}
    for d in folders:
        for x, size in listing(f, base + ('/' + d if d else '')).items():
            r = d + '/' + x if d else x
            out[r.lower()] = (size, r)
    return out


def tidy(f, base, mine, there):
    """After this, a file on the Vita with the right size is this version's. What an older version left goes when it has
    the same size but other contents, or is not in this version. Files that are in neither list are not touched."""
    data = bytearray()
    try:
        f.retrbinary('RETR %s/%s' % (base, filelist.NAME), data.extend)
    except ftplib.error_perm:
        pass            # no list: contents not known
    theirs = {r.lower(): v for r, v in filelist.parse(bytes(data)).items()}
    want = {r.lower(): v for r, v in mine.items()}
    if theirs == want:
        return
    for r, (size, path) in sorted(there.items()):
        if theirs.get(r) != want[r] and size == want[r][0] if r in want else r in theirs:
            f.delete('%s/%s' % (base, path))
            del there[r]
    f.storbinary('STOR %s/%s' % (base, filelist.NAME), io.BytesIO(filelist.text(mine)))


def main(argv):
    if len(argv) != 2:
        print(__doc__)
        return 2
    ip, src = argv[0], os.path.abspath(argv[1])
    if not os.path.isfile(os.path.join(src, 'module.ini')):
        print('%s has no module.ini: give the folder prepare_mod.py made' % src, file=sys.stderr)
        return 2
    print('looking at the files', flush=True)
    base, mine = ROOT + '/' + os.path.basename(src), filelist.make(src)
    folders = {os.path.dirname(r) for r in mine} | {''}
    # parents first, also those that hold only folders
    folders = sorted({'/'.join(d.split('/')[:i]) for d in folders for i in range(1, d.count('/') + 2)} | {''})
    total, t0, first = sum(size for size, _ in mine.values()), time.time(), True
    bad = []            # files the Vita did not take although the connection was good
    for _ in range(200):
        try:
            f = connect(ip)
            if first and not make_folders(f, base, folders):
                print('there is no ux0:data/warband on the Vita: install the game and start it once first')
                return NO_GAME
            there = look(f, base, folders)
            if first:
                try:
                    tidy(f, base, mine, there)
                except ftplib.error_perm as e:
                    bad += ['%s (%s)' % (filelist.NAME, e)] * 3
                first = False
            f.quit()
        except LOST as e:
            print('%s waiting for the Vita at %s:%d (%s)' % (time.strftime('%H:%M:%S'), ip, PORT, e), flush=True)
            time.sleep(10)
            continue
        todo = sorted((r for r in mine if there.get(r.lower(), (-1,))[0] != mine[r][0]), key=lambda r: -mine[r][0])
        if not todo:
            print('done: %d files, %d MB on the Vita (%d s)' % (len(mine), total >> 20, time.time() - t0))
            return 0
        left, lock, state = sum(mine[r][0] for r in todo), threading.Lock(), {'n': 0, 'b': 0, 'at': time.time()}
        if len(bad) >= 3:
            print('the Vita does not take the files, %d MB are missing. Is its memory card full? %s' % (
                left >> 20, bad[-1]))
            return NO_ROOM
        print('%d files, %d MB to send' % (len(todo), left >> 20), flush=True)

        def work():
            c = None
            try:
                c = connect(ip)
                while len(bad) < 3:
                    with lock:
                        if not todo:
                            break
                        r = todo.pop(0)
                    path, why = '%s/%s' % (base, r), ''
                    try:
                        with open(os.path.join(src, *r.split('/')), 'rb') as h:
                            c.storbinary('STOR ' + path, h, 1 << 16)
                        got = c.size(path)
                        if got != mine[r][0]:       # VitaShell reports a full card as success
                            why = '%s of %d bytes' % (got, mine[r][0])
                    except ftplib.error_perm as e:
                        why = str(e)
                    with lock:
                        if why:
                            bad.append('%s (%s)' % (r, why))
                            continue
                        state['n'] += 1
                        state['b'] += mine[r][0]
                        if time.time() - state['at'] > 10:
                            state['at'] = time.time()
                            print('  %d files, %d of %d MB' % (state['n'], state['b'] >> 20, left >> 20), flush=True)
                c.quit()
            except LOST as e:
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
