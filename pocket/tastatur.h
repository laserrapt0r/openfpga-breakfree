/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bildschirmtastatur fuer Levelnamen (Warp) und Bestenliste. Eigene 3x5-Schrift, doppelt gross. */
#include <string.h>
static int osk_an, osk_p;
static const char *const osk_bild[40] = {
 "757755","657656","744447","655556","746447","746444","745557","557555","722227","111157","556655","444447","577555","577775","755557","757444","755771","757655","747117","722222","555557","555552","555775","552255","557222","712447",
 "755557","262227","717447","717117","557111","747117","747557","711222","757557","757117","000000","222202","007000","220000" };
static const u16 osk_sc[40] = { 0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C,
 0x0B,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x39,0x202,0x0C,0x28 };
static void osk_tipp(int sc){ int sh = sc & 0x200; sc &= 0xff; if (sh) hw_key(0x2A, 1); hw_key(sc, 1); hw_key(sc, 0); if (sh) hw_key(0x2A, 0); }
static void osk_taste(u32 dn){
    if (dn & OF_BTN_LEFT) osk_p = (osk_p / 10) * 10 + (osk_p + 9) % 10;
    if (dn & OF_BTN_RIGHT) osk_p = (osk_p / 10) * 10 + (osk_p + 1) % 10;
    if (dn & OF_BTN_UP) osk_p = (osk_p + 30) % 40;
    if (dn & OF_BTN_DOWN) osk_p = (osk_p + 10) % 40;
    if (dn & OF_BTN_A) osk_tipp(osk_sc[osk_p]);
    if (dn & OF_BTN_B) osk_tipp(0x0E);
    if (dn & OF_BTN_START) { osk_tipp(0x1C); osk_an = 0; }
}
static int osk_farbe(int hell){ int best = 0, bw = hell ? -1 : 999; for (int i = 0; i < 256; i++) { int s = dac[i*3] + dac[i*3+1] + dac[i*3+2]; if (hell ? s > bw : s < bw) { bw = s; best = i; } } return best; }
static void osk_malen(u8 *s){
    int hi = osk_farbe(1), lo = osk_farbe(0), x0 = 80, y0 = 142;
    for (int y = y0; y < 200; y++) memset(s + y * 320 + x0, lo, 160);
    for (int i = 0; i < 40; i++) { int x = x0 + (i % 10) * 16, y = y0 + 1 + (i / 10) * 14, inv = i == osk_p;
        if (inv) for (int k = 0; k < 14; k++) memset(s + (y + k) * 320 + x, hi, 16);
        for (int r = 0; r < 6; r++) for (int c = 0; c < 3; c++) if ((osk_bild[i][r] - '0') >> (2 - c) & 1)
            for (int a = 0; a < 2; a++) for (int b = 0; b < 2; b++) s[(y + 1 + r * 2 + a) * 320 + x + 5 + c * 2 + b] = inv ? lo : hi; }
}
