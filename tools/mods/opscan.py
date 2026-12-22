"""Operations a module uses that the Android 1.071 engine does not have.

The compiled module files (scripts.txt, triggers.txt, ...) hold operation blocks:
a count, then per operation its number, argument count and arguments. The engine
skips an unknown operation ("Unrecognized opcode" in the log) and goes on, so a
missing one does not crash at once, but whatever the script expected from it does
not happen. Operations the Android Native module itself uses count as present.

Data: operations.txt next to this file (engine table + PC names).
"""
import os
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
MASK = 0x3FFFFFFF            # neg 0x80000000, this_or_next 0x40000000
FILES = ('scripts.txt', 'simple_triggers.txt', 'triggers.txt', 'mission_templates.txt', 'menus.txt',
         'presentations.txt', 'conversation.txt', 'scene_props.txt', 'tableau_materials.txt',
         'item_kinds1.txt', 'map_icons.txt')


def load_table():
    ok, pc = set(range(30)), {}          # 0-29: control operations, run outside the table
    with open(os.path.join(HERE, 'operations.txt')) as f:
        for ln in f:
            w = ln.split()
            if not w or w[0].startswith('#'):
                continue
            if w[0] == 'ok':
                ok.update(int(x) for x in w[1:])
            elif w[0] == 'pc':
                pc[int(w[1])] = w[2]
    return ok, pc


def blocks(tok, known):
    """Yield the operation list of every run 'n op argc args...' that parses with known ops."""
    i, n_tok = 0, len(tok)
    while i < n_tok:
        try:
            n = int(tok[i])
        except ValueError:
            i += 1
            continue
        if not 1 <= n <= 5000:
            i += 1
            continue
        j, ops, ok = i + 1, [], True
        for _ in range(n):
            if j + 1 >= n_tok:
                ok = False
                break
            try:
                op = int(tok[j]) & MASK
                argc = int(tok[j + 1])
            except ValueError:
                ok = False
                break
            if op not in known or not 0 <= argc <= 16 or j + 2 + argc > n_tok:
                ok = False
                break
            try:
                [int(t) for t in tok[j + 2:j + 2 + argc]]
            except ValueError:
                ok = False
                break
            ops.append(op)
            j += 2 + argc
        if ok and (n >= 2 or ops and ops[0] > 30):
            yield ops
            i = j
        else:
            i += 1


def scan(d, known):
    used, where = Counter(), {}
    for f in sorted(os.listdir(d)):
        if f.lower() not in FILES:
            continue
        with open(os.path.join(d, f), encoding='utf-8', errors='replace') as fh:
            tok = fh.read().split()
        for ops in blocks(tok, known):
            for op in ops:
                used[op] += 1
                where.setdefault(op, set()).add(f)
    return used, where


def check(module, native=None):
    """(number of operations used, [(op, name, count, files)] missing on Android)."""
    ok, pc = load_table()
    known = ok | set(pc)
    if native:
        ok = ok | set(scan(native, known)[0])
    used, where = scan(module, known)
    miss = [(op, pc.get(op, '?'), used[op], sorted(where[op])) for op in sorted(used) if op not in ok]
    return len(used), miss
