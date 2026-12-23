/* SPDX-License-Identifier: GPL-3.0-or-later */
/* jit.c - uebersetzt Real-Mode-x86 (80186) blockweise nach RV32IM.
 *
 * Was der Uebersetzer nicht kennt (meiste E/A, INT, REP, BCD ...), fuehrt der Interpreter in cpu.c aus; beide teilen sich
 * den Zustand in `cpu`. Flags werden nur berechnet, wenn sie nachher noch jemand liest (Rueckwaertsanalyse im Block,
 * kurze Vorschau in die Nachfolger). Bloecke springen direkt ineinander; jeder Block zaehlt `left` herunter und
 * kehrt zurueck, wenn die Scheibe verbraucht ist.
 *
 * Annahmen (fuer Compiler-Code erfuellt, im Pruefbau -DJIT_PRUEF nachgemessen): kein selbstveraendernder Code,
 * SP und BP als Rahmenzeiger gerade, kein Segmentueberlauf bei [BP+disp], ES:[BX+disp] und in PUSH/POP-Folgen.
 *
 * Register: s0=&cpu s1=ram s2..s9=AX..DI (immer 16 Bit nullerweitert) s10=zsp s11=left
 *           t3=cf t4=of t5=SS-Zeiger t6=af a6=ES-Zeiger a7=DS-Zeiger; im Block a3=SS:BP, ra=ES:BX; frei: t0-t2, a0-a2, a4, a5
 */
#ifdef __riscv
#include "pc.h"
#include "jit.h"
#include <string.h>
#include <stddef.h>
#ifdef JIT_PRUEF
#include <stdio.h>
#define JIT_GENAU                            /* LEFT zaehlt jeden Befehl, sonst laesst sich nichts vergleichen */
#ifndef PRUEF_AB                             /* ab dieser Laufzeit in ms pruefen */
#define PRUEF_AB 0
#endif
#endif

#define CODE_WORDS (240 * 1024)              /* unter 1 MB: alle JAL reichen ueberallhin */
#ifndef RASTER
#define RASTER 7                              /* Bloecke ausserhalb von Schleifen enden an 2^RASTER Byte */
#endif
#define MAXI 80                              /* Befehle je Block; ausserhalb von Schleifen hoechstens 2^RASTER Byte */
static u32 code[CODE_WORDS] __attribute__((aligned(64)));
static u32 *cp;
static u32 tbl[0x110000];                    /* lineare Adresse -> Code; 0 = unbekannt */
static u32 *st_patch, *st_patch_ruf, *st_nopatch, *st_plain, *st_enter, *st_rueck, *st_rep;
u32 jit_flott, jit_zeiger, jit_patch, jit_bloecke, jit_einzeln, jit_leer, jit_fence, jit_kalt;
static u32 unverkettet;                      /* Verkettungen seit der letzten Cacheleerung */
static void code_gueltig(void){ jit_fence++; __asm__ volatile("fence\n.word 0x0000100f"); }   /* fence.i */
static u32 blk_n;                            /* x86-Befehle im zuletzt uebersetzten Block (Pruefbau) */
static u32 blk_live;
static u8 kopf[0x110000];                    /* Schleifenkopf: 1 = als ganze Schleife neu zu uebersetzen, 2 = erledigt */
static int warm;                             /* Vorab-Uebersetzung erledigt */

enum { x0, ra, sp, gp, tp, t0, t1, t2, s0, s1, a0, a1, a2, a3, a4, a5, a6, a7, s2, s3, s4, s5, s6, s7, s8_, s9, s10, s11, t3, t4, t5, t6 };
#define RX(i) (s2 + (i))
#define ZSP s10
#define LEFT s11
#define CF t3
#define OF t4
#define AF t6
#define OFFS(f) ((int)offsetof(Cpu, f))

/* --- RV32-Ausgabe --- */
static void w(u32 i){ *cp++ = i; }
static void R(int f7,int f3,int d,int a,int b,int op){ w((u32)f7<<25|b<<20|a<<15|f3<<12|d<<7|op); }
static void I(int f3,int d,int a,int im,int op){ w((u32)(im&0xfff)<<20|a<<15|f3<<12|d<<7|op); }
static void S(int f3,int v,int a,int im){ w((u32)(im>>5&0x7f)<<25|v<<20|a<<15|f3<<12|(im&31)<<7|0x23); }
#define add(d,a,b) R(0,0,d,a,b,0x33)
#define sub(d,a,b) R(32,0,d,a,b,0x33)
#define sll(d,a,b) R(0,1,d,a,b,0x33)
#define srl(d,a,b) R(0,5,d,a,b,0x33)
#define sra(d,a,b) R(32,5,d,a,b,0x33)
#define xor(d,a,b) R(0,4,d,a,b,0x33)
#define or(d,a,b) R(0,6,d,a,b,0x33)
#define and(d,a,b) R(0,7,d,a,b,0x33)
#define mul(d,a,b) R(1,0,d,a,b,0x33)
#define div_(d,a,b) R(1,4,d,a,b,0x33)
#define divu(d,a,b) R(1,5,d,a,b,0x33)
#define rem_(d,a,b) R(1,6,d,a,b,0x33)
#define remu(d,a,b) R(1,7,d,a,b,0x33)
#define addi(d,a,i) I(0,d,a,i,0x13)
#define andi(d,a,i) I(7,d,a,i,0x13)
#define xori(d,a,i) I(4,d,a,i,0x13)
#define ori(d,a,i) I(6,d,a,i,0x13)
#define seqz(d,a) I(3,d,a,1,0x13)
#define snez(d,a) R(0,3,d,x0,a,0x33)
#define slli(d,a,i) I(1,d,a,i,0x13)
#define srli(d,a,i) I(5,d,a,i,0x13)
#define srai(d,a,i) I(5,d,a,(i)|0x400,0x13)
#define lw(d,a,i) I(2,d,a,i,3)
#define lhu(d,a,i) I(5,d,a,i,3)
#define lbu(d,a,i) I(4,d,a,i,3)
#define sw(v,a,i) S(2,v,a,i)
#define sh(v,a,i) S(1,v,a,i)
#define sb(v,a,i) S(0,v,a,i)
#define mv(d,a) addi(d,a,0)
#define jr(a) I(0,x0,a,0,0x67)
#define zext16(d,a) (slli(d,a,16), srli(d,d,16))
#define sext16(d,a) (slli(d,a,16), srai(d,d,16))
#define sext8(d,a) (slli(d,a,24), srai(d,d,24))
enum { BEQ = 0, BNE = 1, BLT = 4, BGE = 5, BLTU = 6, BGEU = 7 };
static void li(int d, u32 v){
    s32 s = (s32)v; if (s >= -2048 && s < 2048) { addi(d, x0, s); return; }
    u32 hi = (v + 0x800) & 0xfffff000u; w(hi | d << 7 | 0x37); if (v & 0xfff) addi(d, d, (int)(v & 0xfff));
}
static u32 benc(int c,int a,int b,s32 o){ u32 u=(u32)o; return (u>>12&1)<<31|(u>>5&63)<<25|b<<20|a<<15|c<<12|(u>>1&15)<<8|(u>>11&1)<<7|0x63; }
static u32 jenc(int d,s32 o){ u32 u=(u32)o; return (u>>20&1)<<31|(u>>1&0x3ff)<<21|(u>>11&1)<<20|(u>>12&0xff)<<12|d<<7|0x6f; }
static void jal(int d, u32 *t){ w(jenc(d, (s32)((u8 *)t - (u8 *)cp))); }
static u32 *bra(int c,int a,int b){ u32 *p = cp; w(benc(c, a, b, 0)); return p; }
static int weit;                              /* ein Zweig reichte nicht bis zu seinem Ziel */
static void fix(u32 *p){ u32 o = (u32)((u8 *)cp - (u8 *)p); u32 i = *p; if (o >= 4096) weit = 1; *p = benc(i >> 12 & 7, i >> 15 & 31, i >> 20 & 31, (s32)o); }

/* --- Dekodierer --- */
enum { FC = 1, FZ = 2, FO = 4, FA = 8, FALL = 15, FZN = 16 };   /* FZN: von FZ wird nur "gleich 0" gebraucht */
typedef struct { u8 op, m, len, fuse, fdef, bad, end; s8 seg; u16 disp, imm, imm2; u32 ip; u8 live; } In;
#define MO(d) ((d)->m >> 6)
#define RG(d) ((d)->m >> 3 & 7)
#define RMM(d) ((d)->m & 7)
static u8 cuse(int c){ static const u8 u[8] = {FO, FC, FZ, FC|FZ, FZ, FZ, FZ|FO, FZ|FO}; return u[c >> 1 & 7]; }

/* end: 1 = Block endet nach diesem Befehl; bad: Interpreter */
static void dec(In *d, u32 csb, u32 ip){
    const u8 *p = ram + csb + ip, *q = p; memset(d, 0, sizeof *d); d->ip = ip; d->seg = -1;
    int op, mr = 0, im = 0;
    for (;; p++) { if (*p == 0x26) d->seg = ES; else if (*p == 0x2E) d->seg = CS; else if (*p == 0x36) d->seg = SS; else if (*p == 0x3E) d->seg = DS; else break; }
    op = d->op = *p++;
    if (op == 0xF3) {                        /* REP: nur Kopieren und Fuellen */
        for (;; p++) { if (*p == 0x26) d->seg = ES; else if (*p == 0x2E) d->seg = CS; else if (*p == 0x36) d->seg = SS; else if (*p == 0x3E) d->seg = DS; else break; }
        if (*p == 0xA4 || *p == 0xA5 || *p == 0xAA || *p == 0xAB) d->imm = *p++; else d->bad = 1;
    } else if (op < 0x40 && (op & 7) < 6) {
        int o = op >> 3; if ((op & 7) < 4) mr = 1; else im = (op & 1) ? 2 : 1;
        d->fdef = FALL; if (o == 2 || o == 3) d->fuse = FC;
    } else if (op < 0x40) { if (op == 0x0F || (op & 7) == 7) { if (op != 0x07 && op != 0x17 && op != 0x1F) d->bad = 1; } }
    else if (op < 0x50) d->fdef = FALL & ~FC;
    else if (op < 0x60) ;
    else if (op == 0x68) im = 2; else if (op == 0x6A) im = 3;
    else if (op == 0x69 || op == 0x6B) { mr = 1; im = op == 0x69 ? 2 : 3; d->fdef = FC | FO; }
    else if (op >= 0x70 && op < 0x80) { im = 3; d->fuse = cuse(op & 15); d->end = 1; if ((op & 14) == 10) d->bad = 1; }
    else if (op < 0x84 && op >= 0x80) { mr = 1; im = op == 0x81 ? 2 : op == 0x83 ? 3 : 1; }
    else if (op == 0x84 || op == 0x85) { mr = 1; d->fdef = FALL; }
    else if (op >= 0x86 && op <= 0x8F) mr = 1;
    else if (op >= 0x90 && op < 0x9A) ;
    else if (op == 0x9C) d->fuse = FALL; else if (op == 0x9D) d->fdef = FALL; else if (op == 0xFA || op == 0xFB) ;
    else if (op == 0xE4 || op == 0xE6) { im = 1; if (op == 0xE4 ? *p < 0x40 || *p > 0x42 : *p != 0x43) d->bad = 1; }      /* nur der Zeitgeber */
    else if (op == 0x9A || op == 0xEA) { im = 4; d->end = 1; }
    else if (op >= 0xA0 && op < 0xA4) im = 2;
    else if (op == 0xA4 || op == 0xA5 || (op >= 0xAA && op <= 0xAD)) ;
    else if (op == 0xA8 || op == 0xA9) { im = op & 1 ? 2 : 1; d->fdef = FALL; }
    else if (op >= 0xB0 && op < 0xB8) im = 1; else if (op >= 0xB8 && op < 0xC0) im = 2;
    else if (op == 0xC0 || op == 0xC1) { mr = 1; im = 1; } else if (op >= 0xD0 && op <= 0xD3) mr = 1;
    else if (op == 0xC2 || op == 0xCA) { im = 2; d->end = 1; } else if (op == 0xC3 || op == 0xCB) d->end = 1;
    else if (op == 0xC4 || op == 0xC5) mr = 1; else if (op == 0xC6) { mr = 1; im = 1; } else if (op == 0xC7) { mr = 1; im = 2; }
    else if (op == 0xC8) im = 5; else if (op == 0xC9) ;
    else if (op == 0xE2 || op == 0xE3) { im = 3; d->end = 1; }
    else if (op == 0xE8 || op == 0xE9) { im = 2; d->end = 1; } else if (op == 0xEB) { im = 3; d->end = 1; }
    else if (op == 0xF8 || op == 0xF9) d->fdef = FC; else if (op == 0xF5) d->fuse = d->fdef = FC;
    else if (op == 0xFC) ;                   /* STD: Interpreter; uebersetzter Code laeuft nur mit DF=0 */
    else if (op == 0xF6 || op == 0xF7 || op == 0xFE || op == 0xFF) mr = 1;
    else d->bad = 1;
    if (mr) {
        int m = d->m = *p++, md = m >> 6, rm = m & 7;
        if (md == 1) d->disp = (u16)(s8)*p++; else if (md == 2 || (md == 0 && rm == 6)) { d->disp = p[0] | p[1] << 8; p += 2; }
        int r = RG(d);
        if (op >= 0x80 && op < 0x84) { d->fdef = FALL; if (r == 2 || r == 3) d->fuse = FC; }
        if (op == 0xF6 || op == 0xF7) { if (r < 2) { im = op & 1 ? 2 : 1; d->fdef = FALL; } else if (r == 3) d->fdef = FALL; else if (r == 4 || r == 5) d->fdef = FC | FO; }
        if (op == 0xFE) { d->fdef = FALL & ~FC; if (r > 1) d->bad = 1; }
        if (op == 0xFF) { if (r < 2) d->fdef = FALL & ~FC; else if (r < 6) d->end = 1; else if (r == 7) d->bad = 1; if ((r == 3 || r == 5) && md == 3) d->bad = 1; }
        if ((op == 0x8D || op == 0xC4 || op == 0xC5) && md == 3) d->bad = 1;
        if (op == 0x8E && r != ES && r != SS && r != DS) d->bad = 1;
        if (op == 0x8F && md != 3 ) d->bad = 0;
        if (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) {
            int n = op < 0xD0 ? *p & 31 : op < 0xD2 ? 1 : -1, bits = op & 1 ? 16 : 8;
            if (n == 0) d->bad = 1;
            else if (n < 0) { if (r < 4) d->bad = 1; d->fuse = 0; d->fdef = 0; }     /* nur ohne lebende Flags, s. uebersetzen() */
            else if (r >= 4) { d->fdef = FALL; if (n >= bits) d->bad = 1; }
            else if (r >= 2) { if (n != 1) d->bad = 1; d->fuse = FC; d->fdef = FC | FO; }
            else { if (n >= bits) d->bad = 1; d->fdef = FC | FO; }
        }
    }
    if (im == 1) d->imm = *p++; else if (im == 3) d->imm = (u16)(s8)*p++; else if (im == 2) { d->imm = p[0] | p[1] << 8; p += 2; }
    else if (im == 4) { d->imm = p[0] | p[1] << 8; d->imm2 = p[2] | p[3] << 8; p += 4; }
    else if (im == 5) { d->imm = p[0] | p[1] << 8; p += 2; if (*p++) d->bad = 1; }
    d->len = (u8)(p - q);
    if (ip + d->len > 0xFFF0) d->bad = 1;
}

/* Welche Flags liest der Code ab cs:ip, bevor er sie neu setzt? */
static u32 live_at(u32 csb, u32 ip, int tief){
    u32 offen = FALL, use = 0; In d;
    for (int i = 0; i < 12 && offen; i++) {
        dec(&d, csb, ip); if (d.bad) return use | offen;
        use |= d.fuse & offen;
        int op = d.op, cl = op == 0xD2 || op == 0xD3;
        if (cl) return use | offen;
        offen &= ~d.fdef; ip = (ip + d.len) & 0xffff;
        if (op == 0xEB || op == 0xE9) { ip = (ip + d.imm) & 0xffff; continue; }
        if (op == 0xE8 && tief) { ip = (ip + d.imm) & 0xffff; continue; }
        if ((op >= 0x70 && op < 0x80) || op == 0xE2 || op == 0xE3) {
            if (!tief) return use | offen;
            return use | (offen & (live_at(csb, ip, tief - 1) | live_at(csb, (ip + d.imm) & 0xffff, tief - 1)));
        }
        if (d.end) return use | offen;
    }
    return use | offen;
}

