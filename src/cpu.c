/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cpu.c - 80186/286-Real-Mode-Interpreter mit verzoegert berechneten Flags. */
#include "pc.h"
#include <string.h>

Cpu cpu;
u8 ram[0x110000] __attribute__((aligned(64)));
u64 icount; s32 slice_len;

static const u8 par_tab[16] = {1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1};
static inline int parity(u32 v){ v &= 0xff; return par_tab[(v ^ (v >> 4)) & 15]; }

void set_seg(int i, u32 v){ cpu.s[i] = (u16)v; cpu.sb[i] = (v & 0xffff) << 4; }

u32 get_flags(void){
    u32 f = 0xF002 & 0x0FFF;
    f |= cpu.cf & 1;
    if (parity(cpu.zsp)) f |= 4;
    f |= cpu.af & 0x10;
    if (!cpu.zsp) f |= 0x40;
    if (cpu.zsp < 0) f |= 0x80;
    f |= cpu.it | cpu.df << 10;
    f |= (cpu.of >> 4) & 0x800;
    return f;
}
static void set_arith(u32 f){
    cpu.cf = f & 1; cpu.af = f & 0x10;
    if (f & 0x40) cpu.zsp = 0;
    else { cpu.zsp = (f & 4) ? 3 : 1; if (f & 0x80) cpu.zsp |= ~0xff; }
}
void set_flags(u32 f){
    set_arith(f);
    cpu.it = f & 0x300; cpu.df = f >> 10 & 1;
    cpu.of = (f & 0x800) << 4;
}
static inline u32 r16(u32 a){
    if (__builtin_expect(!(a & 1), 1)) return *(const u16 *)(const void *)(ram + a);
    return rd16(a);
}
static inline void w16(u32 a, u32 v){
    if (__builtin_expect(!(a & 1), 1)) *(u16 *)(void *)(ram + a) = (u16)v; else wr16(a, v);
}
static inline void push(u32 v){ rSP -= 2; w16(cpu.sb[SS] + rSP, v); }
static inline u32 pop(void){ u32 v = r16(cpu.sb[SS] + rSP); rSP += 2; return v; }

void cpu_int(int n){
    push(get_flags()); push(cpu.s[CS]); push(cpu.ip);
    cpu.iff = cpu.tf = 0;
    cpu.ip = rd16(n * 4); set_seg(CS, rd16(n * 4 + 2));
}

/* --- Rechenwerk --- */
#define FL(res,sx) (cpu.zsp = (sx)(res))
static inline u32 add16(u32 a,u32 b,u32 c){ u32 r=a+b+c; FL(r,s16); cpu.cf=r>>16; cpu.of=(a^r)&(b^r); cpu.af=a^b^r; return r; }
static inline u32 sub16(u32 a,u32 b,u32 c){ u32 r=a-b-c; FL(r,s16); cpu.cf=r>>31; cpu.of=(a^b)&(a^r); cpu.af=a^b^r; return r; }
static inline u32 add8(u32 a,u32 b,u32 c){ u32 r=a+b+c; FL(r,s8); cpu.cf=r>>8; cpu.of=((a^r)&(b^r))<<8; cpu.af=a^b^r; return r; }
static inline u32 sub8(u32 a,u32 b,u32 c){ u32 r=a-b-c; FL(r,s8); cpu.cf=r>>31; cpu.of=((a^b)&(a^r))<<8; cpu.af=a^b^r; return r; }
static inline u32 log16(u32 r){ FL(r,s16); cpu.cf=cpu.of=cpu.af=0; return r; }
static inline u32 log8(u32 r){ FL(r,s8); cpu.cf=cpu.of=cpu.af=0; return r; }
static inline __attribute__((always_inline)) u32 alu16(int op,u32 a,u32 b){
    switch(op){ case 0:return add16(a,b,0); case 1:return log16(a|b); case 2:return add16(a,b,cpu.cf);
    case 3:return sub16(a,b,cpu.cf); case 4:return log16(a&b); case 5:return sub16(a,b,0); case 6:return log16(a^b);
    default: sub16(a,b,0); return a; } }
static inline __attribute__((always_inline)) u32 alu8(int op,u32 a,u32 b){
    switch(op){ case 0:return add8(a,b,0); case 1:return log8(a|b); case 2:return add8(a,b,cpu.cf);
    case 3:return sub8(a,b,cpu.cf); case 4:return log8(a&b); case 5:return sub8(a,b,0); case 6:return log8(a^b);
    default: sub8(a,b,0); return a; } }

