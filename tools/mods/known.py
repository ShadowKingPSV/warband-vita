"""The mods I have tried: a name for the Vita, and the options they need (prepare_mod.py adds them).

A mod is known by one of its files, byte for byte, so another version of it is not taken for the tried one.
"""
import hashlib
import os

# file, its md5, name on the Vita, options
MODS = (
    ('scripts.txt', '6b289f054ad6dad06e768e81c4f12382', 'Diplomacy', ()),
    ('scripts.txt', '1877b500e1c959661894c5fcd365fd4a', 'Floris', ()),
    ('scripts.txt', 'a66c2b9ad7151dcf79b6077f2dd8f039', 'Nordlar', ()),
    ('scripts.txt', 'e5982fab8f0810577182f6ace3791cfb', 'Rigale', ()),
    # the walls of 11 towns and one castle do not fit in the memory of a campaign: a lighter layout of the same mod
    ('scenes.txt', '09fb7024e62406c2c8410e2a6df4a5db', 'Gekokujo',
     ('--scene town_2_walls=town_1_walls,town_7_walls,town_8_walls,town_9_walls,town_13_walls,town_14_walls,'
      'town_16_walls,town_21_walls,town_23_walls,town_25_walls,town_30_walls,castle_74_exterior',)),
    # 14 MB of empty item slots
    ('item_kinds1.txt', 'b7aafe227de164c311239594755d4056', '1257AD', ('--slots item:1500-1510=290',)),
)


def find(module):
    """(name on the Vita, options) of a tried mod, or (None, ())"""
    names = {x.lower(): x for x in os.listdir(module)}
    sums = {}
    for f, md5, name, options in MODS:
        if f not in names:
            continue
        if f not in sums:
            with open(os.path.join(module, names[f]), 'rb') as h:
                sums[f] = hashlib.md5(h.read()).hexdigest()
        if sums[f] == md5:
            return name, options
    return None, ()
