/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Zufallstest: uebersetzte Befehlsfolgen gegen den Interpreter (laeuft im Pocket-Simulator oder am Geraet). */
#define JIT_GENAU
#include "../src/jit.c"
#include <stdio.h>
#include <stdlib.h>
#ifndef SAAT
#define SAAT 1
#endif
u32 irr, imr; int irq_deliverable(void){ return 0; } u32 io_in(u32 p,int w_){ (void)p;(void)w_; return 0; } void io_out(u32 p,u32 v,int w_){ (void)p;(void)v;(void)w_; }
static u32 ni; void native_call(int n){ ni += (u32)n; rAX += 7; rDX ^= (u16)n; } void plat_log(const char *f, ...){ (void)f; }
static int boese; void plat_fatal(const char *f, ...){ (void)f; boese = 1; }
static u32 z = SAAT * 2654435761u + 1; static u32 zu(void){ z ^= z << 13; z ^= z >> 17; z ^= z << 5; return z; }
#define SEG 0x2000u
#define FENSTER 0x10010u
static int esbx(const In *d){ s32 v = (s16)d->disp; return d->m && MO(d) != 3 && RMM(d) == 7 && d->seg == ES && v >= -2040 && v < 2040; }
static u8 anf[FENSTER] __attribute__((aligned(4))), jr_[FENSTER] __attribute__((aligned(4)));
static u32 je_op[256], falsch[256];
static void kopiere(u8 *d, const u8 *s_, u32 n){ u32 *a=(u32*)(void*)d; const u32 *b=(const u32*)(const void*)s_; for(n>>=2;n;n--)*a++=*b++; }
static int spbp(const In *d){ int op=d->op; if((op&~8)==0x44||(op&~8)==0x45||op==0x5C||op==0x5D||op==0x94||op==0x95||op==0xBC||op==0xBD||op==0xC8||op==0xC9)return 1;
    int hat = op<0x40?(op&7)<4:op>=0x80&&op<0x90?1:op==0x69||op==0x6B||op==0xC0||op==0xC1||(op>=0xC4&&op<=0xC7)||(op>=0xD0&&op<=0xD3)||op==0xF6||op==0xF7||op>=0xFE;
    return hat&&((op&1)||op==0xC4)&&((RG(d)&~1)==4||(MO(d)==3&&(RMM(d)&~1)==4)); }
