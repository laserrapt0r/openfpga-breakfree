/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pruefbau (-DKURZ_PRUEF): jede verkuerzte Kette unabhaengig zuruecklesen und mit der langen Fassung vergleichen: Befehle, Sprungziele, Datenwoerter, Tabellen */
static u32 kp_alt[ORD_MAX + 1], kp_offen[ZIELE], kp_tbl[KETTE + 1], kp_c, kp_n, kp_bef, kp_kurz, kp_feh, kp_halb, kp_ganz;
static void kp_fehler(const char *was, u32 wo, u32 a, u32 b){ if (kp_feh++ < 40) printf("KURZFEHLER %s bei %x: %x statt %x\n", was, (unsigned)wo, (unsigned)b, (unsigned)a); }
#define KB(v, b, z) (((v) >> (b) & 1) << (z))
static u32 kp_lang(u32 c){                   /* 16 Bit -> gleichwertiger 32-Bit-Befehl nach dem RISC-V-Handbuch; 0 = unerwartet */
    u32 q = c & 3, f = c >> 13, d = c >> 7 & 31, b = c >> 2 & 31, d8 = 8 + (c >> 7 & 7), b8 = 8 + (c >> 2 & 7); s32 im = (s32)((c >> 12 & 1 ? 0xFFFFFFE0u : 0) | b);
    if (q == 0 && (f == 2 || f == 6)) { u32 o = KB(c, 5, 6) | KB(c, 12, 5) | KB(c, 11, 4) | KB(c, 10, 3) | KB(c, 6, 2); return f == 2 ? o << 20 | d8 << 15 | 2u << 12 | b8 << 7 | 0x03 : o >> 5 << 25 | b8 << 20 | d8 << 15 | 2u << 12 | (o & 31) << 7 | 0x23; }
    if (q == 1 && f == 0) return d || !(c & 0x107C) ? (u32)im << 20 | d << 15 | d << 7 | 0x13 : 0;
    if (q == 1 && f == 2) return d ? (u32)im << 20 | d << 7 | 0x13 : 0;
    if (q == 1 && f == 3) return d && d != 2 && im ? (u32)im << 12 | d << 7 | 0x37 : 0;
    if (q == 1 && f == 4) { u32 g = c >> 10 & 3;
        if (g < 2) return !(c >> 12 & 1) && b ? g << 30 | b << 20 | d8 << 15 | 5u << 12 | d8 << 7 | 0x13 : 0;
        if (g == 2) return (u32)im << 20 | d8 << 15 | 7u << 12 | d8 << 7 | 0x13;
        static const u32 k[4] = {32u << 25, 4u << 12, 6u << 12, 7u << 12}; return c >> 12 & 1 ? 0 : k[c >> 5 & 3] | b8 << 20 | d8 << 15 | d8 << 7 | 0x33; }
    if (q == 1 && f == 5) { u32 o = (c >> 12 & 1 ? 0xFFFFF800u : 0) | KB(c, 11, 4) | KB(c, 10, 9) | KB(c, 9, 8) | KB(c, 8, 10) | KB(c, 7, 6) | KB(c, 6, 7) | KB(c, 5, 3) | KB(c, 4, 2) | KB(c, 3, 1) | KB(c, 2, 5); return jenc(0, (s32)o); }
    if (q == 1 && f >= 6) { u32 o = (c >> 12 & 1 ? 0xFFFFFF00u : 0) | KB(c, 11, 4) | KB(c, 10, 3) | KB(c, 6, 7) | KB(c, 5, 6) | KB(c, 4, 2) | KB(c, 3, 1) | KB(c, 2, 5); return benc((int)(f & 1), (int)d8, 0, (s32)o); }
    if (q == 2 && f == 0) return d && b && !(c >> 12 & 1) ? b << 20 | d << 15 | 1u << 12 | d << 7 | 0x13 : 0;
    if (q == 2 && f == 4 && !(c >> 12 & 1)) return !d ? 0 : b ? b << 20 | d << 7 | 0x33 : d << 15 | 0x67;
    if (q == 2 && f == 4) return d && b ? b << 20 | d << 15 | d << 7 | 0x33 : 0;
    return 0; }
static u32 kp_form(u32 i){                   /* verschiedene Schreibweisen desselben Befehls angleichen */
    u32 op = i & 127, d = i >> 7 & 31, f = i >> 12 & 7, a = i >> 15 & 31, b = i >> 20 & 31;
    if (op == 0x33 && !(i >> 25) && (f == 0 || f == 4 || f >= 6)) { if (a > b) { u32 h = a; a = b; b = h; } if (!f && !a) return b << 15 | d << 7 | 0x13; return b << 20 | a << 15 | f << 12 | d << 7 | 0x33; } return i; }
static void kp_vorher(const u32 *start, int n, u32 offen0, const u32 *c){
    memcpy(kp_alt, start, (size_t)n * 4); kp_c = (u32)(uintptr_t)c; for (u32 k = offen0; k < noffen; k++) kp_offen[k] = offen[k].p; for (int k = 0; k < n_kette; k++) kp_tbl[k] = TB[glied[k].lin]; }
