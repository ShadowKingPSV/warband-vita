#!/usr/bin/env python3
"""Test of tools/mods/send_mod.py against a small FTP server that behaves like the Vita's (libftpvita).

Usage: python3 extras/scripts/send_mod_test.py [tools/mods folder]

The server keeps files in a temporary folder, does not tell upper and lower case apart, says "226" for a file that
did not fit on the card, answers 550 for a folder that is not there, and can cut connections.
"""
import contextlib
import io
import os
import random
import shutil
import socket
import socketserver
import sys
import tempfile
import threading

TOOLS = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else
                        os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'mods'))
sys.path.insert(0, TOOLS)
import filelist     # noqa: E402
import send_mod     # noqa: E402


class Card:
    def __init__(self, room=1 << 40, cut=0):
        self.root, self.room, self.cut = tempfile.mkdtemp(), room, cut
        self.lock, self.log, self.stored = threading.Lock(), [], 0

    def used(self):
        return sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(self.root) for f in fs)

    def find(self, path):
        """(real path, there): each part as the card spells it"""
        at, parts = self.root, [p for p in path.replace('/ux0:', '/ux0', 1).split('/') if p]
        for i, p in enumerate(parts):
            hit = [x for x in (os.listdir(at) if os.path.isdir(at) else []) if x.lower() == p.lower()]
            if not hit:
                return os.path.join(at, *parts[i:]), False
            at = os.path.join(at, hit[0])
        return at, True


class Session(socketserver.StreamRequestHandler):
    def say(self, line):
        self.wfile.write((line + '\r\n').encode())

    def handle(self):
        card, cur, passive = self.server.card, '/', None
        self.say('220 FTPVita Server ready.')
        for raw in self.rfile:
            cmd, _, arg = raw.decode().rstrip('\r\n').partition(' ')
            path = arg if arg.startswith('/') else cur.rstrip('/') + '/' + arg
            real, there = card.find(path)
            with card.lock:
                card.log.append((cmd, arg))
            if cmd in ('USER', 'PASS', 'TYPE', 'NOOP'):
                self.say('230 ok' if cmd == 'PASS' else '331 ok' if cmd == 'USER' else '200 ok')
            elif cmd == 'QUIT':
                self.say('221 bye')
                return
            elif cmd == 'CWD':
                if there and os.path.isdir(real):
                    cur = path
                    self.say('250 ok')
                else:
                    self.say('550 Invalid directory.')
            elif cmd == 'MKD':
                if there or not os.path.isdir(os.path.dirname(real)):
                    self.say('550 Could not create the directory.')
                else:
                    os.mkdir(real)
                    self.say('226 ok')
            elif cmd == 'DELE':
                if there and os.path.isfile(real):
                    os.remove(real)
                    self.say('226 File deleted.')
                else:
                    self.say('550 Could not delete the file.')
            elif cmd == 'SIZE':
                self.say('213 %d' % os.path.getsize(real) if there else '550 The file doesn\'t exist.')
            elif cmd in ('PASV', 'EPSV'):
                passive = socket.create_server(('127.0.0.1', 0))
                p = passive.getsockname()[1]
                self.say('227 Entering Passive Mode (127,0,0,1,%d,%d)' % (p >> 8, p & 255) if cmd == 'PASV' else
                         '502 no')
            elif cmd in ('LIST', 'RETR', 'STOR'):
                if cmd == 'LIST' and not there:         # libftpvita lists the current folder then
                    real = card.find(cur)[0]
                if cmd == 'RETR' and not there or cmd == 'STOR' and not os.path.isdir(os.path.dirname(real)):
                    self.say('550 File not found.')
                    continue
                self.say('150 Opening data transfer.')
                data = passive.accept()[0]
                passive.close()
                if cmd == 'LIST':
                    for x in os.listdir(real):
                        p = os.path.join(real, x)
                        data.sendall(('%srw-rw-rw- 1 vita vita %d Dec 25 01:00 %s\r\n' % (
                            'd' if os.path.isdir(p) else '-', os.path.getsize(p), x)).encode())
                elif cmd == 'RETR':
                    with open(real, 'rb') as f:
                        data.sendall(f.read())
                else:
                    with open(real, 'wb') as f:
                        while True:
                            b = data.recv(1 << 16)
                            if not b:
                                break
                            with card.lock:
                                if card.cut and card.stored > card.cut:     # Wi-Fi is gone
                                    card.cut = 0
                                    data.close()
                                    self.connection.close()
                                    return
                                card.stored += len(b)
                                f.flush()
                                f.write(b[:max(0, card.room - card.used())])
                                f.flush()
                data.close()
                self.say('226 Transfer completed.')
            else:
                self.say('502 no')


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = daemon_threads = True


