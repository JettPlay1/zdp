/* FAT12/16/32: read, write, long names (LFN), formatting. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "diskimg.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define ATTR_RO 0x01
#define ATTR_HIDDEN 0x02
#define ATTR_SYSTEM 0x04
#define ATTR_VOLID 0x08
#define ATTR_DIR 0x10
#define ATTR_ARCH 0x20
#define ATTR_LFN 0x0F
#define CASE_LOWER_BASE 0x08
#define CASE_LOWER_EXT 0x10
#define MAX_DIR_SLOTS 65536u
#define NAME_MAX_U8 1024

#define TRY(x) do { dimg_err e_ = (x); if (e_) return e_; } while (0)

static const char SHORT_BAD[] = "\"*+,./:;<=>?[\\]|";
static const char LONG_BAD[] = "\"*/:<>?\\|";

/* ---------------------------------------------------------------- floppy presets */
typedef struct { unsigned kb, total, spc, root, media, fatsz, spt, heads; } preset_t;
static const preset_t PRESETS[] = {
    {360, 720, 2, 112, 0xFD, 2, 9, 2},
    {720, 1440, 2, 112, 0xF9, 3, 9, 2},
    {1200, 2400, 1, 224, 0xF9, 7, 15, 2},
    {1440, 2880, 1, 224, 0xF0, 9, 18, 2},
    {2880, 5760, 2, 224, 0xF0, 9, 36, 2},
};
#define NPRESETS (sizeof PRESETS / sizeof PRESETS[0])

static const char BOOT_MSG[] = "This is not a bootable disk.  Please insert a bootable floppy and\r\n"
                               "press any key to try again ... \r\n";

/* ---------------------------------------------------------------- unicode */
static const uint16_t CP437_HI[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

static uint32_t uc(uint32_t c) {
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    if (c == 0xB5) return 0x39C;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if (c == 0x131) return 'I';
    if (c == 0x17F) return 'S';
    if (c >= 0x100 && c <= 0x137) return (c & 1) ? c - 1 : c;
    if (c >= 0x139 && c <= 0x148) return (c & 1) ? c : c - 1;
    if (c >= 0x14A && c <= 0x177) return (c & 1) ? c - 1 : c;
    if (c == 0x17A || c == 0x17C || c == 0x17E) return c - 1;
    if (c >= 0x3B1 && c <= 0x3C9) return c == 0x3C2 ? 0x3A3 : c - 32;
    if (c == 0x3AC) return 0x386;
    if (c >= 0x3AD && c <= 0x3AF) return c - 37;
    if (c == 0x3CC) return 0x38C;
    if (c == 0x3CD || c == 0x3CE) return c - 63;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    if ((c >= 0x460 && c <= 0x481) || (c >= 0x48A && c <= 0x4BF) || (c >= 0x4D0 && c <= 0x52F)) return (c & 1) ? c - 1 : c;
    return c;
}

static uint32_t lc(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 32;
    return c;
}

static uint32_t u8next(const char **pp) {
    const uint8_t *p = (const uint8_t *)*pp;
    uint32_t c = p[0];
    int n = 0;
    if (c < 0x80) { *pp += 1; return c; }
    if ((c & 0xE0) == 0xC0) { c &= 0x1F; n = 1; }
    else if ((c & 0xF0) == 0xE0) { c &= 0x0F; n = 2; }
    else if ((c & 0xF8) == 0xF0) { c &= 0x07; n = 3; }
    else { *pp += 1; return 0xFFFD; }
    for (int i = 1; i <= n; i++) {
        if ((p[i] & 0xC0) != 0x80) { *pp += i; return 0xFFFD; }
        c = (c << 6) | (p[i] & 0x3F);
    }
    *pp += n + 1;
    return c;
}

/* encode cp into dst (if cap allows); returns encoded length */
static size_t u8put(uint32_t c, char *dst, size_t pos, size_t cap) {
    char t[4];
    size_t n;
    if (c < 0x80) { t[0] = (char)c; n = 1; }
    else if (c < 0x800) { t[0] = (char)(0xC0 | c >> 6); t[1] = (char)(0x80 | (c & 0x3F)); n = 2; }
    else if (c < 0x10000) { t[0] = (char)(0xE0 | c >> 12); t[1] = (char)(0x80 | ((c >> 6) & 0x3F)); t[2] = (char)(0x80 | (c & 0x3F)); n = 3; }
    else { t[0] = (char)(0xF0 | c >> 18); t[1] = (char)(0x80 | ((c >> 12) & 0x3F)); t[2] = (char)(0x80 | ((c >> 6) & 0x3F)); t[3] = (char)(0x80 | (c & 0x3F)); n = 4; }
    if (pos + n + 1 <= cap) memcpy(dst + pos, t, n);
    return n;
}

/* UTF-8 -> code point array (malloc), *n */
static uint32_t *u8_to_cps(const char *s, size_t *n) {
    size_t len = strlen(s);
    uint32_t *a = malloc((len + 1) * sizeof *a);
    if (!a) return NULL;
    size_t k = 0;
    while (*s) a[k++] = u8next(&s);
    *n = k;
    return a;
}

static int ci_eq(const char *a, const char *b) {
    while (*a && *b)
        if (uc(u8next(&a)) != uc(u8next(&b))) return 0;
    return !*a && !*b;
}

static void cp437_to_u8(const uint8_t *b, size_t n, int lower, char *dst, size_t cap) {
    size_t pos = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = b[i] < 0x80 ? b[i] : CP437_HI[b[i] - 0x80];
        if (lower) c = lc(c);
        pos += u8put(c, dst, pos, cap);
    }
    if (pos < cap) dst[pos] = 0; else dst[cap - 1] = 0;
}

/* ---------------------------------------------------------------- section */
typedef struct { time_t s; long us; } ts_t;

static ts_t ts_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    ts_t r = {t.tv_sec, t.tv_nsec / 1000};
    return r;
}

static void to_dos(ts_t t, uint16_t *d, uint16_t *tm_, uint8_t *tenth) {
    struct tm tm;
    time_t s = t.s;
    long us = t.us;
    if (!localtime_r(&s, &tm)) memset(&tm, 0, sizeof tm), tm.tm_year = 80, tm.tm_mon = 0, tm.tm_mday = 1;
    int y = tm.tm_year + 1900, mo = tm.tm_mon + 1, dd = tm.tm_mday, h = tm.tm_hour, mi = tm.tm_min, se = tm.tm_sec;
    if (y < 1980) { y = 1980; mo = 1; dd = 1; h = mi = se = 0; us = 0; }
    else if (y > 2107) { y = 2107; mo = 12; dd = 31; h = 23; mi = 59; se = 58; us = 0; }
    *d = (uint16_t)(((y - 1980) << 9) | (mo << 5) | dd);
    *tm_ = (uint16_t)((h << 11) | (mi << 5) | (se / 2));
    *tenth = (uint8_t)((se % 2) * 100 + us / 10000);
}

static time_t from_dos(uint16_t d, uint16_t t) {
    if (d == 0) return 0;
    int y = 1980 + (d >> 9), mo = (d >> 5) & 0x0F, dd = d & 0x1F;
    int h = t >> 11, mi = (t >> 5) & 0x3F, se = (t & 0x1F) * 2;
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (mo < 1 || mo > 12 || dd < 1 || h > 23 || mi > 59) return 0;
    int md = mdays[mo - 1] + (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
    if (dd > md) return 0;
    if (se > 59) se = 59;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = dd;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = se; tm.tm_isdst = -1;
    time_t r = mktime(&tm);
    return r == (time_t)-1 ? 0 : r;
}

/* ---------------------------------------------------------------- section */
static uint8_t lfn_checksum(const uint8_t *s11) {
    uint8_t s = 0;
    for (int i = 0; i < 11; i++) s = (uint8_t)((((s & 1) << 7) + (s >> 1) + s11[i]) & 0xFF);
    return s;
}

static void short_display(const uint8_t *short11, uint8_t ntres, char *out, size_t cap) {
    uint8_t raw[11];
    memcpy(raw, short11, 11);
    if (raw[0] == 0x05) raw[0] = 0xE5;
    size_t bl = 8, el = 3;
    while (bl && raw[bl - 1] == ' ') bl--;
    while (el && raw[8 + el - 1] == ' ') el--;
    cp437_to_u8(raw, bl, !!(ntres & CASE_LOWER_BASE), out, cap);
    if (el) {
        size_t n = strlen(out);
        if (n + 2 < cap) {
            out[n] = '.';
            cp437_to_u8(raw + 8, el, !!(ntres & CASE_LOWER_EXT), out + n + 1, cap - n - 1);
        }
    }
}

static size_t utf16_len(const uint32_t *cps, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) k += cps[i] > 0xFFFF ? 2 : 1;
    return k;
}

static dimg_err check_long_name(const char *name, const uint32_t *cps, size_t n) {
    if (!n || !strcmp(name, ".") || !strcmp(name, ".."))
        return dimg_fail(DIMG_EINVAL, "invalid FAT name: '%s'", name);
    if (utf16_len(cps, n) > 255) return dimg_fail(DIMG_EINVAL, "name too long (>255): '%s'", name);
    if (cps[n - 1] == ' ' || cps[n - 1] == '.')
        return dimg_fail(DIMG_EINVAL, "name must not end with space or dot: '%s'", name);
    for (size_t i = 0; i < n; i++)
        if (cps[i] < 0x20 || (cps[i] < 0x80 && strchr(LONG_BAD, (int)cps[i])))
            return dimg_fail(DIMG_EINVAL, "invalid character in FAT name '%s'", name);
    return DIMG_OK;
}