static u32 shift(int op, u32 v, u32 n, int bits){
    u32 mask = bits == 16 ? 0xffff : 0xff, top = bits - 1, r = v, cf = cpu.cf;
    n &= 31; if (!n) return v;
    switch (op) {
    case 0: { u32 k = n & (bits-1); r = ((v << k) | (v >> ((bits-k) & 31))) & mask; if(!k) r = v; cpu.cf = r & 1;
              cpu.of = ((r >> top) ^ cpu.cf) << 15; return r; }
    case 1: { u32 k = n & (bits-1); r = ((v >> k) | (v << ((bits-k) & 31))) & mask; if(!k) r = v; cpu.cf = r >> top & 1;
              cpu.of = ((r >> top) ^ (r >> (top-1))) << 15; return r; }
    case 2: while (n--) { u32 c = r >> top & 1; r = ((r << 1) | cf) & mask; cf = c; }
              cpu.cf = cf; cpu.of = ((r >> top) ^ cf) << 15; return r;
    case 3: while (n--) { u32 c = r & 1; r = (r >> 1) | (cf << top); cf = c; }
              cpu.cf = cf; cpu.of = ((r >> top) ^ (r >> (top-1))) << 15; return r;
    case 4: case 6:
              cf = n > (u32)bits ? 0 : (v >> (bits - n)) & 1; r = n >= (u32)bits ? 0 : (v << n) & mask;
              cpu.of = ((r >> top) ^ cf) << 15; break;
    case 5:   cf = n > (u32)bits ? 0 : (v >> (n-1)) & 1; r = n >= (u32)bits ? 0 : v >> n;
              cpu.of = (v >> top) << 15; break;
    default: { s32 sv = bits == 16 ? (s32)(s16)v : (s32)(s8)v; cf = (sv >> (n-1)) & 1; r = (u32)(sv >> n) & mask; cpu.of = 0; }
    }
    cpu.cf = cf; cpu.af = 0; cpu.zsp = bits == 16 ? (s32)(s16)r : (s32)(s8)r;
    return r;
}

/* --- Adressrechnung --- */
static const u8 ea1[8] = {BX,BX,BP,BP,SI,DI,BP,BX}, ea2[8] = {SI,DI,SI,DI,8,8,8,8};
static const u8 eas[8] = {DS,DS,SS,SS,DS,DS,SS,DS};
#define BR(i) cpu.r.b[(((i) & 3) << 1) | ((i) >> 2)]
#define WR(i) cpu.r.w[i]

#define F8()  (cs[ip++])
#define F16() (ip += 2, (u32)cs[ip-2] | (u32)cs[ip-1] << 8)
#define SAVE() (cpu.ip = ip & 0xffff)
#define LOAD() (ip = cpu.ip, cs = ram + cpu.sb[CS])
#define NEXT goto next

/* off/adr nach ModRM; seg = Praefix oder -1 */
#define EA() do { u32 rm = m & 7, md = m >> 6; int sg = eas[rm]; \
    if (md == 0) { if (rm == 6) { off = F16(); sg = DS; } else off = (u32)WR(ea1[rm]) + WR(ea2[rm]); } \
    else if (md == 1) { off = (u32)WR(ea1[rm]) + WR(ea2[rm]) + (s8)cs[ip]; ip++; } \
    else { off = (u32)WR(ea1[rm]) + WR(ea2[rm]); off += F16(); } \
    off &= 0xffff; adr = cpu.sb[seg >= 0 ? seg : sg] + off; } while (0)
#define MODRM() (m = F8())
#define ISREG (m >= 0xC0)
#define REG (m >> 3 & 7)
#define RM (m & 7)

static void bad(u32 op){
    plat_fatal("Unbekannter Befehl %02x bei %04x:%04x (%02x %02x %02x %02x)", op, cpu.s[CS], cpu.ip,
        ram[cpu.sb[CS]+cpu.ip], ram[cpu.sb[CS]+cpu.ip+1], ram[cpu.sb[CS]+cpu.ip+2], ram[cpu.sb[CS]+cpu.ip+3]);
}

