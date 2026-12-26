/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Oberflaeche fuer den Analogue Pocket (openfpgaOS-App). */
#include "of.h"
#include "../src/pc.h"
#include "../src/jit.h"
#include "tastatur.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#define SAV "/breakfree.sav"
#define SAV_MAGIC 0x31534642u          /* "BFS1" */
#define SAV_MAX 4000
#ifndef SCHRITT
#define SCHRITT 3000
#endif
#ifndef SCHRITT_MAX
#define SCHRITT_MAX 9000
#endif
#ifndef PAUSE_AB
#define PAUSE_AB 7500                        /* us bis zur naechsten Unterbrechung, ab denen in einer Wartezeit uebersetzt wird */
#endif

#ifdef JIT_PRUEF
u32 plat_us(void){ extern u32 pruef_uhr; extern int pruef_steht; return pruef_steht ? pruef_uhr : of_time_us() - pruef_us; }
#else
u32 plat_us(void){ return of_time_us(); }
#endif
void plat_log(const char *f, ...){
#ifdef PROTOKOLL
    va_list a; va_start(a, f); vprintf(f, a); va_end(a);
#else
    (void)f;
#endif
}
static void halt(void){ for (;;) usleep(100000); }
void plat_fatal(const char *f, ...){
    va_list a; of_video_set_display_mode(OF_DISPLAY_TERMINAL);
    printf("\033[2J\033[H\n  Emulator stopped:\n\n  "); va_start(a, f); vprintf(f, a); va_end(a); printf("\n"); fflush(stdout); halt();
}
void plat_file_closed(VFile *f){
    if (strcmp(f->name, "BRKFREE.SCR") || f->len > SAV_MAX) return;
    FILE *o = fopen(SAV, "wb"); if (!o) return;
    u32 h[2] = { SAV_MAGIC, f->len }; fwrite(h, 1, 8, o); fwrite(f->data, 1, f->len, o); fclose(o);
#ifdef STATISTIK
    { static u8 r[SAV_MAX + 8]; FILE *i = fopen(SAV, "rb"); size_t n = i ? fread(r, 1, 8 + f->len, i) : 0; if (i) fclose(i); printf("GESPEICHERT %u, zurueckgelesen %u, gleich %d\n", (unsigned)f->len, (unsigned)n, n == 8 + f->len && !memcmp(r, h, 8) && !memcmp(r + 8, f->data, f->len)); }
#endif
}
static int load(const char *n){
    FILE *f = fopen(n, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long l = ftell(f); fseek(f, 0, SEEK_SET);
    if (l <= 0 || l > 8 << 20) { fclose(f); return 0; }
    u8 *b = malloc(l); if (!b) { fclose(f); return 0; }
    long g = 0; while (g < l) { size_t k = fread(b + g, 1, l - g, f); if (!k) break; g += k; }
    fclose(f); if (g != l) { free(b); return 0; }
    return vfs_add(n, b, l) != 0;
}
static void load_scores(void){
    FILE *f = fopen(SAV, "rb"); if (!f) return; u32 h[2];
    if (fread(h, 1, 8, f) == 8 && h[0] == SAV_MAGIC && h[1] <= SAV_MAX) { u8 *b = malloc(SAV_MAX); if (b && fread(b, 1, h[1], f) == h[1]) { VFile *v = vfs_add("BRKFREE.SCR", b, h[1]); if (v) v->cap = SAV_MAX; } }
    fclose(f);
}

/* --- Bild --- */
static void palette(void){ if (dac_dirty) { dac_dirty = 0; of_video_palette_vga6(dac, 256); } }
static void kopieren(u32 *d, const u32 *q, u32 n){      /* 32 Byte je Durchlauf, spuerbar schneller als memcpy() */
    for (const u32 *e = q + n / 4; q < e; q += 8, d += 8) { u32 a = q[0], b = q[1], c = q[2], f = q[3], g = q[4], h = q[5], i = q[6], j = q[7]; d[0] = a; d[1] = b; d[2] = c; d[3] = f; d[4] = g; d[5] = h; d[6] = i; d[7] = j; } }
/* Gleichmaessiger Bildwechsel: Das Spiel beginnt jedes Bild mit dem Uhrtakt (54,925 ms), fertig wird es je nach Szene frueher oder spaeter. Bei
 * 60 Hz passt der Uhrtakt nicht in ganze Bildwechsel, ein Bild stuende mal drei, mal vier davon. 577 Zeilen ergeben 54,6 Hz, also genau drei.
 * Im Level wird ein fertiges Bild darum sofort kopiert, aber erst beim dritten Wechsel nach dem vorigen gezeigt. War VORRAT Bilder lang ein ganzer
 * Wechsel uebrig, wird einmal nur bis zum zweiten gewartet; das baut die Verzoegerung nach einer schweren Szene wieder ab. Ausgelassen wird
 * nichts: Kommt das naechste Bild vorher, wird dieses sofort gezeigt. Zaehlt das System keine Bildwechsel, gilt die Uhr und hoechstens HALTEN. */
#ifndef BILDZEILEN
#define BILDZEILEN 577                       /* 0 = Bildfrequenz dem System ueberlassen */
#endif
#ifndef VORRAT
#define VORRAT 40
#endif
#ifndef VORSPRUNG
#define VORSPRUNG 0                          /* so viele Bildwechsel bleiben dauerhaft uebrig: 1 = noch gleichmaessiger, dafuer im Mittel rund 5 ms spaeter */
#endif
#ifndef HALTEN
#define HALTEN 20000
#endif
static int offen; static u32 offen_ab, offen_bei, gezeigt, gezeigt_bei;
#ifdef BILDTEST                              /* der Simulator kennt keine Bildwechsel */
static u32 wechsel(void){ return plat_us() / 18313; }
#else
static u32 wechsel(void){ of_video_timing_t z = {0}; if (BILDZEILEN) of_video_get_timing(&z); return z.vblank_count; }
#endif
static void zeigen(u32 t){ of_video_flip(); offen = 0; gezeigt = t; gezeigt_bei = wechsel(); }
static void zeigen_wenn_dran(u32 t){ if (offen && ((offen_bei && (s32)(wechsel() - offen_bei) >= 0) || (s32)(t - offen_ab) >= 0)) zeigen(offen_bei ? t : offen_ab); }
static void present(int gross){
    if (offen) zeigen(plat_us());
    if (dac_dirty) gross = 0;                /* neue Farben gelten sofort, also auch das Bild dazu */
    palette();
    u8 *s = of_video_surface();
    if (vmode == 0x13) kopieren((u32 *)(void *)s, (const u32 *)(const void *)(ram + 0xA0000), 64000); else memset(s, 0, 64000);
    if (osk_an) { osk_malen(s); gross = 0; }
    if (!gross) { of_video_flip(); return; }
    u32 t = plat_us(), b = wechsel();
    if (b) {
        static int frueh; u32 n = 3; if (b - gezeigt_bei >= n) { frueh = 0; zeigen(t); return; }
        if (gezeigt_bei + n - b <= VORSPRUNG) frueh = 0; else if (++frueh >= VORRAT) { frueh = 0; n = 2; }
        offen = 1; offen_bei = gezeigt_bei + n; offen_ab = t + 60000; zeigen_wenn_dran(t); return; }
    s32 w = (s32)(gezeigt + 54725 - t); offen_bei = 0;
    if (w > 0) { offen = 1; offen_ab = t + (u32)(w < HALTEN ? w : HALTEN); } else zeigen(t);
}

/* --- Ton: rund 40 ms Vorrat --- */
static int ring;
static void sound(void){
    int used = ring - of_audio_free(), want = 2000 - used; static s16 m[512]; static u32 st[512];
    while (want >= 64) { int n = want > 512 ? 512 : want; hw_audio(m, n, 48000);
        for (int i = 0; i < n; i++) st[i] = (u16)m[i] * 0x10001u;
        of_audio_write((s16 *)(void *)st, n); want -= n; }
}

/* Einfarbiger Kasten x 60..259, y0..y1 auf dem Bild? So sehen Menue, Schwierigkeit und Eingabefelder aus. */
static int kasten(int y0, int y1){
    if (vmode != 0x13) return 0;
    const u8 *v = ram + 0xA0000; u8 c = v[(y1 - 1) * 320 + 60];
    for (int x = 60; x < 260; x++) if (v[y0 * 320 + x] != c || v[(y1 - 1) * 320 + x] != c) return 0;
    for (int y = y0; y <= y1; y++) if (v[y * 320 + 60] != c || v[y * 320 + 259] != c) return 0;
    int aussen = 0; for (int x = 60; x < 260; x += 8) aussen += (v[(y0 - 2) * 320 + x] == c) + (v[(y1 + 2) * 320 + x] == c);
    return aussen < 12;
}
static int feld_da(void){ return kasten(60, 89); }                      /* Warp, Name, Mausempfindlichkeit */
static int menue_da(void){ return kasten(8, 139) || kasten(28, 127); }  /* Hauptmenue, Schwierigkeit */

/* --- Knoepfe --- */
static const struct { u32 btn; int sc; } map[] = {
    { OF_BTN_UP, 0x148 }, { OF_BTN_DOWN, 0x150 }, { OF_BTN_LEFT, 0x14B }, { OF_BTN_RIGHT, 0x14D },
    { OF_BTN_A, 0x39 }, { OF_BTN_A, 0x1C },           /* Ball abschiessen ODER im Menue bestaetigen, s. keys() */
    { OF_BTN_B, 0x1D },                               /* Schuss */
    { OF_BTN_START, 0x01 }, { OF_BTN_X, 0x3B }, { OF_BTN_Y, 0x151 },   /* Menue, Hilfe, Hilfe blaettern */
    { OF_BTN_L1, 0x4A }, { OF_BTN_R1, 0x4E },         /* Bildausschnitt kleiner/groesser */
};
static void keys(void){
    static u32 old; static u32 held;
    of_input_state_t st; of_input_poll(); of_input_state(0, &st); u32 b = st.buttons, dn = b & ~old; old = b;
    static int war; static u32 zuletzt; u32 jetzt = plat_us();
    if (jetzt - zuletzt > 50000) { zuletzt = jetzt; int da = feld_da(); if (da != war) { war = da; osk_an = da; dn = 0; } }
    if (dn & OF_BTN_SELECT) osk_an ^= 1;
    if (osk_an) { osk_taste(dn); b = 0; }
    static u32 block; if (osk_an) block = ~0u; else block &= old;
    b &= ~block;
    static int menue; if ((dn | ~b) & OF_BTN_A) menue = menue_da();     /* waehrend A gehalten wird, bleibt die Wahl stehen */
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++) {
        int now = (b & map[i].btn) != 0, was = held >> i & 1;
        if (now && !was && map[i].btn == OF_BTN_A && (map[i].sc == 0x1C) != menue) continue;
        if (now != was) { hw_key(map[i].sc, now); held ^= 1u << i; }
    }
}

