/* SPDX-License-Identifier: GPL-3.0-or-later */
/* jit.c - uebersetzt Real-Mode-x86 (80186) blockweise nach RV32IMC.
 *
 * Was der Uebersetzer nicht kennt (meiste E/A, INT, REP, BCD ...), fuehrt der Interpreter in cpu.c aus; beide teilen sich
 * den Zustand in `cpu`. Flags werden nur berechnet, wenn sie nachher noch jemand liest (Rueckwaertsanalyse im Block,
 * kurze Vorschau in die Nachfolger). Bloecke springen direkt ineinander; jeder Block zaehlt `left` herunter und
 * kehrt zurueck, wenn die Scheibe verbraucht ist.
 *
 * Annahmen (fuer Compiler-Code erfuellt, im Pruefbau -DJIT_PRUEF nachgemessen): kein selbstveraendernder Code,
 * SP und BP als Rahmenzeiger gerade, kein Segmentueberlauf bei [BP+disp], ES:[BX+disp] und in PUSH/POP-Folgen.
 *
 * Register: s10=&cpu s6=ram; AX..DI siehe rx_[] (immer 16 Bit nullerweitert); s0=zsp s11=left
 *           t3=cf t4=of t5=SS-Zeiger t6=af a6=ES-Zeiger a7=DS-Zeiger; s2=SS:BP; im Block ra=ES:BX; frei: t0-t2, a0-a2, a4, a5
 */
#ifdef __riscv
#include "pc.h"
#include "jit.h"
#include <string.h>
#include <stddef.h>
#if defined JIT_PRUEF || defined KURZ_PRUEF
#include <stdio.h>
#endif
#ifdef JIT_PRUEF
#define JIT_GENAU                            /* LEFT zaehlt jeden Befehl, sonst laesst sich nichts vergleichen */
#ifndef PRUEF_AB                             /* ab dieser Laufzeit in ms pruefen */
#define PRUEF_AB 0
#endif
#endif

#define CODE_WORDS (240 * 1024)              /* unter 1 MB: alle JAL reichen ueberallhin */
#ifndef RASTER
#define RASTER 8                              /* Bloecke ausserhalb von Schleifen enden an 2^RASTER Byte */
#endif
#define MAXI 80                              /* Befehle je Block; ausserhalb von Schleifen hoechstens 2^RASTER Byte */
/* Auf Verdacht Uebersetztes liegt fuer sich, vor dem uebrigen Code: Sonst laege es zwischen dem, was in jedem Bild laeuft, und der Befehlscache
 * (32 KB) traefe seltener. Solche vorlaeufigen Stuecke sind nur untereinander verkettet. Kommt jit_run() an eines, lief es wirklich: Dann
 * steht es wie Unbekanntes in arbeit[1] und wird in der naechsten Pause neben dem uebrigen Code endgueltig uebersetzt. */
#define VORL_WORDS (240 * 1024)
static u32 puffer[VORL_WORDS + CODE_WORDS] __attribute__((aligned(64)));
#define code (puffer + VORL_WORDS)
static u32 *cp, *vor_cp; static int vor_an;  /* vor_an: gerade entsteht ein vorlaeufiges Stueck */

static u32 tbl[0x110000], vtbl[0x110000];    /* lineare Adresse -> Code; 0 = unbekannt. vtbl: vorlaeufiger; uebersetzter Code selbst kennt nur tbl[] */
#define TB (vor_an ? vtbl : tbl)
static u32 *st_patch, *st_patch_ruf, *st_nopatch, *st_plain, *st_enter, *st_rueck, *st_rep;
u32 jit_flott, jit_zeiger, jit_spuren, jit_stufen, jit_patch, jit_bloecke, jit_einzeln, jit_leer, jit_fence, jit_kalt;
static u32 unverkettet;                      /* Verkettungen seit der letzten Cacheleerung */
static void code_gueltig(void){ jit_fence++; __asm__ volatile("fence\n.word 0x0000100f"); }   /* fence.i */
static u32 blk_n;                            /* x86-Befehle im zuletzt uebersetzten Block (Pruefbau) */
static u32 blk_live;
static u8 vkopf[0x110000];                   /* dasselbe fuer vorlaeufige Stuecke: Sie duerfen die endgueltigen nicht anders ausfallen lassen */
#define KO (vor_an ? vkopf : kopf)
static u8 kopf[0x110000];                    /* Schleifenkopf: 1 = als ganze Schleife neu zu uebersetzen, 2 = erledigt */
static int warm;                             /* Vorab-Uebersetzung erledigt */