/* --- Ausstiege --- */
#ifndef VERMUTEN
#define VERMUTEN 20000                        /* ebenso, wenn nur Vermutungen anstehen: Sonst fehlt der Tempomessung des Spiels beim Start die halbe Rechenzeit und das Sichtfenster wird kleiner */
#endif
#ifndef WARTEN
#define WARTEN 1000                          /* us zwischen zwei Sammel-Uebersetzungen vor dem ersten Grafikbild */
#endif
#define ZIELE 4096                           /* Zweierpotenz */
static struct { u32 p, ziel; } offen[ZIELE]; static u32 noffen;       /* Ausstiege, die noch niemand verkettet hat */
/* cs<<16|ip: noch zu uebersetzen. [1] = lief wirklich schon und hat Vorrang; [0] = nur ein bekanntes Sprungziel. Ohne den
 * Vorrang steht eine gerade laufende Schleife hinter Hunderten von Vermutungen an - und das Spiel misst mit so einer
 * Schleife gleich beim Start 55 ms lang das Rechentempo und waehlt danach die Groesse des Sichtfensters. */
static u32 arbeit[2][ZIELE], ar_h[2], ar_t[2]; static int dran;
static u8 kalt[0x110000];                    /* 0 unbekannt, sonst Blocklaenge; Bit 7: steht in arbeit[1] */
static u32 ziel_cs;                          /* CS nach dem Block */
static void ausstieg(u32 ip, u32 rest, int verkettbar){
    if (verkettbar && noffen < ZIELE) { offen[noffen].p = (u32)(uintptr_t)cp; offen[noffen++].ziel = ziel_cs << 16 | ip; }
    jal(t0, verkettbar ? st_patch : st_nopatch); w(ip | rest << 16); }
static struct { u32 *p, *wo; u32 ip, rest; int art; } bail[4 * MAXI + 16]; static int nbail;   /* art 1: verkettbarer Seitenausstieg, 2: Schleifenkopf, 3: Sprung im Block */
/* Der Prozessor sagt Ruecksprunge nur voraus, wenn Ruf und Ruecksprung als Paar ueber x1 laufen. Jeder Ruf legt deshalb zu
 * seinem SP die Codestelle ab, an der es danach weitergeht; der Ruecksprung holt sie sich und springt per x1 dorthin. Dort wird
 * CS:IP (a2) geprueft: Stimmt es nicht (Unterbrechung, fremder Stapel, veralteter Eintrag), geht es ueber tbl[]. */
#define RK_WEG 12
static void rk_platz(void){ slli(t2, RX(SP), 1); andi(t2, t2, 0x3FC); add(t2, t2, s0); }
static u32 *ruf_p, ruf_ziel;                 /* offener Ruf des Blocks, seine Erstverkettung steht hinter dem Block */
static void rk_ablegen(void){ rk_platz(); w((u32)a0 << 7 | 0x17); sw(a0, t2, OFFS(rk)); }      /* danach folgt genau ein Wort bis zur Rueckkehrstelle */
static void bail_wenn(int c, int a, int b, u32 ip, u32 rest){ bail[nbail].p = bra(c, a, b); bail[nbail].ip = ip; bail[nbail].art = 0; bail[nbail++].rest = rest; }
static struct { u32 *p, *zur; u8 art, r, b; s16 o; } lang[8 * MAXI]; static int nlang;

/* --- Speicheroperand: a5 + mo --- */
static int bp_da;                            /* a3 = Zeiger auf SS:BP gueltig */
static int es_da;                            /* ra = Zeiger auf ES:BX gueltig */
static int mb, mo, mpar;                      /* Basisregister, Versatz, Paritaet: 0 gerade, 1 ungerade, 2 unbekannt */
static u32 ccs;                               /* CS des Blocks */
static int segreg(int s, int tmp){ if (s == ES) return a6; if (s == DS) return a7; if (s == SS) return t5; li(tmp, (u32)(uintptr_t)ram + ccs * 16); return tmp; }
static const u8 e1[8] = {BX,BX,BP,BP,SI,DI,BP,BX}, e2[8] = {SI,DI,SI,DI,8,8,8,8}, es_[8] = {DS,DS,SS,SS,DS,DS,SS,DS};
static void mem_abs(u32 off, int seg){
    int sr = segreg(seg, a4); u32 hi = (off + 0x800) & 0xfffff000u; mpar = off & 1;
    if ((off & 0xfff) >= 0x7f8 && (off & 0xfff) < 0x800) { li(a5, off); add(a5, a5, sr); mb = a5; mo = 0; return; }    /* Folgebytes laegen ueber 2047 */
    if (sr == a4 && !hi) { mv(a5, a4); sr = a5; }       /* a4 ist Hilfsregister in ld16/st16 */
    if (hi) { w(hi | a5 << 7 | 0x37); add(a5, a5, sr); mb = a5; } else mb = sr;
    mo = (int)(off - hi);
}
/* Versatz (16 Bit) nach Register d, gibt Register zurueck */
static int offset(In *d, int t){
    int rm = RMM(d); if (MO(d) == 0 && rm == 6) { li(t, d->disp); return t; }
    int r = RX(e1[rm]), dirty = 0; if (e2[rm] != 8) { add(t, r, RX(e2[rm])); r = t; dirty = 1; }
    if (d->disp) { s32 s = (s16)d->disp; if (s >= -2048 && s < 2048) addi(t, r, s); else { li(a4, d->disp); add(t, r, a4); } r = t; dirty = 1; }
    if (dirty) { slli(t, t, 16); srli(t, t, 16); }
    return r;
}
static void mem(In *d){
    int rm = RMM(d), seg = d->seg >= 0 ? d->seg : (MO(d) == 0 && rm == 6) ? DS : es_[rm];
    if (MO(d) == 0 && rm == 6) { mem_abs(d->disp, seg); return; }
    if (rm == 6 && d->seg < 0) { s32 s = (s16)d->disp; if (!bp_da) { add(a3, t5, RX(BP)); bp_da = 1; } mb = a3; mpar = d->disp & 1; mo = 0;
        if (s >= -2040 && s < 2040) mo = s; else { li(a4, (u32)s); add(a5, a3, a4); mb = a5; } return; }
    if (rm == 7 && d->seg == ES) { s32 s = (s16)d->disp;       /* Feld hinter einem Far-Zeiger: laeuft wie [BP+n] nicht ueber das Segmentende */
        if (s >= -2040 && s < 2040) { if (!es_da) { add(ra, a6, RX(BX)); es_da = 1; } mb = ra; mo = s; mpar = 2; return; } }
    int r = offset(d, a5); add(a5, r, segreg(seg, a4)); mb = a5; mo = 0; mpar = 2;
}
static void ld16o(int r, int o){
    if (mpar == 0) lhu(r, mb, mo + o);
    else if (mpar == 1) { lbu(a4, mb, mo + o + 1); lbu(r, mb, mo + o); slli(a4, a4, 8); or(r, r, a4); }
    else { andi(a4, mb, 1); lang[nlang].p = bra(mo & 1 ? BEQ : BNE, a4, x0); lhu(r, mb, mo + o); lang[nlang].zur = cp; lang[nlang].art = 0; lang[nlang].r = r; lang[nlang].b = mb; lang[nlang++].o = mo + o; }
}
static void ld16(int r){ ld16o(r, 0); }
static void st16(int r){
    if (mpar == 0) sh(r, mb, mo);
    else if (mpar == 1) { sb(r, mb, mo); srli(a4, r, 8); sb(a4, mb, mo + 1); }
    else { andi(a4, mb, 1); lang[nlang].p = bra(mo & 1 ? BEQ : BNE, a4, x0); sh(r, mb, mo); lang[nlang].zur = cp; lang[nlang].art = 1; lang[nlang].r = r; lang[nlang].b = mb; lang[nlang++].o = mo; }
}
static void lange_wege(void){
    for (int i = 0; i < nlang; i++) { int r = lang[i].r, b = lang[i].b, o = lang[i].o; fix(lang[i].p);
        if (lang[i].art) { sb(r, b, o); srli(a4, r, 8); sb(a4, b, o + 1); }
        else { lbu(a4, b, o + 1); lbu(r, b, o); slli(a4, a4, 8); or(r, r, a4); }
        jal(x0, lang[i].zur); }
}
/* Byteregister */
static int getb(int i, int t){ int r = RX(i & 3); if (i < 4) andi(t, r, 255); else srli(t, r, 8); return t; }
static void putb(int i, int v){   /* v: 0..255 nullerweitert, wird ggf. zerstoert (nicht t0) */
    int r = RX(i & 3); if (i < 4) { andi(r, r, -256); or(r, r, v); } else { andi(r, r, 255); slli(t0, v, 8); or(r, r, t0); } }
static void push_(int r){ addi(RX(SP), RX(SP), -2); zext16(RX(SP), RX(SP)); add(a5, t5, RX(SP)); sh(r, a5, 0); }
static void pop_(int r){ add(a5, t5, RX(SP)); lhu(r, a5, 0); addi(RX(SP), RX(SP), 2); zext16(RX(SP), RX(SP)); }
static int ist_pop(const In *d){ int op = d->op; return (op >= 0x58 && op < 0x60 && op != 0x5C) || op == 0x07 || op == 0x1F; }
static int ist_push(const In *d){ int op = d->op; return (op >= 0x50 && op < 0x58 && op != 0x54) || op == 0x06 || op == 0x0E || op == 0x16 || op == 0x1E || op == 0x68 || op == 0x6A; }
static void setseg(int s, int r){   /* r unveraendert */
    sh(r, s0, OFFS(s) + s * 2); slli(t0, r, 4); sw(t0, s0, OFFS(sb) + s * 4);
    if (s != CS) add(s == ES ? a6 : s == DS ? a7 : t5, t0, s1);
}

/* --- Rechenwerk: a (Register, nullerweitert) op b -> d (oder d<0). Zwischenergebnis t0. --- */
static int d_roh;      /* Zielregister darf oben Reste behalten, s. oben_noetig() */
static void alu(int o, int wd, int d, int a, int b, u32 imm, int isimm, u32 L){
    int roh = d_roh; d_roh = 0;
    int top = wd ? 16 : 8; s32 si = (s32)imm;
    if (o == 1 || o == 4 || o == 6) {
        if (isimm && si >= 0 && si < 2048) { if (o == 1) ori(t0, a, si); else if (o == 4) andi(t0, a, si); else xori(t0, a, si); }
        else { if (isimm) { li(t1, imm); b = t1; } if (o == 1) or(t0, a, b); else if (o == 4) and(t0, a, b); else xor(t0, a, b); }
        if (L & FC) mv(CF, x0);
        if (L & FO) mv(OF, x0);
        if (L & FA) mv(AF, x0);
        if (L & FZ) { if (L & FZN) mv(ZSP, t0); else if (wd) sext16(ZSP, t0); else sext8(ZSP, t0); }
        if (d >= 0) mv(d, t0);
        return;
    }
    int issub = o == 3 || o == 5 || o == 7, carry = o == 2 || o == 3;
    if (isimm && ((L & (FO | FA)) || si >= 2048 || carry)) { li(t1, imm); b = t1; isimm = 0; }
    if (roh && !L && !carry) { if (isimm) addi(d, a, issub ? -si : si); else if (issub) sub(d, a, b); else add(d, a, b); return; }
    if (isimm) addi(t0, a, issub ? -si : si);
    else { if (issub) sub(t0, a, b); else add(t0, a, b); }
    if (carry) { if (issub) sub(t0, t0, CF); else add(t0, t0, CF); }
    if (L & FO) { xor(t2, a, t0); if (issub) xor(OF, a, b); else xor(OF, b, t0); and(OF, OF, t2); if (!wd) slli(OF, OF, 8); }
    if (L & FA) { xor(AF, a, b); xor(AF, AF, t0); }
    if (L & FC) { if (issub) srli(CF, t0, 31); else srli(CF, t0, top); }
    if ((L & FZ) && (d < 0 || !(L & FZN))) { if (wd) sext16(ZSP, t0); else sext8(ZSP, t0); }
    if (d >= 0) { if (wd) zext16(d, t0); else andi(d, t0, 255); if ((L & FZ) && (L & FZN)) mv(ZSP, d); }
}
static void incdec(int wd, int dn, int d, int a, u32 L){    /* CF bleibt; d < 0: Ergebnis nur in t0 */
    int roh = d_roh; d_roh = 0; if (roh && !L) { addi(d, a, dn ? -1 : 1); return; }
    if (d < 0) L &= ~FZN;
    addi(t0, a, dn ? -1 : 1);
    if (L & FO) { if (dn) { xori(t2, t0, -1); and(OF, a, t2); } else { xori(t2, a, -1); and(OF, t0, t2); } if (!wd) slli(OF, OF, 8); }
    if (L & FA) { if (dn) andi(AF, a, 15); else andi(AF, t0, 15); seqz(AF, AF); slli(AF, AF, 4); }
    if ((L & FZ) && !(L & FZN)) { if (wd) sext16(ZSP, t0); else sext8(ZSP, t0); }
    if (d < 0) return;
    if (wd) zext16(d, t0); else andi(d, t0, 255);
    if ((L & FZ) && (L & FZN)) mv(ZSP, d);
}
/* Schieben um Konstante (1..bits-1) */
static void schieb(int r, int wd, int d, int a, int n, u32 L){
    int bits = wd ? 16 : 8, top = bits - 1;
    switch (r) {
    case 4: case 6: slli(t0, a, n); if (L & FC) { srli(CF, t0, bits); andi(CF, CF, 1); }
        if (L & FO) { srli(OF, t0, 1); xor(OF, OF, t0); if (!wd) slli(OF, OF, 8); } break;
    case 5: if (L & FO) { if (wd) mv(OF, a); else slli(OF, a, 8); } if (L & FC) { srli(CF, a, n - 1); andi(CF, CF, 1); } srli(t0, a, n); break;
    case 7: slli(t0, a, 32 - bits); if (L & FO) mv(OF, x0); if (L & FC) { srai(CF, t0, 32 - bits + n - 1); andi(CF, CF, 1); } srai(t0, t0, 32 - bits + n); break;
    case 0: slli(t0, a, n); srli(t1, a, bits - n); or(t0, t0, t1); if (L & FC) andi(CF, t0, 1);
        if (L & FO) { srli(OF, t0, top); xor(OF, OF, t0); slli(OF, OF, 15); } break;
    case 1: srli(t0, a, n); slli(t1, a, bits - n); or(t0, t0, t1); if (L & FC) { srli(CF, t0, top); andi(CF, CF, 1); }
        if (L & FO) { slli(OF, t0, 1); xor(OF, OF, t0); if (!wd) slli(OF, OF, 8); } break;
    case 2: slli(t0, a, 1); add(t0, t0, CF); if (L & (FC | FO)) srli(CF, a, top);
        if (L & FO) { srli(OF, t0, top); xor(OF, OF, CF); slli(OF, OF, 15); } break;
    case 3: slli(t0, CF, top); srli(t1, a, 1); or(t0, t0, t1); if (L & FC) andi(CF, a, 1);
        if (L & FO) { slli(OF, t0, 1); xor(OF, OF, t0); if (!wd) slli(OF, OF, 8); } break;
    }
    if (r >= 4) { if (L & FA) mv(AF, x0); if (L & FZ) { if (wd) sext16(ZSP, t0); else sext8(ZSP, t0); } }
    if (wd) zext16(d, t0); else andi(d, t0, 255);
}
static void indirekt(int rip, int rcsb){   /* rip = neues IP (Register, 16 Bit), rcsb = Register mit CS-Basis oder -1 = Block-CS */
    if (rcsb == -2) { I(0, x0, ra, RK_WEG, 0x67); return; }      /* Ruecksprung: a2 = CS:IP, ra = Rueckkehrstelle */
    sw(rip, s0, OFFS(ip));
    if (rcsb < 0) { li(t0, (u32)(uintptr_t)tbl + ccs * 64); slli(t1, rip, 2); }
    else { add(t1, rcsb, rip); slli(t1, t1, 2); li(t0, (u32)(uintptr_t)tbl); }
    add(t0, t0, t1); lw(t1, t0, 0); u32 *p = bra(BEQ, t1, x0); jr(t1); fix(p); jal(x0, st_plain);      /* t0 waere fuer die CPU ein Ruecksprung und wuerde falsch vorhergesagt */
}
/* Sprungbedingung aus den Flags; gibt Zweigstelle zurueck (springt, wenn erfuellt) */
static u32 *zweig(int c){
    int n = c & 1;
    switch (c >> 1) {
    case 0: slli(t0, OF, 16); return bra(n ? BGE : BLT, t0, x0);
    case 1: return bra(n ? BEQ : BNE, CF, x0);
    case 2: return bra(n ? BNE : BEQ, ZSP, x0);
    case 3: seqz(t0, ZSP); or(t0, t0, CF); return bra(n ? BEQ : BNE, t0, x0);
    case 4: return bra(n ? BGE : BLT, ZSP, x0);
    case 6: slli(t0, OF, 16); xor(t0, t0, ZSP); return bra(n ? BGE : BLT, t0, x0);
    default: slli(t0, OF, 16); xor(t0, t0, ZSP); srli(t0, t0, 31); seqz(t1, ZSP); or(t0, t0, t1); return bra(n ? BEQ : BNE, t0, x0);
    }
}
/* cmp a,b + Jcc ohne Umweg ueber Flags; a,b nullerweitert */
static u32 *cmp_zweig(int c, int wd, int a, int b){
    int n = c & 1, s = wd ? 16 : 24;
    switch (c >> 1) {
    case 1: return bra(n ? BGEU : BLTU, a, b);
    case 2: return bra(n ? BNE : BEQ, a, b);
    case 3: return bra(n ? BLTU : BGEU, b, a);
    case 6: slli(t0, a, s); if (b == x0) return bra(n ? BGE : BLT, t0, x0); slli(t2, b, s); return bra(n ? BGE : BLT, t0, t2);
    case 7: slli(t0, a, s); if (b == x0) return bra(n ? BLT : BGE, x0, t0); slli(t2, b, s); return bra(n ? BLT : BGE, t2, t0);
    }
    return 0;
}

