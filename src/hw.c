/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hw.c - Zeitgeber, Interruptverteiler, Tastatur, Maus, VGA-Register, Sound Blaster, Lautsprecher. */
#include "pc.h"
#include "jit.h"
#include <string.h>

u8 dac[768]; int dac_dirty = 1, vmode = 3; u32 crtc_start;
static u8 crtc[32], seqr[8], gfxr[16], attr[32]; static int crtc_i, seq_i, gfx_i, attr_i, attr_ff;
static int dac_w, dac_r;
static u32 last_us; static u64 pit_frac;

/* --- PIC --- */
static u32 isr; u32 irr, imr;
int irq_deliverable(void){
    u32 p = irr & ~imr; if (!p) return 0;
    p &= -p; return !isr || p < (isr & -isr);
}
static void raise_irq(int n){ irr |= 1u << n; }

/* --- PIT --- */
Pit pit[3]; static u32 zaehlen(void); static u32 backlog; static u8 port61;
static u32 reload_of(Pit *p){ return p->reload ? p->reload : 65536; }

/* --- Tastatur --- */
static u8 kq[64]; static u32 kq_h, kq_t; static u8 kb_data; static u32 kb_us;
u32 hw_taste_us;                             /* letzter Tastendruck */
void hw_key(int sc, int down){ hw_taste_us = plat_us();
    if (kq_h - kq_t > 60) return;
    if (sc & 0x100) kq[kq_h++ & 63] = 0xE0;
    kq[kq_h++ & 63] = (u8)((sc & 0x7f) | (down ? 0 : 0x80));
}

/* --- Maus --- */
static int m_present = 1, mx = 320, my = 100, mb, mdx, mdy, mminx = 0, mmaxx = 639, mminy = 0, mmaxy = 199, m_fx, m_fy;
static int m_pr[3], m_re[3], m_rx = 8, m_ry = 16;
static int clampi(int v, int a, int b){ return v < a ? a : v > b ? b : v; }
void hw_mouse(int dx, int dy, int b){
    mdx += dx; mdy += dy;
    m_fx += dx * 8; m_fy += dy * 8;
    mx = clampi(mx + m_fx / m_rx, mminx, mmaxx); m_fx %= m_rx;
    my = clampi(my + m_fy / m_ry, mminy, mmaxy); m_fy %= m_ry;
    for (int i = 0; i < 3; i++) { if ((b & ~mb) >> i & 1) m_pr[i]++; if ((mb & ~b) >> i & 1) m_re[i]++; }
    mb = b;
}
int mouse_int33(void){
    switch (rAX) {
    case 0x00: case 0x21: rAX = m_present ? 0xffff : 0; rBX = 2; mminx = mminy = 0; mmaxx = 639; mmaxy = 199; mx = 320; my = 100; mdx = mdy = 0; m_rx = 8; m_ry = 16; break;
    case 0x01: case 0x02: case 0x10: case 0x13: case 0x1A: case 0x1C: case 0x1D: break;
    case 0x03: rBX = (u16)mb; rCX = (u16)mx; rDX = (u16)my; break;
    case 0x04: mx = clampi((s16)rCX, mminx, mmaxx); my = clampi((s16)rDX, mminy, mmaxy); break;
    case 0x05: { int k = rBX & 1; rAX = (u16)mb; rBX = (u16)m_pr[k]; m_pr[k] = 0; rCX = (u16)mx; rDX = (u16)my; break; }
    case 0x06: { int k = rBX & 1; rAX = (u16)mb; rBX = (u16)m_re[k]; m_re[k] = 0; rCX = (u16)mx; rDX = (u16)my; break; }
    case 0x07: mminx = (s16)rCX; mmaxx = (s16)rDX; mx = clampi(mx, mminx, mmaxx); break;
    case 0x08: mminy = (s16)rCX; mmaxy = (s16)rDX; my = clampi(my, mminy, mmaxy); break;
    case 0x0B: rCX = (u16)mdx; rDX = (u16)mdy; mdx = mdy = 0; break;
    case 0x0F: if (rCX) m_rx = rCX; if (rDX) m_ry = rDX; break;
    default: return 0;
    }
    return 1;
}