enum { x0, ra, sp, gp, tp, t0, t1, t2, s0, s1, a0, a1, a2, a3, a4, a5, a6, a7, s2, s3, s4, s5, s6, s7, s8_, s9, s10, s11, t3, t4, t5, t6 };
static const u8 rx_[8] = {a3, s3, s4, s5, s1, s7, s8_, s9};      /* AX, SP und ZSP liegen in x8 bis x15: Das erlaubt die meisten Kurzbefehle */
#define RX(i) (rx_[i])
#define ZSP s0
#define PCPU s10                             /* Zeiger auf cpu, ram und SS:BP */
#define PRAM s6
#define RAHM s2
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
#define mulh(d,a,b) R(1,1,d,a,b,0x33)
#define div_(d,a,b) R(1,4,d,a,b,0x33)
#define divu(d,a,b) R(1,5,d,a,b,0x33)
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
#define lh(d,a,i) I(1,d,a,i,3)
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
static s32 sprungweite(u32 v);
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
#ifndef TIEF
#define TIEF 4                               /* so viele Verzweigungen weit */
#endif
static u32 live_at(u32 csb, u32 ip, int tief){
    u32 offen = FALL, use = 0; In d;
    for (int i = 0; i < 24 && offen; i++) {
        dec(&d, csb, ip); if (d.bad) return use | offen;
        use |= d.fuse & offen;
        int op = d.op, cl = op == 0xD2 || op == 0xD3;
        if (cl) return use | offen;
        offen &= ~d.fdef; ip = (ip + d.len) & 0xffff;
        if (op == 0xEB || op == 0xE9) { ip = (ip + d.imm) & 0xffff; continue; }
        if (op == 0xE8 && tief) { ip = (ip + d.imm) & 0xffff; continue; }
        if ((op == 0x9A || op == 0xEA) && tief) { csb = d.imm2 * 16u; ip = d.imm; continue; }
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
#ifndef KALT_VIEL
#define KALT_VIEL 600                        /* So viele Befehle duerfen im Spiel einzeln laufen, bevor mitten im Bild uebersetzt wird; sonst wartet es auf die naechste Pause */
#endif
#ifndef NEBENHER
#define NEBENHER 200000                      /* us: gibt es keine Pausen, wird so oft mitten im Bild 1 ms lang uebersetzt, was nur vorlaeufig da ist */
#endif
#define SPAETESTENS 400000                   /* us: ebenso, dann auch Vermutungen */
#define PAUSENLOS 1000000                    /* us: so lange nach der letzten Pause wartet alles auf die naechste, ausser es laeuft viel einzeln (KALT_VIEL) */
#define ZIELE 4096                           /* Zweierpotenz */
static struct { u32 p, ziel; } offen[ZIELE]; static u32 noffen;       /* Ausstiege, die noch niemand verkettet hat */
/* cs<<16|ip: noch zu uebersetzen. [1] = lief wirklich schon und hat Vorrang; [0] = nur ein bekanntes Sprungziel. Ohne den
 * Vorrang steht eine gerade laufende Schleife hinter Hunderten von Vermutungen an - und das Spiel misst mit so einer
 * Schleife gleich beim Start 55 ms lang das Rechentempo und waehlt danach die Groesse des Sichtfensters. */
static u32 arbeit[2][ZIELE], ar_h[2], ar_t[2]; static int dran;
/* Wohin Rufe fuehren und wo es hinter ihnen weitergeht: Das wird nur in Pausen uebersetzt (jit_pause), damit es fertig ist, bevor das
 * Spiel es zum ersten Mal braucht. Jede Stelle kommt hoechstens einmal in die Liste. */
static u32 ferne[ZIELE], fe_h, fe_t; static u8 fe_war[0xA0000 / 8];
static u32 verdacht[ZIELE], ve_h, ve_t; static u8 ve_war[0xA0000 / 8];      /* dasselbe fuer vorlaeufige Stuecke: Sprungtabellen, Zeiger und alles, was von dort aus erreichbar ist */
static u8 kalt[0x110000];                    /* 0 unbekannt, sonst Blocklaenge; Bit 7: steht in arbeit[1] */
static u32 ziel_cs;                          /* CS nach dem Block */
#define VW 0x8000                            /* Kennzeichen im Datenwort (obere Haelfte): Der x86-Sprung fuehrt vorwaerts, s. verketten() */
static void ausstieg(u32 ip, u32 rest, int verkettbar){      /* verkettbar: 1 ja, 3 ja und vorwaerts */
    if (verkettbar) rest = verkettbar & 2 ? VW : 0;
    if (verkettbar && noffen < ZIELE) { offen[noffen].p = (u32)(uintptr_t)cp; offen[noffen++].ziel = ziel_cs << 16 | ip; }
    jal(t0, verkettbar ? st_patch : st_nopatch); w(ip | rest << 16); }
static struct { u32 *p, *wo; u32 ip, rest; int art, vw; } bail[4 * MAXI + 16]; static int nbail;   /* art 1: verkettbarer Seitenausstieg, 2: Schleifenkopf, 3: Sprung im Block */
/* Der Prozessor sagt Ruecksprunge nur voraus, wenn Ruf und Ruecksprung als Paar ueber x1 laufen. Jeder Ruf legt deshalb zu
 * seinem SP die Codestelle ab, an der es danach weitergeht; der Ruecksprung holt sie sich und springt per x1 dorthin. Dort wird
 * CS:IP (a2) geprueft: Stimmt es nicht (Unterbrechung, fremder Stapel, veralteter Eintrag), geht es ueber tbl[]. */
#define RK_WEG 12
/* Stapelzeiger: PUSH, POP und ADD/SUB SP,n merken sich nur den Versatz sp_off; nachgefuehrt wird SP erst, wenn ihn jemand braucht
 * (sp_fest: vor Spruengen, Ausstiegen, Sprungzielen und Befehlen, die SP lesen). Solange seit sp_cp niemand a5, t5 oder SP
 * beschrieben hat, zeigt a5 noch auf SS:SP. */
static int sp_off; static u32 *sp_cp;
static void sp_fest(void){ if (sp_off) { addi(RX(SP), RX(SP), sp_off); sp_off = 0; } sp_cp = 0; }
/* Auf 16 Bit gekuerzt wird SP erst, wenn ein Befehl den Wert selbst liest; Adressen und Ausstiege brauchen das nicht. Ueberlaufen kann SP nur am
 * Ende des Stapelsegments, und PUSH und POP rechnen dort ohnehin nicht um: Ungekuerzt fuehrt wenigstens der Rueckweg an dieselbe Stelle. */
static void sp_rund(void){ sp_fest(); zext16(RX(SP), RX(SP)); }
static void sp_basis(void){
    if (sp_off < -1900 || sp_off > 1900) sp_fest();
    for (u32 *p = sp_cp; p && p < cp; p++) { u32 op = *p & 127, z = *p >> 7 & 31; if (op == 0x6F || op == 0x67) sp_cp = 0; else if (op != 0x23 && op != 0x63 && (z == a5 || z == t5 || z == RX(SP))) sp_cp = 0; if (!sp_cp) break; }
    if (!sp_cp) { add(a5, t5, RX(SP)); sp_cp = cp; } }
static void rk_platz(void){ if (sp_off) { addi(t2, RX(SP), sp_off); slli(t2, t2, 1); } else slli(t2, RX(SP), 1); andi(t2, t2, 0x3FC); add(t2, t2, PCPU); }
static u32 *ruf_p, ruf_ziel;                 /* offener Ruf des Blocks, seine Erstverkettung steht hinter dem Block */
static void rk_ablegen(void){ rk_platz(); w((u32)a0 << 7 | 0x17); sw(a0, t2, OFFS(rk)); }      /* danach folgt genau ein Wort bis zur Rueckkehrstelle */
static void bail_wenn(int c, int a, int b, u32 ip, u32 rest){ sp_fest(); bail[nbail].p = bra(c, a, b); bail[nbail].ip = ip; bail[nbail].art = 0; bail[nbail++].rest = rest; }
static struct { u32 *p, *zur; u8 art, r, b, r2; s16 o, o2; } lang[8 * MAXI]; static int nlang, lang_zu;      /* lang_zu: hier springt jemand herein, nicht mit der vorigen Pruefung zusammenlegen */

/* --- Speicheroperand: a5 + mo --- */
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
    if (rm == 6 && d->seg < 0) { s32 s = (s16)d->disp; mb = RAHM; mpar = d->disp & 1; mo = 0;
        if (s >= -2040 && s < 2040) mo = s; else { li(a4, (u32)s); add(a5, RAHM, a4); mb = a5; } return; }
    if (rm == 7 && d->seg == ES) { s32 s = (s16)d->disp;       /* Feld hinter einem Far-Zeiger: laeuft wie [BP+n] nicht ueber das Segmentende */
        if (s >= -2040 && s < 2040) { if (!es_da) { add(ra, a6, RX(BX)); es_da = 1; } mb = ra; mo = s; mpar = 2; return; } }
    int r = offset(d, a5); add(a5, r, segreg(seg, a4)); mb = a5; mo = 0; mpar = 2;
}
/* Zuletzt geladenes oder abgelegtes Wort des Rahmens: [BP+fw_o] steht seit fw_cp in fw_r; fw_art 0: oben Reste, 1: sauber, 2: vorzeichenrichtig.
 * Ablagen ueber einen anderen Zeiger koennten dieselbe Stelle treffen und beenden das. */
static u32 *fw_cp; static int fw_r, fw_o, fw_art;
static void fw_neu(int r, int art){ if (mb == RAHM && mpar == 0) { fw_cp = cp; fw_r = r; fw_o = mo; fw_art = art; } }
static int fw_da(void){                      /* Register mit dem Wort an a5 + mo oder -1 */
    if (!fw_cp || mb != RAHM || mpar || mo != fw_o || fw_r == x0) return -1;
    for (const u32 *p = fw_cp; p < cp; p++) { u32 v = *p, op = v & 127; if (op == 0x6F || op == 0x67) return -1; if (op == 0x63) continue;
        if (op != 0x23) { if ((int)(v >> 7 & 31) == fw_r || (v >> 7 & 31) == RAHM) return -1; continue; }
        s32 o = ((s32)v >> 25) * 32 + (s32)(v >> 7 & 31); if ((v >> 15 & 31) != RAHM || (o < fw_o + 2 && fw_o < o + (1 << (v >> 12 & 3)))) return -1; }
    return fw_r; }
static void ld16o(int r, int o){
    if (mpar == 0) { lhu(r, mb, mo + o); if (!o) fw_neu(r, 1); }
    else if (mpar == 1) { lbu(a4, mb, mo + o + 1); lbu(r, mb, mo + o); slli(a4, a4, 8); or(r, r, a4); }
    else if (nlang && !lang_zu && lang[nlang-1].zur == cp && !lang[nlang-1].art && !lang[nlang-1].r2 && lang[nlang-1].b == mb && !((lang[nlang-1].o ^ (mo + o)) & 1)) {      /* gleich noch ein Wort ueber denselben Zeiger: eine Pruefung fuer beide */
        lhu(r, mb, mo + o); lang[nlang-1].zur = cp; lang[nlang-1].r2 = r; lang[nlang-1].o2 = mo + o; }
    else { lang[nlang].r2 = 0; lang_zu = 0; andi(a4, mb, 1); lang[nlang].p = bra(mo & 1 ? BEQ : BNE, a4, x0); lhu(r, mb, mo + o); lang[nlang].zur = cp; lang[nlang].art = 0; lang[nlang].r = r; lang[nlang].b = mb; lang[nlang++].o = mo + o; }
}
static void ld16(int r){ ld16o(r, 0); }
static void st16(int r){
    if (mpar == 0) { sh(r, mb, mo); fw_neu(r, 0); }
    else if (mpar == 1) { sb(r, mb, mo); srli(a4, r, 8); sb(a4, mb, mo + 1); }
    else if (nlang && !lang_zu && lang[nlang-1].zur == cp && lang[nlang-1].art && !lang[nlang-1].r2 && lang[nlang-1].b == mb && !((lang[nlang-1].o ^ mo) & 1)) {
        sh(r, mb, mo); lang[nlang-1].zur = cp; lang[nlang-1].r2 = r; lang[nlang-1].o2 = mo; }
    else { lang[nlang].r2 = 0; lang_zu = 0; andi(a4, mb, 1); lang[nlang].p = bra(mo & 1 ? BEQ : BNE, a4, x0); sh(r, mb, mo); lang[nlang].zur = cp; lang[nlang].art = 1; lang[nlang].r = r; lang[nlang].b = mb; lang[nlang++].o = mo; }
}
static u32 *lw_a, *lw_e;                     /* dort stehen die langen Wege der Kette */
static void lange_wege(void){ lw_a = cp;
    for (int i = 0; i < nlang; i++) { int r = lang[i].r, b = lang[i].b, o = lang[i].o; fix(lang[i].p);
        if (lang[i].art) { sb(r, b, o); srli(a4, r, 8); sb(a4, b, o + 1); if (lang[i].r2) { r = lang[i].r2; o = lang[i].o2; sb(r, b, o); srli(a4, r, 8); sb(a4, b, o + 1); } }
        else { lbu(a4, b, o + 1); lbu(r, b, o); slli(a4, a4, 8); or(r, r, a4); if (lang[i].r2) { r = lang[i].r2; o = lang[i].o2; lbu(a4, b, o + 1); lbu(r, b, o); slli(a4, a4, 8); or(r, r, a4); } }
        jal(x0, lang[i].zur); }
    lw_e = cp;
}
/* Byteregister */
static int getb(int i, int t){ int r = RX(i & 3); if (i < 4) andi(t, r, 255); else srli(t, r, 8); return t; }
static void putb(int i, int v){   /* v: 0..255 nullerweitert, wird ggf. zerstoert (nicht t0) */
    int r = RX(i & 3); if (i < 4) { andi(r, r, -256); or(r, r, v); } else { andi(r, r, 255); slli(t0, v, 8); or(r, r, t0); } }
static void push_(int r){ sp_basis(); sp_off -= 2; sh(r, a5, sp_off); }
static void pop_(int r){ sp_basis(); lhu(r, a5, sp_off); sp_off += 2; }
/* Kommt der Befehl ohne den Wert von SP aus? Im Zweifel nicht. */
static int sp_egal(const In *d){
    int op = d->op, rg = RG(d), rm = MO(d) == 3 && RMM(d) == SP;
    if (op < 0x40) return (op & 7) < 6 ? (op & 7) >= 4 || !(op & 1) || (rg != SP && !rm) : op != 0x17;
    if (op < 0x60 || (op >= 0x90 && op < 0x98) || (op >= 0xB8 && op < 0xC0)) return (op & 7) != SP;
    switch (op) {
    case 0x69: case 0x6B: case 0x85: case 0x87: case 0x89: case 0x8B: return rg != SP && !rm;
    case 0x81: case 0x83: case 0x8C: case 0xC1: case 0xC7: case 0xD1: case 0xD3: case 0xF7: return !rm;
    case 0x8D: case 0xC4: case 0xC5: return rg != SP;
    case 0xFF: return !rm && (rg < 2 || rg == 6);
    case 0x68: case 0x6A: case 0x80: case 0x82: case 0x84: case 0x86: case 0x88: case 0x8A: case 0x98: case 0x99: case 0x9C: case 0xC0: case 0xC6: case 0xD0: case 0xD2: case 0xF6: case 0xFE:
    case 0xF5: case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: return 1; }
    return op >= 0xA0 && op < 0xB8; }
/* ES und DS stehen, solange uebersetzter Code laeuft, nur als Zeiger in a6 und a7; raus und die C-Aufrufe tragen sie in cpu nach */
static void getseg(int d, int s){ if (s == ES || s == DS) { sub(d, s == ES ? a6 : a7, PRAM); srli(d, d, 4); } else lhu(d, PCPU, OFFS(s) + s * 2); }
static void seg_ablegen(void){ sub(t0, a6, PRAM); sw(t0, PCPU, OFFS(sb) + ES * 4); srli(t0, t0, 4); sh(t0, PCPU, OFFS(s) + ES * 2); sub(t0, a7, PRAM); sw(t0, PCPU, OFFS(sb) + DS * 4); srli(t0, t0, 4); sh(t0, PCPU, OFFS(s) + DS * 2); }
static void seg_laden(void){ lw(a6, PCPU, OFFS(sb)); add(a6, a6, PRAM); lw(a7, PCPU, OFFS(sb) + DS * 4); add(a7, a7, PRAM); lw(t5, PCPU, OFFS(sb) + SS * 4); add(t5, t5, PRAM); add(RAHM, t5, RX(BP)); }
static void setseg(int s, int r){   /* r unveraendert */
    if (s == CS || s == SS) sh(r, PCPU, OFFS(s) + s * 2);
    slli(t0, r, 4); if (s == CS || s == SS) sw(t0, PCPU, OFFS(sb) + s * 4);
    if (s != CS) add(s == ES ? a6 : s == DS ? a7 : t5, t0, PRAM);
}

/* --- Rechenwerk: a (Register, nullerweitert) op b -> d (oder d<0). Zwischenergebnis t0. --- */
static u32 *af0;         /* seit hier ist AF als 0 bekannt, solange niemand es beschreibt */
static void af_null(void){ mv(AF, x0); af0 = cp; }
/* Hat seit p nichts das Register z beschrieben? Aufrufe zaehlen als Ja; an Sprungzielen setzt der Block p selbst auf 0 */
static int seitdem(const u32 *p, int z){ if (!p) return 0; for (; p < cp; p++) { u32 op = *p & 127; if (op == 0x6F || op == 0x67 || (op != 0x23 && op != 0x63 && (int)(*p >> 7 & 31) == z)) return 0; } return 1; }
static int af_weg(void){ return seitdem(af0, AF); }
static u32 *sf0;                             /* seit hier ist ZSP als nicht negativ bekannt */
static int sf_weg(void){ return seitdem(sf0, ZSP); }
static int d_roh;      /* Zielregister darf oben Reste behalten, s. oben_noetig() */
static void alu(int o, int wd, int d, int a, int b, u32 imm, int isimm, u32 L){
    int roh = d_roh; d_roh = 0;
    int top = wd ? 16 : 8; s32 si = (s32)imm;
    if (o == 1 || o == 4 || o == 6) {
        if (isimm && si >= 0 && si < 2048) { if (o == 1) ori(t0, a, si); else if (o == 4) andi(t0, a, si); else xori(t0, a, si); }
        else { if (isimm) { li(t1, imm); b = t1; } if (o == 1) or(t0, a, b); else if (o == 4) and(t0, a, b); else xor(t0, a, b); }
        if (L & FC) mv(CF, x0);
        if (L & FO) mv(OF, x0);
        if (L & FA) af_null();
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
    if (r == 5) {                            /* a ist oben sauber, das Ergebnis also auch, und nie negativ */
        if (L & FO) { if (wd) mv(OF, a); else slli(OF, a, 8); } if (L & FC) { srli(CF, a, n - 1); andi(CF, CF, 1); }
        srli(d, a, n); if (L & FA) af_null(); if (L & FZ) { mv(ZSP, d); sf0 = cp; } return; }
    if ((r == 4 || r == 6) && wd && !L) { slli(d, a, 16 + n); srli(d, d, 16); return; }
    switch (r) {
    case 4: case 6: slli(t0, a, n); if (L & FC) { srli(CF, t0, bits); andi(CF, CF, 1); }
        if (L & FO) { srli(OF, t0, 1); xor(OF, OF, t0); if (!wd) slli(OF, OF, 8); } break;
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
    if (r >= 4) { if (L & FA) af_null(); if (L & FZ) { if (wd) sext16(ZSP, t0); else sext8(ZSP, t0); } }
    if (wd) zext16(d, t0); else andi(d, t0, 255);
}
static void indirekt(int rip, int rcsb){   /* rip = neues IP (Register, 16 Bit), rcsb = Register mit CS-Basis oder -1 = Block-CS */
    if (rcsb == -2) { I(0, x0, ra, RK_WEG, 0x67); return; }      /* Ruecksprung: a2 = CS:IP, ra = Rueckkehrstelle */
    sw(rip, PCPU, OFFS(ip));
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
    if (wd == 2 && c >= 12) return c < 14 ? bra(n ? BGE : BLT, a, b) : bra(n ? BLT : BGE, b, a);      /* beide schon vorzeichenrichtig oder 16 Bit nach oben geschoben */
    switch (c >> 1) {
    case 1: return bra(n ? BGEU : BLTU, a, b);
    case 2: return bra(n ? BNE : BEQ, a, b);
    case 3: return bra(n ? BLTU : BGEU, b, a);
    case 6: slli(t0, a, s); if (b == x0) return bra(n ? BGE : BLT, t0, x0); slli(t2, b, s); return bra(n ? BGE : BLT, t0, t2);
    case 7: slli(t0, a, s); if (b == x0) return bra(n ? BLT : BGE, x0, t0); slli(t2, b, s); return bra(n ? BLT : BGE, t2, t0);
    }
    return 0;
}

static u8 pf_tab[256];
static u32 *st_ein40[3], *st_aus43;
static u32 zg_ein(u32 port){ return io_in(port, 0) & 255; }
static void zg_aus(u32 v){ io_out(0x43, v & 255, 0); }
/* Aufruf einer der beiden Funktionen mit a0; sie fassen cpu nicht an, also genuegt es, die fluechtigen Register zu sichern */
static u32 *rufcode(u32 fn){
    static const u8 k[8] = {t0, CF, OF, AF, RX(AX), a6, a7, t5};
    u32 *e = cp; addi(sp, sp, -32); for (int i = 0; i < 8; i++) sw(k[i], sp, i * 4);
    li(t1, fn); I(0, ra, t1, 0, 0x67);
    for (int i = 0; i < 8; i++) lw(k[i], sp, i * 4); addi(sp, sp, 32); jr(t0); return e;
}
/* IN AL,40h..42h: Der festgehaltene Zaehlerstand (erst das untere, dann das obere Byte) kommt ohne C-Aufruf aus */
static void zg_lesen(void){
    u32 *lang_ = rufcode((u32)(uintptr_t)zg_ein);
    for (int i = 0; i < 3; i++) { st_ein40[i] = cp; li(t1, (u32)(uintptr_t)&pit[i]); lw(a0, t1, offsetof(Pit, latched)); u32 *b = bra(BEQ, a0, x0); lw(a0, t1, offsetof(Pit, rw)); addi(a0, a0, -3); u32 *c = bra(BNE, a0, x0);
        lw(t2, t1, offsetof(Pit, hi)); lw(a0, t1, offsetof(Pit, latch)); xori(t2, t2, 1); sw(t2, t1, offsetof(Pit, hi)); u32 *u = bra(BNE, t2, x0); sw(x0, t1, offsetof(Pit, latched)); srli(a0, a0, 8);
        fix(u); andi(a0, a0, 255); jr(t0); fix(b); fix(c); li(a0, 0x40 + (u32)i); jal(x0, lang_); }
}
static void rk_leeren(void){ for (int i = 0; i < 256; i++) cpu.rk[i] = (u32)(uintptr_t)st_rueck - RK_WEG; }
static u32 *kalt_cp;                         /* Was selten laeuft, liegt am oberen Ende von code[] und waechst nach unten, damit der heisse Code im Befehlscache dichter liegt */
#define CODE_FREI ((u32)(kalt_cp - cp))
static void grundcode(void){
    vor_cp = puffer; cp = code; kalt_cp = code + CODE_WORDS; for (int i = 0; i < 256; i++) pf_tab[i] = (u8)(2 | (__builtin_parity((unsigned)i) ? 0 : 4));
    /* Einstieg: a0 = Ziel. Sichert PCPU-s11, laedt den Zustand. */
    st_enter = cp; addi(sp, sp, -64); sw(ra, sp, 60);
    static const u8 sr[12] = {s0,s1,s2,s3,s4,s5,s6,s7,s8_,s9,s10,s11};
    for (int i = 0; i < 12; i++) sw(sr[i], sp, i * 4);
    li(PCPU, (u32)(uintptr_t)&cpu); li(PRAM, (u32)(uintptr_t)ram);
    for (int i = 0; i < 8; i++) lhu(RX(i), PCPU, OFFS(r) + i * 2);
    lw(ZSP, PCPU, OFFS(zsp)); lw(CF, PCPU, OFFS(cf)); lw(OF, PCPU, OFFS(of)); lw(AF, PCPU, OFFS(af)); lw(LEFT, PCPU, OFFS(left));
    seg_laden();
    jr(a0);
    /* Ausstieg; t2 = Stelle zum Verketten oder 0 */
    u32 *raus = cp;
    li(t1, (u32)(uintptr_t)&jit_patch); sw(t2, t1, 0); seg_ablegen();
    for (int i = 0; i < 8; i++) sh(RX(i), PCPU, OFFS(r) + i * 2);
    sw(ZSP, PCPU, OFFS(zsp)); sw(CF, PCPU, OFFS(cf)); sw(OF, PCPU, OFFS(of)); sw(AF, PCPU, OFFS(af)); sw(LEFT, PCPU, OFFS(left));
    for (int i = 0; i < 12; i++) lw(sr[i], sp, i * 4);
    lw(ra, sp, 60); addi(sp, sp, 64); jr(ra);
    st_patch = cp; addi(t2, t0, -4); lhu(t1, t0, 0); sw(t1, PCPU, OFFS(ip)); jal(x0, raus);
    st_nopatch = cp; mv(t2, x0); lhu(t1, t0, 0); sw(t1, PCPU, OFFS(ip)); lhu(t1, t0, 2); add(LEFT, LEFT, t1); jal(x0, raus);
    st_plain = cp; mv(t2, x0); jal(x0, raus);
    /* Sprung nach CS:IP in a2 (CS ist schon gesetzt) */
    st_rueck = cp; zext16(t1, a2); sw(t1, PCPU, OFFS(ip)); srli(t2, a2, 16); slli(t2, t2, 4); add(t1, t1, t2); slli(t1, t1, 2); li(t0, (u32)(uintptr_t)tbl); add(t0, t0, t1);
    lw(t1, t0, 0); { u32 *p = bra(BEQ, t1, x0); jr(t1); fix(p); jal(x0, st_plain); }
    rk_leeren();
    st_patch_ruf = cp; lhu(t1, t0, 0); lw(t2, t0, 4); sw(t1, PCPU, OFFS(ip)); jal(x0, raus);
    st_rep = cp; addi(sp, sp, -16); sw(t0, sp, 0); sw(CF, sp, 4); sw(OF, sp, 8); sw(AF, sp, 12); seg_ablegen();
    { static const u8 r[4] = {SI, DI, CX, AX}; for (int i = 0; i < 4; i++) sh(RX(r[i]), PCPU, OFFS(r) + r[i] * 2); li(t1, (u32)(uintptr_t)rep_op); I(0, ra, t1, 0, 0x67); for (int i = 0; i < 4; i++) lhu(RX(r[i]), PCPU, OFFS(r) + r[i] * 2); }
    sub(LEFT, LEFT, a0); lw(t0, sp, 0); lw(CF, sp, 4); lw(OF, sp, 8); lw(AF, sp, 12); addi(sp, sp, 16);
    seg_laden(); jr(t0);
    zg_lesen(); st_aus43 = rufcode((u32)(uintptr_t)zg_aus);
    while ((uintptr_t)cp & 63) w(0x13);
}
static void ahnen(u32 cs, u32 ip);
static void leeren(void){ memset(tbl, 0, sizeof tbl); memset(vtbl, 0, sizeof vtbl); memset(kalt, 0, sizeof kalt); memset(kopf, 0, sizeof kopf); memset(vkopf, 0, sizeof vkopf); noffen = 0; fe_h = fe_t = 0; memset(fe_war, 0, sizeof fe_war); ve_h = ve_t = 0; memset(ve_war, 0, sizeof ve_war); memset(ar_h, 0, sizeof ar_h); memset(ar_t, 0, sizeof ar_t); warm = 0; grundcode(); jit_leer++; code_gueltig(); }
void jit_reset(void){ leeren(); }
void jit_ziel(u32 cs, u32 ip){ u32 l = cs * 16 + ip; if (l < 0xA0000 && (ram[l] == 0x55 || ram[l] == 0xC8)) ahnen(cs, ip); }      /* Zeiger auf einen ueblichen Funktionsanfang */
u32 jit_belegt(void){ return (CODE_WORDS - CODE_FREI) / 256; }

/* BP oder SS wirklich veraendert? Danach wird RAHM = SS:BP nachgefuehrt; ausserhalb solcher Stellen gilt RAHM immer, auch von Block zu Block */
static int neuer_rahmen(const In *d){
    int op = d->op, rg = RG(d), rm = MO(d) == 3 && RMM(d) == BP;
    if (op == 0x45 || op == 0x4D || op == 0x5D || op == 0x95 || op == 0xBD || op == 0xC8 || op == 0xC9 || op == 0x17) return 1;
    if (op == 0x8E) return rg == SS;
    if (op < 0x40) return op < 0x38 && (((op & 7) == 1 && rm) || ((op & 7) == 3 && rg == BP));
    if (op == 0x8B || op == 0x8D || op == 0xC4 || op == 0xC5 || op == 0x69 || op == 0x6B) return rg == BP;
    if (op == 0x87) return rm || rg == BP;
    return rm && (op == 0x81 || op == 0x83 || op == 0x89 || op == 0x8C || op == 0x8F || op == 0xC1 || op == 0xC7 || op == 0xD1 || op == 0xD3 || op == 0xF7 || op == 0xFF); }
#define rahmen_neu() add(RAHM, t5, RX(BP))
static int schreibt_esbx(const In *d){    /* BX (auch BL/BH) oder ES womoeglich veraendert */
    int op = d->op, reg = MO(d) == 3, rg = RG(d), rm = RMM(d);
    if (op == 0x43 || op == 0x4B || op == 0x5B || op == 0x93 || op == 0xBB || op == 0xB3 || op == 0xB7 || op == 0x07 || op == 0xC4 || op == 0xE4 || op == 0xE6 || op == 0xF3) return 1;
    if (op == 0x8E) return rg == ES;
    if (op == 0xC5) return rg == BX;
    if (!reg && (op == 0x88 || op == 0x89 || (op >= 0x38 && op < 0x3C))) return 0;
    int hat = op < 0x40 ? (op & 7) < 4 : (op >= 0x80 && op < 0x90) || op == 0x69 || op == 0x6B || op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0xC7 || (op >= 0xD0 && op <= 0xD3) || op == 0xF6 || op == 0xF7 || op >= 0xFE;
    return hat && ((rg & 3) == 3 || (reg && (rm & 3) == 3));
}
static void ahnen(u32 cs, u32 ip){ u32 l = cs * 16 + ip; if (l < 0x500 || l >= 0xA0000 || ip > 0xFFE0 || ve_war[l >> 3] >> (l & 7) & 1 || ve_h - ve_t >= ZIELE) return;
    ve_war[l >> 3] |= (u8)(1 << (l & 7)); verdacht[ve_h++ & (ZIELE - 1)] = cs << 16 | ip; }
static void vermuten(u32 cs, u32 ip){ u32 l = cs * 16 + ip; if (vor_an) { ahnen(cs, ip); return; }
    if (l < 0x500 || l >= 0xA0000 || ip > 0xFFE0 || fe_war[l >> 3] >> (l & 7) & 1 || fe_h - fe_t >= ZIELE) return;
    fe_war[l >> 3] |= (u8)(1 << (l & 7)); ferne[fe_h++ & (ZIELE - 1)] = cs << 16 | ip; }
static int vormerken(int q, u32 cs, u32 ip){ if (ar_h[q] - ar_t[q] >= ZIELE) return 0; arbeit[q][ar_h[q]++ & (ZIELE - 1)] = cs << 16 | ip; return 1; }
/* JMP CS:[BX+d]: So springen uebliche Compiler in die Zweige einer SWITCH-Anweisung. Die Tabelle steht hinter dem Code, ihre Laenge nirgends;
 * sie endet spaetestens, wo ein Eintrag nicht mehr vor sie zeigt. Die zweite Form sucht den Wert vorher in einer Liste: MOV CX,Anzahl und
 * MOV BX,Liste stehen kurz davor, die Ziele folgen auf die Werte (d = 2 * Anzahl). Ein falsch geratenes Ziel kostet nur Platz: Es liefe nie. */
static void sprungtabelle(u32 cs, u32 ip, u32 d){
    u32 c = cs * 16, tab = d, n = 256;
    for (u32 i = 6; i < 40 && i <= ip; i++) { const u8 *p = ram + c + ip - i; if (p[0] == 0xB9 && p[3] == 0xBB && (p[1] | p[2] << 8) * 2u == d) { n = d / 2; tab = (d + (p[4] | p[5] << 8)) & 0xffff; break; } }
    for (u32 a = tab; n && a < 0xFFE0; n--, a += 2) { u32 z = rd16(c + a); if (z >= tab || z + 0x3000 < ip) break; ahnen(cs, z); }
}
/* Ketten: Geht ein Block mit einem festen Sprung oder einfach weiter und ist das Ziel noch nicht uebersetzt, folgt es unmittelbar
 * dahinter. Das spart den Sprung, den Platz in der Sprungvorhersage und Befehlscache; Seitenausstiege stehen am Ende der Kette. */
#ifndef KETTE
#define KETTE 8
#endif
static int kette_an = 1, n_kette; static u32 *kette_start; static s32 naechst; static int nae_vw; static int ist_division(u32 lin);
/* Ihr Zeitbudget zahlt eine Kette am Anfang. Wer weiter hinten hereinspringt, zahlt in einem Vorspann (zahlt = 0); nur Glieder, die auf
 * sich selbst zurueckspringen, rechnen je Durchlauf ab. So kommt keine Schleife an der Abfrage vorbei. */
static struct { u32 lin, *aussen, *dir, *zahl, ip; int n, bail; u8 zahlt; } glied[KETTE + 1];
static void weiter(u32 z, int vw){           /* vw: vorwaerts im x86-Code */
    u32 l = ccs * 16 + z;
    if (kette_an && n_kette < KETTE && ziel_cs == ccs && !tbl[l] && !(vor_an && vtbl[l]) && !KO[l] && l >= 0x500 && l < 0xA0000 && z <= 0xFFE0 && cp - kette_start + 3 * nbail + 5 * nlang < 300 && !ist_division(l)) naechst = (s32)z, nae_vw = vw;
    else ausstieg(z, 0, vw ? 3 : 1);
}
/* Ruf nach zcs:z (z < 0: Ziel CS:IP steht in a2), Rueckkehr nach nip; Rueckkehradresse liegt schon auf dem Stapel */
static void ruf(s32 z, u32 zcs, u32 nip){
    sp_fest();
    rk_ablegen();
    if (z >= 0) vermuten(zcs, (u32)z);
    vermuten(ccs, nip);
    if (z < 0) jal(ra, st_rueck); else { ruf_p = cp; ruf_ziel = zcs << 16 | (u32)z; w(0); }
    li(t1, ccs << 16 | nip); bail[nbail].p = bra(BNE, a2, t1); bail[nbail].ip = 0; bail[nbail].rest = 0; bail[nbail++].art = 4;
    jal(t0, st_patch); w(nip | VW << 16);               /* nicht in offen[]: sonst wuerde hinter jedem Ruf auf Verdacht uebersetzt */
}
/* Stelle p (Bit 0: Ruf) fest mit Code c verbinden. Es aendert sich ein einziges Wort: Das geht auch, ohne den Befehlscache zu leeren */
static void verketten(u32 p, u32 *c){ u32 *q = (u32 *)(uintptr_t)(p & ~1u); *q = jenc(p & 1 ? ra : x0, (s32)((u8 *)c - (u8 *)q)); }
/* Dasselbe ohne Umwege; danach muss code_gueltig() folgen. Das Datenwort hinter dem Ausstieg nennt oben den Abstand (Halbworte) zu dem
 * Zweig, der hierher fuehrt: Reicht er so weit, springt er gleich selbst ans Ziel. Beginnt das Ziel mitten in einer Kette, steht vor dem
 * Einstieg im kalten Teil: Zeitbudget abbuchen, Abfrage, Sprung. Vorwaerts im x86-Code genuegt das Abbuchen hier an Ort und Stelle: Jede
 * Schleife kommt irgendwo rueckwaerts und damit an einer Abfrage vorbei. */
static void verketten_eng(u32 p, u32 *c){ if (p & 1) { verketten(p, c); return; }
    u32 *q = (u32 *)(uintptr_t)p, w1 = (*q & 127) == 0x13 ? VW << 16 : q[1], d = w1 >> 16 & 0x7fff;
#ifndef JIT_GENAU
    if (w1 >> 31 && c >= kalt_cp && c < code + CODE_WORDS) {
        u16 *h = (u16 *)c; s32 k; if ((*h & 3) == 3) { k = (s32)(h[0] | (u32)h[1] << 16) >> 20; h += 2; } else { k = (s32)(*h >> 2 & 31) - (*h >> 12 & 1) * 32; h++; }
        h += 2; h += sprungweite(h[0] | (u32)h[1] << 16) / 2; q[0] = (u32)k << 20 | (u32)LEFT << 15 | (u32)LEFT << 7 | 0x13; q[1] = jenc(x0, (s32)((u8 *)h - (u8 *)(q + 1))); return; }
#endif
    verketten(p, c); q[1] = w1; if (!d) return;
    u16 *b = (u16 *)q - d; s32 o = (s32)((u8 *)c - (u8 *)b); if (o < -4096 || o >= 4096) return;
    u32 v = b[0] | (u32)b[1] << 16; v = benc((int)(v >> 12 & 7), (int)(v >> 15 & 31), (int)(v >> 20 & 31), o); b[0] = (u16)v; b[1] = (u16)(v >> 16); }
/* Lief beim Verzweigen nach z und nip bisher nur das Sprungziel z? Dann folgt die Kette besser dem Sprung */
static int lieber(u32 cs, u32 z, u32 nip){ u32 l = cs * 16; if (vor_an || z <= nip || !kalt[l + z] || kalt[l + nip] || tbl[l + z] || KO[l + z] || !kette_an) return 0; return 1; }
/* Bedingter Sprung an Stelle b (springt bei erfuellter Bedingung). Rueckgabe 1 = Block zu Ende */
static int sprung(u32 *b, int i, int n, int zi, u32 ip, u32 nip, u32 z, u32 *dir){
    if (i + 1 < n) {                         /* mitten im Block: Nichtsprung laeuft weiter */
        bail[nbail].p = b; bail[nbail].rest = (u32)(n - i - 1); bail[nbail].art = z == ip ? 2 : 1; bail[nbail].vw = z >= nip; bail[nbail].ip = z;
        if (zi >= 0) { bail[nbail].art = 3; bail[nbail].ip = (u32)zi; bail[nbail].rest = (u32)(zi - i - 1); }
        nbail++; return 0; }
    if (lieber(ccs, z, nip)) { u32 h = nip; *b ^= 1u << 12; nip = z; z = h;
        bail[nbail].p = b; bail[nbail].rest = 0; bail[nbail].art = 1; bail[nbail].vw = 1; bail[nbail++].ip = z; weiter(nip, nip >= z); return 1; }
    s32 o = (s32)((u8 *)dir - (u8 *)b);
    if (z == ip && o > -4000) { u32 v = *b; *b = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, o); weiter(nip, 1); return 1; }
    bail[nbail].p = b; bail[nbail].rest = 0; bail[nbail].art = z == ip ? 2 : 1; bail[nbail].vw = z >= nip; bail[nbail++].ip = z; weiter(nip, 1); return 1;
}
/* --- Kurze innere Schleifen (Bildspalten zeichnen u. ae.) ---
 * Zweite Uebersetzung fuer Schleifen mit LOOP oder DEC CX + JNZ, die nur Bytes kopieren und 16-Bit-Zeiger/Zaehler addieren oder vergleichen. Register stehen
 * darin um 16 Bit nach links geschoben: Ueberlauf faellt von selbst weg, Uebertrag ist "Ergebnis < Summand". Werte aus
 * [BP+n] werden einmal vorab geladen; dafuer wird beim Eintritt geprueft, dass kein Schreibziel den Rahmen treffen kann.
 * INC und die Schritte von MOVSB usw. werden aufgeschoben (off_) und mit der naechsten Addition verschmolzen.
 * Lange Schleifen bekommen zusaetzlich eine Zeigerfassung: Beim Eintritt wird ausgerechnet, wie weit Quelle und Ziel
 * hoechstens wandern; bleiben beide im Segment, laufen sie als fertige Adressen.
 * Passt etwas nicht, bleibt es bei der normalen Uebersetzung, die immer dahinter steht. */
#define FL_MIN 4
#define FL_MAX 1024
#define FL_ZMIN 8                           /* ab so vielen Durchlaeufen lohnt die Pruefung fuer die Zeigerfassung */
static const u8 fl_reg[7] = {a1, a2, ra, CF, OF, AF, ZSP};     /* Flags sind an allen Ausgaengen tot */
static struct { u8 art; s8 plus; s16 v; } fl_vor[8]; static int fl_nvor, fl_schlecht, fl_byte;      /* art 0: Konstante v, 1: [BP+v], 2: Register v; jeweils + plus */
static u32 fl_zeiger, fl_kein;               /* Register, die als Adresse laufen; Register, bei denen das nicht geht */
static u8 fl_asg[8];                         /* ueber welche Segmente ein Register adressiert */
#define FL_Z 32
#define FL_K(i,r) ((i) + 8 * ((r) == BX ? 0 : (r) == SI ? 1 : (r) == DI ? 2 : 3))      /* gezaehlt je Vorabwert und Register, das adressieren kann */
static u8 fl_anz[FL_Z];                      /* wie oft je Durchlauf ein Vorabwert hoechstens zu einem Register addiert wird */
static u32 fl_benutzt, fl_seg;               /* 16-Bit-Register in der Schleife; Segmente, in die geschrieben wird */
#define FL_AUS 72
static struct { u32 *p; u32 ip; s8 off_[8]; s8 wie; u8 stufen; } fl_aus[FL_AUS]; static int fl_naus;      /* wie: Nummer des Ausgangs mit demselben Nachspann oder -1 */
static u32 *fl_schluss;                      /* Ruecksprung am Ende des Rumpfs; dahinter steht nur noch der Sprung zum Ausgang */
/* Wandert ein Zeiger je Durchlauf immer um denselben Schritt, ersetzt sein Endwert den Zaehler CX: fl_ende ist dieses Register, der Endwert
 * steht solange in CX. Geht nur, wenn die Schleife ausschliesslich mit CX = 0 verlassen wird und CX sonst nicht vorkommt (fl_mitte). */
static int fl_ende, fl_mitte; static u32 fl_ungleich;      /* fl_ungleich: Vorabwerte, die nicht auf jedem Weg gleich oft addiert werden */
static int fl_einer(int r){ int e = -1; for (int i = 0; i < fl_nvor; i++) if ((fl_vor[i].art & 4) && fl_anz[FL_K(i, r)]) e = e == -1 ? i : -2; return e; }
static int fl_wert(int z, int art, int v, int plus){      /* Vorabwert fuer Register z */
    if (fl_zeiger >> z & 1) art |= 4;        /* vorzeichenerweitert statt geschoben */
    for (int i = 0; i < fl_nvor; i++) if (fl_vor[i].art == art && fl_vor[i].v == v && fl_vor[i].plus == plus) return fl_reg[i];
    if (fl_nvor == 7) { fl_schlecht = 1; return a1; }
    fl_vor[fl_nvor].art = (u8)art; fl_vor[fl_nvor].v = (s16)v; fl_vor[fl_nvor].plus = (s8)plus; return fl_reg[fl_nvor++];
}
static void fl_plus(int z, int v, u8 *c){ add(RX(z), RX(z), v); for (int i = 0; i < fl_nvor; i++) if (fl_reg[i] == v) { c[FL_K(i, z)]++; } }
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
    if (fl_naus == FL_AUS) { fl_schlecht = 1; return; } fl_aus[fl_naus].p = p; fl_aus[fl_naus].ip = ip; fl_aus[fl_naus].wie = -1; fl_aus[fl_naus].stufen = 0; memcpy(fl_aus[fl_naus++].off_, o, 8); }
/* Schleifenrumpf in[0..m); zweimal aufgerufen: erst um die Vorabwerte zu sammeln, dann endgueltig */
static void fl_rumpf(const In *in, int m, u32 ip, const s8 *zi, const u8 *lbl, u32 fest){
    s8 o[8] = {0}, st[MAXI][8]; u8 c_[FL_Z] = {0}, cs_[MAXI][FL_Z]; u8 da_[MAXI]; u32 *ziel[MAXI], *spr[MAXI]; int nach[MAXI], ns = 0, tot = 0, nzaehl = 0; u32 *anfang = cp;
    memset(da_, 0, sizeof da_); memset(cs_, 0, sizeof cs_); fl_naus = 0; fl_schluss = 0;
    for (int i = 0; i < m && !fl_schlecht; i++) {
        const In *d = &in[i], *e = &in[i + 1]; int op = d->op, reg = MO(d) == 3, rg = RG(d), rm = RMM(d); u32 nip = (d->ip + d->len) & 0xffff;
        if (lbl[i] && da_[i]) {
            for (int r = 0; r < 8; r++) { if (!tot && o[r] != st[i][r]) fl_plus(r, fl_wert(r, 0, 0, o[r] - st[i][r]), c_); o[r] = st[i][r]; }
            for (int k = 0; k < FL_Z; k++) { if (!tot && cs_[i][k] != c_[k]) fl_ungleich |= 1u << k; if (tot || cs_[i][k] > c_[k]) c_[k] = cs_[i][k]; }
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
            int z = op == 0x01 ? rm : rg, q = reg ? op == 0x01 ? rg : rm : -1, v; if (z == CX || q == CX) fl_mitte = 1; fl_benutzt |= 1u << z; if (q == z) { fl_schlecht = 1; return; }
            if (q >= 0) { fl_benutzt |= 1u << q; fl_kein |= 1u << q; fl_nach(q, o, c_); }
            if (j >= 0) { if ((j & 14) != 2) { fl_schlecht = 1; return; } fl_kein |= 1u << z; fl_nach(z, o, c_); }
            int inv = q < 0 || (fest >> q & 1), p = inv ? o[z] : 0; if (!inv) fl_kein |= 1u << z;
            v = q < 0 ? fl_wert(z, 1, (s16)d->disp, p) : p || (inv && (fl_zeiger >> z & 1)) ? fl_wert(z, 2, q, p) : RX(q);
            if (inv) o[z] = 0;
            fl_plus(z, v, c_); if (j >= 0) { c = j & 1 ? BGEU : BLTU; ca = RX(z); cb = v; } }
        else if ((op == 0xE2 && ((nip + d->imm) & 0xffff) == ip) || (op == 0x49 && j == 5 && ((e->ip + e->len + e->imm) & 0xffff) == ip)) {      /* LOOP oder DEC CX + JNZ */
            if (op == 0x49) { nip = (e->ip + e->len) & 0xffff; i++; e++; }
            /* Danach muss die Schleife zu Ende sein: liefe sie mit CX = 0 weiter, zaehlte das naechste LOOP ab FFFFh, ohne dass jemand unterbrechen kann */
            if (i < m - 1 && !((e->op == 0xEB || e->op == 0xE9) && e->m && !lbl[i+1] && (zi[i+1] < 0 || zi[i+1] >= m))) { fl_schlecht = 1; return; }
            for (int r = 0; r < 8; r++) if (r != CX) fl_nach(r, o, c_);
            for (int k = 0; k < FL_Z; k++) { if (nzaehl && c_[k] != fl_anz[k]) fl_ungleich |= 1u << k; if (c_[k] > fl_anz[k]) fl_anz[k] = c_[k]; } nzaehl++;
            fl_benutzt |= 1u << CX; fl_kein |= 1u << CX; int q_ = x0; if (fl_ende >= 0) q_ = RX(fl_ende); else { o[CX]--; fl_nach(CX, o, c_); } u32 *b = bra(BNE, RX(CX), q_); s32 w_ = (s32)((u8 *)anfang - (u8 *)b); *b = benc(BNE, RX(CX), q_, w_);
            if (i == m - 1) { fl_schluss = b; u32 *q = bra(BEQ, x0, x0); fl_ausgang(q, nip, o); }
            continue; }
        else if (((op == 0x81 || op == 0x83) && reg && rg == 7) || ((op == 0x39 || op == 0x3B) && reg)) {      /* CMP + Sprung */
            int z = op == 0x3B ? rg : rm, q = op > 0x3B ? -1 : op == 0x39 ? rg : rm; if (j < 0 || j == 0 || j == 1 || (j >= 8 && j < 12)) { fl_schlecht = 1; return; }
            if (z == CX || q == CX) fl_mitte = 1; fl_benutzt |= 1u << z; fl_kein |= 1u << z; fl_nach(z, o, c_); ca = RX(z);
            if (q >= 0) { fl_benutzt |= 1u << q; fl_kein |= 1u << q; fl_nach(q, o, c_); cb = RX(q); } else cb = d->imm ? fl_wert(z, 0, d->imm, 0) : x0;
            c = j < 4 ? (j & 1 ? BGEU : BLTU) : j < 6 ? (j & 1 ? BNE : BEQ) : j < 8 ? (j & 1 ? BLTU : BGEU) : j < 14 ? (j & 1 ? BGE : BLT) : j & 1 ? BLT : BGE;
            if (j == 6 || j == 7 || j >= 14) { int y = ca; ca = cb; cb = y; } }
        else if ((op == 0x81 || op == 0x83) && reg && (rg == 0 || rg == 5)) {      /* ADD, SUB mit Konstante */
            int z = rm; if (j >= 0) { fl_schlecht = 1; return; } if (z == CX) fl_mitte = 1; fl_benutzt |= 1u << z;
            fl_plus(z, fl_wert(z, 0, rg ? -d->imm : d->imm, o[z]), c_); o[z] = 0; }
        else if (op >= 0x40 && op < 0x50) { int z = op & 7; if (z == CX) fl_mitte = 1; fl_benutzt |= 1u << z; o[z] += op < 0x48 ? 1 : -1;
            if (j >= 0) { if ((j & 14) != 4) { fl_schlecht = 1; return; } fl_kein |= 1u << z; fl_nach(z, o, c_); c = j & 1 ? BNE : BEQ; ca = RX(z); cb = x0; } }
        else if ((op == 0xEB || op == 0xE9) && i < m - 1) {
            if (!d->m) continue;
            u32 *b = bra(BEQ, x0, x0); if (zi[i] >= 0 && zi[i] < m) { int t = zi[i]; if (da_[t] && memcmp(st[t], o, 8)) { fl_schlecht = 1; return; } if (da_[t] && memcmp(cs_[t], c_, FL_Z)) fl_ungleich = ~0u; da_[t] = 1; memcpy(st[t], o, 8); for (int k = 0; k < FL_Z; k++) if (c_[k] > cs_[t][k]) cs_[t][k] = c_[k]; spr[ns] = b; nach[ns++] = t; }
            else { u32 z = (nip + d->imm) & 0xffff; if (z == ip) { fl_schlecht = 1; return; } if (!i || lbl[i] || in[i-1].op != 0xE2) fl_mitte = 1; fl_ausgang(b, z, o); }
            tot = 1; continue; }
        else { fl_schlecht = 1; return; }
        if (j >= 0) {                        /* der Sprung gehoert dazu */
            if (c < 0 || i + 1 == m - 1) { fl_schlecht = 1; return; }
            u32 z = (e->ip + e->len + e->imm) & 0xffff; u32 *b = bra(c, ca, cb); int t = zi[i + 1]; if (z == ip) { fl_schlecht = 1; return; }
            if (t >= 0 && t < m) { if (da_[t] && memcmp(st[t], o, 8)) { fl_schlecht = 1; return; } if (da_[t] && memcmp(cs_[t], c_, FL_Z)) fl_ungleich = ~0u; da_[t] = 1; memcpy(st[t], o, 8); for (int k = 0; k < FL_Z; k++) if (c_[k] > cs_[t][k]) cs_[t][k] = c_[k]; spr[ns] = b; nach[ns++] = t; } else { fl_mitte = 1; fl_ausgang(b, z, o); }
            i++; }
    }
    for (int k = 0; k < ns && !fl_schlecht; k++) { u32 v = *spr[k]; *spr[k] = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, (s32)((u8 *)ziel[nach[k]] - (u8 *)spr[k])); }
}
/* Rumpf der Zeigerfassung mehrfach hintereinander: Nur der letzte springt zurueck, ein genommener Sprung kostet mehr als ein nicht genommener.
 * Jeder Durchlauf fragt weiter das Ende ab; die Wiederholungen teilen sich die Ausgaenge des ersten. */
