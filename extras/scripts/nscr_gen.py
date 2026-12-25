#!/usr/bin/env python3
# Compiles Native module scripts (scripts.txt) to C for source/nativescr.c.
#   python3 -I nscr_gen.py <Modules/Native> > source/nativescr_gen.h
#   python3 -I nscr_gen.py --mods <Modules/A> <Modules/B> ... > source/nativescr_mod.h
# The second form writes the scripts of MOD_SCRIPTS as those modules have them, each different one once.
# Each script becomes "static int g_<key>(NC *c, int np, const int64_t *p)" with the engine's semantics
# (Statement_block::run_aux / Operation::run, see nativescr.c): try/else_try/try_end, try_for_range
# (_backwards), try_for_parties, this_or_next chains, neg, call_script, failure targets. Hot ops are
# native, the rest run in the engine through run_op on the same op with the C locals (X/xcond).
# Also emits the op hash of each script (FNV-1a as nativescr.c's blk_hash) and, per script, the string
# registers it (or its native callees) can write, whether it uses the engine RNG, and the locals that can
# be read before any assignment (runtime-checked: the engine would read stack garbage there).
import sys, os, re

SCRIPTS = [
    ('npc_decision_checklist_evaluate_enemy_center_for_attack', 'eval'),
    ('calculate_center_assailability_score', 'assail'),
    ('find_total_prosperity_score', 'prosp'),
    ('party_calculate_strength', 'strength'),
    ('party_count_fit_for_battle', 'fit'),
    ('party_get_ideal_size', 'ideal'),
    ('npc_decision_checklist_party_ai', 'partyai'),
    ('find_center_to_defend', 'defend'),
    ('npc_decision_checklist_troop_follow_or_not', 'follow'),
    ('troop_get_relation_with_troop', 'trel'),
    ('troop_get_player_relation', 'prel'),
    ('diplomacy_faction_get_diplomatic_status_with_faction', 'dipl'),
    ('npc_decision_checklist_peace_or_war', 'pow'),
    # map time (device profile on the world map, time running)
    ('search_troop_prisoner_of_party', 'prison'),
    ('get_closest_center', 'closest'),
    ('get_troop_attached_party', 'attached'),
    ('get_information_about_troops_position', 'trooppos'),
    ('calculate_castle_prosperities_by_using_its_villages', 'castprosp'),
    ('count_parties_of_faction_and_party_type', 'countfp'),
    ('party_count_fit_regulars', 'fitreg'),
    ('faction_get_number_of_armies', 'armies'),
    ('faction_recalculate_strength', 'facstr'),
    ('game_get_skill_modifier_for_troop', 'skillmod'),
    # AI recalculation (#38 profile: 25 ms subtree, 5.5 ms self)
    ('find_center_to_attack_alt', 'fcatk'),
    ('init_ai_calculation', 'initai'),  # runs with the pcsb table (nativescr.c n_initai)
]
# Other modules: what stopped their world map longest (the daily war and peace decisions, prices, production)
# written by hand in nativescr.c, above the generated code
BY_HAND = {'countfp': 'q_countfp'}
MOD_SCRIPTS = [
    ('npc_decision_checklist_peace_or_war', 'pow'),
    ('diplomacy_faction_get_diplomatic_status_with_faction', 'dipl'),
    ('troop_get_relation_with_troop', 'trel'),
    ('dplmc_get_faction_truce_length_with_faction', 'truce'),
    ('dplmc_translate_inactive_player_supporter_faction_2', 'trans2'),
    ('dplmc_store_troop_is_female_reg', 'femreg'),
    ('dplmc_helper_get_troop1_troop2_family_slot_aux', 'famslot'),
    ('update_trade_good_price_for_party', 'price'),
    ('center_get_production', 'prod'),
    ('center_get_consumption', 'cons'),
    ('good_price_affects_good_production', 'gpa'),
    ('center_get_goods_availability', 'goods'),
    ('party_get_ideal_size', 'ideal'),
    ('faction_get_number_of_armies', 'armies'),
    ('party_count_fit_regulars', 'fitreg'),
    ('faction_recalculate_strength', 'facstr'),
    ('game_check_party_sees_party', 'sees'),  # asked for every party another one might see (ptick.c vis_c)
    # called by those above
    ('get_relation_between_parties', 'partrel'),
    ('troop_get_player_relation', 'prel'),
    ('dplmc_get_troop_standing_in_faction', 'standing'),
    ('dplmc_get_troop_morality_value', 'moral'),
    ('distance_between_factions', 'facdist'),
    ('raf_aor_faction_to_region', 'region'),
    ('cf_dplmc_troop_is_female', 'cffemale'),
    ('get_gender', 'gender'),
    ('gender_fix', 'genderfix'),
    ('randomly_start_war_peace_new', 'warpeace'), # all decisions of a day in one run: see pow_tab in nativescr.c
]
GO_ON = {'randomly_start_war_peace_new'}  # (a declared war or peace is bytecode)
INLINE = {'dplmc_get_faction_truce_length_with_faction'}  # called 400 times a decision: written into its caller
# Hand-written scripts (native callees for the call graph)
C40 = {'party_calculate_and_set_nearby_friend_enemy_follower_strengths': 'pcs', 'process_alarms': 'alarms',
       'lord_get_home_center': 'home', 'troop_get_family_relation_to_troop': 'family',
       'get_kingdom_lady_social_determinants': 'lady'}

def load(d):
    """a module's scripts and global variables"""
    global names, bodies, sid_of, gvars
    lines = open(os.path.join(d, 'scripts.txt'), encoding='latin-1').read().split('\n')
    names, bodies = [], []
    for i in range(int(lines[1])):
        names.append(lines[2 + 2 * i].split()[0])
        v = [int(x) for x in lines[3 + 2 * i].split()]
        k, j, ops = v[0], 1, []
        for _ in range(k):
            c = v[j]; m = v[j + 1]
            ops.append((c, v[j + 2:j + 2 + m])); j += 2 + m
        bodies.append(ops)
    sid_of = {nm: i for i, nm in enumerate(names)}
    try:
        gvars = [l.strip() for l in open(os.path.join(d, 'variables.txt'), encoding='latin-1') if l.strip()]
    except OSError:
        gvars = []