/* --- DMA-Kanal 1 und Sound Blaster (DSP 2.01) --- */
static u32 dma_addr, dma_cnt, dma_page; static int dma_ff;
static u8 dsp_out[16]; static int dsp_on, dsp_rst, dsp_cmd = -1, dsp_need; static u8 dsp_arg[4]; static int dsp_na;
static u32 sb_rate = 11025, sb_blk; static int sb_spk = 1;
static struct { int on, autoi, irqdone; u32 len, rate, t0, dur; } sbp;
static u8 sb_buf[65536]; static u32 sb_len, sb_brate; static u32 sb_pos; static int sb_new; static int sb_dac = 128;
static void dsp_push(u8 v){ if (dsp_on < 16) dsp_out[dsp_on++] = v; }
static void sb_start(u32 len, int autoi){
    u32 a = dma_page << 16 | (dma_addr & 0xffff);
    if (len > sizeof sb_buf) len = sizeof sb_buf;
    if (a + len > sizeof ram) len = sizeof ram - a;
    memcpy(sb_buf, ram + a, len);
    sb_len = len; sb_brate = sb_rate; sb_pos = 0; sb_new = 1;
    sbp.on = 1; sbp.autoi = autoi; sbp.len = len; sbp.rate = sb_rate; sbp.t0 = plat_us();
    sbp.dur = (u32)((u64)len * 1000000u / sb_rate);
}
static void dsp_exec(int c){
    switch (c) {
    case 0x10: sb_dac = dsp_arg[0]; break;
    case 0x14: case 0x74: case 0x16: sb_start((dsp_arg[0] | dsp_arg[1] << 8) + 1, 0); break;
    case 0x1C: case 0x90: sb_start(sb_blk ? sb_blk : 2048, 1); break;
    case 0x91: sb_start(sb_blk, 0); break;
    case 0x40: sb_rate = 1000000u / (256 - dsp_arg[0]); break;
    case 0x48: sb_blk = (dsp_arg[0] | dsp_arg[1] << 8) + 1; break;
    case 0xD0: case 0xDA: sbp.on = 0; sb_len = 0; break;
    case 0xD1: sb_spk = 1; break;  case 0xD3: sb_spk = 0; break;
    case 0xD4: break;
    case 0xD8: dsp_push(sb_spk ? 0xff : 0); break;
    case 0xE0: dsp_push((u8)~dsp_arg[0]); break;
    case 0xE1: dsp_push(2); dsp_push(1); break;
    case 0xF2: raise_irq(7); break;
    default: plat_log("DSP-Befehl %02x unbekannt\n", c);
    }
}
static void dsp_write(u8 v){
    if (dsp_cmd < 0) {
        dsp_cmd = v; dsp_na = 0;
        dsp_need = v == 0x10 || v == 0x40 || v == 0xE0 ? 1 : v == 0x14 || v == 0x16 || v == 0x74 || v == 0x48 || v == 0x80 ? 2 : 0;
    } else dsp_arg[dsp_na++] = v;
    if (dsp_na >= dsp_need) { int c = dsp_cmd; dsp_cmd = -1; dsp_exec(c); }
}

