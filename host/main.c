/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pruefprogramm fuer den PC: laeuft ohne Fenster, Eingaben aus Skript, Bilder als PPM.
 * breakfree-host VERZ [-m MIPS] [-t sek] [-k skript] [-p praefix] [-e ms] [-w ton.raw]
 * Skriptzeile: <ms> <scancode hex> <1|0>   oder   <ms> m <dx> <dy> <knoepfe> */
#include "../src/pc.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <dirent.h>
static double mips = 4; static const char *wdir;
static u64 cur(void){ return icount + slice_len - cpu.left; }
u32 plat_us(void){ return (u32)(u64)(cur() / mips); }
void plat_log(const char *f, ...){ va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); }
void plat_fatal(const char *f, ...){ va_list a; va_start(a, f); fprintf(stderr, "FEHLER: "); vfprintf(stderr, f, a); fprintf(stderr, "\n"); va_end(a); exit(3); }
void plat_file_closed(VFile *f){ plat_log("geschrieben: %s (%u)\n", f->name, f->len); }
static void ppm(const char *pre, int ms){ char n[300]; snprintf(n, sizeof n, "%s%07d.ppm", pre, ms); FILE *o = fopen(n, "wb"); fprintf(o, "P6\n320 200\n255\n");
    for (int i = 0; i < 64000; i++) { u8 *c = &dac[ram[0xA0000 + i] * 3]; for (int k = 0; k < 3; k++) fputc(c[k] << 2 | c[k] >> 4, o); } fclose(o); }
int main(int ac, char **av){
    double secs = 20; const char *scr = 0, *pre = 0, *wav = 0, *prof = 0; int every = 1000, stat = 0; wdir = av[1];
    for (int i = 2; i + 1 < ac; i += 2) switch (av[i][1]) { case 'm': mips = atof(av[i+1]); break; case 't': secs = atof(av[i+1]); break; case 'k': scr = av[i+1]; break;
        case 'p': pre = av[i+1]; break; case 'e': every = atoi(av[i+1]); break; case 'w': wav = av[i+1]; break; case 's': stat = atoi(av[i+1]); break; case 'c': prof = av[i+1]; break; }
    DIR *d = opendir(wdir); struct dirent *de; char exe[32] = "BRKFREE.EXE";
    while (d && (de = readdir(d))) { char p[512]; snprintf(p, sizeof p, "%s/%s", wdir, de->d_name); if (de->d_name[0] == '.' || strlen(de->d_name) > 12) continue;
        FILE *f = fopen(p, "rb"); if (!f) continue; fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f); if (n < 0 || n > 9999999) { fclose(f); continue; } u8 *b = malloc(n + 1); fread(b, 1, n, f); fclose(f); vfs_add(de->d_name, b, n); }
    hw_init(); int r = dos_boot(exe, ""); if (r) { fprintf(stderr, "Start fehlgeschlagen %d\n", r); return 2; }
    FILE *s = scr ? fopen(scr, "r") : 0; char ln[100]; u32 nms = 0; int have = 0; FILE *w = wav ? fopen(wav, "wb") : 0; u32 tw = 0; u32 nx = 0;
    u32 nb = 0, bilder = 0, alt = 0, nst = 1000;
    static u32 hist[0x11000]; (void)prof;
    while (!dos_exited) {
        u32 ms = (u32)(cur() / mips / 1000);
        if (ms >= secs * 1000) break;
        while (s) { if (!have) { if (!fgets(ln, sizeof ln, s)) { fclose(s); s = 0; break; } if (sscanf(ln, "%u", &nms) != 1) continue; have = 1; }
            if (nms > ms) break; have = 0; int a, b, c; unsigned k; char t[8]; sscanf(ln, "%*u %7s", t);
            if (t[0] == 'm') { sscanf(ln, "%*u m %d %d %d", &a, &b, &c); hw_mouse(a, b, c); } else { sscanf(ln, "%*u %x %d", &k, &a); hw_key(k, a); } }
        if (pre && ms >= nx) { ppm(pre, ms); nx = ms + every; }
        if (stat && ms >= nb) { nb = ms + 5; u32 h = 0; for (int i = 0; i < 64000; i += 28) h = h * 31 + *(u32 *)(void *)(ram + 0xA0000 + i); if (h != alt) bilder++, alt = h; if (ms >= nst) { nst += 1000; printf("%u:%u ", ms / 1000, bilder); bilder = 0; } }
        if (w) while (tw < ms * 48) { s16 buf[48]; hw_audio(buf, 48, 48000); fwrite(buf, 2, 48, w); tw += 48; }
        if (prof) hist[(cpu.sb[CS] + cpu.ip) >> 4]++;
        pc_step(prof ? 97 : 200);
    }
    if (prof) { FILE *f = fopen(prof, "w"); for (int i = 0; i < 0x11000; i++) if (hist[i]) fprintf(f, "%u %05x\n", hist[i], i << 4); fclose(f); }
    fprintf(stderr, "Ende: %.1f s virtuell, %llu Befehle, CS:IP %04x:%04x\n", cur() / mips / 1e6, (unsigned long long)cur(), cpu.s[CS], cpu.ip);
    return 0;
}
