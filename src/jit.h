/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef JIT_H
#define JIT_H
void jit_run(s32 n);
void jit_reset(void);
u32 jit_belegt(void);                   /* KB */
extern u32 jit_flott, jit_zeiger, jit_bloecke, jit_einzeln, jit_leer, jit_fence, jit_kalt, pruef_n, pruef_f, pruef_b, pruef_us;
#endif