u32 bild_n;
u32 bild_b;
/* Wie memcpy(), aber 32 Byte je Durchlauf, sobald Quelle und Ziel gleich ausgerichtet sind */
static void kopiere(u8 *d, const u8 *s, u32 n){
    if (n >= 48 && !(((uintptr_t)d ^ (uintptr_t)s) & 3)) {
        while ((uintptr_t)d & 3) { *d++ = *s++; n--; }
        u32 *D = (u32 *)(void *)d; const u32 *S = (const u32 *)(const void *)s;
        for (; n >= 32; n -= 32, D += 8, S += 8) { u32 a = S[0], b = S[1], c = S[2], e = S[3], f = S[4], g = S[5], h = S[6], i = S[7]; D[0] = a; D[1] = b; D[2] = c; D[3] = e; D[4] = f; D[5] = g; D[6] = h; D[7] = i; }
        d = (u8 *)D; s = (const u8 *)S; }
    memcpy(d, s, n);
}
static void string_op(u32 op, int rep, int seg){
    u32 n = rep ? rCX : 1; int w = op & 1; int st = cpu.df ? -(1 << w) : (1 << w);
    u32 sb = cpu.sb[seg >= 0 ? seg : DS], db = cpu.sb[ES];
    if (!n) return;
    if (db + rDI >= 0xA0000 && op >= 0xA4 && op <= 0xAB) bild_n++;
    if (db + rDI >= 0xA0000 && op >= 0xA4 && op <= 0xAB) bild_b += n << w;
    switch (op) {
    case 0xA4: case 0xA5: {
        u32 b = n << w, s = sb + rSI, d = db + rDI;
        if (st > 0 && rSI + b <= 0x10000 && rDI + b <= 0x10000 && (d + b <= s || s + b <= d)) {
            kopiere(ram + d, ram + s, b); rSI += b; rDI += b;
        } else for (u32 i = n; i--; ) {
            if (w) w16(db + rDI, r16(sb + rSI)); else ram[db + rDI] = ram[sb + rSI];
            rSI += st; rDI += st;
        }
        break; }
    case 0xAA: case 0xAB: {
        u32 b = n << w;
        if (st > 0 && rDI + b <= 0x10000 && (!w || rAL == rAH)) { memset(ram + db + rDI, rAL, b); rDI += b; }
        else for (u32 i = n; i--; ) { if (w) w16(db + rDI, rAX); else ram[db + rDI] = rAL; rDI += st; }
        break; }
    case 0xAC: case 0xAD:
        for (u32 i = n; i--; ) { if (w) rAX = r16(sb + rSI); else rAL = ram[sb + rSI]; rSI += st; }
        break;
    case 0xA6: case 0xA7: case 0xAE: case 0xAF: {
        u32 k = 0, a, b; int scas = op >= 0xAE;
        do {
            b = w ? r16(db + rDI) : ram[db + rDI]; rDI += st;
            if (scas) a = w ? rAX : rAL; else { a = w ? r16(sb + rSI) : ram[sb + rSI]; rSI += st; }
            k++;
        } while (k < n && ((a == b) == (rep == 2)));
        if (w) sub16(a, b, 0); else sub8(a, b, 0);
        cpu.left -= k >> 1;
        if (rep) rCX -= k;
        return; }
    case 0x6C: case 0x6D:
        for (u32 i = n; i--; ) { u32 v = io_in(rDX, w); if (w) w16(db + rDI, v); else ram[db + rDI] = (u8)v; rDI += st; }
        break;
    case 0x6E: case 0x6F:
        for (u32 i = n; i--; ) { io_out(rDX, w ? r16(sb + rSI) : ram[sb + rSI], w); rSI += st; }
        break;
    }
    if (rep) { rCX = 0; cpu.left -= n >> 1; }
}

static int cond(int c){
    int r;
    switch (c >> 1) {
    case 0: r = (cpu.of >> 15) & 1; break;
    case 1: r = cpu.cf; break;
    case 2: r = !cpu.zsp; break;
    case 3: r = cpu.cf || !cpu.zsp; break;
    case 4: r = cpu.zsp < 0; break;
    case 5: r = parity(cpu.zsp); break;
    case 6: r = (cpu.zsp < 0) != ((cpu.of >> 15) & 1); break;
    default: r = !cpu.zsp || (cpu.zsp < 0) != ((cpu.of >> 15) & 1);
    }
    return r ^ (c & 1);
}