/* --- Ports --- */
u32 io_in(u32 p, int w){
    if (w) return io_in(p, 0) | io_in(p + 1, 0) << 8;
    switch (p) {
    case 0x20: return irr;  case 0x21: return imr;
    case 0x40: case 0x41: case 0x42: { Pit *t = &pit[p & 3]; u32 v;
        if (!t->latched) { zaehlen(); v = t->mode == 3 ? (t->cnt & ~1u) : t->cnt; } else v = t->latch;
        if (t->rw == 1) { t->latched = 0; return v & 0xff; }
        if (t->rw == 2) { t->latched = 0; return v >> 8 & 0xff; }
        t->hi ^= 1; if (t->hi) return v & 0xff; t->latched = 0; return v >> 8 & 0xff; }
    case 0x60: return kb_data;
    case 0x61: return (port61 & 0x0f) | ((plat_us() / 15) & 1) << 4;
    case 0x64: return 0x14;
    case 0x02: { u32 v = dma_addr; dma_ff ^= 1; return dma_ff ? v & 0xff : v >> 8 & 0xff; }
    case 0x03: { u32 v = sbp.on ? dma_cnt : 0xffff; dma_ff ^= 1; return dma_ff ? v & 0xff : v >> 8 & 0xff; }
    case 0x08: return sbp.on ? 0 : 2;
    case 0x22A: if (dsp_on) { u8 v = dsp_out[0]; memmove(dsp_out, dsp_out + 1, --dsp_on); return v; } return 0xAA;
    case 0x22C: return 0x7f;
    case 0x22E: return dsp_on ? 0xff : 0x7f;
    case 0x3C1: return attr[attr_i & 31];
    case 0x3C4: return seq_i;  case 0x3C5: return seqr[seq_i & 7];
    case 0x3C6: return 0xff;
    case 0x3C7: return 0; case 0x3C8: return dac_w / 3;
    case 0x3C9: { u8 v = dac[dac_r]; dac_r = (dac_r + 1) % 768; return v; }
    case 0x3CC: return 0x63;
    case 0x3CE: return gfx_i; case 0x3CF: return gfxr[gfx_i & 15];
    case 0x3D4: return crtc_i; case 0x3D5: return crtc[crtc_i & 31];
    case 0x3BA: return 0xff;
    case 0x3DA: { attr_ff = 0; u32 t = plat_us() % 14286;             /* 70 Hz: 449 Zeilen, 400 sichtbar */
        if (t >= 13110 && t < 13175) return 9;
        if (t >= 12726) return 1;
        return (t & 31) >= 26; }
    case 0x201: return 0xff;
    }
    { static u8 seen[1024/8]; if (p < 1024 && !(seen[p >> 3] >> (p & 7) & 1)) { seen[p >> 3] |= 1 << (p & 7); plat_log("in  %03x unbekannt (%04x:%04x)\n", p, cpu.s[CS], cpu.ip); } }
    return 0xff;
}
void io_out(u32 p, u32 v, int w){
    if (w) { io_out(p, v & 0xff, 0); io_out(p + 1, v >> 8 & 0xff, 0); return; }
    v &= 0xff;
    switch (p) {
    case 0x20: if (v == 0x20) isr &= isr - 1; else if ((v & 0xf8) == 0x60) isr &= ~(1u << (v & 7)); return;
    case 0x21: imr = v; return;
    case 0xA0: case 0xA1: return;
    case 0x43: { if (v >> 6 == 3) return; Pit *t = &pit[v >> 6];
        if (!(v >> 4 & 3)) { zaehlen(); t->latch = t->mode == 3 ? (t->cnt & ~1u) : t->cnt; t->latched = 1; t->hi = 0; return; }
        t->rw = v >> 4 & 3; t->mode = v >> 1 & 3; t->hi = 0; t->latched = 0; return; }
    case 0x40: case 0x41: case 0x42: { Pit *t = &pit[p & 3];
        if (t->rw == 1) t->reload = v; else if (t->rw == 2) t->reload = v << 8;
        else { t->hi ^= 1; if (t->hi) { t->reload = (t->reload & 0xff00) | v; return; } t->reload = (t->reload & 0xff) | v << 8; }
        zaehlen(); t->cnt = reload_of(t); return; }
    case 0x61: port61 = (u8)v; return;
    case 0x02: dma_ff ^= 1; dma_addr = dma_ff ? (dma_addr & 0xff00) | v : (dma_addr & 0xff) | v << 8; return;
    case 0x03: dma_ff ^= 1; dma_cnt = dma_ff ? (dma_cnt & 0xff00) | v : (dma_cnt & 0xff) | v << 8; return;
    case 0x08: case 0x09: case 0x0A: case 0x0B: return;
    case 0x0C: dma_ff = 0; return;
    case 0x83: dma_page = v & 15; return;
    case 0x226: if (v & 1) dsp_rst = 1; else if (dsp_rst) { dsp_rst = 0; dsp_on = 0; dsp_push(0xAA); dsp_cmd = -1; sbp.on = 0; sb_len = 0; } return;
    case 0x22C: dsp_write((u8)v); return;
    case 0x3C0: if (!attr_ff) attr_i = v & 31; else attr[attr_i] = (u8)v; attr_ff ^= 1; return;
    case 0x3C2: return;
    case 0x3C4: seq_i = v & 7; return;
    case 0x3C5: if (seq_i == 4 && !(v & 8) && vmode == 0x13) plat_log("Planarer Modus (Mode X) eingeschaltet!\n"); seqr[seq_i] = (u8)v; return;
    case 0x3C6: return;
    case 0x3C7: dac_r = v * 3; return;
    case 0x3C8: dac_w = v * 3; return;
    case 0x3C9: dac[dac_w] = v & 63; dac_w = (dac_w + 1) % 768; dac_dirty = 1; return;
    case 0x3CE: gfx_i = v & 15; return; case 0x3CF: gfxr[gfx_i] = (u8)v; return;
    case 0x3D4: crtc_i = v & 31; return;
    case 0x3D5: crtc[crtc_i] = (u8)v; crtc_start = crtc[12] << 8 | crtc[13]; return;
    case 0x388: case 0x389: case 0x201: case 0x80: case 0x224: case 0x225: return;
    }
    { static u8 seen[1024/8]; if (p < 1024 && !(seen[p >> 3] >> (p & 7) & 1)) { seen[p >> 3] |= 1 << (p & 7); plat_log("out %03x,%02x unbekannt (%04x:%04x)\n", p, v, cpu.s[CS], cpu.ip); } }
}