#define FL_ROLLEN 64                         /* so viele Befehle darf der entrollte Rumpf haben */
#ifndef FL_MAL
#define FL_MAL 4
#endif
static void fl_entrollen(u32 *a){
    int l = (int)(fl_schluss - a), k = l > 0 ? FL_ROLLEN / l : 0, na = fl_naus - 1; if (k > FL_MAL) k = FL_MAL;
    if (!fl_schluss || cp != fl_schluss + 2 || fl_aus[na].p != fl_schluss + 1) return;
    while (k > 1 && fl_naus + (k - 1) * (na + 1) > FL_AUS) k--;
    if (k < 2) return;
    u32 *b = fl_schluss, zur = *b; *b = zur ^ 1u << 12; fl_aus[na].p = b; cp = b + 1;      /* BNE wird BEQ zum Ausgang */
    for (int i = 1; i < k; i++) { u32 *c = cp; for (int j = 0; j < l; j++) { u32 v = a[j]; w(v);
            if ((v & 127) == 0x63) { s32 o = (s32)v >> 31 << 12 | (s32)((v >> 7 & 1) << 11 | (v >> 25 & 63) << 5 | (v >> 8 & 15) << 1); if (j + o / 4 == 0 && o < 0) { cp[-1] = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, (s32)((u8 *)(c + l + 1) - (u8 *)(cp - 1))); if (i == k - 1) cp[-1] = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, (s32)((u8 *)a - (u8 *)(cp - 1))); } } }
        for (int j = 0; j <= na; j++) if (j < na) { fl_aus[fl_naus] = fl_aus[j]; fl_aus[fl_naus].p = c + (fl_aus[j].p - a); fl_aus[fl_naus++].wie = (s8)j; }
        if (i < k - 1) { fl_aus[fl_naus] = fl_aus[na]; fl_aus[fl_naus].p = cp; fl_aus[fl_naus++].wie = (s8)na; w(zur ^ 1u << 12); }
        else { *cp = benc(BNE, zur >> 15 & 31, zur >> 20 & 31, (s32)((u8 *)a - (u8 *)cp)); cp++; fl_aus[fl_naus] = fl_aus[na]; fl_aus[fl_naus].wie = (s8)na; fl_aus[fl_naus++].p = bra(BEQ, x0, x0); } }
}
/* Spuren: Ein genommener Sprung kostet auch richtig vorhergesagt zwei Takte. Haengt ein Zweig im Rumpf an den Daten (durchsichtiger Bildpunkt) oder
 * am Uebertrag eines kleinen Schritts, faellt er meist oft hintereinander gleich aus. Der Rumpf entsteht darum einmal je Ausfall, jeweils so, dass
 * dieser geradeaus fuehrt. Faellt er anders aus, geht es an derselben Stelle der anderen Fassung weiter, die Register stimmen dort ueberein. */
#define SP_ZW 2                              /* so viele Zweige wechseln die Spur */
#define SP_LANG 24                           /* so viele Befehle darf der Rumpf haben */
static struct { u32 *p; u8 v, c, i; } sp_z[96]; static int sp_nz;
static int sp_satz(const u32 *a, int l, int na, const int *zw, int k, int mal){      /* alle 2^k Fassungen; zw: Stelle der Zweige */
    static u32 *wo[1 << SP_ZW][FL_MAL][SP_LANG + 1]; memset(wo, 0, sizeof wo); sp_nz = 0; u32 zur = a[l];
    for (int v = 0; v < 1 << k; v++) for (int c = 0; c < mal; c++) {
        for (int i = 0; i < l; ) { u32 x = a[i]; wo[v][c][i] = cp; if ((x & 127) != 0x63) { w(x); i++; continue; }
            int j = 0, b = 0; while (j < na && fl_aus[j].p != a + i) j++;
            if (j < na) { if (fl_naus == FL_AUS) return 0; fl_aus[fl_naus] = fl_aus[j]; fl_aus[fl_naus].p = cp; fl_aus[fl_naus++].wie = (s8)j; w(x); i++; continue; }
            int z = i + sprungweite(x) / 4, u = v; if (z <= i || z > l || sp_nz == 96) return 0;
            while (b < k && zw[b] != i) b++;
            if (b < k) u ^= 1 << b;
            sp_z[sp_nz].p = cp; sp_z[sp_nz].v = (u8)u; sp_z[sp_nz].c = (u8)c;
            if (b < k && v >> b & 1) { w(x ^ 1u << 12); sp_z[sp_nz++].i = (u8)(i + 1); i = z; } else { w(x); sp_z[sp_nz++].i = (u8)z; i++; } }
        if (fl_naus == FL_AUS) return 0;
        wo[v][c][l] = cp; fl_aus[fl_naus] = fl_aus[na]; fl_aus[fl_naus].wie = (s8)na;
        if (c < mal - 1) { fl_aus[fl_naus++].p = cp; w(zur ^ 1u << 12); }
        else { *cp = benc((int)(zur >> 12 & 7), (int)(zur >> 15 & 31), (int)(zur >> 20 & 31), (s32)((u8 *)wo[v][0][0] - (u8 *)cp)); cp++; fl_aus[fl_naus++].p = bra(BEQ, x0, x0); } }
    for (int i = 0; i < sp_nz; i++) { u32 *z = wo[sp_z[i].v][sp_z[i].c][sp_z[i].i], x = *sp_z[i].p; if (!z) return 0; *sp_z[i].p = benc((int)(x >> 12 & 7), (int)(x >> 15 & 31), (int)(x >> 20 & 31), (s32)((u8 *)z - (u8 *)sp_z[i].p)); }
    return 1; }
/* Stufen: Der Zeiger P geht je Bildpunkt um c0 weiter, beim Uebertrag von X += V um c1. Ist c1 - c0 = K > 0 und c0 = m * K (Zeilen eines Bilds, deren
 * Abstand K erst beim Eintritt bekannt ist), genuegt eine Zahl aus Zeile und Bruchteil: X' += m * 65536 + V, Adresse = P + (X' >> 16) * K. Dann
 * entscheidet kein Sprung mehr ueber den Uebertrag. Der Rumpf wird dafuer auf allen Wegen durch die Uebertraege abgelaufen; er taugt nur, wenn
 * jeder dasselbe tut und sich nur in den Schritten von P unterscheidet. Mehrere Bildpunkte je Durchlauf sind erlaubt. */
#define ST_LANG 72
#define ST_MAL 3                             /* so viele Uebertraege je Durchlauf */
static struct { int x, v, p, k, n; u8 c0[32], c1[32]; } st_;      /* k: Register fuer K; n: Uebertraege je Durchlauf */
static int st_weg(const u32 *a, int l, int na, u32 weg, u32 *b, u8 *acc, int *links, int pruefen){      /* Rueckgabe: Laenge von b oder 0 */
    int n = 0, nu = 0, ax = 0, neu = 1, noch = -1, wort = 0, eins = 0; memset(acc, 0, 32); *links = 0;      /* noch: Ziel des offenen Datenzweigs, der bei b[wort] steht */
    for (int i = 0; ; ) {
        if (i == noch) { b[wort] = benc((int)(b[wort] >> 12 & 7), (int)(b[wort] >> 15 & 31), (int)(b[wort] >> 20 & 31), (n - wort) * 4); noch = -1; }
        if (i == l) break;
        u32 x = a[i], op = x & 127, f = x >> 12 & 7; int d = op == 0x63 || op == 0x23 ? 0 : (int)(x >> 7 & 31), r = op == 0x37 ? 0 : (int)(x >> 15 & 31), q = op == 0x33 || op == 0x23 || op == 0x63 ? (int)(x >> 20 & 31) : 0;
        if (op == 0x63) { int z = i + sprungweite(x) / 4; for (int j = 0; j <= na; j++) if (fl_aus[j].p == a + i) return 0;
            if (!z) { if (((x ^ a[l]) & 0x01fff000) || noch >= 0) return 0; break; }
            if (z <= i || z > l || noch >= 0) return 0;
            if (r == st_.x && q == st_.v && f >= BLTU) { if (ax != nu + 1 || nu == ST_MAL) return 0; int u = (int)(weg >> nu++ & 1); eins += u; neu = 1; i = (f == BLTU) == u ? z : i + 1; continue; }
            if (f >= BLT || n == SP_LANG) return 0; noch = z; wort = n; b[n++] = x; i++; continue; }
        if (op == 0x13 && !f && d == LEFT && r == LEFT && noch < 0) { *links += (s32)x >> 20; i++; continue; }
        if (n > SP_LANG - 4 || (op != 0x13 && op != 0x33 && op != 0x03 && op != 0x23 && op != 0x37)) return 0;
        if ((x & 0xfe00707f) == 0x33 && d == st_.p) { int s = r == d ? q : r; if ((r != d && q != d) || s == d || noch >= 0) return 0; acc[s]++; i++; continue; }
        if (d == st_.x) { if ((x & 0xfe00707f) != 0x33 || !((r == d && q == st_.v) || (q == d && r == st_.v)) || noch >= 0 || ax++ != nu) return 0;
            u32 *c = cp; cp = b + n; add(d, d, st_.v); srli(a5, d, 16); mul(a5, a5, st_.k); n = (int)(cp - b); cp = c; i++; continue; }
        if ((op == 0x03 || op == 0x23) && r == st_.p) { if (ax != nu || (neu && noch >= 0)) return 0; if (pruefen) for (int k = 0; k < 32; k++) if (acc[k] != (nu - eins) * st_.c0[k] + eins * st_.c1[k]) return 0;
            if (neu) { u32 *c = cp; cp = b + n; add(a5, a5, st_.p); n = (int)(cp - b); cp = c; neu = 0; } x = (x & ~(31u << 15)) | (u32)a5 << 15; r = 0; }
        u32 m = (1u << d | 1u << r | 1u << q) & ~1u; if (m & (1u << st_.x | 1u << st_.v | 1u << st_.p | 1u << a4 | 1u << a5)) return 0;
        if (pruefen) for (int k = 1; k < 32; k++) if (m >> k & 1 && (st_.c0[k] || st_.c1[k])) return 0;
        b[n++] = x; i++; }
    if (ax != nu || noch >= 0 || !nu) return 0;
    if (pruefen) { if (nu != st_.n) return 0; for (int k = 0; k < 32; k++) if (acc[k] != (nu - eins) * st_.c0[k] + eins * st_.c1[k]) return 0; }
    st_.n = nu; return n; }