def fnv(h, w):
    for b in range(4):
        h ^= (w >> (8 * b)) & 0xff
        h = (h * 0x01000193) & 0xffffffff
    return h

def blk_hash(ops):
    h = fnv(0x811c9dc5, len(ops))
    for c, ps in ops:
        h = fnv(h, c & 0xffffffff)
        h = fnv(h, len(ps))
        for p in ps[:16]:
            h = fnv(h, p & 0xffffffff)
            h = fnv(h, (p >> 32) & 0xffffffff)
    return h

class P:
    def __init__(self, v):
        v &= (1 << 64) - 1
        self.raw = v
        hi = v >> 32
        if hi & 0x80000000:
            self.kind, self.x = 'c', v - (1 << 64)
        else:
            t = (hi >> 24) & 127
            lo = v & 0xffffffff
            if t == 0: self.kind, self.x = 'c', v
            elif t == 1: self.kind, self.x = 'r', lo
            elif t == 2: self.kind, self.x = 'g', lo
            elif t == 17: self.kind, self.x = 'l', lo
            else: self.kind, self.x = 'c', v & 0x00ffffffffffffff
    def e(self):  # int64 value
        if self.kind == 'l': return 'L[%d]' % self.x
        if self.kind == 'r': return 'REG(%d)' % self.x
        if self.kind == 'g': return 'GLOB(%d)' % self.x
        return lit(self.x)
    def e32(self):  # low word as int32 (loop bounds, try_for_range start)
        if self.kind == 'c':
            lo = self.raw & 0xffffffff
            return '%d' % (lo - (1 << 32) if lo & 0x80000000 else lo)
        return '(int32_t)' + self.e()
    def set(self, val):
        if self.kind == 'l': return 'L[%d] = %s;' % (self.x, val)
        if self.kind == 'r': return 'REG_SET(%d, %s);' % (self.x, val)
        if self.kind == 'g': return 'GLOB_SET(%d, %s);' % (self.x, val)
        raise Exception('bad destination %x' % self.raw)

def lit(x):
    if x == -(1 << 63): return 'INT64_MIN'
    if -2147483648 <= x <= 2147483647: return '%d' % x if x >= 0 else '(%d)' % x
    return '%dLL' % x if x >= 0 else '(%dLL)' % x

COND_NATIVE = {30, 31, 32, 33, 132, 540, 541, 542, 560, 561, 562, 567, 1507}
COND_X = {130, 131, 200, 546, 1508}
LOOPS = {6, 7, 11}
X_PURE_LOCAL = {424, 526, 1602, 1665, 1680, 2157, 2170, 2172, 710, 2290, 2291}
X_STR = {2319, 2320, 2322, 2330, 2335, 2341, 2342}
X_RNG = {2136}
X_POS = {1625}
X_PWORD = {1639}  # party float at +768 (party_set_..., undone as a word in verify mode)
X_NOUNDO = {1106, 1113}
NATIVE = {2133, 2105, 2106, 2107, 2108, 2110, 2111, 2112, 2119, 2120, 2121, 2122, 2123, 2270, 2204, 2173, 1506,
          2190, 2281, 520, 521, 522, 501, 502, 1650, 1652, 1653, 1654, 2171,
          527, 1608, 1609,  # item_get_slot, party_get_current_terrain, party_get_template_id
          1631, 1632, 1694, 2075}  # party_count_companions/prisoners_of_type, party_get_attached_to, set_trigger_result
# destination param index of value ops (written), and whether the destination is also read
DEST = {2133: 0, 2105: 0, 2106: 0, 2107: 0, 2108: 0, 2110: 0, 2111: 0, 2112: 0, 2119: 0, 2120: 0, 2121: 0, 2122: 0,
        2123: 0, 2270: 0, 2204: 0, 2173: 0, 1506: 0, 2190: 0, 2281: 0, 520: 0, 521: 0, 522: 0, 1650: 0, 1652: 0,
        1653: 0, 1654: 0, 2171: 0, 424: 0, 526: 0, 1602: 0, 1609: 0, 1665: 0, 1680: 0, 1694: 0, 2170: 0, 2172: 0,
        710: 0, 2136: 0, 527: 0, 1608: 0, 2157: 0, 21: 0, 22: 0, 23: 0, 1631: 0, 1632: 0, 1694: 0, 2290: 0, 2291: 0}
DEST_READ = {2105, 2106, 2107, 2108, 2110, 2111, 2112}

def is_cond(b):
    return b in COND_NATIVE or b in COND_X

def structure(ops):
    nops = len(ops)
    start, end = {}, {}
    st = []
    for k, (c, ps) in enumerate(ops):
        b = c & 0x0fffffff
        if b == 4 or b in LOOPS: st.append(k)
        elif b == 5:
            assert st, 'else_try outside try'
            start[k] = st[-1]
        elif b == 3:
            s = st.pop(); end[s] = k; start[k] = s
    assert not st
    for k, (c, ps) in enumerate(ops):
        if c & 0x0fffffff == 5: end[k] = end[start[k]]
    fail = {}
    for k in range(nops):
        d, t = 0, None
        for j in range(k + 1, nops):
            b = ops[j][0] & 0x0fffffff
            if b == 4 or b in LOOPS: d += 1
            elif b == 3:
                if d == 0: t = j; break
                d -= 1
            elif b == 5 and d == 0: t = j; break
        fail[k] = t
    return start, end, fail

def failgoto(ops, fail, k):
    t = fail[k]
    if t is None: return 'return 0;'
    if ops[t][0] & 0x0fffffff == 5: return 'goto o_%d;' % (t + 1)
    return 'goto o_%d;' % t

def reads_writes(c, ps):
    b = c & 0x0fffffff
    P_ = [P(v) for v in ps]
    rd, wr = set(), set()
    if b in (21, 22, 23):
        wr.add(P_[0].x) if P_[0].kind == 'l' else None
        return rd, wr
    if b == 1:
        for q in P_:
            if q.kind == 'l': rd.add(q.x)
        return rd, wr
    if b in LOOPS:
        if P_[0].kind == 'l': wr.add(P_[0].x)
        for q in P_[1:]:
            if q.kind == 'l': rd.add(q.x)
        return rd, wr
    for i, q in enumerate(P_):
        if q.kind != 'l': continue
        if b in DEST and i == DEST[b]:
            wr.add(q.x)
            if b in DEST_READ: rd.add(q.x)
        else:
            rd.add(q.x)
    return rd, wr