def send(card, folder):
    with Server(('127.0.0.1', 0), Session) as s:
        s.card = card
        card.log, card.stored = [], 0
        threading.Thread(target=s.serve_forever, daemon=True).start()
        send_mod.PORT = s.server_address[1]
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = send_mod.main(['127.0.0.1', folder])
        s.shutdown()
    return rc, out.getvalue()


def tree(folder):
    out = {}
    for d, _, fs in os.walk(folder):
        for x in fs:
            p = os.path.join(d, x)
            with open(p, 'rb') as f:
                out[os.path.relpath(p, folder).lower()] = f.read()
    out.pop('report.md', None)
    out.pop(filelist.NAME, None)
    return out


def put(folder, name, data):
    p = os.path.join(folder, *name.split('/'))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, 'wb') as f:
        f.write(data)


failures = 0


def check(what, ok, note=''):
    global failures
    failures += not ok
    print('%-76s %s' % (what, 'ok' if ok else 'FAILED ' + str(note)[-600:]))


def main():
    send_mod.time.sleep = lambda s: None
    rnd = random.Random(5)
    work = tempfile.mkdtemp()
    mod = os.path.join(work, 'My Mod')
    put(mod, 'module.ini', b'load_resource = a\r\n')
    put(mod, 'REPORT.md', b'report')
    put(mod, 'languages/tr/dialogs.csv', 'a|b\xf6'.encode())
    for i in range(40):
        put(mod, 'Textures/t%02d.dds' % i, rnd.randbytes(rnd.choice([0, 100, 5000, 1 << 20])))
    put(mod, 'Resource/big one.brf', rnd.randbytes(3 << 20))
    where = 'ux0/data/warband/patch/Modules/My Mod'

    card = Card()
    rc, out = send(card, mod)
    check('no game folder on the Vita: says so', rc == send_mod.NO_GAME and not tree(card.root), out)

    os.makedirs(os.path.join(card.root, 'ux0/data/warband'))
    rc, out = send(card, mod)
    there = os.path.join(card.root, where)
    check('first time: everything arrives', rc == 0 and tree(there) == tree(mod), out)
    check('  without the report', not os.path.exists(os.path.join(there, 'REPORT.md')))
    rc, out = send(card, mod)
    check('again: nothing is sent', rc == 0 and card.stored == 0, out)

    put(mod, 'Textures/t03.dds', b'x' * 5000)
    send(card, mod)
    put(there, 'mine.txt', b'the player put this here')
    put(mod, 'Textures/t03.dds', b'y' * 5000)       # the same size
    put(mod, 'Textures/new.dds', b'new')
    os.remove(os.path.join(mod, 'Textures', 't04.dds'))
    want = dict(tree(mod), **{'mine.txt': b'the player put this here'})
    rc, out = send(card, mod)
    check('a newer version: changed, new and dropped files', rc == 0 and tree(there) == want, out)
    check('  only the changed ones are sent', card.stored < 5000 + 3 + 9000, card.stored)
    check('  a file of the player stays', os.path.exists(os.path.join(there, 'mine.txt')))
    os.remove(os.path.join(there, 'mine.txt'))

    os.remove(os.path.join(there, filelist.NAME))   # sent by something that left no list
    put(there, 'Textures/t05.dds', bytes(len(tree(mod)['textures/t05.dds'])))
    rc, out = send(card, mod)
    check('no list on the Vita: files with the right size are sent again', rc == 0 and tree(there) == tree(mod), out)

    a, b = (os.path.join(there, x) for x in ('module.ini', 'Module.INI'))
    os.rename(a, b)
    rc, out = send(card, mod)
    check('another spelling on the card: counts as there', rc == 0 and card.stored == 0, out)
    os.remove(b)
    put(there, 'Module.INI', b'old')
    rc, out = send(card, mod)
    check('  and is written over', rc == 0 and tree(there) == tree(mod), out)

    for cut in (1, 100000, 4 << 20, 9 << 20):
        card = Card(cut=cut)
        os.makedirs(os.path.join(card.root, 'ux0/data/warband'))
        rc, out = send(card, mod)
        check('Wi-Fi goes away after %d bytes: goes on by itself' % cut,
              rc == 0 and 'connection lost' in out and tree(os.path.join(card.root, where)) == tree(mod), out)

    for room in (100, 3 << 20, 9 << 20, sum(map(len, tree(mod).values())) - 50):
        card = Card(room=room)
        os.makedirs(os.path.join(card.root, 'ux0/data/warband'))
        rc, out = send(card, mod)
        check('the card is full after %d bytes: says so and stops' % room, rc == send_mod.NO_ROOM and
              'memory card full' in out and card.stored < 3 * sum(map(len, tree(mod).values())), out)
        card.room = 1 << 40
        rc, out = send(card, mod)
        check('  goes on after room was made', rc == 0 and tree(os.path.join(card.root, where)) == tree(mod), out)

    print('%d failures' % failures)
    shutil.rmtree(work)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