static u32 *st_ein40, *st_aus43;
static u32 zg_ein(u32 port){ return io_in(port, 0) & 255; }
static void zg_aus(u32 v){ io_out(0x43, v & 255, 0); }
/* Aufruf einer C-Funktion mit a0; s-Register bleiben von selbst, der Rest wird gesichert bzw. neu geladen */
static u32 *rufcode(u32 fn){
    u32 *e = cp; addi(sp, sp, -16); sw(t0, sp, 0); sw(CF, sp, 4); sw(OF, sp, 8); sw(AF, sp, 12);
    li(t1, fn); I(0, ra, t1, 0, 0x67);
    lw(t0, sp, 0); lw(CF, sp, 4); lw(OF, sp, 8); lw(AF, sp, 12); addi(sp, sp, 16);
    lw(a6, s0, OFFS(sb)); add(a6, a6, s1); lw(a7, s0, OFFS(sb) + DS * 4); add(a7, a7, s1); lw(t5, s0, OFFS(sb) + SS * 4); add(t5, t5, s1);
    jr(t0); return e;
}
static void rk_leeren(void){ for (int i = 0; i < 256; i++) cpu.rk[i] = (u32)(uintptr_t)st_rueck - RK_WEG; }
static void grundcode(void){
    cp = code;
    /* Einstieg: a0 = Ziel. Sichert s0-s11, laedt den Zustand. */
    st_enter = cp; addi(sp, sp, -64); sw(ra, sp, 60);
    static const u8 sr[12] = {s0,s1,s2,s3,s4,s5,s6,s7,s8_,s9,s10,s11};
    for (int i = 0; i < 12; i++) sw(sr[i], sp, i * 4);
    li(s0, (u32)(uintptr_t)&cpu); li(s1, (u32)(uintptr_t)ram);
    for (int i = 0; i < 8; i++) lhu(RX(i), s0, OFFS(r) + i * 2);
    lw(ZSP, s0, OFFS(zsp)); lw(CF, s0, OFFS(cf)); lw(OF, s0, OFFS(of)); lw(AF, s0, OFFS(af)); lw(LEFT, s0, OFFS(left));
    lw(a6, s0, OFFS(sb)); add(a6, a6, s1); lw(a7, s0, OFFS(sb) + DS * 4); add(a7, a7, s1); lw(t5, s0, OFFS(sb) + SS * 4); add(t5, t5, s1);
    jr(a0);
    /* Ausstieg; t2 = Stelle zum Verketten oder 0 */
    u32 *raus = cp;
    li(t1, (u32)(uintptr_t)&jit_patch); sw(t2, t1, 0);
    for (int i = 0; i < 8; i++) sh(RX(i), s0, OFFS(r) + i * 2);
    sw(ZSP, s0, OFFS(zsp)); sw(CF, s0, OFFS(cf)); sw(OF, s0, OFFS(of)); sw(AF, s0, OFFS(af)); sw(LEFT, s0, OFFS(left));
    for (int i = 0; i < 12; i++) lw(sr[i], sp, i * 4);
    lw(ra, sp, 60); addi(sp, sp, 64); jr(ra);
    st_patch = cp; addi(t2, t0, -4); lhu(t1, t0, 0); sw(t1, s0, OFFS(ip)); jal(x0, raus);
    st_nopatch = cp; mv(t2, x0); lhu(t1, t0, 0); sw(t1, s0, OFFS(ip)); lhu(t1, t0, 2); add(LEFT, LEFT, t1); jal(x0, raus);
    st_plain = cp; mv(t2, x0); jal(x0, raus);
    /* Sprung nach CS:IP in a2 (CS ist schon gesetzt) */
    st_rueck = cp; zext16(t1, a2); sw(t1, s0, OFFS(ip)); srli(t2, a2, 16); slli(t2, t2, 4); add(t1, t1, t2); slli(t1, t1, 2); li(t0, (u32)(uintptr_t)tbl); add(t0, t0, t1);
    lw(t1, t0, 0); { u32 *p = bra(BEQ, t1, x0); jr(t1); fix(p); jal(x0, st_plain); }
    rk_leeren();
    st_patch_ruf = cp; lhu(t1, t0, 0); lw(t2, t0, 4); sw(t1, s0, OFFS(ip)); jal(x0, raus);
    st_rep = cp; addi(sp, sp, -16); sw(t0, sp, 0); sw(CF, sp, 4); sw(OF, sp, 8); sw(AF, sp, 12);
    { static const u8 r[4] = {SI, DI, CX, AX}; for (int i = 0; i < 4; i++) sh(RX(r[i]), s0, OFFS(r) + r[i] * 2); li(t1, (u32)(uintptr_t)rep_op); I(0, ra, t1, 0, 0x67); for (int i = 0; i < 3; i++) lhu(RX(r[i]), s0, OFFS(r) + r[i] * 2); }
    sub(LEFT, LEFT, a0); lw(t0, sp, 0); lw(CF, sp, 4); lw(OF, sp, 8); lw(AF, sp, 12); addi(sp, sp, 16);
    lw(a6, s0, OFFS(sb)); add(a6, a6, s1); lw(a7, s0, OFFS(sb) + DS * 4); add(a7, a7, s1); lw(t5, s0, OFFS(sb) + SS * 4); add(t5, t5, s1); jr(t0);
    st_ein40 = rufcode((u32)(uintptr_t)zg_ein); st_aus43 = rufcode((u32)(uintptr_t)zg_aus);
    while ((uintptr_t)cp & 63) w(0x13);
}
static void leeren(void){ memset(tbl, 0, sizeof tbl); memset(kalt, 0, sizeof kalt); memset(kopf, 0, sizeof kopf); noffen = 0; memset(ar_h, 0, sizeof ar_h); memset(ar_t, 0, sizeof ar_t); warm = 0; grundcode(); jit_leer++; code_gueltig(); }
void jit_reset(void){ leeren(); }
u32 jit_belegt(void){ return (u32)(cp - code) / 256; }

static int schreibt_bp(const In *d){      /* BP oder SS womoeglich veraendert */
    int op = d->op; if (op == 0x45 || op == 0x4D || op == 0x5D || op == 0x95 || op == 0xBD || op == 0xC8 || op == 0xC9 || op == 0x17 || op == 0x8E) return 1;
    int hat = op < 0x40 ? (op & 7) < 4 : (op >= 0x80 && op < 0x90) || op == 0x69 || op == 0x6B || op == 0xC0 || op == 0xC1 || (op >= 0xC4 && op <= 0xC7) || (op >= 0xD0 && op <= 0xD3) || op == 0xF6 || op == 0xF7 || op >= 0xFE;
    return hat && (RG(d) == 5 || (MO(d) == 3 && RMM(d) == 5));
}
static int schreibt_esbx(const In *d){    /* BX (auch BL/BH) oder ES womoeglich veraendert */
    int op = d->op, reg = MO(d) == 3, rg = RG(d), rm = RMM(d);
    if (op == 0x43 || op == 0x4B || op == 0x5B || op == 0x93 || op == 0xBB || op == 0xB3 || op == 0xB7 || op == 0x07 || op == 0xC4 || op == 0xE4 || op == 0xE6 || op == 0xF3) return 1;
    if (op == 0x8E) return rg == ES;
    if (op == 0xC5) return rg == BX;
    if (!reg && (op == 0x88 || op == 0x89 || (op >= 0x38 && op < 0x3C))) return 0;
    int hat = op < 0x40 ? (op & 7) < 4 : (op >= 0x80 && op < 0x90) || op == 0x69 || op == 0x6B || op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0xC7 || (op >= 0xD0 && op <= 0xD3) || op == 0xF6 || op == 0xF7 || op >= 0xFE;
    return hat && ((rg & 3) == 3 || (reg && (rm & 3) == 3));
}
static int vormerken(int q, u32 cs, u32 ip){ if (ar_h[q] - ar_t[q] >= ZIELE) return 0; arbeit[q][ar_h[q]++ & (ZIELE - 1)] = cs << 16 | ip; return 1; }
/* Ketten: Geht ein Block mit einem festen Sprung oder einfach weiter und ist das Ziel noch nicht uebersetzt, folgt es unmittelbar
 * dahinter. Das spart den Sprung, den Platz in der Sprungvorhersage und Befehlscache; Seitenausstiege stehen am Ende der Kette. */
#ifndef KETTE
#define KETTE 8
#endif
static int kette_an = 1, n_kette; static u32 *kette_start; static s32 naechst; static int ist_division(u32 lin);
static struct { u32 lin, *aussen; } glied[KETTE + 1];
static void weiter(u32 z){
    u32 l = ccs * 16 + z;
    if (kette_an && n_kette < KETTE && ziel_cs == ccs && !tbl[l] && !kopf[l] && l >= 0x500 && l < 0xA0000 && z <= 0xFFE0 && cp - kette_start + 3 * nbail + 5 * nlang < 300 && !ist_division(l)) naechst = (s32)z;
    else ausstieg(z, 0, 1);
}
/* Ruf nach zcs:z (z < 0: Ziel CS:IP steht in a2), Rueckkehr nach nip; Rueckkehradresse liegt schon auf dem Stapel */
static void ruf(s32 z, u32 zcs, u32 nip){
    rk_ablegen();
    if (z < 0) jal(ra, st_rueck); else { ruf_p = cp; ruf_ziel = zcs << 16 | (u32)z; w(0); }
    li(t1, ccs << 16 | nip); bail[nbail].p = bra(BNE, a2, t1); bail[nbail].ip = 0; bail[nbail].rest = 0; bail[nbail++].art = 4;
    jal(t0, st_patch); w(nip);               /* nicht in offen[]: sonst wuerde hinter jedem Ruf auf Verdacht uebersetzt */
}
/* Stelle p (Bit 0: Ruf) fest mit Code c verbinden */
static void verketten(u32 p, u32 *c){ u32 *q = (u32 *)(uintptr_t)(p & ~1u); *q = jenc(p & 1 ? ra : x0, (s32)((u8 *)c - (u8 *)q)); }
/* Bedingter Sprung an Stelle b (springt bei erfuellter Bedingung). Rueckgabe 1 = Block zu Ende */
static int sprung(u32 *b, int i, int n, int zi, u32 ip, u32 nip, u32 z, u32 *dir, u8 *bp_v){
    if (i + 1 < n) {                         /* mitten im Block: Nichtsprung laeuft weiter */
        bail[nbail].p = b; bail[nbail].rest = (u32)(n - i - 1); bail[nbail].art = z == ip ? 2 : 1; bail[nbail].ip = z;
        if (zi >= 0) { bail[nbail].art = 3; bail[nbail].ip = (u32)zi; bail[nbail].rest = (u32)(zi - i - 1); if (!bp_da) bp_v[zi] = 0; }
        nbail++; return 0; }
    s32 o = (s32)((u8 *)dir - (u8 *)b);
    if (z == ip && o > -4000) { u32 v = *b; *b = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, o); weiter(nip); return 1; }
    bail[nbail].p = b; bail[nbail].rest = 0; bail[nbail].art = z == ip ? 2 : 1; bail[nbail++].ip = z; weiter(nip); return 1;
}
/* --- Kurze innere Schleifen (Bildspalten zeichnen u. ae.) ---
 * Zweite Uebersetzung fuer Schleifen mit LOOP, die nur Bytes kopieren und 16-Bit-Zeiger/Zaehler addieren. Register stehen
 * darin um 16 Bit nach links geschoben: Ueberlauf faellt von selbst weg, Uebertrag ist "Ergebnis < Summand". Werte aus
 * [BP+n] werden einmal vorab geladen; dafuer wird beim Eintritt geprueft, dass kein Schreibziel den Rahmen treffen kann.
 * INC und die Schritte von MOVSB usw. werden aufgeschoben (off_) und mit der naechsten Addition verschmolzen.
 * Lange Schleifen bekommen zusaetzlich eine Zeigerfassung: Beim Eintritt wird ausgerechnet, wie weit Quelle und Ziel
 * hoechstens wandern; bleiben beide im Segment, laufen sie als fertige Adressen.
 * Passt etwas nicht, bleibt es bei der normalen Uebersetzung, die immer dahinter steht. */