def flow(ops):
    """the operations that can follow each one"""
    nops = len(ops)
    start, end, fail = structure(ops)
    succ = {k: [] for k in range(nops)}
    k = 0
    chains = {}
    while k < nops:
        c = ops[k][0]
        if c & 0x40000000 and is_cond(c & 0x0fffffff):
            m = k
            while ops[m][0] & 0x40000000: m += 1
            for j in range(k, m): chains[j] = m
            k = m + 1
        else:
            k += 1
    for k, (c, ps) in enumerate(ops):
        b = c & 0x0fffffff
        nx = k + 1
        if b == 5:
            succ[k] = [end[k] + 1]
        elif b == 3:
            s = start[k]
            if ops[s][0] & 0x0fffffff in LOOPS: succ[k] = [s + 1, k + 1]
            else: succ[k] = [k + 1]
        elif b in LOOPS:
            succ[k] = [k + 1, end[k] + 1]
        elif b == 1 or is_cond(b):
            f = fail[k]
            ft = nops if f is None else (f + 1 if ops[f][0] & 0x0fffffff == 5 else f)
            succ[k] = [nx, ft]
            if k in chains: succ[k].append(chains[k] + 1)
        else:
            succ[k] = [nx]
    return succ

def uninit(ops):
    """locals possibly read before assignment: [(op, local)]"""
    nops = len(ops)
    succ = flow(ops)
    ALL = frozenset(range(256))
    IN = {k: ALL for k in range(nops + 1)}
    IN[0] = frozenset()
    changed = True
    while changed:
        changed = False
        for k in range(nops):
            rd, wr = reads_writes(*ops[k])
            out = IN[k] | wr
            for s in succ[k]:
                nv = IN[s] & out
                if nv != IN[s]:
                    IN[s] = nv; changed = True
    res = []
    for k in range(nops):
        rd, wr = reads_writes(*ops[k])
        for l in sorted(rd):
            if l not in IN[k]: res.append((k, l))
    return res

def name_of(c, ps):
    return '%s%s%d %s' % ('neg|' if c & 0x80000000 else '', 'or|' if c & 0x40000000 else '', c & 0x0fffffff,
                          ', '.join(P(v).e() for v in ps))

def inline(k, sid, args, base):
    """script sid written in place of operation k (a call_script) of its caller, its locals from base on"""
    ops = []
    for c, ps in bodies[sid]:
        ops.append((c, [v + base if P(v).kind == 'l' else v for v in ps]))
    o, sregs, rng, need, calls, un, posm, cheat, nloc = gen('', sid, '', ops)[:9]
    assert not sregs and not rng and not calls and not un and not posm and not cheat and need <= len(args)
    decl = [l for l in o if l.startswith('    int32_t n')]
    i = next(j for j, l in enumerate(o) if l.startswith('    (void)np;')) + 1
    o = [l for l in o[i:-2] if not l.startswith('    /* ')]
    t = '\n'.join(o)
    assert 'return 0;' not in t and 'asg_' not in t and 'X(c' not in t and 'xcond(' not in t
    for j in range(len(args), 0, -1):
        t = t.replace('p[%d]' % (j - 1), 'a%d_' % j)
    t = t.replace('goto o_', 'goto i%d_' % k)
    t = re.sub(r'(?m)^o_(\d+):', r'i%d_\1:' % k, t)
    if not re.search(r'(?m)^i%d_\d+:$' % k, t.split('\n')[-1]):
        t += '\ni%d_%d:' % (k, len(ops))
    out = ['    { /* %s, in place */' % names[sid], '        const int64_t ' + ', '.join('a%d_ = %s' % (j + 1, a) for j, a in enumerate(args)) + ';']
    return out + decl + ['    a_flags[1] = a_flags[2] = 0;'] + t.split('\n') + ['    ;', '    }'], nloc

def fits(ops, k, pat, env):
    """ops[k:] against 'op a b; !op a b' (! neg, | this_or_next; L.x a local, R0 register 0, #x any number, 12 this
    number): the names are bound in env, None if something is different"""
    env = dict(env)
    for i, f in enumerate(pat.split(';')):
        f = f.split()
        fl = {'!': 0x80000000, '|': 0x40000000}.get(f[0][0], 0)
        if k + i >= len(ops): return None
        c, ps = ops[k + i]
        if c & 0xffffffff != fl | int(f[0].lstrip('!|')) or len(ps) != len(f) - 1: return None
        for v, a in zip(ps, f[1:]):
            q = P(v)
            if a[0] == 'L':
                if q.kind != 'l' or env.setdefault(a, q.x) != q.x: return None
            elif a[0] == 'R':
                if q.kind != 'r' or q.x != int(a[1:]): return None
            elif q.kind != 'c': return None
            elif a[0] == '#':
                if env.setdefault(a, q.x) != q.x: return None
            elif q.x != int(a): return None
    env['n'] = len(pat.split(';'))
    return env

def live_in(ops, k0, ls):
    """which of the locals ls can be read at or after operation k0 before they are written"""
    seen, st, res = set(), [(k0, frozenset(ls))], set()
    succ = flow(ops)
    while st:
        k, l = st.pop()
        if k >= len(ops) or not l or (k, l) in seen: continue
        seen.add((k, l))
        rd, wr = reads_writes(*ops[k])
        res |= rd & l
        for s in succ[k]: st.append((s, l - wr))
    return res

# npc_decision_checklist_peace_or_war: the loops nativescr.c does with a table of all parties (pow_tab, pow_ties)
POW_RESET = '6 L.f #f0 #f1; 502 L.f 12 0; 3'
POW_BY_ID = ('11 L.p; 2133 L.v 0; 4; 33 L.p #c0 #c1; 2133 L.v 3; 5; 33 L.p #c1 #c2; 2133 L.v 2; 5; 33 L.p #c2 #c3; '
             '2133 L.v 1; 5; 1609 L.t L.p; 31 L.t #tmpl; 2133 L.v 2; 3; 2204 L.h L.p; 521 L.s1 L.p 61; 521 L.s2 L.p 62; ')
