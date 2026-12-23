"""Moves a range of slot numbers to lower ones (--slots item:1500-1510=290).

The engine keeps the slots of every troop, party and item in an array as long as the highest slot ever
written, 8 bytes each: 1257 AD writes slots 1505-1510 of its 1203 items, 14 MB of zeros. The numbers are
constants in the compiled files; they are changed in the operations that take a slot of that kind.

A slot number a script computes (a base plus something) is not seen here: check with
    python3 -I slots.py <module dir> item
that the ranges moved from and to are not reached that way. Saves made before the change do not fit it.
"""
import os
import re
import sys

import opscan

# set, get, eq, ge; the slot is the second parameter, in "get" (store) the third
KIND = {'troop': 500, 'party': 501, 'faction': 502, 'item': 507}
RAW = 1 << 56


def ops_at(tok, known):
    """opscan.blocks, but yields (index of the opcode, opcode, argument count)"""
    i, n_tok = 0, len(tok)
    while i < n_tok:
        got = None
        if tok[i].isdigit() and 1 <= int(tok[i]) <= 5000:
            j, got = i + 1, []
            for _ in range(int(tok[i])):
                try:
                    op, argc = int(tok[j]) & opscan.MASK, int(tok[j + 1])
                    if op not in known or not 0 <= argc <= 16 or j + 2 + argc > n_tok:
                        raise ValueError
                    for t in tok[j + 2:j + 2 + argc]:
                        int(t)
                except (ValueError, IndexError):
                    got = None
                    break
                got.append((j, op, argc))
                j += 2 + argc
        if got and (len(got) >= 2 or got[0][1] > 30):
            yield from got
            i = j
        else:
            i += 1


def slots(tok, known, kind):
    """(index of the slot parameter, its value)"""
    b = KIND[kind]
    for j, op, argc in ops_at(tok, known):
        k = 2 if op == b + 20 else 1
        if op in (b, b + 20, b + 40, b + 60) and argc > k:
            yield j + 2 + k, int(tok[j + 2 + k])


def files(module):
    known, pc = opscan.load_table()
    for f in sorted(os.listdir(module)):
        if f.lower() in opscan.FILES:
            p = os.path.join(module, f)
            with open(p, encoding='latin1', newline='') as fh:
                yield p, re.split(r'(\s+)', fh.read()), known | set(pc)


def move(module, spec):
    """Returns the number of parameters changed"""
    m = re.fullmatch(r'(\w+):(\d+)-(\d+)=(\d+)', spec)
    if not m or m[1] not in KIND:
        raise ValueError('--slots %s: want kind:first-last=new first' % spec)
    kind, a, b, to = m[1], int(m[2]), int(m[3]), int(m[4])
    todo, n = [], 0
    for path, parts, known in files(module):
        at = [i for i, t in enumerate(parts) if t and not t.isspace()]
        tok = [parts[i] for i in at]
        hit = 0
        for i, v in slots(tok, known, kind):
            if to <= v <= to + b - a:
                raise ValueError('--slots %s: slot %d is in use in %s' % (spec, v, os.path.basename(path)))
            if a <= v <= b:
                parts[at[i]] = str(v - a + to)
                hit += 1
        if hit:
            todo.append((path, ''.join(parts)))
            n += hit
    for path, text in todo:
        os.remove(path)                  # may be a hard link
        with open(path, 'w', encoding='latin1', newline='') as f:
            f.write(text)
    return n


def main(argv):
    module, kind = argv
    seen, comp = {}, {}
    for path, parts, known in files(module):
        f = os.path.basename(path)
        for _, v in slots([t for t in parts if t and not t.isspace()], known, kind):
            if 0 <= v < RAW:
                seen.setdefault(v, set()).add(f)
            else:
                comp[f] = comp.get(f, 0) + 1
    rng = []
    for v in sorted(seen):
        if rng and v - rng[-1][1] <= 1:
            rng[-1][1] = v
        else:
            rng.append([v, v])
    print('%s slots: %s' % (kind, ' '.join('%d-%d' % tuple(r) if r[0] != r[1] else str(r[0]) for r in rng)))
    print('computed slot numbers: %s' % (', '.join('%s %d' % x for x in sorted(comp.items())) or 'none'))


if __name__ == '__main__':
    main(sys.argv[1:])
