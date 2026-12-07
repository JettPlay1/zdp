/* ISO 9660 + Joliet */
#define _POSIX_C_SOURCE 200809L
#include "diskimg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SS 2048u
#define MAX_EXTENT 0xFFFFF800ull
#define MAX_DEPTH 8
#define JOLIET_MAX 64 /* единиц UTF-16 в имени Joliet */

#define TRY(x) do { dimg_err e_ = (x); if (e_) return e_; } while (0)

/* ------------------------------------------------------------------ Rock Ridge / CRC */

#define RR_ID "RRIP_1991A"
#define RR_DES "ROCK RIDGE INTERCHANGE PROTOCOL"
#define RR_SRC "DISKIMG"
#define RR_ROOT_LEN (7 + 8 + sizeof RR_ID - 1 + sizeof RR_DES - 1 + sizeof RR_SRC - 1)

static size_t rr_root(uint8_t *o) {
    static const uint8_t sp[7] = {'S', 'P', 7, 1, 0xBE, 0xEF, 0};
    size_t li = sizeof RR_ID - 1, ld = sizeof RR_DES - 1, ls = sizeof RR_SRC - 1;
    memcpy(o, sp, 7);
    uint8_t *e = o + 7;
    e[0] = 'E'; e[1] = 'R'; e[2] = (uint8_t)(8 + li + ld + ls); e[3] = 1;
    e[4] = (uint8_t)li; e[5] = (uint8_t)ld; e[6] = (uint8_t)ls; e[7] = 1;
    memcpy(e + 8, RR_ID, li); memcpy(e + 8 + li, RR_DES, ld); memcpy(e + 8 + li + ld, RR_SRC, ls);
    return RR_ROOT_LEN;
}

static size_t rr_nm_len(const char *name) {
    size_t n = strlen(name);
    return 5 + (n > 250 ? 250 : n);
}

static size_t rr_nm(const char *name, uint8_t *o) {
    size_t n = strlen(name);
    if (n > 250) n = 250;
    o[0] = 'N'; o[1] = 'M'; o[2] = (uint8_t)(5 + n); o[3] = 1; o[4] = 0;
    memcpy(o + 5, name, n);
    return 5 + n;
}

static uint32_t crc32_buf(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ utf helpers */

static size_t u8_next(const char *s, uint32_t *cp) {
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) { *cp = p[0]; return p[0] ? 1 : 0; }
    if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *cp = (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F); return 2;
    }
    if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *cp = (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F); return 3;
    }
    if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *cp = (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12 |
              (uint32_t)(p[2] & 0x3F) << 6 | (p[3] & 0x3F);
        return 4;
    }
    *cp = 0xFFFD;
    return 1;
}

static size_t u8_put(uint32_t cp, char *o) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | cp >> 6); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | cp >> 12); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F)); return 3;
    }
    o[0] = (char)(0xF0 | cp >> 18); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* длина в единицах UTF-16 */
static size_t u16_count(const char *s) {
    size_t n = 0; uint32_t cp; size_t k;
    while ((k = u8_next(s, &cp)) != 0) { s += k; n += cp >= 0x10000 ? 2 : 1; }
    return n;
}

/* UTF-8 -> UTF-16 (host units); возвращает число единиц */
static size_t to_u16(const char *s, uint16_t *o, size_t cap) {
    size_t n = 0; uint32_t cp; size_t k;
    while ((k = u8_next(s, &cp)) != 0) {
        s += k;
        if (cp >= 0x10000) {
            if (n + 2 > cap) break;
            cp -= 0x10000;
            o[n++] = (uint16_t)(0xD800 | (cp >> 10));
            o[n++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else {
            if (n + 1 > cap) break;
            o[n++] = (uint16_t)cp;
        }
    }
    return n;
}

/* UTF-16BE байты -> malloc UTF-8 */
static char *u16be_to_u8(const uint8_t *b, size_t nbytes) {
    size_t n = nbytes / 2;
    char *o = malloc(n * 3 + 1);
    if (!o) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t u = rdbe16(b + 2 * i);
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < n) {
            uint32_t l = rdbe16(b + 2 * i + 2);
            if (l >= 0xDC00 && l < 0xE000) {
                u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00);
                i++;
            } else u = 0xFFFD;
        } else if (u >= 0xD800 && u < 0xE000) u = 0xFFFD;
        w += u8_put(u, o + w);
    }
    o[w] = 0;
    return o;
}

static char *latin1_to_u8(const uint8_t *b, size_t n) {
    char *o = malloc(n * 2 + 1);
    if (!o) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < n; i++) w += u8_put(b[i], o + w);
    o[w] = 0;
    return o;
}

static uint32_t upcp(uint32_t c) {
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c < 0x80) return c;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 32;
    if (c == 0x3C2) return 0x3A3;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}

