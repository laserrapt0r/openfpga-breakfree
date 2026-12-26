/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef JIT_H
#define JIT_H
void jit_run(s32 n);
int jit_pause(u32 us);                    /* das Spiel wartet: hoechstens etwa us lang vorarbeiten; 1 = es gab etwas */
void jit_reset(void);
void jit_ziel(u32 cs, u32 ip);            /* dorthin zeigt das Programm: in einer Pause vorab uebersetzen */
u32 jit_belegt(void);                   /* KB */
extern u32 jit_takt;                      /* wann das Spiel zuletzt auf den Uhrtakt gewartet hat (us) */
extern u32 jit_flott, jit_zeiger, jit_bloecke, jit_einzeln, jit_leer, jit_fence, jit_kalt, pruef_n, pruef_f, pruef_b, pruef_us;
#endif