#ifdef DIVISION       /* division(): Endzustand gegen schriftliches Teilen in C, ein Bit je Durchlauf */
static u32 zahl_(void){ u32 a = zu(); switch (zu() & 7) { case 0: return 0; case 1: return a & 0xff; case 2: return a & 0xffff; case 3: return a >> (zu() & 31); case 4: return 0x80000000u + (a & 3) - 1; case 5: return 0u - (a & 7); default: return a; } }
int main(void){
    kette_an = 0; leeren(); u32 f = 0, raus = 0;
    for (int i = 0; i < 4; i++) set_seg(i, SEG);
    u32 *c = division(SEG, 0x100); code_gueltig();
    for (u32 n = 1; ; n++) {
        u32 a = zahl_(), b = zahl_(), q = (zu() & 3) ? 0 : zahl_();
        rAX = (u16)a; rDX = (u16)(a >> 16); rBX = (u16)b; rBP = (u16)(b >> 16); rSI = (u16)q; rDI = (u16)(q >> 16); rSP = 0x9000;
        rCX = (zu() & 3) ? 32 : (u16)(zu() % 40); cpu.df = 0; cpu.ip = 0x100; cpu.iff = cpu.tf = 0; cpu.halted = 0; Cpu vor = cpu;
        cpu.left = DIV_N; ((void (*)(u32 *))st_enter)(c); Cpu j = cpu; int getan = j.left == 0; cpu = vor;
        if (getan != (vor.r.w[CX] >= 1 && vor.r.w[CX] <= 32)) f++;
        if (getan) { for (int i = rCX; i; i--) { q = q << 1 | a >> 31; a <<= 1; if (q >= b) { q -= b; a++; } }
            rAX = (u16)a; rDX = (u16)(a >> 16); rSI = (u16)q; rDI = (u16)(q >> 16); rCX = 0; cpu.ip = 0x119; } else raus++;
        if (memcmp(&cpu.r, &j.r, 16) || cpu.ip != j.ip) { if (f++ < 20) printf("FALSCH %08x / %08x Rest %08x cx %u\n", vor.r.w[AX] | (unsigned)vor.r.w[DX] << 16, (unsigned)b, vor.r.w[SI] | (unsigned)vor.r.w[DI] << 16, vor.r.w[CX]); }
        if (n % 5000 == 0) { printf("DIVISION Saat %d: %u Faelle, %u falsch, %u abgelehnt\n", SAAT, (unsigned)n, (unsigned)f, (unsigned)raus); fflush(stdout); }
    }
}
#elif defined FLOTT     /* Kurze Zeichenschleifen, zweite Uebersetzung (flott()): Endzustand und ganzer Speicher gegen den Interpreter */
#define BER 0x30000u
static u8 v0[BER] __attribute__((aligned(4))), v1[BER] __attribute__((aligned(4)));
int main(void){
    kette_an = 0; leeren(); u8 *b = ram + 0x20000, *m = b; u32 f = 0, n = 0, fl = 0, lief = 0;      /* CS=DS=SS=2000h, ES=3000h..: Ziel meist, aber nicht immer ausserhalb des Rahmens */
    for (u32 i = 0; i < 0x110000; i += 4) *(u32 *)(void *)(ram + i) = zu();
    for (;;) {
        if (cp > code + CODE_WORDS - 16384) leeren();
        u32 ip = 0x100, p = ip, gr[64], ng = 0, sp_[12], ns = 0, ende[8], ne = 0; int anz = 3 + (int)(zu() % 14), by = (int)(zu() & 7); s16 dv[3];
        for (int i = 0; i < 3; i++) dv[i] = (s16)(((zu() & 0x7f) - 0x40) * 2);
        static const u8 re[5] = {AX, BX, DX, SI, DI};
        for (int k = 0; k < anz; k++) { u32 e = zu(); gr[ng++] = p;
            int jz = 0; switch (e & 15) {
            case 0: case 1: m[p++] = 0xA4; break; case 2: m[p++] = 0xAA; break; case 3: m[p++] = 0xAC; break;
            case 4: if (e >> 8 & 1) m[p++] = 0x26; m[p++] = 0x8A; m[p++] = (u8)((e >> 9 & 1 ? 4 : 5) | by << 3); break;
            case 5: if (e >> 8 & 3) m[p++] = 0x26; m[p++] = 0x88; m[p++] = (u8)((e >> 10 & 1 ? 4 : 5) | by << 3); break;
            case 6: case 7: m[p++] = (u8[]){0x08,0x0A,0x84,0x22}[e >> 8 & 3]; m[p++] = (u8)(0xC0 | by * 9); jz = e >> 10 & 3 ? 0x74 | (e >> 12 & 1) : 0; break;
            case 8: case 9: case 10: { int z = re[e >> 8 & 0xff % 5 % 5 ? (e >> 8) % 5 : 0], q = re[(e >> 16) % 5]; m[p++] = e >> 24 & 1 ? 0x01 : 0x03; m[p] = m[p-1] == 1 ? (u8)(0xC0 | q << 3 | z) : (u8)(0xC0 | z << 3 | q); p++; jz = e >> 25 & 1 ? 0x72 | (e >> 26 & 1) : 0; break; }
            case 11: case 12: case 13: { s16 v = dv[(e >> 8) % 3]; m[p++] = 0x03; if (v >= -128 && v < 128) { m[p++] = (u8)(0x46 | re[(e >> 16) % 5] << 3); m[p++] = (u8)v; } else { m[p++] = (u8)(0x86 | re[(e >> 16) % 5] << 3); m[p++] = (u8)v; m[p++] = (u8)(v >> 8); } jz = e >> 25 & 1 ? 0x72 | (e >> 26 & 1) : 0; break; }
            case 14: m[p++] = (u8)(0x40 | re[(e >> 8) % 5] | (e >> 16 & 1) << 3); jz = e >> 25 & 1 ? 0x74 | (e >> 26 & 1) : 0; break;
            default: if (ns) { m[p++] = 0xEB; jz = 1; } else m[p++] = 0xA4; }
            if (k > 1 && (e >> 28) < 3 && jz != 1 && ng) { gr[ng++] = p; m[p] = 0xE2; m[p+1] = (u8)(ip - p - 2); p += 2; gr[ng++] = p; m[p++] = 0xEB; ende[ne++] = p; m[p++] = 0; if (ne == 8) break; }
            else if (jz) { if (jz > 1) m[p++] = (u8)jz; sp_[ns++] = p; m[p++] = 0; if (ns == 12) break; } }
        gr[ng++] = p; m[p] = 0xE2; m[p+1] = (u8)(ip - p - 2); p += 2; if (p - ip > 120) continue; gr[ng++] = p;
        for (u32 i = 0; i < ne; i++) m[ende[i]] = (u8)(p - ende[i] - 1);
        for (u32 i = 0; i < ns; i++) { u32 g[64], k = 0; for (u32 j = 0; j < ng; j++) if (gr[j] > sp_[i]) g[k++] = gr[j]; u32 t = g[zu() % k]; if (k > 1 && (zu() & 3)) t = g[zu() % (k > 4 ? 4 : k)]; m[sp_[i]] = (u8)(t - sp_[i] - 1); }
        m[p] = 0x31; m[p+1] = 0xC0; m[p+2] = 0xF4;                    /* XOR AX,AX: Flags am Ausgang tot */
        for (int i = 0; i < 8; i++) cpu.r.w[i] = (u16)zu();
        rCX = (u16)(1 + zu() % ((zu() & 7) ? 40 : 1100)); rSP = 0xF000; rBP = (u16)(0x8000 + (zu() & 0x3ffe)); rSI = (u16)(zu() & 3 ? 0x4000 + (zu() & 0x3fff) : zu());
        if (zu() & 3) for (int i = 0; i < 3; i++) *(u16 *)(void *)(m + (u16)(rBP + dv[i])) = (u16)((zu() & 0x1ff) - 0x80);      /* kleine Schritte */
        for (int i = 0; i < 4; i++) set_seg(i, 0x2000); set_seg(ES, zu() & 7 ? 0x3000 : 0x2800);
        cpu.df = 0; cpu.ip = ip; cpu.iff = cpu.tf = 0; cpu.halted = 0; set_flags(2);
        kopf[0x20000 + ip] = 1; noffen = 0; u32 fl0 = jit_flott; u32 *c = uebersetzen(0x2000, ip); code_gueltig(); memcpy(ar_t, ar_h, sizeof ar_t); tbl[0x20000 + ip] = 0; if (!c) continue;
        if (jit_flott == fl0 && (zu() & 31)) continue;                              /* die uebrigen prueft -DSCHLEIFEN */
        fl += jit_flott != fl0; kopiere(v0, b, BER); Cpu vor = cpu; cpu.left = (s32)blk_n;
        ((void (*)(u32 *))st_enter)(c); __asm__ volatile("fence\n.word 0x0000100f"); Cpu j = cpu; u32 getan = blk_n - (u32)cpu.left; kopiere(v1, b, BER); kopiere(b, v0, BER);
        if (memcmp(v1 + ip, v0 + ip, p - ip + 3)) { continue; }                     /* eigenen Code ueberschrieben */
        cpu = vor; if (getan) cpu_run((s32)getan); n++; lief += getan > blk_n;
        if (memcmp(b + ip, v0 + ip, p - ip + 3)) { kopiere(b, v0, BER); continue; }
        if (memcmp(&cpu.r, &j.r, 16) || cpu.ip != j.ip || memcmp(cpu.sb, j.sb, 16) || memcmp(b, v1, BER)) { if (f++ < 20) { printf("FALSCH flott %d getan %u/%u ip %04x/%04x", jit_flott != fl0, (unsigned)getan, (unsigned)blk_n, (unsigned)j.ip, (unsigned)cpu.ip);
            for (int i = 0; i < 8; i++) if (j.r.w[i] != cpu.r.w[i]) printf(" r%d %04x/%04x", i, j.r.w[i], cpu.r.w[i]); for (u32 a = 0; a < BER; a++) if (b[a] != v1[a]) { printf(" mem %05x %02x/%02x", (unsigned)a, v1[a], b[a]); break; }
            printf(" cx %u code", vor.r.w[CX]); for (u32 a = ip; a < p; a++) printf(" %02x", v0[a]); printf("\n"); } }
        if (n % 250 == 0) { printf("FLOTT Saat %d: %u Schleifen, %u mit flott() (%u auch als Zeiger), %u am Stueck gelaufen, %u falsch\n", SAAT, (unsigned)n, (unsigned)fl, (unsigned)jit_zeiger, (unsigned)lief, (unsigned)f); fflush(stdout); }
    }
}
#elif defined RUFE    /* mit -DJIT_SOFORT: ganze Programme aus verschachtelten Rufen, uebersetzt gegen Interpreter, Vergleich am Ende */
int vmode;
#define TEILE 10
static u32 sp_ziel[TEILE], sp_fern[TEILE];
static u32 fuell(u8 *m, u32 p){           /* ein harmloser Befehl oder eine Gruppe */
    u32 e = zu(); static const u8 re[5] = {0, 1, 2, 3, 7};
    switch (e & 15) {
    case 0: case 1: case 2: m[p++] = (u8[]){0x01,0x29,0x31,0x11,0x19,0x09,0x21,0x03}[e >> 4 & 7]; m[p++] = (u8)(0xC0 | re[(e >> 8) % 5] << 3 | re[(e >> 16) % 5]); break;
    case 3: m[p++] = (u8)(0xB8 | re[(e >> 8) % 5]); m[p++] = (u8)(e >> 16); m[p++] = (u8)(e >> 24); break;
    case 4: m[p++] = (u8)(0x50 | re[(e >> 8) % 5]); p = fuell(m, p); m[p++] = (u8)(0x58 | re[(e >> 16) % 5]); break;
    case 5: m[p++] = 0x9C; p = fuell(m, p); m[p++] = 0x9D; break;                                            /* PUSHF .. POPF */
    case 6: m[p++] = 0x68; m[p++] = (u8)(e >> 8); m[p++] = (u8)((e >> 16 & 0x88) | 2); m[p++] = 0x9D; m[p++] = 0x13; m[p++] = 0xC2; break;      /* beliebige Flags, dann ADC */
    case 7: case 8: { u32 g = e >> 8 & 3; m[p++] = 0xBE; m[p++] = (u8)(e >> 12); m[p++] = 0x40; m[p++] = 0xBF; m[p++] = (u8)(e >> 20); m[p++] = (u8)(0x40 | (e >> 28 & 1) << 3); m[p++] = 0xB9; m[p++] = (u8)(zu() & 31); m[p++] = 0;
        if (e >> 11 & 1) m[p++] = 0x2E; m[p++] = 0xF3; if (e >> 10 & 1) m[p++] = 0x36; m[p++] = (u8[]){0xA4,0xA5,0xAA,0xAB}[g]; break; }
    case 9: m[p++] = 0x74 | (e >> 8 & 3); { u32 q = p++; p = fuell(m, p); m[q] = (u8)(p - q - 1); } break;
    case 10: m[p++] = 0xC4; m[p++] = 0x1E; m[p++] = 0x00; m[p++] = 0x50; m[p++] = 0x26; m[p++] = 0x8B; m[p++] = 0x47; m[p++] = 6; break;      /* LES BX,[5000] / MOV AX,ES:[BX+6] */
    case 11: m[p++] = 0xCD; m[p++] = (u8)(0x60 + (e >> 8 & 1)); break;                                      /* INT, eingebaut */
    default: m[p++] = (u8)(0x40 | re[(e >> 8) % 5] | (e >> 16 & 1) << 3); }
    return p;
}
int main(void){
    u8 *m = ram + SEG * 16; u32 n = 0, f = 0; leeren(); static u8 v0[FENSTER] __attribute__((aligned(4)));
    for (u32 i = 0; i < 0x110000; i += 4) *(u32 *)(void *)(ram + i) = 0;
    for (int k = 0x60; k < 0x62; k++) { u32 o = 0x100 + (u32)k * 8; wr16((u32)k * 4, o); wr16((u32)k * 4 + 2, 0xF000); u8 *t = ram + 0xF0000 + o; t[0] = 0x0F; t[1] = 0xFF; t[2] = (u8)k; t[3] = 0xCF; }
    for (;;) {
        leeren(); vmode = 0; u32 p = 0x100, a_[TEILE + 1];
        for (int t = TEILE - 1; t >= 0; t--) {     /* hinten liegende Teile zuerst, gerufen wird nur nach oben */
            a_[t] = sp_ziel[t] = p; sp_fern[t] = t && zu() & 1; u32 anz = 1 + zu() % 6;
            if (!t) { m[p++] = 0xBD; m[p++] = 40; m[p++] = 0; a_[0] = p; }
            for (u32 i = 0; i < anz; i++) {
                p = fuell(m, p); if (t == TEILE - 1 || (zu() & 1)) continue;
                int z = t + 1 + (int)(zu() % (u32)(TEILE - 1 - t)); if (z > t + 3) z = t + 3 < TEILE ? t + 3 : TEILE - 1; u32 zi = sp_ziel[z], art = zu() & 3;
                if (sp_fern[z]) {
                    if (art) { m[p++] = 0x9A; wr16(SEG * 16 + p, zi); p += 2; wr16(SEG * 16 + p, SEG); p += 2; }
                    else { u32 q = 0x5100 + (u32)z * 4; wr16(SEG * 16 + q, zi); wr16(SEG * 16 + q + 2, SEG); m[p++] = 0xFF; m[p++] = 0x1E; wr16(SEG * 16 + p, q); p += 2; } }
                else if (art == 0) { m[p++] = 0xBE; wr16(SEG * 16 + p, zi); p += 2; m[p++] = 0xFF; m[p++] = 0xD6; }
                else if (art == 1) { m[p++] = 0x68; u32 q = p; p += 2; m[p++] = 0x68; wr16(SEG * 16 + p, zi); p += 2; m[p++] = 0xC3; wr16(SEG * 16 + q, p); }      /* Rueckkehr- und Zieladresse von Hand gelegt */
                else { m[p++] = 0xE8; wr16(SEG * 16 + p, zi - p - 2); p += 2; } }
            if (!t) { m[p++] = 0x4D; m[p++] = 0x74; m[p++] = 3; m[p++] = 0xE9; wr16(SEG * 16 + p, a_[0] - p - 2); p += 2; m[p++] = 0xF4; }
            else m[p++] = sp_fern[t] ? 0xCB : 0xC3;
        }
        if (p > 0x3F00) continue;
        wr16(SEG * 16 + 0x5000, 0x4200); wr16(SEG * 16 + 0x5002, SEG);
        for (u32 i = 0x4000; i < 0x4B00; i += 4) *(u32 *)(void *)(m + i) = zu();
        for (int i = 0; i < 8; i++) cpu.r.w[i] = (u16)zu(); rSP = (u16)(0x9000 + (zu() & 0xFFE)); for (int i = 0; i < 4; i++) set_seg(i, SEG);
        set_flags(2 | (zu() & 0x8D5)); cpu.df = cpu.iff = cpu.tf = cpu.halted = 0; cpu.ip = sp_ziel[0];
        kopiere(v0, m, FENSTER); Cpu vor = cpu; ni = 0; u32 g; for (g = 0; g < 4000 && !cpu.halted; g++) jit_run(1200);
        Cpu j = cpu; u32 nj = ni; kopiere(jr_, m, FENSTER); kopiere(m, v0, FENSTER); vor.halted = 0; cpu = vor; ni = 0; for (g = 0; g < 4000 && !cpu.halted; g++) cpu_run(1200);
        n++; if (!cpu.halted) continue;
        if (memcmp(&cpu.r, &j.r, 16) || nj != ni || !j.halted || memcmp(cpu.s, j.s, 8) || memcmp(cpu.sb, j.sb, 16) || cpu.ip != j.ip || memcmp(jr_, m, FENSTER)) { if (f++ < 10) { printf("FALSCH Programm %u halt %u ip %04x/%04x int %u/%u", (unsigned)n, (unsigned)j.halted, (unsigned)j.ip, (unsigned)cpu.ip, (unsigned)nj, (unsigned)ni);
            for (int i = 0; i < 8; i++) if (j.r.w[i] != cpu.r.w[i]) printf(" r%d %04x/%04x", i, j.r.w[i], cpu.r.w[i]); for (u32 a = 0; a < FENSTER; a++) if (jr_[a] != m[a]) { printf(" mem %05x %02x/%02x", (unsigned)a, jr_[a], m[a]); break; } printf("\n"); fflush(stdout); } }
        if (n % 100 == 0) { printf("RUFE Saat %d: %u Programme, %u falsch\n", SAAT, (unsigned)n, (unsigned)f); fflush(stdout); }
    }
}
#else
int main(void){
    kette_an = 0; leeren(); u8 *m = ram + SEG * 16; u32 n = 0, f = 0, teil = 0;
    for (u32 i = 0; i < 0x110000; i += 4) *(u32 *)(void *)(ram + i) = zu();
    for (;;) {
        if (cp > code + CODE_WORDS - 16384) leeren();
        u32 ip = (zu() & 0x7ff0) + 0x100 + (zu() & 15), p = ip; int anz = 1 + (int)(zu() % 4), k = 0; In d; int ops[24];
#ifdef SCHLEIFEN
        anz = 4 + (int)(zu() % 18); u32 sprg[24], ns = 0;
#endif
        while (k < anz) {
            u32 q = p; u32 r = zu(); if ((r & 15) == 0) m[q++] = (u8)(0x26 | (r >> 4 & 3) << 3);
            m[q] = (u8)zu(); if ((r >> 8 & 3) == 0) m[q] = (u8[]){0x81,0x83,0x80,0xC1,0xD1,0xD3,0xF7,0xF6,0xFF,0xFE,0xD0,0xD2,0xC0,0x69,0x6B,0xC4}[r >> 16 & 15];
            for (int i = 1; i < 6; i++) m[q + i] = (u8)zu();
#ifdef PAARE          /* gezielt: Zeichenkettenbefehl + ADD/SUB DI/SI, MOV r8,[m] + OR/AND/TEST r8,r8 */
            { u32 e = zu(), v = k ? (u32)ops[k-1] : 0;
              if (v == 0xA4 || v == 0xA5 || (v >= 0xAA && v <= 0xAC && (e & 1))) { u32 r_ = v >= 0xAC ? 6 : v < 0xAA && (e & 2) ? 6 : 7; q = p; m[q] = (u8[]){0x01,0x03,0x29,0x2B}[e >> 4 & 3];
                  m[q+1] = (u8)(m[q] & 2 ? ((e >> 8 & 1) ? 0xC0 | r_ << 3 | (e >> 12 & 7) : (e >> 9 & 1) ? 0x46 | r_ << 3 : 0x06 | r_ << 3) : 0xC0 | (e >> 12 & 7) << 3 | r_); }
              else if (v == 0x8A || v == 0xAC) { u32 r_ = v == 0xAC ? 0 : e >> 6 & 7; q = p; m[q] = (u8[]){0x0A,0x08,0x22,0x84}[e >> 4 & 3]; m[q+1] = (u8)(0xC0 | r_ * 9); }
              else if ((e & 3) == 0) m[q] = (u8[]){0xA4,0xA5,0xAA,0xAB,0xAC,0x8A,0x9C,(u8)(e >> 9 & 1 ? 0x01 : 0x03)}[e >> 4 & 7]; }
#endif
#ifdef SCHLEIFEN      /* Spruenge vorwaerts innerhalb der Folge; Ziel wird unten eingesetzt */
            if (k && k + 1 < anz && (r >> 20 & 3) == 0) { u32 a = r >> 24 & 15; if ((a & 14) != 10) { if ((r >> 28) == 0) m[p] = 0xEB; else if ((r >> 28) == 1) m[p] = 0xE3; else m[p] = (u8)(0x70 | a); m[p + 1] = 0; sprg[ns++] = p; ops[k++] = m[p]; p += 2; continue; } }
#endif
            if ((zu() & 7) == 0) { dec(&d, SEG * 16, p); if (!d.bad && d.m && MO(&d) == 0 && RMM(&d) == 6) { u32 e = zu(), o = p + (d.seg >= 0) + 2; m[o] = (u8)(0xF8 | (e & 7)); m[o+1] = (u8)((e >> 8 & 0xF0) | 7); } }   /* Rand des 12-Bit-Versatzes */
#ifdef NACHLADEN      /* MOV [BP+n],r bzw. MOV r,[BP+n], danach derselbe Speicher noch einmal */
            { static u32 vp; u32 e = zu(); if (k && (ops[k-1] == 0x89 || ops[k-1] == 0x8B) && (m[vp + 1] & 0xC7) == 0x46 && (e & 7)) { q = p; m[q] = (u8[]){0x8B,0x03,0x3B,0x39,0x83,0x89,0x2B,0x01}[e >> 3 & 7]; m[q+1] = (u8)(0x46 | (m[q] == 0x83 ? 7 : e >> 6 & 7) << 3); m[q+2] = m[vp+2]; }
              else if (e & 1) { q = p; m[q] = e & 2 ? 0x89 : 0x8B; m[q+1] = (u8)(0x46 | (e >> 6 & 7) << 3); vp = q; } }
#endif
#ifdef VERGLEICH      /* CMP mit Konstante oder Register, dahinter Jcc; oft gleiche oder kleine Werte */
            { u32 e = zu(); if (k && (ops[k-1] == 0x80 || ops[k-1] == 0x81 || ops[k-1] == 0x83 || (ops[k-1] >= 0x38 && ops[k-1] < 0x3E)) && k + 1 == anz) { q = p; m[q] = (u8)(0x70 | (e & 15)); m[q+1] = (u8)(e >> 8); }
              else if (k + 2 == anz) { q = p; m[q] = (u8[]){0x80,0x81,0x83,0x83}[e & 3]; m[q+1] = (u8)(0x38 | (e >> 4 & 7) | (e >> 8 & 1 ? 0xC0 : 0x00)); if (e >> 9 & 1) { m[q+2] = (u8)((s32)(e >> 12 & 3) - 1); m[q+3] = (u8)(e >> 16 & 1 ? 0x80 : 0); } } }
#endif
#ifdef ESBX           /* viele Zugriffe ueber ES:[BX+n], BX bleibt im erlaubten Bereich */
            if (zu() & 1) { u32 e = zu(); q = p; m[q++] = 0x26; m[q] = (u8[]){0x8B,0x89,0x03,0x01,0x8A,0x88,0xFF,0x81}[e & 7]; m[q+1] = (u8)(0x47 | (e >> 3 & 1 ? 0x40 : 0) ); if (e >> 3 & 1) m[q+1] = 0x87; m[q+1] |= (u8)((m[q] == 0xFF ? e >> 4 & 1 : (e >> 4 & 7)) << 3); m[q+3] = (u8)((s32)(e >> 12 & 15) - 8); }
            dec(&d, SEG * 16, p); if (d.bad) continue;
            { static const u8 ok[] = {0x43,0x4B}; int w_ = schreibt_esbx(&d); for (u32 i = 0; i < sizeof ok; i++) if (d.op == ok[i]) w_ = 0; if (w_) continue; }
#else
            dec(&d, SEG * 16, p); if (d.bad || (esbx(&d) && d.disp)) continue;
#endif
#ifdef SCHLEIFEN
            if (d.end) continue;                  /* kein SP/BP/Segmentwechsel mitten drin, s. unten */
#endif
            if (d.seg < 0 && d.m && RMM(&d) == 6 && MO(&d) == 2) { if ((s16)d.disp > 0x1f00 || (s16)d.disp < -0x1f00) continue; }
            if (k + 1 < anz && (spbp(&d) || d.op == 0x07 || d.op == 0x17 || d.op == 0x1F || d.op == 0x8E || (d.op & 0xFE) == 0xC4)) continue;
            ops[k++] = d.op; p += d.len; if (d.end) break;
        }
#ifdef SCHLEIFEN
        /* Befehlsgrenzen nachzaehlen, Sprungziele auf spaetere Grenzen setzen, am Ende zurueck zum Anfang */
        { u32 gr[32], ng = 0, q = ip; while (q < p) { gr[ng++] = q; dec(&d, SEG * 16, q); q += d.len; } gr[ng++] = p;
          for (u32 i = 0; i < ns; i++) { u32 g[32], n2 = 0; for (u32 j = 0; j < ng; j++) if (gr[j] >= sprg[i] + 2 && gr[j] < sprg[i] + 100) g[n2++] = gr[j]; m[sprg[i] + 1] = (u8)(g[zu() % n2] - sprg[i] - 2);
              if ((zu() & 3) == 0 && sprg[i] + 2 - ip < 126) { if (zu() & 1) m[sprg[i]] = 0xE2; m[sprg[i] + 1] = (u8)(ip - sprg[i] - 2); } }     /* Ruecksprung mitten im Block */
          if (p + 2 - ip < 126) { m[p] = (zu() & 1) ? 0xE2 : 0x75; m[p + 1] = (u8)(ip - p - 2); p += 2; } }
        kopf[SEG * 16 + ip] = 1;
#endif
        m[p] = 0xF4;
        for (int i = 0; i < 8; i++) cpu.r.w[i] = (zu() & 3) ? (u16)zu() : (u16)((s32)(zu() & 7) - 3);
        if (zu() & 1) rDX = (u16)(zu() & 0xff);
        rSP = (u16)((zu() & 0x3ffe) + 0xA000); rBP = (u16)((zu() & 0x3ffe) + 0x9000);
#ifdef ESBX
        rBX = (u16)(0x1000 + (zu() & 0x3fff));
#endif
        for (int i = 0; i < 4; i++) set_seg(i, SEG);
        set_flags(2 | (zu() & 0x8D5)); cpu.df = 0; cpu.ip = ip; cpu.iff = cpu.tf = 0;
        kopiere(anf, m, FENSTER); Cpu vor = cpu; u32 lin = SEG * 16 + ip;
        noffen = 0; u32 *c = uebersetzen(SEG, ip); code_gueltig(); if (!c) { tbl[lin] = 0; continue; }
        memcpy(ar_t, ar_h, sizeof ar_t);
        u32 bn = blk_n, live = blk_live; cpu.left = (s32)bn; ((void (*)(u32 *))st_enter)(c); tbl[lin] = 0; __asm__ volatile("fence\n.word 0x0000100f");
        Cpu j = cpu; u32 getan = bn - (u32)cpu.left; kopiere(jr_, m, FENSTER); kopiere(m, anf, FENSTER);
        cpu = vor; if (getan) cpu_run((s32)getan); Cpu q = cpu; u32 f1, f2, mask = 0; cpu = j; f1 = get_flags(); cpu = q; f2 = get_flags();
        if (live & FC) mask |= 1; if (live & FZ) mask |= 0xC4; if (live & FO) mask |= 0x800; if (live & FA) mask |= 16; if (getan != bn) mask = 0;
        n++; for (int i = 0; i < k; i++) je_op[ops[i]]++;
        /* m[lin] selbst ueberschriebener Code zaehlt nicht */
        if (memcmp(m + ip, anf + ip, p - ip + 1)) { kopiere(m, anf, FENSTER); continue; }
        if (memcmp(&q.r, &j.r, 16) || memcmp(q.s, j.s, 8) || memcmp(q.sb, j.sb, 16) || q.ip != j.ip || ((f1 ^ f2) & mask) || q.df != j.df || memcmp(jr_, m, FENSTER)) {
            f++; falsch[ops[k-1]]++;
            if (f <= 30) { printf("FALSCH n=%u/%u ip %04x/%04x fl %04x/%04x maske %x:", (unsigned)getan, (unsigned)bn, (unsigned)j.ip, (unsigned)q.ip, (unsigned)f1, (unsigned)f2, (unsigned)mask);
                for (int i = 0; i < 8; i++) if (j.r.w[i] != q.r.w[i]) printf(" r%d %04x/%04x", i, j.r.w[i], q.r.w[i]);
                for (u32 a = 0; a < FENSTER; a++) if (jr_[a] != m[a]) { printf(" mem %05x %02x/%02x", (unsigned)a, jr_[a], m[a]); break; }
                printf(" code"); for (u32 a = ip; a < p; a++) printf(" %02x", anf[a]); printf("\n"); }
        }
        if (++teil == 5000) { teil = 0; int versch = 0; for (int i = 0; i < 256; i++) versch += je_op[i] != 0; printf("ZUFALL Saat %d: %u Folgen, %u falsch, %d Opcodes\n", SAAT, (unsigned)n, (unsigned)f, versch); fflush(stdout); }
    }
}
#endif