#ifdef LEVELTEST   /* Tastenfolge aus test.txt: <ms> <scancode hex> <1|0> je Zeile */
static void testtasten(void){
    static struct { u32 ms; int sc, an; } t[1200]; static int n = -1, i;
    if (n < 0) { n = 0; FILE *f = fopen("test.txt", "rb"); unsigned a, b, c; while (f && n < 1200 && fscanf(f, "%u %x %u", &a, &b, &c) == 3) { t[n].ms = a; t[n].sc = (int)b; t[n++].an = (int)c; } if (f) fclose(f); printf("TEST %d Tasten\n", n); }
    while (i < n && plat_us() / 1000 >= t[i].ms) { hw_key(t[i].sc, t[i].an); i++; }
}
#endif

/* --- Strom sparen: Wartet das Spiel nur, schlaeft der Prozessor (wfi), bis ihn der Zeitgeber nach einer Millisekunde weckt. Der Zeitgeber laeuft nur
   waehrenddessen. Von der Karte wird im Spiel nie nebenher gelesen; waere das so, duerfte er nicht zwischendurch angehalten werden, s. docs/ENTWICKLUNG.md --- */
static u32 schlaf_us;
static void wecker(void){}
static void schlafen(void){
    static int verschlafen; if (verschlafen > 2) return; u32 t = plat_us();
#ifdef LEVELTEST                            /* der Simulator kann nicht schlafen: gleich lang warten */
    while (plat_us() - t < 1010) {}
#else
    of_timer_set_callback(wecker, 1000); __asm__ volatile("wfi" ::: "memory"); of_timer_stop();
#endif
    t = plat_us() - t; schlaf_us += t; if (t > 3000) verschlafen++; }      /* kaeme das Wecken zu spaet: kuenftig wieder wach warten */
