/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pc.h - kleiner Real-Mode-PC (80186/286-Befehlssatz, VGA, PIT, PIC, SB, DOS). */
#ifndef PC_H
#define PC_H
#include <stdint.h>
#include <stddef.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32;

enum { AX, CX, DX, BX, SP, BP, SI, DI };
enum { ES, CS, SS, DS };

typedef struct {
    union { u16 w[10]; u8 b[20]; } r;   /* w[8] bleibt 0 (Adressrechnung) */
    u32 sb[4];                          /* Segmentbasen (linear) */
    u16 s[4];
    u32 ip;
    s32 zsp;                            /* letztes Ergebnis, vorzeichenerweitert: ZF, SF, PF */
    u32 cf;                             /* 0/1 */
    u32 of;                             /* Bit 15 */
    u32 af;                             /* Bit 4 */
    union { u32 it; struct { u32 it_:8, tf:1, iff:1; }; };      /* TF und IF gleich an ihrer Stelle im Flagregister */
    u32 df;
    s32 left;                           /* Restbefehle der laufenden Scheibe */
    u32 halted;
    u32 rk[256];                        /* Uebersetzer: Rueckkehrstellen zu SP, s. ruf() in jit.c */
} Cpu;

extern Cpu cpu;
extern u8 ram[0x110000];
extern u64 icount;                      /* Befehle bis zum Beginn der Scheibe */
extern s32 slice_len;
typedef struct { u32 reload, cnt; int mode, rw, hi, latched; u32 latch; } Pit;      /* Zeitgeber; der Uebersetzer liest den festgehaltenen Stand selbst */
extern Pit pit[3];
extern u32 irr, imr;                    /* Interruptcontroller: angemeldet, gesperrt */
extern u32 bild_n, bild_b;              /* zaehlt Zeichenkettenbefehle, die in den Bildspeicher schreiben, und ihre Byte */

#define rAX cpu.r.w[AX]
#define rBX cpu.r.w[BX]
#define rCX cpu.r.w[CX]
#define rDX cpu.r.w[DX]
#define rSP cpu.r.w[SP]
#define rSI cpu.r.w[SI]
#define rDI cpu.r.w[DI]
#define rBP cpu.r.w[BP]
#define rAL cpu.r.b[0]
#define rAH cpu.r.b[1]
#define rCL cpu.r.b[2]
#define rCH cpu.r.b[3]
#define rDL cpu.r.b[4]
#define rDH cpu.r.b[5]
#define rBL cpu.r.b[6]
#define rBH cpu.r.b[7]

static inline u32 rd16(u32 a){ return ram[a] | (u32)ram[a+1] << 8; }
static inline void wr16(u32 a, u32 v){ ram[a] = (u8)v; ram[a+1] = (u8)(v >> 8); }
void set_seg(int i, u32 v);
u32  get_flags(void);
void set_flags(u32 f);
void cpu_int(int n);
void cpu_run(s32 n);
u32  rep_op(u32 a);                     /* REP MOVS/STOS: Befehl | (Segment + 1) << 8; Rueckgabe: zusaetzlich angerechnete Befehle */

/* hw.c */
void hw_init(void);
void hw_poll(void);                     /* Zeitgeber/SB nachfuehren, IRQs ausliefern */
u32  io_in(u32 port, int w);
void io_out(u32 port, u32 v, int w);
void hw_key(int scancode, int down);    /* Set-1-Scancode, 0x100 = E0-Vorsatz */
extern u32 hw_taste_us;
void hw_mouse(int dx, int dy, int buttons);
void hw_audio(s16 *out, int n, int rate); /* mono */
void pc_step(s32 insns);
extern u8 dac[768]; extern int dac_dirty; extern int vmode;
extern u32 crtc_start;
void bios_setmode(int m);
int  mouse_int33(void);
int  bios_key(int remove);              /* -1 = leer */
int  irq_deliverable(void);
u32  hw_frei_us(void);                  /* so lange kommt sicher keine Unterbrechung; 0 = es steht schon etwas an */
extern u32 tasten_leer;

/* dos.c */
int  dos_boot(const char *exe, const char *tail);   /* 0 = ok */
void native_call(int n);                /* 0F FF nn */
extern int dos_exited, dos_exitcode;

/* vfs.c: alle Dateien liegen im RAM */
typedef struct { char name[13]; u8 *data; u32 len, cap; int used, dirty; } VFile;
extern VFile vfiles[16];
VFile *vfs_find(const char *name);
VFile *vfs_add(const char *name, u8 *data, u32 len);
void plat_file_closed(VFile *f);        /* nach dem Schliessen einer veraenderten Datei */

/* Plattform */
u32  plat_us(void);                     /* Mikrosekunden, laeuft ueber */
void plat_log(const char *fmt, ...);
void plat_fatal(const char *fmt, ...);
#endif