static void kp_nachher(const u32 *start, int n, u32 offen0, const u32 *c){
    const u16 *z = (const u16 *)start; static u16 lage[ORD_MAX + 1]; static u8 daten[ORD_MAX + 3]; u32 pos = 0, sa = (u32)(uintptr_t)start, se = sa + (u32)n * 4; memset(daten, 0, (size_t)n + 3);
    /* erster Durchgang: Laengen allein aus dem neuen Code; Datenwoerter sind an ihrer Umgebung zu erkennen */
    for (int k = 0; k < n_fest; k++) { int j = (int)(ord_fest[k] - start); daten[j - 2] = 2; daten[j - 1] = 1; }
    for (int i = 0; i < n; i++) { u32 v = kp_alt[i]; lage[i] = (u16)pos; if (!daten[i] && (v & 0xfff) == (0x6F | t0 << 7)) { u32 za = sa + (u32)i * 4 + (u32)sprungweite(v); if (za == (u32)(uintptr_t)st_patch || za == (u32)(uintptr_t)st_nopatch) daten[i + 1] = 1; if (za == (u32)(uintptr_t)st_patch_ruf) { daten[i + 1] = 1; daten[i + 2] = 2; } }
        pos += daten[i] || (z[pos] & 3) == 3 ? 2 : 1; } lage[n] = (u16)pos;
#define KP_NEU(a) ((a) >= sa && (a) <= se ? (u32)(uintptr_t)(z + lage[((a) - sa) / 4]) : (a))
    for (int i = 0; i < n; i++) { u32 alt = kp_alt[i], p = lage[i], hier = (u32)(uintptr_t)(z + p), neu, op = alt & 127;
        if (daten[i]) { neu = z[p] | (u32)z[p + 1] << 16; if (hier & 3) kp_fehler("Daten krumm", hier, 0, hier); if (neu != (daten[i] == 2 ? KP_NEU(alt & ~3u) | (alt & 3) : alt) && !(daten[i] == 1 && !((neu ^ alt) & 0xffff) && !((neu ^ alt) >> 31) && !(alt >> 16 & 0x7fff) && (*(const u32 *)(uintptr_t)(hier - (neu >> 16 & 0x7fff) * 2 - 4) & 127) == 0x63)) kp_fehler("Daten", hier, alt, neu); continue; }
        if ((z[p] & 3) == 3) neu = z[p] | (u32)z[p + 1] << 16; else { neu = kp_lang(z[p]); kp_kurz++; if (!neu) { kp_fehler("Form", hier, alt, z[p]); continue; } } kp_bef++;
        if (op == 0x63 || op == 0x6F) { u32 za = sa + (u32)i * 4 + (u32)sprungweite(alt), zn = hier + (u32)sprungweite(neu), soll = KP_NEU(za), m = op == 0x63 ? 0x01FFF07Fu : 0xFFFu;
            if ((alt & m) != (neu & m)) kp_fehler("Sprung", hier, alt, neu); if (soll != zn) kp_fehler("Ziel", hier, soll, zn); if (zn & (op == 0x6F && start + i >= lw_a && start + i < lw_e ? 1 : 3)) kp_fehler("krummes Ziel", hier, 0, zn);
            if (op == 0x6F && (alt >> 7 & 31) == t0 && (hier & 3 || (z[p] & 3) != 3)) kp_fehler("jal t0 krumm", hier, 0, hier); continue; }
        if (op == 0x17 && (hier & 3 || lage[i + 3] - p != RK_WEG / 2)) kp_fehler("Rueckkehrstelle", hier, RK_WEG / 2, lage[i + 3] - p);
        if (kp_form(alt) != kp_form(neu)) kp_fehler("Befehl", hier, alt, neu); }
    for (u32 k = offen0; k < noffen; k++) { u32 a = kp_offen[k], b = offen[k].p; if (b != (KP_NEU(a & ~1u) | (a & 1)) || b & 2 || (*(const u32 *)(uintptr_t)(b & ~1u) & 0xfff) != (0x6F | (a & 1 ? ra : t0) << 7)) kp_fehler("offener Sprung", b, a, b); }
    for (int k = 0; k < n_kette; k++) { u32 b = TB[glied[k].lin]; if (b != KP_NEU(kp_tbl[k])) kp_fehler("tbl", glied[k].lin, KP_NEU(kp_tbl[k]), b); if (b != (u32)(uintptr_t)st_plain && (b & 3 || ((const u32 *)(uintptr_t)b)[-1] != ccs)) kp_fehler("Einstieg", glied[k].lin, ccs, b); }
    if ((u32)(uintptr_t)c != KP_NEU(kp_c) || (u32)(uintptr_t)c & 3) kp_fehler("Rueckgabe", (u32)(uintptr_t)c, KP_NEU(kp_c), 0);
    if ((u32)(uintptr_t)cp != (u32)(uintptr_t)(z + pos) || (u32)(uintptr_t)cp & 3) kp_fehler("Ende", (u32)(uintptr_t)cp, k_neu[n], pos);
    kp_ganz += (u32)n * 2; kp_halb += pos;
    if (++kp_n % 1000 == 0) { printf("KURZ %u Ketten, %u Befehle, %u kurz, Laenge %u %%, %u Fehler, %u Leerungen\n", (unsigned)kp_n, (unsigned)kp_bef, (unsigned)kp_kurz, (unsigned)((u64)kp_halb * 100 / kp_ganz), (unsigned)kp_feh, (unsigned)jit_leer); fflush(stdout); }
}
