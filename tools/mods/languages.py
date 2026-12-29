#!/usr/bin/env python3
"""Language files of a prepared mod.

The prepared folder starts as a copy of the Android Native, languages/<lang>/*.csv included, and many
PC mods ship Native's files unchanged too. A translation is looked up by text id, so where a mod
gave an id a new English text the other languages showed Native's (Gekokujo in Turkish: Edo was
"Sargoth"). run() takes those lines out; the game then shows the mod's own text.

A line for the player's own troop (trp_player) goes from every language: the game would show it in
place of the name the player typed.

It also takes out of languages/en the PC lines that would replace the game's gamepad wording
("Press left mouse button to continue...").
"""
import os
import re

FILES = {'game_strings.csv': ('strings.txt', 'str_'), 'quick_strings.csv': ('quick_strings.txt', 'qstr_'),
         'dialogs.csv': ('conversation.txt', 'dlga_'), 'game_menus.csv': ('menus.txt', '(?:menu|mno)_'),
         'troops.csv': ('troops.txt', 'trp_'), 'item_kinds.csv': ('item_kinds1.txt', 'itm_'),
         'parties.csv': ('parties.txt', 'p_'), 'party_templates.csv': ('party_templates.txt', 'pt_'),
         'factions.csv': ('factions.txt', 'fac_'), 'quests.csv': ('quests.txt', 'qst_'),
         'skills.csv': ('skills.txt', 'skl_'), 'info_pages.csv': ('info_pages.txt', 'ip_')}
PC_INPUT = re.compile(r'\b(mouse|click|(shift|ctrl|control|alt|tab|space|esc\w*|enter) ?(key|bar|button)?|'
                      r'hold down|key)\b', re.I)


LONG = ('(?:menu|mno)_', 'dlga_')
PLAYER = {b'trp_player', b'trp_player_pl'}


def texts(path, prefix):
    """{id: English text, '_' for spaces} of a module text file. An id is followed by numbers and
    then its text; the first token with a letter that is not the bare id is taken."""
    d = {}
    if not os.path.exists(path):
        return d
    is_id = re.compile(prefix + r'\S')
    strip = re.compile('^' + prefix)
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            t = line.split()
            if prefix == 'qstr_':       # id text; the id is made from the text, often the same
                if len(t) > 1 and is_id.match(t[0]):
                    d.setdefault(t[0], t[1])
                continue
            for i, x in enumerate(t):
                if not is_id.match(x) or x in d:
                    continue
                # a menu option or dialog line has its conditions (any number) before the text
                for y in t[i + 1:] if prefix in LONG else t[i + 1:i + 14]:
                    if prefix in LONG and (is_id.match(y) or y == 'NO_VOICEOVER'):
                        break
                    if re.search(r'[^\W\d_]', y) and y != 'none' and not is_id.match(y) and y != strip.sub('', x):
                        d[x] = y
                        break
    return d


def read(path):
    """(list of raw lines, {id: text})"""
    if not os.path.exists(path):
        return [], {}
    with open(path, 'rb') as f:
        lines = f.read().split(b'\n')
    d = {}
    for l in lines:
        k, s, v = l.rstrip(b'\r').removeprefix(b'\xef\xbb\xbf').partition(b'|')
        if s:
            d[k] = v
    return lines, d


def drop(path, lines, keys):
    out = [l for l in lines if l.removeprefix(b'\xef\xbb\xbf').partition(b'|')[0] not in keys]
    if lines and lines[0].startswith(b'\xef\xbb\xbf') and not (out and out[0].startswith(b'\xef\xbb\xbf')):
        out[:1] = [b'\xef\xbb\xbf' + (out[0] if out else b'')]
    with open(path, 'wb') as f:
        f.write(b'\n'.join(out))


def plurals(path):
    """A troop or item with a translated name but no translated plural would show its English plural
    in lists; the translated name stands in for it. Returns the number of lines added."""
    lines, d = read(path)
    add = [k + b'_pl|' + v for k, v in d.items() if not k.endswith(b'_pl') and k + b'_pl' not in d and v.strip()]
    if add:
        with open(path, 'rb') as f:
            raw = f.read()
        nl = b'\r\n' if b'\r\n' in raw else b'\n'
        with open(path, 'wb') as f:
            f.write(raw + (b'' if raw.endswith(b'\n') else nl) + nl.join(add) + nl)
    return len(add)


def add(root, lang, folder):
    """--lang: the lines of a translation (folder/*.csv, id|text) replace or join languages/<lang>.
    Returns the number of lines."""
    n = 0
    os.makedirs(os.path.join(root, lang), exist_ok=True)
    for csv in sorted(f for f in os.listdir(folder) if f.lower() in FILES):
        _, new = read(os.path.join(folder, csv))
        p = os.path.join(root, lang, csv.lower())
        lines, _ = read(p)
        drop(p, lines, set(new))
        with open(p, 'rb') as f:
            raw = f.read()
        nl = b'\r\n' if b'\r\n' in raw else b'\n'
        with open(p, 'wb') as f:
            f.write(raw + (b'' if not raw or raw.endswith(b'\n') else nl) +
                    b''.join(k + b'|' + v + nl for k, v in new.items()))
        n += len(new)
    return n


def run(out, nat, game, extra=()):
    """extra: (language, folder) pairs of --lang. Returns {'foreign': {lang: lines taken out},
    'pc': ids taken out of languages/en, 'added': {lang: lines of --lang}}."""
    r = {'foreign': {}, 'pc': [], 'added': {}}
    root = os.path.join(out, 'languages')
    changed = {}
    for csv, (txt, prefix) in FILES.items():
        a, b = texts(os.path.join(out, txt), prefix), texts(os.path.join(nat, txt), prefix)
        changed[csv] = {k.encode() for k in a if k in b and a[k] != b[k]}
    for lang in sorted(os.listdir(root)) if os.path.isdir(root) else []:
        if lang == 'en':
            continue
        for csv, ids in changed.items():
            p = os.path.join(root, lang, csv)
            lines, mod = read(p)
            _, native = read(os.path.join(nat, 'languages', lang, csv))
            # only Native's own translation; one the mod's author wrote stays
            bad = {k for k in ids if k in mod and mod[k] == native.get(k)}
            if bad:
                drop(p, lines, bad)
                r['foreign'][lang] = r['foreign'].get(lang, 0) + len(bad)
        for x, folder in extra:
            if x == lang:
                r['added'][lang] = r['added'].get(lang, 0) + add(root, lang, folder)
        p = os.path.join(root, lang, 'troops.csv')
        lines, d = read(p)
        if PLAYER & set(d):
            drop(p, lines, PLAYER)
        for csv in ('troops.csv', 'item_kinds.csv'):
            plurals(os.path.join(root, lang, csv))
    for csv in ('ui.csv', 'uimain.csv', 'hints.csv'):
        p = os.path.join(root, 'en', csv)
        lines, mod = read(p)
        _, own = read(os.path.join(game, 'patch', 'languages', 'en', csv))
        bad = {k for k, v in mod.items() if v == own.get(k) or PC_INPUT.search(v.decode('utf-8', 'replace'))}
        if bad:
            drop(p, lines, bad)
            r['pc'] += sorted(k.decode('utf-8', 'replace') for k in bad if mod[k] != own.get(k))
    return r