static u32 fnv(u32 a, u32 e){ u32 h = 2166136261u; for (; a < e; a++) h = (h ^ ram[a]) * 16777619u; return h; }
/* Steht das Spiel in der Schleife, in der es nach jedem Bild auf den naechsten Uhrtakt wartet, und ist der noch nicht da? */
static int wartet_auf_takt(void){
    static u32 warte_wo;
    u32 l = cpu.sb[CS] + cpu.ip; if (l != warte_wo) { if (warte_wo || l >= 0x9F000 || ram[l] != 0x8B || ram[l + 1] != 0x16 || fnv(l, l + 25) != 0xA0DFD4C8u) return 0; warte_wo = l; }
    u32 t = cpu.sb[DS] + 0x5AED, b = cpu.sb[SS] + rBP - 0x18; return (rd16(t) | rd16(t + 2) << 16) - (rd16(b) | rd16(b + 2) << 16) > 0x80000000u; }
/* Im Level wartet das Spiel auf den Uhrtakt; in Menues fragt es pausenlos die Tastatur ab (im Level hoechstens einmal je Bild), ohne etwas zu zeichnen */
static int ruht(void){
    static u32 leer, bild, runden; u32 l = tasten_leer - leer; leer = tasten_leer; if (wartet_auf_takt()) { runden = 0; return 2; }
    if (l >= 4 && bild == bild_n) runden++; else runden = 0; bild = bild_n; return runden > 3; }

