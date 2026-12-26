/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dos.c - BIOS-/DOS-Dienste, so weit ein Real-Mode-Spiel sie braucht. Selbst geschrieben, kein DOS-/BIOS-Code. */
#include "pc.h"
#include "jit.h"
#include <string.h>
int dos_exited, dos_exitcode;
VFile vfiles[16];

static char up(char c){ return c >= 'a' && c <= 'z' ? c - 32 : c; }
VFile *vfs_find(const char *name){
    const char *p = name; for (const char *q = name; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') p = q + 1;
    for (int i = 0; i < 16; i++) if (vfiles[i].used) { const char *a = p, *b = vfiles[i].name;
        while (*a && up(*a) == *b) a++, b++; if (!*a && !*b) return &vfiles[i]; }
    return 0;
}
VFile *vfs_add(const char *name, u8 *data, u32 len){
    for (int i = 0; i < 16; i++) if (!vfiles[i].used) { VFile *f = &vfiles[i]; memset(f, 0, sizeof *f);
        const char *p = name; for (const char *q = name; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') p = q + 1;
        for (int k = 0; k < 12 && p[k]; k++) f->name[k] = up(p[k]);
        f->data = data; f->len = f->cap = len; f->used = 1; return f; }
    return 0;
}

/* --- Speicherverwaltung (Paragraphen) --- */
#define MEM_LO 0x0080
#define MEM_HI 0x9FC0
static struct { u16 seg, n; int used; } blk[128]; static int nblk;
static void coalesce(void){ for (int i = 0; i + 1 < nblk; ) if (!blk[i].used && !blk[i+1].used) { blk[i].n += blk[i+1].n;
    memmove(&blk[i+1], &blk[i+2], (nblk - i - 2) * sizeof blk[0]); nblk--; } else i++; }
static u32 largest(void){ u32 m = 0; for (int i = 0; i < nblk; i++) if (!blk[i].used && blk[i].n > m) m = blk[i].n; return m ? m - 1 : 0; }
static void split(int i, u32 n){ if (blk[i].n > n && nblk < 127) { memmove(&blk[i+2], &blk[i+1], (nblk - i - 1) * sizeof blk[0]); nblk++;
    blk[i+1].seg = blk[i].seg + n; blk[i+1].n = blk[i].n - n; blk[i+1].used = 0; blk[i].n = n; } }
static u32 mem_alloc(u32 n){ n++;  /* ein Paragraph Kopf wie beim MCB */
    for (int i = 0; i < nblk; i++) if (!blk[i].used && blk[i].n >= n) { split(i, n); blk[i].used = 1; return blk[i].seg + 1; } return 0; }
static int mem_find(u32 seg){ for (int i = 0; i < nblk; i++) if (blk[i].used && blk[i].seg + 1u == seg) return i; return -1; }

static struct { VFile *f; u32 pos; int dev, open, wr; } fh[20];
static u16 psp, dta_seg, dta_off; static int find_i; static char find_pat[16];

static void ret_flag(int bit, int on){ u32 a = cpu.sb[SS] + (u16)(rSP + 4); if (on) ram[a] |= bit; else ram[a] &= ~bit; }
#define OKF() ret_flag(1, 0)
#define ERR(e) do { rAX = (e); ret_flag(1, 1); } while (0)
static void retry(void){ cpu.ip -= 3; cpu.iff = 1; if (cpu.left > 8) { icount += 0; cpu.left = 8; } }
static void getstr(char *d, int n, u32 a){ int i = 0; while (i < n - 1 && ram[a]) d[i++] = ram[a++]; d[i] = 0; }

/* --- BIOS-Tastaturpuffer in 40:1E --- */
static void bkey_put(u32 k){ u32 h = rd16(0x41C), n = h + 2; if (n >= 0x3E) n = 0x1E; if (n == rd16(0x41A)) return; wr16(0x400 + h, k); wr16(0x41C, n); }
u32 tasten_leer;                         /* vergebliche Tastaturabfragen: Daran erkennt main.c, dass ein Menue nur wartet */
int bios_key(int rm){ u32 t = rd16(0x41A); if (t == rd16(0x41C)) return -1; u32 k = rd16(0x400 + t); if (rm) { t += 2; if (t >= 0x3E) t = 0x1E; wr16(0x41A, t); } return k; }
static const char kn[] = "\0\0331234567890-=\010\tqwertyuiop[]\r\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
static const char ks[] = "\0\033!@#$%^&*()_+\010\0QWERTYUIOP{}\r\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
static void int09(void){
    static int e0; u32 sc = io_in(0x60, 0); u8 *fl = &ram[0x417];
    io_out(0x20, 0x20, 0);
    if (sc == 0xE0) { e0 = 1; return; }
    int upk = sc & 0x80; sc &= 0x7f; int ext = e0; e0 = 0;
    int bit = sc == 0x36 ? 1 : sc == 0x2A ? 2 : sc == 0x1D ? 4 : sc == 0x38 ? 8 : 0;
    if (bit) { if (upk) *fl &= ~bit; else *fl |= bit; return; }
    if (upk) return;
    u32 c = 0;
    if (sc < 0x3A) { c = (u8)((*fl & 3) ? ks : kn)[sc]; if (*fl & 4) { u32 l = (u8)kn[sc]; c = l >= 'a' && l <= 'z' ? l - 96 : 0; } }
    else if (sc == 0x4A) c = '-'; else if (sc == 0x4E) c = '+';
    if (ext && sc == 0x1C) c = 13;
    bkey_put(sc << 8 | c);
}

static void int10(void){
    switch (rAH) {
    case 0x00: bios_setmode(rAL); break;
    case 0x01: case 0x05: case 0x06: case 0x07: case 0x0B: case 0x11: break;
    case 0x02: wr16(0x450, rDX); break;
    case 0x03: rDX = rd16(0x450); rCX = 0x0607; break;
    case 0x08: rAX = 0x0720; break;
    case 0x09: case 0x0A: break;
    case 0x0E: plat_log("%c", rAL); break;
    case 0x0F: rAL = (u8)vmode; rAH = vmode == 0x13 ? 40 : 80; rBH = 0; break;
    case 0x10: switch (rAL) {
        case 0x10: io_out(0x3C8, rBL, 0); io_out(0x3C9, rDH, 0); io_out(0x3C9, rCH, 0); io_out(0x3C9, rCL, 0); break;
        case 0x12: for (u32 i = 0; i < rCX; i++) for (int k = 0; k < 3; k++) dac[((rBX + i) & 255) * 3 + k] = ram[cpu.sb[ES] + (u16)(rDX + i*3 + k)] & 63; dac_dirty = 1; break;
        case 0x15: rDH = dac[rBL*3]; rCH = dac[rBL*3+1]; rCL = dac[rBL*3+2]; break;
        case 0x17: for (u32 i = 0; i < rCX; i++) for (int k = 0; k < 3; k++) ram[cpu.sb[ES] + (u16)(rDX + i*3 + k)] = dac[((rBX + i) & 255) * 3 + k]; break;
        default: break; } break;
    case 0x12: if (rBL == 0x10) { rBX = 0x0003; rCX = 9; } break;
    case 0x1A: if (rAL == 0) { rAL = 0x1A; rBX = 0x0008; } break;
    default: plat_log("int10 ax=%04x unbekannt\n", rAX);
    }
}

static void put_find(VFile *f){
    u32 d = dta_seg * 16 + dta_off; ram[d+0x15] = 0x20; wr16(d+0x16, 0); wr16(d+0x18, 0x21); wr16(d+0x1A, f->len); wr16(d+0x1C, f->len >> 16);
    memcpy(ram + d + 0x1E, f->name, 13);
}
static int match(const char *p, const char *n){
    for (; *p; p++) { if (*p == '*') { while (*n && *n != '.') n++; continue; } if (*p == '?') { if (*n && *n != '.') n++; continue; } if (up(*p) != *n) { if (*p == '.' && !*n) continue; return 0; } n++; }
    return !*n;
}
static void find_next(void){ for (; find_i < 16; find_i++) if (vfiles[find_i].used && match(find_pat, vfiles[find_i].name)) { put_find(&vfiles[find_i++]); OKF(); return; } ERR(18); }

static void int21(void){
    char nm[80]; u32 h, n, a; int i;
    switch (rAH) {
    case 0x02: plat_log("%c", rDL); break;
    case 0x06: if (rDL != 0xff) { plat_log("%c", rDL); break; } i = bios_key(1); if (i < 0) { rAL = 0; ret_flag(0x40, 1); } else { rAL = (u8)i; ret_flag(0x40, 0); } break;
    case 0x01: case 0x07: case 0x08: i = bios_key(1); if (i < 0) { retry(); return; } rAL = (u8)i; if (!rAL) bkey_put(i >> 8); break;
    case 0x09: a = cpu.sb[DS] + rDX; for (i = 0; i < 2000 && ram[a] != '$'; i++) plat_log("%c", ram[a++]); break;
    case 0x0B: rAL = bios_key(0) < 0 ? 0 : 0xff; if (!rAL) tasten_leer++; break;
    case 0x0C: while (bios_key(1) >= 0) {} rAL = 0; break;
    case 0x0D: break;
    case 0x0E: rAL = 3; break;
    case 0x19: rAL = 2; break;
    case 0x1A: dta_seg = cpu.s[DS]; dta_off = rDX; break;
    case 0x25: wr16(rAL * 4, rDX); wr16(rAL * 4 + 2, cpu.s[DS]); break;
    case 0x2A: rCX = 1996; rDX = 0x0101; rAL = 1; break;
    case 0x2B: case 0x2D: rAL = 0; break;
    case 0x2C: { u32 t = plat_us() / 10000; rDL = t % 100; rDH = t / 100 % 60; rCL = t / 6000 % 60; rCH = 12; break; }
    case 0x2F: set_seg(ES, dta_seg); rBX = dta_off; break;
    case 0x30: rAX = 0x0005; rBX = rCX = 0; break;
    case 0x33: rDL = 0; break;
    case 0x35: rBX = rd16(rAL * 4); set_seg(ES, rd16(rAL * 4 + 2)); break;
    case 0x36: rAX = 8; rBX = 20000; rCX = 512; rDX = 40000; break;
    case 0x3B: OKF(); break;
    case 0x3C: case 0x5B: case 0x3D: { getstr(nm, sizeof nm, cpu.sb[DS] + rDX); int cr = rAH != 0x3D; VFile *f = vfs_find(nm);
        plat_log("%s %s%s\n", cr ? "anlegen" : "oeffnen", nm, f || cr ? "" : " - fehlt");
        if (!f && cr) f = vfs_add(nm, 0, 0);
        if (!f) { ERR(2); break; }
        if (cr) { f->len = 0; f->dirty = 1; }
        for (h = 5; h < 20 && fh[h].open; h++) {} if (h == 20) { ERR(4); break; }
        fh[h].f = f; fh[h].pos = 0; fh[h].open = 1; fh[h].dev = 0; fh[h].wr = 0; rAX = (u16)h; OKF(); break; }
    case 0x3E: h = rBX; if (h >= 20 || !fh[h].open) { ERR(6); break; } fh[h].open = 0; if (fh[h].f && fh[h].f->dirty) { fh[h].f->dirty = 0; plat_file_closed(fh[h].f); } OKF(); break;
    case 0x3F: h = rBX; if (h >= 20 || !fh[h].open) { ERR(6); break; } if (fh[h].dev) { rAX = 0; OKF(); break; }
        n = rCX; { VFile *f = fh[h].f; if (fh[h].pos >= f->len) n = 0; else if (n > f->len - fh[h].pos) n = f->len - fh[h].pos;
        a = cpu.sb[DS] + rDX; if (n) memcpy(ram + a, f->data + fh[h].pos, n); fh[h].pos += n; } rAX = (u16)n; OKF(); break;
    case 0x40: h = rBX; if (h >= 20 || !fh[h].open) { ERR(6); break; } n = rCX; a = cpu.sb[DS] + rDX;
        if (fh[h].dev) { for (u32 k = 0; k < n; k++) plat_log("%c", ram[a+k]); rAX = (u16)n; OKF(); break; }
        { VFile *f = fh[h].f; extern void *malloc(size_t); u32 e = fh[h].pos + n;
          if (e > f->cap) { u32 c = e + 4096; u8 *d = malloc(c); if (!d) { ERR(5); break; } if (f->len) memcpy(d, f->data, f->len); f->data = d; f->cap = c; }
          if (n) { memcpy(f->data + fh[h].pos, ram + a, n); if (e > f->len) f->len = e; } else f->len = fh[h].pos; fh[h].pos = e; f->dirty = 1; } rAX = (u16)n; OKF(); break;
    case 0x41: { getstr(nm, sizeof nm, cpu.sb[DS] + rDX); VFile *f = vfs_find(nm); if (!f) ERR(2); else { f->used = 0; OKF(); } break; }
    case 0x42: h = rBX; if (h >= 20 || !fh[h].open) { ERR(6); break; } { s32 o = (s32)((u32)rCX << 16 | rDX); u32 b = rAL == 0 ? 0 : rAL == 1 ? fh[h].pos : fh[h].f ? fh[h].f->len : 0;
        fh[h].pos = b + o; rAX = (u16)fh[h].pos; rDX = (u16)(fh[h].pos >> 16); OKF(); break; }
    case 0x43: getstr(nm, sizeof nm, cpu.sb[DS] + rDX); if (!vfs_find(nm)) ERR(2); else { rCX = 0x20; OKF(); } break;
    case 0x44: h = rBX; if (rAL == 0) { if (h >= 20 || !fh[h].open) { ERR(6); break; } rDX = fh[h].dev ? 0x80D3 : 2; OKF(); } else if (rAL == 8 || rAL == 1) { rAX = 1; OKF(); } else ERR(1); break;
    case 0x47: ram[cpu.sb[DS] + rSI] = 0; OKF(); break;
    case 0x48: n = mem_alloc(rBX); if (!n) { rBX = (u16)largest(); ERR(8); } else { rAX = (u16)n; OKF(); } break;
    case 0x49: i = mem_find(cpu.s[ES]); if (i < 0) { ERR(9); break; } blk[i].used = 0; coalesce(); OKF(); break;
    case 0x4A: i = mem_find(cpu.s[ES]); if (i < 0) { ERR(9); break; } n = rBX + 1u;
        if (n <= blk[i].n) { split(i, n); coalesce(); OKF(); }
        else if (i + 1 < nblk && !blk[i+1].used && blk[i].n + blk[i+1].n >= n) { blk[i].n += blk[i+1].n; memmove(&blk[i+1], &blk[i+2], (nblk - i - 2) * sizeof blk[0]); nblk--; split(i, n); OKF(); }
        else { rBX = (u16)(blk[i].n - 1 + (i + 1 < nblk && !blk[i+1].used ? blk[i+1].n : 0)); ERR(8); } break;
    case 0x4C: case 0x00: dos_exited = 1; dos_exitcode = rAH ? rAL : 0; cpu.left = 0; cpu.halted = 1; plat_log("Programmende, Code %d\n", dos_exitcode); break;
    case 0x4E: getstr(nm, sizeof nm, cpu.sb[DS] + rDX); { char *p = nm; for (char *q = nm; *q; q++) if (*q == '\\' || *q == ':') p = q + 1; strncpy(find_pat, p, 15); } find_i = 0; find_next(); break;
    case 0x4F: find_next(); break;
    case 0x57: rCX = 0; rDX = 0x21; OKF(); break;
    case 0x58: rAX = 0; OKF(); break;
    case 0x59: rAX = 2; rBX = rCX = 0; break;
    case 0x62: rBX = psp; break;
    default: plat_log("int21 ax=%04x unbekannt\n", rAX); ERR(1);
    }
}

void native_call(int n){
    int k;
    switch (n) {
    case 0x08: { u32 t = rd16(0x46C) | rd16(0x46E) << 16; t++; wr16(0x46C, t); wr16(0x46E, t >> 16); io_out(0x20, 0x20, 0); break; }
    case 0x09: int09(); break;
    case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F: io_out(0x20, 0x20, 0); break;
    case 0x10: int10(); break;
    case 0x11: rAX = 0x0021; break;
    case 0x12: rAX = 640; break;
    case 0x15: if (rAH == 0x88) { rAX = 0; OKF(); } else ERR(0x8600); break;
    case 0x16: switch (rAH) {
        case 0x00: case 0x10: k = bios_key(1); if (k < 0) { retry(); return; } rAX = (u16)k; break;
        case 0x01: case 0x11: k = bios_key(0); ret_flag(0x40, k < 0); if (k >= 0) rAX = (u16)k; break;
        case 0x02: case 0x12: rAL = ram[0x417]; break;
        case 0x03: break;
        case 0x05: bkey_put(rCX); rAL = 0; break; } break;
    case 0x1A: if (rAH == 0) { rAL = 0; rCX = rd16(0x46E); rDX = rd16(0x46C); } break;
    case 0x1C: case 0x1B: case 0x23: case 0x24: break;
    case 0x20: rAX = 0; int21(); break;
    case 0x21: int21(); break;
    case 0x28: case 0x2A: break;
    case 0x2F: if (rAX != 0x1600 && rAX != 0x4300 && rAX != 0x1687) plat_log("int2f ax=%04x\n", rAX); break;
    case 0x33: if (!mouse_int33()) plat_log("int33 ax=%04x unbekannt\n", rAX); break;
    case 0x67: rAH = 0x84; break;
    case 0x00: plat_fatal("Division durch null bei %04x:%04x", rd16(cpu.sb[SS] + rSP + 2), rd16(cpu.sb[SS] + rSP)); break;
    default: plat_log("int %02x ax=%04x unbekannt\n", n, rAX);
    }
}

int dos_boot(const char *exe, const char *tail){
    VFile *f = vfs_find(exe); if (!f || f->len < 32 || f->data[0] != 'M' || f->data[1] != 'Z') return -1;
    const u8 *d = f->data;
#define H(o) ((u32)d[o] | (u32)d[(o)+1] << 8)
    memset(&cpu, 0, sizeof cpu); memset(ram, 0, 0xA0000);
    for (int i = 0; i < 256; i++) { u32 o = 0x100 + i * 8, a = 0xF0000 + o; wr16(i*4, o); wr16(i*4+2, 0xF000);
        ram[a] = 0x0F; ram[a+1] = 0xFF; ram[a+2] = (u8)i; ram[a+3] = 0xCF; if (i == 8) { ram[a+3] = 0xCD; ram[a+4] = 0x1C; ram[a+5] = 0xCF; } }
    ram[0xFFFFE] = 0xFC; wr16(0x410, 0x0021); wr16(0x413, 640); wr16(0x41A, 0x1E); wr16(0x41C, 0x1E); wr16(0x480, 0x1E); wr16(0x482, 0x3E); wr16(0x463, 0x3D4); ram[0x449] = 3; wr16(0x44A, 80); ram[0x484] = 24;
    nblk = 1; blk[0].seg = MEM_LO; blk[0].n = MEM_HI - MEM_LO; blk[0].used = 0;
    u32 env = mem_alloc(16), e = env * 16;
    static const char ev[] = "PATH=C:\\\0BLASTER=A220 I7 D1 T3\0"; memcpy(ram + e, ev, sizeof ev); e += sizeof ev; wr16(e, 1); e += 2;
    memcpy(ram + e, "C:\\", 3); strcpy((char *)ram + e + 3, f->name);
    u32 n = largest(); psp = (u16)mem_alloc(n); u32 p = psp * 16;
    ram[p] = 0xCD; ram[p+1] = 0x20; wr16(p+2, psp + n); wr16(p+0x2C, env); for (int i = 0; i < 20; i++) ram[p+0x18+i] = i < 5 ? 1 : 0xff;
    ram[p+0x50] = 0xCD; ram[p+0x51] = 0x21; ram[p+0x52] = 0xCB;
    u32 tl = (u32)strlen(tail); ram[p+0x80] = (u8)tl; memcpy(ram+p+0x81, tail, tl); ram[p+0x81+tl] = 13;
    u32 hdr = H(8) * 16, img = (H(4) - (H(2) ? 1 : 0)) * 512 + H(2) - hdr, load = psp + 16u;
    if (hdr + img > f->len || img > n * 16) return -2;
    memcpy(ram + load * 16, d + hdr, img);
    for (u32 i = 0, r = H(24); i < H(6); i++, r += 4) { u32 a = load * 16 + H(r+2) * 16 + H(r); wr16(a, rd16(a) + load); }
#if defined __riscv && !defined OHNE_JIT
    for (u32 i = 0, r = H(24); i < H(6); i++, r += 4) { u32 a = load * 16 + H(r+2) * 16 + H(r); if (a >= load * 16 + 2) jit_ziel(rd16(a), rd16(a - 2)); }      /* was der Lader anpasst, sind Segmente: davor steht der Versatz */
#endif
    memset(fh, 0, sizeof fh); for (int i = 0; i < 5; i++) fh[i].open = fh[i].dev = 1;
    dta_seg = psp; dta_off = 0x80;
    set_seg(DS, psp); set_seg(ES, psp); set_seg(SS, load + H(14)); rSP = (u16)H(16); set_seg(CS, load + H(22)); cpu.ip = H(20);
    set_flags(0x202); dos_exited = 0; return 0;
}