static int st_links[2];                      /* so viel zaehlt LEFT je Bildpunkt ohne und mit Uebertrag, nur in Pruefbauten */
static int st_rumpf(const u32 *a, int l, int na, int x, int v, u32 *b){      /* Rumpf ohne Uebertraege nach b; Rueckgabe: Laenge oder 0 */
    u32 b2[SP_LANG + 2]; u8 acc[32]; int links; st_.x = x; st_.v = v; st_.k = 0; st_.p = -1;
    for (int j = 0; j < na; j++) if (*fl_aus[j].p != 0x63 || fl_aus[j].ip != fl_aus[na].ip || memcmp(fl_aus[j].off_, fl_aus[na].off_, 8)) return 0;
    for (int r = 0; r < 8; r++) if ((fl_zeiger >> r & 1) && r != fl_ende && fl_aus[na].off_[r] == 0) {      /* Zeiger, der vom Uebertrag abhaengt */
        st_.p = RX(r); st_.k = 0; if (!st_weg(a, l, na, 0, b, acc, &links, 0)) continue;
        int nu = st_.n, gut = 1; for (int k = 0; k < 32; k++) { if (acc[k] % nu) gut = 0; st_.c0[k] = (u8)(acc[k] / nu); } st_links[0] = links / nu;
        if (!gut || !st_weg(a, l, na, ~0u, b, acc, &links, 0) || st_.n != nu) continue;
        for (int k = 0; k < 32; k++) { if (acc[k] % nu) gut = 0; st_.c1[k] = (u8)(acc[k] / nu); if (st_.c0[k] != st_.c1[k]) st_.k = k; } st_links[1] = links / nu;
        for (int k = 0; k < 8; k++) if (st_.c0[RX(k)] || st_.c1[RX(k)]) gut = 0;
        if (!gut || !st_.k) continue;
        int n = st_weg(a, l, na, 0, b, acc, &links, 1);
        for (u32 w_ = 0; n && w_ < 1u << nu; w_++) { int e = __builtin_popcount(w_); if (st_weg(a, l, na, w_, b2, acc, &links, 1) != n || memcmp(b, b2, (size_t)n * 4) || links != (nu - e) * st_links[0] + e * st_links[1]) n = 0; }
        if (!n) continue;
#ifdef JIT_GENAU
        { u32 *c = cp; cp = b + n; addi(LEFT, LEFT, nu * st_links[0]); add(LEFT, LEFT, a4); n = (int)(cp - b); cp = c; }
#endif
        u32 ziel_ = 0; for (int i = 0; i < n; i++) if ((b[i] & 127) == 0x63) ziel_ |= 1u << (i + sprungweite(b[i]) / 4);
        for (int i = 1; i < n; i++) for (int k = i; k > 0; k--) {      /* die Rechnung an der Stufe so frueh wie moeglich: auf MUL wird sonst gewartet */
            u32 y = b[k], v_ = b[k-1], o = v_ & 127; int d = y >> 7 & 31, d2 = v_ >> 7 & 31, r = y >> 15 & 31, q = (y & 127) == 0x33 ? (int)(y >> 20 & 31) : 0;
            if ((d != a5 && d != x) || ((y & 127) != 0x13 && (y & 127) != 0x33) || (o != 0x13 && o != 0x33) || ziel_ >> k & 1 || d2 == a5 || d2 == x || d2 == r || d2 == q) break;
            if ((int)(v_ >> 15 & 31) == d || (o == 0x33 && (int)(v_ >> 20 & 31) == d)) break;
            b[k] = v_; b[k-1] = y; }
        b[n] = a[l]; return n; }
    return 0; }
static void st_summe(int d, const u8 *c){ int da_ = 0; for (int k = 1; k < 32; k++) for (int i = 0; i < c[k]; i++) { if (da_) add(d, d, k); else mv(d, k); da_ = 1; } if (!da_) mv(d, x0); }
static int st_eintritt(u32 **f){             /* rechnet K und m aus; Rueckgabe: Zahl der Zweige, wenn es nicht passt */
    int n = 0; st_summe(t1, st_.c0); st_summe(t0, st_.c1); sub(t0, t0, t1); f[n++] = bra(BGE, x0, t0); f[n++] = bra(BLT, t1, x0);
    divu(t2, t1, t0); mul(a5, t2, t0); f[n++] = bra(BNE, a5, t1); mv(st_.k, t0); srli(st_.x, st_.x, 16); srli(st_.v, st_.v, 16); slli(t0, t2, 16); or(st_.v, st_.v, t0); mv(a5, x0);
#ifdef JIT_GENAU
    li(t0, (u32)(st_.n * (st_links[0] - st_links[1]))); mul(a4, t2, t0);
#endif
    return n; }
static void st_ende(void){                   /* Ausgang: P, X und V wie vorher */
    srli(a5, st_.x, 16);
#ifdef JIT_GENAU
    li(t0, (u32)(st_links[1] - st_links[0])); mul(t0, t0, a5); add(LEFT, LEFT, t0);
#endif
    mul(a5, a5, st_.k); add(st_.p, st_.p, a5); slli(st_.x, st_.x, 16); slli(st_.v, st_.v, 16); }
static void vorziehen(u32 *a, int l, u8 *ziel, int p);
static void sp_vorziehen(u32 *a, int l){     /* solange die Wege noch zusammenlaufen */
    u8 ziel[ST_LANG + 2] = {1}; for (int i = 0; i < l; i++) if ((a[i] & 127) == 0x63) { int z = i + sprungweite(a[i]) / 4; if (z > i && z <= l) ziel[z]++; }
    for (int i = 1; i < l; i++) if ((a[i] & 127) == 0x63 && !ziel[i]) vorziehen(a, l, ziel, i); }
static int sp_daten(const u32 *a, int l, int na, int *zw){      /* Zweige, die von Daten abhaengen */
    int n = 0; for (int i = 1; i < l; i++) { u32 x = a[i]; int j = 0; if ((x & 127) != 0x63 || (x >> 12 & 7) >= BLT || sprungweite(x) <= 0) continue; while (j < na && fl_aus[j].p != a + i) j++; if (j < na) continue; if (n == SP_ZW) return n; zw[n++] = i; } return n; }
#ifndef SP_KLEIN
#define SP_KLEIN 0x19999000                  /* bis zu diesem Schritt wechselt auch der Uebertrag die Spur, sonst laeuft die Fassung mit Stufen */
#endif
#define SP_SONST 0x55555000                  /* dasselbe, wenn es keine Fassung mit Stufen gibt */
static int fl_spuren(u32 *a){                /* Rueckgabe 0: geht nicht oder lohnt nicht, der Rumpf steht unveraendert da */
    int l = (int)(fl_schluss - a), na = fl_naus - 1, nd, nue = 0, ue = -1, X = 0, V = 0, zw[SP_ZW + 1], naus0 = fl_naus; u32 rumpf[ST_LANG + 2], stufen[SP_LANG + 4], schreibt = 0, *ende = cp, *f[4], schluss1 = a[l+1];
    if (!fl_schluss || cp != fl_schluss + 2 || fl_aus[na].p != fl_schluss + 1 || l > ST_LANG) return 0;
    for (int i = 0; i < l; i++) { u32 op = a[i] & 127; if (op != 0x63 && op != 0x23) schreibt |= 1u << (a[i] >> 7 & 31); }
    /* ADD X,X,V + Zweig X gegen V: Uebertrag, die Wahrscheinlichkeit ist V / 2^32 */
    for (int i = 1; i < l; i++) { u32 x = a[i], y = 0; int p = x >> 15 & 31, q = x >> 20 & 31; if ((x & 127) != 0x63 || (x >> 12 & 7) < BLTU || sprungweite(x) <= 0) continue;
        for (int h = i; h-- > 0 && !y; ) if ((a[h] & 127) != 0x63 && (a[h] & 127) != 0x23 && (int)(a[h] >> 7 & 31) == p) y = a[h];
        if ((y & 0xfe00707f) == 0x33 && ((int)(y >> 15 & 31) == q || (int)(y >> 20 & 31) == q) && !(schreibt >> q & 1)) { if (nue++ && (X != p || V != q)) return 0; X = p; V = q; } }
    int ns = nue ? st_rumpf(a, l, na, X, V, stufen) : 0, kurz_ = l <= SP_LANG && nue <= 1; if (!kurz_ && !ns) return 0;
    if (kurz_) sp_vorziehen(a, l);
    if (ns) sp_vorziehen(stufen, ns);
    nd = sp_daten(a, l, na, zw); if (!nd && !nue) return 0;
    if (nue) for (int i = 1; i < l; i++) if ((a[i] & 127) == 0x63 && (a[i] >> 12 & 7) >= BLTU && (int)(a[i] >> 15 & 31) == X && (int)(a[i] >> 20 & 31) == V) ue = i;
    memcpy(rumpf, a, (size_t)(l + 1) * 4); for (int j = 0; j <= na; j++) fl_aus[j].p = rumpf + (fl_aus[j].p - a);
    cp = a; int gut = 1;
    if (kurz_ && nue && (nd || !ns)) { li(t0, ns ? SP_KLEIN : SP_SONST); f[0] = bra(BGEU, V, t0); int n = nd < SP_ZW ? nd : SP_ZW - 1; int z = zw[n]; zw[n] = ue; gut = sp_satz(rumpf, l, na, zw, n + 1, FL_MAL); zw[n] = z; fix(f[0]); }
    if (gut && ns) { int n = st_eintritt(f), vorlage = fl_naus, zs[SP_ZW + 1], ks = sp_daten(stufen, ns, 0, zs); if (fl_naus == FL_AUS) gut = 0;
        else { fl_aus[fl_naus] = fl_aus[na]; fl_aus[fl_naus].p = 0; fl_aus[fl_naus++].stufen = 1; gut = sp_satz(stufen, ns, vorlage, zs, ks, FL_MAL); } while (n--) fix(f[n]); }
    if (gut && kurz_) gut = sp_satz(rumpf, l, na, zw, nd, FL_MAL);
    else if (gut) {                          /* selten: der Rumpf, wie er war */
        u32 *b = cp; for (int i = 0; i < l; i++) w(rumpf[i]); u32 z = rumpf[l]; *cp = benc((int)(z >> 12 & 7), (int)(z >> 15 & 31), (int)(z >> 20 & 31), (s32)((u8 *)b - (u8 *)cp)); cp++;
        for (int j = 0; j <= na && gut; j++) { if (fl_naus == FL_AUS) { gut = 0; break; } fl_aus[fl_naus] = fl_aus[j]; fl_aus[fl_naus].wie = (s8)j; fl_aus[fl_naus++].p = b + (fl_aus[j].p - rumpf); } bra(BEQ, x0, x0); }
    if (!gut) { memcpy(a, rumpf, (size_t)(l + 1) * 4); a[l+1] = schluss1; cp = ende; fl_naus = naus0; for (int j = 0; j <= na; j++) fl_aus[j].p = a + (fl_aus[j].p - rumpf); return 0; }
    for (int j = 0; j <= na; j++) fl_aus[j].p = 0;      /* nur noch Vorlagen fuer den Nachspann */
    jit_spuren++; if (ns) jit_stufen++; return 1; }
/* Eine Fassung erzeugen: Vorabwerte laden, Rumpf, Ausgaenge. Rueckgabe 0 = geht nicht (cp und noffen unveraendert) */
static int fl_fassung(const In *in, int m, u32 ip, const s8 *zi, const u8 *lbl, u32 fest, u32 zeiger){
    u32 *start = cp, offen0 = noffen, *w_[24]; int nw = 0;
    fl_zeiger = zeiger; fl_ende = -1;
    for (int k = 0; k < 2; k++) {
        fl_nvor = fl_schlecht = fl_ungleich = 0; memset(fl_anz, 0, sizeof fl_anz);
        fl_rumpf(in, m, ip, zi, lbl, fest); cp = start; if (fl_schlecht) return 0;
        if (k || !zeiger || fl_mitte) break;
        for (int r = 0; r < 8; r++) if (zeiger >> r & 1) { int e = fl_einer(r); if (e >= 0 && !(fl_ungleich >> FL_K(e, r) & 1) && ((fl_vor[e].art & 3) || fl_vor[e].v + fl_vor[e].plus)) fl_ende = r; }
        if (fl_ende < 0) break; }
    if (zeiger) { addi(t0, RX(CX), -FL_ZMIN); w_[nw++] = bra(BLT, t0, x0); }
    for (int i = 0; i < fl_nvor; i++) { int z = fl_reg[i], art = fl_vor[i].art & 3, ptr = fl_vor[i].art & 4, k = fl_vor[i].plus;       /* Register sind hier noch nicht geschoben */
        if (art == 0) { k += fl_vor[i].v; li(z, ptr ? (u32)(s32)(s16)k : (u32)k << 16); continue; }
        int q = z; if (art == 1) lhu(z, RAHM, fl_vor[i].v); else q = RX(fl_vor[i].v);
        if (k) { addi(z, q, k); q = z; }
        slli(z, q, 16); if (ptr) srai(z, z, 16); }
    int grenze = 0;
    for (int q = 0; q <= 8; q++) { int r = q < 8 ? q : fl_ende; if (r < 0 || (q < 8 && q == fl_ende) || !(zeiger >> r & 1)) continue;       /* fl_ende zuletzt */
        int e = fl_einer(r);
        if (e >= -1) {                       /* nur eine Schrittweite: Anfang und Ende muessen im Segment liegen */
            if (!grenze) { li(a0, 0xFFE0); grenze = 1; }
            addi(t0, RX(r), -16); w_[nw++] = bra(BGEU, t0, a0); if (e < 0) continue;
            int v = fl_reg[e], k = fl_anz[FL_K(e, r)]; if (r == fl_ende && (fl_vor[e].art & 3)) w_[nw++] = bra(BEQ, v, x0);
            if (k & (k - 1)) { li(t1, (u32)k); mul(t1, v, t1); v = t1; } else if (k > 1) { slli(t1, v, __builtin_ctz((unsigned)k)); v = t1; }
            mul(t1, v, RX(CX)); add(t1, t1, RX(r)); addi(t0, t1, -16); w_[nw++] = bra(BGEU, t0, a0); continue; }
        int erst = 1;                        /* sonst t0/t1: groesster Weg nach oben/unten je Durchlauf */
        for (int i = 0; i < fl_nvor; i++) if ((fl_vor[i].art & 4) && fl_anz[FL_K(i, r)]) {
            int k = fl_anz[FL_K(i, r)], n = erst && !(k & (k - 1)) ? __builtin_ctz((unsigned)k) : -1; if (erst && n < 0) { mv(t0, x0); mv(t1, x0); } erst = 0;
            srai(t2, fl_reg[i], 31); and(a4, fl_reg[i], t2); sub(a5, fl_reg[i], a4);       /* a4 = negativer, a5 = positiver Teil */
            if (n >= 0) { slli(t0, a5, n); slli(t1, a4, n); } else while (k--) { add(t0, t0, a5); add(t1, t1, a4); } }
        mul(t0, t0, RX(CX)); add(t0, t0, RX(r)); addi(t0, t0, 16); srli(t0, t0, 16); w_[nw++] = bra(BNE, t0, x0);
        mul(t1, t1, RX(CX)); add(t1, t1, RX(r)); addi(t1, t1, -16); w_[nw++] = bra(BLT, t1, x0); }
#ifndef JIT_GENAU
    slli(t0, RX(CX), 2); sub(LEFT, LEFT, t0);
#endif
    if (fl_byte >= 0) getb(fl_byte, a0);
    for (int r = 0; r < 8; r++) if (fl_benutzt >> r & 1) { if (r == CX && fl_ende >= 0) add(RX(CX), t1, segreg(__builtin_ctz(fl_asg[fl_ende]), a4)); else if (zeiger >> r & 1) add(RX(r), RX(r), segreg(__builtin_ctz(fl_asg[r]), a4)); else slli(RX(r), RX(r), 16); }
    u32 *rumpf = cp; fl_rumpf(in, m, ip, zi, lbl, fest); if (zeiger && !fl_schlecht && !fl_spuren(rumpf)) fl_entrollen(rumpf);
    /* Ausgaenge: Register zurueckrechnen */
    for (int i = 0; i < fl_naus; i++) { if (fl_aus[i].wie >= 0) continue; for (int j = i; j < fl_naus; j++) if ((j == i || fl_aus[j].wie == i) && fl_aus[j].p) fix(fl_aus[j].p);
        if (fl_aus[i].stufen) st_ende();
        for (int r = 0; r < 8; r++) if (fl_aus[i].off_[r]) { if (zeiger >> r & 1) addi(RX(r), RX(r), fl_aus[i].off_[r]); else { li(t0, (u32)(s32)fl_aus[i].off_[r] << 16); add(RX(r), RX(r), t0); } }
        for (int r = 0; r < 8; r++) if (fl_benutzt >> r & 1) { if (r == CX && fl_ende >= 0) mv(RX(CX), x0); else if (zeiger >> r & 1) sub(RX(r), RX(r), segreg(__builtin_ctz(fl_asg[r]), a4)); else srli(RX(r), RX(r), 16); }
        if (fl_byte >= 0) putb(fl_byte, a0);
        ausstieg(fl_aus[i].ip, 0, 1); }
    if (fl_schlecht || cp - start > 900) { cp = start; noffen = offen0; return 0; }
    for (int i = 0; i < nw; i++) fix(w_[i]);
    return 1;
}
static void flott(const In *in, int n, u32 csb, u32 ip, const s8 *zi, const u8 *lbl){
    int m = 0; for (int i = 0; i < n; i++) if ((in[i].op == 0xE2 || (i && in[i].op == 0x75 && in[i-1].op == 0x49 && !lbl[i])) && ((in[i].ip + in[i].len + in[i].imm) & 0xffff) == ip) m = i + 1;
    if (!m || in[0].ip != ip) return;
    u32 geaendert = 0, offen0 = noffen; for (int i = 0; i < m; i++) { int op = in[i].op;       /* grob, reicht fuer die erlaubten Befehle */
        if (op == 0x01) geaendert |= 1u << RMM(&in[i]); else if (op == 0x03) geaendert |= 1u << RG(&in[i]); else if (op >= 0x40 && op < 0x50) geaendert |= 1u << (op & 7); else if ((op == 0x81 || op == 0x83) && MO(&in[i]) == 3 && RG(&in[i]) != 7) { geaendert |= 1u << RMM(&in[i]); if (RMM(&in[i]) == CX) return; }
        /* Zaehlt der Rumpf selbst an CX, stimmt weder die Zahl der Durchlaeufe noch endet die Schleife sicher. Weitere LOOP im Rumpf stoeren nicht */
        if (op == 0x41 || (op == 0x49 && !(i + 1 < m && in[i+1].op == 0x75 && !lbl[i+1] && ((in[i+1].ip + in[i+1].len + in[i+1].imm) & 0xffff) == ip)) || (op == 0x01 && MO(&in[i]) == 3 && RMM(&in[i]) == CX) || (op == 0x03 && RG(&in[i]) == CX)) return;
        if (op == 0xA4) geaendert |= 1u << SI | 1u << DI; else if (op == 0xAA) geaendert |= 1u << DI; else if (op == 0xAC) geaendert |= 1u << SI; else if (op == 0xE2 || op == 0x49) geaendert |= 1u << CX; }
    u32 *start = cp; fl_nvor = fl_schlecht = fl_mitte = 0; fl_ende = fl_byte = -1; fl_benutzt = fl_seg = fl_zeiger = fl_kein = 0; memset(fl_asg, 0, sizeof fl_asg);
    fl_rumpf(in, m, ip, zi, lbl, ~geaendert); cp = start; if (fl_schlecht) return;
    if (fl_benutzt & (1u << SP | 1u << BP)) return;
    if (fl_byte >= 0 && (fl_benutzt >> (fl_byte & 3) & 1)) return;
    for (int i = 0; i < fl_naus; i++) if (live_at(csb, fl_aus[i].ip, TIEF)) return;
    int rahmen = 0; for (int i = 0; i < fl_nvor; i++) rahmen |= fl_vor[i].art == 1;
    /* Eintrittspruefungen fuer beide Fassungen */
    u32 *w_[8]; int nw = 0; w_[nw++] = bra(BLT, LEFT, x0);
    addi(t0, RX(CX), -FL_MIN); li(t1, FL_MAX - FL_MIN); w_[nw++] = bra(BGEU, t0, t1);
    if (rahmen) { li(t1, 0x11000);
        for (int s = 0; s < 4; s++) if (fl_seg >> s & 1) { sub(t0, RAHM, segreg(s, a4)); addi(t0, t0, 2047); w_[nw++] = bra(BLTU, t0, t1); } }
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
    u32 *k = cp; w(0); w(cs); *ein = cp; if (n_fest < KETTE + 2) ord_fest[n_fest++] = cp; lhu(t0, PCPU, OFFS(s) + CS * 2); li(t1, cs); u32 *b = bra(BEQ, t0, t1); jal(x0, st_plain); fix(b);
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
    divu(t0, a0, a2); mul(t1, t0, a2); sub(a1, a0, t1); mv(a0, t0); u32 *f = cp; w(0);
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
    TB[cs * 16 + ip] = (u32)(uintptr_t)ein; return dir;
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
    case 0x89: return reg ? (h & ~(1u << rm)) | (h >> rm & 1) << rg : h | adr;
    case 0x8B: return reg ? (h & ~(1u << rg)) | (h >> rg & 1) << rm : (h & ~(1u << rg)) | adr;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x55: case 0x56: case 0x57: case 0x68: case 0x6A: case 0x06: case 0x0E: case 0x16: case 0x1E: return h | 1u << SP;      /* legt nur 16 Bit ab */
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5D: case 0x5E: case 0x5F: return (h & ~(1u << (op & 7))) | 1u << SP;
    case 0x39: case 0x3B: case 0x85: case 0x09: case 0x0B: case 0x21: case 0x23: case 0x31: case 0x33: return h | 1u << rg | (reg ? 1u << rm : adr);
    case 0x3D: case 0xA9: return h | 1u << AX;
    case 0x81: case 0x83: if (reg && rm == SP) return h | 1u << SP; if (reg && (rg == 0 || rg == 5) && !uebertrag) return h & ~(1u << rm); return h | (reg ? 1u << rm : adr);
    case 0x8D: case 0xC4: case 0xC5: return (h & ~(1u << rg)) | adr;
    case 0x98: return h & ~(1u << AX);
    case 0x99: return h & ~(1u << DX);
    case 0xA1: return h & ~(1u << AX);
    case 0xA3: case 0x90: return h;
    case 0xC7: return reg ? h & ~(1u << rm) : h | adr;
    case 0xC6: return reg ? 255 : h | adr;
    case 0xF7: if (rg == 4 || rg == 6 || rg == 7) return (h & ~(1u << AX | 1u << DX)) | 1u << AX | (rg == 6 ? 1u << DX : 0) | (reg ? 1u << rm : adr);
        if (rg == 5) return (h & ~(1u << AX | 1u << DX)) | (reg ? 0 : adr); return 255;      /* IMUL erweitert beide selbst */
    case 0xFF: return rg < 2 && !reg ? h | adr : 255;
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
/* SAR hi,1 + RCR lo,1 (auch SHR + RCR, SHL + RCL): So schieben 16-Bit-Compiler 32-Bit-Zahlen. Rueckgabe: so viele solche Paare folgen ab i, 0: keins */
static int paare(const In *in, const u8 *lbl, int i, int n){
    int k = 0, a = in[i].m, b = i + 1 < n ? in[i+1].m : 0, r = RMM(&in[i]), q = b & 7; if (b >> 3 != (RG(&in[i]) == 4 ? 0xD0 >> 3 : 0xD8 >> 3) || r == q || r == SP || q == SP || r == BP || q == BP) return 0;
    while (k < 15 && i + 2 * k + 1 < n && in[i+2*k].op == 0xD1 && in[i+2*k].m == a && in[i+2*k+1].op == 0xD1 && in[i+2*k+1].m == b && !(k && lbl[i+2*k]) && !lbl[i+2*k+1]) k++;
    while (k && in[i+2*k-1].live) k--;       /* danach darf niemand die Flags lesen */
    return k; }
/* Vorzeichenvergleich a mit Konstante: beide um 16 Bit nach oben, die Konstante braucht dafuer nur einen Befehl */
static void vz_konst(int a, u32 k, In *e){ int b = x0; slli(a0, a, 16); if (k) { li(a1, k << 16); b = a1; } e->disp = (u16)(a0 | b << 8); e->m = 3; }
/* Hat der vorige Befehl das Byteregister r aus dem Speicher geladen, steht der Wert noch in a0 */
static int in_a0(const In *in, const u8 *lbl, int i, int r){
    return i && !lbl[i] && ((in[i-1].op == 0xAC && r == 0) || (in[i-1].op == 0x8A && MO(&in[i-1]) != 3 && RG(&in[i-1]) == r));
}
/* Ein Block; Rueckgabe wie uebersetzen() */
static u32 *block(u32 cs, u32 ip){
    In in[MAXI + 1]; int n = 0; u32 csb = cs * 16, p = ip, lin = csb + ip;
    int schleife = KO[lin]; s8 zi[MAXI + 1]; u8 lbl[MAXI + 1];
    if (schleife) KO[lin] = 2;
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
            if (!((d->op >= 0x70 && d->op < 0x80) || d->op == 0xE3) || ((p + d->imm) & 0xffff) <= d->ip || lieber(cs, (p + d->imm) & 0xffff, p)) break; }
        if (tbl[csb + p] || (vor_an && vtbl[csb + p]) || (p ^ ip) >> RASTER) break; }      /* festes 64-Byte-Raster: Einspruenge in ausgerollte Schleifen ueberlappen kaum */