static char *make_key(const char *name) {
    size_t n = strlen(name);
    char *k = malloc(n * 2 + 1); /* upcp не удлиняет более чем на байт на символ */
    if (!k) return NULL;
    size_t w = 0; uint32_t cp; size_t m;
    while ((m = u8_next(name, &cp)) != 0) { name += m; w += u8_put(upcp(cp), k + w); }
    k[w] = 0;
    return k;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* Удалить пробельные символы по краям (на месте) */
static void trim(char *s) {
    size_t n = strlen(s), a = 0;
    while (n > 0 && strchr(" \t\n\r\v\f", s[n - 1])) n--;
    while (a < n && strchr(" \t\n\r\v\f", s[a])) a++;
    memmove(s, s + a, n - a);
    s[n - a] = 0;
}

/* ------------------------------------------------------------------ dates */

static time_t parse_dir_date(const uint8_t *b) {
    if (b[1] == 0 || b[1] > 12 || b[2] == 0 || b[2] > 31 || b[3] > 23 || b[4] > 59 || b[5] > 59) return 0;
    struct tm t; memset(&t, 0, sizeof t);
    t.tm_year = b[0]; t.tm_mon = b[1] - 1; t.tm_mday = b[2];
    t.tm_hour = b[3]; t.tm_min = b[4]; t.tm_sec = b[5]; t.tm_isdst = -1;
    time_t r = mktime(&t);
    return r == (time_t)-1 ? 0 : r;
}

static void put_dir_date(uint8_t *o, time_t tt) {
    struct tm t;
    if (tt == 0) tt = time(NULL);
    localtime_r(&tt, &t);
    int y = t.tm_year;
    o[0] = (uint8_t)(y < 0 ? 0 : y > 255 ? 255 : y);
    o[1] = (uint8_t)(t.tm_mon + 1); o[2] = (uint8_t)t.tm_mday; o[3] = (uint8_t)t.tm_hour;
    o[4] = (uint8_t)t.tm_min; o[5] = (uint8_t)t.tm_sec; o[6] = 0;
}

static time_t parse_vol_date(const uint8_t *b) {
    int allz = 1;
    int v[7]; /* Y M D h m s */
    for (int i = 0; i < 14; i++) {
        if (b[i] < '0' || b[i] > '9') return 0;
        if (b[i] != '0') allz = 0;
    }
    if (allz) return 0;
    #define D2(o) ((b[o] - '0') * 10 + (b[o + 1] - '0'))
    v[0] = D2(0) * 100 + D2(2); v[1] = D2(4); v[2] = D2(6); v[3] = D2(8); v[4] = D2(10); v[5] = D2(12);
    #undef D2
    if (v[0] < 1900 || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 59) return 0;
    struct tm t; memset(&t, 0, sizeof t);
    t.tm_year = v[0] - 1900; t.tm_mon = v[1] - 1; t.tm_mday = v[2];
    t.tm_hour = v[3]; t.tm_min = v[4]; t.tm_sec = v[5]; t.tm_isdst = -1;
    time_t r = mktime(&t);
    return r == (time_t)-1 ? 0 : r;
}

static void put_vol_date(uint8_t *o, time_t tt) {
    struct tm t;
    if (tt == 0) tt = time(NULL);
    localtime_r(&tt, &t);
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%04d%02d%02d%02d%02d%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
    memcpy(o, tmp, 14);
    o[14] = '0'; o[15] = '0'; o[16] = 0;
}

/* ------------------------------------------------------------------ model */

typedef struct { uint32_t lba; uint64_t len; } ext_t;
typedef struct node node;
struct node {
    char *name, *key;
    int is_dir;
    uint64_t size;
    time_t mtime;
    ext_t *ext; size_t next, extcap;
    uint8_t *data; int has_data;
    node **kids; size_t nkids, kidcap;
    int loaded;
    node *parent;
    int dead, is_catalog, patch_bit, mark;
    uint32_t new_lba;
    int nsidx[2];
};

typedef struct { int idx; node *n; } bootent;
typedef struct { uint32_t lba; node *n; } lbaent;

typedef struct {
    node **nodes; size_t nn, ncap;
    node *root;
    char label[256], system_id[64];
    char volume_set[256], publisher[256], preparer[256], application[256];
    uint32_t block_count;
    int joliet, rock_ridge, eltorito, joliet_names;
    uint32_t catalog_lba;
    uint8_t *sysarea;
    time_t ctime;
    int read_only, dirty, all_loaded;
    bootent *boot; size_t nboot;
    node *catalog_node;
    uint8_t catalog_raw[SS]; int has_catalog_raw;
    lbaent *bylba; size_t nbylba, bylbacap;
} isofs;

static node *node_new(isofs *I, const char *name, int is_dir, uint64_t size, time_t mtime) {
    node *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    n->name = xstrdup(name);
    n->key = make_key(name);
    if (!n->name || !n->key) { free(n->name); free(n->key); free(n); return NULL; }
    n->is_dir = is_dir; n->size = size; n->mtime = mtime;
    if (I->nn == I->ncap) {
        size_t nc = I->ncap ? I->ncap * 2 : 64;
        node **p = realloc(I->nodes, nc * sizeof *p);
        if (!p) { free(n->name); free(n->key); free(n); return NULL; }
        I->nodes = p; I->ncap = nc;
    }
    I->nodes[I->nn++] = n;
    return n;
}

static void nodes_free(isofs *I) {
    for (size_t i = 0; i < I->nn; i++) {
        node *n = I->nodes[i];
        free(n->name); free(n->key); free(n->ext); free(n->data); free(n->kids); free(n);
    }
    free(I->nodes);
    I->nodes = NULL; I->nn = I->ncap = 0;
    I->root = NULL;
    free(I->boot); I->boot = NULL; I->nboot = 0;
    free(I->bylba); I->bylba = NULL; I->nbylba = I->bylbacap = 0;
    I->catalog_node = NULL;
}

static dimg_err ext_add(node *n, uint32_t lba, uint64_t len) {
    if (n->next == n->extcap) {
        size_t nc = n->extcap ? n->extcap * 2 : 2;
        ext_t *p = realloc(n->ext, nc * sizeof *p);
        if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
        n->ext = p; n->extcap = nc;
    }
    n->ext[n->next].lba = lba; n->ext[n->next].len = len; n->next++;
    return DIMG_OK;
}

static int kid_find(node *d, const char *key) {
    for (size_t i = 0; i < d->nkids; i++)
        if (strcmp(d->kids[i]->key, key) == 0) return (int)i;
    return -1;
}

static dimg_err kid_put(node *d, node *c) {
    int i = kid_find(d, c->key);
    c->parent = d;
    if (i >= 0) { d->kids[i] = c; return DIMG_OK; }
    if (d->nkids == d->kidcap) {
        size_t nc = d->kidcap ? d->kidcap * 2 : 8;
        node **p = realloc(d->kids, nc * sizeof *p);
        if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
        d->kids = p; d->kidcap = nc;
    }
    d->kids[d->nkids++] = c;
    return DIMG_OK;
}

static void kid_del(node *d, int i) {
    memmove(d->kids + i, d->kids + i + 1, (d->nkids - (size_t)i - 1) * sizeof *d->kids);
    d->nkids--;
}

/* ------------------------------------------------------------------ probing / volume */

static int iso_probe(bdev_t *d) {
    uint8_t h[8];
    if (d->size < 17 * (uint64_t)SS) return 0;
    for (uint64_t i = 16; i < 16 + 32; i++) {
        if ((i + 1) * SS > d->size) return 0;
        if (bdev_read(d, i * SS, h, 8)) return 0;
        if (memcmp(h + 1, "CD001", 5) != 0) return 0;
        if (h[0] == 1) return 1;
        if (h[0] == 255) return 0;
    }
    return 0;
}

static node *record_to_node(isofs *I, const uint8_t *rec, const char *name) {
    uint32_t lba = rd32(rec + 2), size = rd32(rec + 10);
    node *n = node_new(I, name, (rec[25] & 2) != 0, size, parse_dir_date(rec + 18));
    if (!n) return NULL;
    if (ext_add(n, lba, size)) return NULL;
    return n;
}

static void latin1_field(const uint8_t *p, size_t n, char *dst, size_t cap) {
    char *s = latin1_to_u8(p, n);
    if (!s) { dst[0] = 0; return; }
    trim(s);
    snprintf(dst, cap, "%s", s);
    free(s);
}

static dimg_err has_susp_sp(bdev_t *dev, const uint8_t *root_rec, int *out) {
    uint64_t off = (uint64_t)rd32(root_rec + 2) * SS;
    uint8_t rec[256];
    *out = 0;
    if (off + 34 > dev->size) return DIMG_OK;
    size_t n = dev->size - off < sizeof rec ? (size_t)(dev->size - off) : sizeof rec;
    TRY(bdev_read(dev, off, rec, n));
    size_t ln = rec[0];
    if (ln < 34 || ln > n || rec[32] != 1 || rec[33] != 0) return DIMG_OK;
    const uint8_t *su = rec + 34;
    *out = ln - 34 >= 7 && su[0] == 'S' && su[1] == 'P' && su[2] == 7 && su[3] == 1 && su[4] == 0xBE && su[5] == 0xEF;
    return DIMG_OK;
}

static dimg_err load_volume(isofs *I, bdev_t *dev) {
    uint8_t *pvd = NULL, *svd = NULL, *boot = NULL;
    uint8_t *buf = malloc(SS * 3);
    dimg_err err = DIMG_OK;
    if (!buf) return dimg_fail(DIMG_ENOMEM, "out of memory");
    uint8_t *d = malloc(SS);
    if (!d) { free(buf); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    for (uint64_t i = 16; i < 16 + 64; i++) {
        if ((i + 1) * SS > dev->size) break;
        if ((err = bdev_read(dev, i * SS, d, SS))) goto out;
        if (memcmp(d + 1, "CD001", 5) != 0) break;
        uint8_t t = d[0];
        if (t == 255) break;
        if (t == 1 && !pvd) { memcpy(buf, d, SS); pvd = buf; }
        else if (t == 2 && !svd && d[88] == '%' && d[89] == '/' && (d[90] == '@' || d[90] == 'C' || d[90] == 'E')) {
            memcpy(buf + SS, d, SS); svd = buf + SS;
        } else if (t == 0 && memcmp(d + 7, "EL TORITO SPECIFICATION", 23) == 0) {
            memcpy(buf + 2 * SS, d, SS); boot = buf + 2 * SS;
        }
    }
    if (!pvd) { err = dimg_fail(DIMG_ECORRUPT, "ISO: no primary volume descriptor"); goto out; }
    if (dev->size >= 16 * (uint64_t)SS) {
        if ((err = bdev_read(dev, 0, I->sysarea, 16 * SS))) goto out;
    }
    latin1_field(pvd + 8, 32, I->system_id, sizeof I->system_id);
    latin1_field(pvd + 40, 32, I->label, sizeof I->label);
    I->block_count = rd32(pvd + 80);
    if ((rd16(pvd + 128) ? rd16(pvd + 128) : SS) != SS) {
        err = dimg_fail(DIMG_EUNSUPP, "ISO: only 2048-byte logical blocks supported"); goto out;
    }
    latin1_field(pvd + 190, 128, I->volume_set, sizeof I->volume_set);
    latin1_field(pvd + 318, 128, I->publisher, sizeof I->publisher);
    latin1_field(pvd + 446, 128, I->preparer, sizeof I->preparer);
    latin1_field(pvd + 574, 128, I->application, sizeof I->application);
    I->ctime = parse_vol_date(pvd + 813);
    I->joliet = svd != NULL;
    if (svd) {
        char *s = u16be_to_u8(svd + 40, 32);
        if (s) {
            trim(s);
            if (*s) snprintf(I->label, sizeof I->label, "%s", s);
            free(s);
        }
    }
    I->joliet_names = svd != NULL;
    const uint8_t *use = svd ? svd : pvd;
    I->root = record_to_node(I, use + 156, "");
    if (!I->root) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); goto out; }
    I->root->is_dir = 1;
    if ((err = has_susp_sp(dev, pvd + 156, &I->rock_ridge))) goto out;
    I->eltorito = boot != NULL;
    I->catalog_lba = boot ? rd32(boot + 71) : 0;
    I->all_loaded = 0;
    I->has_catalog_raw = 0;
    if (I->eltorito && (uint64_t)I->catalog_lba * SS + SS <= dev->size) {
        if ((err = bdev_read(dev, (uint64_t)I->catalog_lba * SS, I->catalog_raw, SS))) goto out;
        I->has_catalog_raw = 1;
    }
out:
    free(d);
    free(buf);
    return err;
}

/* ------------------------------------------------------------------ directory loading */

static char *rr_name(const uint8_t *rec, size_t rl, size_t off) {
    char *out = malloc(rl + 1);
    if (!out) return NULL;
    size_t w = 0, i = off;
    while (i + 4 <= rl) {
        size_t l = rec[i + 2];
        if (l < 4) break;
        if (rec[i] == 'N' && rec[i + 1] == 'M' && i + 4 < rl && !(rec[i + 4] & 6)) {
            size_t s = i + 5, e = i + l;
            if (e > rl) e = rl;
            if (e > s) { memcpy(out + w, rec + s, e - s); w += e - s; }
        }
        i += l;
    }
    out[w] = 0;
    return out;
}

