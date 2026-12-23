/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Interpreter gegen die echte x86-CPU: Rechen-, Schiebe-, Mul-/Div-Befehle mit 8/16 Bit (gleiche Kodierung im 64-Bit-Modus mit 66h). */
#include "../src/pc.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
int irq_deliverable(void){ return 0; } u32 io_in(u32 p,int w){ return 0; } void io_out(u32 p,u32 v,int w){} void native_call(int n){}
void plat_log(const char *f, ...){} void plat_fatal(const char *f, ...){ printf("fatal\n"); }
static u64 z = 88172645463325252ull; static u32 zu(void){ z ^= z << 13; z ^= z >> 7; z ^= z << 17; return (u32)(z >> 16); }
int main(void){
    u8 *x = mmap(0, 4096, 7, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); u32 n = 0, f = 0; static u32 je[256];
    static const u8 grp[] = {0x80,0x81,0x83,0xC0,0xC1,0xD0,0xD1,0xD2,0xD3,0xF6,0xF7,0xFE,0xFF,0x69,0x6B,0x84,0x85};
    while (n < 20000000) {
        u8 b[8]; int l = 0, op = (zu() & 1) ? (zu() % 8) << 3 | (zu() % 4) : grp[zu() % sizeof grp];
        int m = 0xC0 | (zu() & 63), r = m >> 3 & 7, rm = m & 7; if (r == 4 && !(op >= 0x80 && op != 0x84 && op != 0x85 && op != 0x69 && op != 0x6B)) continue; if (rm == 4) continue;
        if (!(op & 1) && 0) continue;
        if (op == 0xFE || op == 0xFF) { if (r > 1) continue; }
        if (op == 0xF6 && r == 1) continue; if (op == 0xF7 && r == 1) continue;
        if ((op >= 0xC0 && op <= 0xC1) || (op >= 0xD0 && op <= 0xD3)) if (r == 6) continue;
        b[l++] = (u8)op; b[l++] = (u8)m;
        int im = op == 0x81 || op == 0x69 || (op == 0xF7 && r == 0) ? 2 : op == 0x80 || op == 0x83 || op == 0x6B || op == 0xC0 || op == 0xC1 || (op == 0xF6 && r == 0) ? 1 : 0; for (int i = 0; i < im; i++) b[l++] = (u8)zu();
        u16 reg[8]; for (int i = 0; i < 8; i++) reg[i] = (zu() & 3) ? (u16)zu() : (u16)((s32)(zu() & 7) - 3); reg[4] = 0x8000; if (zu() & 1) reg[2] &= 0x3f; if (op == 0xD2 || op == 0xD3 || op == 0xC0 || op == 0xC1) { reg[1] = (reg[1] & 0xff00) | (zu() & 31); if (op < 0xD0) b[2] &= 31; }
        u32 fl = 2 | (zu() & 0x8D5);  if (fl & 0x40) fl = (fl | 4) & ~0x80u;   /* ZF=1 heisst Ergebnis 0: PF=1, SF=0 (andere Kombinationen kennt cpu.zsp nicht) */
        if ((op == 0xF6 || op == 0xF7) && r >= 6) { int w = op & 1; u32 dv = w ? reg[rm] : (rm < 4 ? reg[rm] & 255 : reg[rm & 3] >> 8); if (!dv) continue;
            if (r == 6) { if (w ? reg[2] >= dv : (reg[0] >> 8) >= dv) continue; } else { s64: ; long long v = w ? (int)((u32)reg[2] << 16 | reg[0]) : (s16)reg[0], d = w ? (s16)dv : (s8)dv, q = v / d; if (w ? (q > 32767 || q < -32768) : (q > 127 || q < -128)) continue; } }
        /* echte CPU */
        u8 *p = x; *p++ = 0x66; memcpy(p, b, l); p += l; *p++ = 0xC3; __builtin___clear_cache((char *)x, (char *)p);
        u64 R[9]; for (int i = 0; i < 8; i++) R[i] = reg[i]; R[8] = fl | 0x202;
        __asm__ volatile("push %%rbx\n push %%rbp\n mov %0,%%r8\n mov %1,%%r9\n mov 64(%%r8),%%r10\n push %%r10\n popfq\n mov 0(%%r8),%%rax\n mov 8(%%r8),%%rcx\n mov 16(%%r8),%%rdx\n mov 24(%%r8),%%rbx\n mov 40(%%r8),%%rbp\n mov 48(%%r8),%%rsi\n mov 56(%%r8),%%rdi\n call *%%r9\n"
            "mov %%rax,0(%%r8)\n mov %%rcx,8(%%r8)\n mov %%rdx,16(%%r8)\n mov %%rbx,24(%%r8)\n mov %%rbp,40(%%r8)\n mov %%rsi,48(%%r8)\n mov %%rdi,56(%%r8)\n pushfq\n pop %%r10\n mov %%r10,64(%%r8)\n pop %%rbp\n pop %%rbx"
            : : "r"(R), "r"(x) : "rax","rcx","rdx","rsi","rdi","r8","r9","r10","r11","memory","cc");
        u64 F = R[8];
        memset(&cpu, 0, sizeof cpu); set_seg(CS, 0x100); set_seg(SS, 0x3000); memcpy(ram + 0x1000, b, l); for (int i = 0; i < 8; i++) cpu.r.w[i] = reg[i]; set_flags(fl); cpu_run(1);
        u32 mask = 0x8D5; int cnt = op < 0xD0 ? b[2] & 31 : op < 0xD2 ? 1 : reg[1] & 31;
        if ((op >= 0xC0 && op <= 0xC1) || (op >= 0xD0 && op <= 0xD3)) { mask &= ~0x10; if (cnt != 1) mask &= ~0x800; if (cnt > ((op & 1) ? 16 : 8) || (cnt == ((op & 1) ? 16 : 8))) mask &= ~1; }
        else if (op == 0x69 || op == 0x6B || ((op & 0xFE) == 0xF6 && (r == 4 || r == 5))) mask = 0x801; else if ((op & 0xFE) == 0xF6 && r >= 6) mask = 0;
        else { int o = op < 0x40 ? op >> 3 : r; if (op == 0x84 || op == 0x85 || ((op & 0xFE) == 0xF6 && r == 0) || ((op < 0x40 || (op >= 0x80 && op <= 0x83)) && (o == 1 || o == 4 || o == 6))) mask &= ~0x10; }
        int bad = ((get_flags() ^ (u32)F) & mask) != 0; for (int i = 0; i < 8; i++) if (i != 4 && cpu.r.w[i] != (u16)R[i]) bad = 1;
        n++; je[op]++;
        if (bad && f++ < 20) { printf("FALSCH %02x %02x %02x %02x cl=%d fl vor %04x: %04x/%04x maske %03x", b[0], b[1], l > 2 ? b[2] : 0, l > 3 ? b[3] : 0, reg[1] & 255, fl, get_flags(), (u32)F & 0xfff, mask); for (int i = 0; i < 8; i++) if (i != 4 && cpu.r.w[i] != (u16)R[i]) printf(" r%d %04x/%04x (%04x)", i, cpu.r.w[i], (u16)R[i], reg[i]); printf("\n"); }
    }
    int v = 0; for (int i = 0; i < 256; i++) v += je[i] != 0; printf("ECHT: %u Befehle, %u falsch, %d Opcodes\n", n, f, v); return f != 0;
}