#ifdef JIT_PRUEF
    quer[lin] = quersumme(lin); quer_n[lin] = (u8)(p - ip);
#endif
    /* Flags rueckwaerts; CL-Schieben mit lebenden Flags beendet den Block vorher */
    u32 L;
nochmal:
    if (!n) { int op = in[0].op;             /* allein der Interpreter kann den ersten Befehl: Dahinter geht es trotzdem weiter */
        if (op != 0xCF && op != 0x0F && op != 0xF1 && op != 0xF2 && op != 0xF3 && op != 0xF4 && op != 0xFF) ahnen(cs, ip + in[0].len + (op == 0xCD));
        tbl[lin] = (u32)(uintptr_t)st_plain; if (n_kette) { ausstieg(ip, 0, 1); tbl[lin] = (u32)(uintptr_t)st_plain; } return 0; }
    memset(lbl, 0, sizeof lbl);
    for (int i = 0; i < n; i++) { In *d = &in[i]; zi[i] = -1; if (!d->end || i == n - 1 || ((d->op == 0xEB || d->op == 0xE9) && !d->m)) continue;
        u32 z = (d->ip + d->len + d->imm) & 0xffff; for (int j = i + 1; j < n; j++) if (in[j].ip == z) { zi[i] = (s8)j; lbl[j] = 1; break; } }
    { In *e = &in[n-1]; u32 nip = (e->ip + e->len) & 0xffff; int op = e->op;
      if (!e->end) L = live_at(csb, nip, 1);
      else if ((op >= 0x70 && op < 0x80) || op == 0xE2 || op == 0xE3) L = live_at(csb, nip, TIEF) | live_at(csb, (nip + e->imm) & 0xffff, TIEF);
      else if (op == 0xE8 || op == 0xE9 || op == 0xEB) L = live_at(csb, (nip + e->imm) & 0xffff, TIEF);
      else if (op == 0x9A || op == 0xEA) L = live_at(e->imm2 * 16, e->imm, TIEF);
      else L = FALL; }
    blk_live = L; u8 vor[MAXI + 1];
    for (int i = n - 1; i >= 0; i--) { int op = in[i].op;
        if (i < n - 1 && in[i].end && (in[i].m || (op != 0xEB && op != 0xE9))) {
            if (op == 0xEB || op == 0xE9) L = 0;
            if (zi[i] >= 0) L |= vor[(int)zi[i]]; else { u32 k = live_at(csb, (in[i].ip + in[i].len + in[i].imm) & 0xffff, TIEF); L |= k; blk_live &= k; } }
        in[i].live = (u8)L;
        if ((op == 0xD2 || op == 0xD3) && L) { n = i; goto nochmal; }
        L = (L & ~in[i].fdef) | in[i].fuse; vor[i] = (u8)L; }
    /* Nur Null/Nichtnull gefragt: naechster Befehl ist JE/JNE und danach liest keiner mehr Z oder S */
    for (int i = 0; i + 1 < n; i++) if ((in[i+1].op & 0xFE) == 0x74 && !lbl[i+1] && !(in[i+1].live & FZ) && (in[i].fdef & FZ) && (in[i].live & FZ)) in[i].live |= FZN;
    u8 oben[MAXI + 1], ov[MAXI + 1]; { u32 h = 255;       /* oben[i]: nach Befehl i sauber zu halten */
      for (int i = n - 1; i >= 0; i--) { int op = in[i].op;
        if (in[i].end) { if (i == n - 1 || zi[i] < 0) { if (i == n - 1 || in[i].m || (op != 0xEB && op != 0xE9)) h = 255; } else h = ov[(int)zi[i]] | (in[i].m && (op == 0xEB || op == 0xE9) ? 0 : h); }
        if (i + 1 < n && bekannt(in, lbl, i + 1) >= 0) h |= 1u << RG(&in[i]);
        if (neuer_rahmen(&in[i])) h |= 1u << BP;
        oben[i] = (u8)h; h = oben_noetig(&in[i], h); ov[i] = (u8)h; } }
    const int bail0 = nbail; blk_n = n; jit_bloecke++;
#ifdef JIT_PRUEF
    len_[lin] = (u8)n; live_[lin] = (u8)blk_live; for (int i = 0; i < n; i++) if ((in[i].op & 0xFD) == 0xE4) live_[lin] = 255;     /* Zeitgeber: nicht wiederholbar */
#endif
    u32 *aussen = cp;
    if (schleife) flott(in, n, csb, ip, zi, lbl);
    u32 *dir = cp;                           /* Ruecksprung der normalen Fassung: ohne die Pruefungen von flott() */
    int zahlt = 1;
#ifndef JIT_GENAU
    if (n_kette) { zahlt = !nae_vw; for (int i = 0; i < n; i++) if (in[i].end && ((in[i].ip + in[i].len + in[i].imm) & 0xffff) == ip) zahlt = 1; }
#endif
    glied[n_kette].zahl = cp; glied[n_kette].bail = nbail; glied[n_kette].n = n; glied[n_kette].zahlt = (u8)(schleife ? 2 : zahlt); glied[n_kette].ip = ip;
    if (zahlt) { addi(LEFT, LEFT, -n); bail_wenn(BLT, LEFT, x0, ip, n); }
    int zu = 0; es_da = 0; sp_off = 0; sp_cp = 0; af0 = sf0 = 0; fw_cp = 0; u32 *marke[MAXI + 1];
    for (int i = 0; i < n; i++) {
        In *d = &in[i]; int op = d->op, wd = op & 1, rg = RG(d), reg = MO(d) == 3, rm = RMM(d); L = d->live;
        u32 nip = (d->ip + d->len) & 0xffff, rest = n - i;
        if (i && neuer_rahmen(&in[i-1])) rahmen_neu();
        if (i && schreibt_esbx(&in[i-1])) es_da = 0;
        if (lbl[i]) { sp_fest(); es_da = 0; af0 = sf0 = 0; fw_cp = 0; lang_zu = 1; marke[i] = cp; }
        if (op == 0x8B && reg && rg == SP && rm == BP) { sp_off = 0; mv(RX(SP), RX(BP)); sp_cp = 0; continue; }      /* was mit SP noch offen war, ist hinfaellig */
        if ((op == 0x81 || op == 0x83) && reg && rm == SP && (rg == 0 || rg == 5) && !L && (s16)d->imm > -1024 && (s16)d->imm < 1024) {
            sp_off += rg ? -(s16)d->imm : (s16)d->imm; if (sp_off < -1900 || sp_off > 1900) sp_fest(); continue; }
        if (d->end ? op != 0xE8 && op != 0x9A && op != 0xC2 && op != 0xC3 && op != 0xCA && op != 0xCB && (op != 0xFF || (reg && rm == SP)) : !sp_egal(d)) { if (d->end && op != 0xFF) sp_fest(); else sp_rund(); }
        if (op < 0x40 && (op & 7) < 6) {
            int o = op >> 3, k = op & 7;
            /* cmp + Jcc verschmelzen */
            int nj = o == 7 && verschmilzt(in, lbl, i, n) ? in[i+1].op & 15 : -1;
            if (nj >= 0) L = 0;
            int a, b;
            if (k >= 4) {
                a = wd ? RX(AX) : getb(0, a0);
                if (nj >= 12 && wd) { vz_konst(a, d->imm, &in[i+1]); continue; }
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
                if (reg) { a = RX(k == 1 ? rm : rg); b = RX(k == 1 ? rg : rm); if (o == 6 && a == b) { if (L & FA) af_null(); if (L & FC) mv(CF, x0); if (L & FO) mv(OF, x0); if (L & FZ) mv(ZSP, x0); mv(a, x0); continue; } }
                else { int v = k == 3 || o == 7 ? bekannt(in, lbl, i) : -1; if (v < 0) { mem(d); if ((k == 3 || o == 7) && fw_da() >= 0 && fw_art == 1) v = fw_r; else { ld16(a0); v = a0; } } a = k == 1 ? v : RX(rg); b = k == 1 ? RX(rg) : v; }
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
        case 0x06: case 0x0E: case 0x16: case 0x1E: getseg(a0, op >> 3); push_(a0); break;
        case 0x07: case 0x17: case 0x1F: pop_(a0); setseg(op >> 3, a0); break;
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: d_roh = !(oben[i] >> (op & 7) & 1); incdec(1, 0, RX(op & 7), RX(op & 7), L); break;
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: d_roh = !(oben[i] >> (op & 7) & 1); incdec(1, 1, RX(op & 7), RX(op & 7), L); break;
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            if (op == 0x54) { mv(a0, RX(SP)); push_(a0); sp_fest(); } else push_(RX(op & 7)); break;
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            if (op == 0x5C) { pop_(a0); sp_off = 0; sp_cp = 0; mv(RX(SP), a0); } else pop_(RX(op & 7)); break;
        case 0x68: case 0x6A: li(a0, d->imm); push_(a0); break;
        case 0x69: case 0x6B: if (reg) sext16(a0, RX(rm)); else { mem(d); ld16(a0); sext16(a0, a0); }
            li(a1, (u32)(s32)(s16)d->imm); mul(t0, a0, a1);
            if (L & (FC | FO)) { sext16(t1, t0); xor(t1, t1, t0); snez(CF, t1); if (L & FO) slli(OF, CF, 15); } zext16(RX(rg), t0); break;
        case 0x80: case 0x82: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); }
            if (rg == 7 && verschmilzt(in, lbl, i, n)) { int b = x0; if (d->imm) { li(a1, d->imm); b = a1; } in[i+1].disp = (u16)(a0 | b << 8); in[i+1].m = 1; break; }
            alu(rg, 0, rg == 7 ? -1 : a0, a0, 0, d->imm, 1, L); if (rg != 7) { if (reg) putb(rm, a0); else sb(a0, mb, mo); } break;
        case 0x81: case 0x83: { int a = a0, v = rg == 7 ? bekannt(in, lbl, i) : -1; if (reg) a = RX(rm); else if (v >= 0) a = v; else { mem(d);
                if (rg == 7 && verschmilzt(in, lbl, i, n) && fw_da() >= 0) {      /* im Register: beide Seiten 16 Bit nach oben schieben statt neu zu laden */
                    int b = x0; v = fw_r;
                    if (fw_art == 2 && (in[i+1].op & 15) >= 12) { if (d->imm) { li(a1, (u32)(s32)(s16)d->imm); b = a1; } in[i+1].disp = (u16)(v | b << 8); in[i+1].m = 3; break; }
                    if (fw_art == 1 && (in[i+1].op & 15) < 12) { if (d->imm) { li(a1, d->imm); b = a1; } in[i+1].disp = (u16)(v | b << 8); in[i+1].m = 2; break; }
                    vz_konst(v, d->imm, &in[i+1]); break; }
                if (rg == 7 && mpar == 0 && verschmilzt(in, lbl, i, n) && (in[i+1].op & 15) >= 12) { int b = x0; lh(a0, mb, mo); fw_neu(a0, 2); if (d->imm) { li(a1, (u32)(s32)(s16)d->imm); b = a1; } in[i+1].disp = (u16)(a0 | b << 8); in[i+1].m = 3; break; }
                ld16(a0); }
            if (rg == 7 && verschmilzt(in, lbl, i, n) && (in[i+1].op & 15) >= 12) { vz_konst(a, d->imm, &in[i+1]); break; }
            if (rg == 7 && verschmilzt(in, lbl, i, n)) { int b = x0; if (d->imm) { li(a1, d->imm); b = a1; } in[i+1].disp = (u16)(a | b << 8); in[i+1].m = 2; break; }
            d_roh = reg && (rg == 0 || rg == 5) && !(oben[i] >> rm & 1); alu(rg, 1, rg == 7 || !reg ? -1 : a, a, 0, d->imm, 1, L); d_roh = 0; if (rg != 7 && !reg) st16(t0); break; }
        case 0x84: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } getb(rg, a1); alu(4, 0, -1, a0, a1, 0, 0, L); break;
        case 0x85: if (reg) alu(4, 1, -1, RX(rm), RX(rg), 0, 0, L); else { mem(d); ld16(a0); alu(4, 1, -1, a0, RX(rg), 0, 0, L); } break;
        case 0x86: if (reg) { getb(rm, a0); getb(rg, a1); putb(rm, a1); putb(rg, a0); } else { mem(d); lbu(a0, mb, mo); getb(rg, a1); sb(a1, mb, mo); putb(rg, a0); } break;
        case 0x87: if (reg) { mv(a0, RX(rm)); mv(RX(rm), RX(rg)); mv(RX(rg), a0); } else { mem(d); ld16(a0); st16(RX(rg)); mv(RX(rg), a0); } break;
        case 0x88: if (reg) { getb(rg, a0); putb(rm, a0); } else { mem(d); if (rg < 4) sb(RX(rg), mb, mo); else { srli(a0, RX(rg & 3), 8); sb(a0, mb, mo); } } break;
        case 0x89: if (reg) mv(RX(rm), RX(rg)); else { mem(d); st16(RX(rg)); if (fw_cp == cp && oben[i] >> rg & 1) fw_art = 1; } break;
        case 0x8A: if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } putb(rg, a0); break;
        case 0x8B: { int v = bekannt(in, lbl, i); if (reg) v = RX(rm); if (v >= 0) { if (v != RX(rg)) mv(RX(rg), v); } else { mem(d); v = fw_da(); if (v >= 0 && (fw_art == 1 || !(oben[i] >> rg & 1))) { int art = fw_art; if (v != RX(rg)) { mv(RX(rg), v); fw_neu(RX(rg), art); } } else ld16(RX(rg)); } break; }
        case 0x8C: getseg(a0, rg & 3); if (reg) mv(RX(rm), a0); else { mem(d); st16(a0); } break;
        case 0x8D: { int r = offset(d, a0); mv(RX(rg), r); break; }
        case 0x8E: if (reg) setseg(rg, RX(rm)); else { mem(d); ld16(a0); setseg(rg, a0); } break;
        case 0x8F: pop_(a0); sp_fest(); if (reg) mv(RX(rm), a0); else { mem(d); st16(a0); } break;
        case 0x90: break;
        case 0x9C:                               /* PUSHF: get_flags() aus cpu.c */
            li(t1, (u32)(uintptr_t)pf_tab); andi(a0, ZSP, 255); add(t1, t1, a0); lbu(a0, t1, 0);      /* Paritaet und das feste Bit 1 */
            or(a0, a0, CF); if (!af_weg()) { andi(t0, AF, 16); or(a0, a0, t0); } seqz(t0, ZSP); slli(t0, t0, 6); or(a0, a0, t0); if (!sf_weg()) { srli(t0, ZSP, 24); andi(t0, t0, 128); or(a0, a0, t0); }
            srli(t0, OF, 15); andi(t0, t0, 1); slli(t0, t0, 11); or(a0, a0, t0);
            lw(t0, PCPU, OFFS(it)); or(a0, a0, t0); push_(a0); break;   /* DF ist hier 0 */
        case 0x9D:                               /* POPF; mit TF, DF oder wartendem Interrupt macht es der Interpreter */
            add(a5, t5, RX(SP)); lhu(a0, a5, 0); andi(t0, a0, 0x500); bail_wenn(BNE, t0, x0, d->ip, rest);
            li(t1, (u32)(uintptr_t)&irr); lw(t0, t1, 0); li(t1, (u32)(uintptr_t)&imr); lw(t1, t1, 0); xori(t1, t1, -1); and(t0, t0, t1); snez(t0, t0); slli(t0, t0, 9); and(t0, t0, a0); bail_wenn(BNE, t0, x0, d->ip, rest);
            addi(RX(SP), RX(SP), 2); andi(t0, a0, 0x200); sw(t0, PCPU, OFFS(it));
            if (L & FC) andi(CF, a0, 1); if (L & FA) andi(AF, a0, 16); if (L & FO) { srli(OF, a0, 11); andi(OF, OF, 1); slli(OF, OF, 15); }
            if (L & FZ) { srli(t0, a0, 1); andi(t0, t0, 2); ori(t0, t0, 1); srli(t1, a0, 7); andi(t1, t1, 1); sub(t1, x0, t1); slli(t1, t1, 8); or(t0, t0, t1); srli(t1, a0, 6); andi(t1, t1, 1); addi(t1, t1, -1); and(ZSP, t0, t1); }
            break;
        case 0xF3: li(a0, d->imm | (u32)(d->seg + 1) << 8); jal(t0, st_rep); es_da = 0; break;
        case 0xFA: lw(t0, PCPU, OFFS(it)); andi(t0, t0, ~0x200); sw(t0, PCPU, OFFS(it)); break;
        case 0xFB:                               /* STI; wartet schon ein Interrupt, macht es der Interpreter */
            li(t1, (u32)(uintptr_t)&irr); lw(t0, t1, 0); li(t1, (u32)(uintptr_t)&imr); lw(t1, t1, 0); xori(t1, t1, -1); and(t0, t0, t1); bail_wenn(BNE, t0, x0, d->ip, rest);
            lw(t0, PCPU, OFFS(it)); ori(t0, t0, 0x200); sw(t0, PCPU, OFFS(it)); break;
        case 0xE4: jal(t0, st_ein40[d->imm & 3]); es_da = 0; putb(0, a0); break;
        case 0xE6: getb(0, a0); jal(t0, st_aus43); es_da = 0; break;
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
            if (op == 0xD1 && reg && (rg == 7 || rg == 5 || rg == 4)) { int k = paare(in, lbl, i, n); if (k) {      /* 32 Bit in zwei Registern um k geschoben */
                int r2 = RMM(d + 1), hi = RX(rg == 4 ? r2 : rm), lo = RX(rg == 4 ? rm : r2); slli(t0, hi, 16); or(t0, t0, lo);
                if (rg == 7) srai(t0, t0, k); else if (rg == 5) srli(t0, t0, k); else slli(t0, t0, k);
                srli(hi, t0, 16); zext16(lo, t0); i += 2 * k - 1; es_da = 0; break; } }
            if (op == 0xD1 && reg && (rg == 4 || rg == 5)) while (c < 15 && !L && i + 1 < n && !lbl[i+1] && in[i+1].op == op && in[i+1].m == d->m) { c++; i++; L = in[i].live; }
            if (c > 1 && op == 0xD1 && rg == 5 && L & FO) { mv(OF, x0); L &= ~FO; }      /* vor dem letzten Schritt ist das oberste Bit schon 0 */
            if (wd) { if (reg) a = RX(rm); else { mem(d); ld16(a0); } schieb(rg, 1, a, a, c, L); if (!reg) st16(a0); }
            else { if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); } schieb(rg, 0, a0, a0, c, L); if (reg) putb(rm, a0); else sb(a0, mb, mo); } break; }
        case 0xD2: case 0xD3: { int a = a0; if (wd) { if (reg) a = RX(rm); else { mem(d); ld16(a0); } } else if (reg) getb(rm, a0); else { mem(d); lbu(a0, mb, mo); }
            andi(t1, RX(CX), 31);
            if (rg == 5) srl(t0, a, t1); else if (rg == 7) { if (wd) sext16(t0, a); else sext8(t0, a); sra(t0, t0, t1); } else sll(t0, a, t1);
            if (wd) { zext16(a, t0); if (!reg) st16(a0); } else { andi(a0, t0, 255); if (reg) putb(rm, a0); else sb(a0, mb, mo); } break; }
        case 0xC4: case 0xC5: mem(d); ld16o(a1, 2); ld16o(RX(rg), 0); setseg(op == 0xC4 ? ES : DS, a1); break;
        case 0xC6: if (reg) { li(a0, d->imm); putb(rm, a0); } else { mem(d); int v = x0; if (d->imm) { li(a0, d->imm); v = a0; } sb(v, mb, mo); } break;
        case 0xC7: if (reg) li(RX(rm), d->imm); else { mem(d); li(a0, d->imm); st16(a0); } break;
        case 0xC8: push_(RX(BP)); sp_rund(); mv(RX(BP), RX(SP)); if (d->imm) { li(t0, d->imm); sub(t0, RX(SP), t0); zext16(RX(SP), t0); } break;
        case 0xC9: sp_off = 0; sp_cp = 0; mv(RX(SP), RX(BP)); pop_(RX(BP)); break;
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
            case 6: srli(t0, RX(AX), 8); bail_wenn(BGEU, t0, a0, d->ip, rest); divu(t1, RX(AX), a0); mul(t2, t1, a0); sub(t2, RX(AX), t2); slli(t2, t2, 8); or(RX(AX), t1, t2); break;
            case 7: sext8(a0, a0); bail_wenn(BEQ, a0, x0, d->ip, rest); sext16(a1, RX(AX)); div_(t1, a1, a0); sext8(t0, t1); bail_wenn(BNE, t0, t1, d->ip, rest);
                mul(t2, t1, a0); sub(t2, a1, t2); andi(t1, t1, 255); andi(t2, t2, 255); slli(t2, t2, 8); or(RX(AX), t1, t2); break;
            } break;
        case 0xF7: { int a = a0; if (reg) a = RX(rm); else { mem(d); ld16(a0); }
            switch (rg) {
            case 0: case 1: alu(4, 1, -1, a, 0, d->imm, 1, L); break;
            case 2: xori(t0, a, -1); zext16(a, t0); if (!reg) st16(a0); break;
            case 3: mv(a1, a); alu(5, 1, a, x0, a1, 0, 0, L); if (!reg) st16(a0); break;
            case 4: mul(t0, RX(AX), a); srli(RX(DX), t0, 16); zext16(RX(AX), t0); if (L & (FC | FO)) { snez(CF, RX(DX)); slli(OF, CF, 15); } break;
            case 5: slli(a1, a, 16); slli(a2, RX(AX), 16); mulh(t0, a1, a2); srli(RX(DX), t0, 16); zext16(RX(AX), t0); if (L & (FC | FO)) { sext16(t1, t0); xor(t1, t1, t0); snez(CF, t1); slli(OF, CF, 15); } break;
            case 6: mv(a1, a); bail_wenn(BGEU, RX(DX), a1, d->ip, rest); slli(t0, RX(DX), 16); or(t0, t0, RX(AX)); divu(t1, t0, a1); mul(t2, t1, a1); sub(RX(DX), t0, t2); mv(RX(AX), t1); break;
            case 7: sext16(a1, a); bail_wenn(BEQ, a1, x0, d->ip, rest); slli(t0, RX(DX), 16); or(t0, t0, RX(AX)); div_(t1, t0, a1); sext16(t2, t1); bail_wenn(BNE, t2, t1, d->ip, rest);
                mul(t2, t1, a1); sub(t2, t0, t2); zext16(RX(DX), t2); zext16(RX(AX), t1); break;
            } break; }
        /* --- Blockenden --- */
        case 0xE8: li(a0, nip); push_(a0); ruf((s32)((nip + d->imm) & 0xffff), cs, nip); zu = 1; break;
        case 0xE9: case 0xEB: { u32 z = (nip + d->imm) & 0xffff; if (i + 1 < n && d->m) { sprung(bra(BEQ, x0, x0), i, n, zi[i], ip, nip, z, dir); break; } if (i + 1 < n) break; if (z == ip) jal(x0, dir); else weiter(z, z >= nip); zu = 1; break; }
        case 0x9A: li(a0, cs); push_(a0); li(a0, nip); push_(a0); li(a0, d->imm2); setseg(CS, a0); ruf((s32)d->imm, d->imm2, nip); zu = 1; break;
        case 0xEA: li(a0, d->imm2); setseg(CS, a0); ziel_cs = d->imm2; ausstieg(d->imm, 0, 1); zu = 1; break;
        case 0xC2: case 0xC3: rk_platz(); lw(ra, t2, OFFS(rk)); pop_(a0); li(a2, cs << 16); or(a2, a2, a0); sp_fest(); if (op == 0xC2) { li(t0, d->imm); add(RX(SP), RX(SP), t0); } indirekt(a0, -2); zu = 1; break;
        case 0xCA: case 0xCB: rk_platz(); lw(ra, t2, OFFS(rk)); pop_(a0); pop_(a1); slli(a2, a1, 16); or(a2, a2, a0); sp_fest(); if (op == 0xCA) { li(t0, d->imm); add(RX(SP), RX(SP), t0); } setseg(CS, a1); indirekt(a0, -2); zu = 1; break;
        case 0xE2: addi(RX(CX), RX(CX), -1); zext16(RX(CX), RX(CX)); /* fallthrough */
        case 0xE3: { u32 *b = bra(op == 0xE2 ? BNE : BEQ, RX(CX), x0); zu = sprung(b, i, n, zi[i], ip, nip, (nip + d->imm) & 0xffff, dir); break; }
        case 0xFF: if (rg == 6) { if (reg) { mv(a0, RX(rm)); } else { mem(d); ld16(a0); } push_(a0); break; }
            if (rg < 2) { int a = a0; if (reg) a = RX(rm); else { mem(d); ld16(a0); } incdec(1, rg, reg ? a : -1, a, L); if (!reg) st16(t0); break; }
            if (rg == 2 || rg == 4) { if (reg) mv(a0, RX(rm)); else { mem(d); ld16(a0); } if (rg == 4) { sp_fest(); if (d->seg == CS && !reg && MO(d) && rm == 7) sprungtabelle(cs, ip, d->disp); } if (rg == 2) { li(a2, cs << 16); or(a2, a2, a0); li(a1, nip); push_(a1); ruf(-1, 0, nip); } else indirekt(a0, -1); zu = 1; break; }
            mem(d); ld16o(a0, 0); ld16o(a1, 2); if (rg == 3) { li(a2, cs); push_(a2); li(a2, nip); push_(a2); setseg(CS, a1); slli(a2, a1, 16); or(a2, a2, a0); ruf(-1, 0, nip); zu = 1; break; } sp_fest(); setseg(CS, a1); mv(a2, t0); indirekt(a0, a2); zu = 1; break;
        default: if (op >= 0x70 && op < 0x80) {
                u32 *b = d->m ? cmp_zweig(op & 15, d->m - 1, d->disp & 255, d->disp >> 8) : zweig(op & 15);
                zu = sprung(b, i, n, zi[i], ip, nip, (nip + d->imm) & 0xffff, dir); break; }
        }
    }
    if (!zu && neuer_rahmen(&in[n-1])) rahmen_neu();
    if (!zu) sp_fest();
    if (!zu) weiter((in[n-1].ip + in[n-1].len) & 0xffff, 1);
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
      if (e->end && z <= e->ip && ((op >= 0x70 && op < 0x80) || op == 0xE2 || op == 0xEB || op == 0xE9) && !KO[csb + z]) { KO[csb + z] = 1;
          if (!vor_an) vormerken(dran, cs, z); else if (ve_h - ve_t < ZIELE) verdacht[ve_h++ & (ZIELE - 1)] = cs << 16 | z; } }
    TB[lin] = (u32)(uintptr_t)st_plain;        /* vorlaeufig, bis kette_ende() */
    glied[n_kette].lin = lin; glied[n_kette].aussen = aussen; glied[n_kette].dir = dir;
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
static s32 sprungweite(u32 v){ return (v & 127) == 0x63 ? (s32)v >> 31 << 12 | (s32)((v >> 7 & 1) << 11 | (v >> 25 & 63) << 5 | (v >> 8 & 15) << 1) : (s32)v >> 31 << 20 | (s32)((v >> 12 & 255) << 12 | (v >> 20 & 1) << 11 | (v >> 21 & 1023) << 1); }
#define ORD_MAX 4096
/* Wartet der Zweig an p auf einen Ladewert und ueberspringt er nur ein kurzes Stueck, laeuft das dahinter Folgende auf beiden Wegen. Bis zu
 * zwei davon unabhaengige Befehle wandern vor den Zweig in die Wartezeit. ziel[] zaehlt, wer wohin springt. Alle Abstaende bleiben gleich. */