static dimg_err load_children(isofs *I, bdev_t *dev, node *n) {
    if (n->loaded) return DIMG_OK;
    if (n->next == 0) { n->loaded = 1; return DIMG_OK; }
    uint64_t lba = n->ext[0].lba, size = n->ext[0].len;
    if (lba * SS + size > dev->size) size = dev->size > lba * SS ? dev->size - lba * SS : 0;
    uint8_t *d = malloc(size ? size : 1);
    if (!d) return dimg_fail(DIMG_ENOMEM, "out of memory");
    dimg_err err = size ? bdev_read(dev, lba * SS, d, size) : DIMG_OK;
    if (err) { free(d); return err; }
    size_t pos = 0;
    node *pending = NULL;
    while (pos < size) {
        uint8_t ln = d[pos];
        if (ln == 0) { pos = (pos / SS + 1) * SS; continue; }
        size_t rl = ln < size - pos ? ln : size - pos;
        const uint8_t *rec = d + pos;
        pos += ln;
        if (rl < 34) break;
        size_t idlen = rec[32];
        if (33 + idlen > rl) idlen = rl - 33;
        const uint8_t *ident = rec + 33;
        if (idlen == 1 && (ident[0] == 0 || ident[0] == 1)) continue;
        uint8_t flags = rec[25];
        if (flags & 4) continue;
        char *name;
        if (I->joliet_names) {
            name = u16be_to_u8(ident, idlen);
        } else {
            name = latin1_to_u8(ident, idlen);
            char *rr = rr_name(rec, rl, 33 + idlen + (idlen % 2 == 0 ? 1 : 0));
            if (rr && *rr) { free(name); name = rr; }
            else free(rr);
        }
        if (!name) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
        size_t nl = strlen(name), k = nl;
        while (k > 0 && name[k - 1] >= '0' && name[k - 1] <= '9') k--;
        if (k < nl && k > 0 && name[k - 1] == ';') { name[k - 1] = 0; nl = k - 1; }
        if (nl > 1 && name[nl - 1] == '.') name[--nl] = 0;
        if (pending && strcmp(pending->name, name) == 0) {
            free(name);
            uint32_t el = rd32(rec + 10);
            if ((err = ext_add(pending, rd32(rec + 2), el))) break;
            pending->size += el;
            if (!(flags & 0x80)) pending = NULL;
            continue;
        }
        node *c = record_to_node(I, rec, name);
        free(name);
        if (!c) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
        if (flags & 0x80) pending = c;
        if ((err = kid_put(n, c))) break;
    }
    free(d);
    if (err) { n->nkids = 0; return err; }
    n->loaded = 1;
    return DIMG_OK;
}

typedef struct { isofs *I; bdev_t *dev; } ctx_t;

static dimg_err resolve_parts(isofs *I, bdev_t *dev, char **parts, size_t np, node **out) {
    node *n = I->root;
    for (size_t i = 0; i < np; i++) {
        if (!n->is_dir) return dimg_fail(DIMG_ENOTFOUND, "not found: %s", parts[i]);
        TRY(load_children(I, dev, n));
        char *k = make_key(parts[i]);
        if (!k) return dimg_fail(DIMG_ENOMEM, "out of memory");
        int j = kid_find(n, k);
        free(k);
        if (j < 0) return dimg_fail(DIMG_ENOTFOUND, "not found: %s", parts[i]);
        n = n->kids[j];
    }
    *out = n;
    return DIMG_OK;
}