#define FL_MIN 4
#define FL_MAX 1024
#define FL_ZMIN 12                           /* ab so vielen Durchlaeufen lohnt die Pruefung fuer die Zeigerfassung */
static const u8 fl_reg[8] = {a1, a2, a3, ra, CF, OF, AF, ZSP};     /* Flags sind an allen Ausgaengen tot */
static struct { u8 art; s8 plus; s16 v; } fl_vor[8]; static int fl_nvor, fl_schlecht, fl_byte;      /* art 0: Konstante, 1: [BP+v], 2: Register v; jeweils + plus */
static u32 fl_zeiger, fl_kein;               /* Register, die als Adresse laufen; Register, bei denen das nicht geht */
static u8 fl_asg[8];                         /* ueber welche Segmente ein Register adressiert */
static u8 fl_wem[8];                         /* Vorabwert i wird zu diesen Registern addiert */
static u8 fl_anz[8];                         /* wie oft je Durchlauf ein Vorabwert hoechstens addiert wird */
static u32 fl_benutzt, fl_seg;               /* 16-Bit-Register in der Schleife; Segmente, in die geschrieben wird */
static struct { u32 *p; u32 ip; s8 off_[8]; } fl_aus[24]; static int fl_naus;
static int fl_wert(int z, int art, int v, int plus){      /* Vorabwert fuer Register z */
    if (fl_zeiger >> z & 1) art |= 4;        /* vorzeichenerweitert statt geschoben */
    for (int i = 0; i < fl_nvor; i++) if (fl_vor[i].art == art && fl_vor[i].v == v && fl_vor[i].plus == plus) return fl_reg[i];
    if (fl_nvor == 8) { fl_schlecht = 1; return a1; }
    fl_vor[fl_nvor].art = (u8)art; fl_vor[fl_nvor].v = (s16)v; fl_vor[fl_nvor].plus = (s8)plus; fl_wem[fl_nvor] = 0; return fl_reg[fl_nvor++];
}
static void fl_plus(int z, int v, u8 *c){ add(RX(z), RX(z), v); for (int i = 0; i < fl_nvor; i++) if (fl_reg[i] == v) { c[i]++; fl_wem[i] |= (u8)(1u << z); } }
static void fl_nach(int r, s8 *o, u8 *c){ if (o[r]) { fl_plus(r, fl_wert(r, 0, 0, o[r]), c); o[r] = 0; } }
static int fl_ao;                            /* Versatz zur Adresse aus fl_adr() */
static int fl_adr(int r, int seg, s8 *o, u8 *c){       /* Register mit der Adresse */
    if (seg == CS) { fl_schlecht = 1; return a5; }
    fl_benutzt |= 1u << r; fl_asg[r] |= (u8)(1u << seg); fl_ao = 0;
    if (fl_zeiger >> r & 1) { fl_ao = o[r]; return RX(r); }
    fl_nach(r, o, c); srli(a5, RX(r), 16); add(a5, a5, segreg(seg, a4)); return a5; }
static void fl_by(int b){ if (fl_byte >= 0 && fl_byte != b) fl_schlecht = 1; fl_byte = b; }
static int fl_mem(const In *d){ int rm = RMM(d); if (MO(d) || (rm != 4 && rm != 5 && rm != 7)) { fl_schlecht = 1; return SI; } return e1[rm]; }
static void fl_ausgang(u32 *p, u32 ip, const s8 *o){
    if (fl_naus == 24) { fl_schlecht = 1; return; } fl_aus[fl_naus].p = p; fl_aus[fl_naus].ip = ip; memcpy(fl_aus[fl_naus++].off_, o, 8); }
/* Schleifenrumpf in[0..m); zweimal aufgerufen: erst um die Vorabwerte zu sammeln, dann endgueltig */
static void fl_rumpf(const In *in, int m, u32 ip, const s8 *zi, const u8 *lbl, u32 fest){
    s8 o[8] = {0}, st[MAXI][8]; u8 c_[8] = {0}, cs_[MAXI][8]; u8 da_[MAXI]; u32 *ziel[MAXI], *spr[MAXI]; int nach[MAXI], ns = 0, tot = 0; u32 *anfang = cp;
    memset(da_, 0, sizeof da_); memset(cs_, 0, sizeof cs_); fl_naus = 0;
    for (int i = 0; i < m && !fl_schlecht; i++) {
        const In *d = &in[i], *e = &in[i + 1]; int op = d->op, reg = MO(d) == 3, rg = RG(d), rm = RMM(d); u32 nip = (d->ip + d->len) & 0xffff;
        if (lbl[i] && da_[i]) {
            for (int r = 0; r < 8; r++) { if (!tot && o[r] != st[i][r]) fl_plus(r, fl_wert(r, 0, 0, o[r] - st[i][r]), c_); o[r] = st[i][r]; }
            for (int k = 0; k < 8; k++) if (tot || cs_[i][k] > c_[k]) c_[k] = cs_[i][k];
            tot = 0; ziel[i] = cp; }
        if (tot) { fl_schlecht = 1; return; }
        /* Sprung direkt danach, der die Flags dieses Befehls liest? */
        int j = i + 1 < m && !lbl[i+1] && e->op >= 0x70 && e->op < 0x80 ? e->op & 15 : -1, c = -1, ca = 0, cb = 0;
#ifdef JIT_GENAU
        addi(LEFT, LEFT, j >= 0 ? -2 : -1);
#endif
        if (op == 0xA4) { int A = fl_adr(SI, d->seg >= 0 ? d->seg : DS, o, c_); lbu(t1, A, fl_ao); A = fl_adr(DI, ES, o, c_); sb(t1, A, fl_ao); o[SI]++; o[DI]++; fl_seg |= 1u << ES; }
        else if (op == 0xAA) { fl_by(0); int A = fl_adr(DI, ES, o, c_); sb(a0, A, fl_ao); o[DI]++; fl_seg |= 1u << ES; }
        else if (op == 0xAC) { fl_by(0); int A = fl_adr(SI, d->seg >= 0 ? d->seg : DS, o, c_); lbu(a0, A, fl_ao); o[SI]++; }
        else if (op == 0x8A && !reg) { fl_by(rg); int A = fl_adr(fl_mem(d), d->seg >= 0 ? d->seg : DS, o, c_); lbu(a0, A, fl_ao); }
        else if (op == 0x88 && !reg) { int s = d->seg >= 0 ? d->seg : DS; fl_by(rg); int A = fl_adr(fl_mem(d), s, o, c_); sb(a0, A, fl_ao); fl_seg |= 1u << s; }
        else if ((op == 0x08 || op == 0x0A || op == 0x20 || op == 0x22 || op == 0x84) && reg && rm == rg) { fl_by(rg); if (j >= 0) { if ((j & 14) != 4) { fl_schlecht = 1; return; } c = j & 1 ? BNE : BEQ; ca = a0; cb = x0; } }
        else if ((op == 0x01 || op == 0x03) && (reg || (op == 0x03 && rm == 6 && MO(d) && d->seg < 0 && !(d->disp & 1) && (s16)d->disp >= -2040 && (s16)d->disp < 2040))) {
            int z = op == 0x01 ? rm : rg, q = reg ? op == 0x01 ? rg : rm : -1, v; fl_benutzt |= 1u << z; if (q == z) { fl_schlecht = 1; return; }
            if (q >= 0) { fl_benutzt |= 1u << q; fl_kein |= 1u << q; fl_nach(q, o, c_); }
            if (j >= 0) { if ((j & 14) != 2) { fl_schlecht = 1; return; } fl_kein |= 1u << z; fl_nach(z, o, c_); }
            int inv = q < 0 || (fest >> q & 1), p = inv ? o[z] : 0; if (!inv) fl_kein |= 1u << z;
            v = q < 0 ? fl_wert(z, 1, (s16)d->disp, p) : p || (inv && (fl_zeiger >> z & 1)) ? fl_wert(z, 2, q, p) : RX(q);
            if (inv) o[z] = 0;
            fl_plus(z, v, c_); if (j >= 0) { c = j & 1 ? BGEU : BLTU; ca = RX(z); cb = v; } }
        else if (op >= 0x40 && op < 0x50) { int z = op & 7; fl_benutzt |= 1u << z; o[z] += op < 0x48 ? 1 : -1;
            if (j >= 0) { if ((j & 14) != 4) { fl_schlecht = 1; return; } fl_kein |= 1u << z; fl_nach(z, o, c_); c = j & 1 ? BNE : BEQ; ca = RX(z); cb = x0; } }
        else if (op == 0xE2 && ((nip + d->imm) & 0xffff) == ip) {
            /* Danach muss die Schleife zu Ende sein: liefe sie mit CX = 0 weiter, zaehlte das naechste LOOP ab FFFFh, ohne dass jemand unterbrechen kann */
            if (i < m - 1 && !((e->op == 0xEB || e->op == 0xE9) && e->m && !lbl[i+1] && (zi[i+1] < 0 || zi[i+1] >= m))) { fl_schlecht = 1; return; }
            for (int r = 0; r < 8; r++) if (r != CX) fl_nach(r, o, c_);
            for (int k = 0; k < 8; k++) if (c_[k] > fl_anz[k]) fl_anz[k] = c_[k];
            o[CX]--; fl_benutzt |= 1u << CX; fl_kein |= 1u << CX; fl_nach(CX, o, c_); u32 *b = bra(BNE, RX(CX), x0); s32 w_ = (s32)((u8 *)anfang - (u8 *)b); *b = benc(BNE, RX(CX), x0, w_);
            if (i == m - 1) { u32 *q = bra(BEQ, x0, x0); fl_ausgang(q, nip, o); }
            continue; }
        else if ((op == 0xEB || op == 0xE9) && i < m - 1) {
            if (!d->m) continue;
            u32 *b = bra(BEQ, x0, x0); if (zi[i] >= 0 && zi[i] < m) { int t = zi[i]; if (da_[t] && memcmp(st[t], o, 8)) { fl_schlecht = 1; return; } da_[t] = 1; memcpy(st[t], o, 8); for (int k = 0; k < 8; k++) if (c_[k] > cs_[t][k]) cs_[t][k] = c_[k]; spr[ns] = b; nach[ns++] = t; }
            else { u32 z = (nip + d->imm) & 0xffff; if (z == ip) { fl_schlecht = 1; return; } fl_ausgang(b, z, o); }
            tot = 1; continue; }
        else { fl_schlecht = 1; return; }
        if (j >= 0) {                        /* der Sprung gehoert dazu */
            if (c < 0 || i + 1 == m - 1) { fl_schlecht = 1; return; }
            u32 z = (e->ip + e->len + e->imm) & 0xffff; u32 *b = bra(c, ca, cb); int t = zi[i + 1]; if (z == ip) { fl_schlecht = 1; return; }
            if (t >= 0 && t < m) { if (da_[t] && memcmp(st[t], o, 8)) { fl_schlecht = 1; return; } da_[t] = 1; memcpy(st[t], o, 8); for (int k = 0; k < 8; k++) if (c_[k] > cs_[t][k]) cs_[t][k] = c_[k]; spr[ns] = b; nach[ns++] = t; } else fl_ausgang(b, z, o);
            i++; }
    }
    for (int k = 0; k < ns && !fl_schlecht; k++) { u32 v = *spr[k]; *spr[k] = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, (s32)((u8 *)ziel[nach[k]] - (u8 *)spr[k])); }
}
/* Eine Fassung erzeugen: Vorabwerte laden, Rumpf, Ausgaenge. Rueckgabe 0 = geht nicht (cp und noffen unveraendert) */
static int fl_fassung(const In *in, int m, u32 ip, const s8 *zi, const u8 *lbl, u32 fest, u32 zeiger){
    u32 *start = cp, offen0 = noffen, *w_[10]; int nw = 0, rahmen = 0;
    fl_zeiger = zeiger; fl_nvor = fl_schlecht = 0; memset(fl_anz, 0, sizeof fl_anz);
    fl_rumpf(in, m, ip, zi, lbl, fest); cp = start; if (fl_schlecht) return 0;
    for (int i = 0; i < fl_nvor; i++) rahmen |= (fl_vor[i].art & 3) == 1;
    if (zeiger) { addi(t0, RX(CX), -FL_ZMIN); w_[nw++] = bra(BLT, t0, x0); }
    if (rahmen) add(a5, t5, RX(BP));
    for (int i = 0; i < fl_nvor; i++) { int z = fl_reg[i], art = fl_vor[i].art & 3, ptr = fl_vor[i].art & 4, k = fl_vor[i].plus;       /* Register sind hier noch nicht geschoben */
        if (art == 0) { li(z, ptr ? (u32)(s32)k : (u32)(s32)k << 16); continue; }
        int q = z; if (art == 1) lhu(z, a5, fl_vor[i].v); else q = RX(fl_vor[i].v);
        if (k) { addi(z, q, k); q = z; }
        slli(z, q, 16); if (ptr) srai(z, z, 16); }
    for (int r = 0; r < 8; r++) if (zeiger >> r & 1) {       /* t0/t1: groesster Weg nach oben/unten je Durchlauf */
        mv(t0, x0); mv(t1, x0);
        for (int i = 0; i < fl_nvor; i++) if ((fl_vor[i].art & 4) && fl_anz[i] && (fl_wem[i] >> r & 1)) {
            srai(t2, fl_reg[i], 31); and(a4, fl_reg[i], t2); sub(a5, fl_reg[i], a4);       /* a4 = negativer, a5 = positiver Teil */
            for (int k = 0; k < fl_anz[i]; k++) { add(t0, t0, a5); add(t1, t1, a4); } }
        mul(t0, t0, RX(CX)); add(t0, t0, RX(r)); addi(t0, t0, 16); srli(t0, t0, 16); w_[nw++] = bra(BNE, t0, x0);
        mul(t1, t1, RX(CX)); add(t1, t1, RX(r)); addi(t1, t1, -16); w_[nw++] = bra(BLT, t1, x0); }
#ifndef JIT_GENAU
    slli(t0, RX(CX), 2); sub(LEFT, LEFT, t0);
#endif
    if (fl_byte >= 0) getb(fl_byte, a0);
    for (int r = 0; r < 8; r++) if (fl_benutzt >> r & 1) { if (zeiger >> r & 1) add(RX(r), RX(r), segreg(__builtin_ctz(fl_asg[r]), a4)); else slli(RX(r), RX(r), 16); }
    fl_rumpf(in, m, ip, zi, lbl, fest);
    /* Ausgaenge: Register zurueckrechnen */
    for (int i = 0; i < fl_naus; i++) { fix(fl_aus[i].p); for (int r = 0; r < 8; r++) if (fl_aus[i].off_[r]) { if (zeiger >> r & 1) addi(RX(r), RX(r), fl_aus[i].off_[r]); else { li(t0, (u32)(s32)fl_aus[i].off_[r] << 16); add(RX(r), RX(r), t0); } }
        for (int r = 0; r < 8; r++) if (fl_benutzt >> r & 1) { if (zeiger >> r & 1) sub(RX(r), RX(r), segreg(__builtin_ctz(fl_asg[r]), a4)); else srli(RX(r), RX(r), 16); }
        if (fl_byte >= 0) putb(fl_byte, a0);
        ausstieg(fl_aus[i].ip, 0, 1); }
    if (fl_schlecht || cp - start > 900) { cp = start; noffen = offen0; return 0; }
    for (int i = 0; i < nw; i++) fix(w_[i]);
    return 1;
}
static void flott(const In *in, int n, u32 csb, u32 ip, const s8 *zi, const u8 *lbl){
    int m = 0; for (int i = 0; i < n; i++) if (in[i].op == 0xE2 && ((in[i].ip + in[i].len + in[i].imm) & 0xffff) == ip) m = i + 1;
    if (!m || in[0].ip != ip) return;
    u32 geaendert = 0, offen0 = noffen; for (int i = 0; i < m; i++) { int op = in[i].op;       /* grob, reicht fuer die erlaubten Befehle */
        if (op == 0x01) geaendert |= 1u << RMM(&in[i]); else if (op == 0x03) geaendert |= 1u << RG(&in[i]); else if (op >= 0x40 && op < 0x50) geaendert |= 1u << (op & 7);
        else if (op == 0xA4) geaendert |= 1u << SI | 1u << DI; else if (op == 0xAA) geaendert |= 1u << DI; else if (op == 0xAC) geaendert |= 1u << SI; else if (op == 0xE2) geaendert |= 1u << CX; }
    u32 *start = cp; fl_nvor = fl_schlecht = 0; fl_byte = -1; fl_benutzt = fl_seg = fl_zeiger = fl_kein = 0; memset(fl_asg, 0, sizeof fl_asg);
    fl_rumpf(in, m, ip, zi, lbl, ~geaendert); cp = start; if (fl_schlecht) return;
    if (fl_benutzt & (1u << SP | 1u << BP)) return;
    if (fl_byte >= 0 && (fl_benutzt >> (fl_byte & 3) & 1)) return;
    for (int i = 0; i < fl_naus; i++) if (live_at(csb, fl_aus[i].ip, 2)) return;
    int rahmen = 0; for (int i = 0; i < fl_nvor; i++) rahmen |= fl_vor[i].art == 1;
    /* Eintrittspruefungen fuer beide Fassungen */
    u32 *w_[8]; int nw = 0; w_[nw++] = bra(BLT, LEFT, x0);
    addi(t0, RX(CX), -FL_MIN); li(t1, FL_MAX - FL_MIN); w_[nw++] = bra(BGEU, t0, t1);
    if (rahmen) { add(a5, t5, RX(BP)); li(t1, 0x11000); li(t2, 0x800);
        for (int s = 0; s < 4; s++) if (fl_seg >> s & 1) { sub(t0, a5, segreg(s, a4)); add(t0, t0, t2); w_[nw++] = bra(BLTU, t0, t1); } }
    u32 zeiger = 0; for (int r = 0; r < 8; r++) if (fl_asg[r] && !(fl_asg[r] & (fl_asg[r] - 1)) && !(fl_kein >> r & 1)) zeiger |= 1u << r;
    int z_ = zeiger && fl_fassung(in, m, ip, zi, lbl, ~geaendert, zeiger);
    if (!fl_fassung(in, m, ip, zi, lbl, ~geaendert, 0)) { cp = start; noffen = offen0; return; }
    if ((u8 *)cp - (u8 *)start > 4000) { cp = start; noffen = offen0; return; }
    for (int i = 0; i < nw; i++) fix(w_[i]);
    blk_live = 0; jit_flott++; jit_zeiger += (u32)z_;
}
#ifdef JIT_PRUEF
static u32 quer[0x110000]; static u8 quer_n[0x110000], len_[0x110000], live_[0x110000];
static u32 quersumme(u32 lin){ u32 h = 1; for (int i = 0; i < 8; i++) h = h * 31 + ram[lin + i]; return h; }
#endif
/* Blockanfang: ein[-2] = Direkteinstieg, ein[-1] = CS, dann die Pruefung von CS (fuer Einspruenge ueber tbl[]), dann der Direkteinstieg.
 * Bei den hinteren Gliedern einer Kette steht das alles hinter der Kette, mit einem Sprung zum Direkteinstieg. */