#ifndef VOR_WEIT
#define VOR_WEIT 12
#endif
static void vorziehen(u32 *a, int l, u8 *ziel, int p){
    u32 v = a[p]; int j = p + sprungweite(v) / 4, s1_ = v >> 15 & 31, s2_ = v >> 20 & 31, frei = 0; Bf b;
    if (j < p + 2 || j > p + VOR_WEIT || j >= l || ziel[j] != 1) return;
    for (int d = 1; d <= 2 && p - d >= 0; d++) { if (!zerlege_rv(a[p - d], &b)) break; if (b.z && b.lat && (b.z == s1_ || b.z == s2_)) { frei = 3 - d; break; } if (ziel[p - d + 1]) break; }
    if (!frei || ziel[p]) return;
    u32 liest = 1u << s1_ | 1u << s2_, schreibt = 0; int mem = 0;      /* was die uebersprungenen und die stehen gebliebenen Befehle benutzen */
    for (int i = p + 1; i < j; i++) { if (ziel[i] || !zerlege_rv(a[i], &b)) return; liest |= 1u << b.q1 | 1u << b.q2; schreibt |= 1u << b.z; mem |= b.mem; }
    for (int i = j, n = 0; i < l && n < 8 && frei; i++, n++) {
        if ((i > j && ziel[i]) || !zerlege_rv(a[i], &b)) return;
        u32 q = (1u << b.q1 | 1u << b.q2) & ~1u, z = 1u << b.z & ~1u;
        if (z && !(z & (liest | schreibt)) && !(q & schreibt) && !(b.mem & 2) && !(b.mem && mem & 2)) {
            u32 h = a[i]; for (int k = i; k > p; k--) a[k] = a[k - 1]; a[p] = h; ziel[j] = 0; ziel[++j] = 1; p++; frei--; if (z & (1u << s1_ | 1u << s2_)) return; continue; }
        liest |= q; schreibt |= z; mem |= b.mem; }
}
static void ordnen(u32 *a, u32 *e){
    static u8 ziel[ORD_MAX + 1]; static Bf b[32]; int l = (int)(e - a); if (l > ORD_MAX) return; memset(ziel, 0, (size_t)l + 1);
    for (int i = 0; i < l; i++) { u32 v = a[i], op = v & 127; s32 o; if (op != 0x63 && op != 0x6F) continue;
        if (op == 0x6F && (v >> 7 & 31) == t0) for (int k = 1; k <= 3 && i + k <= l; k++) ziel[i + k] = 9;      /* dahinter koennen zwei Datenwoerter stehen */
        o = i + sprungweite(v) / 4; if (o >= 0 && o < l && ziel[o] < 9) ziel[o]++; }
    for (int i = 0; i < n_fest; i++) { int o = (int)(ord_fest[i] - a); for (int k = -2; k <= 0; k++) if (o + k >= 0 && o + k < l) ziel[o + k] = 9; }
    for (int i = 1; i < l; i++) if ((a[i] & 127) == 0x63 && !ziel[i]) vorziehen(a, l, ziel, i);
    for (int p = 0; p < l; ) { int n = 0, wartet = 0;
        for (; n < 32 && p + n < l && (!n || !ziel[p + n]) && zerlege_rv(a[p + n], &b[n]); n++) for (int d = 1; d <= 2 && d <= n; d++) { const Bf *x = &b[n - d]; if (x->z && x->lat >= d && (x->z == b[n].q1 || x->z == b[n].q2)) wartet = 1; }
        u32 v = p + n < l ? a[p + n] : 0; int zw = (v & 127) == 0x63, e1_ = zw ? v >> 15 & 31 : 0, e2_ = zw ? v >> 20 & 31 : 0;
        if (zw) for (int d = 1; d <= 2 && d <= n; d++) { const Bf *x = &b[n - d]; if (x->z && x->lat >= d && (x->z == e1_ || x->z == e2_)) wartet = 1; }
        if (wartet && n > 2) ordne(a + p, b, n, e1_, e2_); p += n ? n : 1; } }
/* --- Kurzbefehle: Letzter Schritt. Was als 16-Bit-Befehl geht, wird einer, damit mehr Code in den Befehlscache passt. Der Code rueckt dabei
 * zusammen; was in ihn hineinzeigt, zieht mit: Spruenge, tbl[], offen[], die Einstiege und die Woerter hinter jal t0. Auf 4 Byte ausgerichtet
 * bleiben Sprungziele (sonst kostet ein langer Befehl dort einen Holtakt mehr) und alles, was verketten() spaeter umschreibt; dafuer bleibt
 * notfalls ein Befehl davor lang. */
#define K8(r) (((r) & 24) == 8)              /* x8 bis x15: nur sie passen in die 3-Bit-Felder */
static u32 kurz(u32 i, s32 o){               /* 16-Bit-Fassung oder 0; o: Sprungweite, bei Zielen ausserhalb 1 << 20 */
    u32 op = i & 127, d = i >> 7 & 31, f3 = i >> 12 & 7, a = i >> 15 & 31, b = i >> 20 & 31, u = (u32)o; s32 im = (s32)i >> 20; u32 k6 = ((u32)im >> 5 & 1) << 12 | ((u32)im & 31) << 2; int klein = im >= -32 && im < 32;
    switch (op) {
    case 0x13:
        if (f3 == 0) { if (!d) return !a && !im ? 1 : 0; if (!a) return klein ? 0x4001u | d << 7 | k6 : 0; if (!im) return 0x8002u | d << 7 | a << 2; return a == d && klein ? 1u | d << 7 | k6 : 0; }
        if (a != d || !d) return 0;
        if (f3 == 1) return b ? 2u | d << 7 | b << 2 : 0;
        if (f3 == 5 && K8(d) && b) return 0x8001u | (i >> 30 & 1) << 10 | (d & 7) << 7 | b << 2;
        return f3 == 7 && K8(d) && klein ? 0x8801u | (d & 7) << 7 | k6 : 0;
    case 0x33:
        if (!d) return 0;
        if (f3 == 0 && !(i >> 25)) { if (!a || !b) return a | b ? 0x8002u | d << 7 | (a | b) << 2 : 0; return a == d ? 0x9002u | d << 7 | b << 2 : b == d ? 0x9002u | d << 7 | a << 2 : 0; }
        if (!K8(a) || !K8(b) || (a != d && b != d)) return 0;
        if (f3 == 0) return i >> 25 == 32 && a == d ? 0x8C01u | (d & 7) << 7 | (b & 7) << 2 : 0;
        if (i >> 25 || f3 < 4 || f3 == 5) return 0;
        return 0x8C01u | (f3 == 4 ? 1u : f3 - 4) << 5 | (d & 7) << 7 | ((a == d ? b : a) & 7) << 2;
    case 0x37: { s32 v = (s32)i >> 12; return d && d != 2 && v && v >= -32 && v < 32 ? 0x6001u | d << 7 | ((u32)v >> 5 & 1) << 12 | ((u32)v & 31) << 2 : 0; }
    case 0x03: return f3 == 2 && K8(d) && K8(a) && !((u32)im & ~124u) ? 0x4000u | ((u32)im >> 3 & 7) << 10 | (a & 7) << 7 | ((u32)im >> 2 & 1) << 6 | ((u32)im >> 6 & 1) << 5 | (d & 7) << 2 : 0;
    case 0x23: { u32 w_ = i >> 25 << 5 | d; return f3 == 2 && K8(b) && K8(a) && !(w_ & ~124u) ? 0xC000u | (w_ >> 3 & 7) << 10 | (a & 7) << 7 | (w_ >> 2 & 1) << 6 | (w_ >> 6 & 1) << 5 | (b & 7) << 2 : 0; }
    case 0x67: return !d && a && !im && !f3 ? 0x8002u | a << 7 : 0;
    case 0x6F: return !d && o >= -2048 && o < 2048 ? 0xA001u | (u >> 11 & 1) << 12 | (u >> 4 & 1) << 11 | (u >> 8 & 3) << 9 | (u >> 10 & 1) << 8 | (u >> 6 & 1) << 7 | (u >> 7 & 1) << 6 | (u >> 1 & 7) << 3 | (u >> 5 & 1) << 2 : 0;
    case 0x63: return f3 < 2 && !b && K8(a) && o >= -256 && o < 256 ? 0xC001u | f3 << 13 | (u >> 8 & 1) << 12 | (u >> 3 & 3) << 10 | (a & 7) << 7 | (u >> 6 & 3) << 5 | (u >> 1 & 3) << 3 | (u >> 5 & 1) << 2 : 0; }
    return 0; }
