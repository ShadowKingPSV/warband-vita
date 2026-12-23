#include "armemu.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
uint8_t emu_page[1 << 20];
#ifdef EMU_PROF
uint32_t emu_prof[16384];
#endif
int (*emu_trap)(cpu_t *, int, uint32_t *);
int (*emu_import)(cpu_t *, int);

#define GP(a) ((void *)(uintptr_t)(uint32_t)(a))
#define CHK(a)                                 \
    do {                                       \
        if (!emu_page[(uint32_t)(a) >> 12]) {  \
            c->bad_addr = (a);                 \
            c->why = CPU_FAULT;                \
            goto stop;                         \
        }                                      \
    } while (0)
#define RD32(a) ({ uint32_t a_ = (a), v_; CHK(a_); memcpy(&v_, GP(a_), 4); v_; })
#define RD16(a) ({ uint32_t a_ = (a); uint16_t v_; CHK(a_); memcpy(&v_, GP(a_), 2); v_; })
#define RD8(a) ({ uint32_t a_ = (a); CHK(a_); *(uint8_t *)GP(a_); })
#define WR32(a, x) do { uint32_t a_ = (a), v_ = (x); CHK(a_); memcpy(GP(a_), &v_, 4); } while (0)
#define WR16(a, x) do { uint32_t a_ = (a); uint16_t v_ = (uint16_t)(x); CHK(a_); memcpy(GP(a_), &v_, 2); } while (0)
#define WR8(a, x) do { uint32_t a_ = (a); CHK(a_); *(uint8_t *)GP(a_) = (uint8_t)(x); } while (0)
#define BAD do { c->why = CPU_BAD; goto stop; } while (0)
#define ROR(x, n) ((n) ? ((x) >> (n) | (x) << (32 - (n))) : (x))