POW_BY_TYPE = ('11 L.p; 2133 L.v 0; 2204 L.h L.p; 521 L.s1 L.p 61; 521 L.s2 L.p 62; 4; 33 L.h #f0 #f1; |541 L.p 0 2; '
               '|541 L.p 0 3; |541 L.p 0 13; |541 L.p 0 31; 541 L.p 0 7; 521 L.v L.p 56; !32 L.v 0; 2157 L.t L.p; '
               '32 L.t 1; 1 #strength L.p 1; 2133 L.v R0; 3; ')
POW_ADD = ('4; 33 L.h #f0 #f1; 522 L.w L.h 12; 2105 L.w L.v; 502 L.h 12 L.w; 3; 4; 31 L.h L.other; 2105 L.so L.v')
POW_END = '5; 31 L.h L.self; 2105 L.own L.v; 3; 3'
POW_TIES = ('6 L.b #f0 #f1; !31 L.b L.a; 522 L.s L.b 12; 1 #truce L.a L.b; 4; 32 R0 60; 2122 R0 L.s #mul; 2108 R0 #div; '
            '2105 L.n60 R0; 2105 L.n40 R0; 5; 32 R0 40; 2122 R0 L.s #mul; 2108 R0 #div; 2105 L.n40 R0; 3; 3')
TRUCE = ('23 L.a 1; 23 L.b 2; 2133 L.r 0; 4; 33 L.a #f0 #f1; 33 L.b #f0 #f1; !31 L.a L.b; 2120 L.s L.b #s0; 2106 L.s #f0; '
         '522 L.r L.a L.s; 3; 2133 R0 L.r')
POW_LAST = '6 L.x #lo #hi; 2133 L.a 0; 2204 L.g L.x; 31 L.g L.self; 2281 L.d L.p L.x; !32 L.d #far; 2133 L.a 1; 3'

def pow_plan(ops, start, end, fail):
    """{'k': constants, 'reset', 'loop': operations, 'ties': {op: env}, 'last': {op}} or None"""
    r = [k for k in range(len(ops)) if fits(ops, k, POW_RESET, {})]
    if len(r) != 1: return None
    reset = r[0]
    loop = end[reset] + 1
    env = None
    for by_type, head in enumerate((POW_BY_ID, POW_BY_TYPE)):
        env = env or fits(ops, loop, head + POW_ADD, fits(ops, reset, POW_RESET, {}))
        if env: break
    assert env, 'the loop over the parties is not known'
    e = end[loop]
    env = fits(ops, e - 4, POW_END, env)
    assert env and fail[loop + (len((head + POW_ADD).split(';')) - 2)] == e - 4, 'end of the loop over the parties'
    inside = range(loop, e + 1)
    assert not live_in(ops, e + 1, {env[x] for x in ('L.p', 'L.v', 'L.t', 'L.h', 'L.s1', 'L.s2', 'L.w', 'L.f')})
    wr = set()
    for k in inside: wr |= reads_writes(*ops[k])[1]
    assert env['L.self'] not in wr and env['L.other'] not in wr and env['L.own'] not in {env['L.v'], env['L.so']}
    assert sum(env['L.own'] in reads_writes(*ops[k])[1] for k in inside) == 1
    assert not live_in(ops, loop, {env['L.f']})
    ties, last = {}, {}
    for k in range(len(ops)):
        t = fits(ops, k, POW_TIES, {x: env[x] for x in ('#f0', '#f1')})
        if t:
            tr = bodies[t['#truce']]
            u = fits(tr, 0, TRUCE, {x: env[x] for x in ('#f0', '#f1')})
            assert u and u['n'] == len(tr) and end[k] == k + t['n'] - 1
            assert not live_in(ops, end[k] + 1, {t['L.b']}) and names[t['#truce']] in INLINE
            t['#s0'] = u['#s0']
            t['hash'] = (t['#truce'], blk_hash(tr))
            ties[k] = t
        t = fits(ops, k, POW_LAST, {})
        if t and not by_type and k in inside and end[k] == k + t['n'] - 1 and env['#c0'] <= t['#lo'] < t['#hi'] <= env['#c3']:
            if not live_in(ops, end[k] + 1, {t['L.x'], t['L.g'], t['L.d']}): last[k] = t
    env.update(by_type=by_type, reset=reset, loop=loop, ties=ties, last=last)
    return env