static int short_exists(const uint8_t (*ex)[11], size_t nex, const uint8_t *s) {
    for (size_t i = 0; i < nex; i++)
        if (!memcmp(ex[i], s, 11)) return 1;
    return 0;
}

static int short_bad_char(uint32_t c) { return !(c > 0x20 && c < 0x7F) || strchr(SHORT_BAD, (int)c) != NULL; }

/* Pick an 8.3 name (basis-name algorithm of fatgen103). */
static dimg_err make_short_name(const uint32_t *name, size_t nn, const uint8_t (*ex)[11], size_t nex,
                                uint8_t out[11], uint8_t *ntres, int *need_lfn) {
    int lossy = 0;
    uint32_t *up = malloc((nn + 1) * sizeof *up);
    uint32_t *s = malloc((nn + 1) * sizeof *s);
    if (!up || !s) { free(up); free(s); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    for (size_t i = 0; i < nn; i++) up[i] = uc(name[i]);
    size_t ns = 0;
    for (size_t i = 0; i < nn; i++) if (up[i] != ' ') s[ns++] = up[i];
    size_t st = 0;
    while (st < ns && s[st] == '.') st++;
    uint32_t *sp = s + st;
    size_t nsp = ns - st;
    long dot = -1;
    for (size_t i = 0; i < nsp; i++) if (sp[i] == '.') dot = (long)i;
    char base[512], ext[512];
    size_t nb = 0, ne = 0;
    size_t bend = dot >= 0 ? (size_t)dot : nsp;
    for (size_t i = 0; i < bend; i++) {
        if (sp[i] == '.') continue;
        if (short_bad_char(sp[i])) { base[nb++] = '_'; lossy = 1; } else base[nb++] = (char)sp[i];
    }
    if (dot >= 0)
        for (size_t i = (size_t)dot + 1; i < nsp; i++) {
            if (short_bad_char(sp[i])) { ext[ne++] = '_'; lossy = 1; } else ext[ne++] = (char)sp[i];
        }
    if (!nb) { base[nb++] = '_'; lossy = 1; }
    size_t b8n = nb < 8 ? nb : 8, e3n = ne < 3 ? ne : 3;
    uint8_t short11[11];
    memset(short11, ' ', 11);
    memcpy(short11, base, b8n);
    memcpy(short11 + 8, ext, e3n);

    /* cand == up ? */
    size_t candn = b8n + (e3n ? 1 + e3n : 0);
    int same = !lossy && candn == nn;
    if (same) {
        for (size_t i = 0; i < b8n && same; i++) if (up[i] != (uint32_t)base[i]) same = 0;
        if (same && e3n) {
            if (up[b8n] != '.') same = 0;
            for (size_t i = 0; i < e3n && same; i++) if (up[b8n + 1 + i] != (uint32_t)ext[i]) same = 0;
        }
    }
    free(up); free(s);
    if (same && !short_exists(ex, nex, short11)) {
        long di = -1;
        for (size_t i = 0; i < nn; i++) if (name[i] == '.') di = (long)i;
        size_t bo_n = di >= 0 ? (size_t)di : nn;
        const uint32_t *eo = di >= 0 ? name + di + 1 : name + nn;
        size_t eo_n = di >= 0 ? nn - (size_t)di - 1 : 0;
        uint8_t flags = 0;
        int mixed = 0;
        for (int part = 0; part < 2; part++) {
            const uint32_t *p = part ? eo : name;
            size_t pn = part ? eo_n : bo_n;
            const char *u = part ? ext : base;
            uint8_t flag = part ? CASE_LOWER_EXT : CASE_LOWER_BASE;
            size_t un = part ? e3n : b8n;
            int eq = pn == un, eql = pn == un;
            for (size_t i = 0; i < pn && (eq || eql); i++) {
                if (i >= un) { eq = eql = 0; break; }
                if (p[i] != (uint32_t)(unsigned char)u[i]) eq = 0;
                if (p[i] != lc((uint32_t)(unsigned char)u[i])) eql = 0;
            }
            if (eq) continue;
            if (eql) flags |= flag; else mixed = 1;
        }
        memcpy(out, short11, 11);
        if (!mixed) { *ntres = flags; *need_lfn = 0; }
        else { *ntres = 0; *need_lfn = 1; }
        return DIMG_OK;
    }
    for (int n = 1; n < 1000000; n++) {
        char tail[16];
        int tl = snprintf(tail, sizeof tail, "~%d", n);
        size_t keep = 8 - (size_t)tl;
        if (keep > nb) keep = nb;
        memset(short11, ' ', 11);
        memcpy(short11, base, keep);
        memcpy(short11 + keep, tail, (size_t)tl);
        memcpy(short11 + 8, ext, e3n);
        if (!short_exists(ex, nex, short11)) {
            memcpy(out, short11, 11);
            *ntres = 0; *need_lfn = 1;
            return DIMG_OK;
        }
    }
    return dimg_fail(DIMG_ENOSPC, "cannot generate unique short name");
}

/* LFN entries in on-disk order (last fragment first); returns count (<= 20). */
static size_t lfn_entries(const uint32_t *cps, size_t n, const uint8_t *short11, uint8_t out[][32]) {
    uint16_t units[26 * 13];
    size_t nu = 0;
    for (size_t i = 0; i < n; i++) {
        if (cps[i] > 0xFFFF) {
            uint32_t v = cps[i] - 0x10000;
            units[nu++] = (uint16_t)(0xD800 + (v >> 10));
            units[nu++] = (uint16_t)(0xDC00 + (v & 0x3FF));
        } else units[nu++] = (uint16_t)cps[i];
    }
    if (nu % 13) {
        units[nu++] = 0;
        while (nu % 13) units[nu++] = 0xFFFF;
    }
    size_t count = nu / 13;
    uint8_t cs = lfn_checksum(short11);
    size_t k = 0;
    for (size_t seq = count; seq >= 1; seq--) {
        const uint16_t *u = units + (seq - 1) * 13;
        uint8_t *e = out[k++];
        memset(e, 0, 32);
        e[0] = (uint8_t)(seq | (seq == count ? 0x40 : 0));
        for (int i = 0; i < 5; i++) wr16(e + 1 + 2 * i, u[i]);
        e[11] = ATTR_LFN; e[12] = 0; e[13] = cs;
        for (int i = 0; i < 6; i++) wr16(e + 14 + 2 * i, u[5 + i]);
        for (int i = 0; i < 2; i++) wr16(e + 28 + 2 * i, u[11 + i]);
    }
    return count;
}

/* ---------------------------------------------------------------- BPB */
typedef struct {
    uint32_t bps, spc, rsvd, nfats, root_ents, media, spt, heads, hidden, drive;
    uint64_t total;
    uint32_t fatsz, ext_flags, root_clus, fsinfo, bkboot, serial;
    uint8_t oem[8];
    uint8_t bpb_label[11];
    int has_label;
    uint32_t root_secs;
    uint64_t first_data;
    uint32_t clusters;
    int bits;
} bpb_t;

static dimg_err parse_bpb(const uint8_t *bs, bpb_t *p) {
    memset(p, 0, sizeof *p);
    if (bs[0] != 0xEB && bs[0] != 0xE9) return dimg_fail(DIMG_EUNSUPP, "no jump instruction in boot sector");
    memcpy(p->oem, bs + 3, 8);
    p->bps = rd16(bs + 11);
    p->spc = bs[13];
    p->rsvd = rd16(bs + 14);
    p->nfats = bs[16];
    p->root_ents = rd16(bs + 17);
    uint32_t tot16 = rd16(bs + 19);
    p->media = bs[21];
    uint32_t fatsz16 = rd16(bs + 22);
    p->spt = rd16(bs + 24);
    p->heads = rd16(bs + 26);
    p->hidden = rd32(bs + 28);
    uint32_t tot32 = rd32(bs + 32);
    if (p->bps != 512 && p->bps != 1024 && p->bps != 2048 && p->bps != 4096) return dimg_fail(DIMG_EUNSUPP, "bad bytes per sector");
    if (p->spc == 0 || (p->spc & (p->spc - 1)) || p->spc > 128) return dimg_fail(DIMG_EUNSUPP, "bad sectors per cluster");
    if (p->rsvd == 0 || p->nfats == 0 || p->nfats > 4) return dimg_fail(DIMG_EUNSUPP, "bad reserved/FAT count");
    if (p->media != 0xF0 && p->media < 0xF8) return dimg_fail(DIMG_EUNSUPP, "bad media byte");
    p->total = tot16 ? tot16 : tot32;
    size_t sig_off;
    if (fatsz16) {
        p->fatsz = fatsz16;
        sig_off = 38;
    } else {
        p->fatsz = rd32(bs + 36);
        p->ext_flags = rd16(bs + 40);
        p->root_clus = rd32(bs + 44);
        p->fsinfo = rd16(bs + 48);
        p->bkboot = rd16(bs + 50);
        sig_off = 66;
    }
    if (p->fatsz == 0 || p->total == 0) return dimg_fail(DIMG_EUNSUPP, "zero FAT size or total sectors");
    if (bs[sig_off] == 0x28 || bs[sig_off] == 0x29) {
        p->serial = rd32(bs + sig_off + 1);
        memcpy(p->bpb_label, bs + sig_off + 5, 11);
        p->has_label = 1;
    }
    p->root_secs = (p->root_ents * 32 + p->bps - 1) / p->bps;
    p->first_data = (uint64_t)p->rsvd + (uint64_t)p->nfats * p->fatsz + p->root_secs;
    if (p->first_data >= p->total) return dimg_fail(DIMG_EUNSUPP, "no data region");
    uint64_t clusters = (p->total - p->first_data) / p->spc;
    int bits = clusters < 4085 ? 12 : clusters < 65525 ? 16 : 32;
    if (bits == 32 && (fatsz16 || p->root_ents || p->root_clus < 2)) return dimg_fail(DIMG_EUNSUPP, "inconsistent FAT32 BPB");
    if (bits != 32 && p->root_ents == 0) return dimg_fail(DIMG_EUNSUPP, "FAT12/16 without root directory");
    uint64_t max_entries = (uint64_t)p->fatsz * p->bps * 8 / (uint64_t)bits;
    if (max_entries < 2) return dimg_fail(DIMG_EUNSUPP, "FAT too small");
    if (clusters > max_entries - 2) clusters = max_entries - 2;
    if (clusters > 0xFFFFFFF0u) clusters = 0xFFFFFFF0u;
    p->clusters = (uint32_t)clusters;
    p->bits = bits;
    return DIMG_OK;
}

/* ---------------------------------------------------------------- section */
typedef struct {
    uint32_t cluster;
    int is_root;
    uint32_t *chain;
    size_t nchain;
    uint64_t root_off;
    uint32_t root_len;
} fdir;

typedef struct {
    char name[NAME_MAX_U8];
    char shortn[48];
    uint8_t short11[11];
    uint8_t attr, ntres;
    uint32_t cluster, size;
    time_t mtime;
    uint8_t raw[32];
    size_t first_slot, slot;
} rec_t;

typedef struct {
    dimg_fs base;
    bdev_t *dev;
    bpb_t p;
    int bits;
    uint32_t bps, csize, clusters, max_clus, eoc, eoc_min;
    uint64_t data_off, fat_bytes;
    int mirror;
    uint32_t active_fat;
    uint8_t *fat;
    int dirty;
    uint64_t dlo, dhi;
    uint32_t freec, next_free;
    int fsinfo_ok;
} fatfs;

static void fdir_free(fdir *d) { free(d->chain); d->chain = NULL; d->nchain = 0; }
static size_t fdir_nslots(const fatfs *fs, const fdir *d) { return d->chain || d->nchain ? d->nchain * fs->csize / 32 : d->root_len / 32; }

static uint64_t clus_off(const fatfs *fs, uint32_t c) { return fs->data_off + (uint64_t)(c - 2) * fs->csize; }

static uint64_t slot_off(const fatfs *fs, const fdir *d, size_t i) {
    uint64_t off = (uint64_t)i * 32;
    if (!d->chain) return d->root_off + off;
    return clus_off(fs, d->chain[off / fs->csize]) + off % fs->csize;
}

/* ---------------------------------------------------------------- FAT */
static uint32_t fat_get(const fatfs *fs, uint32_t c) {
    const uint8_t *f = fs->fat;
    if (fs->bits == 12) {
        size_t off = c + (c >> 1);
        uint32_t v = f[off] | (uint32_t)f[off + 1] << 8;
        return (c & 1) ? v >> 4 : v & 0xFFF;
    }
    if (fs->bits == 16) return rd16(f + (size_t)c * 2);
    return rd32(f + (size_t)c * 4) & 0x0FFFFFFF;
}

static void fat_set(fatfs *fs, uint32_t c, uint32_t v) {
    uint8_t *f = fs->fat;
    size_t off, ln;
    if (fs->bits == 12) {
        off = c + (c >> 1); ln = 2;
        if (c & 1) {
            f[off] = (uint8_t)((f[off] & 0x0F) | ((v << 4) & 0xF0));
            f[off + 1] = (uint8_t)((v >> 4) & 0xFF);
        } else {
            f[off] = (uint8_t)(v & 0xFF);
            f[off + 1] = (uint8_t)((f[off + 1] & 0xF0) | ((v >> 8) & 0x0F));
        }
    } else if (fs->bits == 16) {
        off = (size_t)c * 2; ln = 2;
        wr16(f + off, (uint16_t)v);
    } else {
        off = (size_t)c * 4; ln = 4;
        wr32(f + off, (rd32(f + off) & 0xF0000000u) | (v & 0x0FFFFFFF));
    }
    if (!fs->dirty) { fs->dirty = 1; fs->dlo = off; fs->dhi = off + ln; }
    else {
        if (off < fs->dlo) fs->dlo = off;
        if (off + ln > fs->dhi) fs->dhi = off + ln;
    }
}

static uint32_t count_free(const fatfs *fs) {
    uint32_t n = 0;
    for (uint32_t c = 2; c < fs->clusters + 2; c++) if (fat_get(fs, c) == 0) n++;
    return n;
}

static dimg_err chain_of(const fatfs *fs, uint32_t start, uint32_t **out, size_t *n) {
    size_t cap = 16, len = 0;
    uint32_t *v = malloc(cap * sizeof *v);
    if (!v) return dimg_fail(DIMG_ENOMEM, "out of memory");
    uint32_t c = start;
    for (;;) {
        if (c < 2 || c > fs->max_clus) { free(v); return dimg_fail(DIMG_ECORRUPT, "bad cluster 0x%x in chain from %u", c, start); }
        if (len == cap) {
            cap *= 2;
            uint32_t *nv = realloc(v, cap * sizeof *v);
            if (!nv) { free(v); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
            v = nv;
        }
        v[len++] = c;
        if (len > fs->clusters) { free(v); return dimg_fail(DIMG_ECORRUPT, "cluster chain loop from %u", start); }
        uint32_t nx = fat_get(fs, c);
        if (nx >= fs->eoc_min) break;
        c = nx;
    }
    *out = v; *n = len;
    return DIMG_OK;
}

static dimg_err fat_alloc(fatfs *fs, size_t n, uint32_t **out) {
    *out = NULL;
    if (n == 0) return DIMG_OK;
    if (n > fs->freec) return dimg_fail(DIMG_ENOSPC, "need %zu clusters, %u free", n, fs->freec);
    uint32_t *v = malloc(n * sizeof *v);
    if (!v) return dimg_fail(DIMG_ENOMEM, "out of memory");
    size_t got = 0;
    uint32_t c = (fs->next_free >= 2 && fs->next_free <= fs->max_clus) ? fs->next_free : 2;
    for (uint32_t i = 0; i < fs->clusters; i++) {
        if (fat_get(fs, c) == 0) {
            v[got++] = c;
            if (got == n) break;
        }
        c = c < fs->max_clus ? c + 1 : 2;
    }
    if (got < n) { free(v); return dimg_fail(DIMG_ENOSPC, "FAT is full (free count mismatch)"); }
    for (size_t i = 0; i + 1 < n; i++) fat_set(fs, v[i], v[i + 1]);
    fat_set(fs, v[n - 1], fs->eoc);
    fs->freec -= (uint32_t)n;
    fs->next_free = v[n - 1] < fs->max_clus ? v[n - 1] + 1 : 2;
    *out = v;
    return DIMG_OK;
}

static dimg_err free_chain(fatfs *fs, uint32_t start) {
    if (start < 2) return DIMG_OK;
    uint32_t *ch; size_t n;
    TRY(chain_of(fs, start, &ch, &n));
    for (size_t i = 0; i < n; i++) fat_set(fs, ch[i], 0);
    fs->freec += (uint32_t)n;
    free(ch);
    return DIMG_OK;
}

static dimg_err read_chain(fatfs *fs, const uint32_t *ch, size_t n, uint8_t *buf) {
    size_t i = 0;
    while (i < n) {
        size_t j = i + 1;
        while (j < n && ch[j] == ch[j - 1] + 1) j++;
        TRY(bdev_read(fs->dev, clus_off(fs, ch[i]), buf + i * fs->csize, (j - i) * fs->csize));
        i = j;
    }
    return DIMG_OK;
}

static dimg_err write_zeros(fatfs *fs, uint64_t off, uint64_t len) {
    static const uint8_t z[65536];
    while (len) {
        size_t k = len > sizeof z ? sizeof z : (size_t)len;
        TRY(bdev_write(fs->dev, off, z, k));
        off += k; len -= k;
    }
    return DIMG_OK;
}

static dimg_err write_chain(fatfs *fs, const uint32_t *ch, size_t n, const uint8_t *data, size_t len) {
    size_t i = 0, pos = 0;
    while (i < n) {
        size_t j = i + 1;
        while (j < n && ch[j] == ch[j - 1] + 1) j++;
        size_t ln = (j - i) * fs->csize;
        size_t rem = len - pos < ln ? len - pos : ln;
        uint64_t off = clus_off(fs, ch[i]);
        if (rem) TRY(bdev_write(fs->dev, off, data + pos, rem));
        if (rem < ln) TRY(write_zeros(fs, off + rem, ln - rem));
        pos += rem;
        i = j;
    }
    return DIMG_OK;
}

static dimg_err flush_meta(fatfs *fs) {
    if (!fs->dirty) return DIMG_OK;
    uint64_t lo = fs->dlo, hi = fs->dhi;
    lo -= lo % fs->bps;
    hi = (hi + fs->bps - 1) / fs->bps * fs->bps;
    if (hi > fs->fat_bytes) hi = fs->fat_bytes;
    const bpb_t *p = &fs->p;
    for (uint32_t i = 0; i < p->nfats; i++) {
        if (!fs->mirror && i != fs->active_fat) continue;
        TRY(bdev_write(fs->dev, ((uint64_t)p->rsvd + (uint64_t)i * p->fatsz) * fs->bps + lo, fs->fat + lo, (size_t)(hi - lo)));
    }
    fs->dirty = 0;
    if (fs->bits == 32 && fs->fsinfo_ok) {
        uint8_t b[8];
        wr32(b, fs->freec); wr32(b + 4, fs->next_free);
        TRY(bdev_write(fs->dev, (uint64_t)p->fsinfo * fs->bps + 488, b, 8));
    }
    return bdev_flush(fs->dev);
}

/* ---------------------------------------------------------------- section */
static dimg_err cluster_dir(fatfs *fs, uint32_t cluster, int is_root, fdir *d) {
    memset(d, 0, sizeof *d);
    d->cluster = cluster; d->is_root = is_root;
    return chain_of(fs, cluster, &d->chain, &d->nchain);
}

static dimg_err root_dir(fatfs *fs, fdir *d) {
    if (fs->bits == 32) return cluster_dir(fs, fs->p.root_clus, 1, d);
    memset(d, 0, sizeof *d);
    d->is_root = 1;
    d->root_off = ((uint64_t)fs->p.rsvd + (uint64_t)fs->p.nfats * fs->p.fatsz) * fs->bps;
    d->root_len = fs->p.root_ents * 32;
    return DIMG_OK;
}

static dimg_err read_dir(fatfs *fs, const fdir *d, uint8_t **data, size_t *len) {
    size_t n = d->chain ? d->nchain * fs->csize : d->root_len;
    uint8_t *b = malloc(n ? n : 1);
    if (!b) return dimg_fail(DIMG_ENOMEM, "out of memory");
    dimg_err e = d->chain ? read_chain(fs, d->chain, d->nchain, b) : bdev_read(fs->dev, d->root_off, b, n);
    if (e) { free(b); return e; }
    *data = b; *len = n;
    return DIMG_OK;
}

typedef struct { rec_t *v; size_t n, cap; } recvec;

/* Parse a directory; label (cap>=64) receives the volume label. */
static dimg_err scan_data(fatfs *fs, const fdir *d, const uint8_t *data, size_t len, recvec *rv, char *label, int *has_label) {
    uint16_t lfn[32 * 13];
    int have = 0;
    size_t nparts = 0, expect = 0, start = 0;
    uint8_t csum = 0;
    rv->v = NULL; rv->n = rv->cap = 0;
    if (has_label) *has_label = 0;
    for (size_t i = 0; i < len / 32; i++) {
        const uint8_t *e = data + i * 32;
        uint8_t b0 = e[0];
        if (b0 == 0x00) break;
        if (b0 == 0xE5) { have = 0; continue; }
        uint8_t attr = e[11];
        if ((attr & 0x3F) == ATTR_LFN) {
            size_t seq = b0 & 0x1F;
            if ((b0 & 0x40) && seq) {
                have = 1; nparts = seq;
                expect = seq - 1; csum = e[13]; start = i;
            } else if (have && seq == expect && seq > 0 && e[13] == csum) {
                expect--;
            } else { have = 0; continue; }
            uint16_t *u = lfn + (seq - 1) * 13;
            for (int k = 0; k < 5; k++) u[k] = rd16(e + 1 + 2 * k);
            for (int k = 0; k < 6; k++) u[5 + k] = rd16(e + 14 + 2 * k);
            for (int k = 0; k < 2; k++) u[11 + k] = rd16(e + 28 + 2 * k);
            continue;
        }
        const uint8_t *s11 = e;
        if (attr & ATTR_VOLID) {
            if (d->is_root && has_label && !*has_label) {
                size_t n = 11;
                while (n && s11[n - 1] == ' ') n--;
                if (label) cp437_to_u8(s11, n, 0, label, 64);
                *has_label = 1;
            }
            have = 0;
            continue;
        }
        if (!memcmp(s11, ".          ", 11) || !memcmp(s11, "..         ", 11)) { have = 0; continue; }
        if (rv->n == rv->cap) {
            size_t nc = rv->cap ? rv->cap * 2 : 32;
            rec_t *nv = realloc(rv->v, nc * sizeof *nv);
            if (!nv) { free(rv->v); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
            rv->v = nv; rv->cap = nc;
        }
        rec_t *r = &rv->v[rv->n++];
        memset(r, 0, sizeof *r);
        memcpy(r->short11, s11, 11);
        r->attr = attr; r->ntres = e[12];
        short_display(s11, r->ntres, r->shortn, sizeof r->shortn);
        strcpy(r->name, r->shortn);
        r->first_slot = i; r->slot = i;
        if (have && expect == 0 && lfn_checksum(s11) == csum) {
            size_t pos = 0, nu = nparts * 13;
            for (size_t k = 0; k < nu && lfn[k]; k++) {
                uint32_t c = lfn[k];
                if (c >= 0xD800 && c < 0xDC00 && k + 1 < nu && lfn[k + 1] >= 0xDC00 && lfn[k + 1] < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lfn[k + 1] - 0xDC00);
                    k++;
                } else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
                if (pos + 5 >= NAME_MAX_U8) break;
                pos += u8put(c, r->name, pos, NAME_MAX_U8);
            }
            r->name[pos] = 0;
            r->first_slot = start;
        }
        have = 0;
        uint32_t hi = fs->bits == 32 ? rd16(e + 20) : 0;
        r->cluster = rd16(e + 26) | hi << 16;
        r->size = rd32(e + 28);
        r->mtime = from_dos(rd16(e + 24), rd16(e + 22));
        memcpy(r->raw, e, 32);
    }
    return DIMG_OK;
}

static dimg_err scan(fatfs *fs, const fdir *d, recvec *rv, char *label, int *has_label) {
    uint8_t *data; size_t len;
    TRY(read_dir(fs, d, &data, &len));
    dimg_err e = scan_data(fs, d, data, len, rv, label, has_label);
    free(data);
    return e;
}

/* found: 1/0 */
static dimg_err find_rec(fatfs *fs, const fdir *d, const char *name, rec_t *out, int *found) {
    recvec rv;
    TRY(scan(fs, d, &rv, NULL, NULL));
    *found = 0;
    for (size_t i = 0; i < rv.n; i++)
        if (ci_eq(rv.v[i].name, name) || ci_eq(rv.v[i].shortn, name)) { *out = rv.v[i]; *found = 1; break; }
    free(rv.v);
    return DIMG_OK;
}

static dimg_err dir_of(fatfs *fs, const rec_t *r, fdir *d) {
    if (!(r->attr & ATTR_DIR)) return dimg_fail(DIMG_ENOTFOUND, "not a directory: %s", r->name);
    if (r->cluster == 0) return root_dir(fs, d);
    return cluster_dir(fs, r->cluster, 0, d);
}

typedef struct { char *buf; char **v; size_t n; } pathp;

/* Первый кластер каталога; корень (0 или root_clus у FAT32) -> 0. */
static uint32_t dir_key(const fatfs *fs, uint32_t c) {
    return (c == 0 || (fs->bits == 32 && c == fs->p.root_clus)) ? 0 : c;
}

/* Подкаталог, совпадающий с предком на пути, - петля в повреждённой ФС.
 * seen: ключи предков (seen[0] = 0 - корень), *ns - их число, вместимость >= глубины пути + 1. */
static dimg_err check_loop(const fatfs *fs, const rec_t *r, uint32_t *seen, size_t *ns, const char *path) {
    if (!(r->attr & ATTR_DIR)) return DIMG_OK;
    uint32_t k = dir_key(fs, r->cluster);
    for (size_t i = 0; i < *ns; i++)
        if (seen[i] == k) return dimg_fail(DIMG_ECORRUPT, "directory loop in %s", path);
    seen[(*ns)++] = k;
    return DIMG_OK;
}

static dimg_err path_split(const char *path, pathp *pp) {
    size_t len = strlen(path);
    pp->buf = malloc(len + 1);
    pp->v = malloc((len / 2 + 2) * sizeof(char *));
    pp->n = 0;
    if (!pp->buf || !pp->v) { free(pp->buf); free(pp->v); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    memcpy(pp->buf, path, len + 1);
    for (char *c = pp->buf; *c; c++) if (*c == '\\') *c = '/';
    char *c = pp->buf;
    while (*c) {
        while (*c == '/') *c++ = 0;
        if (!*c) break;
        pp->v[pp->n++] = c;
        while (*c && *c != '/') c++;
    }
    return DIMG_OK;
}
static void path_free(pathp *pp) { free(pp->buf); free(pp->v); }

/* path -> (parent dir, record); for "/" *isroot = 1 and par is untouched. */
static dimg_err lookup(fatfs *fs, const char *path, fdir *par, rec_t *rec, int *isroot) {
    pathp pp;
    TRY(path_split(path, &pp));
    *isroot = 0;
    if (pp.n == 0) { *isroot = 1; path_free(&pp); return DIMG_OK; }
    fdir d;
    uint32_t *seen = malloc((pp.n + 1) * sizeof *seen);
    size_t ns = 1;
    if (!seen) { path_free(&pp); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    seen[0] = 0;
    dimg_err e = root_dir(fs, &d);
    for (size_t i = 0; !e && i < pp.n; i++) {
        if (i) {
            fdir nd;
            e = check_loop(fs, rec, seen, &ns, path);
            if (e) break;
            e = dir_of(fs, rec, &nd);
            fdir_free(&d);
            if (e) { memset(&d, 0, sizeof d); break; }
            d = nd;
        }
        int found;
        e = find_rec(fs, &d, pp.v[i], rec, &found);
        if (!e && !found) e = dimg_fail(DIMG_ENOTFOUND, "not found: %s", path);
    }
    path_free(&pp);
    free(seen);
    if (e) { fdir_free(&d); return e; }
    *par = d;
    return DIMG_OK;
}

/* name is malloc'ed, caller frees */
static dimg_err parent_dir(fatfs *fs, const char *path, fdir *d, char **name) {
    pathp pp;
    TRY(path_split(path, &pp));
    if (pp.n == 0) { path_free(&pp); return dimg_fail(DIMG_EINVAL, "path refers to the root directory"); }
    uint32_t *seen = malloc((pp.n + 1) * sizeof *seen);
    size_t ns = 1;
    if (!seen) { path_free(&pp); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    seen[0] = 0;
    dimg_err e = root_dir(fs, d);
    for (size_t i = 0; !e && i + 1 < pp.n; i++) {
        rec_t r; int found;
        e = find_rec(fs, d, pp.v[i], &r, &found);
        if (e) break;
        if (!found) { e = dimg_fail(DIMG_ENOTFOUND, "not found: %s", path); break; }
        if (!(r.attr & ATTR_DIR)) { e = dimg_fail(DIMG_ENOTFOUND, "not a directory: %s", pp.v[i]); break; }
        if ((e = check_loop(fs, &r, seen, &ns, path))) break;
        fdir nd;
        e = dir_of(fs, &r, &nd);
        if (e) break;
        fdir_free(d);
        *d = nd;
    }
    free(seen);
    if (!e) {
        *name = strdup(pp.v[pp.n - 1]);
        if (!*name) e = dimg_fail(DIMG_ENOMEM, "out of memory");
    }
    path_free(&pp);
    if (e) fdir_free(d);
    return e;
}

static dimg_err grow_dir(fatfs *fs, fdir *d) {
    if (!d->chain) return dimg_fail(DIMG_ENOSPC, "root directory is full");
    if (fdir_nslots(fs, d) + fs->csize / 32 > MAX_DIR_SLOTS) return dimg_fail(DIMG_ENOSPC, "directory has reached the maximum size");
    uint32_t *c;
    TRY(fat_alloc(fs, 1, &c));
    uint32_t nc = c[0];
    free(c);
    fat_set(fs, d->chain[d->nchain - 1], nc);
    TRY(write_zeros(fs, clus_off(fs, nc), fs->csize));
    uint32_t *nch = realloc(d->chain, (d->nchain + 1) * sizeof *nch);
    if (!nch) return dimg_fail(DIMG_ENOMEM, "out of memory");
    d->chain = nch;
    d->chain[d->nchain++] = nc;
    return DIMG_OK;
}

static dimg_err find_slots(fatfs *fs, fdir *d, size_t n, size_t *first) {
    uint8_t *data; size_t len;
    TRY(read_dir(fs, d, &data, &len));
    size_t total = len / 32, run = 0, start = 0;
    int have_start = 0;
    for (size_t i = 0; i < total; i++) {
        uint8_t b0 = data[i * 32];
        if (b0 == 0x00) { start = i - run; have_start = 1; break; }
        if (b0 == 0xE5) {
            run++;
            if (run == n) { free(data); *first = i - n + 1; return DIMG_OK; }
        } else run = 0;
    }
    free(data);
    if (!have_start) start = total - run;
    while (fdir_nslots(fs, d) - start < n) TRY(grow_dir(fs, d));
    *first = start;
    return DIMG_OK;
}

static void make_dirent(const fatfs *fs, uint8_t e[32], const uint8_t *short11, uint8_t attr, uint8_t ntres,
                        uint32_t cluster, uint32_t size, ts_t mt, const ts_t *ct) {
    uint16_t md, mtm, cd, ctm; uint8_t tn, dummy;
    to_dos(mt, &md, &mtm, &dummy);
    to_dos(ct ? *ct : mt, &cd, &ctm, &tn);
    memcpy(e, short11, 11);
    e[11] = attr; e[12] = ntres; e[13] = tn;
    wr16(e + 14, ctm); wr16(e + 16, cd); wr16(e + 18, md);
    wr16(e + 20, fs->bits == 32 ? (uint16_t)(cluster >> 16) : 0);
    wr16(e + 22, mtm); wr16(e + 24, md); wr16(e + 26, (uint16_t)(cluster & 0xFFFF));
    wr32(e + 28, size);
}

static dimg_err add_entry(fatfs *fs, fdir *d, const char *name, uint8_t attr, uint32_t cluster, uint32_t size,
                          ts_t mtime, const ts_t *ctime) {
    size_t nn;
    uint32_t *cps = u8_to_cps(name, &nn);
    if (!cps) return dimg_fail(DIMG_ENOMEM, "out of memory");
    dimg_err e = check_long_name(name, cps, nn);
    recvec rv = {0};
    uint8_t (*shorts)[11] = NULL;
    if (!e) e = scan(fs, d, &rv, NULL, NULL);
    if (!e) {
        shorts = malloc((rv.n + 1) * 11);
        if (!shorts) e = dimg_fail(DIMG_ENOMEM, "out of memory");
        else for (size_t i = 0; i < rv.n; i++) memcpy(shorts[i], rv.v[i].short11, 11);
    }
    uint8_t slots[21][32];
    size_t ns = 0;
    uint8_t short11[11], ntres = 0;
    int need_lfn = 0;
    if (!e) e = make_short_name(cps, nn, (const uint8_t (*)[11])shorts, rv.n, short11, &ntres, &need_lfn);
    if (!e) {
        if (need_lfn) ns = lfn_entries(cps, nn, short11, slots);
        make_dirent(fs, slots[ns], short11, attr, ntres, cluster, size, mtime, ctime);
        ns++;
        size_t first;
        e = find_slots(fs, d, ns, &first);
        for (size_t k = 0; !e && k < ns; k++) e = bdev_write(fs->dev, slot_off(fs, d, first + k), slots[k], 32);
    }
    free(rv.v); free(shorts); free(cps);
    return e;
}

/* ---------------------------------------------------------------- section */
static int fat_probe(bdev_t *dev) {
    uint8_t bs[512];
    bpb_t p;
    if (dev->size < 512) return 0;
    if (bdev_read(dev, 0, bs, 512)) return 0;
    return parse_bpb(bs, &p) == DIMG_OK;
}

extern const struct dimg_fs_ops fat_ops_;

static dimg_err fat_open(bdev_t *dev, dimg_fs **out) {
    uint8_t bs[512];
    if (dev->size < 512) return dimg_fail(DIMG_EUNSUPP, "device too small");
    TRY(bdev_read(dev, 0, bs, 512));
    bpb_t p;
    TRY(parse_bpb(bs, &p));
    if (p.total * p.bps > dev->size) return dimg_fail(DIMG_ECORRUPT, "FAT volume is larger than the device");
    fatfs *fs = calloc(1, sizeof *fs);
    if (!fs) return dimg_fail(DIMG_ENOMEM, "out of memory");
    fs->dev = dev; fs->p = p; fs->bits = p.bits; fs->bps = p.bps;
    fs->csize = p.spc * p.bps;
    fs->clusters = p.clusters; fs->max_clus = p.clusters + 1;
    fs->eoc = p.bits == 12 ? 0xFFF : p.bits == 16 ? 0xFFFF : 0x0FFFFFFF;
    fs->eoc_min = p.bits == 12 ? 0xFF8 : p.bits == 16 ? 0xFFF8 : 0x0FFFFFF8;
    fs->data_off = p.first_data * p.bps;
    fs->fat_bytes = (uint64_t)p.fatsz * p.bps;
    fs->mirror = !(p.bits == 32 && (p.ext_flags & 0x80));
    fs->active_fat = fs->mirror ? 0 : (p.ext_flags & 0x0F);
    if (fs->active_fat >= p.nfats) fs->active_fat = 0;
    fs->fat = malloc(fs->fat_bytes + 4);
    if (!fs->fat) { free(fs); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    memset(fs->fat + fs->fat_bytes, 0, 4);
    dimg_err e = bdev_read(dev, ((uint64_t)p.rsvd + (uint64_t)fs->active_fat * p.fatsz) * p.bps, fs->fat, (size_t)fs->fat_bytes);
    if (e) { free(fs->fat); free(fs); return e; }
    fs->freec = count_free(fs);
    fs->next_free = 2;
    if (p.bits == 32 && p.fsinfo > 0 && p.fsinfo < p.rsvd) {
        uint8_t fi[512];
        if (!bdev_read(dev, (uint64_t)p.fsinfo * p.bps, fi, 512)) {
            if (rd32(fi) == 0x41615252 && rd32(fi + 484) == 0x61417272) {
                fs->fsinfo_ok = 1;
                uint32_t nxt = rd32(fi + 492);
                if (nxt >= 2 && nxt <= fs->max_clus) fs->next_free = nxt;
            }
        }
    }
    fs->base.ops = &fat_ops_;
    fs->base.driver = &dimg_fat_driver;
    fs->base.dev = dev;
    fs->base.priv = fs;
    *out = &fs->base;
    return DIMG_OK;
}

/* ---------------------------------------------------------------- API */
static void fill_entry(const rec_t *r, dimg_entry *e) {
    size_t n = strlen(r->name);
    if (n > sizeof e->name - 1) {
        n = sizeof e->name - 1;
        while (n && ((uint8_t)r->name[n] & 0xC0) == 0x80) n--;
    }
    memcpy(e->name, r->name, n);
    e->name[n] = 0;
    e->is_dir = !!(r->attr & ATTR_DIR);
    e->size = e->is_dir ? 0 : r->size;
    e->mtime = r->mtime;
    e->attrs = r->attr & (ATTR_RO | ATTR_HIDDEN | ATTR_SYSTEM | ATTR_ARCH);
}

static dimg_err fat_info(dimg_fs *base, char *buf, size_t buflen) {
    fatfs *fs = base->priv;
    const bpb_t *p = &fs->p;
    fdir root;
    TRY(root_dir(fs, &root));
    recvec rv;
    char label[64] = "";
    int has;
    dimg_err e = scan(fs, &root, &rv, label, &has);
    fdir_free(&root);
    if (e) return e;
    free(rv.v);
    if (!has) {
        label[0] = 0;
        if (p->has_label) {
            size_t n = 11;
            while (n && p->bpb_label[n - 1] == ' ') n--;
            if (!(n == 7 && !memcmp(p->bpb_label, "NO NAME", 7))) cp437_to_u8(p->bpb_label, n, 0, label, sizeof label);
        }
    }
    char oem[40];
    size_t on = 8;
    while (on && (p->oem[on - 1] == ' ' || (p->oem[on - 1] >= 9 && p->oem[on - 1] <= 13))) on--;
    cp437_to_u8(p->oem, on, 0, oem, sizeof oem);
    snprintf(buf, buflen,
             "fs: fat\ntype: FAT%d\nlabel: %s\nserial: %04X-%04X\noem: %s\nbytes_per_sector: %u\n"
             "cluster_size: %u\nclusters: %u\nfat_copies: %u\nfat_sectors: %u\nmedia: %#04x\n"
             "total_bytes: %" PRIu64 "\nfree_bytes: %" PRIu64 "\nvolume_bytes: %" PRIu64 "\n",
             fs->bits, label, p->serial >> 16, p->serial & 0xFFFF, oem, fs->bps, fs->csize, fs->clusters,
             p->nfats, p->fatsz, p->media, (uint64_t)fs->clusters * fs->csize, (uint64_t)fs->freec * fs->csize,
             p->total * fs->bps);
    return DIMG_OK;
}

static dimg_err fat_listdir(dimg_fs *base, const char *path, dimg_entry **entries, size_t *count) {
    fatfs *fs = base->priv;
    fdir par, d;
    rec_t rec;
    int isroot;
    TRY(lookup(fs, path, &par, &rec, &isroot));
    dimg_err e;
    if (isroot) e = root_dir(fs, &d);
    else { e = dir_of(fs, &rec, &d); fdir_free(&par); }
    if (e) return e;
    recvec rv;
    e = scan(fs, &d, &rv, NULL, NULL);
    fdir_free(&d);
    if (e) return e;
    dimg_entry *out = malloc((rv.n ? rv.n : 1) * sizeof *out);
    if (!out) { free(rv.v); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    for (size_t i = 0; i < rv.n; i++) fill_entry(&rv.v[i], &out[i]);
    *entries = out; *count = rv.n;
    free(rv.v);
    return DIMG_OK;
}

static dimg_err fat_stat(dimg_fs *base, const char *path, dimg_entry *out) {
    fatfs *fs = base->priv;
    fdir par;
    rec_t rec;
    int isroot;
    TRY(lookup(fs, path, &par, &rec, &isroot));
    if (isroot) {
        memset(out, 0, sizeof *out);
        strcpy(out->name, "/");
        out->is_dir = 1;
        return DIMG_OK;
    }
    fdir_free(&par);
    fill_entry(&rec, out);
    return DIMG_OK;
}

static dimg_err fat_read_file(dimg_fs *base, const char *path, uint8_t **data, size_t *len) {
    fatfs *fs = base->priv;
    fdir par;
    rec_t rec;
    int isroot;
    TRY(lookup(fs, path, &par, &rec, &isroot));
    if (isroot || (rec.attr & ATTR_DIR)) { if (!isroot) fdir_free(&par); return dimg_fail(DIMG_EINVAL, "is a directory: %s", path); }
    fdir_free(&par);
    if (rec.size == 0 || rec.cluster == 0) {
        *data = malloc(1);
        if (!*data) return dimg_fail(DIMG_ENOMEM, "out of memory");
        *len = 0;
        return DIMG_OK;
    }
    uint32_t *ch; size_t n;
    TRY(chain_of(fs, rec.cluster, &ch, &n));
    size_t need = ((size_t)rec.size + fs->csize - 1) / fs->csize;
    if (n < need) { free(ch); return dimg_fail(DIMG_ECORRUPT, "cluster chain of %s shorter than file size", path); }
    uint8_t *buf = malloc(need * fs->csize);
    if (!buf) { free(ch); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    dimg_err e = read_chain(fs, ch, need, buf);
    free(ch);
    if (e) { free(buf); return e; }
    *data = buf; *len = rec.size;
    return DIMG_OK;
}

static dimg_err fat_write_file(dimg_fs *base, const char *path, const uint8_t *data, size_t len, time_t mtime_in) {
    fatfs *fs = base->priv;
    if (!fs->dev->writable) return dimg_fail(DIMG_EROFS, "image is read-only");
    if (len > 0xFFFFFFFFu) return dimg_fail(DIMG_ENOSPC, "FAT file size limit is 4 GiB - 1");
    fdir d;
    char *name;
    TRY(parent_dir(fs, path, &d, &name));
    ts_t now = ts_now();
    ts_t mt = mtime_in ? (ts_t){mtime_in, 0} : now;
    rec_t old;
    int has_old;
    dimg_err e = find_rec(fs, &d, name, &old, &has_old);
    uint32_t *chain = NULL;
    size_t need = (len + fs->csize - 1) / fs->csize;
    if (!e && has_old && (old.attr & ATTR_DIR)) e = dimg_fail(DIMG_EEXIST, "is a directory: %s", path);
    if (!e) {
        size_t old_len = 0;
        if (has_old && old.cluster >= 2) {
            uint32_t *oc;
            e = chain_of(fs, old.cluster, &oc, &old_len);
            if (!e) free(oc);
        }
        if (!e && need > (size_t)fs->freec + old_len) e = dimg_fail(DIMG_ENOSPC, "not enough space for %s", path);
    }
    if (!e && has_old) e = free_chain(fs, old.cluster);
    if (!e) e = fat_alloc(fs, need, &chain);
    uint32_t cluster = chain ? chain[0] : 0;
    if (!e) e = write_chain(fs, chain, need, data, len);
    if (!e) {
        if (has_old) {
            uint8_t ent[32];
            uint16_t md, mtm; uint8_t tn;
            to_dos(mt, &md, &mtm, &tn);
            memcpy(ent, old.raw, 32);
            wr16(ent + 18, md);
            wr16(ent + 20, fs->bits == 32 ? (uint16_t)(cluster >> 16) : 0);
            wr16(ent + 22, mtm); wr16(ent + 24, md); wr16(ent + 26, (uint16_t)(cluster & 0xFFFF));
            wr32(ent + 28, (uint32_t)len);
            ent[11] |= ATTR_ARCH;
            e = bdev_write(fs->dev, slot_off(fs, &d, old.slot), ent, 32);
        } else {
            e = add_entry(fs, &d, name, ATTR_ARCH, cluster, (uint32_t)len, mt, &now);
        }
    }
    if (e) {
        /*  ,     ;    */
        char msg[256];
        snprintf(msg, sizeof msg, "%s", dimg_errmsg());
        if (cluster) free_chain(fs, cluster);
        flush_meta(fs);
        e = dimg_fail(e, "%s", msg);
    } else e = flush_meta(fs);
    free(chain); free(name);
    fdir_free(&d);
    return e;
}

static dimg_err fat_mkdir(dimg_fs *base, const char *path) {
    fatfs *fs = base->priv;
    if (!fs->dev->writable) return dimg_fail(DIMG_EROFS, "image is read-only");
    fdir d;
    char *name;
    TRY(parent_dir(fs, path, &d, &name));
    rec_t r; int found;
    dimg_err e = find_rec(fs, &d, name, &r, &found);
    if (!e && found) e = dimg_fail(DIMG_EEXIST, "already exists: %s", path);
    uint32_t *ch = NULL;
    if (!e) e = fat_alloc(fs, 1, &ch);
    if (!e) {
        uint32_t c = ch[0];
        ts_t now = ts_now();
        uint8_t *buf = calloc(1, fs->csize);
        if (!buf) e = dimg_fail(DIMG_ENOMEM, "out of memory");
        else {
            uint32_t parent_cl = d.is_root ? 0 : d.cluster;
            make_dirent(fs, buf, (const uint8_t *)".          ", ATTR_DIR, 0, c, 0, now, NULL);
            make_dirent(fs, buf + 32, (const uint8_t *)"..         ", ATTR_DIR, 0, parent_cl, 0, now, NULL);
            e = bdev_write(fs->dev, clus_off(fs, c), buf, fs->csize);
            free(buf);
        }
        if (!e) e = add_entry(fs, &d, name, ATTR_DIR, c, 0, now, &now);
        if (e) {
            char msg[256];
            snprintf(msg, sizeof msg, "%s", dimg_errmsg());
            free_chain(fs, c);
            flush_meta(fs);
            e = dimg_fail(e, "%s", msg);
        } else e = flush_meta(fs);
    }
    free(ch); free(name);
    fdir_free(&d);
    return e;
}

static dimg_err fat_remove(dimg_fs *base, const char *path) {
    fatfs *fs = base->priv;
    if (!fs->dev->writable) return dimg_fail(DIMG_EROFS, "image is read-only");
    fdir d;
    rec_t rec;
    int isroot;
    TRY(lookup(fs, path, &d, &rec, &isroot));
    if (isroot) return dimg_fail(DIMG_EINVAL, "cannot remove the root directory");
    dimg_err e = DIMG_OK;
    if ((rec.attr & ATTR_DIR) && rec.cluster >= 2) {
        fdir sub;
        e = cluster_dir(fs, rec.cluster, 0, &sub);
        if (!e) {
            recvec rv;
            e = scan(fs, &sub, &rv, NULL, NULL);
            if (!e) {
                if (rv.n) e = dimg_fail(DIMG_ENOTEMPTY, "directory not empty: %s", path);
                free(rv.v);
            }
            fdir_free(&sub);
        }
    }
    for (size_t i = rec.first_slot; !e && i <= rec.slot; i++) {
        uint8_t m = 0xE5;
        e = bdev_write(fs->dev, slot_off(fs, &d, i), &m, 1);
    }
    if (!e) e = free_chain(fs, rec.cluster);
    if (!e) e = flush_meta(fs);
    fdir_free(&d);
    return e;
}

/* mtime существующей записи (каталога после add): время/дата изменения и дата доступа */
static dimg_err fat_set_mtime(dimg_fs *base, const char *path, time_t mtime) {
    fatfs *fs = base->priv;
    if (!fs->dev->writable) return dimg_fail(DIMG_EROFS, "image is read-only");
    fdir d;
    rec_t rec;
    int isroot;
    TRY(lookup(fs, path, &d, &rec, &isroot));
    if (isroot) return DIMG_OK;
    uint8_t ent[32];
    uint16_t md, mtm; uint8_t tn;
    to_dos((ts_t){mtime, 0}, &md, &mtm, &tn);
    memcpy(ent, rec.raw, 32);
    wr16(ent + 18, md);
    wr16(ent + 22, mtm); wr16(ent + 24, md);
    dimg_err e = bdev_write(fs->dev, slot_off(fs, &d, rec.slot), ent, 32);
    fdir_free(&d);
    return e;
}

static dimg_err fat_close(dimg_fs *base) {
    fatfs *fs = base->priv;
    dimg_err e = fs->dev->writable ? flush_meta(fs) : DIMG_OK;
    free(fs->fat);
    free(fs);
    return e;
}

const struct dimg_fs_ops fat_ops_ = {
    .info = fat_info, .listdir = fat_listdir, .stat = fat_stat, .read_file = fat_read_file,
    .write_file = fat_write_file, .mkdir = fat_mkdir, .remove = fat_remove, .close = fat_close,
    .set_mtime = fat_set_mtime,
};

/* ---------------------------------------------------------------- section */
typedef struct {
    int bits;
    uint32_t bps, spc, rsvd, nfats, root_ents, media, spt, heads, hidden, drive, fatsz;
    uint64_t total;
} fparams;

static dimg_err calc_fat(uint64_t total, uint32_t spc, uint32_t rsvd, uint32_t nfats, uint32_t root_secs, int bits,
                         uint32_t bps, uint64_t *fatsz, uint64_t *clusters) {
    uint64_t fz = 1;
    for (;;) {
        int64_t data = (int64_t)total - rsvd - (int64_t)(nfats * fz) - root_secs;
        if (data <= 0) { *fatsz = fz; *clusters = 0; return DIMG_OK; }
        uint64_t cl = (uint64_t)data / spc;
        uint64_t fb = ((cl + 2) * (uint64_t)bits + 7) / 8;
        uint64_t need = (fb + bps - 1) / bps;
        if (need <= fz) { *fatsz = fz; *clusters = cl; return DIMG_OK; }
        fz = need;
    }
}

static dimg_err hdd_params(uint64_t total, int fat_type, uint32_t cluster_size, uint32_t bps, fparams *out) {
    uint64_t size = total * bps;
    if (!fat_type) fat_type = size < 4ull << 20 ? 12 : size <= 512ull << 20 ? 16 : 32;
    uint32_t rsvd = fat_type == 32 ? 32 : 1;
    uint32_t root_ents = fat_type == 32 ? 0 : 512;
    uint32_t root_secs = (root_ents * 32 + bps - 1) / bps;
    static const uint32_t all_spc[] = {1, 2, 4, 8, 16, 32, 64, 128};
    uint32_t cand[16];
    size_t nc = 0;
    if (cluster_size) {
        uint32_t spc = cluster_size / bps;
        if (spc * bps != cluster_size || (spc & (spc - 1)) || spc < 1 || spc > 128)
            return dimg_fail(DIMG_EINVAL, "bad cluster size %u", cluster_size);
        cand[nc++] = spc;
    } else if (fat_type == 12) {
        for (size_t i = 0; i < 8; i++) cand[nc++] = all_spc[i];
    } else {
        uint32_t spc;
        if (fat_type == 16) {
            static const struct { uint64_t lim; uint32_t s; } t[] = {{32680, 2}, {262144, 4}, {524288, 8}, {1048576, 16}, {2097152, 32}, {4194304, 64}};
            spc = 128;
            for (size_t i = 0; i < 6; i++) if (total <= t[i].lim) { spc = t[i].s; break; }
        } else {
            static const struct { uint64_t lim; uint32_t s; } t[] = {{532480, 1}, {16777216, 8}, {33554432, 16}, {67108864, 32}};
            spc = 64;
            for (size_t i = 0; i < 4; i++) if (total <= t[i].lim) { spc = t[i].s; break; }
        }
        cand[nc++] = spc;
        for (int i = 7; i >= 0; i--) if (all_spc[i] < spc) cand[nc++] = all_spc[i];
        for (int i = 0; i < 8; i++) if (all_spc[i] > spc) cand[nc++] = all_spc[i];
    }
    uint64_t lo = fat_type == 12 ? 1 : fat_type == 16 ? 4085 : 65525;
    uint64_t hi = fat_type == 12 ? 4084 : fat_type == 16 ? 65524 : 0x0FFFFFF5;
    for (size_t i = 0; i < nc; i++) {
        uint64_t fz, cl;
        calc_fat(total, cand[i], rsvd, 2, root_secs, fat_type, bps, &fz, &cl);
        if (cl >= lo && cl <= hi) {
            memset(out, 0, sizeof *out);
            out->bits = fat_type; out->spc = cand[i]; out->rsvd = rsvd; out->nfats = 2;
            out->root_ents = root_ents; out->total = total; out->fatsz = (uint32_t)fz;
            return DIMG_OK;
        }
    }
    return dimg_fail(DIMG_EINVAL, "cannot create FAT%d on %" PRIu64 " bytes (cluster count out of range)", fat_type, size);
}

static dimg_err write_new_fs(bdev_t *dev, const fparams *p, const char *label, uint32_t serial) {
    uint32_t bps = p->bps;
    int bits = p->bits;
    uint32_t root_secs = (p->root_ents * 32 + bps - 1) / bps;
    uint64_t meta_secs = p->rsvd + (uint64_t)p->nfats * p->fatsz + root_secs;
    uint64_t zero_len = (meta_secs + (bits == 32 ? p->spc : 0)) * bps;
    {
        static const uint8_t z[1 << 16];
        for (uint64_t off = 0; off < zero_len;) {
            size_t k = zero_len - off > sizeof z ? sizeof z : (size_t)(zero_len - off);
            TRY(bdev_write(dev, off, z, k));
            off += k;
        }
    }
    uint64_t total = p->total;
    uint8_t bs[512];
    memset(bs, 0, sizeof bs);
    static const uint8_t jmp32[3] = {0xEB, 0x58, 0x90}, jmp16[3] = {0xEB, 0x3C, 0x90};
    memcpy(bs, bits == 32 ? jmp32 : jmp16, 3);
    memcpy(bs + 3, "MSWIN4.1", 8);
    uint32_t tot16 = (bits != 32 && total < 0x10000) ? (uint32_t)total : 0;
    uint32_t tot32 = tot16 ? 0 : (uint32_t)total;
    wr16(bs + 11, (uint16_t)bps); bs[13] = (uint8_t)p->spc; wr16(bs + 14, (uint16_t)p->rsvd);
    bs[16] = (uint8_t)p->nfats; wr16(bs + 17, (uint16_t)p->root_ents); wr16(bs + 19, (uint16_t)tot16);
    bs[21] = (uint8_t)p->media; wr16(bs + 22, bits == 32 ? 0 : (uint16_t)p->fatsz);
    wr16(bs + 24, (uint16_t)p->spt); wr16(bs + 26, (uint16_t)p->heads); wr32(bs + 28, p->hidden); wr32(bs + 32, tot32);
    char lbl[12];
    snprintf(lbl, sizeof lbl, "%-11s", label[0] ? label : "NO NAME");
    char fst[9];
    snprintf(fst, sizeof fst, "FAT%-5d", bits);
    size_t sig, code_off;
    if (bits == 32) {
        wr32(bs + 36, p->fatsz); wr16(bs + 40, 0); wr16(bs + 42, 0); wr32(bs + 44, 2); wr16(bs + 48, 1); wr16(bs + 50, 6);
        sig = 64; code_off = 90;
    } else { sig = 36; code_off = 62; }
    bs[sig] = (uint8_t)p->drive; bs[sig + 1] = 0; bs[sig + 2] = 0x29;
    wr32(bs + sig + 3, serial);
    memcpy(bs + sig + 7, lbl, 11);
    memcpy(bs + sig + 18, fst, 8);
    /*  -   mkfs.fat */
    {
        uint8_t *c = bs + code_off;
        uint16_t msg = (uint16_t)(0x7C00 + code_off + 29);
        static const uint8_t a[] = {0x0e, 0x1f, 0xbe};
        static const uint8_t b[] = {0xac, 0x22, 0xc0, 0x74, 0x0b, 0x56, 0xb4, 0x0e, 0xbb, 0x07, 0x00, 0xcd, 0x10,
                                    0x5e, 0xeb, 0xf0, 0x32, 0xe4, 0xcd, 0x16, 0xcd, 0x19, 0xeb, 0xfe};
        memcpy(c, a, 3); wr16(c + 3, msg); memcpy(c + 5, b, sizeof b);
        memcpy(c + 29, BOOT_MSG, sizeof BOOT_MSG); /*   0 */
    }
    bs[510] = 0x55; bs[511] = 0xAA;
    TRY(bdev_write(dev, 0, bs, 512));

    uint8_t fat[16] = {0};
    if (bits == 12) {
        uint32_t v = 0xF00 | p->media;
        fat[0] = (uint8_t)(v & 0xFF); fat[1] = (uint8_t)(((v >> 8) & 0x0F) | 0xF0); fat[2] = 0xFF;
    } else if (bits == 16) {
        wr16(fat, (uint16_t)(0xFF00 | p->media)); wr16(fat + 2, 0xFFFF);
    } else {
        wr32(fat, 0x0FFFFF00 | p->media); wr32(fat + 4, 0x0FFFFFFF); wr32(fat + 8, 0x0FFFFFFF);
    }
    for (uint32_t i = 0; i < p->nfats; i++) TRY(bdev_write(dev, ((uint64_t)p->rsvd + (uint64_t)i * p->fatsz) * bps, fat, 16));

    uint64_t clusters = (total - meta_secs) / p->spc;
    uint64_t root_off;
    if (bits == 32) {
        uint8_t fi[512];
        memset(fi, 0, sizeof fi);
        wr32(fi, 0x41615252); wr32(fi + 484, 0x61417272); wr32(fi + 488, (uint32_t)(clusters - 1));
        wr32(fi + 492, 3); wr32(fi + 496, 0); wr32(fi + 508, 0xAA550000);
        TRY(bdev_write(dev, 1ull * bps, fi, 512));
        TRY(bdev_write(dev, 6ull * bps, bs, 512));
        TRY(bdev_write(dev, 7ull * bps, fi, 512));
        root_off = meta_secs * bps;
    } else root_off = ((uint64_t)p->rsvd + (uint64_t)p->nfats * p->fatsz) * bps;
    if (label[0]) {
        uint8_t e[32];
        memset(e, 0, 32);
        snprintf((char *)e, 12, "%-11s", label);
        e[11] = ATTR_VOLID;
        uint16_t d, t; uint8_t tn;
        to_dos(ts_now(), &d, &t, &tn);
        wr16(e + 22, t); wr16(e + 24, d);
        TRY(bdev_write(dev, root_off, e, 32));
    }
    return bdev_flush(dev);
}

static void norm_label(const char *in, char out[12]) {
    uint32_t *cps; size_t n;
    char tmp[64];
    size_t k = 0;
    cps = u8_to_cps(in ? in : "", &n);
    out[0] = 0;
    if (!cps) return;
    size_t a = 0, b = n;
    while (a < b && (cps[a] == ' ' || (cps[a] >= 9 && cps[a] <= 13))) a++;
    while (b > a && (cps[b - 1] == ' ' || (cps[b - 1] >= 9 && cps[b - 1] <= 13))) b--;
    for (size_t i = a; i < b && k < 11; i++) {
        uint32_t c = cps[i] < 0x80 && cps[i] >= 'a' && cps[i] <= 'z' ? cps[i] - 32 : cps[i];
        tmp[k++] = (c >= 0x20 && c < 0x7F && !strchr(SHORT_BAD, (int)c)) ? (char)c : '_';
    }
    memcpy(out, tmp, k);
    out[k] = 0;
    free(cps);
}

static dimg_err parse_floppy(const char *val, int by_size, bdev_t *dev, unsigned *kb_out) {
    long kb = -1;
    if (by_size) {
        for (size_t i = 0; i < NPRESETS; i++)
            if ((uint64_t)PRESETS[i].total * 512 == dev->size) { kb = PRESETS[i].kb; break; }
        if (kb < 0) return dimg_fail(DIMG_EINVAL, "device size does not match any floppy format");
    } else {
        char s[64];
        size_t n = 0;
        while (*val == ' ') val++;
        for (; *val && n < sizeof s - 1; val++) s[n++] = (char)toupper((unsigned char)*val);
        s[n] = 0;
        while (n && (s[n - 1] == ' ' || s[n - 1] == 'B')) s[--n] = 0;
        char last = n ? s[n - 1] : 0;
        char *end;
        if (last == 'K' || last == 'M') s[--n] = 0;
        double v = strtod(s, &end);
        if (!n || *end) return dimg_fail(DIMG_EINVAL, "bad floppy format '%s'", val);
        if (last == 'K') kb = (long)v;
        else if (last == 'M') kb = (long)(v * 1000 + 0.5);
        else kb = v < 10 ? (long)(v * 1000 + 0.5) : (long)v;
    }
    for (size_t i = 0; i < NPRESETS; i++)
        if ((long)PRESETS[i].kb == kb) { *kb_out = PRESETS[i].kb; return DIMG_OK; }
    return dimg_fail(DIMG_EINVAL, "unknown floppy format; known: 360 720 1200 1440 2880 KiB");
}

static uint32_t random_serial(void) {
    uint32_t v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, 4, 1, f) != 1) v = 0;
        fclose(f);
    }
    if (!v) v = (uint32_t)time(NULL) ^ (uint32_t)clock() * 2654435761u;
    return v;
}

static dimg_err fat_format(bdev_t *dev, const char *label_in, const char *opts, dimg_fs **out) {
    int fat_type = 0, floppy_set = 0, floppy_auto = 0;
    uint32_t cluster = 0;
    char floppy_val[64] = "";
    if (opts && *opts) {
        char *o = strdup(opts), *save = NULL;
        if (!o) return dimg_fail(DIMG_ENOMEM, "out of memory");
        for (char *tok = strtok_r(o, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            char *eq = strchr(tok, '=');
            const char *k = tok, *v = "";
            if (eq) { *eq = 0; v = eq + 1; }
            if (!strcmp(k, "fat_type")) {
                if (!strncasecmp(v, "fat", 3)) v += 3;
                fat_type = atoi(v);
                if (fat_type != 12 && fat_type != 16 && fat_type != 32) { free(o); return dimg_fail(DIMG_EINVAL, "unsupported FAT type '%s'", v); }
            } else if (!strcmp(k, "cluster") || !strcmp(k, "cluster_size")) {
                char *end;
                unsigned long n = strtoul(v, &end, 10);
                if (*end == 'k' || *end == 'K') { n *= 1024; end++; }
                if (*end || !n) { free(o); return dimg_fail(DIMG_EINVAL, "bad cluster size '%s'", v); }
                cluster = (uint32_t)n;
            } else if (!strcmp(k, "floppy")) {
                if (!*v || !strcasecmp(v, "true") || !strcasecmp(v, "auto") || !strcasecmp(v, "yes")) floppy_auto = 1;
                else if (!strcasecmp(v, "false") || !strcasecmp(v, "no") || !strcmp(v, "0")) { floppy_set = -1; continue; }
                else snprintf(floppy_val, sizeof floppy_val, "%s", v);
                floppy_set = 1;
            } else { free(o); return dimg_fail(DIMG_EINVAL, "unknown format option '%s'", k); }
        }
        free(o);
    }
    const uint32_t bps = 512;
    unsigned kb = 0;
    int use_floppy = 0;
    if (floppy_set == 1) {
        TRY(parse_floppy(floppy_val, floppy_auto, dev, &kb));
        use_floppy = 1;
    } else if (floppy_set == 0 && !cluster && (fat_type == 0 || fat_type == 12)) {
        for (size_t i = 0; i < NPRESETS; i++)
            if (dev->size == (uint64_t)PRESETS[i].total * bps) { kb = PRESETS[i].kb; use_floppy = 1; }
    }
    fparams p;
    memset(&p, 0, sizeof p);
    if (use_floppy) {
        const preset_t *ps = NULL;
        for (size_t i = 0; i < NPRESETS; i++) if (PRESETS[i].kb == kb) ps = &PRESETS[i];
        if ((uint64_t)ps->total * bps > dev->size) return dimg_fail(DIMG_EINVAL, "device too small for %uK floppy", kb);
        p.bits = 12; p.bps = bps; p.spc = ps->spc; p.rsvd = 1; p.nfats = 2; p.root_ents = ps->root;
        p.total = ps->total; p.media = ps->media; p.fatsz = ps->fatsz; p.spt = ps->spt; p.heads = ps->heads;
        p.hidden = 0; p.drive = 0x00;
    } else {
        uint64_t total = dev->size / bps;
        if (total > 0xFFFFFFFFull) total = 0xFFFFFFFFull;
        TRY(hdd_params(total, fat_type, cluster, bps, &p));
        p.bps = bps; p.media = 0xF8; p.spt = 63; p.heads = 255; p.hidden = (uint32_t)(bdev_base_offset(dev) / bps); p.drive = 0x80;
    }
    char label[12];
    norm_label(label_in, label);
    TRY(write_new_fs(dev, &p, label, random_serial()));
    return fat_open(dev, out);
}

const dimg_fs_driver dimg_fat_driver = {
    .name = "fat",
    .probe = fat_probe,
    .open = fat_open,
    .format = fat_format,
};