static int cond_ok(const cpu_t *c, uint32_t cc) {
    int r;
    switch (cc >> 1) {
    case 0: r = c->z; break;
    case 1: r = c->c; break;
    case 2: r = c->n; break;
    case 3: r = c->vf; break;
    case 4: r = c->c && !c->z; break;
    case 5: r = c->n == c->vf; break;
    case 6: r = !c->z && c->n == c->vf; break;
    default: return 1;
    }
    return (cc & 1) ? !r : r;
}
static uint32_t addc(cpu_t *c, uint32_t a, uint32_t b, uint32_t ci, int S) {
    uint64_t u = (uint64_t)a + b + ci;
    uint32_t r = (uint32_t)u;
    if (S) {
        c->n = r >> 31;
        c->z = !r;
        c->c = u >> 32 & 1;
        c->vf = ((a ^ r) & (b ^ r)) >> 31;
    }
    return r;
}
/* VFP compare: n z c v */
static void fcmp(cpu_t *c, double a, double b) {
    uint32_t f = a != a || b != b ? 3 : a == b ? 6 : a < b ? 8 : 2;
    c->fpscr = (c->fpscr & 0x0fffffff) | f << 28;
}
static int32_t d2i(double d, int rz) {
    if (d != d)
        return 0;
    if (!rz)
        d = nearbyint(d);
    return d >= 2147483647.0 ? 0x7fffffff : d <= -2147483648.0 ? (int32_t)0x80000000 : (int32_t)d;
}
static uint32_t d2u(double d, int rz) {
    if (d != d || d <= 0)
        return 0;
    if (!rz)
        d = nearbyint(d);
    return d >= 4294967295.0 ? 0xffffffffu : (uint32_t)d;
}
static int vfp(cpu_t *c, uint32_t i) { /* data processing and register transfers, cp10 / cp11; 0: unknown */
    int dp = (i >> 8) & 1;
    uint32_t Rt = (i >> 12) & 15;
#define SD ((i >> 12 & 15) << 1 | (i >> 22 & 1))
#define SN ((i >> 16 & 15) << 1 | (i >> 7 & 1))
#define SM ((i & 15) << 1 | (i >> 5 & 1))
#define DD ((i >> 12 & 15) | (i >> 22 & 1) << 4)
#define DN ((i >> 16 & 15) | (i >> 7 & 1) << 4)
#define DM ((i & 15) | (i >> 5 & 1) << 4)
    if ((i >> 21 & 0x7f) == 0x62) { /* two registers */
        uint32_t Rt2 = (i >> 16) & 15;
        if (dp) {
            if (i >> 20 & 1)
                c->r[Rt] = (uint32_t)c->v.d[DM], c->r[Rt2] = (uint32_t)(c->v.d[DM] >> 32);
            else
                c->v.d[DM] = c->r[Rt] | (uint64_t)c->r[Rt2] << 32;
        } else if (i >> 20 & 1)
            c->r[Rt] = c->v.s[SM], c->r[Rt2] = c->v.s[SM + 1];
        else
            c->v.s[SM] = c->r[Rt], c->v.s[SM + 1] = c->r[Rt2];
        return 1;
    }
    if ((i >> 24 & 15) != 14)
        return 0;
    if (i & 16) {
        if ((i & 0x0fe00f7f) == 0x0e000a10) {
            if (i >> 20 & 1)
                c->r[Rt] = c->v.s[SN];
            else
                c->v.s[SN] = c->r[Rt];
            return 1;
        }
        if ((i & 0x0fff0fff) == 0x0ef10a10) {
            if (Rt == 15)
                c->n = c->fpscr >> 31, c->z = c->fpscr >> 30 & 1, c->c = c->fpscr >> 29 & 1, c->vf = c->fpscr >> 28 & 1;
            else
                c->r[Rt] = c->fpscr;
            return 1;
        }
        if ((i & 0x0fff0fff) == 0x0ee10a10) {
            c->fpscr = c->r[Rt];
            return 1;
        }
        if ((i & 0x0fd00f7f) == 0x0e000b10) { /* vmov.32 d[x], r */
            uint32_t w = (DN << 1) | (i >> 21 & 1);
            c->v.s[w] = c->r[Rt];
            return 1;
        }
        if ((i & 0x0fd00f7f) == 0x0e100b10) {
            uint32_t w = (DN << 1) | (i >> 21 & 1);
            c->r[Rt] = c->v.s[w];
            return 1;
        }
        return 0;
    }
    uint32_t o = (i >> 20 & 0xb), op6 = i >> 6 & 1;
    if (dp) {
        double *d = &c->v.df[DD], n = c->v.df[DN], m = c->v.df[DM];
        switch (o) {
        case 0: *d = *d + (op6 ? -(n * m) : n * m); return 1;
        case 1: *d = -*d + (op6 ? -(n * m) : n * m); return 1;
        case 2: *d = op6 ? -(n * m) : n * m; return 1;
        case 3: *d = op6 ? n - m : n + m; return 1;
        case 8: if (op6) return 0; *d = n / m; return 1;
        }
    } else {
        float *d = &c->v.f[SD], n = c->v.f[SN], m = c->v.f[SM];
        volatile float t;
        switch (o) {
        case 0: t = n * m; *d = *d + (op6 ? -t : t); return 1;
        case 1: t = n * m; *d = -*d + (op6 ? -t : t); return 1;
        case 2: t = n * m; *d = op6 ? -t : t; return 1;
        case 3: *d = op6 ? n - m : n + m; return 1;
        case 8: if (op6) return 0; *d = n / m; return 1;
        }
    }
    if (o != 0xb)
        return 0;
    if (!op6) { /* vmov imm */
        uint32_t im = (i >> 12 & 0xf0) | (i & 15);
        if (dp)
            c->v.d[DD] = (uint64_t)((im >> 7) << 15 | ((im >> 6 & 1) ? 0x3fc0 : 0x4000) | (im & 63)) << 48;
        else
            c->v.s[SD] = (im >> 7) << 31 | ((im >> 6 & 1) ? 0x3e000000 : 0x40000000) | (im & 63) << 19;
        return 1;
    }
    uint32_t o2 = i >> 16 & 15, b7 = i >> 7 & 1;
    double m = dp ? c->v.df[DM] : c->v.f[SM];
    switch (o2) {
    case 0:
        if (dp)
            c->v.d[DD] = b7 ? c->v.d[DM] & ~(1ull << 63) : c->v.d[DM];
        else
            c->v.s[SD] = b7 ? c->v.s[SM] & 0x7fffffff : c->v.s[SM];
        return 1;
    case 1:
        if (dp) {
            if (b7) c->v.df[DD] = sqrt(m); else c->v.d[DD] = c->v.d[DM] ^ 1ull << 63;
        } else {
            if (b7) c->v.f[SD] = sqrtf(c->v.f[SM]); else c->v.s[SD] = c->v.s[SM] ^ 0x80000000u;
        }
        return 1;
    case 4:
        fcmp(c, dp ? c->v.df[DD] : c->v.f[SD], m);
        return 1;
    case 5:
        fcmp(c, dp ? c->v.df[DD] : c->v.f[SD], 0.0);
        return 1;
    case 7:
        if (dp) c->v.f[SD] = (float)c->v.df[DM]; else c->v.df[DD] = c->v.f[SM];
        return 1;
    case 8: {
        double x = b7 ? (double)(int32_t)c->v.s[SM] : (double)c->v.s[SM];
        if (dp) c->v.df[DD] = x;
        else c->v.f[SD] = b7 ? (float)(int32_t)c->v.s[SM] : (float)c->v.s[SM];
        return 1;
    }
    case 12:
        c->v.s[SD] = d2u(m, b7);
        return 1;
    case 13:
        c->v.s[SD] = (uint32_t)d2i(m, b7);
        return 1;
    }
    return 0;
}