def gen(key, sid, where='Native', ops=None):
    ops = ops or bodies[sid]
    nops = len(ops)
    nlocals = 1 + max([P(v).x for c, ps in ops for v in ps if P(v).kind == 'l'] + [-1])
    inl = {}  # script id -> hash of those written in place
    start, end, fail = structure(ops)
    targets = set()
    for k in range(nops):
        t = fail[k]
        if t is not None:
            targets.add(t + 1 if ops[t][0] & 0x0fffffff == 5 else t)
        b = ops[k][0] & 0x0fffffff
        if b == 5: targets.add(end[k] + 1)
        if b in LOOPS: targets.add(end[k] + 1); targets.add(k + 1)
        if k and ops[k - 1][0] & 0x40000000 and not is_cond(b): targets.add(k + 1)  # skipped, see below
    pw = pow_plan(ops, start, end, fail) if names[sid] == 'npc_decision_checklist_peace_or_war' and key else None
    if pw: targets.add(pw['loop'])
    un = uninit(ops)
    risky = sorted(set(l for _, l in un))
    assert len(risky) <= 32, risky
    rbit = {l: 1 << i for i, l in enumerate(risky)}
    unread = set(un)
    sregs, rng, need = set(), False, 0
    posm, cheat, nloc = set(), False, 0
    calls = []
    out = []
    w = out.append
    w('/* %s (%s #%d, %d ops, hash %08X) */' % (names[sid], where, sid, nops, blk_hash(ops)))
    w('static int %s_%s(NC *c, int np, const int64_t *p) {' % ('g' if where == 'Native' else 'm', key))
    w('    int64_t *L = c->L, v_;')
    w('    uint32_t asg_ = 0;')
    w('    int t_;')
    loops = [k for k in range(nops) if ops[k][0] & 0x0fffffff in LOOPS]
    if loops: w('    int32_t ' + ', '.join('n%d' % k for k in loops) + ';')
    if pw:
        w('    static const powk_t pk_ = { %d, %d, { %s }, %d, %d, %d };'
          % (pw['reset'], pw['by_type'], ', '.join('%d' % pw.get('#c%d' % j, 0) for j in range(4)), pw.get('#tmpl', 0),
             pw['#f0'], pw['#f1']))
        w('    int tab_, i_ = 0; /* tab_: the loops over all parties are done but for a few of them (pow_tab) */')
    w('    (void)np; (void)p; (void)v_; (void)asg_; (void)t_;')

    def asg(l):
        return ' asg_ |= %du;' % rbit[l] if l in rbit else ''

    def setd(q, val):
        s = q.set(val)
        if q.kind == 'l' and q.x in rbit: s = '{ ' + s + asg(q.x) + ' }'
        return s

    def chk_reads(k):
        r = []
        for (kk, l) in un:
            if kk == k: r.append('if (!(asg_ & %du)) { UNINIT(c, %d); CK; }' % (rbit[l], k))
        return r

    def cexpr(k):
        """truth of a condition op (neg applied), may call helpers"""
        c, ps = ops[k]
        b = c & 0x0fffffff
        neg = bool(c & 0x80000000)
        Q = [P(v) for v in ps]
        if b in COND_X:
            return 'xcond(c, %d)' % k  # neg applied by the engine
        if b == 30: e = '(%s >= %s)' % (Q[0].e(), Q[1].e())
        elif b == 31: e = '(%s == %s)' % (Q[0].e(), Q[1].e())
        elif b == 32: e = '(%s > %s)' % (Q[0].e(), Q[1].e())
        elif b == 33: e = 'betw(%s, %s, %s)' % (Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 132: e = 'pactive(c->g, %s)' % Q[0].e()
        elif b == 540: e = 'G_tslot_eq(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 541: e = 'G_pslot_eq(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 542: e = 'G_fslot_eq(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 560: e = 'G_tslot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 561: e = 'G_pslot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 562: e = 'G_fslot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 567: e = 'G_islot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 1507: e = 'G_thero(c, %d, %s)' % (k, Q[0].e())
        else: raise Exception('cond %d' % b)
        return '!' + e if neg else e

    k = 0
    while k < nops:
        c, ps = ops[k]
        b = c & 0x0fffffff
        Q = [P(v) for v in ps]
        for q in Q:
            if q.kind == 'g' and q.x == gvars.index('cheat_mode'): cheat = True
            if q.kind == 'l': nloc = max(nloc, q.x + 1)
            if q.kind == 'r': assert q.x < 128
        if k in targets: w('o_%d:' % k)
        w('    /* %d: %s */' % (k, name_of(c, ps)))
        for s in chk_reads(k): w('    ' + s)
        fg = failgoto(ops, fail, k)
        if b == 4:
            pass
        elif b == 5:
            w('    goto o_%d;' % (end[k] + 1))
        elif b == 3:
            s = start[k]
            sb = ops[s][0] & 0x0fffffff
            if sb == 6 or sb == 7:
                bound = P(ops[s][1][2] if sb == 6 else ops[s][1][1])
                op_ = '++' if sb == 6 else '--'
                cmpv = '<' if sb == 6 else '>='
                w('    n%d%s;' % (s, op_))
                w('    if (n%d %s %s) { %s goto o_%d; }' % (s, cmpv, bound.e32(), setd(P(ops[s][1][0]), '(int64_t)n%d' % s), s + 1))
            elif sb == 11:
                if pw and s == pw['loop']:
                    w('    if (tab_) {')
                    w('        if ((i_ = pow_next(i_ + 1, L[%d])) < 0) goto o_%d;' % (pw['L.other'], k + 1))
                    w('        L[%d] = pow_id(c, i_);' % pw['L.p'])
                    w('        goto o_%d;' % (s + 1))
                    w('    }')
                w('    n%d = pnext(c->g, n%d);' % (s, s))
                w('    if (n%d < ld32(c->g + G_PIDN)) { %s goto o_%d; }' % (s, setd(P(ops[s][1][0]), '(int64_t)n%d' % s), s + 1))
        elif b in (6, 7):
            assert len(Q) == 3, 'loop params'
            if pw and k == pw['reset']:
                w('    tab_ = pow_tab(c, &pk_, L[%d], L[%d], &L[%d]);' % (pw['L.self'], pw['L.other'], pw['L.own']))
                w('    CK;')
                w('    if (tab_) goto o_%d;' % pw['loop'])
            if pw and k in pw['ties']:
                t = pw['ties'][k]
                w('    if (c->depth > 255) return 0;')
                w('    if (!pow_ties(c, %d, L[%d], %d, %d, %d, %d, %d, &L[%d], &L[%d], &L[%d])) CK; /* to %d */'
                  % (k, t['L.a'], t['#f0'], t['#f1'], t['#s0'], t['#mul'], t['#div'], t['L.s'], t['L.n60'], t['L.n40'], end[k]))
                assert t['#f1'] - t['#f0'] > 1
                if asg(t['L.s']): w('   ' + asg(t['L.s']))
                inl[t['hash'][0]] = t['hash'][1]
                k = end[k] + 1
                continue
            if b == 6 and pw and k in pw['last']:
                w('    n%d = tab_ ? %d : %s; /* only the last one counts */' % (k, pw['last'][k]['#hi'] - 1, Q[1].e32()))
            elif b == 6:
                w('    n%d = %s;' % (k, Q[1].e32()))
            if b == 6:
                w('    %s' % setd(Q[0], '(int64_t)n%d' % k))
                w('    if (!(n%d < %s)) goto o_%d;' % (k, Q[2].e32(), end[k] + 1))
            else:
                w('    n%d = %s - 1;' % (k, Q[2].e32()))
                w('    %s' % setd(Q[0], '(int64_t)n%d' % k))
                w('    if (!(n%d >= %s)) goto o_%d;' % (k, Q[1].e32(), end[k] + 1))
        elif b == 11:
            if pw and k == pw['loop']:
                w('    if (tab_) {')
                w('        if ((i_ = pow_next(0, L[%d])) < 0) goto o_%d;' % (pw['L.other'], end[k] + 1))
                w('        L[%d] = pow_id(c, i_);' % pw['L.p'])
                w('        goto o_%d;' % (k + 1))
                w('    }')
            w('    n%d = pfirst_from(c->g, 0);' % k)
            w('    %s' % setd(Q[0], '(int64_t)n%d' % k))
            w('    if (!(n%d < ld32(c->g + G_PIDN))) goto o_%d;' % (k, end[k] + 1))
        elif b in (21, 22, 23):
            idx = 1 if b == 21 else 2 if b == 22 else None
            if b == 23:
                assert Q[1].kind == 'c'
                idx = Q[1].x
            need = max(need, idx)
            w('    %s' % setd(Q[0], 'p[%d]' % (idx - 1)))
        elif b == 1:
            assert Q[0].kind == 'c'
            callee = names[Q[0].x]
            if where != 'Native' and callee in INLINE:
                w('    if (c->depth > 255) %s' % fg)
                o_, n_ = inline(k, Q[0].x, [q.e() for q in Q[1:]], nlocals)
                out += o_
                nloc = max(nloc, n_)
                inl[Q[0].x] = blk_hash(bodies[Q[0].x])
                k += 1
                continue
            calls.append(callee)
            w('    t_ = nscall(c, %d); /* %s */' % (k, callee))
            w('    CK;')
            w('    if (!t_) %s' % fg)
        elif is_cond(b):
            if c & 0x40000000:
                m = k
                while ops[m][0] & 0x40000000:
                    assert is_cond(ops[m][0] & 0x0fffffff), 'or-chain of a non-condition op %d' % m
                    m += 1
                if not is_cond(ops[m][0] & 0x0fffffff):  # the engine skips whatever comes next when one was true
                    assert m not in targets and ops[m][0] & 0x0fffffff not in LOOPS | {1, 3, 4, 5}
                    for j in range(k + 1, m):
                        w('    /* %d: %s */' % (j, name_of(*ops[j])))
                        for s in chk_reads(j): w('    ' + s)
                    w('    t_ = %s;' % ' || '.join(cexpr(j) for j in range(k, m)))
                    w('    CK;')
                    w('    if (t_) goto o_%d;' % (m + 1))
                    k = m
                    continue
                for j in range(k + 1, m + 1):
                    w('    /* %d: %s */' % (j, name_of(*ops[j])))
                    for s in chk_reads(j): w('    ' + s)
                    assert j not in targets
                w('    t_ = %s;' % ' || '.join(cexpr(j) for j in range(k, m + 1)))
                w('    CK;')
                w('    if (!t_) %s' % failgoto(ops, fail, m))
                k = m + 1
                continue
            ex = cexpr(k)
            if ex.startswith('(') or ex.startswith('!(') or ex.startswith('betw') or ex.startswith('!betw') or 'pactive' in ex:
                w('    if (!%s) %s' % (ex if ex.startswith('(') else '(' + ex + ')', fg))
            else:
                w('    t_ = %s;' % ex)
                w('    CK;')
                w('    if (!t_) %s' % fg)
        elif b in NATIVE:
            d = Q[0] if b not in (501, 502, 2075) else None
            if b == 2133: w('    %s' % setd(d, Q[1].e()))
            elif b == 2105: w('    %s' % setd(d, 'ADD64(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2106: w('    %s' % setd(d, 'SUB64(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2107: w('    %s' % setd(d, 'MUL64(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2108:
                w('    if (G_div(c, %d, %s, %s, &v_)) %s' % (k, d.e(), Q[1].e(), setd(d, 'v_')))
                w('    CK;')
            elif b == 2110: w('    %s' % setd(d, 'MIN32(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2111: w('    %s' % setd(d, 'MAX32(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2112: w('    %s' % setd(d, 'CLAMP32(%s, %s, %s)' % (d.e(), Q[1].e(), Q[2].e())))
            elif b == 2119:
                w('    if (G_mod(c, %d, %s, %s, &v_)) %s' % (k, Q[1].e(), Q[2].e(), setd(d, 'v_')))
                w('    CK;')
            elif b == 2120: w('    %s' % setd(d, 'ADD64(%s, %s)' % (Q[1].e(), Q[2].e())))
            elif b == 2121: w('    %s' % setd(d, 'SUB64(%s, %s)' % (Q[1].e(), Q[2].e())))
            elif b == 2122: w('    %s' % setd(d, 'MUL64(%s, %s)' % (Q[1].e(), Q[2].e())))
            elif b == 2123:
                w('    if (G_div(c, %d, %s, %s, &v_)) %s' % (k, Q[1].e(), Q[2].e(), setd(d, 'v_')))
                w('    CK;')
            elif b == 2270: w('    %s' % setd(d, '(int64_t)ld32(c->g + G_HOURS)'))
            elif b == 2075:  # set_trigger_result (basic_game + 0x770, int64)
                w('    TRES_SET(%s);' % Q[0].e())
                w('    CK;')
            elif b in (1631, 1632):  # party_count_companions_of_type / party_count_prisoners_of_type
                w('    if (G_count(c, %d, %s, %s, %d, &v_)) %s' % (k, Q[1].e(), Q[2].e(), 1 if b == 1632 else 0, setd(d, 'v_')))
                w('    CK;')
            elif b in (1608, 1609):
                w('    if (G_pword(c, %d, %s, %s, &v_)) %s' % (k, Q[1].e(), 'P_TERRAIN' if b == 1608 else 'P_TEMPL', setd(d, 'v_')))
                w('    CK;')
            elif b in (501, 502):
                fn = 'G_pset' if b == 501 else 'G_fset'
                w('    %s(c, %d, %s, %s, %s);' % (fn, k, Q[0].e(), Q[1].e(), Q[2].e()))
                w('    CK;')
            else:
                fn = {2204: 'G_pfac', 2173: 'G_tfac', 1506: 'G_ttype', 2190: 'G_rel', 2281: 'G_dist', 520: 'G_tget',
                      521: 'G_pget', 522: 'G_fget', 527: 'G_iget', 1650: 'G_ncomp', 1652: 'G_stroop', 1653: 'G_ssize',
                      1654: 'G_swound', 2171: 'G_level', 1694: 'G_attached'}[b]
                args = ', '.join(q.e() for q in Q[1:])
                w('    if (%s(c, %d, %s, &v_)) %s' % (fn, k, args, setd(d, 'v_')))
                w('    CK;')
        elif b in X_PURE_LOCAL:
            assert Q[0].kind in 'lr', 'X op with a non-local destination at %d' % k # a register: x_pre logs it
            w('    X(c, %d);%s' % (k, asg(Q[0].x) if Q[0].kind == 'l' else ''))
            w('    CK;')
        elif b in X_STR:
            assert Q[0].kind == 'c' and Q[0].x < 64
            sregs.add(Q[0].x)
            w('    X(c, %d); /* s%d (copied before the first write) */' % (k, Q[0].x))
            w('    CK;')
        elif b in X_RNG:
            assert Q[0].kind == 'l'
            rng = True
            w('    X(c, %d); /* engine RNG (seed copied before the first use) */%s' % (k, asg(Q[0].x)))
            w('    CK;')
        elif b in X_POS:
            assert Q[0].kind == 'c' and Q[0].x < 8
            posm.add(Q[0].x)
            w('    X(c, %d); /* position register %d (copied before the first write) */' % (k, Q[0].x))
            w('    CK;')
        elif b in X_PWORD:
            w('    X(c, %d); /* party float +768 (logged before the write) */' % k)
            w('    CK;')
        elif b in X_NOUNDO:
            w('    XI(c, %d); /* not undoable: verify mode stops here */' % k)
            w('    CK;')
        else:
            raise Exception('%s op %d: opcode %d not handled' % (key, k, b))
        k += 1
    w('o_%d:' % nops)
    w('    return 1;')
    w('}')
    used = set(re.findall(r'goto (o_\d+);', '\n'.join(out)))
    out = [l for l in out if not (re.fullmatch(r'o_\d+:', l) and l[:-1] not in used)]
    assert nloc <= 128
    return out, sregs, rng, need, calls, un, posm, cheat, nloc, inl

# write set of a script's bytecode with all its callees (bytecode or native): what running it can change.
# Used when a C frame cannot finish exactly inside the write log: its call then runs as bytecode with
# these cells logged first. unk: something not loggable (messages, quest notes, unknown ops, variable slots).
WSL = 16
def wset(sid, memo, stack=()):
    if sid in memo: return memo[sid]
    if sid in stack: return None  # recursion: handled by the caller's merge (same ops)
    W = {'regs': set(), 'globs': set(), 's': set(), 'pos': set(), 'rng': False, 'fs': set(), 'ps': set(), 'unk': []}
    for k, (c, ps) in enumerate(bodies[sid]):
        b = c & 0x0fffffff
        Q = [P(x) for x in ps]
        def dst(q):
            if q.kind == 'r': W['regs'].add(q.x)
            elif q.kind == 'g': W['globs'].add(q.x)
            elif q.kind != 'l': W['unk'].append('op%d dest' % k)
        if b in (3, 4, 5): continue
        if b == 1:
            if Q[0].kind != 'c': W['unk'].append('op%d call' % k); continue
            sub = wset(Q[0].x, memo, stack + (sid,))
            if sub is None: continue
            for f in ('regs', 'globs', 's', 'pos', 'fs', 'ps'): W[f] |= sub[f]
            W['rng'] = W['rng'] or sub['rng']
            W['unk'] += sub['unk']
        elif b in LOOPS or b in DEST: dst(Q[0])
        elif b in COND_NATIVE or b in COND_X: continue
        elif b in X_STR:
            if Q[0].kind == 'c' and 0 <= Q[0].x < 128: W['s'].add(Q[0].x)
            else: W['unk'].append('op%d sreg' % k)
        elif b in X_POS:
            if Q[0].kind == 'c' and 0 <= Q[0].x < 128: W['pos'].add(Q[0].x)
            else: W['unk'].append('op%d pos' % k)
        elif b in (501, 502):
            if Q[1].kind == 'c' and 0 <= Q[1].x < (1 << 20): W['ps' if b == 501 else 'fs'].add(Q[1].x)
            else: W['unk'].append('op%d slot' % k)
        elif b == 2075: W['unk'].append('op%d trigger result' % k)
        else: W['unk'].append('op%d opcode %d' % (k, b))
    for c, ps in bodies[sid]:
        if c & 0x0fffffff in X_RNG: W['rng'] = True
    if len(W['globs']) >= WSL or len(W['fs']) >= WSL or len(W['ps']) >= WSL: W['unk'].append('lists')
    memo[sid] = W
    return W

def wrow(nm, W):
    def m4(st):
        v = [0, 0, 0, 0]
        for x in st: v[x >> 5] |= 1 << (x & 31)
        return '{ ' + ', '.join('0x%Xu' % x for x in v) + ' }'
    def lst(st):
        return '{ ' + ', '.join(str(x) for x in sorted(st)[:WSL - 1] + [-1]) + ' }'
    return '    { "%s", %s, %s, %s, %d, %d, %s, %s, %s }, /* %s */' % (
        nm, m4(W['regs']), m4(W['s']), m4(W['pos']), 1 if W['rng'] else 0, 1 if W['unk'] else 0,
        lst(W['globs']), lst(W['fs']), lst(W['ps']), ('not loggable: ' + ', '.join(W['unk'][:3])) if W['unk'] else 'loggable')

def native(d):
    load(d)
    keys = dict(SCRIPTS)
    res = {}
    for nm, key in SCRIPTS:
        res[nm] = gen(key, sid_of[nm])
    # what a call can change through its native callees (hand-written ones included: family/lady write s11)
    C40_SREG = {'troop_get_family_relation_to_troop': {11}, 'get_kingdom_lady_social_determinants': {11}}
    C40_CALLS = {'get_kingdom_lady_social_determinants': ['troop_get_family_relation_to_troop'],
                 'lord_get_home_center': ['lord_get_home_center']}
    nat = set(keys) | set(C40)
    def closure(nm, seen):
        if nm in seen: return set(), False, set(), False
        seen.add(nm)
        if nm not in res:
            s = set(C40_SREG.get(nm, ())); r = False; pm = set(); ch = False
            calls = C40_CALLS.get(nm, [])
        else:
            o, s, r, need, calls, un, pm, ch, nloc, inl = res[nm]
            s = set(s); pm = set(pm)
        for cnm in calls:
            if cnm not in nat: continue
            cs, cr, cp, cc = closure(cnm, seen)
            s |= cs; r = r or cr; pm |= cp; ch = ch or cc
        return s, r, pm, ch
    print('/* nativescr_gen.h: generated by extras/scripts/nscr_gen.py from Native scripts.txt (C41). Do not edit. */')
    for nm, key in SCRIPTS:
        if key in BY_HAND:
            continue
        print('\n'.join(res[nm][0]))
        print()
    print('/* table rows: name, key, op hash, params needed, function, locals used, string registers written (own and')
    print(' * native callees), position registers written, engine RNG, the global $cheat_mode + 1 if it reads it (then:')
    print(' * bytecode unless that is 0) */')
    print('#define NSCR_GEN_ROWS \\')
    rows = []
    for nm, key in SCRIPTS:
        o, s, r, need, calls, un, pm, ch, nloc, inl = res[nm]
        cs, cr, cp, cc = closure(nm, set())
        mask = sum(1 << x for x in cs)
        pmask = sum(1 << x for x in cp)
        nonnat = [cn for cn in calls if cn not in nat]
        rows.append('    NATG("%s", "%s", 0x%08XU, %d, %s, %d, 0x%XULL, 0x%XU, %d, %d), /* bytecode callees: %s; reads '
                    'before assignment possible: %s */'
                    % (nm, key, blk_hash(bodies[sid_of[nm]]), need, BY_HAND.get(key, 'g_' + key), nloc, mask, pmask, 1 if cr else 0,
                       gvars.index('cheat_mode') + 1 if cc else 0, ' '.join(sorted(set(nonnat))) or '-',
                       ' '.join('op%d:l%d' % x for x in un) or '-'))
    print(' \\\n'.join(rows))
    print()
    print('/* write sets (bytecode with all callees): name, registers, string registers, position registers, RNG, not')
    print(' * loggable, globals, faction slots, party slots (lists end with -1) */')
    print('#define WSL %d' % WSL)
    print('#define NSCR_W_ROWS \\')
    memo = {}
    print(' \\\n'.join(wrow(nm, wset(sid_of[nm], memo)) for nm in [n for n, _ in SCRIPTS] + list(C40)))
    print()
    for v in ('cheat_mode', 'g_talk_troop', 'g_concession_demanded', 'g_use_current_ai_object_as_s8',
              'number_of_report_to_army_quest_notes'):
        print('#define GV_%s %d' % (v, gvars.index(v)))
    # Hand-written script hashes (same function as blk_hash in nativescr.c): a check of this generator
    for nm, key in C40.items():
        print('/* C40 %s hash %08X */' % (key, blk_hash(bodies[sid_of[nm]])))

def mods(dirs):
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'source', 'nativescr_gen.h')
    seen = {(int(h, 16), ()) for h in re.findall(r'NATG\("\w+", "\w+", 0x([0-9A-F]+)U', open(here).read())}
    hand = set(C40)
    keys = dict(MOD_SCRIPTS)
    print('/* nativescr_mod.h: generated by extras/scripts/nscr_gen.py --mods from the scripts.txt of the modules named')
    print(' * below. Do not edit. Scripts a module shares with Native or with one before it are not repeated. */')
    rows = []
    for d in dirs:
        load(d)
        mod = os.path.basename(os.path.normpath(d))
        cheat = gvars.index('cheat_mode') + 1
        res = {nm: gen('%s_%08X' % (key, blk_hash(bodies[sid_of[nm]])), sid_of[nm], mod) for nm, key in MOD_SCRIPTS if nm in sid_of}
        def closure(nm, done):
            if nm in done or nm not in res: return set(), False, set(), False
            done.add(nm)
            o, s, r, need, calls, un, pm, ch, nloc, inl = res[nm]
            s, pm = set(s), set(pm)
            for cnm in calls:
                cs, cr, cp, cc = closure(cnm, done)
                s |= cs; r = r or cr; pm |= cp; ch = ch or cc
            return s, r, pm, ch
        for nm, key in MOD_SCRIPTS:
            if nm not in res: continue
            o, s, r, need, calls, un, pm, ch, nloc, inl = res[nm]
            h = blk_hash(bodies[sid_of[nm]])
            if (h, tuple(sorted(inl.items()))) in seen: continue
            seen.add((h, tuple(sorted(inl.items()))))
            assert len(inl) <= 1
            print('\n'.join(o))
            print()
            cs, cr, cp, cc = closure(nm, set())
            bc = sorted(set(cn for cn in calls if cn not in res and cn not in hand))
            i_, ih = list(inl.items())[0] if inl else (-1, 0)
            assert nm not in GO_ON or not un
            rows.append('    NATM("%s", "%s", 0x%08XU, %d, m_%s_%08X, %d, 0x%XULL, 0x%XU, %d, %d, %d, 0x%08XU, %d), /* %s; callees left: %s; reads '
                        'before assignment possible: %s */' % (nm, key, h, need, key, h, nloc, sum(1 << x for x in cs),
                        sum(1 << x for x in cp), 1 if cr else 0, cheat if cc else 0, i_, ih, nm in GO_ON, mod, ' '.join(bc) or '-',
                        ' '.join('op%d:l%d' % x for x in un) or '-'))
    print('/* table rows as in nativescr_gen.h; the last three: a script written in place in this one')
    print(' * (-1: none), its hash, goes on in C after a bytecode script it calls */')
    print('#define NSCR_MOD_ROWS \\')
    print(' \\\n'.join(rows))

if __name__ == '__main__':
    if sys.argv[1] == '--mods':
        mods(sys.argv[2:])
    else:
        native(sys.argv[1])