/* Befehle bis zum naechsten Blick auf Uhr und Geraete: laenger nur, wenn bis dahin keine Unterbrechung faellig wird (gerechnet mit 12 Befehlen je us, im Level sind es rund 16) */
static s32 scheibe(void){ u32 f = hw_frei_us(); return f >= SCHRITT_MAX / 12 ? SCHRITT_MAX : f > SCHRITT / 12 ? (s32)f * 12 : SCHRITT; }

int main(void){
    of_audio_init();
    if (!load("brkfree.exe") || !load("brkfree.mlb")) {
        printf("\033[2J\033[H\n  Game files not found.\n\n  This core contains no game data. Copy these two files\n  from your own copy of BreakFree 1.0 (DOS, 1995) to\n\n"
               "    /Assets/breakfree/common/brkfree.exe\n    /Assets/breakfree/common/brkfree.mlb\n\n  and start the core again.\n"); fflush(stdout); halt();
    }
    load_scores();
    of_video_mode_t m = { .width = 320, .height = 200, .stride = 320, .color_mode = OF_VIDEO_MODE_8BIT };
    of_video_init(); of_video_set_mode(&m); of_video_set_display_mode(OF_DISPLAY_FRAMEBUFFER);
    if (BILDZEILEN) of_video_set_refresh_vtotal(BILDZEILEN);
    ring = of_audio_free();
    for (;;) {
        hw_init();
        jit_reset();
        int r = dos_boot("BRKFREE.EXE", ""); if (r) plat_fatal("brkfree.exe could not be loaded (%d). Version 1.0 is required.", r);
        u32 tp = plat_us(), ti = tp, tw = tp, tn = tp, tk = tp, tg = tp, tpal = tp, bn = bild_n, bb = bild_b; int neu = 0;
#ifdef STATISTIK
        u32 ts = tp, bilder = 0, alt = 0; u64 i0 = icount;
#endif
        while (!dos_exited) {
            static int ruhe; pc_step(ruhe == 2 ? 400 : scheibe()); ruhe = ruht(); if (ruhe == 2) jit_takt = plat_us();
            /* Menues fragen die Tasten nur ab, wenn sie an die Reihe kommen: gleich nach einem Tastendruck nichts vorarbeiten */
            /* PAUSE_AB: Ein einzelnes Stueck kann 7 ms dauern, und der Uhrtakt soll nicht darauf warten muessen */
            u32 frei = ruhe && !neu && (ruhe == 2 || plat_us() - hw_taste_us > 300000) ? hw_frei_us() : 0;
            if (ruhe && !(frei >= PAUSE_AB && jit_pause(frei >= PAUSE_AB + 1500 ? 1500 : frei - PAUSE_AB + 1)) && hw_frei_us() >= 1200) schlafen();
            u32 now = plat_us();
            if (now - ti >= 4000) { ti = now; keys(); sound();
#ifdef LEVELTEST
                testtasten();
#endif
            }
#ifdef STATISTIK   /* je Sekunde: PC-Befehle und geaenderte Bilder */
            static u32 th; if (now - th >= 16600) { th = now; u32 h = 0; for (int i = 0; i < 64000; i += 28) h = h * 31 + *(u32 *)(void *)(ram + 0xA0000 + i); if (h != alt) bilder++, alt = h; }
            if (now - ts >= 1000000) { printf("STAT %u ms: %u Befehle/s, %u Bilder/s, Bloecke %u, einzeln %u, geleert %u\n", (unsigned)(now / 1000), (unsigned)(icount - i0), (unsigned)bilder, (unsigned)jit_bloecke, (unsigned)jit_einzeln, (unsigned)jit_leer); ts = now; i0 = icount; bilder = 0;
#ifdef JIT_PRUEF
                printf("PRUEF %u Bloecke, %u Vergleiche, %u Abweichungen\n", (unsigned)pruef_b, (unsigned)pruef_n, (unsigned)pruef_f);
#endif
            }
#endif
            /* Kopiert wird, sobald das Spiel sein Bild fertig hat (1,5 ms kein Schreiben mehr), spaetestens 16,6 ms nach dem ersten;
               schreibt es laenger nicht blockweise (Menues, Vorspann) oder steht die Bildschirmtastatur, alle 16,6 ms. */
            zeigen_wenn_dran(now);
            if (bild_n != bn) { bn = bild_n; if (!neu) tk = now; if (!neu || now - tw >= 5000) tn = now; tw = now; neu = 1; if (bild_b - bb >= 20000) tg = now; }
            /* Im Level kommen Anzeigen (Zeit, Punkte) kurz vor dem naechsten Bild: Fuer sie allein lohnt keine ganze Kopie, sie warten hoechstens 60 ms darauf */
            int klein = neu && bild_b - bb < 20000 && now - tg < 150000 && now - tk < 60000;
            if (now - tp >= 16600 && !klein) {
                if (neu ? now - tw >= 1500 || now - tn >= 16600 : osk_an || now - tw >= 150000 || now - tp >= 90000) { int gross = neu && bild_b - bb >= 20000; tp = now; neu = 0; bb = bild_b; present(gross); }
                else if (dac_dirty && now - tpal >= 16600) { tpal = now; palette(); }
            }
#ifdef RUCKEL      /* je geaendertem Bild: Abstand, neue Bloecke, Cacheleerungen, laengste Scheibe */
            { static u32 alt, tb, b0, f0, k0, tmax; u32 e = plat_us(); if (e - now > tmax) tmax = e - now;
              static u32 tp2; if (now - tp2 >= 8000) { tp2 = now; u32 h = 0; for (int i = 0; i < 64000; i += 28) h = h * 31 + *(u32 *)(void *)(ram + 0xA0000 + i);
                if (h != alt) { alt = h; printf("RUCK %u ms: Abstand %u ms, Bloecke %u, Leerungen %u, kalt %u, voll %u, Code %u KB, aussen %u us\n", (unsigned)(now / 1000), (unsigned)((now - tb) / 1000), (unsigned)(jit_bloecke - b0), (unsigned)(jit_fence - f0), (unsigned)(jit_kalt - k0), (unsigned)jit_leer, (unsigned)jit_belegt(), (unsigned)tmax);
                  tb = now; b0 = jit_bloecke; f0 = jit_fence; k0 = jit_kalt; tmax = 0; } } }
#endif
        }
    }
}