static u32 *ord_fest[KETTE + 2]; static int n_fest;     /* Einstiege ueber tbl[]; davor stehen zwei Datenwoerter */
static u32 *kopfteil(u32 cs, u32 **ein){
    u32 *k = cp; w(0); w(cs); *ein = cp; if (n_fest < KETTE + 2) ord_fest[n_fest++] = cp; lhu(t0, s0, OFFS(s) + CS * 2); li(t1, cs); u32 *b = bra(BEQ, t0, t1); jal(x0, st_plain); fix(b);
    *k = (u32)(uintptr_t)cp; return cp;
}
/* 32-Bit-Division der Compiler-Laufzeitbibliothek: DX:AX / BP:BX, Rest DI:SI, ein Bit je Durchlauf. In Spielszenen rund
 * 6 % aller PC-Befehle. Mit 32-Bit-Registern dieselbe Schleife, im Regelfall (32 Bit ab Rest 0) eine einzige Division. */
static int ist_division(u32 lin){            /* erkannt an Anfang, Laenge und Pruefsumme (FNV-1a) */
    if (ram[lin] != 0xD1) return 0;
    u32 h = 2166136261u; for (int i = 0; i < 25; i++) h = (h ^ ram[lin + i]) * 16777619u;
    return h == 0x58CDB2ACu;
}
#define DIV_N 11                             /* so viele Befehle werden angerechnet */
static u32 *division(u32 cs, u32 ip){
    u32 *ein, *dir = kopfteil(cs, &ein), *b[3]; ziel_cs = cs; nbail = 0; jit_bloecke++; blk_n = DIV_N; blk_live = 0;
    addi(LEFT, LEFT, -DIV_N); bail_wenn(BLT, LEFT, x0, ip, DIV_N);
    addi(t1, RX(CX), -1); li(t2, 32); bail_wenn(BGEU, t1, t2, ip, DIV_N);
    slli(a0, RX(DX), 16); or(a0, a0, RX(AX)); slli(a1, RX(DI), 16); or(a1, a1, RX(SI)); slli(a2, RX(BP), 16); or(a2, a2, RX(BX));
    li(t2, 31); b[0] = bra(BNE, t1, t2); b[1] = bra(BNE, a1, x0); b[2] = bra(BGE, x0, a2);
    remu(a1, a0, a2); divu(a0, a0, a2); u32 *f = cp; w(0);
    for (int i = 0; i < 3; i++) fix(b[i]);
    u32 *s_ = cp; srli(t0, a0, 31); slli(a0, a0, 1); slli(a1, a1, 1); or(a1, a1, t0);
    u32 *k = bra(BLTU, a1, a2); sub(a1, a1, a2); addi(a0, a0, 1); fix(k);
    addi(RX(CX), RX(CX), -1); { s32 o = (s32)((u8 *)s_ - (u8 *)cp); w(benc(BNE, RX(CX), x0, o)); }
    *f = jenc(x0, (s32)((u8 *)cp - (u8 *)f));
    mv(RX(CX), x0); zext16(RX(AX), a0); srli(RX(DX), a0, 16); zext16(RX(SI), a1); srli(RX(DI), a1, 16);
    ausstieg((ip + 25) & 0xffff, 0, 1);
    for (int i = 0; i < nbail; i++) { fix(bail[i].p); ausstieg(bail[i].ip, bail[i].rest, 0); }
#ifdef JIT_PRUEF
    len_[cs * 16 + ip] = DIV_N; live_[cs * 16 + ip] = 255;     /* zaehlt anders als der Interpreter: nicht vergleichbar, eigener Zufallstest */
#endif
    tbl[cs * 16 + ip] = (u32)(uintptr_t)ein; return dir;
}
/* Welche 16-Bit-Register muessen vor Befehl d oben sauber sein, wenn es danach die in h sein muessen? Rechnen ohne
 * Uebertragsfrage und Speichern kommen mit Resten zurecht, Adressen, Vergleiche und Ausstiege nicht. Im Zweifel: alle. */
static u32 oben_noetig(const In *d, u32 h){
    int op = d->op, rg = RG(d), rm = RMM(d), reg = MO(d) == 3; u32 adr = 0, uebertrag = d->live & (FC | FO | FA);
    static const u8 am[8] = {1<<BX|1<<SI, 1<<BX|1<<DI, 1<<BP|1<<SI, 1<<BP|1<<DI, 1<<SI, 1<<DI, 1<<BP, 1<<BX};
    if (!reg && !(MO(d) == 0 && rm == 6)) adr = am[rm];
    switch (op) {
    case 0x01: case 0x29: if (reg) return uebertrag ? h | 1u << rm | 1u << rg : h & ~(1u << rm); return h | adr | (uebertrag ? 1u << rg : 0);
    case 0x03: case 0x2B: if (reg) return uebertrag ? h | 1u << rm | 1u << rg : h & ~(1u << rg); return (uebertrag ? h | 1u << rg : h & ~(1u << rg)) | adr;
    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: return uebertrag ? 255 : h & ~(1u << (op & 7));
    case 0x89: return reg ? 255 : h | adr | (rm == 6 && MO(d) ? 1u << rg : 0);      /* s. bekannt() */
    case 0x8B: return reg ? h | 1u << rm : (h & ~(1u << rg)) | adr;
    case 0x8A: if (reg) return 255; return h | adr | 1u << (rg & 3);
    case 0x88: if (reg) return 255; return h | adr | (rg < 4 ? 0 : 1u << (rg & 3));
    case 0x08: case 0x0A: case 0x84: return reg ? h | 1u << (rg & 3) | 1u << (rm & 3) : 255;
    case 0xA4: case 0xA5: return h | 1u << SI | 1u << DI;
    case 0xAA: case 0xAB: return h | 1u << DI | 1u << AX;
    case 0xAC: case 0xAD: return h | 1u << SI | 1u << AX;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: return h & ~(1u << (op & 7));
    case 0xE2: case 0xE3: return h | 1u << CX;
    case 0xE9: case 0xEB: return h;
    default: return op >= 0x70 && op < 0x80 ? h : 255;
    }
}
/* Steht der Wort-Operand [BP+n] von Befehl i noch vom Befehl davor in einem Register? Sonst -1 */
static int bekannt(const In *in, const u8 *lbl, int i){
    if (!i || lbl[i]) return -1; const In *d = &in[i], *v = d - 1;
    if ((v->op != 0x89 && v->op != 0x8B) || v->seg >= 0 || d->seg >= 0 || MO(v) == 3 || MO(d) == 3 || !MO(v) || !MO(d) || RMM(v) != 6 || RMM(d) != 6 || v->disp != d->disp || RG(v) == BP) return -1;
    return RX(RG(v)); }
/* CMP + Jcc: der Sprung vergleicht selbst (ausser JO und JS), wenn danach niemand mehr die Flags liest */
static int verschmilzt(const In *in, const u8 *lbl, int i, int n){
    const In *e = &in[i + 1]; int c = e->op >> 1 & 7; return i + 1 < n && !lbl[i+1] && e->op >= 0x70 && e->op < 0x80 && !e->live && c != 0 && c != 4 && c != 5; }
