/* fastscr_core.h -- the interpreter of fastscr.c, included there twice: CORE core_n, V 0 (normal) and CORE core_v,
 * V 1 (a logged run of verify mode). Two inclusions, since a function with a label table cannot be inlined. */
/* V (verify): writes are logged, a local read before it was set or anything that cannot be undone stops the run */
static __attribute__((noinline)) int CORE(uint8_t *blk, int ctx, int depth, int np, const int64_t *par) {
#define X(n) &&L_##n,
    static const void *const lab[] = { HANDLERS(X) };
#undef X
    uint8_t *const base = PTR(blk, 0);
    const int sz = port_op_size(blk);
    uint8_t *const end = base + I32(blk, 4) * sz;
    uint8_t *lim = end; /* base while the error byte is set: every operation then goes through `slow` */
    uint8_t *op = base;
    int pend = 0; /* pend: "At <script>." still to be posted for the operation just done */
    int32_t cnt[MAXLOOP];
    uint32_t oc, arg, asg[4] = { 0, 0, 0, 0 };
    int64_t locals[NLOC], *L = locals;
    const void *const *labp = lab;
#ifdef FS_STATS
    uint32_t nops = 0;
    st_calls++;
#endif

    memset(L, 0, 8u * blk[B_NLOC]);
    __asm__("" : "+r"(labp), "+r"(L)); /* both in registers, not made again for every operation */
    a_flags[1] = 0;
    a_flags[2] = 0;

/* values */
#define p (op + OP_P)
#define RD(q) (V ? rd_v(q, L, asg) : ev(q, L))
#define P(i) RD(p + 8 * (i))
#define PUT_AT(q, v)                                                        \
    do {                                                                    \
        int64_t v_ = (v);                                                   \
        if (V)                                                              \
            put_log(q, blk, K, asg);                                        \
        if (likely(U32(q, 4) >> 24 == 17))                                  \
            L[U32(q, 0)] = v_;                                              \
        else if (!V || !v_abort)                                            \
            put_other(q, v_);                                               \
    } while (0)
#define PUT(v) PUT_AT(p, v)
/* index of the operation: only where it is asked for */
#define K ((int)((uint32_t)(op - base) / (uint32_t)sz))
/* the operation at op; repeated behind every handler */
#define GO                      \
    do {                        \
        if (V && v_abort)       \
            goto out0;          \
        FS_TRACE(blk, K);       \
        COUNT();                \
        oc = U32(op, 0);        \
        arg = U32(op, OP_H);    \
        goto *labp[arg & 255];   \
    } while (0)
#define DISP                    \
    do {                        \
        if (unlikely(op >= lim)) \
            goto slow;          \
        GO;                     \
    } while (0)
#define NEXT           \
    do {               \
        op += sz;      \
        DISP;          \
    } while (0)
#define COND(c)                                \
    do {                                       \
        if ((uint32_t)(c) ^ (oc >> 31)) {      \
            if (unlikely(oc & ORN))            \
                goto chain;                    \
            NEXT;                              \
        }                                      \
        if (oc & ORN)                          \
            NEXT;                              \
        goto fail;                             \
    } while (0)
#define JUMP(to)               \
    do {                       \
        op = base + (to) * sz; \
        DISP;                  \
    } while (0)
#define ERRCHK()               \
    do {                       \
        if (unlikely(a_flags[2])) { \
            lim = base;        \
            pend = 1;          \
        }                      \
    } while (0)

    DISP;

slow: /* the end of the block, or the error byte is set */
    if (pend) {
        f_at(blk);
        pend = 0;
    }
    if (op >= end) {
        /* the last operation (n - 1) is the engine's current one, unless it already stored that */
        op = end - sz;
        oc = U32(op, 0);
        arg = U32(op, OP_H) & 255;
        if (arg != H_CALL && arg != H_ENG) {
            I32W(a_flags, 12) = I32(blk, 4) - 1;
            I32W(a_curop, 0) = (int)(arg < H_GE ? CODE(oc) : oc);
        }
        FLUSH();
        return 1;
    }
    if (CODE(U32(op, 0)) >= 30) { /* Operation::run clears the error byte */
        a_flags[2] = 0;
        lim = end;
    } else
        pend = 1; /* a control operation leaves it: one more line */
    GO;

chain: /* true with this_or_next: skip */
    if (unlikely(lim != end)) {
        if (pend)
            f_at(blk);
        pend = 0;
        a_flags[2] = 0;
        lim = end;
    }
    do {
        op += sz;
        FS_TRACE(blk, K);
        COUNT();
        oc = U32(op, 0);
    } while (oc & ORN);
    if (op + sz == end && (U32(op, OP_H) & 255) == H_ENG) { /* `slow` counts on the engine having run it */
        I32W(a_flags, 12) = K;
        I32W(a_curop, 0) = (int)oc;
    }
    NEXT;

fail: {
    uint8_t *const to = base + I32(op, OP_J) * sz;
    if (to >= end) { /* outside any try */
        if (pend)
            f_at(blk);
        arg &= 255;
        if (arg != H_ENG && arg != H_CALL) {
            I32W(a_flags, 12) = K;
            I32W(a_curop, 0) = (int)oc;
        }
        goto out0;
    }
    op = to;
    if (likely(lim == end) && (U32(op, OP_H) & 255) == H_ELSE) { /* enter it */
        FS_TRACE(blk, K);
        COUNT();
        NEXT;
    }
    if (unlikely(lim != end) && (U32(op, OP_H) & 255) == H_ELSE) {
        FS_TRACE(blk, K);
        COUNT();
        if (pend)
            f_at(blk);
        pend = 1;
        NEXT;
    }
    DISP;
}

out0:
    FLUSH();
    return 0;

    /* ---- control ---- */
L_TRY:
L_END:
    NEXT;
L_ELSE: /* the part above went through */
    JUMP(I32(op, OP_J));
L_FOR: {
    int32_t c = (int32_t)P(1);
    cnt[arg >> 8] = c;
    PUT(c);
    if (c < (int32_t)P(2))
        NEXT;
    JUMP(I32(op, OP_J));
}
L_FORB: {
    int32_t c = (int32_t)((uint32_t)P(2) - 1u);
    cnt[arg >> 8] = c;
    PUT(c);
    if (c >= (int32_t)P(1))
        NEXT;
    JUMP(I32(op, OP_J));
}
L_FORP: {
    int32_t c = pnext(0);
    cnt[arg >> 8] = c;
    PUT(c);
    if (c < I32(PTR(a_cur_game, 0), G_PIDN))
        NEXT;
    JUMP(I32(op, OP_J));
}
L_FORA: {
    int32_t c = anext(0);
    cnt[arg >> 8] = c;
    PUT(c);
    if (c < I32(PTR(a_mission, 0), M_AGEND))
        NEXT;
    JUMP(I32(op, OP_J));
}
#define LOOP_END(step, test)                                  \
    do {                                                      \
        const int s_ = (int)(arg >> 8);                       \
        uint8_t *const so = base + s_ * sz;                   \
        const uint8_t *const sp = so + OP_P;                  \
        int32_t *const cp = &cnt[U32(so, OP_H) >> 8];         \
        int32_t c = *cp;                                      \
        *cp = c = (step);                                     \
        if (test) {                                           \
            PUT_AT(sp, c);                                          \
            op = so + sz;                                     \
            DISP;                                             \
        }                                                     \
        NEXT;                                                 \
    } while (0)
L_EFOR:
    LOOP_END((int32_t)((uint32_t)c + 1u), c < (int32_t)RD(sp + 16));
L_EFORB:
    LOOP_END((int32_t)((uint32_t)c - 1u), c >= (int32_t)RD(sp + 8));
L_EFORP:
    LOOP_END(pnext(plookup(PTR(a_cur_game, 0), (uint32_t)c) + 1), c < I32(PTR(a_cur_game, 0), G_PIDN));
L_EFORA:
    LOOP_END(anext(c + 1), c < I32(PTR(a_mission, 0), M_AGEND));
L_SP: { /* store_script_param_1, _2 */
    if (unlikely(np <= (int)(arg >> 8))) {
        if (V)
            goto stop_err;
        I32W(a_flags, 12) = K;
        sp_error(21 + (int)(arg >> 8), (int)(arg >> 8));
        ERRCHK();
        NEXT;
    }
    PUT(par[arg >> 8]);
    NEXT;
}
L_SPN: {
    int i = (int)((uint32_t)P(1) - 1u);
    if (unlikely(i < 0 || i >= np)) {
        if (V)
            goto stop_err;
        I32W(a_flags, 12) = K;
        sp_error(23, i);
        ERRCHK();
        NEXT;
    }
    PUT(par[i]);
    NEXT;
}
L_CALL: {
    const int id = (int)P(0), nc = I32(op, OP_N) - 1;
    if (unlikely(id < 0 || id >= I32(a_smgr, 4) || depth > 255)) {
        I32W(a_flags, 12) = (int)(arg >> 8);
        I32W(a_curop, 0) = 1;
        goto fail;
    }
    int64_t a[16];
    for (int i = 0; i < nc; i++)
        a[i] = P(i + 1);
    if (V && v_abort)
        goto out0;
    I32W(a_flags, 12) = (int)(arg >> 8);
    I32W(a_curop, 0) = 1;
    int r = call_blk(PTR(a_smgr, 0) + id * SCR_SZ + SCR_BLK, id, ctx, depth + 1, nc, a, V);
    if (V && v_abort)
        goto out0;
    lim = end;
    pend = 0;
    ERRCHK();
    if (r)
        NEXT;
    goto fail;
}

    /* ---- the engine ---- */
eng: /* an operation from here that needs the engine's error handling after all */
    arg = (uint32_t)K << 8 | H_ENG;
L_ENG: {
    int k = (int)(arg >> 8), cx = ctx; /* passed by address: copies, so the others can stay in registers */
    if (V && !x_allowed(op, blk, k, L, asg))
        goto out0;
    I32W(a_flags, 12) = k;
#ifdef FS_STATS
    if (!V) {
        uint32_t c = CODE(oc);
        st_eng++;
        if (c < SC_MAX && st_code[c] != 65535)
            st_code[c]++;
    }
#endif
    int r = f_run_op(blk, L, &k, &cx);
    if (V && a_flags[2])
        goto stop_err;
    ERRCHK();
    if (a_flags[1] && op + sz < end && CODE(U32(op + sz, 0)) >= 30) {
        a_flags[1] = 0;
        goto chain;
    }
    if (r)
        NEXT;
    goto fail;
}

    /* ---- conditions ---- */
L_GE:
    COND(P(0) >= P(1));
L_EQ:
    COND(P(0) == P(1));
L_GT:
    COND(P(0) > P(1));
L_BETW: {
    int64_t v = P(0);
    COND(v >= P(1) && v < P(2));
}
L_PACT:
    COND(pvalid((uint32_t)P(0)) != NULL);
L_HERO: {
    uint8_t *t = tat((uint32_t)P(0));
    if (unlikely(!t))
        goto eng;
    COND((t[T_FLAGS] >> 4) & 1);
}
L_INTOWN: {
    uint8_t *q = pvalid((uint32_t)P(0));
    if (unlikely(!q))
        goto eng;
    COND(I32(q, P_AT) == 8);
}
L_MOUNT: {
    uint8_t *t = tat((uint32_t)P(0));
    if (unlikely(!t))
        goto eng;
    COND(I32(t, T_MOUNT) >= 0);
}
L_TGUAR: {
    uint8_t *t = tat((uint32_t)P(0));
    if (unlikely(!t))
        goto eng;
    COND((U32(t, T_FLAGS) >> 24 & arg >> 8) != 0);
}
#define SLOT_ARGS(io, is)                           \
    uint8_t *vec = slots_of(arg >> 8, P(io));       \
    uint64_t s = (uint64_t)P(is);                   \
    if (unlikely(!vec || s >> 20))                  \
    goto eng
L_VEQ: {
    SLOT_ARGS(0, 1);
    COND(vec_get(vec, (uint32_t)s) == P(2));
}
L_VGE: {
    SLOT_ARGS(0, 1);
    COND(vec_get(vec, (uint32_t)s) >= P(2));
}

    /* ---- slots ---- */
L_VSET: {
    SLOT_ARGS(0, 1);
    int64_t v = P(2);
    if (V && (v_abort || !wl_add(L_VEC, vec, (uint32_t)s, blk, K)))
        goto out0;
    vec_set(vec, (uint32_t)s, v);
    NEXT;
}
L_VGET: {
    SLOT_ARGS(1, 2);
    PUT(vec_get(vec, (uint32_t)s));
    NEXT;
}

    /* ---- arithmetic ---- */
#define U(x) ((uint64_t)(x))
L_SET:
    PUT(P(1));
    NEXT;
L_ADD:
    PUT((int64_t)(U(P(0)) + U(P(1))));
    NEXT;
L_SUB:
    PUT((int64_t)(U(P(0)) - U(P(1))));
    NEXT;
L_MUL:
    PUT((int64_t)(U(P(0)) * U(P(1))));
    NEXT;
#define DIVIDE(x, y)                                                    \
    do {                                                                \
        int64_t a = (x), b = (y);                                       \
        if (unlikely(b == 0 || (b == -1 && a == INT64_MIN)))            \
            goto eng;                                                 \
        PUT(div64(a, b));                                               \
        NEXT;                                                           \
    } while (0)
L_DIV:
    DIVIDE(P(0), P(1));
L_SDIV:
    DIVIDE(P(1), P(2));
L_MOD: { /* a divisor of 0 leaves it as it is */
    int64_t a = P(0), b = P(1);
    if (b == -1)
        PUT(0);
    else if (b)
        PUT(a - div64(a, b) * b);
    NEXT;
}
L_SMOD: { /* a divisor <= 0: the destination is not written */
    int64_t a = P(1), b = P(2);
    if (b > 0)
        PUT(a - div64(a, b) * b);
    else if (V)
        goto stop_err; /* the destination may be unset */
    NEXT;
}
L_MIN: {
    int32_t a = (int32_t)P(0), b = (int32_t)P(1);
    PUT(a < b ? a : b);
    NEXT;
}
L_MAX: {
    int32_t a = (int32_t)P(0), b = (int32_t)P(1);
    PUT(a > b ? a : b);
    NEXT;
}
L_CLAMP: {
    int32_t x = (int32_t)P(0), lo = (int32_t)P(1), hi = (int32_t)P(2);
    PUT(x < lo ? lo : x >= hi ? (int32_t)((uint32_t)hi - 1u) : x);
    NEXT;
}
L_ABS: {
    int64_t a = P(0);
    PUT(a < 0 ? (int64_t)(0 - U(a)) : a);
    NEXT;
}
L_OR:
    PUT(P(0) | P(1));
    NEXT;
L_AND:
    PUT(P(0) & P(1));
    NEXT;
L_SADD:
    PUT((int64_t)(U(P(1)) + U(P(2))));
    NEXT;
L_SSUB:
    PUT((int64_t)(U(P(1)) - U(P(2))));
    NEXT;
L_SMUL:
    PUT((int64_t)(U(P(1)) * U(P(2))));
    NEXT;
L_SOR:
    PUT(P(1) | P(2));
    NEXT;
L_SAND:
    PUT(P(1) & P(2));
    NEXT;
L_RND: { /* store_random: 0 .. n - 1 */
    int32_t m = (int32_t)P(1), r = 0;
    if (m >= 2) {
        if (V && !wl_add(L_SEED, a_seed, 0, blk, K))
            goto out0;
        r = (int32_t)seed_next();
        r -= (int32_t)div64(r, m) * m;
    }
    PUT(r);
    NEXT;
}
L_RNDR: { /* store_random_in_range: a range of 1 takes no random number */
    int64_t lo = P(1);
    int32_t m = (int32_t)((uint32_t)P(2) - (uint32_t)lo), r = 0;
    if (m >= 2) {
        if (V && !wl_add(L_SEED, a_seed, 0, blk, K))
            goto out0;
        r = (int32_t)seed_next();
        r -= (int32_t)div64(r, m) * m;
    }
    PUT(lo + r);
    NEXT;
}

    /* ---- getters ---- */
#define TROOP(i)                       \
    uint8_t *t = tat((uint32_t)P(i));  \
    if (unlikely(!t))                  \
    goto eng
#define PARTY(i)                          \
    uint8_t *q = pvalid((uint32_t)P(i));  \
    if (unlikely(!q))                     \
    goto eng
L_LEVEL: {
    TROOP(1);
    PUT(I32(t, T_LEVEL));
    NEXT;
}
L_TFAC: {
    TROOP(1);
    PUT(I32(t, T_FAC));
    NEXT;
}
L_TTYPE: {
    TROOP(1);
    PUT(U32(t, T_FLAGS) & 15);
    NEXT;
}
L_REL: {
    const uint8_t *g = PTR(a_cur_game, 0);
    uint32_t a = (uint32_t)P(1), b = (uint32_t)P(2), nf = U32(g, G_NFACS);
    if (unlikely((int32_t)nf < 0 || a >= nf || b >= nf))
        goto eng;
    PUT(round_half(F32(PTR(g, G_FACS) + a * F_SZ, F_REL + 4 * b) * 100.0f));
    NEXT;
}
L_PFAC: {
    PARTY(1);
    PUT(I32(q, P_FAC));
    NEXT;
}
L_HOURS:
    PUT(I32(PTR(a_cur_game, 0), G_HOURS));
    NEXT;
L_DIST: {
    PARTY(1);
    const uint8_t *b = pvalid((uint32_t)P(2));
    if (unlikely(!b))
        goto eng;
    float dx = F32(q, P_POS) - F32(b, P_POS), dy = F32(q, P_POS + 4) - F32(b, P_POS + 4),
          dz = F32(q, P_POS + 8) - F32(b, P_POS + 8);
    float d2 = dx * dx + dy * dy;
    d2 = d2 + dz * dz;
    PUT(round_half(SQRTF(d2)));
    NEXT;
}
L_NCOMP: {
    PARTY(1);
    PUT(prisoner_from(q));
    NEXT;
}
L_NPRIS: {
    PARTY(1);
    PUT(I32(q, P_NSTK) - prisoner_from(q));
    NEXT;
}
L_STACK: {
    PARTY(1);
    int64_t i = P(2);
    if (unlikely(i < 0 || i >= I32(q, P_NSTK)))
        goto eng;
    PUT(I32(PTR(q, P_STK) + 32 * (uint32_t)i, arg >> 8));
    NEXT;
}
L_PWORD: { /* template, terrain, attached to, AI behaviour and object */
    PARTY(1);
    PUT(I32(q, arg >> 8));
    NEXT;
}
L_PICON: {
    PARTY(1);
    PUT(q[P_ICON]);
    NEXT;
}
L_TOWN: {
    PARTY(1);
    PUT(I32(q, P_AT) == 8 ? I32(q, P_AT + 4) : -1);
    NEXT;
}
L_PSIZE: {
    PARTY(1);
    const uint8_t *s = PTR(q, P_STK);
    uint32_t sum = 0;
    for (int i = 0, ns = I32(q, P_NSTK); i < ns; i++, s += 32)
        sum += U32(s, 0);
    PUT((int32_t)sum);
    NEXT;
}
L_COUNT: { /* party_count_companions_of_type, _prisoners_of_type */
    PARTY(1);
    int32_t tr = (int32_t)P(2);
    if (unlikely(!tat((uint32_t)tr)))
        goto eng;
    const uint8_t *s = PTR(q, P_STK);
    uint32_t sum = 0;
    for (int i = 0, ns = I32(q, P_NSTK); i < ns; i++, s += 32)
        if (I32(s, 4) == tr && (uint32_t)(s[8] & 1) == arg >> 8)
            sum += U32(s, 0);
    PUT((int32_t)sum);
    NEXT;
}
L_TRES: {
    int64_t v = P(0);
    if (V && !wl_add(L_CELL, a_basic + B_TRES, 0, blk, K))
        goto out0;
    I64(a_basic, B_TRES) = v;
    NEXT;
}

stop_err:
    v_abort = W_ERR;
    goto out0;
}

#undef COND
#undef DISP
#undef GO
#undef K
#undef DIVIDE
#undef ERRCHK
#undef JUMP
#undef LOOP_END
#undef NEXT
#undef P
#undef PARTY
#undef PUT
#undef p
#undef PUT_AT
#undef RD
#undef SLOT_ARGS
#undef TROOP
#undef U
#undef X