static u8 k_art[ORD_MAX + 3]; static u16 k_neu[ORD_MAX + 1];      /* art: 1 bleibt lang, 2 ausgerichtet, 4 wird kurz, 8 Zeiger in den Code, 16 kein Befehl; neu: Halbworte ab Anfang */
#ifdef KURZ_PRUEF
#include "kurzpruef.h"
#endif
static u32 *kuerzen(u32 *start, u32 offen0, u32 *c){      /* gibt die neue Lage von c zurueck */
    int n = (int)(cp - start); if (n > ORD_MAX) return c; u8 *t = k_art; memset(t, 0, (size_t)n + 1);
    for (int k = 0; k < n_fest; k++) { int i = (int)(ord_fest[k] - start); t[i - 2] = 1 | 2 | 8 | 16; t[i - 1] = 1 | 16; t[i] |= 2; }
    for (int i = 0; i < n; i++) { u32 v = start[i], op = v & 127; if (t[i] & 16) continue;
        if (op == 0x17) { t[i] |= 3; t[i + 1] |= 1; t[i + 2] |= 1; }      /* rk_ablegen(): bis zur Rueckkehrstelle genau RK_WEG Byte */
        if (op != 0x63 && op != 0x6F) continue;
        u32 *z = start + i + sprungweite(v) / 4; if (z >= start && z <= cp) { if (op == 0x63 || start + i < lw_a || start + i >= lw_e) t[z - start] |= 2; continue; }      /* vom langen Weg zurueck geht es selten: dort nicht ausrichten */
        if (op == 0x6F && (v >> 7 & 31) == t0) { t[i] |= 3; if (z == st_patch || z == st_nopatch) t[i + 1] |= 1 | 16; else if (z == st_patch_ruf) { t[i + 1] |= 1 | 16; t[i + 2] |= 1 | 8 | 16; } } }
    { int k0 = (int)(ord_fest[0] - start) - 2; for (int i = k0; i < n; i++) if ((start[i] & 127) == 0x6F && !(t[i] & 16)) { int j = i + sprungweite(start[i]) / 4; if (j < k0) t[i] |= 1; } }
    t[n] |= 2; int h = 0, letzt = -1, vspr = 0;
    for (int i = 0; i <= n; i++) { if (t[i] & 2) { if (h & 1) { t[letzt] &= (u8)~4; h++; } letzt = -1; } if (i == n) break; u32 v = start[i], op = v & 127; s32 o = 0; if (op == 0x63 || op == 0x6F) { o = sprungweite(v); if (i + o / 4 < 0 || i + o / 4 > n) o = 1 << 20; }
        int spr = op == 0x63 || op == 0x6F || op == 0x67, paar = spr && vspr && h & 1; vspr = spr;      /* zwei Spruenge in einem Wort teilen sich einen Eintrag der Sprungvorhersage */
        h += 2; if (!(t[i] & 1) && !paar && kurz(v, o)) { t[i] |= 4; letzt = i; h--; } }      /* die Weiten schrumpfen nur noch */
    h = 0; for (int i = 0; i <= n; i++) { k_neu[i] = (u16)h; h += t[i] & 4 ? 1 : 2; }
    u16 *z = (u16 *)start;
#define NEU(p) ((u32)(uintptr_t)(z + k_neu[(u32 *)(uintptr_t)(p) - start]))
#ifdef KURZ_PRUEF
    kp_vorher(start, n, offen0, c);
#endif
    for (int i = 0; i < n; i++) { u32 v = start[i], op = v & 127; u16 *q = z + k_neu[i]; s32 o = 0;
        if (t[i] & 16) { if (t[i] & 8) v = NEU(v & ~3u) | (v & 3); }
        else if (op == 0x63 || op == 0x6F) { o = sprungweite(v); int j = i + o / 4; o = j >= 0 && j <= n ? ((s32)k_neu[j] - (s32)k_neu[i]) * 2 : o + (i * 4 - (s32)k_neu[i] * 2); v = op == 0x6F ? jenc((int)(v >> 7 & 31), o) : benc((int)(v >> 12 & 7), (int)(v >> 15 & 31), (int)(v >> 20 & 31), o); }
        if (op == 0x63 && !(t[i] & 20)) { int j = i + sprungweite(start[i]) / 4; if (j > i && j < n && start[j] == jenc(t0, (s32)((u8 *)st_patch - (u8 *)(start + j)))) start[j+1] = (start[j+1] & 0x8000ffff) | (u32)(k_neu[j] - k_neu[i]) << 16; }      /* s. verketten() */
        if (t[i] & 4) *q = (u16)kurz(v, o); else { q[0] = (u16)v; q[1] = (u16)(v >> 16); } }
    for (int k = 0; k < n_kette; k++) { u32 *e = &TB[glied[k].lin]; if (*e >= (u32)(uintptr_t)start && *e < (u32)(uintptr_t)cp) *e = NEU(*e); }
    for (u32 k = offen0; k < noffen; k++) { u32 p = offen[k].p; offen[k].p = NEU(p & ~1u) | (p & 1); }
    c = (u32 *)(uintptr_t)NEU(c); cp = start + k_neu[n] / 2;
#ifdef KURZ_PRUEF
    kp_nachher(start, n, offen0, c);
#endif
    return c;
}
#undef NEU
static u32 *ruf_wort;                        /* Datenwort mit der Adresse des Rufs */
static void kette_ende(u32 cs){
    lange_wege(); nlang = 0;
    { int k = 0; for (int i = 1; i < n_kette; i++) if (!glied[i].zahlt) k += glied[i].n;
      k = glied[0].n + (k + 1) / 2;        /* geschaetzt: Viele Durchlaeufe verlassen die Kette vor dem Ende, erstattet wird dann nichts */
      if (glied[0].zahlt == 1 && k > glied[0].n) { *glied[0].zahl = (*glied[0].zahl & 0xfffff) | (u32)-k << 20; bail[glied[0].bail].rest = (u32)k; }
      if (glied[0].zahlt == 2) for (int i = 1; i < n_kette; i++) if (!glied[i].zahlt)      /* hier hat der Schleifenkopf nichts fuer sie bezahlt: nichts erstatten, sonst liefe die Schleife ewig */
          for (int j = glied[i].bail; j < (i + 1 < n_kette ? glied[i+1].bail : nbail); j++) bail[j].rest = 0; }
    if (ruf_p) {                             /* erster Durchlauf eines Rufs: Ziel uebersetzen lassen, danach springt ruf_p direkt */
        *ruf_p = jenc(ra, (s32)((u8 *)cp - (u8 *)ruf_p));
        if (noffen < ZIELE) { offen[noffen].p = (u32)(uintptr_t)ruf_p | 1; offen[noffen++].ziel = ruf_ziel; }
        jal(t0, st_patch_ruf); w(ruf_ziel & 0xffff); ruf_wort = cp; w((u32)(uintptr_t)ruf_p | 1); }
    ziel_cs = cs;                            /* ein ferner Sprung am Ende gilt nicht fuer die Seitenausstiege */
    for (int i = 0; i < nbail; i++) { int a = bail[i].art;
#ifndef JIT_GENAU         /* Zeitbudget nicht erstatten: so kommen die Zweige ohne Umweg aus */
        if (a == 1 || a == 2) bail[i].rest = 0;
        if (a == 2) { s32 o = (s32)((u8 *)bail[i].wo - (u8 *)bail[i].p); u32 v = *bail[i].p; if (o > -4000) { *bail[i].p = benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, o); continue; } }
#endif
        fix(bail[i].p); if (a == 4) { jal(x0, st_rueck); continue; }
        if (a && bail[i].rest) addi(LEFT, LEFT, (int)bail[i].rest);
        if (!a) ausstieg(bail[i].ip, bail[i].rest, 0); else if (a == 1) ausstieg(bail[i].ip, 0, bail[i].vw ? 3 : 1); else jal(x0, bail[i].wo); }
    for (int i = 0; i < n_kette; i++) { u32 *ein, *h = kopfteil(cs, &ein);
        if (glied[i].zahlt) { h[0] = 0; ein[-2] = (u32)(uintptr_t)glied[i].aussen; jal(x0, glied[i].aussen); }
        else { addi(LEFT, LEFT, -glied[i].n); u32 *b = bra(BLT, LEFT, x0); jal(x0, glied[i].aussen); fix(b); ausstieg(glied[i].ip, (u32)glied[i].n, 0); } TB[glied[i].lin] = (u32)(uintptr_t)ein; }
}
/* --- Saeubern: laeuft vor ordnen() ueber den fertigen Code einer Kette (nicht ueber flott(), Ausstiege und Einstiege).
 * Vorwaerts bekommt jeder Wert eine Nummer; gleiche Rechnung und gleiche Speicherstelle geben dieselbe. Was schon in einem Register steht,
 * wird nicht noch einmal geladen oder gerechnet. Seitenausstiege stoeren nicht, an Sprungzielen und Aufrufen beginnt es von vorn.
 * Rueckwaerts faellt weg, was niemand mehr liest; dabei zaehlt auch, ob nur die unteren 16 Bit gebraucht werden. An Ausstiegen leben der ganze
 * x86-Zustand und die Zeiger, die Hilfsregister t0-t2, a0-a2, a4, a5 und ra nicht. verlege() schiebt den Rest zusammen. */
#define SPRUNG_IN 1                          /* Kennzeichen je Wort: Sprungziel; Rueckkehr eines langen Wegs; Daten; faellt weg */
#define LANG_IN 2
#define DATEN 4
#define WEG 8
#define ZONE 16                              /* unangetastet */
#define VOR_IN 32                            /* nur Vorwaertsspruenge aus demselben Code, der erste steht bei s_von[] */
#define SAUBER 64                            /* Blockanfang: alle x86-Register ausser SP sind oben sauber */
static u8 s_art[ORD_MAX + 1]; static u16 s_von[ORD_MAX + 1];
typedef struct { u32 k1, k2, halt; u16 wurzel; u8 saub, erst; } Wert;      /* k1, k2: Rechnung; halt: Register, die ihn halten, erst: das aelteste; wurzel: Wert mit denselben unteren 16 Bit; saub: < 2^saub */
#define WERTE 1024
#define W_KONST 1
#define W_NULL 2                             /* wurzel null- oder vorzeichenerweitert */
#define W_VORZ 3
#define W_NEU 4
static Wert wt[WERTE]; static u16 wr[32], wr_seit[32], wt_hash[256];      /* wr_seit: Stelle, an der das Register zuletzt beschrieben wurde */ static int wt_n;
#define MERK 8
static struct { u16 basis, wert; s16 o; u8 n; u16 seit; } sp_[MERK]; static int nsp, spn, w_i;       /* bekannte Speicherstellen */
static void wt_leer(int sauber){              /* k1, k2 und wurzel der ersten 32 aendern sich nie */
    Wert *q = wt; if (!q[1].wurzel) for (int i = 0; i < 32; i++) q[i].wurzel = (u16)i;
    for (int i = 0; i < 32; i++, q++) { q->halt = 1u << i; q->erst = (u8)i; q->saub = 32; wr[i] = (u16)i; wr_seit[i] = (u16)w_i; }
    wt[0].saub = 0; if (sauber) for (int i = 0; i < 8; i++) if (i != SP) wt[RX(i)].saub = 16; wt_n = 32; nsp = spn = 0; }
static int wert(u32 k1, u32 k2, int saub){
    u32 h = ((k1 >> 10) ^ (k1 + k2 * 5)) * 0x9E3779B1u >> 24; int e = wt_hash[h]; if (e >= 32 && e < wt_n && wt[e].k1 == k1 && wt[e].k2 == k2) return e;
    e = wt_n++; wt_hash[h] = (u16)e; Wert *q = &wt[e]; q->k1 = k1; q->k2 = k2; q->halt = 0; q->wurzel = (u16)e; q->saub = (u8)(saub > 32 ? 32 : saub); q->erst = 0; return e; }
static int w_neu(int saub){ int e = wt_n++; Wert *q = &wt[e]; q->k1 = W_NEU; q->halt = 0; q->wurzel = (u16)e; q->saub = (u8)saub; return e; }       /* nichts darueber bekannt */
static int bits(u32 v){ return v ? 32 - __builtin_clz(v) : 0; }
static int w_konst(u32 v){ return v ? wert(W_KONST, v, bits(v)) : 0; }
static int w_null(int v){ if (wt[v].saub <= 16) return v; v = wt[v].wurzel; if (wt[v].saub <= 16) return v; int e = wert(W_NULL, (u32)v, 16); wt[e].wurzel = (u16)v; return e; }
static int w_vorz(int v){ if (wt[v].k1 == W_VORZ || wt[v].saub <= 15) return v; v = wt[v].wurzel; if (wt[v].saub <= 15) return v; int e = wert(W_VORZ, (u32)v, 32); wt[e].wurzel = (u16)v; return e; }
static int w_byte(int v){ if (wt[v].saub <= 8) return v; v = wt[v].wurzel; return wt[v].saub <= 8 ? v : wert(0x0FF07013, (u32)v, 8); }
#define ALT(r) (wt[wr[r]].erst == (r) ? (r) : halter(wr[r]))      /* aeltestes Register mit demselben Wert wie r */
static int halter(int v){ u32 m = wt[v].halt; return !m ? -1 : m >> wt[v].erst & 1 ? wt[v].erst : __builtin_ctz(m); }
static int halter16(int v_){ int v = wt[v_].wurzel, h = halter(v); if (h < 0 && wt[v].saub <= 16) return halter(v_); if (h < 0) h = halter(w_null(v)); if (h < 0) h = halter(w_vorz(v)); return h < 0 ? halter(v_) : h; }       /* Register mit denselben unteren 16 Bit */
static inline __attribute__((always_inline)) void w_setze(int d, int v){ u32 bit = 1u << d; wt[wr[d]].halt &= ~bit; Wert *q = &wt[v]; u32 m = q->halt; if (!m) q->erst = (u8)d; q->halt = m | bit; wr[d] = (u16)v; wr_seit[d] = (u16)w_i; }
static void w_merke(int b, int o, int n, int v){ int j = nsp < MERK ? nsp++ : (spn = spn + 1 < MERK ? spn + 1 : 0); sp_[j].basis = (u16)b; sp_[j].o = (s16)o; sp_[j].n = (u8)n; sp_[j].wert = (u16)v; sp_[j].seit = (u16)w_i; }
/* Hier kommen Vorwaertsspruenge herein, der erste von Stelle s: Was seither beschrieben wurde, ist unbekannt, alles aeltere gilt auf jedem Weg */
static void w_treffen(int s){ int m = 0; for (int r = 1; r < 32; r++) if (wr_seit[r] > s || r == LEFT) w_setze(r, w_neu(32)); for (int j = 0; j < nsp; j++) if (sp_[j].seit <= s) sp_[m++] = sp_[j]; nsp = m; }
static int w_rechne(u32 v){                  /* Wert des Rechenbefehls v */
    u32 op = v & 127, f3 = v >> 12 & 7; int a = wr[v >> 15 & 31], sa = wt[a].saub; s32 im = (s32)v >> 20;
    if (op == 0x37) return w_konst(v & 0xfffff000u);
    if (op == 0x13) { u32 k1 = v & 0xfff0707fu; const Wert *q = &wt[a]; int n = im & 31;
        switch (f3) {
        case 0: if (!im) return a; if (!a) return w_konst((u32)im); if (q->k1 == W_KONST) return w_konst(q->k2 + (u32)im); return wert(k1, (u32)a, im > 0 && sa < 32 ? (sa > 11 ? sa : 11) + 1 : 32);
        case 1: if (!a || !n) return a; if (n >= 16) a = q->wurzel; return wert(k1, (u32)a, wt[a].saub + n);
        case 5: if (!a || !n) return a; if ((q->k1 & 0xfe00707f) == 0x1013 && (int)(q->k1 >> 20 & 31) == n) { int u = (int)q->k2; if (wt[u].saub + n <= (im & 0x400 ? 31 : 32)) return u; if (n == 16) return im & 0x400 ? w_vorz(u) : w_null(u); }
            return wert(k1, (u32)a, im & 0x400 && sa == 32 ? 32 : sa > n ? sa - n : 0);
        case 7: if (im < 0) return wert(k1, (u32)a, sa); { int b = bits((u32)im); if (!(im & (im + 1)) && sa <= b) return a; return wert(k1, q->wurzel, sa < b ? sa : b); }
        case 4: case 6: return wert(k1, (u32)a, im < 0 ? 32 : sa > bits((u32)im) ? sa : bits((u32)im));
        default: return wert(k1, (u32)a, 1); } }
    int b = wr[v >> 20 & 31], sb_ = wt[b].saub, mx = sa > sb_ ? sa : sb_, sw_ = 0, s = 32; u32 f7 = v >> 25;
    if (f7 == 0) switch (f3) {
        case 0: if (!a) return b; if (!b) return a; s = mx + 1; sw_ = 1; break;
        case 3: s = 1; break; case 2: s = 1; break; case 5: s = sa; break;
        case 4: s = mx; sw_ = 1; break;
        case 6: if (!a || a == b) return b; if (!b) return a; s = mx; sw_ = 1; break;
        case 7: if (a == b) return a; s = sa < sb_ ? sa : sb_; sw_ = 1; break; }
    else if (f7 == 32 && f3 == 0) { if (!b) return a; const Wert *q = &wt[a]; if ((q->k1 & 0xfe00707f) == 0x33) { if ((int)(q->k2 >> 16) == b) return (int)(q->k2 & 0xffff); if ((int)(q->k2 & 0xffff) == b) return (int)(q->k2 >> 16); } }
    else if (f7 == 1 && f3 == 0) { s = sa + sb_; sw_ = 1; }
    if (sw_ && a > b) { int t = a; a = b; b = t; }
    return wert(v & 0xfe00707fu, (u32)a | (u32)b << 16, s); }
static u8 s_alt[ORD_MAX + 1];                /* Register, das die unteren 16 Bit des Ergebnisses schon haelt */
#define MV(d, s) ((u32)(s) << 15 | (u32)(d) << 7 | 0x13)
static void vorwaerts(u32 *a, int von, int bis){
    w_i = von; wt_leer(1); int zone = 0;
    for (int i = von; i < bis; i++) {
        u8 k = s_art[i]; if (k & (DATEN | ZONE)) { zone = 1; continue; } w_i = i;
        if (zone || k & SPRUNG_IN || wt_n > WERTE - 48) { wt_leer(k & SAUBER); zone = 0; } else if (k & VOR_IN) w_treffen(s_von[i]); if (k & LANG_IN) w_setze(a4, w_neu(32));
        u32 v = a[i], op = v & 127, f3 = v >> 12 & 7; int d = v >> 7 & 31, s = v >> 15 & 31, q = v >> 20 & 31, e, h; s_alt[i] = 0;
        if (op == 0x13 || op == 0x33 || op == 0x37) {
            if (op != 0x37) { s = f3 == 1 && op == 0x13 && q >= 16 ? halter16(wr[s]) : ALT(s); v = (v & ~(31u << 15)) | (u32)s << 15; if (op == 0x33) v = (v & ~(31u << 20)) | (u32)ALT(q) << 20; }
            e = w_rechne(v); if (!d || wr[d] == e) { s_art[i] |= WEG; continue; }
            h = halter(e); if (h >= 0) v = MV(d, h); else if (wt[e].k1 == W_NULL || wt[e].k1 == W_VORZ) { h = halter16(e); if (h > 0) s_alt[i] = (u8)h; }
            a[i] = v; w_setze(d, e); }
        else if (op == 0x03) { int b = wr[s], o = (s32)v >> 20, n = 1 << (f3 & 3), j; s = ALT(s); v = (v & ~(31u << 15)) | (u32)s << 15; e = -1;
            if (f3 != 2 && f3 != 0) { for (j = 0; j < nsp; j++) if (sp_[j].basis == b && sp_[j].o == o && sp_[j].n >= n) { e = f3 == 5 ? w_null(sp_[j].wert) : f3 == 1 ? w_vorz(sp_[j].wert) : w_byte(sp_[j].wert); break; } }
            if (e >= 0) { if (wr[d] == e) { s_art[i] |= WEG; continue; } h = halter(e); if (h >= 0) v = MV(d, h); else { h = halter16(sp_[j].wert); if (h > 0) { if (f3 == 4) v = 0x0ff07013u | (u32)h << 15 | (u32)d << 7; else s_alt[i] = (u8)h; } } }
            else { e = w_neu(f3 == 4 ? 8 : f3 == 5 || f3 == 1 ? 16 : 32); if (f3 != 2 && f3 != 0) { w_merke(b, o, n, e); if (f3 == 1) e = w_vorz(e); } }
            a[i] = v; w_setze(d, e); }
        else if (op == 0x23) { int b = wr[s], o = ((s32)v >> 25) * 32 + d, n = 1 << f3, w_ = wr[q], j, m = 0; h = n < 4 ? halter16(w_) : ALT(q); a[i] = (v & ~(31u << 15 | 31u << 20)) | (u32)ALT(s) << 15 | (u32)h << 20;
            for (j = 0; j < nsp; j++) if (sp_[j].basis == b ? sp_[j].o + sp_[j].n <= o || o + n <= sp_[j].o : s == PCPU) { if (m != j) sp_[m] = sp_[j]; m++; }
            nsp = m; if (n < 4) w_merke(b, o, n, w_); }
        else if (op == 0x63) a[i] = (v & ~(31u << 15 | 31u << 20)) | (u32)ALT(s) << 15 | (u32)ALT(q) << 20;
        else if (op == 0x17) w_setze(d, w_neu(32));
        else if (op == 0x6F || op == 0x67) { if (i + 1 < bis) wt_leer(d == ra); }
        else wt_leer(0); } }
#define B(r) (1u << (r))
#define S_LEBT (B(sp) | B(gp) | B(tp) | B(PCPU) | B(PRAM) | B(RAHM) | B(a6) | B(a7) | B(rx_[0]) | B(rx_[1]) | B(rx_[2]) | B(rx_[3]) | B(rx_[4]) | B(rx_[5]) | B(rx_[6]) | B(rx_[7]) | B(ZSP) | B(LEFT) | B(CF) | B(OF) | B(t5) | B(AF))
static u8 s_nr[ORD_MAX + 1]; static u32 z_l[256], z_h[256]; static int nz;       /* was an Sprungzielen im Block lebt; l: untere Haelfte, h: auch die obere */
/* a[i] = MV(d, s), gebraucht nur unten: Lesen alle bis zur naechsten Zuweisung an d auch aus s? Dann entfaellt der Befehl */
static int umlenken(u32 *a, int i, int bis, int d, int s){
    int m = i + 1; for (; ; m++) { if (m >= bis || m > i + 16) return 0; u8 k = s_art[m]; if (k & (SPRUNG_IN | VOR_IN | LANG_IN | DATEN | ZONE)) return 0; if (k & WEG) continue; u32 op = a[m] & 127; int z = a[m] >> 7 & 31;
        if (op == 0x23) continue; if (op != 0x13 && op != 0x33 && op != 0x37 && op != 0x03) return 0; if (z == d) break; if (z == s) return 0; }
    for (int j = i + 1; j <= m; j++) { if (s_art[j] & WEG) continue; u32 y = a[j], op = y & 127; if (op != 0x37 && (int)(y >> 15 & 31) == d) y = (y & ~(31u << 15)) | (u32)s << 15; if ((op == 0x33 || op == 0x23) && (int)(y >> 20 & 31) == d) y = (y & ~(31u << 20)) | (u32)s << 20; a[j] = y; }
    return 1; }
/* Ziel des Zweigs i. Prueffassungen gehen zu Zielen im Block ueber einen Ausstieg, der nur LEFT nachzaehlt: dasselbe wie ein direkter Zweig */
static int zweigziel(const u32 *a, int i, int lb){
    int z = i + sprungweite(a[i]) / 4; (void)lb;
#ifdef JIT_GENAU
    if (z >= lb && z < cp - a && (a[z] & 0xfffff) == ((u32)LEFT << 15 | (u32)LEFT << 7 | 0x13) && (a[z+1] & 0xfff) == 0x6F) { int y = z + 1 + sprungweite(a[z+1]) / 4; if (y >= 0 && y < lb) return y; }
#endif
    return z; }