/* Hat der vorige Befehl das Byteregister r aus dem Speicher geladen, steht der Wert noch in a0 */
static int in_a0(const In *in, const u8 *lbl, int i, int r){
    return i && !lbl[i] && ((in[i-1].op == 0xAC && r == 0) || (in[i-1].op == 0x8A && MO(&in[i-1]) != 3 && RG(&in[i-1]) == r));
}
/* Ein Block; Rueckgabe wie uebersetzen() */
static u32 *block(u32 cs, u32 ip){
    In in[MAXI + 1]; int n = 0; u32 csb = cs * 16, p = ip, lin = csb + ip;
    int schleife = kopf[lin]; s8 zi[MAXI + 1]; u8 lbl[MAXI + 1];
    if (schleife) kopf[lin] = 2;
    while (n < MAXI) { In *d = &in[n]; if (n && ist_division(csb + p)) break; dec(d, csb, p); if (d->bad) break; p = (p + d->len) & 0xffff; n++;
        if (schleife) {      /* ganze Schleife: ueber Vorwaertsspruenge hinweg, unbedingten Spruengen hinterher */
            if (!d->end) continue;
            u32 z = (p + d->imm) & 0xffff; int gebraucht = 0, spaeter = 0;      /* springt schon jemand genau hinter diesen Befehl / etwas weiter? */
            for (int j = 0; j < n - 1; j++) if (in[j].end) { u32 y = (in[j].ip + in[j].len + in[j].imm) & 0xffff; if (y == p) gebraucht = 1; if (y >= p && y < p + 64) spaeter = 1; }
            if (z <= d->ip) { int jmp = d->op == 0xEB || d->op == 0xE9; if (z == ip && (jmp ? gebraucht : spaeter) && n < MAXI) { if (jmp) d->m = 1; continue; } break; }
            if (d->op == 0xEB || d->op == 0xE9) { if (gebraucht && n < MAXI) d->m = 1; else p = z; continue; }       /* m = 1: echter Sprung, dahinter geht es weiter */
            if (d->op == 0xE2) { continue; }
            if ((d->op >= 0x70 && d->op < 0x80) || d->op == 0xE3) continue;
            break; }
        if (d->end) {        /* ueber bedingte Vorwaertsspruenge hinweg weiter, sie werden Seitenausstiege oder Spruenge im Block */
            if (!((d->op >= 0x70 && d->op < 0x80) || d->op == 0xE3) || ((p + d->imm) & 0xffff) <= d->ip) break; }
        if (tbl[csb + p] || (p ^ ip) >> RASTER) break; }      /* festes 64-Byte-Raster: Einspruenge in ausgerollte Schleifen ueberlappen kaum */
#ifdef JIT_PRUEF
    quer[lin] = quersumme(lin); quer_n[lin] = (u8)(p - ip);
#endif
    /* Flags rueckwaerts; CL-Schieben mit lebenden Flags beendet den Block vorher */
    u32 L;
nochmal:
    if (!n) { tbl[lin] = (u32)(uintptr_t)st_plain; if (n_kette) { ausstieg(ip, 0, 1); tbl[lin] = (u32)(uintptr_t)st_plain; } return 0; }
    memset(lbl, 0, sizeof lbl);
    for (int i = 0; i < n; i++) { In *d = &in[i]; zi[i] = -1; if (!d->end || i == n - 1 || ((d->op == 0xEB || d->op == 0xE9) && !d->m)) continue;
        u32 z = (d->ip + d->len + d->imm) & 0xffff; for (int j = i + 1; j < n; j++) if (in[j].ip == z) { zi[i] = (s8)j; lbl[j] = 1; break; } }
    { In *e = &in[n-1]; u32 nip = (e->ip + e->len) & 0xffff; int op = e->op;
      if (!e->end) L = live_at(csb, nip, 1);
      else if ((op >= 0x70 && op < 0x80) || op == 0xE2 || op == 0xE3) L = live_at(csb, nip, 2) | live_at(csb, (nip + e->imm) & 0xffff, 2);
      else if (op == 0xE8 || op == 0xE9 || op == 0xEB) L = live_at(csb, (nip + e->imm) & 0xffff, 2);
      else if (op == 0x9A || op == 0xEA) L = live_at(e->imm2 * 16, e->imm, 2);
      else L = FALL; }
    blk_live = L; u8 vor[MAXI + 1];
    for (int i = n - 1; i >= 0; i--) { int op = in[i].op;
        if (i < n - 1 && in[i].end && (in[i].m || (op != 0xEB && op != 0xE9))) {
            if (op == 0xEB || op == 0xE9) L = 0;
            if (zi[i] >= 0) L |= vor[(int)zi[i]]; else { u32 k = live_at(csb, (in[i].ip + in[i].len + in[i].imm) & 0xffff, 2); L |= k; blk_live &= k; } }
        in[i].live = (u8)L;
        if ((op == 0xD2 || op == 0xD3) && L) { n = i; goto nochmal; }
        L = (L & ~in[i].fdef) | in[i].fuse; vor[i] = (u8)L; }
    /* Nur Null/Nichtnull gefragt: naechster Befehl ist JE/JNE und danach liest keiner mehr Z oder S */
    for (int i = 0; i + 1 < n; i++) if ((in[i+1].op & 0xFE) == 0x74 && !lbl[i+1] && !(in[i+1].live & FZ) && (in[i].fdef & FZ) && (in[i].live & FZ)) in[i].live |= FZN;
    u8 oben[MAXI + 1], ov[MAXI + 1]; { u32 h = 255;       /* oben[i]: nach Befehl i sauber zu halten */
      for (int i = n - 1; i >= 0; i--) { int op = in[i].op;
        if (in[i].end) { if (i == n - 1 || zi[i] < 0) { if (i == n - 1 || in[i].m || (op != 0xEB && op != 0xE9)) h = 255; } else h = ov[(int)zi[i]] | (in[i].m && (op == 0xEB || op == 0xE9) ? 0 : h); }
        oben[i] = (u8)h; h = oben_noetig(&in[i], h); ov[i] = (u8)h; } }
    const int bail0 = nbail; blk_n = n; jit_bloecke++;
#ifdef JIT_PRUEF
    len_[lin] = (u8)n; live_[lin] = (u8)blk_live; for (int i = 0; i < n; i++) if ((in[i].op & 0xFD) == 0xE4) live_[lin] = 255;     /* Zeitgeber: nicht wiederholbar */
#endif
    u32 *ein = 0, *aussen = n_kette ? cp : kopfteil(cs, &ein);
    if (schleife) flott(in, n, csb, ip, zi, lbl);
    u32 *dir = cp;                           /* Ruecksprung der normalen Fassung: ohne die Pruefungen von flott() */
    addi(LEFT, LEFT, -n); bail_wenn(BLT, LEFT, x0, ip, n);
    int zu = 0; bp_da = es_da = 0; u32 *marke[MAXI + 1]; u8 bp_v[MAXI + 1]; memset(bp_v, 1, sizeof bp_v);
    for (int i = 0; i < n; i++) {
        In *d = &in[i]; int op = d->op, wd = op & 1, rg = RG(d), reg = MO(d) == 3, rm = RMM(d); L = d->live;
        u32 nip = (d->ip + d->len) & 0xffff, rest = n - i;
        if (i && schreibt_bp(&in[i-1])) { bp_da = 0; memset(bp_v + i, 0, sizeof bp_v - i); }
        if (i && schreibt_esbx(&in[i-1])) es_da = 0;
        if (lbl[i]) { bp_da &= bp_v[i]; es_da = 0; marke[i] = cp; }
        if (ist_pop(d) || ist_push(d)) {         /* Folgen am Stueck: Stapelzeiger nur einmal nachfuehren */
            int pop = ist_pop(d), k = 1; while (i + k < n && !lbl[i+k] && k < 16 && (pop ? ist_pop(&in[i+k]) : ist_push(&in[i+k]))) k++;
            if (k > 1) {
                add(a5, t5, RX(SP));
                for (int j = 0; j < k; j++) { const In *e = &in[i+j]; int q = e->op;
                    if (pop) { if (q >= 0x58) lhu(RX(q & 7), a5, j * 2); else { lhu(a0, a5, j * 2); setseg(q >> 3, a0); } }
                    else { int v = a0; if (q >= 0x50 && q < 0x58) v = RX(q & 7); else if (q >= 0x68) { if (e->imm) li(a0, e->imm); else v = x0; } else lhu(a0, s0, OFFS(s) + (q >> 3) * 2); sh(v, a5, -2 * (j + 1)); }
                    if (schreibt_bp(e)) { bp_da = 0; memset(bp_v + i, 0, sizeof bp_v - (size_t)i); }
                    if (schreibt_esbx(e)) es_da = 0; }
                addi(RX(SP), RX(SP), pop ? 2 * k : -2 * k); zext16(RX(SP), RX(SP)); i += k - 1; continue;
            }
        }
        if (op < 0x40 && (op & 7) < 6) {
            int o = op >> 3, k = op & 7;
            /* cmp + Jcc verschmelzen */
            int nj = o == 7 && verschmilzt(in, lbl, i, n) ? in[i+1].op & 15 : -1;
            if (nj >= 0) L = 0;
            int a, b;
            if (k >= 4) {
                a = wd ? RX(AX) : getb(0, a0);
                if (nj >= 0) { li(a1, d->imm); in[i+1].disp = a | a1 << 8; in[i+1].m = 1 + wd; continue; }
                alu(o, wd, o == 7 ? -1 : wd ? a : a0, a, 0, d->imm, 1, L); if (o != 7 && !wd) putb(0, a0); continue;
            }
            if (reg && rm == rg && (o == 1 || o == 4)) { int x = k & 1 ? RX(rm) : L & FZ ? in_a0(in, lbl, i, rm) ? a0 : getb(rm, a0) : x0;      /* Wert bleibt */
                if (L & FC) mv(CF, x0); if (L & FO) mv(OF, x0); if (L & FA) mv(AF, x0);
                if (L & FZ) { if (L & FZN) mv(ZSP, x); else if (k & 1) sext16(ZSP, x); else sext8(ZSP, x); } continue; }
            /* add r,r + JC/JNC: Uebertrag = Ergebnis kleiner als Summand */
            if (o == 0 && reg && (k == 1 || k == 3) && rm != rg && (L & FALL) == FC && i + 1 < n && !lbl[i+1] && (in[i+1].op & 0xFE) == 0x72 && !(in[i+1].live & FC)) {
                a = RX(k == 1 ? rm : rg); b = RX(k == 1 ? rg : rm); add(t0, a, b); zext16(a, t0); in[i+1].disp = (u16)(a | b << 8); in[i+1].m = 2; continue; }
            if (k == 1 || k == 3) {
                if (reg) { a = RX(k == 1 ? rm : rg); b = RX(k == 1 ? rg : rm); if (o == 6 && a == b && !(L & FA)) { if (L & FC) mv(CF, x0); if (L & FO) mv(OF, x0); if (L & FZ) mv(ZSP, x0); mv(a, x0); continue; } }
                else { int v = k == 3 || o == 7 ? bekannt(in, lbl, i) : -1; if (v < 0) { mem(d); ld16(a0); v = a0; } a = k == 1 ? v : RX(rg); b = k == 1 ? RX(rg) : v; }
                if (nj >= 0) { in[i+1].disp = a | b << 8; in[i+1].m = 2; continue; }
                if (o == 7) alu(o, 1, -1, a, b, 0, 0, L);
                else if (k == 1 && !reg) { alu(o, 1, -1, a, b, 0, 0, L); st16(t0); }
                else { int z_ = reg && k == 1 ? rm : rg; d_roh = (o == 0 || o == 5) && !(oben[i] >> z_ & 1); alu(o, 1, a, a, b, 0, 0, L); d_roh = 0; }
            } else {
                if (reg) { a = getb(k == 0 ? rm : rg, a0); b = getb(k == 0 ? rg : rm, a1); }
                else { mem(d); lbu(k == 0 ? a0 : a1, mb, mo); getb(rg, k == 0 ? a1 : a0); a = a0; b = a1; }
                if (nj >= 0) { in[i+1].disp = a | b << 8; in[i+1].m = 1; continue; }
                alu(o, 0, o == 7 ? -1 : a0, a, b, 0, 0, L);
                if (o != 7) { if (k == 2) putb(rg, a0); else if (reg) putb(rm, a0); else sb(a0, mb, mo); }
            }
            continue;
        }
        switch (op) {
        case 0x06: case 0x0E: case 0x16: case 0x1E: lhu(a0, s0, OFFS(s) + (op >> 3) * 2); push_(a0); break;
        case 0x07: case 0x17: case 0x1F: pop_(a0); setseg(op >> 3, a0); break;
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: d_roh = !(oben[i] >> (op & 7) & 1); incdec(1, 0, RX(op & 7), RX(op & 7), L); break;
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: d_roh = !(oben[i] >> (op & 7) & 1); incdec(1, 1, RX(op & 7), RX(op & 7), L); break;
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            if (op == 0x54) { mv(a0, RX(SP)); push_(a0); } else push_(RX(op & 7)); break;
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            if (op == 0x5C) { pop_(a0); mv(RX(SP), a0); } else pop_(RX(op & 7)); break;
        case 0x68: case 0x6A: li(a0, d->imm); push_(a0); break;
        case 0x69: case 0x6B: if (reg) sext16(a0, RX(rm)); else { mem(d); ld16(a0); sext16(a0, a0); }
            li(a1, (u32)(s32)(s16)d->imm); mul(t0, a0, a1);
            if (L & (FC | FO)) { sext16(t1, t0); xor(t1, t1, t0); snez(CF, t1); if (L & FO) slli(OF, CF, 15); } zext16(RX(rg), t0); break;
        case 0x80: case 0x82: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); }
            if (rg == 7 && verschmilzt(in, lbl, i, n)) { int b = x0; if (d->imm) { li(a1, d->imm); b = a1; } in[i+1].disp = (u16)(a0 | b << 8); in[i+1].m = 1; break; }
            alu(rg, 0, rg == 7 ? -1 : a0, a0, 0, d->imm, 1, L); if (rg != 7) { if (reg) putb(rm, a0); else sb(a0, mb, mo); } break;
        case 0x81: case 0x83: { int a = a0, v = rg == 7 ? bekannt(in, lbl, i) : -1; if (reg) a = RX(rm); else if (v >= 0) a = v; else { mem(d); ld16(a0); }
            if (rg == 7 && verschmilzt(in, lbl, i, n)) { int b = x0; if (d->imm) { li(a1, d->imm); b = a1; } in[i+1].disp = (u16)(a | b << 8); in[i+1].m = 2; break; }
            alu(rg, 1, rg == 7 || !reg ? -1 : a, a, 0, d->imm, 1, L); if (rg != 7 && !reg) st16(t0); break; }
        case 0x84: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } getb(rg, a1); alu(4, 0, -1, a0, a1, 0, 0, L); break;
        case 0x85: if (reg) alu(4, 1, -1, RX(rm), RX(rg), 0, 0, L); else { mem(d); ld16(a0); alu(4, 1, -1, a0, RX(rg), 0, 0, L); } break;
        case 0x86: if (reg) { getb(rm, a0); getb(rg, a1); putb(rm, a1); putb(rg, a0); } else { mem(d); lbu(a0, mb, mo); getb(rg, a1); sb(a1, mb, mo); putb(rg, a0); } break;
        case 0x87: if (reg) { mv(a0, RX(rm)); mv(RX(rm), RX(rg)); mv(RX(rg), a0); } else { mem(d); ld16(a0); st16(RX(rg)); mv(RX(rg), a0); } break;
        case 0x88: if (reg) { getb(rg, a0); putb(rm, a0); } else { mem(d); if (rg < 4) sb(RX(rg), mb, mo); else { srli(a0, RX(rg & 3), 8); sb(a0, mb, mo); } } break;
        case 0x89: if (reg) mv(RX(rm), RX(rg)); else { mem(d); st16(RX(rg)); } break;
        case 0x8A: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } putb(rg, a0); break;
        case 0x8B: { int v = bekannt(in, lbl, i); if (reg) v = RX(rm); if (v >= 0) { if (v != RX(rg)) mv(RX(rg), v); } else { mem(d); ld16(RX(rg)); } break; }
        case 0x8C: lhu(a0, s0, OFFS(s) + (rg & 3) * 2); if (reg) mv(RX(rm), a0); else { mem(d); st16(a0); } break;
        case 0x8D: { int r = offset(d, a0); mv(RX(rg), r); break; }
        case 0x8E: if (reg) setseg(rg, RX(rm)); else { mem(d); ld16(a0); setseg(rg, a0); } break;
        case 0x8F: pop_(a0); if (reg) mv(RX(rm), a0); else { mem(d); st16(a0); } break;
        case 0x90: break;
        case 0x9C:                               /* PUSHF: get_flags() aus cpu.c */
            andi(a1, ZSP, 255); srli(t0, a1, 4); xor(t0, t0, a1); srli(t1, t0, 2); xor(t0, t0, t1); srli(t1, t0, 1); xor(t0, t0, t1); xori(t0, t0, -1); andi(t0, t0, 1); slli(a0, t0, 2);
            ori(a0, a0, 2); andi(t0, CF, 1); or(a0, a0, t0); andi(t0, AF, 16); or(a0, a0, t0); seqz(t0, ZSP); slli(t0, t0, 6); or(a0, a0, t0); srli(t0, ZSP, 31); slli(t0, t0, 7); or(a0, a0, t0);
            srli(t0, OF, 15); andi(t0, t0, 1); slli(t0, t0, 11); or(a0, a0, t0);
            lw(t0, s0, OFFS(tf)); slli(t0, t0, 8); or(a0, a0, t0); lw(t0, s0, OFFS(iff)); slli(t0, t0, 9); or(a0, a0, t0); push_(a0); break;   /* DF ist hier 0 */
        case 0x9D:                               /* POPF; mit TF, DF oder wartendem Interrupt macht es der Interpreter */
            add(a5, t5, RX(SP)); lhu(a0, a5, 0); andi(t0, a0, 0x500); bail_wenn(BNE, t0, x0, d->ip, rest);
            li(t1, (u32)(uintptr_t)&irr); lw(t0, t1, 0); li(t1, (u32)(uintptr_t)&imr); lw(t1, t1, 0); xori(t1, t1, -1); and(t0, t0, t1); snez(t0, t0); slli(t0, t0, 9); and(t0, t0, a0); bail_wenn(BNE, t0, x0, d->ip, rest);
            addi(RX(SP), RX(SP), 2); zext16(RX(SP), RX(SP)); srli(t0, a0, 9); andi(t0, t0, 1); sw(t0, s0, OFFS(iff)); sw(x0, s0, OFFS(tf));
            if (L & FC) andi(CF, a0, 1); if (L & FA) andi(AF, a0, 16); if (L & FO) { srli(OF, a0, 11); andi(OF, OF, 1); slli(OF, OF, 15); }
            if (L & FZ) { srli(t0, a0, 1); andi(t0, t0, 2); ori(t0, t0, 1); srli(t1, a0, 7); andi(t1, t1, 1); sub(t1, x0, t1); slli(t1, t1, 8); or(t0, t0, t1); srli(t1, a0, 6); andi(t1, t1, 1); addi(t1, t1, -1); and(ZSP, t0, t1); }
            break;
        case 0xF3: li(a0, d->imm | (u32)(d->seg + 1) << 8); jal(t0, st_rep); bp_da = es_da = 0; memset(bp_v + i, 0, sizeof bp_v - (size_t)i); break;
        case 0xFA: sw(x0, s0, OFFS(iff)); break;
        case 0xFB:                               /* STI; wartet schon ein Interrupt, macht es der Interpreter */
            li(t1, (u32)(uintptr_t)&irr); lw(t0, t1, 0); li(t1, (u32)(uintptr_t)&imr); lw(t1, t1, 0); xori(t1, t1, -1); and(t0, t0, t1); bail_wenn(BNE, t0, x0, d->ip, rest);
            li(t0, 1); sw(t0, s0, OFFS(iff)); break;
        case 0xE4: li(a0, d->imm); jal(t0, st_ein40); bp_da = es_da = 0; memset(bp_v + i, 0, sizeof bp_v - (size_t)i); putb(0, a0); break;
        case 0xE6: getb(0, a0); jal(t0, st_aus43); bp_da = es_da = 0; memset(bp_v + i, 0, sizeof bp_v - (size_t)i); break;
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: mv(a0, RX(op & 7)); mv(RX(op & 7), RX(AX)); mv(RX(AX), a0); break;
        case 0x98: slli(t0, RX(AX), 24); srai(t0, t0, 8); srli(RX(AX), t0, 16); break;
        case 0x99: slli(t0, RX(AX), 16); srai(t0, t0, 31); srli(RX(DX), t0, 16); break;
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: mem_abs(d->imm, d->seg >= 0 ? d->seg : DS);
            if (op == 0xA0) { lbu(a0, mb, mo); putb(0, a0); } else if (op == 0xA1) ld16(RX(AX)); else if (op == 0xA2) sb(RX(AX), mb, mo); else st16(RX(AX)); break;
        case 0xA4: case 0xA5: case 0xAA: case 0xAB: case 0xAC: case 0xAD: {
            int laden = op != 0xAA && op != 0xAB, spei = op < 0xAC, st = 1 << wd;
            if (laden) { add(a5, RX(SI), segreg(d->seg >= 0 ? d->seg : DS, a4)); mb = a5; mo = 0; mpar = 2; if (wd) ld16(a0); else lbu(a0, a5, 0); addi(RX(SI), RX(SI), st); if (oben[i] >> SI & 1) zext16(RX(SI), RX(SI)); }
            if (spei) { int v = laden ? a0 : RX(AX); add(a5, RX(DI), a6); mb = a5; mo = 0; mpar = 2; if (wd) st16(v); else sb(v, a5, 0); addi(RX(DI), RX(DI), st); if (oben[i] >> DI & 1) zext16(RX(DI), RX(DI)); }
            else if (wd) mv(RX(AX), a0); else putb(0, a0);
            break; }
        case 0xA8: getb(0, a0); alu(4, 0, -1, a0, 0, d->imm, 1, L); break;
        case 0xA9: alu(4, 1, -1, RX(AX), 0, d->imm, 1, L); break;
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: if (!d->imm) { andi(RX(op & 3), RX(op & 3), op & 4 ? 255 : -256); break; } li(a0, d->imm); putb(op & 7, a0); break;
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: li(RX(op & 7), d->imm); break;
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: { int c = op < 0xD0 ? d->imm & 31 : 1, a = a0;
            if (op == 0xD1 && reg && (rg == 4 || rg == 5)) while (c < 15 && !L && i + 1 < n && !lbl[i+1] && in[i+1].op == op && in[i+1].m == d->m) { c++; i++; L = in[i].live; }
            if (wd) { if (reg) a = RX(rm); else { mem(d); ld16(a0); } schieb(rg, 1, a, a, c, L); if (!reg) st16(a0); }
            else { if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } schieb(rg, 0, a0, a0, c, L); if (reg) putb(rm, a0); else sb(a0, mb, mo); } break; }
        case 0xD2: case 0xD3: { int a = a0; if (wd) { if (reg) a = RX(rm); else { mem(d); ld16(a0); } } else if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); }
            andi(t1, RX(CX), 31);
            if (rg == 5) srl(t0, a, t1); else if (rg == 7) { if (wd) sext16(t0, a); else sext8(t0, a); sra(t0, t0, t1); } else sll(t0, a, t1);
            if (wd) { zext16(a, t0); if (!reg) st16(a0); } else { andi(a0, t0, 255); if (reg) putb(rm, a0); else sb(a0, mb, mo); } break; }
        case 0xC4: case 0xC5: mem(d); ld16o(a0, 0); ld16o(a1, 2); mv(RX(rg), a0); setseg(op == 0xC4 ? ES : DS, a1); break;
        case 0xC6: if (reg) { li(a0, d->imm); putb(rm, a0); } else { mem(d); int v = x0; if (d->imm) { li(a0, d->imm); v = a0; } sb(v, mb, mo); } break;
        case 0xC7: if (reg) li(RX(rm), d->imm); else { mem(d); li(a0, d->imm); st16(a0); } break;
        case 0xC8: push_(RX(BP)); mv(RX(BP), RX(SP)); if (d->imm) { li(t0, d->imm); sub(t0, RX(SP), t0); zext16(RX(SP), t0); } break;
        case 0xC9: mv(RX(SP), RX(BP)); pop_(RX(BP)); break;
        case 0xF5: xori(CF, CF, 1); break; case 0xF8: mv(CF, x0); break; case 0xF9: li(CF, 1); break;
        case 0xFC: break;
        case 0xFE: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } incdec(0, rg, a0, a0, L); if (reg) putb(rm, a0); else sb(a0, mb, mo); break;
        case 0xF6: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); }
            switch (rg) {
            case 0: case 1: alu(4, 0, -1, a0, 0, d->imm, 1, L); break;
            case 2: xori(a0, a0, 255); if (reg) putb(rm, a0); else sb(a0, mb, mo); break;
            case 3: alu(5, 0, a0, x0, a0, 0, 0, L & ~(FO | FA)); if (L & (FO | FA)) { xori(t1, a0, 0); if (L & FO) { andi(OF, t1, 128); xori(t2, t1, 128); seqz(t2, t2); slli(OF, t2, 15); } if (L & FA) { andi(AF, t1, 15); snez(AF, AF); slli(AF, AF, 4); } }
                if (reg) putb(rm, a0); else sb(a0, mb, mo); break;
            case 4: getb(0, a1); mul(RX(AX), a0, a1); if (L & (FC | FO)) { srli(t0, RX(AX), 8); snez(CF, t0); slli(OF, CF, 15); } break;
            case 5: getb(0, a1); sext8(a0, a0); sext8(a1, a1); mul(t0, a0, a1); zext16(RX(AX), t0); if (L & (FC | FO)) { sext8(t1, t0); xor(t1, t1, t0); snez(CF, t1); slli(OF, CF, 15); } break;
            case 6: srli(t0, RX(AX), 8); bail_wenn(BGEU, t0, a0, d->ip, rest); divu(t1, RX(AX), a0); remu(t2, RX(AX), a0); slli(t2, t2, 8); or(RX(AX), t1, t2); break;
            case 7: sext8(a0, a0); bail_wenn(BEQ, a0, x0, d->ip, rest); sext16(a1, RX(AX)); div_(t1, a1, a0); sext8(t0, t1); bail_wenn(BNE, t0, t1, d->ip, rest);
                rem_(t2, a1, a0); andi(t1, t1, 255); andi(t2, t2, 255); slli(t2, t2, 8); or(RX(AX), t1, t2); break;
            } break;
        case 0xF7: { int a = a0; if (reg) a = RX(rm); else { mem(d); ld16(a0); }
            switch (rg) {
            case 0: case 1: alu(4, 1, -1, a, 0, d->imm, 1, L); break;
            case 2: xori(t0, a, -1); zext16(a, t0); if (!reg) st16(a0); break;
            case 3: mv(a1, a); alu(5, 1, a, x0, a1, 0, 0, L); if (!reg) st16(a0); break;
            case 4: mul(t0, RX(AX), a); srli(RX(DX), t0, 16); zext16(RX(AX), t0); if (L & (FC | FO)) { snez(CF, RX(DX)); slli(OF, CF, 15); } break;
            case 5: sext16(a1, a); sext16(a2, RX(AX)); mul(t0, a1, a2); srli(RX(DX), t0, 16); zext16(RX(AX), t0); if (L & (FC | FO)) { sext16(t1, t0); xor(t1, t1, t0); snez(CF, t1); slli(OF, CF, 15); } break;
            case 6: mv(a1, a); bail_wenn(BGEU, RX(DX), a1, d->ip, rest); slli(t0, RX(DX), 16); or(t0, t0, RX(AX)); divu(t1, t0, a1); remu(RX(DX), t0, a1); mv(RX(AX), t1); break;
            case 7: sext16(a1, a); bail_wenn(BEQ, a1, x0, d->ip, rest); slli(t0, RX(DX), 16); or(t0, t0, RX(AX)); div_(t1, t0, a1); sext16(t2, t1); bail_wenn(BNE, t2, t1, d->ip, rest);
                rem_(t2, t0, a1); zext16(RX(DX), t2); zext16(RX(AX), t1); break;
            } break; }
        /* --- Blockenden --- */
        case 0xE8: li(a0, nip); push_(a0); ruf((s32)((nip + d->imm) & 0xffff), cs, nip); zu = 1; break;
        case 0xE9: case 0xEB: { u32 z = (nip + d->imm) & 0xffff; if (i + 1 < n && d->m) { sprung(bra(BEQ, x0, x0), i, n, zi[i], ip, nip, z, dir, bp_v); break; } if (i + 1 < n) break; if (z == ip) jal(x0, dir); else weiter(z); zu = 1; break; }
        case 0x9A: li(a0, cs); push_(a0); li(a0, nip); push_(a0); li(a0, d->imm2); setseg(CS, a0); ruf((s32)d->imm, d->imm2, nip); zu = 1; break;
        case 0xEA: li(a0, d->imm2); setseg(CS, a0); ziel_cs = d->imm2; ausstieg(d->imm, 0, 1); zu = 1; break;
        case 0xC2: case 0xC3: rk_platz(); lw(ra, t2, OFFS(rk)); pop_(a0); li(a2, cs << 16); or(a2, a2, a0); if (op == 0xC2) { li(t0, d->imm); add(RX(SP), RX(SP), t0); zext16(RX(SP), RX(SP)); } indirekt(a0, -2); zu = 1; break;
        case 0xCA: case 0xCB: rk_platz(); lw(ra, t2, OFFS(rk)); pop_(a0); pop_(a1); slli(a2, a1, 16); or(a2, a2, a0); if (op == 0xCA) { li(t0, d->imm); add(RX(SP), RX(SP), t0); zext16(RX(SP), RX(SP)); } setseg(CS, a1); indirekt(a0, -2); zu = 1; break;
        case 0xE2: addi(RX(CX), RX(CX), -1); zext16(RX(CX), RX(CX)); /* fallthrough */
        case 0xE3: { u32 *b = bra(op == 0xE2 ? BNE : BEQ, RX(CX), x0); zu = sprung(b, i, n, zi[i], ip, nip, (nip + d->imm) & 0xffff, dir, bp_v); break; }
        case 0xFF: if (rg == 6) { if (reg) { mv(a0, RX(rm)); } else { mem(d); ld16(a0); } push_(a0); break; }
            if (rg < 2) { int a = a0; if (reg) a = RX(rm); else { mem(d); ld16(a0); } incdec(1, rg, reg ? a : -1, a, L); if (!reg) st16(t0); break; }
            if (rg == 2 || rg == 4) { if (reg) mv(a0, RX(rm)); else { mem(d); ld16(a0); } if (rg == 2) { li(a2, cs << 16); or(a2, a2, a0); li(a1, nip); push_(a1); ruf(-1, 0, nip); } else indirekt(a0, -1); zu = 1; break; }
            mem(d); ld16o(a0, 0); ld16o(a1, 2); if (rg == 3) { li(a2, cs); push_(a2); li(a2, nip); push_(a2); setseg(CS, a1); slli(a2, a1, 16); or(a2, a2, a0); ruf(-1, 0, nip); zu = 1; break; } setseg(CS, a1); mv(a2, t0); indirekt(a0, a2); zu = 1; break;
        default: if (op >= 0x70 && op < 0x80) {
                u32 *b = d->m ? cmp_zweig(op & 15, d->m - 1, d->disp & 255, d->disp >> 8) : zweig(op & 15);
                zu = sprung(b, i, n, zi[i], ip, nip, (nip + d->imm) & 0xffff, dir, bp_v); break; }
        }
    }
    if (!zu) weiter((in[n-1].ip + in[n-1].len) & 0xffff);
    { int k = bail0; for (int i = bail0; i < nbail; i++) {      /* Ziele im Block sind jetzt bekannt */
        if (bail[i].art == 2) bail[i].wo = dir;
        if (bail[i].art == 3) { bail[i].wo = marke[bail[i].ip];
#ifndef JIT_GENAU         /* LEFT ist nur ein Zeitbudget: uebersprungene Befehle im Block zurueckzuzaehlen lohnt nicht */
            u32 v = *bail[i].p; *bail[i].p = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, (s32)((u8 *)bail[i].wo - (u8 *)bail[i].p)); continue;
#endif
        }
        bail[k++] = bail[i]; }
      nbail = k; }
    { In *e = &in[n-1]; int op = e->op; u32 z = (e->ip + e->len + e->imm) & 0xffff;       /* Rueckwaertssprung: Ziel ist ein Schleifenkopf */
      if (e->end && z <= e->ip && ((op >= 0x70 && op < 0x80) || op == 0xE2 || op == 0xEB || op == 0xE9) && !kopf[csb + z]) { kopf[csb + z] = 1; vormerken(dran, cs, z); } }
    tbl[lin] = ein ? (u32)(uintptr_t)ein : (u32)(uintptr_t)st_plain;        /* hintere Glieder: vorlaeufig, bis kette_ende() */
    glied[n_kette].lin = lin; glied[n_kette].aussen = aussen;
    return aussen;
}
/* --- Umordnen: Die CPU wartet zwei Takte, wenn ein Befehl ein eben geladenes oder multipliziertes Ergebnis braucht. Zwischen zwei
 * Spruengen oder Sprungzielen zieht ordnen() darum unabhaengige Befehle vor. Laeuft ueber den fertigen Code einer Kette: Alle Ziele
 * stehen dann in den Zweigen selbst. Ablegen und Laden tauschen nur, wenn beide denselben Zeiger mit getrennten Versaetzen nutzen. */