static void set_default_dac(void){
    static const u8 g[16] = {0,5,8,11,14,17,20,24,28,32,36,40,45,50,56,63};
    for (int i = 0; i < 256; i++) for (int k = 0; k < 3; k++) {
        int v = 0;
        if (i < 16) { int bit = 2 - k; v = (i >> bit & 1) * 42 + (i & 8 ? 21 : 0); if (i == 6 && k == 1) v = 21; }
        else if (i < 32) v = g[i - 16];
        dac[i*3+k] = (u8)v;
    }
    dac_dirty = 1;
}
void bios_setmode(int m){
    vmode = m & 0x7f; if (!(m & 0x80)) memset(ram + 0xA0000, 0, 0x20000);
    ram[0x449] = (u8)vmode; wr16(0x44A, vmode == 0x13 ? 40 : 80);
    memset(crtc, 0, sizeof crtc); crtc_start = 0; seqr[2] = 15; seqr[4] = 14; gfxr[8] = 0xff; set_default_dac();
    plat_log("Bildmodus %02x\n", vmode);
}

static u32 zaehlen(void){                    /* Zaehler auf den Stand der Uhr bringen */
    u32 now = plat_us(), du = now - last_us; last_us = now;
    u32 t; if (du < 3400) { u32 f = (u32)pit_frac + du * 1251142u; t = f >> 20; pit_frac = f & 0xfffff; }      /* passt in 32 Bit */
    else { pit_frac += (u64)du * 1251142u; t = (u32)(pit_frac >> 20); pit_frac &= 0xfffff; }
    for (int i = 0; i < 3; i += 2) {
        Pit *p = &pit[i]; u32 rl = reload_of(p);
        if (t < p->cnt) p->cnt -= t;
        else { u32 over = t - p->cnt, k = 1 + over / rl; p->cnt = rl - over % rl; if (!i) { backlog += k; if (backlog > 3) backlog = 3; } }
    }
    return now;
}
void hw_poll(void){
    u32 now = zaehlen();
    if (backlog && !((irr | isr) & 1)) { backlog--; raise_irq(0); }
    if (kq_h != kq_t && !((irr | isr) & 2) && now - kb_us > 2000) { kb_data = kq[kq_t++ & 63]; kb_us = now; raise_irq(1); }
    if (sbp.on && now - sbp.t0 >= sbp.dur) { sbp.on = 0; raise_irq(7); if (sbp.autoi) sb_start(sbp.len, 1); }
}