/* path -> malloc компоненты */
static dimg_err split(const char *path, char ***parts, size_t *np, char **buf) {
    size_t len = strlen(path);
    char *b = malloc(len + 1);
    char **p = malloc((len / 2 + 2) * sizeof *p);
    if (!b || !p) { free(b); free(p); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    memcpy(b, path, len + 1);
    size_t n = 0; char *s = b;
    for (size_t i = 0; i <= len; i++) {
        if (b[i] == '/' || b[i] == '\\' || b[i] == 0) {
            int end = b[i] == 0;
            b[i] = 0;
            if (*s) p[n++] = s;
            s = b + i + 1;
            if (end) break;
        }
    }
    *parts = p; *np = n; *buf = b;
    return DIMG_OK;
}

static dimg_err resolve(isofs *I, bdev_t *dev, const char *path, node **out) {
    char **p, *b; size_t np;
    TRY(split(path, &p, &np, &b));
    dimg_err e = resolve_parts(I, dev, p, np, out);
    if (e == DIMG_ENOTFOUND) dimg_fail(e, "not found: %s", path);
    free(p); free(b);
    return e;
}

/* ------------------------------------------------------------------ boot / load_all */

static node *bylba_find(isofs *I, uint32_t lba) {
    for (size_t i = 0; i < I->nbylba; i++)
        if (I->bylba[i].lba == lba) return I->bylba[i].n;
    return NULL;
}

static dimg_err bylba_add(isofs *I, uint32_t lba, node *n) {
    if (I->nbylba == I->bylbacap) {
        size_t nc = I->bylbacap ? I->bylbacap * 2 : 64;
        lbaent *p = realloc(I->bylba, nc * sizeof *p);
        if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
        I->bylba = p; I->bylbacap = nc;
    }
    I->bylba[I->nbylba].lba = lba; I->bylba[I->nbylba].n = n; I->nbylba++;
    return DIMG_OK;
}

static dimg_err prepare_boot(isofs *I, bdev_t *dev) {
    if (!(I->eltorito && I->has_catalog_raw)) return DIMG_OK;
    const uint8_t *cat = I->catalog_raw;
    node *cn = bylba_find(I, I->catalog_lba);
    if (!cn) {
        cn = node_new(I, "boot.catalog", 0, SS, 0);
        if (!cn) return dimg_fail(DIMG_ENOMEM, "out of memory");
    }
    cn->is_catalog = 1; cn->size = SS;
    free(cn->data); cn->data = NULL; cn->has_data = 0;
    I->catalog_node = cn;
    static const uint8_t zero[32];
    for (int i = 1; i < (int)(SS / 32); i++) {
        const uint8_t *ent = cat + i * 32;
        if (memcmp(ent, zero, 32) == 0) break;
        if (ent[0] != 0x88 && ent[0] != 0x00) continue;
        uint32_t nsect = rd16(ent + 6), rba = rd32(ent + 8);
        node *node_ = bylba_find(I, rba);
        if (!node_) {
            uint64_t size = (uint64_t)nsect * 512;
            if (size < 512) size = 512;
            uint64_t avail = dev->size > (uint64_t)rba * SS ? dev->size - (uint64_t)rba * SS : 0;
            if (size > avail) size = avail;
            node_ = node_new(I, "boot.img", 0, size, 0);
            if (!node_) return dimg_fail(DIMG_ENOMEM, "out of memory");
            TRY(ext_add(node_, rba, size));
            TRY(bylba_add(I, rba, node_));
        }
        if (!node_->has_data && node_->next && (uint64_t)rba * SS + 16 <= dev->size) {
            uint8_t head[16];
            TRY(bdev_read(dev, (uint64_t)rba * SS, head, 16));
            if (rd32(head + 8) == 16 && rd32(head + 12) == rba) node_->patch_bit = 1;
        }
        bootent *p = realloc(I->boot, (I->nboot + 1) * sizeof *p);
        if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
        I->boot = p;
        I->boot[I->nboot].idx = i; I->boot[I->nboot].n = node_; I->nboot++;
    }
    return DIMG_OK;
}

static dimg_err load_all(isofs *I, bdev_t *dev) {
    if (I->all_loaded) return DIMG_OK;
    size_t cap = 64, sp = 0;
    node **stack = malloc(cap * sizeof *stack);
    if (!stack) return dimg_fail(DIMG_ENOMEM, "out of memory");
    stack[sp++] = I->root;
    dimg_err err = DIMG_OK;
    while (sp > 0 && !err) {
        node *d = stack[--sp];
        if ((err = load_children(I, dev, d))) break;
        for (size_t i = 0; i < d->nkids && !err; i++) {
            node *c = d->kids[i];
            if (c->is_dir) {
                for (node *a = d; a; a = a->parent)
                    if (a->next && c->next && a->ext[0].lba == c->ext[0].lba) {
                        err = dimg_fail(DIMG_ECORRUPT, "ISO: directory loop"); break;
                    }
                if (err) break;
                if (sp == cap) {
                    cap *= 2;
                    node **p = realloc(stack, cap * sizeof *p);
                    if (!p) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
                    stack = p;
                }
                stack[sp++] = c;
            } else {
                uint32_t lba = c->next ? c->ext[0].lba : 0xFFFFFFFFu;
                if (!bylba_find(I, lba)) err = bylba_add(I, lba, c);
            }
        }
    }
    free(stack);
    if (err) return err;
    I->all_loaded = 1;
    return prepare_boot(I, dev);
}

/* ------------------------------------------------------------------ rebuild */

typedef struct {
    uint8_t *id; size_t idlen;
    node *c;
    char k1[48], k2[16];
    int k3;
} item;

typedef struct {
    node *n;
    int pidx;
    item *items; size_t nitems;
    uint8_t *ident; size_t idlen;
    uint32_t lba, size;
} dinfo;

typedef struct { dinfo *d; size_t n, cap; } ns_t;

static int cmp_key(const void *a, const void *b) {
    return strcmp((*(node *const *)a)->key, (*(node *const *)b)->key);
}

static void ns_free(ns_t *ns) {
    for (size_t i = 0; i < ns->n; i++) {
        for (size_t j = 0; j < ns->d[i].nitems; j++) free(ns->d[i].items[j].id);
        free(ns->d[i].items); free(ns->d[i].ident);
    }
    free(ns->d);
    memset(ns, 0, sizeof *ns);
}

static void sanitize(const char *s, int allow_space, char *out, size_t cap) {
    size_t w = 0; uint32_t cp; size_t k;
    while ((k = u8_next(s, &cp)) != 0 && w + 1 < cap) {
        s += k;
        uint32_t u = upcp(cp);
        char c = '_';
        if ((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_' || (allow_space && u == ' ')) c = (char)u;
        out[w++] = c;
    }
    out[w] = 0;
}

static int cmp_item_iso(const void *a, const void *b) {
    const item *x = a, *y = b;
    int r = strcmp(x->k1, y->k1);
    if (r) return r;
    r = strcmp(x->k2, y->k2);
    if (r) return r;
    return x->k3 - y->k3;
}

static int cmp_item_jol(const void *a, const void *b) {
    const item *x = a, *y = b;
    size_t n = x->idlen < y->idlen ? x->idlen : y->idlen;
    int r = memcmp(x->id, y->id, n);
    if (r) return r;
    return x->idlen < y->idlen ? -1 : x->idlen > y->idlen;
}

static void padk(char *dst, size_t cap, const char *s, size_t w) {
    size_t n = strlen(s);
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    while (n < w && n + 1 < cap) dst[n++] = ' ';
    dst[n] = 0;
}

static dimg_err make_items(dinfo *di, int joliet) {
    node *dn = di->n;
    size_t nk = dn->nkids;
    di->items = calloc(nk ? nk : 1, sizeof(item));
    if (!di->items) return dimg_fail(DIMG_ENOMEM, "out of memory");
    di->nitems = nk;
    node **sorted = malloc((nk ? nk : 1) * sizeof *sorted);
    char (*used)[48] = malloc((nk ? nk : 1) * sizeof *used);
    if (!sorted || !used) { free(sorted); free(used); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    if (nk) memcpy(sorted, dn->kids, nk * sizeof *sorted);
    qsort(sorted, nk, sizeof *sorted, cmp_key);
    dimg_err err = DIMG_OK;
    for (size_t i = 0; i < nk; i++) {
        node *c = sorted[i];
        item *it = &di->items[i];
        it->c = c;
        if (joliet) {
            uint16_t u[64];
            size_t n = to_u16(c->name, u, 64);
            it->id = malloc(n * 2 + 1);
            if (!it->id) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
            for (size_t j = 0; j < n; j++) wrbe16(it->id + 2 * j, u[j]);
            it->idlen = n * 2;
            continue;
        }
        char base[300], ext[300], tmp[300], b8[16], e3[8];
        const char *nm = c->name;
        ext[0] = 0;
        if (c->is_dir) {
            sanitize(nm, 0, tmp, sizeof tmp);
            snprintf(b8, sizeof b8, "%.8s", tmp);
            if (!b8[0]) strcpy(b8, "_");
        } else {
            const char *dot = strrchr(nm, '.');
            size_t bl = dot ? (size_t)(dot - nm) : strlen(nm);
            const char *es = dot ? dot + 1 : "";
            if (bl == 0 && *es) { /* ".bashrc" */
                snprintf(base, sizeof base, "%s", es);
                ext[0] = 0;
            } else {
                snprintf(base, sizeof base, "%.*s", (int)bl, nm);
                snprintf(ext, sizeof ext, "%s", es);
            }
            sanitize(base, 0, tmp, sizeof tmp);
            snprintf(b8, sizeof b8, "%.8s", tmp);
            if (!b8[0]) strcpy(b8, "_");
            sanitize(ext, 0, tmp, sizeof tmp);
            snprintf(e3, sizeof e3, "%.3s", tmp);
        }
        if (c->is_dir) e3[0] = 0;
        char cb[32], cand[48];
        snprintf(cb, sizeof cb, "%s", b8);
        snprintf(cand, sizeof cand, "%s.%s", cb, e3);
        int k = 0;
        for (;;) {
            int hit = 0;
            for (size_t j = 0; j < i; j++) if (strcmp(used[j], cand) == 0) { hit = 1; break; }
            if (!hit) break;
            char suf[16];
            k++;
            snprintf(suf, sizeof suf, "~%d", k);
            int keep = 8 - (int)strlen(suf);
            if (keep < 0) keep = 0;
            if ((size_t)keep > strlen(b8)) keep = (int)strlen(b8);
            snprintf(cb, sizeof cb, "%.*s%s", keep, b8, suf);
            snprintf(cand, sizeof cand, "%s.%s", cb, e3);
        }
        snprintf(used[i], sizeof used[i], "%s", cand);
        char ident[sizeof cb + sizeof e3 + 3]; /* "cb.e3;1" */
        if (c->is_dir) snprintf(ident, sizeof ident, "%s", cb);
        else snprintf(ident, sizeof ident, "%s.%s;1", cb, e3);
        it->idlen = strlen(ident);
        it->id = malloc(it->idlen + 1);
        if (!it->id) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
        memcpy(it->id, ident, it->idlen + 1);
        if (c->is_dir) { padk(it->k1, sizeof it->k1, ident, 8); it->k2[0] = 0; it->k3 = 0; }
        else {
            char s[sizeof cb + sizeof e3 + 1];
            snprintf(s, sizeof s, "%s.%s", cb, e3);
            char *dot = strchr(s, '.');
            *dot = 0;
            padk(it->k1, sizeof it->k1, s, 8);
            padk(it->k2, sizeof it->k2, dot + 1, 3);
            it->k3 = 1;
        }
    }
    free(sorted); free(used);
    if (err) return err;
    qsort(di->items, nk, sizeof(item), joliet ? cmp_item_jol : cmp_item_iso);
    return DIMG_OK;
}

static dimg_err build_ns(isofs *I, int joliet, ns_t *ns) {
    int w = joliet ? 1 : 0;
    ns->cap = 16;
    ns->d = calloc(ns->cap, sizeof(dinfo));
    if (!ns->d) return dimg_fail(DIMG_ENOMEM, "out of memory");
    ns->d[0].n = I->root; ns->d[0].pidx = 0;
    I->root->nsidx[w] = 0;
    ns->n = 1;
    for (size_t qi = 0; qi < ns->n; qi++) {
        TRY(make_items(&ns->d[qi], joliet));
        dinfo *di = &ns->d[qi];
        for (size_t j = 0; j < di->nitems; j++) {
            node *c = di->items[j].c;
            if (!c->is_dir) continue;
            if (ns->n == ns->cap) {
                ns->cap *= 2;
                dinfo *p = realloc(ns->d, ns->cap * sizeof *p);
                if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
                ns->d = p; di = &ns->d[qi];
                memset(ns->d + ns->n, 0, (ns->cap - ns->n) * sizeof *p);
            }
            dinfo *nd = &ns->d[ns->n];
            nd->n = c; nd->pidx = (int)qi + 1;
            nd->ident = malloc(di->items[j].idlen + 1);
            if (!nd->ident) return dimg_fail(DIMG_ENOMEM, "out of memory");
            memcpy(nd->ident, di->items[j].id, di->items[j].idlen);
            nd->idlen = di->items[j].idlen;
            c->nsidx[w] = (int)ns->n;
            ns->n++;
        }
    }
    ns->d[0].ident = malloc(1);
    if (!ns->d[0].ident) return dimg_fail(DIMG_ENOMEM, "out of memory");
    ns->d[0].ident[0] = 0; ns->d[0].idlen = 1;
    return DIMG_OK;
}

static size_t rec_len(size_t idlen) { size_t n = 33 + idlen; return n + (n & 1); }
static size_t rec_len_su(size_t idlen, size_t sulen) { size_t n = rec_len(idlen) + sulen; return n + (n & 1); }

static uint32_t dir_size(const dinfo *di, int joliet, int is_root) {
    uint32_t sectors = 1; size_t used = 0;
    for (size_t k = 0; k < di->nitems + 2; k++) {
        size_t cnt = 1, rl;
        if (k == 0) rl = rec_len_su(1, !joliet && is_root ? RR_ROOT_LEN : 0);
        else if (k == 1) rl = rec_len(1);
        else {
            const item *it = &di->items[k - 2];
            rl = rec_len_su(it->idlen, joliet ? 0 : rr_nm_len(it->c->name));
            if (!it->c->is_dir && it->c->size != 0) cnt = (size_t)((it->c->size + MAX_EXTENT - 1) / MAX_EXTENT);
        }
        for (size_t r = 0; r < cnt; r++) {
            if (used + rl > SS) { sectors++; used = 0; }
            used += rl;
        }
    }
    return sectors * SS;
}

static size_t make_rec(uint8_t *o, const uint8_t *ident, size_t idlen, int is_dir, uint32_t lba,
                       uint32_t size, time_t mt, int multi, const uint8_t *su, size_t sulen) {
    size_t ln = rec_len_su(idlen, sulen);
    memset(o, 0, ln);
    if (sulen) memcpy(o + rec_len(idlen), su, sulen);
    o[0] = (uint8_t)ln;
    wr32(o + 2, lba); wrbe32(o + 6, lba);
    wr32(o + 10, size); wrbe32(o + 14, size);
    put_dir_date(o + 18, mt);
    o[25] = (uint8_t)((is_dir ? 2 : 0) | (multi ? 0x80 : 0));
    wr16(o + 28, 1); wrbe16(o + 30, 1);
    o[32] = (uint8_t)idlen;
    memcpy(o + 33, ident, idlen);
    return ln;
}

static void both32(uint8_t *o, uint32_t v) { wr32(o, v); wrbe32(o + 4, v); }
static void both16(uint8_t *o, uint16_t v) { wr16(o, v); wrbe16(o + 2, v); }

static dimg_err put(FILE *f, uint64_t lba, const void *d, size_t n) {
    if (fseeko(f, (off_t)(lba * SS), SEEK_SET) != 0 || (n && fwrite(d, 1, n, f) != n))
        return dimg_fail(DIMG_EIO, "temp file write failed");
    return DIMG_OK;
}

typedef struct {
    uint32_t pt_lba[2][2];
    uint32_t pt_size[2];
    uint32_t pvd_lba, boot_lba, svd_lba, term_lba, total;
    int eltorito;
    int gpt; uint32_t gpt_hsize, gpt_n, gpt_esz, gpt_esec; /* isohybrid GPT в системной области */
} layout_t;

/* ------------------------------------------------------------------ isohybrid system area */

static int old_end(const isofs *I, const bdev_t *dev, uint64_t v) {
    return v == (uint64_t)I->block_count * 4 || v == dev->size / 512;
}

static int gpt_geometry(const isofs *I, const bdev_t *dev, layout_t *L) {
    const uint8_t *sa = I->sysarea;
    if (sa[510] != 0x55 || sa[511] != 0xAA || memcmp(sa + 512, "EFI PART", 8) != 0) return 0;
    uint32_t hsize = rd32(sa + 524);
    uint64_t my = rd32(sa + 536) | (uint64_t)rd32(sa + 540) << 32;
    uint64_t alt = rd32(sa + 544) | (uint64_t)rd32(sa + 548) << 32;
    uint64_t elba = rd32(sa + 584) | (uint64_t)rd32(sa + 588) << 32;
    uint32_t n = rd32(sa + 592), esz = rd32(sa + 596);
    if (hsize < 92 || hsize > 512 || my != 1 || esz < 128 || esz % 8 || n == 0 || n > 4096) return 0;
    if (elba < 2 || elba * 512 + (uint64_t)n * esz > 16 * (uint64_t)SS || !old_end(I, dev, alt + 1)) return 0;
    L->gpt = 1; L->gpt_hsize = hsize; L->gpt_n = n; L->gpt_esz = esz;
    L->gpt_esec = (uint32_t)(((uint64_t)n * esz + 511) / 512);
    return 1;
}


/* old -> new (в 512-байтных секторах) для boot-образов El Torito; 1, если найдено */
static int boot_remap(const isofs *I, uint64_t old, uint64_t *out) {
    for (size_t b = 0; b < I->nboot; b++) {
        uint64_t o = (uint64_t)rd32(I->catalog_raw + I->boot[b].idx * 32 + 8) * 4;
        if (o == old) { *out = (uint64_t)I->boot[b].n->new_lba * 4; return 1; }
    }
    return 0;
}

static void gpt_header(const uint8_t *src, uint8_t *h, const layout_t *L, uint64_t my, uint64_t alt,
                       uint64_t elba, uint64_t lu, uint32_t ecrc) {
    memcpy(h, src, L->gpt_hsize);
    memset(h + 16, 0, 4);
    wr64(h + 24, my); wr64(h + 32, alt); wr64(h + 48, lu); wr64(h + 72, elba);
    wr32(h + 88, ecrc);
    wr32(h + 16, crc32_buf(h, L->gpt_hsize));
}

/* sa: копия системной области (16*SS); backup: (esec+1)*512 байт или NULL */
static void patch_sysarea(const isofs *I, const bdev_t *dev, const layout_t *L, uint8_t *sa, uint8_t *backup) {
    if (sa[510] != 0x55 || sa[511] != 0xAA || !L->eltorito) return;
    uint64_t nt = (uint64_t)L->total * 4, v;
    if (rd32(sa + 436) == 0 && boot_remap(I, rd32(sa + 432), &v)) wr32(sa + 432, (uint32_t)v);
    for (int k = 0; k < 4; k++) {
        uint8_t *e = sa + 446 + 16 * k;
        uint64_t start = rd32(e + 8), count = rd32(e + 12);
        if (count == 0) continue;
        if (boot_remap(I, start, &v)) {
            if (v != start) {
                wr32(e + 8, (uint32_t)v);
                e[1] = e[5] = 0xFE; e[2] = e[3] = e[6] = e[7] = 0xFF;
            }
        } else if (old_end(I, dev, start + count) && start < nt && start + count != nt) {
            wr32(e + 12, (uint32_t)(nt - start));
            e[5] = 0xFE; e[6] = e[7] = 0xFF;
        }
    }
    if (!L->gpt || !backup) return;
    uint64_t elba = rd64(sa + 584), old_lu = rd64(sa + 560);
    uint64_t new_lu = nt - 2 - L->gpt_esec;
    uint8_t *ents = sa + elba * 512;
    for (uint32_t k = 0; k < L->gpt_n; k++) {
        uint8_t *e = ents + (size_t)k * L->gpt_esz;
        static const uint8_t z16[16];
        if (memcmp(e, z16, 16) == 0) continue;
        uint64_t first = rd64(e + 32), last = rd64(e + 40);
        if (boot_remap(I, first, &v)) { last = last + v - first; first = v; }
        else if (last + 1 >= old_lu) last = last + new_lu - old_lu;
        wr64(e + 32, first); wr64(e + 40, last);
    }
    size_t eb = (size_t)L->gpt_n * L->gpt_esz;
    uint32_t ecrc = crc32_buf(ents, eb);
    uint8_t h[512];
    memset(backup, 0, ((size_t)L->gpt_esec + 1) * 512);
    memcpy(backup, ents, eb);
    gpt_header(sa + 512, h, L, nt - 1, 1, nt - 1 - L->gpt_esec, new_lu, ecrc);
    memcpy(backup + (size_t)L->gpt_esec * 512, h, L->gpt_hsize);
    gpt_header(sa + 512, h, L, 1, nt - 1, elba, new_lu, ecrc);
    memcpy(sa + 512, h, L->gpt_hsize);
}

static void fill_vd(isofs *I, uint8_t *d, int joliet, const layout_t *L, const ns_t *ns, time_t now) {
    memset(d, 0, SS);
    d[0] = joliet ? 2 : 1;
    memcpy(d + 1, "CD001", 5);
    d[6] = 1;
    if (joliet) {
        for (int i = 0; i < 16; i++) { d[8 + 2 * i] = 0; d[9 + 2 * i] = ' '; }
        uint16_t u[16]; size_t n = to_u16(I->label, u, 16);
        for (int i = 0; i < 16; i++) {
            if ((size_t)i < n) wrbe16(d + 40 + 2 * i, u[i]);
            else { d[40 + 2 * i] = 0; d[41 + 2 * i] = ' '; }
        }
        memcpy(d + 88, "%/E", 3);
    } else {
        memset(d + 8, ' ', 32);
        char tmp[300];
        sanitize(I->label, 1, tmp, sizeof tmp);
        size_t n = strlen(tmp);
        if (n > 32) n = 32;
        memset(d + 40, ' ', 32);
        memcpy(d + 40, tmp, n);
    }
    int w = joliet;
    both32(d + 80, L->total);
    both16(d + 120, 1); both16(d + 124, 1); both16(d + 128, SS);
    both32(d + 132, L->pt_size[w]);
    wr32(d + 140, L->pt_lba[w][0]);
    wrbe32(d + 148, L->pt_lba[w][1]);
    const dinfo *r = &ns->d[0];
    make_rec(d + 156, (const uint8_t *)"\0", 1, 1, r->lba, r->size, I->root->mtime ? I->root->mtime : now, 0, NULL, 0);
    static const size_t offs[] = {190, 318, 446, 574};
    for (int k = 0; k < 4; k++) {
        if (joliet) for (int i = 0; i < 64; i++) { d[offs[k] + 2 * i] = 0; d[offs[k] + 2 * i + 1] = ' '; }
        else memset(d + offs[k], ' ', 128);
    }
    static const size_t offs2[] = {702, 739, 776};
    for (int k = 0; k < 3; k++) {
        if (joliet) {
            for (int i = 0; i < 18; i++) { d[offs2[k] + 2 * i] = 0; d[offs2[k] + 2 * i + 1] = ' '; }
            d[offs2[k] + 36] = 0;
        } else memset(d + offs2[k], ' ', 37);
    }
    put_vol_date(d + 813, I->ctime ? I->ctime : now);
    put_vol_date(d + 830, now);
    memset(d + 847, '0', 16); d[863] = 0;
    put_vol_date(d + 864, I->ctime ? I->ctime : now);
    d[881] = 1;
}

static dimg_err copy_extent(bdev_t *dev, FILE *tmp, uint32_t lba, uint64_t ln, uint8_t *chunk) {
    uint64_t pos = 0;
    while (pos < ln) {
        size_t n = ln - pos < (1u << 20) ? (size_t)(ln - pos) : (1u << 20);
        if ((uint64_t)lba * SS + pos + n > dev->size)
            return dimg_fail(DIMG_ECORRUPT, "ISO: file extent beyond image");
        TRY(bdev_read(dev, (uint64_t)lba * SS + pos, chunk, n));
        if (fwrite(chunk, 1, n, tmp) != n) return dimg_fail(DIMG_EIO, "temp file write failed");
        pos += n;
    }
    return DIMG_OK;
}

static dimg_err node_read_all(isofs *I, bdev_t *dev, node *n, uint8_t **out, size_t *len) {
    if (n->has_data) {
        uint8_t *p = malloc(n->size ? n->size : 1);
        if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
        if (n->size) memcpy(p, n->data, n->size);
        *out = p; *len = n->size;
        return DIMG_OK;
    }
    uint64_t tot = 0;
    for (size_t i = 0; i < n->next; i++) tot += n->ext[i].len;
    uint8_t *p = malloc(tot ? tot : 1);
    if (!p) return dimg_fail(DIMG_ENOMEM, "out of memory");
    uint64_t w = 0;
    for (size_t i = 0; i < n->next; i++) {
        if ((uint64_t)n->ext[i].lba * SS + n->ext[i].len > dev->size) {
            free(p); return dimg_fail(DIMG_ECORRUPT, "ISO: file extent beyond image");
        }
        dimg_err e = n->ext[i].len ? bdev_read(dev, (uint64_t)n->ext[i].lba * SS, p + w, n->ext[i].len) : DIMG_OK;
        if (e) { free(p); return e; }
        w += n->ext[i].len;
    }
    (void)I;
    *out = p; *len = tot;
    return DIMG_OK;
}

static dimg_err collect_files(node *d, node ***files, size_t *nf, size_t *cap) {
    size_t nk = d->nkids;
    node **sorted = malloc((nk ? nk : 1) * sizeof *sorted);
    if (!sorted) return dimg_fail(DIMG_ENOMEM, "out of memory");
    if (nk) memcpy(sorted, d->kids, nk * sizeof *sorted);
    qsort(sorted, nk, sizeof *sorted, cmp_key);
    dimg_err err = DIMG_OK;
    for (size_t i = 0; i < nk && !err; i++) {
        node *c = sorted[i];
        if (c->is_dir) err = collect_files(c, files, nf, cap);
        else if (!c->mark) {
            c->mark = 1;
            if (*nf == *cap) {
                size_t nc = *cap ? *cap * 2 : 64;
                node **p = realloc(*files, nc * sizeof *p);
                if (!p) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
                *files = p; *cap = nc;
            }
            (*files)[(*nf)++] = c;
        }
    }
    free(sorted);
    return err;
}

static dimg_err install(bdev_t *dev, FILE *tmp, uint64_t size) {
    dimg_err e = bdev_resize(dev, size);
    if (e && size > dev->size) return dimg_fail(DIMG_ENOSPC, "rebuilt ISO does not fit the device");
    uint8_t *buf = malloc(1u << 20);
    if (!buf) return dimg_fail(DIMG_ENOMEM, "out of memory");
    if (fflush(tmp) != 0) { free(buf); return dimg_fail(DIMG_EIO, "temp file flush failed"); }
    rewind(tmp);
    uint64_t pos = 0;
    e = DIMG_OK;
    while (pos < size) {
        size_t want = size - pos < (1u << 20) ? (size_t)(size - pos) : (1u << 20);
        size_t got = fread(buf, 1, want, tmp);
        if (got == 0) break;
        if ((e = bdev_write(dev, pos, buf, got))) break;
        pos += got;
    }
    if (!e && size < dev->size) {
        uint64_t n = dev->size - size;
        if (n > (1u << 20)) n = 1u << 20;
        memset(buf, 0, n);
        e = bdev_write(dev, size, buf, n);
    }
    free(buf);
    return e;
}

static dimg_err emit(isofs *I, bdev_t *dev, FILE *tmp, node **files, size_t nf, ns_t *nss,
                     const layout_t *L) {
    time_t now = time(NULL);
    dimg_err err;
    uint8_t *sa = malloc(16 * SS);
    uint8_t *backup = L->gpt ? calloc((size_t)L->gpt_esec + 1, 512) : NULL;
    if (!sa || (L->gpt && !backup)) { free(sa); free(backup); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    memcpy(sa, I->sysarea, 16 * SS);
    patch_sysarea(I, dev, L, sa, backup);
    err = put(tmp, 0, sa, 16 * SS);
    free(sa);
    if (!err && backup) {
        uint64_t off = (uint64_t)L->total * SS - ((uint64_t)L->gpt_esec + 1) * 512;
        if (fseeko(tmp, (off_t)off, SEEK_SET) != 0 ||
            fwrite(backup, 1, ((size_t)L->gpt_esec + 1) * 512, tmp) != ((size_t)L->gpt_esec + 1) * 512)
            err = dimg_fail(DIMG_EIO, "temp file write failed");
    }
    free(backup);
    if (err) return err;
    uint8_t *vd = malloc(SS);
    if (!vd) return dimg_fail(DIMG_ENOMEM, "out of memory");
    fill_vd(I, vd, 0, L, &nss[0], now);
    if ((err = put(tmp, L->pvd_lba, vd, SS))) { free(vd); return err; }
    fill_vd(I, vd, 1, L, &nss[1], now);
    if ((err = put(tmp, L->svd_lba, vd, SS))) { free(vd); return err; }
    memset(vd, 0, SS);
    vd[0] = 0xFF; memcpy(vd + 1, "CD001", 5); vd[6] = 1;
    if ((err = put(tmp, L->term_lba, vd, SS))) { free(vd); return err; }
    if (L->eltorito) {
        memset(vd, 0, SS);
        memcpy(vd + 1, "CD001", 5); vd[6] = 1;
        memcpy(vd + 7, "EL TORITO SPECIFICATION", 23);
        wr32(vd + 71, I->catalog_node->new_lba);
        if ((err = put(tmp, L->boot_lba, vd, SS))) { free(vd); return err; }
    }
    free(vd);
    for (int w = 0; w < 2; w++) {
        ns_t *ns = &nss[w];
        uint32_t nsec = L->pt_lba[w][1] - L->pt_lba[w][0];
        uint8_t *lt = calloc(nsec, SS), *mt = calloc(nsec, SS);
        if (!lt || !mt) { free(lt); free(mt); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
        size_t p = 0;
        for (size_t i = 0; i < ns->n; i++) {
            const dinfo *di = &ns->d[i];
            uint16_t par = i == 0 ? 1 : (uint16_t)di->pidx;
            lt[p] = mt[p] = (uint8_t)di->idlen;
            wr32(lt + p + 2, di->lba); wrbe32(mt + p + 2, di->lba);
            wr16(lt + p + 6, par); wrbe16(mt + p + 6, par);
            memcpy(lt + p + 8, di->ident, di->idlen); memcpy(mt + p + 8, di->ident, di->idlen);
            p += 8 + di->idlen + (di->idlen & 1);
        }
        err = put(tmp, L->pt_lba[w][0], lt, (size_t)nsec * SS);
        if (!err) err = put(tmp, L->pt_lba[w][1], mt, (size_t)nsec * SS);
        free(lt); free(mt);
        if (err) return err;
        for (size_t i = 0; i < ns->n; i++) {
            const dinfo *di = &ns->d[i];
            const dinfo *par = i == 0 ? di : &ns->d[di->pidx - 1];
            uint8_t *out = calloc(1, di->size);
            if (!out) return dimg_fail(DIMG_ENOMEM, "out of memory");
            size_t pos = 0;
            #define EMIT_REC(ID, IDL, ISDIR, LBA, SIZE, MT, MULTI) do { \
                size_t rl_ = rec_len_su(IDL, sul); \
                if (pos % SS + rl_ > SS) pos = (pos / SS + 1) * SS; \
                make_rec(out + pos, (ID), (IDL), (ISDIR), (LBA), (SIZE), (MT), (MULTI), su, sul); \
                pos += rl_; } while (0)
            uint8_t su[256]; size_t sul = 0;
            if (w == 0 && i == 0) sul = rr_root(su);
            EMIT_REC((const uint8_t *)"\0", 1, 1, di->lba, di->size, di->n->mtime, 0);
            sul = 0;
            EMIT_REC((const uint8_t *)"\1", 1, 1, par->lba, par->size, par->n->mtime, 0);
            for (size_t j = 0; j < di->nitems; j++) {
                const item *it = &di->items[j];
                node *c = it->c;
                sul = w == 0 ? rr_nm(c->name, su) : 0;
                if (c->is_dir) {
                    const dinfo *cd = &ns->d[c->nsidx[w]];
                    EMIT_REC(it->id, it->idlen, 1, cd->lba, cd->size, c->mtime, 0);
                } else if (c->size == 0) {
                    EMIT_REC(it->id, it->idlen, 0, c->new_lba, 0, c->mtime, 0);
                } else {
                    uint64_t off = 0, rem = c->size;
                    while (rem > 0) {
                        uint64_t ln = rem < MAX_EXTENT ? rem : MAX_EXTENT;
                        rem -= ln;
                        EMIT_REC(it->id, it->idlen, 0, c->new_lba + (uint32_t)(off / SS), (uint32_t)ln, c->mtime, rem > 0);
                        off += ln;
                    }
                }
            }
            #undef EMIT_REC
            err = put(tmp, di->lba, out, di->size);
            free(out);
            if (err) return err;
        }
    }
    /* данные */
    uint8_t *chunk = malloc(1u << 20);
    if (!chunk) return dimg_fail(DIMG_ENOMEM, "out of memory");
    err = DIMG_OK;
    for (size_t fi = 0; fi < nf && !err; fi++) {
        node *f = files[fi];
        if (f->size == 0) continue;
        if (fseeko(tmp, (off_t)((uint64_t)f->new_lba * SS), SEEK_SET) != 0) {
            err = dimg_fail(DIMG_EIO, "temp file seek failed"); break;
        }
        if (f->is_catalog) {
            uint8_t cat[SS];
            memset(cat, 0, SS);
            if (I->has_catalog_raw) memcpy(cat, I->catalog_raw, SS);
            for (size_t b = 0; b < I->nboot; b++) wr32(cat + I->boot[b].idx * 32 + 8, I->boot[b].n->new_lba);
            if (fwrite(cat, 1, SS, tmp) != SS) err = dimg_fail(DIMG_EIO, "temp file write failed");
        } else if (f->patch_bit) {
            uint8_t *d; size_t len;
            if ((err = node_read_all(I, dev, f, &d, &len))) break;
            if (len >= 64) {
                uint32_t csum = 0;
                for (size_t o = 64; o < len; o += 4) {
                    uint8_t w4[4] = {0, 0, 0, 0};
                    memcpy(w4, d + o, len - o < 4 ? len - o : 4);
                    csum += rd32(w4);
                }
                memset(d + 8, 0, 56);
                wr32(d + 8, 16); wr32(d + 12, f->new_lba); wr32(d + 16, (uint32_t)len); wr32(d + 20, csum);
            }
            if (fwrite(d, 1, len, tmp) != len) err = dimg_fail(DIMG_EIO, "temp file write failed");
            free(d);
        } else if (f->has_data) {
            if (fwrite(f->data, 1, f->size, tmp) != f->size) err = dimg_fail(DIMG_EIO, "temp file write failed");
        } else {
            for (size_t e = 0; e < f->next && !err; e++) err = copy_extent(dev, tmp, f->ext[e].lba, f->ext[e].len, chunk);
        }
        if (err) break;
        size_t pad = (size_t)((SS - f->size % SS) % SS);
        if (pad) {
            static const uint8_t z[SS];
            if (fwrite(z, 1, pad, tmp) != pad) err = dimg_fail(DIMG_EIO, "temp file write failed");
        }
    }
    free(chunk);
    if (err) return err;
    if (fflush(tmp) != 0 || ftruncate(fileno(tmp), (off_t)((uint64_t)L->total * SS)) != 0)
        return dimg_fail(DIMG_EIO, "temp file truncate failed");
    return DIMG_OK;
}

static dimg_err check_tree_names(node *d, char **path, size_t *cap, size_t plen) {
    size_t nk = d->nkids;
    node **sorted = malloc((nk ? nk : 1) * sizeof *sorted);
    if (!sorted) return dimg_fail(DIMG_ENOMEM, "out of memory");
    if (nk) memcpy(sorted, d->kids, nk * sizeof *sorted);
    qsort(sorted, nk, sizeof *sorted, cmp_key);
    dimg_err err = DIMG_OK;
    for (size_t i = 0; i < nk && !err; i++) {
        node *c = sorted[i];
        size_t nl = strlen(c->name), need = plen + nl + 2;
        if (need > *cap) {
            char *p = realloc(*path, need * 2);
            if (!p) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); break; }
            *path = p; *cap = need * 2;
        }
        (*path)[plen] = '/';
        memcpy(*path + plen + 1, c->name, nl + 1);
        if (u16_count(c->name) > JOLIET_MAX)
            err = dimg_fail(DIMG_EINVAL, "name too long for Joliet (max %d): %s", JOLIET_MAX, *path);
        else if (c->is_dir)
            err = check_tree_names(c, path, cap, plen + 1 + nl);
    }
    free(sorted);
    return err;
}

static dimg_err rebuild(isofs *I, bdev_t *dev) {
    TRY(load_all(I, dev));
    {
        size_t cap = 256;
        char *path = malloc(cap);
        if (!path) return dimg_fail(DIMG_ENOMEM, "out of memory");
        path[0] = 0;
        dimg_err ce = check_tree_names(I->root, &path, &cap, 0);
        free(path);
        if (ce) return ce;
    }
    node **files = NULL; size_t nf = 0, fcap = 0;
    ns_t nss[2]; memset(nss, 0, sizeof nss);
    FILE *tmp = NULL;
    dimg_err err;
    for (size_t i = 0; i < I->nn; i++) I->nodes[i]->mark = 0;
    if ((err = collect_files(I->root, &files, &nf, &fcap))) goto done;

    int anydead = 0;
    for (size_t b = 0; b < I->nboot; b++) if (I->boot[b].n->dead) anydead = 1;
    int elt = I->catalog_node && !anydead && I->nboot > 0;
    if (elt) {
        size_t total_extra = 1 + I->nboot;
        node **ex = malloc(total_extra * sizeof *ex);
        if (!ex) { err = dimg_fail(DIMG_ENOMEM, "out of memory"); goto done; }
        ex[0] = I->catalog_node;
        for (size_t b = 0; b < I->nboot; b++) ex[1 + b] = I->boot[b].n;
        for (size_t k = 0; k < total_extra; k++) {
            if (ex[k]->mark) continue;
            ex[k]->mark = 1;
            if (nf == fcap) {
                size_t nc = fcap ? fcap * 2 : 64;
                node **p = realloc(files, nc * sizeof *p);
                if (!p) { free(ex); err = dimg_fail(DIMG_ENOMEM, "out of memory"); goto done; }
                files = p; fcap = nc;
            }
            files[nf++] = ex[k];
        }
        free(ex);
    } else {
        /* каталог не пересоздаём: если он лежит в дереве - остаётся обычным файлом */
        if (I->catalog_node) I->catalog_node->is_catalog = 0;
    }
    for (size_t i = 0; i < nf; i++) if (files[i]->is_catalog) files[i]->size = SS;

    if ((err = build_ns(I, 0, &nss[0])) || (err = build_ns(I, 1, &nss[1]))) goto done;

    layout_t L; memset(&L, 0, sizeof L);
    L.eltorito = elt;
    for (int w = 0; w < 2; w++) {
        uint64_t tot = 0;
        for (size_t i = 0; i < nss[w].n; i++) {
            size_t il = nss[w].d[i].idlen;
            tot += 8 + il + (il & 1);
        }
        L.pt_size[w] = (uint32_t)tot;
    }
    uint64_t lba = 16;
    L.pvd_lba = (uint32_t)lba++;
    if (elt) L.boot_lba = (uint32_t)lba++;
    L.svd_lba = (uint32_t)lba++;
    L.term_lba = (uint32_t)lba++;
    for (int w = 0; w < 2; w++) {
        uint32_t nsec = (L.pt_size[w] + SS - 1) / SS;
        L.pt_lba[w][0] = (uint32_t)lba;
        L.pt_lba[w][1] = (uint32_t)lba + nsec;
        lba += 2 * (uint64_t)nsec;
    }
    for (int w = 0; w < 2; w++)
        for (size_t i = 0; i < nss[w].n; i++) {
            dinfo *di = &nss[w].d[i];
            di->size = dir_size(di, w, i == 0);
            di->lba = (uint32_t)lba;
            lba += di->size / SS;
        }
    for (size_t i = 0; i < nf; i++) {
        files[i]->new_lba = (uint32_t)lba;
        lba += (files[i]->size + SS - 1) / SS;
        if (lba >= 0xFFFFFFFFull / 2) { err = dimg_fail(DIMG_ENOSPC, "ISO image too large"); goto done; }
    }
    if (elt && gpt_geometry(I, dev, &L)) lba += ((uint64_t)L.gpt_esec + 1 + 3) / 4; /* хвост под резервную GPT */
    L.total = (uint32_t)lba;
    for (size_t i = 0; i < nf; i++) if (files[i]->size == 0) files[i]->new_lba = nss[0].d[0].lba;

    tmp = tmpfile();
    if (!tmp) { err = dimg_fail(DIMG_EIO, "cannot create temp file"); goto done; }
    if ((err = emit(I, dev, tmp, files, nf, nss, &L))) goto done;
    if ((err = install(dev, tmp, (uint64_t)L.total * SS))) goto done;
    fclose(tmp); tmp = NULL;
    ns_free(&nss[0]); ns_free(&nss[1]);
    free(files); files = NULL;
    /* перечитать том: все узлы пересоздаются */
    nodes_free(I);
    return load_volume(I, dev);
done:
    if (tmp) fclose(tmp);
    ns_free(&nss[0]); ns_free(&nss[1]);
    free(files);
    return err;
}

/* ------------------------------------------------------------------ fs ops */

#define IFS(fs) ((isofs *)(fs)->priv)

static void set_entry(dimg_entry *e, const node *n, const char *name) {
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", name);
    e->is_dir = n->is_dir;
    e->size = n->is_dir ? 0 : n->size;
    e->mtime = n->mtime;
    e->attrs = 0;
}

static dimg_err iso_info(dimg_fs *fs, char *buf, size_t buflen) {
    isofs *I = IFS(fs);
    snprintf(buf, buflen,
             "type: ISO 9660\nlabel: %s\nsystem_id: %s\nblock_size: %u\nblock_count: %u\n"
             "total_bytes: %llu\nfree_bytes: 0\njoliet: %s\nrock_ridge: %s\nel_torito: %s\n"
             "boot_catalog_lba: %u\nvolume_set: %s\npublisher: %s\npreparer: %s\napplication: %s\n",
             I->label, I->system_id, SS, I->block_count, (unsigned long long)I->block_count * SS,
             I->joliet ? "True" : "False", I->rock_ridge ? "True" : "False",
             I->eltorito ? "True" : "False", I->eltorito ? I->catalog_lba : 0,
             I->volume_set, I->publisher, I->preparer, I->application);
    return DIMG_OK;
}

static dimg_err iso_listdir(dimg_fs *fs, const char *path, dimg_entry **entries, size_t *count) {
    isofs *I = IFS(fs);
    node *n;
    TRY(resolve(I, fs->dev, path, &n));
    if (!n->is_dir) return dimg_fail(DIMG_EINVAL, "not a directory: %s", path);
    TRY(load_children(I, fs->dev, n));
    dimg_entry *e = calloc(n->nkids ? n->nkids : 1, sizeof *e);
    if (!e) return dimg_fail(DIMG_ENOMEM, "out of memory");
    for (size_t i = 0; i < n->nkids; i++) set_entry(&e[i], n->kids[i], n->kids[i]->name);
    *entries = e; *count = n->nkids;
    return DIMG_OK;
}

static dimg_err iso_stat(dimg_fs *fs, const char *path, dimg_entry *out) {
    isofs *I = IFS(fs);
    node *n;
    TRY(resolve(I, fs->dev, path, &n));
    set_entry(out, n, n == I->root ? "/" : n->name);
    return DIMG_OK;
}

static dimg_err iso_read_file(dimg_fs *fs, const char *path, uint8_t **data, size_t *len) {
    isofs *I = IFS(fs);
    node *n;
    TRY(resolve(I, fs->dev, path, &n));
    if (n->is_dir) return dimg_fail(DIMG_EINVAL, "is a directory: %s", path);
    return node_read_all(I, fs->dev, n, data, len);
}

static dimg_err split_parent(isofs *I, bdev_t *dev, const char *path, node **parent, char **namebuf,
                             const char **name, size_t *depth) {
    char **p, *b; size_t np;
    TRY(split(path, &p, &np, &b));
    if (np == 0) { free(p); free(b); return dimg_fail(DIMG_EINVAL, "invalid path"); }
    node *par;
    dimg_err e = resolve_parts(I, dev, p, np - 1, &par);
    if (!e && !par->is_dir) e = dimg_fail(DIMG_ENOTFOUND, "not found: %s", path);
    if (!e) e = load_children(I, dev, par);
    if (e) { free(p); free(b); return e; }
    *parent = par; *name = p[np - 1]; *namebuf = b; *depth = np;
    free(p);
    return DIMG_OK;
}

static dimg_err check_name(const char *name) {
    if (u16_count(name) > JOLIET_MAX) return dimg_fail(DIMG_EINVAL, "name too long for Joliet (max %d): %s", JOLIET_MAX, name);
    for (const char *s = name; *s; s++)
        if (strchr("*/:;?\\", *s) || (unsigned char)*s < 32)
            return dimg_fail(DIMG_EINVAL, "invalid character in name: %s", name);
    return DIMG_OK;
}

static dimg_err check_writable(dimg_fs *fs) {
    if (IFS(fs)->read_only) return dimg_fail(DIMG_EROFS, "device opened read-only");
    return DIMG_OK;
}

static dimg_err iso_write_file(dimg_fs *fs, const char *path, const uint8_t *data, size_t len, time_t mtime) {
    isofs *I = IFS(fs);
    TRY(check_writable(fs));
    TRY(load_all(I, fs->dev));
    node *parent; char *nb; const char *name; size_t depth;
    TRY(split_parent(I, fs->dev, path, &parent, &nb, &name, &depth));
    dimg_err err = check_name(name);
    if (err) { free(nb); return err; }
    char *key = make_key(name);
    int i = key ? kid_find(parent, key) : -1;
    free(key);
    node *old = i >= 0 ? parent->kids[i] : NULL;
    if (old && old->is_dir) { free(nb); return dimg_fail(DIMG_EINVAL, "is a directory: %s", path); }
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) { free(nb); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    if (len) memcpy(copy, data, len);
    node *n = old;
    if (!n) {
        n = node_new(I, name, 0, 0, 0);
        if (!n) { free(copy); free(nb); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    }
    free(nb);
    free(n->data);
    n->data = copy; n->has_data = 1; n->size = len;
    n->mtime = mtime ? mtime : time(NULL);
    n->next = 0; n->patch_bit = 0;
    if (!old && (err = kid_put(parent, n))) return err;
    I->dirty = 1;
    return DIMG_OK;
}

static dimg_err iso_mkdir(dimg_fs *fs, const char *path) {
    isofs *I = IFS(fs);
    TRY(check_writable(fs));
    TRY(load_all(I, fs->dev));
    node *parent; char *nb; const char *name; size_t depth;
    TRY(split_parent(I, fs->dev, path, &parent, &nb, &name, &depth));
    dimg_err err = check_name(name);
    if (!err && depth > MAX_DEPTH) err = dimg_fail(DIMG_EINVAL, "ISO 9660: directory depth > %d", MAX_DEPTH);
    if (err) { free(nb); return err; }
    char *key = make_key(name);
    int exists = key ? kid_find(parent, key) >= 0 : 0;
    free(key);
    if (exists) { free(nb); return dimg_fail(DIMG_EEXIST, "already exists: %s", path); }
    node *n = node_new(I, name, 1, 0, time(NULL));
    free(nb);
    if (!n) return dimg_fail(DIMG_ENOMEM, "out of memory");
    n->loaded = 1;
    TRY(kid_put(parent, n));
    I->dirty = 1;
    return DIMG_OK;
}

static dimg_err iso_remove(dimg_fs *fs, const char *path) {
    isofs *I = IFS(fs);
    TRY(check_writable(fs));
    TRY(load_all(I, fs->dev));
    node *parent; char *nb; const char *name; size_t depth;
    TRY(split_parent(I, fs->dev, path, &parent, &nb, &name, &depth));
    char *key = make_key(name);
    free(nb);
    int i = key ? kid_find(parent, key) : -1;
    free(key);
    if (i < 0) return dimg_fail(DIMG_ENOTFOUND, "not found: %s", path);
    node *n = parent->kids[i];
    if (n->is_dir) {
        TRY(load_children(I, fs->dev, n));
        if (n->nkids) return dimg_fail(DIMG_ENOTEMPTY, "directory not empty: %s", path);
    }
    n->dead = 1;
    kid_del(parent, i);
    I->dirty = 1;
    return DIMG_OK;
}

static dimg_err iso_set_mtime(dimg_fs *fs, const char *path, time_t mtime) {
    isofs *I = IFS(fs);
    TRY(check_writable(fs));
    TRY(load_all(I, fs->dev));
    node *n;
    TRY(resolve(I, fs->dev, path, &n));
    if (n == I->root) return DIMG_OK;
    n->mtime = mtime;
    I->dirty = 1;
    return DIMG_OK;
}

static dimg_err iso_close(dimg_fs *fs) {
    isofs *I = IFS(fs);
    dimg_err err = DIMG_OK;
    if (I->dirty) { err = rebuild(I, fs->dev); I->dirty = 0; }
    if (!err) err = bdev_flush(fs->dev);
    nodes_free(I);
    free(I->sysarea);
    free(I);
    free(fs);
    return err;
}

static const struct dimg_fs_ops iso_ops = {
    .info = iso_info, .listdir = iso_listdir, .stat = iso_stat, .read_file = iso_read_file,
    .write_file = iso_write_file, .mkdir = iso_mkdir, .remove = iso_remove, .close = iso_close,
    .set_mtime = iso_set_mtime,
};

static dimg_err wrap(bdev_t *d, isofs *I, dimg_fs **out) {
    dimg_fs *fs = calloc(1, sizeof *fs);
    if (!fs) { nodes_free(I); free(I->sysarea); free(I); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    fs->ops = &iso_ops; fs->driver = &dimg_iso_driver; fs->dev = d; fs->priv = I;
    *out = fs;
    return DIMG_OK;
}

static isofs *isofs_new(bdev_t *d) {
    isofs *I = calloc(1, sizeof *I);
    if (!I) return NULL;
    I->sysarea = calloc(16, SS);
    if (!I->sysarea) { free(I); return NULL; }
    I->read_only = !d->writable;
    return I;
}

static dimg_err iso_open(bdev_t *d, dimg_fs **out) {
    if (!iso_probe(d)) return dimg_fail(DIMG_ECORRUPT, "not an ISO 9660 image");
    isofs *I = isofs_new(d);
    if (!I) return dimg_fail(DIMG_ENOMEM, "out of memory");
    dimg_err e = load_volume(I, d);
    if (e) { nodes_free(I); free(I->sysarea); free(I); return e; }
    return wrap(d, I, out);
}

static dimg_err iso_format(bdev_t *d, const char *label, const char *opts, dimg_fs **out) {
    (void)opts;
    if (!d->writable) return dimg_fail(DIMG_EROFS, "device opened read-only");
    isofs *I = isofs_new(d);
    if (!I) return dimg_fail(DIMG_ENOMEM, "out of memory");
    snprintf(I->label, sizeof I->label, "%s", label && *label ? label : "CDROM");
    I->root = node_new(I, "", 1, 0, time(NULL));
    if (!I->root) { free(I->sysarea); free(I); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    I->root->loaded = 1;
    I->all_loaded = 1;
    dimg_err e = rebuild(I, d);
    if (e) { nodes_free(I); free(I->sysarea); free(I); return e; }
    return wrap(d, I, out);
}

const dimg_fs_driver dimg_iso_driver = { "iso9660", iso_probe, iso_open, iso_format };