/* Rueckwaerts von bis-1 nach von; *l, *h: was dahinter lebt. la, lb: die langen Wege. */
static void rueckwaerts(u32 *a, int von, int bis, u32 *l_, u32 *h_, int la, int lb){
    u32 l = *l_, h = *h_;
    for (int i = bis - 1; i >= von; i--) {
        u8 k = s_art[i]; if (k & WEG) goto ziel; if (k & (DATEN | ZONE)) { l = h = S_LEBT; continue; }
        u32 v = a[i], op = v & 127, f3 = v >> 12 & 7; int d = v >> 7 & 31, s = v >> 15 & 31, q = v >> 20 & 31;
        if (op == 0x13 || op == 0x33 || op == 0x37 || op == 0x03) {
            u32 bd = B(d); if (!(l & bd)) { s_art[i] = k | WEG; goto ziel; }
            u32 hd = h & bd; if (!hd && s_alt[i]) { a[i] = v = MV(d, s_alt[i]); op = 0x13; f3 = 0; s = s_alt[i]; if (s != d && umlenken(a, i, bis, d, s)) { s_art[i] = k | WEG; l = (l & ~bd) | B(s); h &= ~bd; goto ziel; } }
            if (op == 0x13 && f3 == 0 && !(v >> 20) && s) {
                if (s == d) { s_art[i] = k | WEG; goto ziel; }
                if (!(l & B(s)) && !(k & ~SAUBER)) { int j = i - 1;       /* s wird danach nicht mehr gebraucht: gleich nach d rechnen */
                    for (; j >= von && j > i - 10; j--) { u8 kj = s_art[j]; if (kj == WEG || kj == (WEG | SAUBER)) continue; if (kj & (WEG | DATEN | ZONE)) { j = -1; break; } u32 y = a[j], oy = y & 127; if (oy == 0x63 || oy == 0x6F || oy == 0x67 || oy == 0x17) { j = -1; break; }
                        int yd = oy == 0x23 ? 0 : (int)(y >> 7 & 31), y1 = oy == 0x37 ? 0 : (int)(y >> 15 & 31), y2 = oy == 0x33 || oy == 0x23 ? (int)(y >> 20 & 31) : 0; if (yd == s) break; if (yd == d || y1 == d || y2 == d || kj & ~SAUBER) { j = -1; break; } }
                    if (j >= von && j > i - 10) { a[j] = (a[j] & ~(31u << 7)) | (u32)d << 7;
                        for (int m = j + 1; m < i; m++) { if (s_art[m] & WEG) continue; u32 y = a[m], oy = y & 127; if (s_alt[m] == d) s_alt[m] = 0; else if (s_alt[m] == s) s_alt[m] = (u8)d; if (oy != 0x37 && (int)(y >> 15 & 31) == s) y = (y & ~(31u << 15)) | (u32)d << 15; if ((oy == 0x33 || oy == 0x23) && (int)(y >> 20 & 31) == s) y = (y & ~(31u << 20)) | (u32)d << 20; a[m] = y; }
                        s_art[i] = k | WEG; goto ziel; } } }
            l &= ~bd; h &= ~bd;
            if (op == 0x37) goto ziel;
            u32 bs = B(s), bq = op == 0x33 ? B(q) : 0; l |= bs | bq;
            int nur = op == 0x13 ? f3 == 0 || f3 == 4 || f3 == 6 || (f3 == 1 && (q >= 16 || !hd)) || f3 == 7 : op == 0x33 && ((v >> 25 == 0 && (f3 == 0 || f3 == 4 || f3 == 6 || f3 == 7)) || (f3 == 0 && (v >> 25 == 32 || v >> 25 == 1)));
            if (!nur || (hd && !(op == 0x13 && ((f3 == 1 && q >= 16) || (f3 == 7 && !(v >> 31)))))) h |= bs | bq; }
        else if (op == 0x23) { l |= B(s) | B(q); h |= B(s); if (f3 == 2) h |= B(q); }
        else if (op == 0x63) { int z = zweigziel(a, i, lb); u32 zl = S_LEBT, zh = S_LEBT;
            if (z >= la && z < lb) { int e = z; while ((a[e] & 127) != 0x6F) e++; int r = e + sprungweite(a[e]) / 4, n = s_nr[r]; zl = n ? z_l[n] : ~0u; zh = n ? z_h[n] : ~0u; rueckwaerts(a, z, e, &zl, &zh, la, lb); }
            else if (z > i && z < la && s_nr[z]) { zl = z_l[s_nr[z]]; zh = z_h[s_nr[z]]; }
            l |= zl | B(s) | B(q); h |= zh | B(s) | B(q); }
        else if (op == 0x17) { l &= ~B(d); h &= ~B(d); }
        else { l = S_LEBT; if (op == 0x67) l |= B(s) | B(a2); else { int z = i + sprungweite(v) / 4; if (d == t0) l |= B(a0); else if (d == ra) l |= B(a2); else if (z > i && z < la && s_nr[z]) { l = z_l[s_nr[z]]; h = z_h[s_nr[z]]; goto ziel; } else l |= B(a2); } h = l; }
ziel:   if (k & (SPRUNG_IN | LANG_IN | VOR_IN) && nz < 255) { s_nr[i] = (u8)++nz; z_l[nz] = l; z_h[nz] = h; } }
    *l_ = l; *h_ = h; }
/* Was mit WEG gekennzeichnet ist, faellt heraus, der Rest rueckt auf. Es ziehen mit: Zweige, Spruenge, tbl[], offen[] ab offen0, ord_fest[], die
 * Adressen in Datenwoertern (Direkteinstieg vor kopfteil(), Rufstelle hinter st_patch_ruf). Zwischen AUIPC und Rueckkehrstelle faellt nie etwas weg. */
static u16 v_neu[ORD_MAX + 1];
static u32 *verlegt(u32 *a, u32 n, u32 p){ u32 k = (p - (u32)(uintptr_t)a) / 4; return k <= n ? a + v_neu[k] : (u32 *)(uintptr_t)p; }
static u32 *verlege(u32 *a, u32 offen0, u32 *c){
    int n = (int)(cp - a), m = 0; for (int i = 0; i < n; i++) { v_neu[i] = (u16)m; m += !(s_art[i] & WEG); } v_neu[n] = (u16)m; if (m == n) return c;
    for (int i = 0; i < n; i++) { u8 k = s_art[i]; if (k & WEG) continue; u32 v = a[i], op = v & 127; int j = v_neu[i];
        if (!(k & DATEN) && (op == 0x63 || op == 0x6F)) { s32 o = sprungweite(v); int z = i + o / 4; o = z >= 0 && z <= n ? (v_neu[z] - j) * 4 : o + (i - j) * 4; v = op == 0x63 ? benc(v >> 12 & 7, v >> 15 & 31, v >> 20 & 31, o) : jenc(v >> 7 & 31, o); }
        a[j] = v; }
#define NEU(p) verlegt(a, (u32)n, (u32)(uintptr_t)(p))
    for (int i = 0; i < n_fest; i++) { ord_fest[i] = NEU(ord_fest[i]); ord_fest[i][-2] = (u32)(uintptr_t)NEU(ord_fest[i][-2]); }
    if (ruf_p) { u32 *q = NEU(ruf_wort); *q = (u32)(uintptr_t)NEU(*q & ~1u) | 1; }
    for (u32 i = offen0; i < noffen; i++) offen[i].p = (u32)(uintptr_t)NEU(offen[i].p & ~1u) | (offen[i].p & 1);
    for (int i = 0; i < n_kette; i++) TB[glied[i].lin] = (u32)(uintptr_t)NEU(TB[glied[i].lin]);
    lw_a = NEU(lw_a); lw_e = NEU(lw_e); cp = a + m; return NEU(c); }
#undef NEU
static u32 *saeubern(u32 *a, u32 offen0, u32 *c){
    int n = (int)(cp - a), la = (int)(lw_a - a), lb = (int)(lw_e - a); if (n > ORD_MAX) return c;
    memset(s_art, 0, (size_t)n + 1); memset(s_nr, 0, (size_t)n + 1); memset(s_alt + la, 0, (size_t)(lb - la)); nz = 0;
    for (int i = 0; i < n_fest; i++) { int o = (int)(ord_fest[i] - a); s_art[o-2] = s_art[o-1] = DATEN; }
    for (int i = 0; i < c - a; i++) s_art[i] |= ZONE;
    for (int k = 0; k < n_kette; k++) for (u32 *p = glied[k].aussen; p < glied[k].dir; p++) s_art[p - a] |= ZONE; for (int k = 0; k < n_kette; k++) s_art[glied[k].dir - a] |= SAUBER;
    for (int i = 0; i < n; i++) { if (s_art[i] & DATEN) continue; u32 v = a[i], op = v & 127; if (op != 0x63 && op != 0x6F) continue;
        u32 *p = a + i + sprungweite(v) / 4; int z = op == 0x63 && i < la ? zweigziel(a, i, lb) : (int)(p - a);
#ifdef JIT_GENAU
        if (i > lb && op == 0x6F && z >= 0 && z < lb && (a[i-1] & 0xfffff) == ((u32)LEFT << 15 | (u32)LEFT << 7 | 0x13)) continue;      /* s. zweigziel() */
#endif
        if (z >= 0 && z < n) { if (i >= la && i < lb && op == 0x6F) s_art[z] |= LANG_IN; else if (z > i && z < la) { if (!(s_art[z] & VOR_IN)) s_von[z] = (u16)i; s_art[z] |= VOR_IN; } else s_art[z] |= SPRUNG_IN; }
        else if (op == 0x6F && (p == st_patch || p == st_nopatch || p == st_patch_ruf)) { s_art[i+1] |= DATEN; if (p == st_patch_ruf) s_art[i+2] |= DATEN; } }
    if (ruf_p) s_art[ruf_wort - a] |= DATEN, s_art[ruf_wort - a - 1] |= DATEN;
    vorwaerts(a, (int)(c - a), la); u32 l = S_LEBT, h = S_LEBT; rueckwaerts(a, (int)(c - a), la, &l, &h, la, lb);
    return verlege(a, offen0, c); }
/* Die Koepfe der Glieder (kopfteil) braucht nur, wer ueber tbl[] hereinkommt; alles Verkettete springt daran vorbei. Sie stehen am Ende der
 * Kette und ziehen von dort in den kalten Teil um. Nur ihre Spruenge nach draussen aendern sich dabei; kuerzen() laesst sie darum lang. */
static void koepfe_weg(void){
    u16 *a = (u16 *)(uintptr_t)(TB[glied[0].lin] - 8), *e = (u16 *)cp, *p = a; int n = (int)(e - a); kalt_cp -= n / 2; u16 *z = (u16 *)kalt_cp; s32 weg = (s32)((u8 *)z - (u8 *)a);
    for (int k = 0; k < n_kette; k++) { u32 *t = &TB[glied[k].lin]; u16 *w0 = (u16 *)(uintptr_t)*t - 4, *bis = k + 1 < n_kette ? (u16 *)(uintptr_t)TB[glied[k+1].lin] - 4 : e; u32 dirz = *(u32 *)w0;
        z = w0 + weg / 2; *(u32 *)z = dirz >= (u32)(uintptr_t)a && dirz < (u32)(uintptr_t)e ? dirz + (u32)weg : dirz; ((u32 *)z)[1] = ((u32 *)w0)[1]; p = w0 + 4; z += 4;
        while (p < bis) { if ((*p & 3) != 3) { *z++ = *p++; continue; } u32 v = p[0] | (u32)p[1] << 16; int t0_da = (v & 0xfff) == (0x6F | t0 << 7);
            if ((v & 127) == 0x6F) { u16 *q = p + sprungweite(v) / 2; if (q < a || q >= e) v = jenc((int)(v >> 7 & 31), sprungweite(v) - weg); }
            z[0] = (u16)v; z[1] = (u16)(v >> 16); p += 2; z += 2; if (t0_da) { z[0] = p[0]; z[1] = p[1]; p += 2; z += 2; } }
        *t += (u32)weg; }
    cp = (u32 *)a; }
/* Uebersetzt den Block ab cs:ip und was unmittelbar folgt. Rueckgabe: Einstieg (nach CS-Pruefung) oder 0 = Interpreter. */
u32 jit_weit;
static u32 *uebersetzen(u32 cs, u32 ip){
    if (!vor_an && CODE_FREI < 8192) leeren();
    if (ist_division(cs * 16 + ip)) { KO[cs * 16 + ip] = 2; return division(cs, ip); }      /* 2: endgueltig; sonst wuerde nie dorthin verkettet */
    int an = kette_an; u32 offen0 = noffen, lin = cs * 16 + ip; u8 k0 = KO[lin]; u32 t0_ = TB[lin];
    for (;;) {
        nbail = nlang = n_kette = n_fest = weit = 0; ruf_p = 0; ccs = ziel_cs = cs; kette_start = cp; naechst = -1;
        u32 *c = block(cs, ip); if (!c) { kette_an = an; return 0; }
        n_kette = 1;
        while (naechst >= 0) { u32 z = (u32)naechst; naechst = -1; ziel_cs = cs; if (!block(cs, z)) break; n_kette++; }
        kette_ende(cs);
        if (!weit) { c = saeubern(kette_start, offen0, c); ordnen(kette_start, cp);
#ifndef LANG
            c = kuerzen(kette_start, offen0, c);
#endif
            if (!vor_an) koepfe_weg();
            kette_an = an; return c; }
        jit_weit++; for (int i = 1; i < n_kette; i++) TB[glied[i].lin] = 0;       /* zu lang fuer die Zweige: ohne Kette noch einmal */
        noffen = offen0; KO[lin] = k0; TB[lin] = t0_; if (!kette_an) { kette_an = an; TB[lin] = (u32)(uintptr_t)st_plain; return 0; }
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
static int nur_dran;                         /* mitten im Bild: nur uebersetzen, was wirklich lief */
static u32 behelf;                          /* So oft lief seither eine Schleife, deren schnelle Fassung noch aussteht */
static u32 kalt_n;                          /* Stand von jit_kalt bei der letzten Sammel-Uebersetzung */
static int offene(void){                     /* verkettet, was geht; danach ist code_gueltig() noetig, wenn nicht 0 */
    u32 n = noffen; noffen = 0;
    for (u32 i = 0; i < n; i++) { u32 *c = da(offen[i].ziel >> 16, offen[i].ziel & 0xffff);
        if (kopf[(offen[i].ziel >> 16) * 16 + (offen[i].ziel & 0xffff)] == 1) c = 0;    /* wird noch ersetzt */
        if (c) verketten_eng(offen[i].p, c); else offen[noffen++] = offen[i]; }
    int r = n != noffen; if (noffen > ZIELE / 2) noffen = 0;      /* was uebrig bleibt, verkettet jit_run beim ersten Durchlauf */
    return r; }
static void abarbeiten(u32 us){
    u32 t0_ = plat_us(), leer = jit_leer; int neu = 0; kalt_n = jit_kalt; behelf = 0;
    while (ar_h[1] != ar_t[1] || ar_h[0] != ar_t[0]) {
        dran = ar_h[1] != ar_t[1]; if (!dran && nur_dran) break;
        u32 a = arbeit[dran][ar_t[dran]++ & (ZIELE - 1)], cs = a >> 16, ip = a & 0xffff, lin = cs * 16 + ip;
        if (lin < 0x500 || lin >= 0xA0000 || ip > 0xFFE0 || tbl[lin] == (u32)(uintptr_t)st_plain || (kopf[lin] != 1 && da(cs, ip))) continue;
        if (!us && CODE_FREI < CODE_WORDS / 4) break;
        u32 o = noffen; uebersetzen(cs, ip); neu = 1;
        if (jit_leer != leer) break;
        for (; o < noffen; o++) { u32 z = offen[o].ziel, zl = (z >> 16) * 16 + (z & 0xffff); if (!tbl[zl]) vormerken(0, z >> 16, z & 0xffff); }
        if (us && plat_us() - t0_ > us && (warm || ar_h[1] == ar_t[1])) break;
    }
    if (offene() || neu) code_gueltig();
}
static u32 *vda(u32 cs, u32 ip){ u32 e = vtbl[cs * 16 + ip]; if (!e || e == (u32)(uintptr_t)st_plain) return 0;
    u32 *c = (u32 *)(uintptr_t)e; return c[-1] == cs ? (u32 *)(uintptr_t)c[-2] : 0; }
/* Auf Verdacht: wohin Rufe, Sprungtabellen und Zeiger fuehren und was von dort aus erreichbar ist */
static void vorarbeiten(u32 us){
    static struct { u32 p, ziel; } vo[ZIELE]; static u32 nvo, stand; if (stand != jit_leer) { stand = jit_leer; nvo = 0; }
    u32 t0_ = plat_us(), *cp0 = cp; int neu = 0; cp = vor_cp; vor_an = 1;
    while (ve_h != ve_t && cp < puffer + VORL_WORDS - 8192) {
        u32 a = verdacht[ve_t++ & (ZIELE - 1)], cs = a >> 16, ip = a & 0xffff, lin = cs * 16 + ip, o = noffen;
        if (tbl[lin] || (vtbl[lin] && vkopf[lin] != 1) || ist_division(lin)) continue;
        uebersetzen(cs, ip); neu = 1;
        for (u32 i = o; i < noffen; i++) { ahnen(offen[i].ziel >> 16, offen[i].ziel & 0xffff); if (nvo < ZIELE) { vo[nvo].p = offen[i].p; vo[nvo++].ziel = offen[i].ziel; } }
        noffen = o; if (plat_us() - t0_ > us) break; }
    vor_an = 0; vor_cp = cp; cp = cp0; if (!neu) return;
    u32 n = nvo; nvo = 0;                    /* untereinander gleich verketten; aus endgueltigem Code fuehrt nie ein fester Sprung hierher, so faellt in jit_run() auf, was wirklich laeuft */
    for (u32 i = 0; i < n; i++) { u32 cs = vo[i].ziel >> 16, ip = vo[i].ziel & 0xffff, lin = cs * 16 + ip, *c = !tbl[lin] && vkopf[lin] != 1 ? vda(cs, ip) : 0;
        if (c) verketten_eng(vo[i].p, c); else vo[nvo++] = vo[i]; }
    if (nvo > ZIELE / 2) nvo = 0;
    code_gueltig(); }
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
    live = live_at((u32)q.s[CS] * 16, q.ip, TIEF);      /* was der folgende Code noch lesen kann; der Schritt kann mehrere Bloecke umfassen */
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

/* Vorlaeufige Stuecke springen nur ein, solange das Spiel seine Bilder nach dem Uhrtakt zeichnet (zuletzt vor weniger als 1 s auf ihn gewartet hat).
 * Sonst, etwa beim Laden eines Levels, stoert der Interpreter niemanden, und er findet die guenstigeren Anfaenge fuer das endgueltige Uebersetzen. */
u32 jit_takt;                               /* Zeitpunkt der letzten Wartezeit, von main.c */
/* Das Spiel wartet gerade: anstehende Uebersetzungen erledigen, hoechstens etwa us lang. Rueckgabe 1 = es gab etwas zu tun */
static u32 pause_war;                        /* letzte Wartezeit, in der hier haette uebersetzt werden koennen */
int jit_pause(u32 us){
#ifndef JIT_SOFORT
    if (!warm || !cp) return 0;
    pause_war = plat_us();
    if (ar_h[0] == ar_t[0] && ar_h[1] == ar_t[1]) {
        for (int i = 0; i < 4 && fe_h != fe_t && CODE_FREI > CODE_WORDS / 8; ) { u32 a = ferne[fe_t++ & (ZIELE - 1)]; if (!tbl[(a >> 16) * 16 + (a & 0xffff)]) vormerken(0, a >> 16, a & 0xffff), i++; }
        if (ar_h[0] == ar_t[0]) {
        if (ve_h != ve_t && vor_cp < puffer + VORL_WORDS - 8192) { vorarbeiten(us); return 1; }
        if (unverkettet < 4) return 0; unverkettet = 0; offene(); code_gueltig(); return 1; } }
    jit_patch = 0; unverkettet = 0; abarbeiten(us); return 1;
#else
    (void)us; return 0;
#endif
}

/* Laeuft etwa n Befehle. Bloecke werden nie zerteilt: Reicht der Rest nicht fuer einen, endet die Scheibe frueher -
 * sonst entstuenden an jedem Scheibenende neue, ueberlappende Bloecke. */
void jit_run(s32 n){
    s32 left = n; if (!cp) leeren(); if (!cpu.rk[0]) rk_leeren();      /* dos_boot() loescht cpu */
    jit_patch = 0;
#ifndef JIT_SOFORT
    static u32 zuletzt, uebersetzt; int faellig = ar_h[0] != ar_t[0] || ar_h[1] != ar_t[1] || unverkettet > 32;
    if (vmode == 0x13 && !warm) { warm = 1; vormerken(1, cpu.s[CS], cpu.ip); abarbeiten(0); zuletzt = plat_us(); }
    else if (faellig && !warm) { if (plat_us() - zuletzt > (ar_h[1] != ar_t[1] ? WARTEN : VERMUTEN)) { unverkettet = 0; abarbeiten(1000); zuletzt = plat_us(); } }
    else if (faellig && plat_us() - zuletzt > 4000) {      /* mitten im Bild */
        u32 her = plat_us() - uebersetzt; if (plat_us() - pause_war < PAUSENLOS) her = 0;
        int muss = jit_kalt - kalt_n > KALT_VIEL || behelf > 32;
        if (muss || (her > NEBENHER && ar_h[1] != ar_t[1]) || her > SPAETESTENS) { nur_dran = her <= SPAETESTENS; unverkettet = 0; abarbeiten(1000); nur_dran = 0; uebersetzt = zuletzt = plat_us(); }
        else if (unverkettet > 32) { unverkettet = 0; code_gueltig(); zuletzt = plat_us(); } }
#endif
#if defined VORL_IMMER || defined JIT_SOFORT  /* Pruefbau: vorlaeufige Stuecke immer benutzen */
    int anfang = 2, im_takt = 1;
#else
    int anfang = 2, im_takt = plat_us() - jit_takt < 1000000;
#endif
    while (left >= MAXI) {
        if (anfang) anfang--;
        if (cpu.df) { cpu_run(1); left--; jit_patch = 0; if (cpu.halted || (cpu.iff && irq_deliverable())) break; continue; }
        u32 stelle = jit_patch; jit_patch = 0;
        u32 cs = cpu.s[CS], lin = cs * 16 + cpu.ip; int vorl = 0;
#ifdef JIT_SOFORT
        u32 leer = jit_leer, *c = suche(cs, cpu.ip); if (leer != jit_leer) stelle = 0;
#else
        u32 *c = da(cs, cpu.ip);
        if (!c && im_takt && !tbl[lin] && vtbl[lin] && (c = vda(cs, cpu.ip))) {      /* lief also wirklich. Wo nur gerade eine Scheibe zu Ende war, beginnt sonst kein Stueck: erst beim 8. Mal */
            vorl = 1; if (!(kalt[lin] & 128) && ((kalt[lin] += anfang && !vkopf[lin] ? 16 : 128) & 128)) { kalt[lin] = 0; if (vormerken(1, cs, cpu.ip)) kalt[lin] = 128; } }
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
        if (kopf[lin] == 1 && !vorl) { behelf++; if (!(kalt[lin] & 128) && vormerken(1, cs, cpu.ip)) kalt[lin] |= 128; }
        else if (stelle && (!vorl || stelle < (u32)(uintptr_t)code) && (u32)((u8 *)c - (u8 *)(uintptr_t)stelle + 0xFFFF0) < 0x1FFFE0) { verketten(stelle, c); unverkettet++;
            if (!vorl && !(stelle & 1) && noffen < ZIELE) { offen[noffen].p = stelle; offen[noffen++].ziel = cs << 16 | cpu.ip; } }      /* verketten_eng() folgt in der naechsten Pause */
        cpu.left = left; ((void (*)(u32 *))st_enter)(c);
        if (cpu.left == left && !jit_patch) { if (tbl[cpu.s[CS] * 16 + cpu.ip] != (u32)(uintptr_t)st_plain) { cpu_run(1); left--; if (cpu.halted || (cpu.iff && irq_deliverable())) break; } }
        else { icount += left - cpu.left; left = cpu.left; }
    }
}
#endif