u32 hw_frei_us(void){
    if (!cpu.iff || (irr & ~imr) || isr || backlog || kq_h != kq_t) return 0; u32 now = plat_us(), weg = now - last_us, f = pit[0].cnt * 53u / 64; f = f > weg ? f - weg : 0;
    if (sbp.on) { u32 d = now - sbp.t0; d = d < sbp.dur ? sbp.dur - d : 0; if (d < f) f = d; } return f; }

#ifdef JIT_PRUEF      /* der Vergleich fuehrt jeden Block zweimal aus: Zeitgeber, Tastatur und Unterbrechungen dazwischen zuruecksetzen */
void hw_stand(int zurueck){
    static struct { Pit pit[3]; u32 backlog, last_us, irr, isr, kb_us; u64 frac; int kq_t; u8 kb; } m;
    if (!zurueck) { memcpy(m.pit, pit, sizeof pit); m.backlog = backlog; m.last_us = last_us; m.irr = irr; m.isr = isr; m.kb_us = kb_us; m.frac = pit_frac; m.kq_t = (int)kq_t; m.kb = (u8)kb_data; }
    else { memcpy(pit, m.pit, sizeof pit); backlog = m.backlog; last_us = m.last_us; irr = m.irr; isr = m.isr; kb_us = m.kb_us; pit_frac = m.frac; kq_t = m.kq_t; kb_data = m.kb; }
}
#endif

void pc_step(s32 n){
    hw_poll();
    if (cpu.iff && irq_deliverable()) {
        u32 p = irr & ~imr; p &= -p; irr &= ~p; isr |= p; cpu.halted = 0; cpu_int(8 + __builtin_ctz(p));
    }
    if (cpu.halted) { icount += n; return; }
#if defined __riscv && !defined OHNE_JIT
    jit_run(n);
#else
    cpu_run(n);
#endif
}

/* Mono-Mischung: SB-Block + Rechteck des PC-Lautsprechers */
void hw_audio(s16 *out, int n, int rate){
    static u32 frac, sph; static s32 last;
    u32 step = sb_len ? (u32)(((u64)sb_brate << 16) / rate) : 0;
    int spk = (port61 & 3) == 3 && reload_of(&pit[2]) > 60;
    u32 spstep = spk ? (u32)(((u64)1193182 << 16) / reload_of(&pit[2]) * 65536 / rate) : 0;
    if (sb_new) { sb_new = 0; frac = 0; }
    if (!spk && sb_pos >= sb_len && last >= -1 && last <= 1) { last = 0; memset(out, 0, (size_t)n * 2); return; }     /* Stille */
    for (int i = 0; i < n; i++) {
        s32 v = 0;
        if (sb_pos < sb_len) { v = ((s32)sb_buf[sb_pos] - 128) * 160; frac += step; sb_pos += frac >> 16; frac &= 0xffff; if (!sb_spk) v = 0; }
        last += (v - last) * 3 / 4;
        v = last;
        if (spk) { sph += spstep; v += sph & 0x80000000u ? 3000 : -3000; }
        out[i] = (s16)v;
    }
}

void hw_init(void){
    memset(pit, 0, sizeof pit); for (int i = 0; i < 3; i++) { pit[i].cnt = 65536; pit[i].rw = 3; pit[i].mode = 3; }
    last_us = plat_us(); set_default_dac(); irr = isr = 0; imr = 0;
}