typedef struct { u8 q1, q2, z, lat, mem, zr; s16 von, bis; } Bf;
static int zerlege_rv(u32 i, Bf *b){                    /* 0 = Grenze: Spruenge, AUIPC, Daten, Unbekanntes */
    u32 op = i & 127, d = i >> 7 & 31, f3 = i >> 12 & 7, s = i >> 15 & 31, q = i >> 20 & 31; b->mem = b->lat = b->q2 = 0; b->q1 = (u8)s; b->z = (u8)d;
    switch (op) {
    case 0x37: b->q1 = 0; return 1;
    case 0x13: return 1;
    case 0x33: b->q2 = (u8)q; if (i >> 25 == 1) b->lat = 2; return 1;
    case 0x03: b->lat = 2; b->mem = 1; b->zr = (u8)s; b->von = (s16)((s32)i >> 20); b->bis = (s16)(b->von + (1 << (f3 & 3))); return 1;
    case 0x23: b->q2 = (u8)q; b->z = 0; b->mem = 2; b->zr = (u8)s; b->von = (s16)(((s32)i >> 25) * 32 + (s32)d); b->bis = (s16)(b->von + (1 << (f3 & 3))); return 1; }
    return 0; }
#define ORD_WEIT 12
static void ordne(u32 *a, const Bf *b, int n, int e1_, int e2_){       /* hoechstens 32 Befehle, gewaehlt unter den naechsten ORD_WEIT offenen; e1_, e2_: Register des Zweigs dahinter */
    static u32 vor[32], neu[32], liest[32]; static s8 letzter[32]; static u8 hoch[32], da_[32], q1[32], q2[32], ms[32], lst[33]; int nm = 0;      /* letzter: Nummer + 1 */
    for (int i = 0; i < n; i++) { const Bf *y = &b[i]; u32 bit = 1u << i, v = 0; int r = y->z, u = y->q1, x_ = y->q2; q1[i] = (u8)letzter[u]; q2[i] = (u8)letzter[x_]; hoch[i] = 0;
        if (q1[i]) v |= 1u << (q1[i] - 1); if (q2[i]) v |= 1u << (q2[i] - 1);
        if (y->mem) { for (int k = 0; k < nm; k++) { int j = ms[k]; const Bf *x = &b[j]; if ((x->mem | y->mem) & 2 && (x->zr != y->zr || letzter[x->zr] > j + 1 || (x->bis > y->von && y->bis > x->von))) v |= 1u << j; } ms[nm++] = (u8)i; }
        if (r) { v |= liest[r]; if (letzter[r]) v |= 1u << (letzter[r] - 1); }
        if (u) liest[u] |= bit; if (x_) liest[x_] |= bit; if (r) { letzter[r] = (s8)(i + 1); liest[r] = 0; } vor[i] = v & ~bit; }
    if (letzter[e1_]) hoch[letzter[e1_] - 1] = (u8)(1 + b[letzter[e1_] - 1].lat); if (letzter[e2_]) hoch[letzter[e2_] - 1] = (u8)(1 + b[letzter[e2_] - 1].lat);
    for (int i = n - 1; i > 0; i--) { int j = q1[i] - 1; if (j >= 0) { int h = hoch[i] + 1 + b[j].lat; if (h > hoch[j]) hoch[j] = (u8)h; } j = q2[i] - 1; if (j >= 0) { int h = hoch[i] + 1 + b[j].lat; if (h > hoch[j]) hoch[j] = (u8)h; } }
    memset(liest, 0, sizeof liest); memset(letzter, 0, sizeof letzter); memset(da_, 0, sizeof da_); for (int i = 0; i < n; i++) lst[i] = (u8)i;
    u32 rest_ = n == 32 ? ~0u : (1u << n) - 1; int takt = 0, rest = n;
    for (int k = 0; k < n; k++) { int best = -1, bz = 0, bs = 0, bh = 0, f = rest < ORD_WEIT ? rest : ORD_WEIT;
        for (int s = 0; s < f; s++) { int i = lst[s]; if (vor[i] & rest_) continue; int z = da_[b[i].q1], z2 = da_[b[i].q2]; if (z2 > z) z = z2; if (z < takt) z = takt; if (best < 0 || z < bz || (z == bz && hoch[i] > bh)) { best = i; bz = z; bs = s; bh = hoch[i]; } }
        rest_ &= ~(1u << best); neu[k] = a[best]; takt = bz + 1; if (b[best].z) da_[b[best].z] = (u8)(takt + b[best].lat); rest--; for (int s = bs; s < rest; s++) lst[s] = lst[s + 1]; }
    for (int i = 0; i < n; i++) a[i] = neu[i]; }
#define ORD_MAX 4096
static void ordnen(u32 *a, u32 *e){
    static u8 ziel[ORD_MAX + 1]; static Bf b[32]; int l = (int)(e - a); if (l > ORD_MAX) return; memset(ziel, 0, (size_t)l + 1);
    for (int i = 0; i < l; i++) { u32 v = a[i], op = v & 127; s32 o;
        if (op == 0x63) o = (s32)v >> 31 << 12 | (s32)((v >> 7 & 1) << 11 | (v >> 25 & 63) << 5 | (v >> 8 & 15) << 1);
        else if (op == 0x6F) { o = (s32)v >> 31 << 20 | (s32)((v >> 12 & 255) << 12 | (v >> 20 & 1) << 11 | (v >> 21 & 1023) << 1); if ((v >> 7 & 31) == t0) for (int k = 1; k <= 3 && i + k <= l; k++) ziel[i + k] = 1; }      /* dahinter koennen zwei Datenwoerter stehen */
        else continue;
        o = i + o / 4; if (o >= 0 && o < l) ziel[o] = 1; }
    for (int i = 0; i < n_fest; i++) { int o = (int)(ord_fest[i] - a); for (int k = -2; k <= 0; k++) if (o + k >= 0 && o + k < l) ziel[o + k] = 1; }
    for (int p = 0; p < l; ) { int n = 0, wartet = 0;
        for (; n < 32 && p + n < l && (!n || !ziel[p + n]) && zerlege_rv(a[p + n], &b[n]); n++) for (int d = 1; d <= 2 && d <= n; d++) { const Bf *x = &b[n - d]; if (x->z && x->lat >= d && (x->z == b[n].q1 || x->z == b[n].q2)) wartet = 1; }
        u32 v = p + n < l ? a[p + n] : 0; int zw = (v & 127) == 0x63, e1_ = zw ? v >> 15 & 31 : 0, e2_ = zw ? v >> 20 & 31 : 0;
        if (zw) for (int d = 1; d <= 2 && d <= n; d++) { const Bf *x = &b[n - d]; if (x->z && x->lat >= d && (x->z == e1_ || x->z == e2_)) wartet = 1; }
        if (wartet && n > 2) ordne(a + p, b, n, e1_, e2_); p += n ? n : 1; } }