u32 rep_op(u32 a){ u32 n = rCX >> 1; string_op(a & 255, 2, (int)(a >> 8) - 1); return n; }
void cpu_run(s32 n){
    u32 ip; const u8 *cs; u32 op, m, off, adr, a, b; int seg, rep;
    cpu.left = n; slice_len = n;
    LOAD();
next:
    if (--cpu.left < 0) { SAVE(); icount += slice_len - cpu.left - 1; slice_len = 0; cpu.left = 0; return; }
    ip &= 0xffff;
    seg = -1; rep = 0;
again:
    op = F8();
    switch (op) {
#define ALU(o) \
    case o*8+0: MODRM(); b = BR(REG); if (ISREG) { a = alu8(o, BR(RM), b); if (o != 7) BR(RM) = (u8)a; } \
        else { EA(); a = alu8(o, ram[adr], b); if (o != 7) ram[adr] = (u8)a; } NEXT; \
    case o*8+1: MODRM(); b = WR(REG); if (ISREG) { a = alu16(o, WR(RM), b); if (o != 7) WR(RM) = (u16)a; } \
        else { EA(); a = alu16(o, r16(adr), b); if (o != 7) w16(adr, a); } NEXT; \
    case o*8+2: MODRM(); if (ISREG) b = BR(RM); else { EA(); b = ram[adr]; } a = alu8(o, BR(REG), b); if (o != 7) BR(REG) = (u8)a; NEXT; \
    case o*8+3: MODRM(); if (ISREG) b = WR(RM); else { EA(); b = r16(adr); } a = alu16(o, WR(REG), b); if (o != 7) WR(REG) = (u16)a; NEXT; \
    case o*8+4: b = F8(); a = alu8(o, rAL, b); if (o != 7) rAL = (u8)a; NEXT; \
    case o*8+5: b = F16(); a = alu16(o, rAX, b); if (o != 7) rAX = (u16)a; NEXT;
    ALU(0) ALU(1) ALU(2) ALU(3) ALU(4) ALU(5) ALU(6) ALU(7)

    case 0x06: push(cpu.s[ES]); NEXT;  case 0x07: set_seg(ES, pop()); NEXT;
    case 0x0E: push(cpu.s[CS]); NEXT;
    case 0x16: push(cpu.s[SS]); NEXT;  case 0x17: set_seg(SS, pop()); NEXT;
    case 0x1E: push(cpu.s[DS]); NEXT;  case 0x1F: set_seg(DS, pop()); NEXT;
    case 0x26: seg = ES; goto again;   case 0x2E: seg = CS; goto again;
    case 0x36: seg = SS; goto again;   case 0x3E: seg = DS; goto again;
    case 0xF0: goto again;             case 0xF2: rep = 1; goto again;  case 0xF3: rep = 2; goto again;

    case 0x0F:
        if (cs[ip] == 0xFF) { int k = cs[ip+1]; ip += 2; SAVE(); native_call(k); LOAD(); NEXT; }
        ip--; SAVE(); bad(0x0F); return;

    case 0x27: { u32 al = rAL, c = cpu.cf, f = 0; if ((al & 15) > 9 || (cpu.af & 16)) { f = 6; }
        if (al > 0x99 || c) { f |= 0x60; c = 1; } u32 af = (f & 6) ? 16 : 0; rAL = (u8)(al + f); FL(rAL, s8); cpu.cf = c; cpu.af = af; NEXT; }
    case 0x2F: { u32 al = rAL, c = cpu.cf, f = 0; if ((al & 15) > 9 || (cpu.af & 16)) { f = 6; }
        if (al > 0x99 || c) { f |= 0x60; c = 1; } u32 af = (f & 6) ? 16 : 0; rAL = (u8)(al - f); FL(rAL, s8); cpu.cf = c; cpu.af = af; NEXT; }
    case 0x37: if ((rAL & 15) > 9 || (cpu.af & 16)) { rAX += 0x106; cpu.af = 16; cpu.cf = 1; } else cpu.af = cpu.cf = 0; rAL &= 15; NEXT;
    case 0x3F: if ((rAL & 15) > 9 || (cpu.af & 16)) { rAX -= 0x106; cpu.af = 16; cpu.cf = 1; } else cpu.af = cpu.cf = 0; rAL &= 15; NEXT;

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        a = WR(op & 7); b = a + 1; WR(op & 7) = (u16)b; FL(b, s16); cpu.of = ~a & b; cpu.af = a ^ b; if (0) { } 
        cpu.af = (b & 15) ? 0 : 16; NEXT;
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        a = WR(op & 7); b = a - 1; WR(op & 7) = (u16)b; FL(b, s16); cpu.of = a & ~b; cpu.af = (a & 15) ? 0 : 16; NEXT;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: a = WR(op & 7); push(a); NEXT;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: a = pop(); WR(op & 7) = (u16)a; NEXT;
    case 0x60: a = rSP; push(rAX); push(rCX); push(rDX); push(rBX); push(a); push(rBP); push(rSI); push(rDI); NEXT;
    case 0x61: rDI = pop(); rSI = pop(); rBP = pop(); pop(); rBX = pop(); rDX = pop(); rCX = pop(); rAX = pop(); NEXT;
    case 0x68: a = F16(); push(a); NEXT;
    case 0x6A: a = (u32)(s32)(s8)F8(); push(a); NEXT;
    case 0x69: case 0x6B: { MODRM(); if (ISREG) a = WR(RM); else { EA(); a = r16(adr); }
        s32 im = op == 0x69 ? (s32)(s16)F16() : (s32)(s8)F8(); s32 r = (s32)(s16)a * im; WR(REG) = (u16)r;
        cpu.cf = r != (s16)r; cpu.of = cpu.cf << 15; NEXT; }
    case 0x6C: case 0x6D: case 0x6E: case 0x6F: case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF: 
        if (!rep) {
            int st = cpu.df ? -1 : 1;
            switch (op) {
            case 0xAA: ram[cpu.sb[ES] + rDI] = rAL; rDI += st; NEXT;
            case 0xAB: w16(cpu.sb[ES] + rDI, rAX); rDI += 2*st; NEXT;
            case 0xAC: rAL = ram[cpu.sb[seg >= 0 ? seg : DS] + rSI]; rSI += st; NEXT;
            case 0xAD: rAX = r16(cpu.sb[seg >= 0 ? seg : DS] + rSI); rSI += 2*st; NEXT;
            case 0xA4: ram[cpu.sb[ES] + rDI] = ram[cpu.sb[seg >= 0 ? seg : DS] + rSI]; rDI += st; rSI += st; NEXT;
            }
        }
        string_op(op, rep, seg); NEXT;

#define JCC(k, e) case 0x70+k: a = (u32)(s32)(s8)F8(); if (e) ip += a; NEXT; case 0x71+k: a = (u32)(s32)(s8)F8(); if (!(e)) ip += a; NEXT;
    JCC(0x0, cpu.of & 0x8000) JCC(0x2, cpu.cf) JCC(0x4, !cpu.zsp) JCC(0x6, cpu.cf || !cpu.zsp)
    JCC(0x8, cpu.zsp < 0) JCC(0xA, cond(0xA)) JCC(0xC, ((u32)cpu.zsp ^ cpu.of << 16) >> 31) JCC(0xE, !cpu.zsp || ((u32)cpu.zsp ^ cpu.of << 16) >> 31)

    case 0x80: case 0x82: MODRM(); if (ISREG) { b = F8(); a = alu8(REG, BR(RM), b); if (REG != 7) BR(RM) = (u8)a; }
        else { EA(); b = F8(); a = alu8(REG, ram[adr], b); if (REG != 7) ram[adr] = (u8)a; } NEXT;
    case 0x81: case 0x83: MODRM(); if (ISREG) { b = op == 0x81 ? F16() : (u16)(s8)F8(); a = alu16(REG, WR(RM), b); if (REG != 7) WR(RM) = (u16)a; }
        else { EA(); b = op == 0x81 ? F16() : (u16)(s8)F8(); a = alu16(REG, r16(adr), b); if (REG != 7) w16(adr, a); } NEXT;
    case 0x84: MODRM(); if (ISREG) a = BR(RM); else { EA(); a = ram[adr]; } log8(a & BR(REG)); NEXT;
    case 0x85: MODRM(); if (ISREG) a = WR(RM); else { EA(); a = r16(adr); } log16(a & WR(REG)); NEXT;
    case 0x86: MODRM(); b = BR(REG); if (ISREG) { a = BR(RM); BR(RM) = (u8)b; } else { EA(); a = ram[adr]; ram[adr] = (u8)b; } BR(REG) = (u8)a; NEXT;
    case 0x87: MODRM(); b = WR(REG); if (ISREG) { a = WR(RM); WR(RM) = (u16)b; } else { EA(); a = r16(adr); w16(adr, b); } WR(REG) = (u16)a; NEXT;
    case 0x88: MODRM(); if (ISREG) BR(RM) = BR(REG); else { EA(); ram[adr] = BR(REG); } NEXT;
    case 0x89: MODRM(); if (ISREG) WR(RM) = WR(REG); else { EA(); w16(adr, WR(REG)); } NEXT;
    case 0x8A: MODRM(); if (ISREG) BR(REG) = BR(RM); else { EA(); BR(REG) = ram[adr]; } NEXT;
    case 0x8B: MODRM(); if (ISREG) WR(REG) = WR(RM); else { EA(); WR(REG) = (u16)r16(adr); } NEXT;
    case 0x8C: MODRM(); a = cpu.s[REG & 3]; if (ISREG) WR(RM) = (u16)a; else { EA(); w16(adr, a); } NEXT;
    case 0x8D: MODRM(); EA(); WR(REG) = (u16)off; NEXT;
    case 0x8E: MODRM(); if (ISREG) a = WR(RM); else { EA(); a = r16(adr); } set_seg(REG & 3, a); NEXT;
    case 0x8F: MODRM(); a = pop(); if (ISREG) WR(RM) = (u16)a; else { EA(); w16(adr, a); } NEXT;
    case 0x90: NEXT;
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: a = WR(op & 7); WR(op & 7) = rAX; rAX = (u16)a; NEXT;
    case 0x98: rAX = (u16)(s8)rAL; NEXT;
    case 0x99: rDX = (rAX & 0x8000) ? 0xffff : 0; NEXT;
    case 0x9A: a = F16(); b = F16(); push(cpu.s[CS]); push(ip); set_seg(CS, b); ip = a; cs = ram + cpu.sb[CS]; NEXT;
    case 0x9B: NEXT;
    case 0x9C: push(get_flags()); NEXT;
    case 0x9D: set_flags(pop()); if (cpu.iff && irq_deliverable()) goto brk; NEXT;
    case 0x9E: set_arith(rAH); NEXT;
    case 0x9F: rAH = (u8)get_flags(); NEXT;
#define MOFF() (adr = F16() + cpu.sb[seg >= 0 ? seg : DS])
    case 0xA0: MOFF(); rAL = ram[adr]; NEXT;
    case 0xA1: MOFF(); rAX = (u16)r16(adr); NEXT;
    case 0xA2: MOFF(); ram[adr] = rAL; NEXT;
    case 0xA3: MOFF(); w16(adr, rAX); NEXT;
    case 0xA8: log8(rAL & F8()); NEXT;
    case 0xA9: log16(rAX & F16()); NEXT;
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: BR(op & 7) = F8(); NEXT;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: a = F16(); WR(op & 7) = (u16)a; NEXT;
    case 0xC0: case 0xD0: case 0xD2: MODRM(); if (!ISREG) EA(); b = op == 0xC0 ? F8() : op == 0xD0 ? 1 : rCL;
        if (ISREG) { a = shift(REG, BR(RM), b, 8); BR(RM) = (u8)a; } else ram[adr] = (u8)shift(REG, ram[adr], b, 8); NEXT;
    case 0xC1: case 0xD1: case 0xD3: MODRM(); if (!ISREG) EA(); b = op == 0xC1 ? F8() : op == 0xD1 ? 1 : rCL;
        if (ISREG) { u32 v = WR(RM);
            if (REG == 4 && b - 1 < 15) { a = v << b; cpu.cf = a >> 16 & 1; cpu.of = a ^ a >> 1; cpu.af = 0; FL(a, s16); }
            else a = shift(REG, v, b, 16);
            WR(RM) = (u16)a; }
        else w16(adr, shift(REG, r16(adr), b, 16)); NEXT;
    case 0xC2: a = F16(); ip = pop(); rSP += a; NEXT;
    case 0xC3: ip = pop(); NEXT;
    case 0xC4: case 0xC5: MODRM(); EA(); WR(REG) = (u16)r16(adr); set_seg(op == 0xC4 ? ES : DS, r16(adr + 2)); NEXT;
    case 0xC6: MODRM(); if (ISREG) BR(RM) = F8(); else { EA(); ram[adr] = F8(); } NEXT;
    case 0xC7: MODRM(); if (ISREG) { a = F16(); WR(RM) = (u16)a; } else { EA(); a = F16(); w16(adr, a); } NEXT;
    case 0xC8: { u32 sz = F16(), lv = F8() & 31; push(rBP); u32 fp = rSP;
        if (lv) { for (u32 i = 1; i < lv; i++) { rBP -= 2; push(r16(cpu.sb[SS] + rBP)); } push(fp); }
        rBP = (u16)fp; rSP -= sz; NEXT; }
    case 0xC9: rSP = rBP; rBP = pop(); NEXT;
    case 0xCA: a = F16(); ip = pop(); set_seg(CS, pop()); rSP += a; cs = ram + cpu.sb[CS]; NEXT;
    case 0xCB: ip = pop(); set_seg(CS, pop()); cs = ram + cpu.sb[CS]; NEXT;
    case 0xCC: SAVE(); cpu_int(3); LOAD(); NEXT;
    case 0xCD: a = F8(); SAVE(); cpu_int(a); LOAD(); NEXT;
    case 0xCE: if (cpu.of & 0x8000) { SAVE(); cpu_int(4); LOAD(); } NEXT;
    case 0xCF: ip = pop(); set_seg(CS, pop()); set_flags(pop()); cs = ram + cpu.sb[CS]; if (cpu.iff && irq_deliverable()) goto brk; NEXT;
    case 0xD4: b = F8(); if (!b) goto div0; a = rAL; rAH = a / b; rAL = a % b; FL(rAL, s8); NEXT;
    case 0xD5: b = F8(); rAL = (u8)(rAL + rAH * b); rAH = 0; FL(rAL, s8); NEXT;
    case 0xD6: rAL = cpu.cf ? 0xff : 0; NEXT;
    case 0xD7: rAL = ram[cpu.sb[seg >= 0 ? seg : DS] + (u16)(rBX + rAL)]; NEXT;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        MODRM(); if (!ISREG) EA(); NEXT;   /* kein Koprozessor */
    case 0xE0: a = (u32)(s32)(s8)F8(); if (--rCX && cpu.zsp) ip += a; NEXT;
    case 0xE1: a = (u32)(s32)(s8)F8(); if (--rCX && !cpu.zsp) ip += a; NEXT;
    case 0xE2: a = (u32)(s32)(s8)F8(); if (--rCX) ip += a; NEXT;
    case 0xE3: a = (u32)(s32)(s8)F8(); if (!rCX) ip += a; NEXT;
    case 0xE4: a = F8(); rAL = (u8)io_in(a, 0); NEXT;     case 0xE5: a = F8(); rAX = (u16)io_in(a, 1); NEXT;
    case 0xE6: a = F8(); io_out(a, rAL, 0); NEXT;         case 0xE7: a = F8(); io_out(a, rAX, 1); NEXT;
    case 0xEC: rAL = (u8)io_in(rDX, 0); NEXT;             case 0xED: rAX = (u16)io_in(rDX, 1); NEXT;
    case 0xEE: io_out(rDX, rAL, 0); NEXT;                 case 0xEF: io_out(rDX, rAX, 1); NEXT;
    case 0xE8: a = F16(); push(ip); ip += a; NEXT;
    case 0xE9: a = F16(); ip += a; NEXT;
    case 0xEA: a = F16(); b = F16(); set_seg(CS, b); ip = a; cs = ram + cpu.sb[CS]; NEXT;
    case 0xEB: a = (u32)(s32)(s8)F8(); ip += a; NEXT;
    case 0xF4: cpu.halted = 1; goto brk;
    case 0xF5: cpu.cf ^= 1; NEXT;
    case 0xF6: MODRM(); if (ISREG) a = BR(RM); else { EA(); a = ram[adr]; }
        switch (REG) {
        case 0: case 1: log8(a & F8()); NEXT;
        case 2: a = ~a; break;
        case 3: a = sub8(0, a, 0); break;
        case 4: rAX = (u16)(rAL * a); cpu.cf = rAH != 0; cpu.of = cpu.cf << 15; NEXT;
        case 5: rAX = (u16)((s32)(s8)rAL * (s8)a); cpu.cf = (s16)rAX != (s8)rAL; cpu.of = cpu.cf << 15; NEXT;
        case 6: if (!a || rAX / a > 255) goto div0; b = rAX; rAL = (u8)(b / a); rAH = (u8)(b % a); NEXT;
        default: { s32 d = (s8)a, v = (s16)rAX; if (!d || v / d > 127 || v / d < -128) goto div0; rAL = (u8)(v / d); rAH = (u8)(v % d); NEXT; }
        }
        if (ISREG) BR(RM) = (u8)a; else ram[adr] = (u8)a; NEXT;
    case 0xF7: MODRM(); if (ISREG) a = WR(RM); else { EA(); a = r16(adr); }
        switch (REG) {
        case 0: case 1: log16(a & F16()); NEXT;
        case 2: a = ~a; break;
        case 3: a = sub16(0, a, 0); break;
        case 4: b = (u32)rAX * a; rAX = (u16)b; rDX = (u16)(b >> 16); cpu.cf = rDX != 0; cpu.of = cpu.cf << 15; NEXT;
        case 5: { s32 r = (s32)(s16)rAX * (s16)a; rAX = (u16)r; rDX = (u16)((u32)r >> 16); cpu.cf = r != (s16)r; cpu.of = cpu.cf << 15; NEXT; }
        case 6: b = (u32)rDX << 16 | rAX; if (!a || rDX >= a) goto div0; rAX = (u16)(b / a); rDX = (u16)(b % a); NEXT;
        default: { s32 d = (s16)a, v = (s32)((u32)rDX << 16 | rAX), q; if (!d || (v == INT32_MIN && d == -1)) goto div0;
            q = v / d; if (q > 32767 || q < -32768) goto div0; rAX = (u16)q; rDX = (u16)(v % d); NEXT; }
        }
        if (ISREG) WR(RM) = (u16)a; else w16(adr, a); NEXT;
    case 0xF8: cpu.cf = 0; NEXT;  case 0xF9: cpu.cf = 1; NEXT;
    case 0xFA: cpu.iff = 0; NEXT;
    case 0xFB: cpu.iff = 1; if (irq_deliverable()) { /* ein Befehl Schonfrist */ if (cpu.left > 1) { icount += slice_len - cpu.left; slice_len = cpu.left = 1; } } NEXT;
    case 0xFC: cpu.df = 0; NEXT;  case 0xFD: cpu.df = 1; NEXT;
    case 0xFE: MODRM(); if (ISREG) a = BR(RM); else { EA(); a = ram[adr]; }
        if (REG == 0) { b = a + 1; cpu.of = (~a & b) << 8; cpu.af = (b & 15) ? 0 : 16; }
        else if (REG == 1) { b = a - 1; cpu.of = (a & ~b) << 8; cpu.af = (a & 15) ? 0 : 16; }
        else { ip -= 2; SAVE(); bad(op); return; }
        FL(b, s8); if (ISREG) BR(RM) = (u8)b; else ram[adr] = (u8)b; NEXT;
    case 0xFF: MODRM(); if (ISREG) a = WR(RM); else { EA(); a = r16(adr); }
        switch (REG) {
        case 0: b = a + 1; cpu.of = ~a & b; cpu.af = (b & 15) ? 0 : 16; FL(b, s16); if (ISREG) WR(RM) = (u16)b; else w16(adr, b); NEXT;
        case 1: b = a - 1; cpu.of = a & ~b; cpu.af = (a & 15) ? 0 : 16; FL(b, s16); if (ISREG) WR(RM) = (u16)b; else w16(adr, b); NEXT;
        case 2: push(ip); ip = a; NEXT;
        case 3: b = r16(adr + 2); push(cpu.s[CS]); push(ip); set_seg(CS, b); ip = a; cs = ram + cpu.sb[CS]; NEXT;
        case 4: ip = a; NEXT;
        case 5: set_seg(CS, r16(adr + 2)); ip = a; cs = ram + cpu.sb[CS]; NEXT;
        case 6: push(a); NEXT;
        }
        /* fallthrough */
    default: ip--; SAVE(); bad(op); return;
    }
div0:
    SAVE(); cpu_int(0); LOAD(); NEXT;
brk:
    SAVE(); icount += slice_len - cpu.left; slice_len = 0; cpu.left = 0; return;
}