void emu_run(cpu_t *c) {
    uint32_t i, pc = c->r[15];
    uint64_t ic = c->icount;
    uint32_t *r = c->r;
    c->why = CPU_OK;
#define R(n) ((n) == 15 ? pc + 8 : r[n])
    for (;;) {
        if (pc >= 0xffff0000u) {
            if (pc == EMU_RET) {
                c->why = CPU_DONE;
                break;
            }
            r[15] = pc;
            c->icount = ic;
            int im = emu_import(c, (int)(pc - 0xffff1000u) >> 2);
            if (im == 2) {
                pc = r[15];
                continue;
            }
            if (im) {
                c->why = c->why ? c->why : CPU_STOP;
                break;
            }
            pc = r[14] & ~1u;
            continue;
        }
        if (!emu_page[pc >> 12]) {
            c->bad_addr = pc;
            c->why = CPU_FAULT;
            break;
        }
        i = *(uint32_t *)GP(pc);
        ic++;
        if (pc >> 28 == 7) {
            c->fcount++;
#ifdef EMU_PROF
            emu_prof[(pc & 0xffff) >> 2]++;
#endif
        }
        if ((i & 0xfffffff0u) == EMU_UDF) {
            r[15] = pc;
            c->icount = ic;
            int t = emu_trap(c, (int)(i & 15), &i);
            if (t == 2) {
                c->why = CPU_STOP;
                break;
            }
            if (t == 1) {
                pc = r[15];
                continue;
            }
        }
        uint32_t cc = i >> 28;
        uint32_t next = pc + 4;
        if (cc < 14) {
            if (!cond_ok(c, cc)) {
                pc = next;
                continue;
            }
        } else if (cc == 15) {
            if ((i & 0x0d70f000) == 0x0550f000 || (i & 0x0f000000) == 0x07000000) { /* pld, dmb */
                pc = next;
                continue;
            }
            if ((i & 0x0eb80090) == 0x02800010 && (i >> 5 & 1) == 0) { /* vmov.i32 etc: cmode 0 or e with imm */
                uint32_t im = (i >> 17 & 0x80) | (i >> 12 & 0x70) | (i & 15), cm = i >> 8 & 15;
                uint32_t d = DD;
                uint64_t x;
                if (cm == 0) x = im;
                else if (cm == 14) x = im * 0x01010101u;
                else BAD;
                x |= x << 32;
                c->v.d[d] = x;
                if (i >> 6 & 1) c->v.d[d + 1] = x;
                pc = next;
                continue;
            }
            if ((i & 0x0f900000) == 0x04000000) { /* vld1 / vst1 multiple */
                uint32_t ty = i >> 8 & 15, nr = ty == 7 ? 1 : ty == 10 ? 2 : ty == 6 ? 3 : ty == 2 ? 4 : 0;
                uint32_t rn = i >> 16 & 15, rm = i & 15, a = r[rn];
                if (!nr) BAD;
                for (uint32_t k = 0; k < nr * 2; k++) {
                    if (i >> 21 & 1) c->v.s[DD * 2 + k] = RD32(a + 4 * k);
                    else WR32(a + 4 * k, c->v.s[DD * 2 + k]);
                }
                if (rm == 13) r[rn] = a + nr * 8;
                else if (rm != 15) r[rn] = a + r[rm];
                pc = next;
                continue;
            }
            if ((i & 0x0fb00f10) == 0x02200110) { /* vorr reg */
                c->v.d[DD] = c->v.d[DN] | c->v.d[DM];
                if (i >> 6 & 1) c->v.d[DD + 1] = c->v.d[DN + 1] | c->v.d[DM + 1];
                pc = next;
                continue;
            }
            BAD;
        }
        uint32_t Rn = i >> 16 & 15, Rd = i >> 12 & 15, Rs = i >> 8 & 15, Rm = i & 15;
        switch (i >> 25 & 7) {
        case 0:
            if ((i & 0x90) == 0x90) {
                uint32_t sh = i >> 5 & 3;
                if (sh == 0) {
                    uint32_t o = i >> 20 & 0xff;
                    int S = o & 1;
                    if ((o & 0xf8) == 0x18) { /* ldrex / strex */
                        if (o == 0x19) r[Rd] = RD32(r[Rn]);
                        else if (o == 0x18) { WR32(r[Rn], r[Rm]); r[Rd] = 0; }
                        else BAD;
                        break;
                    }
                    switch (o >> 1) {
                    case 0: { uint32_t x = r[Rm] * r[Rs]; r[Rn] = x; if (S) c->n = x >> 31, c->z = !x; break; }
                    case 1: { uint32_t x = r[Rm] * r[Rs] + r[Rd]; r[Rn] = x; if (S) c->n = x >> 31, c->z = !x; break; }
                    case 3: r[Rn] = r[Rd] - r[Rm] * r[Rs]; break;
                    case 2: { uint64_t x = (uint64_t)r[Rm] * r[Rs] + r[Rd] + r[Rn]; r[Rd] = (uint32_t)x; r[Rn] = x >> 32; break; }
                    case 4: case 5: case 6: case 7: {
                        uint64_t x = (o >> 1) < 6 ? (uint64_t)r[Rm] * r[Rs] : (uint64_t)((int64_t)(int32_t)r[Rm] * (int32_t)r[Rs]);
                        if ((o >> 1) & 1) x += r[Rd] | (uint64_t)r[Rn] << 32;
                        r[Rd] = (uint32_t)x; r[Rn] = x >> 32;
                        if (S) c->n = x >> 63, c->z = !x;
                        break;
                    }
                    default: BAD;
                    }
                    break;
                }
                /* halfword, signed, dual */
                uint32_t P = i >> 24 & 1, U = i >> 23 & 1, W = i >> 21 & 1, Ld = i >> 20 & 1;
                uint32_t off = i >> 22 & 1 ? (i >> 4 & 0xf0) | (i & 15) : r[Rm];
                uint32_t b = R(Rn), a = U ? b + off : b - off, ea = P ? a : b;
                if (Ld) {
                    uint32_t x = sh == 1 ? RD16(ea) : sh == 2 ? (uint32_t)(int8_t)RD8(ea) : (uint32_t)(int16_t)RD16(ea);
                    if (!P || W) r[Rn] = a;
                    r[Rd] = x;
                } else if (sh == 1) {
                    WR16(ea, r[Rd]);
                    if (!P || W) r[Rn] = a;
                } else if (sh == 2) {
                    uint32_t x = RD32(ea), y = RD32(ea + 4);
                    if (!P || W) r[Rn] = a;
                    r[Rd] = x; r[Rd + 1] = y;
                } else {
                    WR32(ea, r[Rd]); WR32(ea + 4, r[Rd + 1]);
                    if (!P || W) r[Rn] = a;
                }
                break;
            }
            if ((i & 0x01900000) == 0x01000000) { /* misc */
                uint32_t o = i >> 21 & 3, o2 = i >> 4 & 15;
                if (o2 == 1 && o == 1) { next = r[Rm]; if (next < 0xffff0000u) next &= ~1u; break; }
                if (o2 == 3 && o == 1) { uint32_t t = r[Rm]; r[14] = pc + 4; next = t; break; }
                if (o2 == 1 && o == 3) { r[Rd] = r[Rm] ? (uint32_t)__builtin_clz(r[Rm]) : 32; break; }
                if ((o2 & 9) == 8) {
                    int32_t x = o2 & 2 ? (int32_t)r[Rm] >> 16 : (int16_t)r[Rm], y = o2 & 4 ? (int32_t)r[Rs] >> 16 : (int16_t)r[Rs];
                    if (o == 0) r[Rn] = (uint32_t)(x * y) + r[Rd];
                    else if (o == 3) r[Rn] = (uint32_t)(x * y);
                    else if (o == 1) {
                        int64_t t = (int64_t)(int32_t)r[Rm] * y >> 16;
                        r[Rn] = (uint32_t)t + (o2 & 2 ? 0 : r[Rd]);
                    } else BAD;
                    break;
                }
                BAD;
            }
            /* fall through */
        case 1: {
            uint32_t o = i >> 21 & 15, S = i >> 20 & 1, op2, sc = c->c;
            if (i >> 25 & 1) {
                if ((i & 0x0ff00000) == 0x03000000) { r[Rd] = (i >> 4 & 0xf000) | (i & 0xfff); break; }
                if ((i & 0x0ff00000) == 0x03400000) { r[Rd] = (r[Rd] & 0xffff) | ((i >> 4 & 0xf000) | (i & 0xfff)) << 16; break; }
                if ((i & 0x0ff0f000) == 0x0320f000) break; /* nop */
                uint32_t rot = i >> 7 & 30;
                op2 = ROR(i & 0xff, rot);
                if (rot) sc = op2 >> 31;
            } else {
                uint32_t m = R(Rm), ty = i >> 5 & 3, n;
                if (i & 16) {
                    n = r[Rs] & 0xff;
                    if (Rm == 15) BAD;
                    if (!n) op2 = m;
                    else switch (ty) {
                    case 0: op2 = n < 32 ? m << n : 0; sc = n < 33 ? (n == 32 ? m & 1 : m >> (32 - n) & 1) : 0; break;
                    case 1: op2 = n < 32 ? m >> n : 0; sc = n < 33 ? m >> (n - 1) & 1 : 0; break;
                    case 2: if (n > 31) { op2 = (uint32_t)((int32_t)m >> 31); sc = op2 & 1; } else { op2 = (uint32_t)((int32_t)m >> n); sc = m >> (n - 1) & 1; } break;
                    default: n &= 31; op2 = ROR(m, n); sc = op2 >> 31;
                    }
                } else {
                    n = i >> 7 & 31;
                    switch (ty) {
                    case 0: op2 = m << n; if (n) sc = m >> (32 - n) & 1; break;
                    case 1: if (n) { op2 = m >> n; sc = m >> (n - 1) & 1; } else { op2 = 0; sc = m >> 31; } break;
                    case 2: if (n) { op2 = (uint32_t)((int32_t)m >> n); sc = m >> (n - 1) & 1; } else { op2 = (uint32_t)((int32_t)m >> 31); sc = m >> 31; } break;
                    default: if (n) { op2 = ROR(m, n); sc = op2 >> 31; } else { op2 = m >> 1 | c->c << 31; sc = m & 1; }
                    }
                }
            }
            uint32_t a = o == 13 || o == 15 ? 0 : R(Rn), x;
            switch (o) {
            case 0: case 8: x = a & op2; break;
            case 1: case 9: x = a ^ op2; break;
            case 2: case 10: x = addc(c, a, ~op2, 1, (int)S); break;
            case 3: x = addc(c, op2, ~a, 1, (int)S); break;
            case 4: case 11: x = addc(c, a, op2, 0, (int)S); break;
            case 5: x = addc(c, a, op2, c->c, (int)S); break;
            case 6: x = addc(c, a, ~op2, c->c, (int)S); break;
            case 7: x = addc(c, op2, ~a, c->c, (int)S); break;
            case 12: x = a | op2; break;
            case 13: x = op2; break;
            case 14: x = a & ~op2; break;
            default: x = ~op2;
            }
            if (S && (o < 2 || o == 8 || o == 9 || o > 11)) c->n = x >> 31, c->z = !x, c->c = sc;
            if (o < 8 || o > 11) {
                if (Rd == 15) next = x & ~3u;
                else r[Rd] = x;
            }
            break;
        }
        case 3:
            if (i & 16) { /* media */
                uint32_t o = i >> 20 & 0x1f, o2 = i >> 5 & 7;
                if ((o & 0x1e) == 0x1e && (o2 & 3) == 2) { uint32_t w = (i >> 16 & 31) + 1, l = i >> 7 & 31; r[Rd] = r[Rm] >> l & (w == 32 ? ~0u : (1u << w) - 1); break; }
                if ((o & 0x1e) == 0x1a && (o2 & 3) == 2) { uint32_t w = (i >> 16 & 31) + 1, l = i >> 7 & 31; r[Rd] = (uint32_t)((int32_t)(r[Rm] << (32 - w - l)) >> (32 - w)); break; }
                if ((o & 0x1e) == 0x1c && (o2 & 3) == 0) {
                    uint32_t m = i >> 16 & 31, l = i >> 7 & 31, w = m - l + 1, mk = (w == 32 ? ~0u : (1u << w) - 1) << l;
                    r[Rd] = (r[Rd] & ~mk) | (Rm == 15 ? 0 : r[Rm] << l & mk);
                    break;
                }
                if (o == 0x15 && (o2 & 6) == 0) { int64_t x = (int64_t)(int32_t)r[Rm] * (int32_t)r[Rs]; if (Rd != 15) x += (int64_t)((uint64_t)r[Rd] << 32); if (o2 & 1) x += 0x80000000ll; r[Rn] = (uint32_t)(x >> 32); break; }
                if (o2 == 3 && (o & 0x18) == 8) { /* sxt / uxt */
                    uint32_t x = ROR(r[Rm], (i >> 7 & 24));
                    switch (o & 7) {
                    case 2: x = (uint32_t)(int8_t)x; break;
                    case 3: x = (uint32_t)(int16_t)x; break;
                    case 6: x &= 0xff; break;
                    case 7: x &= 0xffff; break;
                    default: BAD;
                    }
                    r[Rd] = Rn == 15 ? x : r[Rn] + x;
                    break;
                }
                if (o == 8 && (o2 == 0 || o2 == 4)) { r[Rd] = (r[Rn] & 0xffff) | (r[Rm] << (i >> 7 & 31) & 0xffff0000u); break; }
                if (o == 11 && o2 == 1) { r[Rd] = __builtin_bswap32(r[Rm]); break; }
                BAD;
            }
            /* fall through */
        case 2: {
            uint32_t off;
            if (i >> 25 & 1) {
                uint32_t m = r[Rm], n = i >> 7 & 31;
                switch (i >> 5 & 3) {
                case 0: off = m << n; break;
                case 1: off = n ? m >> n : 0; break;
                case 2: off = (uint32_t)((int32_t)m >> (n ? n : 31)); break;
                default: if (!n) BAD; off = ROR(m, n);
                }
            } else
                off = i & 0xfff;
            uint32_t P = i >> 24 & 1, b = R(Rn), a = i >> 23 & 1 ? b + off : b - off, ea = P ? a : b;
            int wb = !P || (i >> 21 & 1);
            if (i >> 20 & 1) {
                uint32_t x = i >> 22 & 1 ? RD8(ea) : RD32(ea);
                if (wb) r[Rn] = a;
                if (Rd == 15) next = x & ~1u; else r[Rd] = x;
            } else {
                if (i >> 22 & 1) WR8(ea, r[Rd]); else WR32(ea, R(Rd));
                if (wb) r[Rn] = a;
            }
            break;
        }
        case 4: {
            uint32_t l = i & 0xffff, cn = (uint32_t)__builtin_popcount(l) * 4, b = r[Rn], U = i >> 23 & 1, P = i >> 24 & 1;
            uint32_t a = U ? b + (P ? 4 : 0) : b - cn + (P ? 0 : 4), nb = U ? b + cn : b - cn;
            if (i >> 22 & 1) BAD;
            if (i >> 20 & 1) {
                uint32_t t[16];
                for (int k = 0; k < 16; k++) if (l >> k & 1) { t[k] = RD32(a); a += 4; }
                if (i >> 21 & 1) r[Rn] = nb;
                for (int k = 0; k < 15; k++) if (l >> k & 1) r[k] = t[k];
                if (l >> 15) next = t[15] & ~1u;
            } else {
                for (int k = 0; k < 16; k++) if (l >> k & 1) { WR32(a, k == 15 ? pc + 8 : r[k]); a += 4; }
                if (i >> 21 & 1) r[Rn] = nb;
            }
            break;
        }
        case 5:
            if (i >> 24 & 1) r[14] = pc + 4;
            next = pc + 8 + (uint32_t)((int32_t)(i << 8) >> 6);
            break;
        case 6: case 7: {
            uint32_t cp = i >> 8 & 15;
            if ((cp & 14) != 10 || (i >> 24 & 15) == 15) BAD;
            if ((i >> 25 & 7) == 6 && (i >> 21 & 0x7f) != 0x62) { /* load / store */
                uint32_t P = i >> 24 & 1, U = i >> 23 & 1, W = i >> 21 & 1, Ld = i >> 20 & 1, im = (i & 0xff) * 4, b = R(Rn);
                uint32_t sr = cp == 11 ? DD * 2 : SD, nw, a;
                if (P && !W) { a = U ? b + im : b - im; nw = cp == 11 ? 2 : 1; }
                else { nw = im / 4; a = U ? b : b - im; if (cp == 11) nw &= ~1u; if (W) r[Rn] = U ? b + im : b - im; }
                for (uint32_t k = 0; k < nw; k++) {
                    if (Ld) c->v.s[sr + k] = RD32(a + 4 * k);
                    else WR32(a + 4 * k, c->v.s[sr + k]);
                }
                break;
            }
            if (!vfp(c, i)) BAD;
            break;
        }
        }
        pc = next;
    }
    if (0) {
    stop:
        c->bad_pc = pc;
    }
    r[15] = pc;
    c->icount = ic;
}