static void kette_ende(u32 cs){
    lange_wege(); nlang = 0;
    if (ruf_p) {                             /* erster Durchlauf eines Rufs: Ziel uebersetzen lassen, danach springt ruf_p direkt */
        *ruf_p = jenc(ra, (s32)((u8 *)cp - (u8 *)ruf_p));
        if (noffen < ZIELE) { offen[noffen].p = (u32)(uintptr_t)ruf_p | 1; offen[noffen++].ziel = ruf_ziel; }
        jal(t0, st_patch_ruf); w(ruf_ziel & 0xffff); w((u32)(uintptr_t)ruf_p | 1); }
    ziel_cs = cs;                            /* ein ferner Sprung am Ende gilt nicht fuer die Seitenausstiege */
    for (int i = 0; i < nbail; i++) { int a = bail[i].art;
        fix(bail[i].p); if (a == 4) { jal(x0, st_rueck); continue; }
        if (a && bail[i].rest) addi(LEFT, LEFT, (int)bail[i].rest);
        if (!a) ausstieg(bail[i].ip, bail[i].rest, 0); else if (a == 1) ausstieg(bail[i].ip, 0, 1); else jal(x0, bail[i].wo); }
    for (int i = 1; i < n_kette; i++) { u32 *ein, *h = kopfteil(cs, &ein); h[0] = 0; ein[-2] = (u32)(uintptr_t)glied[i].aussen; jal(x0, glied[i].aussen); tbl[glied[i].lin] = (u32)(uintptr_t)ein; }
}
/* Uebersetzt den Block ab cs:ip und was unmittelbar folgt. Rueckgabe: Einstieg (nach CS-Pruefung) oder 0 = Interpreter. */
u32 jit_weit;
static u32 *uebersetzen(u32 cs, u32 ip){
    if (cp > code + CODE_WORDS - 8192) leeren();
    if (ist_division(cs * 16 + ip)) return division(cs, ip);
    int an = kette_an; u32 offen0 = noffen, lin = cs * 16 + ip; u8 k0 = kopf[lin]; u32 t0_ = tbl[lin];
    for (;;) {
        nbail = nlang = n_kette = n_fest = weit = 0; ruf_p = 0; ccs = ziel_cs = cs; kette_start = cp; naechst = -1;
        u32 *c = block(cs, ip); if (!c) { kette_an = an; return 0; }
        n_kette = 1;
        while (naechst >= 0) { u32 z = (u32)naechst; naechst = -1; ziel_cs = cs; if (!block(cs, z)) break; n_kette++; }
        kette_ende(cs);
        if (!weit) { ordnen(kette_start, cp); kette_an = an; return c; }
        jit_weit++; for (int i = 1; i < n_kette; i++) tbl[glied[i].lin] = 0;       /* zu lang fuer die Zweige: ohne Kette noch einmal */
        noffen = offen0; kopf[lin] = k0; tbl[lin] = t0_; if (!kette_an) { kette_an = an; tbl[lin] = (u32)(uintptr_t)st_plain; return 0; }
        kette_an = 0;
    }
}

/* Uebersetzung zu cs:ip oder 0. Bei fremdem CS auf derselben Adresse gilt sie nicht. */
static u32 *da(u32 cs, u32 ip){
    u32 e = tbl[cs * 16 + ip]; if (!e || e == (u32)(uintptr_t)st_plain) return 0;
    u32 *c = (u32 *)(uintptr_t)e; return c[-1] == cs ? (u32 *)(uintptr_t)c[-2] : 0;
}
__attribute__((unused)) static u32 *suche(u32 cs, u32 ip){
    if (tbl[cs * 16 + ip] == (u32)(uintptr_t)st_plain) return 0;
    u32 *c = da(cs, ip); if (c) return c;
    c = uebersetzen(cs, ip); code_gueltig(); return c;
}

/* fence.i raeumt auf dieser CPU den ganzen Befehls- UND Datencache. Deshalb wird gesammelt uebersetzt: Unbekanntes
 * laeuft zuerst im Interpreter; hier wird die Liste abgearbeitet (samt fest bekannter Sprungziele), alles verkettet
 * und dann genau einmal geleert. us = Zeitgrenze, 0 = ohne. Vor dem ersten Grafikbild gilt sie nur fuer die Vermutungen:
 * Dort stoert eine Pause niemanden, ein Rueckstand aber verfaelscht die Tempomessung des Spiels (siehe arbeit[]). */
static void abarbeiten(u32 us){
    u32 t0_ = plat_us(), leer = jit_leer; int neu = 0;
    while (ar_h[1] != ar_t[1] || ar_h[0] != ar_t[0]) {
        dran = ar_h[1] != ar_t[1];
        u32 a = arbeit[dran][ar_t[dran]++ & (ZIELE - 1)], cs = a >> 16, ip = a & 0xffff, lin = cs * 16 + ip;
        if (lin < 0x500 || lin >= 0xA0000 || ip > 0xFFE0 || tbl[lin] == (u32)(uintptr_t)st_plain || (kopf[lin] != 1 && da(cs, ip))) continue;
        if (!us && cp > code + CODE_WORDS * 3 / 4) break;
        u32 o = noffen; uebersetzen(cs, ip); neu = 1;
        if (jit_leer != leer) break;
        for (; o < noffen; o++) { u32 z = offen[o].ziel, zl = (z >> 16) * 16 + (z & 0xffff); if (!tbl[zl]) vormerken(0, z >> 16, z & 0xffff); }
        if (us && plat_us() - t0_ > us && (warm || ar_h[1] == ar_t[1])) break;
    }
    u32 n = noffen; noffen = 0;
    for (u32 i = 0; i < n; i++) { u32 *c = da(offen[i].ziel >> 16, offen[i].ziel & 0xffff);
        if (kopf[(offen[i].ziel >> 16) * 16 + (offen[i].ziel & 0xffff)] == 1) c = 0;    /* wird noch ersetzt */
        if (c) verketten(offen[i].p, c); else offen[noffen++] = offen[i]; }
    if (noffen > ZIELE / 2) noffen = 0;      /* was uebrig bleibt, verkettet jit_run beim ersten Durchlauf */
    if (neu || n != noffen) code_gueltig();
}
static u32 laenge(u32 cs, u32 ip){ In d; u32 n = 0, p = ip; while (n < MAXI) { dec(&d, cs * 16, p); if (d.bad) break; p = (p + d.len) & 0xffff; n++; if (d.end || (p ^ ip) >> RASTER) break; } return n; }

#ifdef JIT_PRUEF
static u32 kopie[0x2C000], nach[0x2C000]; static u16 zahl[0x110000];     /* 704 KB: Arbeitsspeicher und Bild */
u32 pruef_n, pruef_f, pruef_b, pruef_us, pruef_uhr; int pruef_steht; void hw_stand(int zurueck);
static void worte(u32 *d, const u32 *s, u32 n){ for (; n; n -= 8, d += 8, s += 8) { d[0]=s[0]; d[1]=s[1]; d[2]=s[2]; d[3]=s[3]; d[4]=s[4]; d[5]=s[5]; d[6]=s[6]; d[7]=s[7]; } }
static int anders(const u32 *a, const u32 *b, u32 n){ for (; n; n -= 4, a += 4, b += 4) if ((a[0]^b[0]) | (a[1]^b[1]) | (a[2]^b[2]) | (a[3]^b[3])) return 1; return 0; }
/* Fuehrt genau einen Block aus, und zwar den wirklich benutzten Code samt Verkettung: left = Blocklaenge, der naechste
 * Block kehrt sofort um. Beim 1., 4., 32. und 512. Mal rechnet der Interpreter nach; die Spieluhr steht solange. */
static void pruefe(u32 *c){
    u32 cs = cpu.s[CS], ip = cpu.ip, lin = cs * 16 + ip, n = len_[lin], live = live_[lin], k = zahl[lin]; Cpu vor = cpu; u32 *rw = (u32 *)(void *)ram;
    if (k < 600) zahl[lin] = (u16)++k;
    if ((k != 1 && k != 4 && k != 32 && k != 512) || live == 255) {
        cpu.left = (s32)n; ((void (*)(u32 *))st_enter)(c); u32 g = n - (u32)cpu.left; icount += g; cpu.left = vor.left - (s32)g; return; }
    u32 uhr = plat_us(); if (k == 1) pruef_b++;
    pruef_uhr = uhr; pruef_steht = 1; hw_stand(0);          /* sonst liest der zweite Durchgang einen anderen Zaehlerstand (Port 40h) */
    if (quer_n[lin] >= 8 && quer[lin] != quersumme(lin)) { static int g; if (g++ < 20) printf("VERALTET %04x:%04x\n", (unsigned)cs, (unsigned)ip); }
    worte(kopie, rw, 0x2C000);
    cpu.left = (s32)n; ((void (*)(u32 *))st_enter)(c); Cpu j = cpu; u32 getan = n - (u32)cpu.left;
    worte(nach, rw, 0x2C000); worte(rw, kopie, 0x2C000); cpu = vor; hw_stand(1);
    if (getan) cpu_run((s32)getan);
    Cpu q = cpu; u32 f1, f2; cpu = j; f1 = get_flags(); cpu = q; f2 = get_flags(); u32 mask = 0;
    live = live_at((u32)q.s[CS] * 16, q.ip, 2);      /* was der folgende Code noch lesen kann; der Schritt kann mehrere Bloecke umfassen */
    if (live & FC) mask |= 1; if (live & FZ) mask |= 0xC4; if (live & FO) mask |= 0x800; if (live & FA) mask |= 16;
    pruef_n++;
    if (memcmp(&q.r, &j.r, 16) || memcmp(q.s, j.s, 8) || memcmp(q.sb, j.sb, 16) || q.ip != j.ip || ((f1 ^ f2) & mask) || q.df != j.df || anders(nach, rw, 0x2C000)) {
        if (pruef_f++ < 25) { printf("ABWEICHUNG %04x:%04x n=%u ip %04x/%04x fl %04x/%04x live %x:", (unsigned)cs, (unsigned)ip, (unsigned)getan, (unsigned)j.ip, (unsigned)q.ip, (unsigned)f1, (unsigned)f2, (unsigned)live);
            for (int i = 0; i < 8; i++) if (j.r.w[i] != q.r.w[i]) printf(" r%d %04x/%04x", i, j.r.w[i], q.r.w[i]);
            for (u32 a = 0; a < 0x2C000; a++) if (nach[a] != rw[a]) { printf(" mem %05x %08x/%08x", (unsigned)a * 4, (unsigned)nach[a], (unsigned)rw[a]); break; }
            printf(" code"); for (int i = 0; i < 24; i++) printf(" %02x", ram[lin + i]); printf("\n"); }
    }
    cpu.left = vor.left - (s32)getan; pruef_steht = 0; pruef_us += plat_us() - uhr;
}
#endif

/* Laeuft etwa n Befehle. Bloecke werden nie zerteilt: Reicht der Rest nicht fuer einen, endet die Scheibe frueher -
 * sonst entstuenden an jedem Scheibenende neue, ueberlappende Bloecke. */
void jit_run(s32 n){
    s32 left = n; if (!cp) leeren(); if (!cpu.rk[0]) rk_leeren();      /* dos_boot() loescht cpu */
    jit_patch = 0;
#ifndef JIT_SOFORT
    static u32 zuletzt; int faellig = ar_h[0] != ar_t[0] || ar_h[1] != ar_t[1] || unverkettet > 32;
    if (vmode == 0x13 && !warm) { warm = 1; vormerken(1, cpu.s[CS], cpu.ip); abarbeiten(0); zuletzt = plat_us(); }
    else if (faellig && plat_us() - zuletzt > (warm ? 4000 : ar_h[1] != ar_t[1] ? WARTEN : VERMUTEN)) { unverkettet = 0; abarbeiten(1000); zuletzt = plat_us(); }
#endif
    while (left >= MAXI) {
        if (cpu.df) { cpu_run(1); left--; jit_patch = 0; if (cpu.halted || (cpu.iff && irq_deliverable())) break; continue; }
        u32 stelle = jit_patch; jit_patch = 0;
        u32 cs = cpu.s[CS], lin = cs * 16 + cpu.ip;
#ifdef JIT_SOFORT
        u32 leer = jit_leer, *c = suche(cs, cpu.ip); if (leer != jit_leer) stelle = 0;
#else
        u32 *c = da(cs, cpu.ip);
        if (!c && tbl[lin] != (u32)(uintptr_t)st_plain) {
            u32 k = kalt[lin];
            if (!k) kalt[lin] = (u8)(k = laenge(cs, cpu.ip));
            else if (!(k & 128) && vormerken(1, cs, cpu.ip)) kalt[lin] |= 128;
            if (k &= 127) { jit_kalt += k; cpu_run((s32)k); left -= (s32)k; continue; }
            tbl[lin] = (u32)(uintptr_t)st_plain;
        }
#endif
        if (!c) {
            jit_einzeln++;
            if (ram[lin] == 0xCD) {          /* INT mit eingebauter Behandlung (0F FF n, IRET): alle drei Schritte auf einmal */
                u32 k = ram[lin + 1], v = 0x100 + k * 8; if (k != 8 && ram[k * 4] + ram[k * 4 + 1] * 256u == v && ram[k * 4 + 2] + ram[k * 4 + 3] * 256u == 0xF000) {
                    icount += 3; left -= 3; cpu.left = left; cpu.ip = (cpu.ip + 2) & 0xffff; cpu_int((int)k); cpu.ip = v + 3; native_call((int)k);
                    if (cpu.ip == v + 3 && cpu.s[CS] == 0xF000 && !cpu.halted) { u32 b = cpu.sb[SS]; cpu.ip = rd16(b + rSP); set_seg(CS, rd16(b + (u16)(rSP + 2))); set_flags(rd16(b + (u16)(rSP + 4))); rSP += 6; }
                    if (cpu.halted || (cpu.iff && irq_deliverable())) break;
                    continue; } }
            cpu_run(1); left--;
            if (cpu.halted || (cpu.iff && irq_deliverable())) break;
            continue;
        }
#ifdef JIT_PRUEF
        if (plat_us() / 1000 >= PRUEF_AB) { cpu.left = left; pruefe(c); jit_patch = 0; if (cpu.left == left) { cpu_run(1); left--; } else left = cpu.left; if (cpu.halted || (cpu.iff && irq_deliverable())) break;
            continue; }
#endif
        /* Ein einzelnes Befehlswort: Ob der Befehlscache noch das alte hat, ist gleichgueltig, beide Wege sind richtig. */
        if (stelle && kopf[lin] != 1) { verketten(stelle, c); unverkettet++; }
        cpu.left = left; ((void (*)(u32 *))st_enter)(c);
        if (cpu.left == left && !jit_patch) { if (tbl[cpu.s[CS] * 16 + cpu.ip] != (u32)(uintptr_t)st_plain) { cpu_run(1); left--; if (cpu.halted || (cpu.iff && irq_deliverable())) break; } }
        else { icount += left - cpu.left; left = cpu.left; }
    }
}
#endif
