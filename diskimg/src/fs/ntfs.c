/* NTFS 3.1: read, write and format */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "ntfs_priv.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "ntfs_tables.h"

#define ATTR_COMPRESSED 0x0001u
#define ATTR_ENCRYPTED 0x4000u

#define FILE_ATTR_READONLY 0x0001u
#define FILE_ATTR_HIDDEN 0x0002u
#define FILE_ATTR_SYSTEM 0x0004u
#define FILE_ATTR_ARCHIVE 0x0020u
#define FILE_ATTR_SPARSE 0x0200u
#define FILE_ATTR_COMPRESSED 0x0800u
#define FILE_ATTR_DUP_I30 0x10000000u

#define NS_POSIX 0
#define NS_WIN32 1
#define NS_DOS 2
#define NS_WIN32_DOS 3

#define IE_SUBNODE 0x01u
#define IE_LAST 0x02u

#define FILE_ROOT 5
#define FIRST_USER_RECORD 24
#define REF_MASK ((1ULL << 48) - 1)
#define MAX_NAME 255

#define TRY(x) do { dimg_err e_ = (x); if (e_) return e_; } while (0)
#define CHK(x) do { if ((e = (x)) != DIMG_OK) goto out; } while (0)

static dimg_err nomem(void) { return dimg_fail(DIMG_ENOMEM, "out of memory"); }
static size_t align8(size_t n) { return (n + 7) & ~(size_t)7; }

/* ================================================================ arena (index keys, temporary nodes) */

typedef struct ablk { struct ablk *next; size_t used, cap; unsigned char data[]; } ablk;
typedef struct { ablk *head; } arena;

static void *ar_alloc(arena *ar, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!n) n = 16;
    if (!ar->head || ar->head->cap - ar->head->used < n) {
        size_t cap = n > 65536 ? n : 65536;
        ablk *b = malloc(sizeof *b + cap);
        if (!b) return NULL;
        b->next = ar->head; b->used = 0; b->cap = cap;
        ar->head = b;
    }
    void *p = ar->head->data + ar->head->used;
    ar->head->used += n;
    return p;
}

static void *ar_dup(arena *ar, const void *src, size_t n) {
    void *p = ar_alloc(ar, n);
    if (p && n) memcpy(p, src, n);
    return p;
}

static void ar_free(arena *ar) {
    while (ar->head) { ablk *n = ar->head->next; free(ar->head); ar->head = n; }
}

/* ================================================================ byte buffer */

typedef struct { uint8_t *p; size_t n, cap; } bbuf;

static dimg_err bb_reserve(bbuf *b, size_t extra) {
    if (b->n + extra <= b->cap) return DIMG_OK;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->n + extra) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) return nomem();
    b->p = p; b->cap = cap;
    return DIMG_OK;
}

static dimg_err bb_put(bbuf *b, const void *src, size_t n) {
    TRY(bb_reserve(b, n));
    if (n) memcpy(b->p + b->n, src, n);
    b->n += n;
    return DIMG_OK;
}

static dimg_err bb_zero(bbuf *b, size_t n) {
    TRY(bb_reserve(b, n));
    memset(b->p + b->n, 0, n);
    b->n += n;
    return DIMG_OK;
}

/* ================================================================ time */

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static uint64_t now_nt(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)((int64_t)t.tv_sec + NTFS_EPOCH) * 10000000ULL + (uint64_t)(t.tv_nsec / 100);
}

/* NTFS time (100 ns since 1601 UTC) -> naive local time packed as UTC; 0 = unknown */
static time_t nt_to_naive(uint64_t t) {
    if (!t || t > (uint64_t)INT64_MAX) return 0;
    int64_t v = (int64_t)t;
    int64_t secs = (v - NTFS_EPOCH * 10000000LL);
    secs = secs >= 0 ? secs / 10000000LL : -((-secs + 9999999LL) / 10000000LL);
    time_t s = (time_t)secs;
    struct tm l;
    if (!localtime_r(&s, &l)) return 0;
    if (l.tm_year + 1900 < 1 || l.tm_year + 1900 > 9999) return 0; /* Python datetime range */
    return (time_t)(days_from_civil(l.tm_year + 1900, (unsigned)l.tm_mon + 1, (unsigned)l.tm_mday) * 86400 +
                    l.tm_hour * 3600 + l.tm_min * 60 + l.tm_sec);
}

/* naive local time packed as UTC -> NTFS time */
static uint64_t naive_to_nt(time_t naive) {
    struct tm g;
    if (!gmtime_r(&naive, &g)) return now_nt();
    g.tm_isdst = -1;
    time_t r = mktime(&g);
    int64_t s = (int64_t)r + NTFS_EPOCH;
    if (s < 0) s = 0;
    return (uint64_t)s * 10000000ULL;
}

/* ================================================================ fixups */

static dimg_err unprotect(uint8_t *buf, size_t len, const char *magic) {
    if (len < 8 || memcmp(buf, magic, 4)) {
        if (len >= 4 && !memcmp(buf, "BAAD", 4)) return dimg_fail(DIMG_ECORRUPT, "multi-sector transfer error (BAAD record)");
        return dimg_fail(DIMG_ECORRUPT, "bad %s record magic", magic);
    }
    size_t usa_ofs = rd16(buf + 4), usa_cnt = rd16(buf + 6);
    if (usa_ofs + 2 * usa_cnt > len || (usa_cnt ? (usa_cnt - 1) * 512 > len : 0) || (usa_cnt && usa_ofs + 2 > len))
        return dimg_fail(DIMG_ECORRUPT, "bad update sequence array");
    for (size_t i = 1; i < usa_cnt; i++) {
        size_t pos = i * 512 - 2;
        if (memcmp(buf + pos, buf + usa_ofs, 2)) return dimg_fail(DIMG_ECORRUPT, "update sequence mismatch (torn write)");
        memcpy(buf + pos, buf + usa_ofs + 2 * i, 2);
    }
    return DIMG_OK;
}

void ntfs_protect(uint8_t *buf) {
    size_t usa_ofs = rd16(buf + 4), usa_cnt = rd16(buf + 6);
    unsigned usn = rd16(buf + usa_ofs) + 1u;
    if (usn >= 0xFFFF || usn == 0) usn = 1;
    wr16(buf + usa_ofs, (uint16_t)usn);
    for (size_t i = 1; i < usa_cnt; i++) {
        size_t pos = i * 512 - 2;
        memcpy(buf + usa_ofs + 2 * i, buf + pos, 2);
        wr16(buf + pos, (uint16_t)usn);
    }
}

/* ================================================================ data runs */

dimg_err ntfs_runs_push(runvec *rv, int64_t vcn, int64_t lcn, int64_t len) {
    if (rv->n == rv->cap) {
        size_t cap = rv->cap ? rv->cap * 2 : 8;
        nrun *v = realloc(rv->v, cap * sizeof *v);
        if (!v) return nomem();
        rv->v = v; rv->cap = cap;
    }
    rv->v[rv->n++] = (nrun){vcn, lcn, len};
    return DIMG_OK;
}

static void runs_free(runvec *rv) { free(rv->v); rv->v = NULL; rv->n = rv->cap = 0; }

static dimg_err runs_copy(runvec *dst, const runvec *src) {
    runvec t = {0};
    for (size_t i = 0; i < src->n; i++) {
        dimg_err e = ntfs_runs_push(&t, src->v[i].vcn, src->v[i].lcn, src->v[i].len);
        if (e) { runs_free(&t); return e; }
    }
    runs_free(dst);
    *dst = t;
    return DIMG_OK;
}

static dimg_err runs_append(runvec *dst, const runvec *src) {
    for (size_t i = 0; i < src->n; i++) TRY(ntfs_runs_push(dst, src->v[i].vcn, src->v[i].lcn, src->v[i].len));
    return DIMG_OK;
}

static int64_t sext(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    if (n < 8 && (p[n - 1] & 0x80)) v |= ~0ULL << (8 * n);
    return (int64_t)v;
}

static dimg_err decode_runs(const uint8_t *data, size_t len, size_t pos, int64_t start_vcn, runvec *out) {
    int64_t vcn = start_vcn, lcn = 0;
    while (pos < len) {
        uint8_t hdr = data[pos];
        if (!hdr) break;
        unsigned ls = hdr & 0x0F, os = hdr >> 4;
        pos++;
        if (ls == 0 || ls > 8 || os > 8 || pos + ls + os > len) return dimg_fail(DIMG_ECORRUPT, "corrupt runlist");
        int64_t length = sext(data + pos, ls);
        pos += ls;
        if (length <= 0) return dimg_fail(DIMG_ECORRUPT, "corrupt runlist length");
        if (os) {
            lcn = (int64_t)((uint64_t)lcn + (uint64_t)sext(data + pos, os));
            pos += os;
            if (lcn < 0) return dimg_fail(DIMG_ECORRUPT, "corrupt runlist (negative LCN)");
            TRY(ntfs_runs_push(out, vcn, lcn, length));
        } else {
            TRY(ntfs_runs_push(out, vcn, -1, length));
        }
        if (vcn > INT64_MAX - length) return dimg_fail(DIMG_ECORRUPT, "corrupt runlist (VCN overflow)");
        vcn += length;
    }
    return DIMG_OK;
}

static unsigned sbytes(int64_t v, uint8_t *out) {
    unsigned n = 1;
    while (n < 8) {
        int64_t lim = (int64_t)1 << (8 * n - 1);
        if (v >= -lim && v < lim) break;
        n++;
    }
    for (unsigned i = 0; i < n; i++) out[i] = (uint8_t)((uint64_t)v >> (8 * i));
    return n;
}

/* encoded size (with terminating 0) when out == NULL */
static size_t encode_runs(const runvec *rv, uint8_t *out) {
    size_t pos = 0;
    int64_t prev = 0;
    for (size_t i = 0; i < rv->n; i++) {
        uint8_t lb[8], ob[8];
        unsigned ln = sbytes(rv->v[i].len, lb);
        if (rv->v[i].lcn < 0) {
            if (out) { out[pos] = (uint8_t)ln; memcpy(out + pos + 1, lb, ln); }
            pos += 1 + ln;
        } else {
            unsigned on = sbytes(rv->v[i].lcn - prev, ob);
            prev = rv->v[i].lcn;
            if (out) { out[pos] = (uint8_t)(ln | on << 4); memcpy(out + pos + 1, lb, ln); memcpy(out + pos + 1 + ln, ob, on); }
            pos += 1 + ln + on;
        }
    }
    if (out) out[pos] = 0;
    return pos + 1;
}

static void merge_runs(runvec *rv) {
    size_t k = 0;
    for (size_t i = 0; i < rv->n; i++) {
        nrun r = rv->v[i];
        if (k) {
            nrun *o = &rv->v[k - 1];
            if (o->lcn >= 0 && r.lcn >= 0 && o->lcn + o->len == r.lcn && o->vcn + o->len == r.vcn) { o->len += r.len; continue; }
            if (o->lcn < 0 && r.lcn < 0 && o->vcn + o->len == r.vcn) { o->len += r.len; continue; }
        }
        rv->v[k++] = r;
    }
    rv->n = k;
}

/* ================================================================ LZNT1 */

static dimg_err lznt1_decompress(const uint8_t *data, size_t len, size_t out_len, uint8_t *dst) {
    bbuf out = {0};
    size_t pos = 0;
    dimg_err e = DIMG_OK;
    while (pos + 2 <= len && out.n < out_len) {
        unsigned hdr = rd16(data + pos);
        pos += 2;
        if (!hdr) break;
        size_t size = (hdr & 0x0FFF) + 1;
        const uint8_t *chunk = data + pos;
        size_t clen = pos + size <= len ? size : (pos < len ? len - pos : 0);
        pos += size;
        if (!(hdr & 0x8000)) { CHK(bb_put(&out, chunk, clen)); continue; }
        size_t start = out.n, i = 0;
        while (i < clen) {
            unsigned flags = chunk[i++];
            for (int bit = 0; bit < 8; bit++) {
                if (i >= clen) break;
                if (!(flags & (1u << bit))) { CHK(bb_put(&out, chunk + i, 1)); i++; continue; }
                if (i + 2 > clen) break;
                unsigned tok = chunk[i] | chunk[i + 1] << 8;
                i += 2;
                size_t p = out.n - start - 1;
                unsigned shift = 12;
                if (out.n - start >= 1)
                    while (p >= 0x10) { shift--; p >>= 1; }
                size_t length = (tok & ((1u << shift) - 1)) + 3, back = (tok >> shift) + 1;
                if (back > out.n - start) { e = dimg_fail(DIMG_ECORRUPT, "corrupt LZNT1 stream"); goto out; }
                CHK(bb_reserve(&out, length));
                for (size_t k = 0; k < length; k++) { out.p[out.n] = out.p[out.n - back]; out.n++; }
            }
        }
        if (pos + 2 <= len && rd16(data + pos)) CHK(bb_zero(&out, (4096 - (out.n - start) % 4096) % 4096));
    }
    memset(dst, 0, out_len);
    if (out.n) memcpy(dst, out.p, out.n < out_len ? out.n : out_len);
out:
    free(out.p);
    return e;
}

/* ================================================================ attributes */

nattr *ntfs_attr_new(uint32_t type, const char *ascii_name, int nonres) {
    nattr *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->type = type;
    a->nonres = nonres;
    a->highest_vcn = -1;
    for (size_t i = 0; ascii_name && ascii_name[i] && i < 255; i++) a->name[a->nlen++] = (uint8_t)ascii_name[i];
    return a;
}

void ntfs_attr_free(nattr *a) {
    if (!a) return;
    free(a->value); free(a->raw); runs_free(&a->runs);
    free(a);
}

void ntfs_attr_touch(nattr *a) { free(a->raw); a->raw = NULL; a->rawlen = 0; }

dimg_err ntfs_attr_set_value(nattr *a, const void *v, size_t n) {
    uint8_t *p = malloc(n ? n : 1);
    if (!p) return nomem();
    if (n) memcpy(p, v, n);
    free(a->value);
    a->value = p; a->vlen = n;
    ntfs_attr_touch(a);
    return DIMG_OK;
}

static int name_is(const nattr *a, const char *ascii) {
    size_t n = strlen(ascii);
    if (a->nlen != n) return 0;
    for (size_t i = 0; i < n; i++) if (a->name[i] != (uint8_t)ascii[i]) return 0;
    return 1;
}

static dimg_err attr_parse(const uint8_t *buf, size_t buflen, size_t off, nattr **out) {
    if (off + 0x18 > buflen) return dimg_fail(DIMG_ECORRUPT, "corrupt attribute length");
    const uint8_t *b = buf + off;
    uint32_t type = rd32(b), length = rd32(b + 4);
    unsigned nonres = b[8], nlen = b[9], noff = rd16(b + 10);
    if (length < 0x18 || off + length > buflen) return dimg_fail(DIMG_ECORRUPT, "corrupt attribute length");
    nattr *a = ntfs_attr_new(type, NULL, nonres != 0);
    if (!a) return nomem();
    a->flags = rd16(b + 12);
    a->instance = rd16(b + 14);
    a->raw = malloc(length);
    if (!a->raw) { ntfs_attr_free(a); return nomem(); }
    memcpy(a->raw, b, length);
    a->rawlen = length;
    if (nlen) {
        if (noff + 2 * nlen > length) { ntfs_attr_free(a); return dimg_fail(DIMG_ECORRUPT, "corrupt attribute name"); }
        for (unsigned i = 0; i < nlen; i++) a->name[i] = rd16(b + noff + 2 * i);
        a->nlen = (uint8_t)nlen;
    }
    dimg_err e = DIMG_OK;
    if (!nonres) {
        uint32_t vlen = rd32(b + 0x10);
        unsigned voff = rd16(b + 0x14);
        a->res_flags = b[0x16];
        if ((uint64_t)voff + vlen > length) { ntfs_attr_free(a); return dimg_fail(DIMG_ECORRUPT, "corrupt resident attribute"); }
        uint8_t *v = malloc(vlen ? vlen : 1);
        if (!v) { ntfs_attr_free(a); return nomem(); }
        if (vlen) memcpy(v, b + voff, vlen);
        a->value = v; a->vlen = vlen;
    } else {
        if (length < 0x40) { ntfs_attr_free(a); return dimg_fail(DIMG_ECORRUPT, "corrupt non-resident attribute"); }
        a->lowest_vcn = (int64_t)rd64(b + 0x10);
        a->highest_vcn = (int64_t)rd64(b + 0x18);
        unsigned mp = rd16(b + 0x20);
        a->comp_unit = rd16(b + 0x22);
        a->alloc_size = rd64(b + 0x28);
        a->data_size = rd64(b + 0x30);
        a->init_size = rd64(b + 0x38);
        if (a->comp_unit && length >= 0x48) a->comp_size = rd64(b + 0x40);
        if (a->lowest_vcn < 0) e = dimg_fail(DIMG_ECORRUPT, "corrupt non-resident attribute");
        if (!e) e = decode_runs(b, length, mp, a->lowest_vcn, &a->runs);
        if (e) { ntfs_attr_free(a); return e; }
    }
    *out = a;
    return DIMG_OK;
}

static size_t attr_len(const nattr *a) {
    if (a->raw) return a->rawlen;
    size_t nb = 2 * (size_t)a->nlen;
    if (!a->nonres) {
        size_t voff = nb ? align8(0x18 + nb) : 0x18;
        return align8(voff + a->vlen);
    }
    size_t hdr = a->comp_unit ? 0x48 : 0x40;
    return align8(align8(hdr + nb) + encode_runs(&a->runs, NULL));
}

/* out must hold attr_len(a) bytes */
static void attr_bytes(const nattr *a, uint8_t *b) {
    if (a->raw) { memcpy(b, a->raw, a->rawlen); return; }
    size_t nb = 2 * (size_t)a->nlen, length = attr_len(a);
    memset(b, 0, length);
    wr32(b, a->type);
    wr32(b + 4, (uint32_t)length);
    b[9] = a->nlen;
    wr16(b + 12, a->flags);
    wr16(b + 14, a->instance);
    if (!a->nonres) {
        size_t voff = nb ? align8(0x18 + nb) : 0x18;
        b[8] = 0;
        wr16(b + 10, nb ? 0x18 : 0);
        wr32(b + 0x10, (uint32_t)a->vlen);
        wr16(b + 0x14, (uint16_t)voff);
        b[0x16] = a->res_flags;
        for (size_t i = 0; i < a->nlen; i++) wr16(b + 0x18 + 2 * i, a->name[i]);
        if (a->vlen) memcpy(b + voff, a->value, a->vlen);
        return;
    }
    size_t hdr = a->comp_unit ? 0x48 : 0x40, mp_off = align8(hdr + nb);
    b[8] = 1;
    wr16(b + 10, (uint16_t)(nb ? hdr : 0));
    wr64(b + 0x10, (uint64_t)a->lowest_vcn);
    wr64(b + 0x18, (uint64_t)a->highest_vcn);
    wr16(b + 0x20, (uint16_t)mp_off);
    wr16(b + 0x22, a->comp_unit);
    wr64(b + 0x28, a->alloc_size);
    wr64(b + 0x30, a->data_size);
    wr64(b + 0x38, a->init_size);
    if (a->comp_unit) wr64(b + 0x40, a->comp_size);
    for (size_t i = 0; i < a->nlen; i++) wr16(b + hdr + 2 * i, a->name[i]);
    encode_runs(&a->runs, b + mp_off);
}

static dimg_err attr_pin(nattr *a) {
    if (a->raw) return DIMG_OK;
    size_t n = attr_len(a);
    uint8_t *p = malloc(n);
    if (!p) return nomem();
    attr_bytes(a, p);
    a->raw = p; a->rawlen = n;
    return DIMG_OK;
}

/* ================================================================ records */

nrec *ntfs_rec_new(uint64_t num) {
    nrec *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->num = num;
    r->seq = 1;
    return r;
}

void ntfs_rec_free(nrec *r) {
    if (!r) return;
    for (size_t i = 0; i < r->na; i++) ntfs_attr_free(r->a[i]);
    free(r->a);
    free(r);
}

static dimg_err rec_push(nrec *r, nattr *a) {
    if (r->na == r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 8;
        nattr **v = realloc(r->a, cap * sizeof *v);
        if (!v) return nomem();
        r->a = v; r->cap = cap;
    }
    r->a[r->na++] = a;
    return DIMG_OK;
}

dimg_err ntfs_rec_add(nrec *r, nattr *a) {
    a->instance = r->next_inst;
    r->next_inst = (uint16_t)(r->next_inst + 1);
    ntfs_attr_touch(a);
    dimg_err e = rec_push(r, a);
    if (e) ntfs_attr_free(a);
    return e;
}

/* detach a from r (does not free) */
static int rec_remove(nrec *r, const nattr *a) {
    for (size_t i = 0; i < r->na; i++)
        if (r->a[i] == a) {
            memmove(r->a + i, r->a + i + 1, (r->na - i - 1) * sizeof *r->a);
            r->na--;
            return 1;
        }
    return 0;
}

static int rec_has(const nrec *r, const nattr *a) {
    for (size_t i = 0; i < r->na; i++) if (r->a[i] == a) return 1;
    return 0;
}

static nattr *rec_find(const nrec *r, uint32_t type, const char *name) {
    for (size_t i = 0; i < r->na; i++)
        if (r->a[i]->type == type && name_is(r->a[i], name)) return r->a[i];
    return NULL;
}

static uint16_t g_up_default[65536];
static int g_up_ready;

static const uint16_t *default_upcase(void) {
    if (!g_up_ready) { ntfs_build_upcase(g_up_default); g_up_ready = 1; }
    return g_up_default;
}

void ntfs_build_upcase(uint16_t *tab) {
    for (unsigned i = 0; i < 65536; i++) tab[i] = (uint16_t)i;
    for (size_t k = 0; k < sizeof UPCASE_RUNS / sizeof UPCASE_RUNS[0]; k++) {
        unsigned step = UPCASE_RUNS[k].step ? UPCASE_RUNS[k].step : 1;
        for (unsigned c = UPCASE_RUNS[k].start; c <= UPCASE_RUNS[k].end; c += step)
            tab[c] = (uint16_t)((int32_t)c + UPCASE_RUNS[k].delta);
    }
}

static int attr_order(const nattr *x, const nattr *y) {
    if (x->type != y->type) return x->type < y->type ? -1 : 1;
    const uint16_t *up = default_upcase();
    for (size_t i = 0; i < x->nlen && i < y->nlen; i++) {
        uint16_t a = up[x->name[i]], b = up[y->name[i]];
        if (a != b) return a < b ? -1 : 1;
    }
    if (x->nlen != y->nlen) return x->nlen < y->nlen ? -1 : 1;
    if (x->lowest_vcn != y->lowest_vcn) return x->lowest_vcn < y->lowest_vcn ? -1 : 1;
    return 0;
}

static void rec_sort(nrec *r) { /* stable insertion sort */
    for (size_t i = 1; i < r->na; i++) {
        nattr *k = r->a[i];
        size_t j = i;
        while (j && attr_order(r->a[j - 1], k) > 0) { r->a[j] = r->a[j - 1]; j--; }
        r->a[j] = k;
    }
}

static size_t rec_first(uint32_t rs) { return align8(0x30 + 2 * (rs / 512 + 1)); }

static size_t rec_used(nrec *r, uint32_t rs) {
    size_t used = rec_first(rs) + 8;
    for (size_t i = 0; i < r->na; i++) used += attr_len(r->a[i]);
    return used;
}

static int rec_fits(nrec *r, uint32_t rs) {
    rec_sort(r);
    return rec_used(r, rs) <= rs;
}

dimg_err ntfs_rec_build(nrec *r, uint32_t rs, uint8_t *b) {
    size_t usa_cnt = rs / 512 + 1, first = rec_first(rs);
    rec_sort(r);
    size_t used = rec_used(r, rs);
    if (used > rs) return dimg_fail(DIMG_ENOSPC, "MFT record %" PRIu64 " is full", r->num);
    memset(b, 0, rs);
    memcpy(b, "FILE", 4);
    wr16(b + 4, 0x30);
    wr16(b + 6, (uint16_t)usa_cnt);
    wr64(b + 8, r->lsn);
    wr16(b + 16, r->seq);
    wr16(b + 18, r->links);
    wr16(b + 20, (uint16_t)first);
    wr16(b + 22, r->flags);
    wr32(b + 24, (uint32_t)used);
    wr32(b + 28, rs);
    wr64(b + 32, r->base_ref);
    wr16(b + 40, r->next_inst);
    wr16(b + 42, 0);
    wr32(b + 44, (uint32_t)r->num);
    wr16(b + 0x30, r->usn);
    size_t pos = first;
    for (size_t i = 0; i < r->na; i++) {
        attr_bytes(r->a[i], b + pos);
        pos += attr_len(r->a[i]);
    }
    wr32(b + pos, AT_END);
    return DIMG_OK;
}

/* raw: rs bytes, modified (fixups removed) */
static dimg_err rec_parse(uint64_t num, uint8_t *raw, size_t rs, nrec **out) {
    nrec *r = ntfs_rec_new(num);
    if (!r) return nomem();
    if (memcmp(raw, "FILE", 4)) { *out = r; return DIMG_OK; }
    dimg_err e = unprotect(raw, rs, "FILE");
    if (e) { ntfs_rec_free(r); return e; }
    if (rs < 0x30 || rd16(raw + 4) + 2u > rs) { ntfs_rec_free(r); return dimg_fail(DIMG_ECORRUPT, "corrupt MFT record %" PRIu64, num); }
    r->usn = rd16(raw + rd16(raw + 4));
    r->lsn = rd64(raw + 8);
    r->seq = rd16(raw + 16);
    r->links = rd16(raw + 18);
    size_t first = rd16(raw + 20);
    r->flags = rd16(raw + 22);
    size_t used = rd32(raw + 24);
    r->base_ref = rd64(raw + 32);
    r->next_inst = rd16(raw + 40);
    r->valid = 1;
    size_t pos = first, end = used < rs ? used : rs;
    while (pos + 4 <= end) {
        if (rd32(raw + pos) == AT_END) break;
        nattr *a = NULL;
        e = attr_parse(raw, rs, pos, &a);
        if (e) { ntfs_rec_free(r); return e; }
        if ((e = rec_push(r, a))) { ntfs_attr_free(a); ntfs_rec_free(r); return e; }
        pos += a->rawlen;
    }
    *out = r;
    return DIMG_OK;
}

static int rec_in_use(const nrec *r) { return r->valid && (r->flags & MFT_IN_USE); }

size_t ntfs_mk_end(uint8_t *out, int64_t sub) {
    size_t length = sub >= 0 ? 24 : 16;
    memset(out, 0, length);
    wr16(out + 8, (uint16_t)length);
    wr16(out + 12, (uint16_t)(IE_LAST | (sub >= 0 ? IE_SUBNODE : 0)));
    if (sub >= 0) wr64(out + 16, (uint64_t)sub);
    return length;
}

/* entry length for key of klen bytes */
static size_t ent_len(size_t klen, int has_sub) { return 16 + align8(klen) + (has_sub ? 8 : 0); }

static dimg_err mk_entry(bbuf *b, uint64_t ref, const uint8_t *key, size_t klen, int64_t sub) {
    size_t length = ent_len(klen, sub >= 0);
    TRY(bb_reserve(b, length));
    uint8_t *p = b->p + b->n;
    memset(p, 0, length);
    wr64(p, ref);
    wr16(p + 8, (uint16_t)length);
    wr16(p + 10, (uint16_t)klen);
    wr16(p + 12, sub >= 0 ? IE_SUBNODE : 0);
    memcpy(p + 16, key, klen);
    if (sub >= 0) wr64(p + length - 8, (uint64_t)sub);
    b->n += length;
    return DIMG_OK;
}

static dimg_err mk_end(bbuf *b, int64_t sub) {
    uint8_t t[24];
    size_t n = ntfs_mk_end(t, sub);
    return bb_put(b, t, n);
}

/* ================================================================ file system state */

typedef struct {
    uint64_t num;
    nrec *base;
    nrec **ext; /* extension records in $ATTRIBUTE_LIST order of first appearance */
    size_t next;
    int has_alist;
} ninode;

typedef struct {
    dimg_fs base;
    bdev_t *dev;
    uint32_t bps, cs, rs, ibs;
    uint64_t total_sectors, mft_lcn, mftmirr_lcn, serial, total_clusters;
    int read_only, was_dirty, depth;
    uint8_t *cbm; size_t cbm_len;     /* $Bitmap cache (NULL = not loaded) */
    uint8_t *mftbm; size_t mftbm_len; /* $MFT:$BITMAP cache */
    int64_t nfree;                    /* -1 = unknown */
    runvec mft_runs;
    uint64_t mft_size;
    uint16_t *up;
    runvec mirr_runs;
    uint64_t mirr_count;
} ntfs;

static void ino_free(ninode *ino) {
    if (!ino) return;
    ntfs_rec_free(ino->base);
    for (size_t i = 0; i < ino->next; i++) ntfs_rec_free(ino->ext[i]);
    free(ino->ext);
    free(ino);
}

static size_t ino_nrec(const ninode *ino) { return 1 + ino->next; }
static nrec *ino_rec(const ninode *ino, size_t i) { return i ? ino->ext[i - 1] : ino->base; }
static uint64_t ino_ref(const ninode *ino) { return ino->num | (uint64_t)ino->base->seq << 48; }
static int ino_is_dir(const ninode *ino) { return (ino->base->flags & MFT_DIRECTORY) != 0; }

static dimg_err ino_extents(const ninode *ino, uint32_t type, const char *name, nattr ***out, size_t *n) {
    size_t cnt = 0;
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na; i++) cnt += rec->a[i]->type == type && name_is(rec->a[i], name);
    }
    nattr **v = malloc((cnt ? cnt : 1) * sizeof *v);
    if (!v) return nomem();
    size_t k = 0;
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na; i++)
            if (rec->a[i]->type == type && name_is(rec->a[i], name)) {
                nattr *a = rec->a[i];
                size_t j = k++;
                while (j && v[j - 1]->lowest_vcn > a->lowest_vcn) { v[j] = v[j - 1]; j--; }
                v[j] = a;
            }
    }
    *out = v; *n = cnt;
    return DIMG_OK;
}

static nattr *ino_first(const ninode *ino, uint32_t type, const char *name) {
    nattr *best = NULL;
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na; i++) {
            nattr *a = rec->a[i];
            if (a->type == type && name_is(a, name) && (!best || a->lowest_vcn < best->lowest_vcn)) best = a;
        }
    }
    return best;
}

static nrec *ino_rec_of(const ninode *ino, const nattr *a) {
    for (size_t r = 0; r < ino_nrec(ino); r++)
        if (rec_has(ino_rec(ino, r), a)) return ino_rec(ino, r);
    return NULL;
}

static dimg_err concat_runs(nattr **ex, size_t n, runvec *out) {
    for (size_t i = 0; i < n; i++) TRY(runs_append(out, &ex[i]->runs));
    return DIMG_OK;
}

/* ================================================================ low level I/O */

static dimg_err run_span(const ntfs *fs, const nrun *r, uint64_t *start, uint64_t *end) {
    uint64_t lim = UINT64_MAX / 2 / fs->cs;
    if ((uint64_t)r->vcn > lim || (uint64_t)r->len > lim || (uint64_t)(r->vcn + r->len) > lim || (r->lcn >= 0 && (uint64_t)r->lcn > lim))
        return dimg_fail(DIMG_ECORRUPT, "corrupt runlist (out of range)");
    *start = (uint64_t)r->vcn * fs->cs;
    *end = (uint64_t)(r->vcn + r->len) * fs->cs;
    return DIMG_OK;
}

static dimg_err read_runs(ntfs *fs, const runvec *rv, uint64_t off, size_t length, uint8_t *out) {
    memset(out, 0, length);
    uint64_t end = off + length;
    for (size_t i = 0; i < rv->n; i++) {
        const nrun *r = &rv->v[i];
        uint64_t rs_ = 0, re_ = 0;
        TRY(run_span(fs, r, &rs_, &re_));
        if (re_ <= off || rs_ >= end) continue;
        uint64_t a = off > rs_ ? off : rs_, b = end < re_ ? end : re_;
        if (r->lcn >= 0) TRY(bdev_read(fs->dev, (uint64_t)r->lcn * fs->cs + (a - rs_), out + (a - off), (size_t)(b - a)));
    }
    return DIMG_OK;
}

static dimg_err write_runs(ntfs *fs, const runvec *rv, uint64_t off, const uint8_t *data, size_t length) {
    uint64_t end = off + length, done = 0;
    for (size_t i = 0; i < rv->n; i++) {
        const nrun *r = &rv->v[i];
        uint64_t rs_ = 0, re_ = 0;
        TRY(run_span(fs, r, &rs_, &re_));
        if (re_ <= off || rs_ >= end) continue;
        if (r->lcn < 0) return dimg_fail(DIMG_EUNSUPP, "write into sparse run is not supported");
        uint64_t a = off > rs_ ? off : rs_, b = end < re_ ? end : re_;
        TRY(bdev_write(fs->dev, (uint64_t)r->lcn * fs->cs + (a - rs_), data + (a - off), (size_t)(b - a)));
        done += b - a;
    }
    if (done != length) return dimg_fail(DIMG_ECORRUPT, "write beyond allocated runs");
    return DIMG_OK;
}

static dimg_err check_writable(const ntfs *fs) {
    if (fs->read_only) return dimg_fail(DIMG_EROFS, "filesystem is opened read-only");
    return DIMG_OK;
}

static dimg_err read_record(ntfs *fs, uint64_t num, nrec **out) {
    if (num >= fs->mft_size / fs->rs) return dimg_fail(DIMG_ECORRUPT, "MFT record %" PRIu64 " out of range", num);
    uint8_t *buf = malloc(fs->rs);
    if (!buf) return nomem();
    dimg_err e = read_runs(fs, &fs->mft_runs, num * fs->rs, fs->rs, buf);
    if (!e) e = rec_parse(num, buf, fs->rs, out);
    free(buf);
    return e;
}

static dimg_err write_record(ntfs *fs, nrec *rec) {
    TRY(check_writable(fs));
    uint8_t *buf = malloc(fs->rs);
    if (!buf) return nomem();
    dimg_err e = ntfs_rec_build(rec, fs->rs, buf);
    if (!e) {
        ntfs_protect(buf);
        rec->usn = rd16(buf + 0x30);
        for (size_t i = 0; i < rec->na && !e; i++) e = attr_pin(rec->a[i]);
    }
    if (!e) e = write_runs(fs, &fs->mft_runs, rec->num * fs->rs, buf, fs->rs);
    if (!e && rec->num < fs->mirr_count) e = write_runs(fs, &fs->mirr_runs, rec->num * fs->rs, buf, fs->rs);
    free(buf);
    return e;
}

static dimg_err ino_add_ext(ninode *ino, nrec *r) {
    nrec **v = realloc(ino->ext, (ino->next + 1) * sizeof *v);
    if (!v) return nomem();
    ino->ext = v;
    ino->ext[ino->next++] = r;
    return DIMG_OK;
}

static dimg_err attr_value_data(ntfs *fs, const nattr *a, uint8_t **data, size_t *len);

/* takes ownership of base */
static dimg_err load_inode_from(ntfs *fs, nrec *base, ninode **out) {
    ninode *ino = calloc(1, sizeof *ino);
    if (!ino) { ntfs_rec_free(base); return nomem(); }
    ino->num = base->num;
    ino->base = base;
    nattr *al = rec_find(base, AT_ATTRIBUTE_LIST, "");
    if (!al) { *out = ino; return DIMG_OK; }
    ino->has_alist = 1;
    uint8_t *data = NULL;
    size_t len = 0;
    dimg_err e = attr_value_data(fs, al, &data, &len);
    if (e) { ino_free(ino); return e; }
    for (size_t pos = 0; pos + 0x1A <= len;) {
        size_t length = rd16(data + pos + 4);
        if (length < 0x1A) break;
        uint64_t n = rd64(data + pos + 0x10) & REF_MASK;
        int have = n == base->num;
        for (size_t i = 0; i < ino->next && !have; i++) have = ino->ext[i]->num == n;
        if (!have) {
            nrec *r;
            e = read_record(fs, n, &r);
            if (!e && (e = ino_add_ext(ino, r))) ntfs_rec_free(r);
            if (e) break;
        }
        pos += length;
    }
    free(data);
    if (e) { ino_free(ino); return e; }
    *out = ino;
    return DIMG_OK;
}

static dimg_err load_inode(ntfs *fs, uint64_t num, ninode **out) {
    nrec *base;
    TRY(read_record(fs, num, &base));
    if (!rec_in_use(base)) {
        ntfs_rec_free(base);
        return dimg_fail(DIMG_ECORRUPT, "MFT record %" PRIu64 " is not in use", num);
    }
    return load_inode_from(fs, base, out);
}

/* ---------------------------------------------------------------- attribute contents */

static int64_t vcn_to_lcn(const runvec *rv, int64_t vcn) { /* -1 = sparse / not mapped */
    size_t lo = 0, hi = rv->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const nrun *r = &rv->v[mid];
        if (vcn < r->vcn) hi = mid;
        else if (vcn >= r->vcn + r->len) lo = mid + 1;
        else return r->lcn < 0 ? -1 : r->lcn + (vcn - r->vcn);
    }
    for (size_t i = 0; i < rv->n; i++) /* unsorted runlist: linear fallback */
        if (vcn >= rv->v[i].vcn && vcn < rv->v[i].vcn + rv->v[i].len) return rv->v[i].lcn < 0 ? -1 : rv->v[i].lcn + (vcn - rv->v[i].vcn);
    return -1;
}

static dimg_err read_compressed(ntfs *fs, const runvec *rv, unsigned cu_log, uint64_t size, uint8_t *out) {
    if (cu_log > 16) return dimg_fail(DIMG_ECORRUPT, "bad compression unit");
    uint64_t cu = 1u << cu_log, cs = fs->cs, nclu = (size + cs - 1) / cs;
    size_t ub = (size_t)(cu * cs);
    uint8_t *raw = malloc(ub), *dec = malloc(ub);
    int64_t *lcns = malloc(cu * sizeof *lcns);
    dimg_err e = DIMG_OK;
    if (!raw || !dec || !lcns) { e = nomem(); goto out; }
    for (uint64_t u = 0; u < nclu; u += cu) {
        size_t nalloc = 0;
        for (uint64_t i = 0; i < cu; i++) {
            lcns[i] = vcn_to_lcn(rv, (int64_t)(u + i));
            if (lcns[i] >= 0) nalloc++;
        }
        uint64_t off = u * cs, take = size - off < ub ? size - off : ub;
        if (!nalloc) { memset(out + off, 0, (size_t)take); continue; }
        size_t k = 0;
        for (uint64_t i = 0; i < cu; i++)
            if (lcns[i] >= 0) { CHK(bdev_read(fs->dev, (uint64_t)lcns[i] * cs, raw + k * cs, cs)); k++; }
        if (nalloc == cu) memcpy(out + off, raw, (size_t)take);
        else {
            CHK(lznt1_decompress(raw, nalloc * cs, ub, dec));
            memcpy(out + off, dec, (size_t)take);
        }
    }
out:
    free(raw); free(dec); free(lcns);
    return e;
}

/* contents of an attribute given all its extents */
static dimg_err attr_data(ntfs *fs, nattr **ex, size_t n, uint8_t **data, size_t *len) {
    if (!n) {
        *data = malloc(1);
        if (!*data) return nomem();
        *len = 0;
        return DIMG_OK;
    }
    nattr *a0 = ex[0];
    if (!a0->nonres) {
        *data = malloc(a0->vlen ? a0->vlen : 1);
        if (!*data) return nomem();
        if (a0->vlen) memcpy(*data, a0->value, a0->vlen);
        *len = a0->vlen;
        return DIMG_OK;
    }
    if (a0->flags & ATTR_ENCRYPTED) return dimg_fail(DIMG_EUNSUPP, "encrypted attributes are not supported");
    uint64_t size = a0->data_size, init = a0->init_size < size ? a0->init_size : size;
    if (size > ((uint64_t)SIZE_MAX >> 2)) return dimg_fail(DIMG_ENOMEM, "attribute too large (%" PRIu64 " bytes)", size);
    runvec rv = {0};
    dimg_err e = concat_runs(ex, n, &rv);
    if (e) { runs_free(&rv); return e; }
    uint64_t cover = 0; /* bytes covered by the runlist (sparse runs included) */
    for (size_t i = 0; i < rv.n; i++) {
        uint64_t rs_ = 0, re_ = 0;
        if (run_span(fs, &rv.v[i], &rs_, &re_)) { re_ = 0; }
        if (re_ > cover) cover = re_;
    }
    if (size > cover && size > fs->dev->size) {
        runs_free(&rv);
        return dimg_fail(DIMG_ECORRUPT, "attribute size %" PRIu64 " exceeds its runlist and the volume", size);
    }
    uint8_t *buf = malloc(size ? (size_t)size : 1);
    if (!buf) e = nomem();
    if (!e) {
        if ((a0->flags & ATTR_COMPRESSED) && a0->comp_unit) e = read_compressed(fs, &rv, a0->comp_unit, size, buf);
        else e = read_runs(fs, &rv, 0, (size_t)init, buf);
    }
    runs_free(&rv);
    if (e) { free(buf); return e; }
    if (init < size) memset(buf + init, 0, (size_t)(size - init));
    *data = buf;
    *len = (size_t)size;
    return DIMG_OK;
}

static dimg_err attr_value_data(ntfs *fs, const nattr *a, uint8_t **data, size_t *len) {
    nattr *one = (nattr *)a;
    return attr_data(fs, &one, 1, data, len);
}

static dimg_err ino_attr_data(ntfs *fs, const ninode *ino, uint32_t type, const char *name, uint8_t **data, size_t *len) {
    nattr **ex;
    size_t n;
    TRY(ino_extents(ino, type, name, &ex, &n));
    dimg_err e = attr_data(fs, ex, n, data, len);
    free(ex);
    return e;
}

static void load_upcase(ntfs *fs) {
    ninode *ino;
    uint8_t *data = NULL;
    size_t len = 0;
    if (!load_inode(fs, 10, &ino)) {
        if (ino_attr_data(fs, ino, AT_DATA, "", &data, &len)) { data = NULL; len = 0; }
        ino_free(ino);
    }
    if (data && len >= 131072) for (size_t i = 0; i < 65536; i++) fs->up[i] = rd16(data + 2 * i);
    else memcpy(fs->up, default_upcase(), 65536 * sizeof *fs->up);
    free(data);
}

/* ================================================================ names and keys */

/* $FILE_NAME layout: parent@0 ctime@8 mtime@0x10 mft@0x18 atime@0x20 alloc@0x28 size@0x30 fattr@0x38 nlen@0x40 ns@0x41 name@0x42 */
static size_t key_units(const uint8_t *key, size_t klen, const uint8_t **p) {
    *p = key + 0x42;
    if (klen < 0x42) return 0;
    size_t n = key[0x40];
    if (0x42 + 2 * n > klen) n = (klen - 0x42) / 2;
    return n;
}

static int key_ns(const uint8_t *key, size_t klen) { return klen > 0x41 ? key[0x41] : 0; }
static uint64_t key_parent(const uint8_t *key, size_t klen) { return klen >= 8 ? rd64(key) & REF_MASK : 0; }

static int key_name_eq(const uint8_t *key, size_t klen, const uint16_t *name, size_t n) {
    const uint8_t *p;
    size_t kn = key_units(key, klen, &p);
    if (kn != n) return 0;
    for (size_t i = 0; i < n; i++) if (rd16(p + 2 * i) != name[i]) return 0;
    return 1;
}

static int key_names_eq(const uint8_t *k1, size_t l1, const uint8_t *k2, size_t l2) {
    const uint8_t *p1, *p2;
    size_t n1 = key_units(k1, l1, &p1), n2 = key_units(k2, l2, &p2);
    return n1 == n2 && !memcmp(p1, p2, 2 * n1);
}

/* compare upcased units (Python tuple comparison) */
static int cmp_up(const ntfs *fs, const uint8_t *a, size_t an, const uint16_t *b16, const uint8_t *b8, size_t bn) {
    for (size_t i = 0; i < an && i < bn; i++) {
        uint16_t x = fs->up[rd16(a + 2 * i)], y = fs->up[b16 ? b16[i] : rd16(b8 + 2 * i)];
        if (x != y) return x < y ? -1 : 1;
    }
    return an < bn ? -1 : an > bn;
}

/* collation key (upcased units, raw units) of two $FILE_NAME keys */
static int key_cmp(const ntfs *fs, const uint8_t *k1, size_t l1, const uint8_t *k2, size_t l2) {
    const uint8_t *p1, *p2;
    size_t n1 = key_units(k1, l1, &p1), n2 = key_units(k2, l2, &p2);
    int c = cmp_up(fs, p1, n1, NULL, p2, n2);
    if (c) return c;
    for (size_t i = 0; i < n1 && i < n2; i++) {
        uint16_t x = rd16(p1 + 2 * i), y = rd16(p2 + 2 * i);
        if (x != y) return x < y ? -1 : 1;
    }
    return n1 < n2 ? -1 : n1 > n2;
}

/* collation key of a key vs a plain name */
static int key_cmp_name(const ntfs *fs, const uint8_t *k, size_t kl, const uint16_t *name, size_t n) {
    const uint8_t *p;
    size_t kn = key_units(k, kl, &p);
    int c = cmp_up(fs, p, kn, name, NULL, n);
    if (c) return c;
    for (size_t i = 0; i < kn && i < n; i++) {
        uint16_t x = rd16(p + 2 * i);
        if (x != name[i]) return x < name[i] ? -1 : 1;
    }
    return kn < n ? -1 : kn > n;
}

static void key_to_utf8(const uint8_t *key, size_t klen, char *dst, size_t cap) {
    const uint8_t *p;
    size_t n = key_units(key, klen, &p);
    uint16_t u[255] = {0};
    for (size_t i = 0; i < n; i++) u[i] = rd16(p + 2 * i);
    dimg_utf16le_to_utf8(u, n, dst, cap);
    if (!cap) return;
    if (!n) dst[0] = 0;
}

/* UTF-8 path component -> UTF-16; returns 0 if longer than cap units */
static int to_u16(const char *s, uint16_t *out, size_t cap, size_t *n) {
    size_t need = dimg_utf8_to_utf16le(s, NULL, 0);
    if (need > cap) return 0;
    *n = dimg_utf8_to_utf16le(s, out, cap);
    return 1;
}

/* ================================================================ index reading */

typedef struct { uint64_t ref; uint16_t flags; const uint8_t *key; size_t klen; int64_t sub; } ient; /* sub < 0: none */
typedef struct { ient *v; size_t n, cap; } ientv;

static dimg_err iv_push(ientv *iv, ient x) {
    if (iv->n == iv->cap) {
        size_t cap = iv->cap ? iv->cap * 2 : 32;
        ient *v = realloc(iv->v, cap * sizeof *v);
        if (!v) return nomem();
        iv->v = v; iv->cap = cap;
    }
    iv->v[iv->n++] = x;
    return DIMG_OK;
}

/* entries of an index node (keys copied into ar); the last one is END */
static dimg_err parse_index_entries(arena *ar, const uint8_t *buf, size_t len, size_t hdr, ientv *out) {
    out->n = 0;
    if (hdr + 16 > len) return dimg_fail(DIMG_ECORRUPT, "corrupt index header");
    uint64_t eoff = rd32(buf + hdr), ilen = rd32(buf + hdr + 4);
    uint64_t pos = hdr + eoff, end = hdr + ilen < len ? hdr + ilen : len;
    while (pos + 16 <= end) {
        const uint8_t *p = buf + pos;
        size_t elen = rd16(p + 8), klen = rd16(p + 10);
        unsigned fl = rd16(p + 12);
        if (elen < 16 || pos + elen > len) return dimg_fail(DIMG_ECORRUPT, "corrupt index entry");
        ient x = {rd64(p), (uint16_t)fl, NULL, 0, -1};
        if (fl & IE_SUBNODE) {
            if (elen < 24) return dimg_fail(DIMG_ECORRUPT, "corrupt index entry");
            x.sub = (int64_t)(rd64(p + elen - 8) & 0x7FFFFFFFFFFFFFFFULL);
        }
        if (!(fl & IE_LAST)) {
            if (16 + klen > elen) return dimg_fail(DIMG_ECORRUPT, "corrupt index key");
            x.key = ar_dup(ar, p + 16, klen);
            if (!x.key) return nomem();
            x.klen = klen;
        }
        TRY(iv_push(out, x));
        if (fl & IE_LAST) break;
        pos += elen;
    }
    if (!out->n || !(out->v[out->n - 1].flags & IE_LAST)) return dimg_fail(DIMG_ECORRUPT, "index node without END entry");
    return DIMG_OK;
}

typedef struct {
    nattr *root;
    runvec runs; /* $INDEX_ALLOCATION runs */
    int have_ia;
    uint32_t bs, unit;
} ixsrc;

static uint32_t vcn_unit(const ntfs *fs, uint32_t bs) { return bs >= fs->cs ? fs->cs : 512; }

static dimg_err index_parts(ntfs *fs, const ninode *ino, ixsrc *s) {
    memset(s, 0, sizeof *s);
    s->root = ino_first(ino, AT_INDEX_ROOT, "$I30");
    if (!s->root) return dimg_fail(DIMG_ECORRUPT, "record %" PRIu64 " has no $I30 index", ino->num);
    if (s->root->vlen < 0x20) return dimg_fail(DIMG_ECORRUPT, "corrupt $INDEX_ROOT");
    nattr **ia;
    size_t nia;
    TRY(ino_extents(ino, AT_INDEX_ALLOCATION, "$I30", &ia, &nia));
    s->have_ia = nia > 0;
    dimg_err e = concat_runs(ia, nia, &s->runs);
    free(ia);
    if (e) { runs_free(&s->runs); return e; }
    s->bs = rd32(s->root->value + 8);
    if (!s->bs) s->bs = fs->ibs;
    if (s->bs < 256 || s->bs > (1u << 24)) { runs_free(&s->runs); return dimg_fail(DIMG_ECORRUPT, "bad index block size"); }
    s->unit = vcn_unit(fs, s->bs);
    return DIMG_OK;
}

static dimg_err read_index_block(ntfs *fs, const ixsrc *s, int64_t vcn, uint8_t *buf) {
    if (!s->have_ia) return dimg_fail(DIMG_ECORRUPT, "index refers to missing $INDEX_ALLOCATION");
    if (vcn < 0 || (uint64_t)vcn > (1ULL << 40)) return dimg_fail(DIMG_ECORRUPT, "bad index VCN");
    TRY(read_runs(fs, &s->runs, (uint64_t)vcn * s->unit, s->bs, buf));
    return unprotect(buf, s->bs, "INDX");
}

static dimg_err node_entries(ntfs *fs, const ixsrc *s, arena *ar, int64_t vcn, uint8_t *blk, ientv *out) {
    if (vcn < 0) return parse_index_entries(ar, s->root->value, s->root->vlen, 0x10, out);
    TRY(read_index_block(fs, s, vcn, blk));
    return parse_index_entries(ar, blk, s->bs, 0x18, out);
}

typedef struct { int64_t *v; size_t n, cap; } i64v;

static dimg_err walk_index(ntfs *fs, const ixsrc *s, arena *ar, int64_t vcn, int depth, i64v *seen, uint8_t *blk, ientv *out) {
    if (depth > 32) return dimg_fail(DIMG_ECORRUPT, "index tree too deep");
    ientv node = {0};
    dimg_err e = node_entries(fs, s, ar, vcn, blk, &node);
    for (size_t i = 0; !e && i < node.n; i++) {
        ient *x = &node.v[i];
        if (x->sub >= 0) {
            for (size_t k = 0; k < seen->n; k++)
                if (seen->v[k] == x->sub) { e = dimg_fail(DIMG_ECORRUPT, "index loop"); break; }
            if (e) break;
            if (seen->n == seen->cap) {
                size_t cap = seen->cap ? seen->cap * 2 : 16;
                int64_t *v = realloc(seen->v, cap * sizeof *v);
                if (!v) { e = nomem(); break; }
                seen->v = v; seen->cap = cap;
            }
            seen->v[seen->n++] = x->sub;
            e = walk_index(fs, s, ar, x->sub, depth + 1, seen, blk, out);
        }
        if (!e && !(x->flags & IE_LAST)) e = iv_push(out, (ient){x->ref, 0, x->key, x->klen, -1});
    }
    free(node.v);
    return e;
}

/* all (ref, key) of the $I30 index in B-tree order */
static dimg_err iter_index(ntfs *fs, const ninode *ino, arena *ar, ientv *out) {
    ixsrc s;
    TRY(index_parts(fs, ino, &s));
    uint8_t *blk = malloc(s.bs);
    i64v seen = {0};
    out->n = 0;
    dimg_err e = blk ? walk_index(fs, &s, ar, -1, 0, &seen, blk, out) : nomem();
    free(seen.v); free(blk); runs_free(&s.runs);
    return e;
}

/* case-insensitive lookup in $I30 by B-tree descent */
static dimg_err find_in_dir(ntfs *fs, const ninode *ino, const uint16_t *name, size_t nn, arena *ar,
                            uint64_t *ref, const uint8_t **key, size_t *klen, int *found) {
    ixsrc s;
    TRY(index_parts(fs, ino, &s));
    uint8_t *blk = malloc(s.bs);
    ientv node = {0};
    int have = 0, have_ns = 0;
    *found = 0;
    dimg_err e = blk ? node_entries(fs, &s, ar, -1, blk, &node) : nomem();
    for (int depth = 0; !e && depth < 33; depth++) {
        int64_t nxt = -1;
        int exact = 0;
        for (size_t i = 0; i < node.n; i++) {
            ient *x = &node.v[i];
            if (x->flags & IE_LAST) { nxt = x->sub; break; }
            const uint8_t *p;
            size_t kn = key_units(x->key, x->klen, &p);
            int c = cmp_up(fs, p, kn, name, NULL, nn);
            if (!c) {
                if (key_name_eq(x->key, x->klen, name, nn)) {
                    *ref = x->ref; *key = x->key; *klen = x->klen; *found = 1;
                    exact = 1;
                    break;
                }
                if (!have || have_ns == NS_DOS) {
                    have = 1; have_ns = key_ns(x->key, x->klen);
                    *ref = x->ref; *key = x->key; *klen = x->klen;
                }
                continue;
            }
            if (c > 0) { nxt = x->sub; break; }
        }
        if (exact || nxt < 0) break;
        e = node_entries(fs, &s, ar, nxt, blk, &node);
    }
    if (!e && have) *found = 1;
    free(node.v); free(blk); runs_free(&s.runs);
    return e;
}

/* ================================================================ paths */

typedef struct { uint64_t num, parent; const uint8_t *key; size_t klen; } lookup_t; /* key NULL = root */

static dimg_err lookup(ntfs *fs, const char *path, arena *ar, lookup_t *res) {
    char **parts;
    size_t np = dimg_split_path(path, &parts);
    if (!parts) return nomem();
    res->num = FILE_ROOT; res->parent = FILE_ROOT; res->key = NULL; res->klen = 0;
    dimg_err e = DIMG_OK;
    for (size_t i = 0; i < np && !e; i++) {
        ninode *ino;
        if ((e = load_inode(fs, res->num, &ino))) break;
        if (!ino_is_dir(ino)) { /* Python: "/".join(parts[:i]) */
            ino_free(ino);
            char pre[1024] = "";
            for (size_t k = 0; k < i; k++) {
                size_t l = strlen(pre);
                snprintf(pre + l, sizeof pre - l, "%s%s", k ? "/" : "", parts[k]);
            }
            e = dimg_fail(DIMG_ENOTFOUND, "not a directory: %s", pre);
            break;
        }
        uint16_t u[1024];
        size_t n;
        int found = 0;
        uint64_t ref = 0;
        const uint8_t *key = NULL;
        size_t klen = 0;
        if (to_u16(parts[i], u, 1024, &n)) e = find_in_dir(fs, ino, u, n, ar, &ref, &key, &klen, &found);
        ino_free(ino);
        if (!e && !found) e = dimg_fail(DIMG_ENOTFOUND, "not found: %s", path);
        if (!e) { res->parent = res->num; res->num = ref & REF_MASK; res->key = key; res->klen = klen; }
    }
    dimg_free_parts(parts);
    return e;
}

static dimg_err make_entry(ntfs *fs, uint64_t num, const uint8_t *key, size_t klen, dimg_entry *out) {
    ninode *ino;
    TRY(load_inode(fs, num, &ino));
    memset(out, 0, sizeof *out);
    key_to_utf8(key, klen, out->name, sizeof out->name);
    nattr *si = ino_first(ino, AT_STANDARD_INFORMATION, "");
    uint32_t fattr = 0;
    if (si && si->vlen >= 0x24) {
        out->mtime = nt_to_naive(rd64(si->value + 8));
        fattr = rd32(si->value + 0x20);
    }
    out->is_dir = ino_is_dir(ino);
    if (!out->is_dir) {
        nattr *d = ino_first(ino, AT_DATA, "");
        if (d) out->size = d->nonres ? d->data_size : d->vlen;
    }
    out->attrs = (fattr & FILE_ATTR_READONLY ? DIMG_ATTR_RO : 0) | (fattr & FILE_ATTR_HIDDEN ? DIMG_ATTR_HIDDEN : 0) |
                 (fattr & FILE_ATTR_SYSTEM ? DIMG_ATTR_SYSTEM : 0) | (fattr & FILE_ATTR_ARCHIVE ? DIMG_ATTR_ARCH : 0);
    ino_free(ino);
    return DIMG_OK;
}

/* ================================================================ API: read */

static int ntfs_probe(bdev_t *d) {
    uint8_t b[512];
    if (d->size < 512 || bdev_read(d, 0, b, 512)) return 0;
    return !memcmp(b + 3, "NTFS    ", 8) && b[510] == 0x55 && b[511] == 0xAA;
}

static int64_t free_clusters(ntfs *fs, dimg_err *err);

static dimg_err ntfs_info(dimg_fs *base, char *buf, size_t buflen) {
    ntfs *fs = base->priv;
    ninode *vol;
    TRY(load_inode(fs, 3, &vol));
    nattr *vn = ino_first(vol, AT_VOLUME_NAME, ""), *vi = ino_first(vol, AT_VOLUME_INFORMATION, "");
    char label[800] = "", ver[16] = "?";
    if (vn) {
        uint16_t u[400];
        size_t n = vn->vlen / 2 < 400 ? vn->vlen / 2 : 400;
        for (size_t i = 0; i < n; i++) u[i] = rd16(vn->value + 2 * i);
        dimg_utf16le_to_utf8(u, n, label, sizeof label);
    }
    if (vi && vi->vlen >= 12) snprintf(ver, sizeof ver, "%u.%u", vi->value[8], vi->value[9]);
    ino_free(vol);
    dimg_err e = DIMG_OK;
    int64_t fr = free_clusters(fs, &e);
    if (e) return e;
    snprintf(buf, buflen,
             "type: ntfs\nlabel: %s\nversion: %s\nserial: %016" PRIX64 "\nsector_size: %u\ncluster_size: %u\n"
             "mft_record_size: %u\nindex_block_size: %u\nmft_lcn: %" PRIu64 "\nmft_records: %" PRIu64 "\n"
             "total_clusters: %" PRIu64 "\nfree_clusters: %" PRId64 "\ntotal_bytes: %" PRIu64 "\nfree_bytes: %" PRIu64 "\n",
             label, ver, fs->serial, fs->bps, fs->cs, fs->rs, fs->ibs, fs->mft_lcn, fs->mft_size / fs->rs,
             fs->total_clusters, fr, fs->total_clusters * fs->cs, (uint64_t)fr * fs->cs);
    return DIMG_OK;
}

static dimg_err ntfs_listdir(dimg_fs *base, const char *path, dimg_entry **entries, size_t *count) {
    ntfs *fs = base->priv;
    arena ar = {0};
    lookup_t lk;
    ninode *ino = NULL;
    ientv iv = {0};
    dimg_entry *out = NULL;
    size_t n = 0;
    dimg_err e;
    CHK(lookup(fs, path, &ar, &lk));
    CHK(load_inode(fs, lk.num, &ino));
    if (!ino_is_dir(ino)) { e = dimg_fail(DIMG_EINVAL, "not a directory: %s", path); goto out; }
    CHK(iter_index(fs, ino, &ar, &iv));
    out = malloc((iv.n ? iv.n : 1) * sizeof *out);
    if (!out) { e = nomem(); goto out; }
    for (size_t i = 0; i < iv.n; i++) {
        ient *x = &iv.v[i];
        uint64_t num = x->ref & REF_MASK;
        if (key_ns(x->key, x->klen) == NS_DOS) continue;
        if (lk.num == FILE_ROOT) {
            static const uint16_t dot[1] = {'.'};
            if (num < 16 || key_name_eq(x->key, x->klen, dot, 1)) continue;
        }
        CHK(make_entry(fs, num, x->key, x->klen, &out[n]));
        n++;
    }
    *entries = out; *count = n;
    out = NULL;
out:
    free(out); free(iv.v); ino_free(ino); ar_free(&ar);
    return e;
}

static dimg_err ntfs_stat(dimg_fs *base, const char *path, dimg_entry *out) {
    ntfs *fs = base->priv;
    arena ar = {0};
    lookup_t lk;
    dimg_err e = lookup(fs, path, &ar, &lk);
    if (!e) {
        if (!lk.key) {
            memset(out, 0, sizeof *out);
            strcpy(out->name, "/");
            out->is_dir = 1;
        } else e = make_entry(fs, lk.num, lk.key, lk.klen, out);
    }
    ar_free(&ar);
    return e;
}

static dimg_err ntfs_read_file(dimg_fs *base, const char *path, uint8_t **data, size_t *len) {
    ntfs *fs = base->priv;
    arena ar = {0};
    lookup_t lk;
    ninode *ino = NULL;
    dimg_err e;
    CHK(lookup(fs, path, &ar, &lk));
    CHK(load_inode(fs, lk.num, &ino));
    if (ino_is_dir(ino)) { e = dimg_fail(DIMG_EINVAL, "is a directory: %s", path); goto out; }
    e = ino_attr_data(fs, ino, AT_DATA, "", data, len);
out:
    ino_free(ino); ar_free(&ar);
    return e;
}

/* ================================================================ bitmaps */

/* kind: 'c' = $Bitmap (clusters), 'm' = $MFT:$BITMAP */
static dimg_err load_bitmap(ntfs *fs, int kind, uint8_t **bm, size_t *len) {
    uint8_t **cache = kind == 'c' ? &fs->cbm : &fs->mftbm;
    size_t *clen = kind == 'c' ? &fs->cbm_len : &fs->mftbm_len;
    if (!*cache) {
        ninode *ino;
        TRY(load_inode(fs, kind == 'c' ? 6 : 0, &ino));
        dimg_err e = ino_attr_data(fs, ino, kind == 'c' ? AT_DATA : AT_BITMAP, "", cache, clen);
        ino_free(ino);
        if (e) { *cache = NULL; return e; }
    }
    *bm = *cache; *len = *clen;
    return DIMG_OK;
}

/* write bytes [lo, hi) of the bitmap to disk */
static dimg_err store_bitmap(ntfs *fs, int kind, size_t lo, size_t hi) {
    uint8_t *bm;
    size_t blen;
    TRY(load_bitmap(fs, kind, &bm, &blen));
    ninode *ino;
    TRY(load_inode(fs, kind == 'c' ? 6 : 0, &ino));
    uint32_t type = kind == 'c' ? AT_DATA : AT_BITMAP;
    nattr **ex = NULL;
    size_t n = 0;
    runvec rv = {0};
    dimg_err e;
    CHK(ino_extents(ino, type, "", &ex, &n));
    if (!n) { e = dimg_fail(DIMG_ECORRUPT, "bitmap attribute is missing"); goto out; }
    if (ex[0]->nonres) {
        CHK(concat_runs(ex, n, &rv));
        e = write_runs(fs, &rv, lo, bm + lo, hi - lo);
    } else {
        nrec *rec = ino_rec_of(ino, ex[0]);
        CHK(ntfs_attr_set_value(ex[0], bm, blen));
        e = write_record(fs, rec);
    }
out:
    runs_free(&rv); free(ex); ino_free(ino);
    return e;
}

static unsigned popcount8(uint8_t x) { unsigned c = 0; while (x) { c += x & 1; x >>= 1; } return c; }

static int64_t free_clusters(ntfs *fs, dimg_err *err) {
    if (fs->nfree < 0) {
        uint8_t *bm;
        size_t blen;
        if ((*err = load_bitmap(fs, 'c', &bm, &blen))) return 0;
        uint64_t n = fs->total_clusters, full = n / 8, used = 0;
        for (uint64_t i = 0; i < full; i++) used += i < blen ? popcount8(bm[i]) : 8;
        for (uint64_t i = full * 8; i < n; i++) used += (i >> 3) < blen ? (bm[i >> 3] >> (i & 7)) & 1 : 1;
        fs->nfree = (int64_t)(n - used);
    }
    *err = DIMG_OK;
    return fs->nfree;
}

static dimg_err set_bits(ntfs *fs, int kind, uint64_t start, uint64_t count, int value) {
    if (!count) return DIMG_OK;
    uint8_t *bm;
    size_t blen;
    TRY(load_bitmap(fs, kind, &bm, &blen));
    if (start + count > (uint64_t)blen * 8 || start + count < start)
        return dimg_fail(DIMG_ECORRUPT, "%s bitmap is too small", kind == 'c' ? "cluster" : "MFT");
    int track = kind == 'c' && fs->nfree >= 0;
    for (uint64_t i = start; i < start + count; i++) {
        uint8_t m = (uint8_t)(1u << (i & 7));
        int was = (bm[i >> 3] & m) != 0;
        if (value) bm[i >> 3] |= m;
        else bm[i >> 3] &= (uint8_t)~m;
        if (track && was != !!value && i < fs->total_clusters) fs->nfree += value ? -1 : 1;
    }
    return store_bitmap(fs, kind, (size_t)(start >> 3), (size_t)(((start + count - 1) >> 3) + 1));
}

static int bit_free(const uint8_t *bm, size_t blen, uint64_t c) { return (c >> 3) < blen && !(bm[c >> 3] & (1u << (c & 7))); }

/* allocate count clusters: out = [(lcn, len)] (vcn unused), one piece if possible */
static dimg_err alloc_clusters(ntfs *fs, uint64_t count, uint64_t hint, runvec *out) {
    out->n = 0;
    if (!count) return DIMG_OK;
    uint8_t *bm;
    size_t blen;
    TRY(load_bitmap(fs, 'c', &bm, &blen));
    uint64_t n = fs->total_clusters;
    dimg_err e = DIMG_OK;
    int64_t fr = free_clusters(fs, &e);
    if (e) return e;
    if (count > (uint64_t)fr) return dimg_fail(DIMG_ENOSPC, "not enough free clusters (%" PRIu64 " needed)", count);
    if (hint > 0 && hint < n && hint + count <= n) {
        int ok = 1;
        for (uint64_t c = hint; c < hint + count && ok; c++) ok = bit_free(bm, blen, c);
        if (ok) {
            TRY(set_bits(fs, 'c', hint, count, 1));
            return ntfs_runs_push(out, 0, (int64_t)hint, (int64_t)count);
        }
    }
    runvec fr_runs = {0}, chosen = {0};
    uint64_t total = 0;
    for (uint64_t i = 0; i < n;) {
        uint8_t byte = (i >> 3) < blen ? bm[i >> 3] : 0xFF;
        if ((i & 7) == 0 && byte == 0xFF) { i += 8; continue; }
        if (byte & (1u << (i & 7))) { i++; continue; }
        uint64_t j = i;
        while (j < n && bit_free(bm, blen, j)) {
            if ((j & 7) == 0 && bm[j >> 3] == 0 && j + 8 <= n) j += 8;
            else j++;
        }
        CHK(ntfs_runs_push(&fr_runs, 0, (int64_t)i, (int64_t)(j - i)));
        total += j - i;
        if (j - i >= count) break;
        i = j;
    }
    if (total < count) { e = dimg_fail(DIMG_ENOSPC, "not enough free clusters (%" PRIu64 " needed)", count); goto out; }
    for (size_t k = 0; k < fr_runs.n && !chosen.n; k++) {
        uint64_t s = (uint64_t)fr_runs.v[k].lcn, l = (uint64_t)fr_runs.v[k].len;
        if (s <= hint && hint < s + l && s + l - hint >= count) CHK(ntfs_runs_push(&chosen, 0, (int64_t)hint, (int64_t)count));
    }
    for (size_t k = 0; k < fr_runs.n && !chosen.n; k++)
        if ((uint64_t)fr_runs.v[k].len >= count) CHK(ntfs_runs_push(&chosen, 0, fr_runs.v[k].lcn, (int64_t)count));
    if (!chosen.n) {
        /* greedy: largest pieces first (stable), then by position */
        for (size_t a = 1; a < fr_runs.n; a++) {
            nrun k = fr_runs.v[a];
            size_t b = a;
            while (b && fr_runs.v[b - 1].len < k.len) { fr_runs.v[b] = fr_runs.v[b - 1]; b--; }
            fr_runs.v[b] = k;
        }
        uint64_t need = count;
        for (size_t k = 0; k < fr_runs.n && need; k++) {
            uint64_t take = (uint64_t)fr_runs.v[k].len < need ? (uint64_t)fr_runs.v[k].len : need;
            CHK(ntfs_runs_push(&chosen, 0, fr_runs.v[k].lcn, (int64_t)take));
            need -= take;
        }
        for (size_t a = 1; a < chosen.n; a++) {
            nrun k = chosen.v[a];
            size_t b = a;
            while (b && (chosen.v[b - 1].lcn > k.lcn || (chosen.v[b - 1].lcn == k.lcn && chosen.v[b - 1].len > k.len))) { chosen.v[b] = chosen.v[b - 1]; b--; }
            chosen.v[b] = k;
        }
    }
    for (size_t k = 0; k < chosen.n; k++) CHK(set_bits(fs, 'c', (uint64_t)chosen.v[k].lcn, (uint64_t)chosen.v[k].len, 1));
    runs_free(out);
    *out = chosen;
    chosen = (runvec){0};
out:
    runs_free(&fr_runs); runs_free(&chosen);
    return e;
}

static dimg_err free_runs(ntfs *fs, const runvec *rv) {
    for (size_t i = 0; i < rv->n; i++)
        if (rv->v[i].lcn >= 0) TRY(set_bits(fs, 'c', (uint64_t)rv->v[i].lcn, (uint64_t)rv->v[i].len, 0));
    return DIMG_OK;
}

/* ================================================================ write: housekeeping */

/* set: -1 = read only, 0 = clear dirty, 1 = set dirty */
static dimg_err vol_flags(ntfs *fs, int set, unsigned *flags_out) {
    ninode *ino;
    TRY(load_inode(fs, 3, &ino));
    nattr *vi = ino_first(ino, AT_VOLUME_INFORMATION, "");
    dimg_err e = DIMG_OK;
    unsigned flags = 0;
    if (vi && vi->vlen >= 12) {
        flags = rd16(vi->value + 10);
        if (set >= 0) {
            unsigned nf = set ? (flags | 1u) : (flags & ~1u);
            if (nf != flags) {
                uint8_t v[64];
                size_t n = vi->vlen < sizeof v ? vi->vlen : sizeof v;
                memcpy(v, vi->value, n);
                wr16(v + 10, (uint16_t)nf);
                e = ntfs_attr_set_value(vi, v, n);
                if (!e) e = write_record(fs, ino->base);
            }
            flags = nf;
        }
    }
    ino_free(ino);
    if (flags_out) *flags_out = flags;
    return e;
}

/* one mutating operation: the volume is marked dirty while it runs; on failure the mark stays */
static dimg_err op_begin(ntfs *fs) {
    TRY(check_writable(fs));
    fs->depth++;
    if (fs->depth == 1 && !fs->was_dirty) {
        dimg_err e = vol_flags(fs, 1, NULL);
        if (e) { fs->depth--; return e; }
    }
    return DIMG_OK;
}

/* rolled_back: the operation failed with ENOSPC but every change was undone, so the volume is consistent
 * and the dirty mark is cleared as on success (Python: NoSpace.rolled_back) */
static dimg_err op_end_rb(ntfs *fs, dimg_err e, int rolled_back) {
    if (fs->depth == 1 && !fs->was_dirty) {
        if (!e) e = vol_flags(fs, 0, NULL);
        else if (e == DIMG_ENOSPC && rolled_back) {
            char msg[512];
            snprintf(msg, sizeof msg, "%s", dimg_errmsg());
            dimg_err ve = vol_flags(fs, 0, NULL);
            e = ve ? ve : dimg_fail(e, "%s", msg);
        }
    }
    fs->depth--;
    return e;
}

static dimg_err op_end(ntfs *fs, dimg_err e) { return op_end_rb(fs, e, 0); }

static dimg_err extend_mft(ntfs *fs);

static dimg_err alloc_record(ntfs *fs, nrec **out) {
    for (int attempt = 0; attempt < 2; attempt++) {
        uint8_t *bm;
        size_t blen;
        TRY(load_bitmap(fs, 'm', &bm, &blen));
        uint64_t nrec_ = fs->mft_size / fs->rs, lim = (uint64_t)blen * 8 < nrec_ ? (uint64_t)blen * 8 : nrec_;
        for (uint64_t i = FIRST_USER_RECORD; i < lim; i++) {
            if (fs->mftbm[i >> 3] & (1u << (i & 7))) continue;
            nrec *old;
            TRY(read_record(fs, i, &old));
            if (rec_in_use(old)) { ntfs_rec_free(old); continue; } /* bitmap lies: leave it alone */
            dimg_err e = set_bits(fs, 'm', i, 1, 1);
            nrec *r = e ? NULL : ntfs_rec_new(i);
            if (!e && !r) e = nomem();
            if (e) { ntfs_rec_free(old); return e; }
            r->valid = 1;
            r->seq = old->valid && old->seq ? old->seq : 1;
            r->usn = old->valid ? old->usn : 0;
            r->flags = MFT_IN_USE;
            ntfs_rec_free(old);
            *out = r;
            return DIMG_OK;
        }
        TRY(extend_mft(fs));
    }
    return dimg_fail(DIMG_ENOSPC, "no free MFT records");
}

static dimg_err extend_mft(ntfs *fs) {
    uint64_t per = fs->cs / fs->rs > 16 ? fs->cs / fs->rs : 16;
    uint64_t nclu = (per * fs->rs + fs->cs - 1) / fs->cs;
    per = nclu * fs->cs / fs->rs;
    ninode *ino;
    TRY(load_inode(fs, 0, &ino));
    runvec nw = {0};
    uint8_t *zeros = NULL;
    dimg_err e = DIMG_OK;
    if (ino->has_alist) { e = dimg_fail(DIMG_ENOSPC, "$MFT with attribute list cannot be extended"); goto out; }
    nattr *data = rec_find(ino->base, AT_DATA, ""), *bmattr = rec_find(ino->base, AT_BITMAP, "");
    if (!data || !bmattr || !data->nonres || !data->runs.n) { e = dimg_fail(DIMG_ECORRUPT, "$MFT is malformed"); goto out; }
    nrun last = data->runs.v[data->runs.n - 1];
    CHK(alloc_clusters(fs, nclu, last.lcn >= 0 ? (uint64_t)(last.lcn + last.len) : 0, &nw));
    uint64_t old_nrec = fs->mft_size / fs->rs;
    int64_t vcn = data->highest_vcn + 1;
    for (size_t i = 0; i < nw.n; i++) { CHK(ntfs_runs_push(&data->runs, vcn, nw.v[i].lcn, nw.v[i].len)); vcn += nw.v[i].len; }
    merge_runs(&data->runs);
    data->highest_vcn = vcn - 1;
    data->alloc_size = (uint64_t)vcn * fs->cs;
    data->data_size = data->init_size = (old_nrec + per) * fs->rs;
    ntfs_attr_touch(data);
    CHK(runs_copy(&fs->mft_runs, &data->runs));
    fs->mft_size = data->data_size;
    for (uint64_t i = old_nrec; i < old_nrec + per; i++) {
        nrec *r = ntfs_rec_new(i);
        if (!r) { e = nomem(); goto out; }
        r->valid = 1; r->seq = 1; r->flags = 0;
        e = write_record(fs, r);
        ntfs_rec_free(r);
        if (e) goto out;
    }
    uint8_t *bm;
    size_t blen;
    CHK(load_bitmap(fs, 'm', &bm, &blen));
    size_t need = align8((size_t)((old_nrec + per + 7) / 8));
    if (need > blen) {
        size_t grow = need - blen;
        uint8_t *nb = realloc(fs->mftbm, need);
        if (!nb) { e = nomem(); goto out; }
        memset(nb + blen, 0, grow);
        fs->mftbm = nb; fs->mftbm_len = need;
        if (bmattr->nonres) {
            if (need > bmattr->alloc_size) {
                uint64_t extra = (need - bmattr->alloc_size + fs->cs - 1) / fs->cs;
                if (!bmattr->runs.n) { e = dimg_fail(DIMG_ECORRUPT, "$MFT:$BITMAP is malformed"); goto out; }
                nrun bl = bmattr->runs.v[bmattr->runs.n - 1];
                CHK(alloc_clusters(fs, extra, (uint64_t)((bl.lcn >= 0 ? bl.lcn : 0) + bl.len), &nw));
                int64_t v = bmattr->highest_vcn + 1;
                for (size_t i = 0; i < nw.n; i++) { CHK(ntfs_runs_push(&bmattr->runs, v, nw.v[i].lcn, nw.v[i].len)); v += nw.v[i].len; }
                merge_runs(&bmattr->runs);
                bmattr->highest_vcn = v - 1;
                bmattr->alloc_size = (uint64_t)v * fs->cs;
            }
            bmattr->data_size = bmattr->init_size = need;
            ntfs_attr_touch(bmattr);
            CHK(write_record(fs, ino->base));
            zeros = calloc(1, grow);
            if (!zeros) { e = nomem(); goto out; }
            e = write_runs(fs, &bmattr->runs, need - grow, zeros, grow);
        } else {
            CHK(ntfs_attr_set_value(bmattr, fs->mftbm, need));
            e = write_record(fs, ino->base);
        }
    } else {
        e = write_record(fs, ino->base);
    }
out:
    free(zeros); runs_free(&nw); ino_free(ino);
    return e;
}

static dimg_err free_inode(ntfs *fs, ninode *ino) {
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na; i++)
            if (rec->a[i]->nonres) TRY(free_runs(fs, &rec->a[i]->runs));
    }
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        rec->flags &= (uint16_t)~(MFT_IN_USE | MFT_DIRECTORY);
        rec->seq = (uint16_t)(rec->seq + 1) ? (uint16_t)(rec->seq + 1) : 1;
        rec->links = 0;
        TRY(write_record(fs, rec));
        TRY(set_bits(fs, 'm', rec->num, 1, 0));
    }
    return DIMG_OK;
}

/* place data into newly allocated clusters and make a non-resident */
static dimg_err write_nonres(ntfs *fs, nattr *a, const uint8_t *data, size_t len, uint64_t hint) {
    uint64_t nclu = (len + fs->cs - 1) / fs->cs;
    runvec chunks = {0}, rv = {0};
    uint8_t *pad = NULL;
    dimg_err e;
    CHK(alloc_clusters(fs, nclu, hint, &chunks));
    int64_t vcn = 0;
    for (size_t i = 0; i < chunks.n; i++) { CHK(ntfs_runs_push(&rv, vcn, chunks.v[i].lcn, chunks.v[i].len)); vcn += chunks.v[i].len; }
    CHK(write_runs(fs, &rv, 0, data, len));
    size_t tail = (size_t)(nclu * fs->cs - len);
    if (tail) {
        pad = calloc(1, tail);
        if (!pad) { e = nomem(); goto out; }
        CHK(write_runs(fs, &rv, len, pad, tail));
    }
    a->nonres = 1;
    runs_free(&a->runs);
    a->runs = rv;
    rv = (runvec){0};
    a->lowest_vcn = 0;
    a->highest_vcn = (int64_t)nclu - 1;
    a->alloc_size = nclu * fs->cs;
    a->data_size = a->init_size = len;
    free(a->value); a->value = NULL; a->vlen = 0;
    ntfs_attr_touch(a);
out:
    runs_free(&chunks); runs_free(&rv); free(pad);
    return e;
}

/* append without freeing a on failure */
static dimg_err rec_attach(nrec *r, nattr *a) {
    a->instance = r->next_inst;
    r->next_inst = (uint16_t)(r->next_inst + 1);
    ntfs_attr_touch(a);
    return rec_push(r, a);
}

/* add $DATA to rec: resident if it fits, clusters otherwise */
static dimg_err new_data_attr(ntfs *fs, nrec *rec, const uint8_t *data, size_t len, nattr **out) {
    nattr *a = ntfs_attr_new(AT_DATA, "", 0);
    if (!a) return nomem();
    dimg_err e = rec_attach(rec, a);
    if (e) { ntfs_attr_free(a); return e; }
    if (len <= fs->rs) {
        if ((e = ntfs_attr_set_value(a, data, len))) goto fail;
        if (rec_fits(rec, fs->rs)) { *out = a; return DIMG_OK; }
        free(a->value); a->value = NULL; a->vlen = 0;
        ntfs_attr_touch(a);
    }
    int64_t fr = free_clusters(fs, &e);
    if (e) goto fail;
    if ((len + fs->cs - 1) / fs->cs > (uint64_t)fr) { e = dimg_fail(DIMG_ENOSPC, "not enough free space for %zu bytes", len); goto fail; }
    if ((e = write_nonres(fs, a, data, len, 0))) goto fail;
    if (!rec_fits(rec, fs->rs)) {
        free_runs(fs, &a->runs);
        e = dimg_fail(DIMG_ENOSPC, "free space too fragmented: runlist does not fit in MFT record");
        goto fail;
    }
    *out = a;
    return DIMG_OK;
fail:
    rec_remove(rec, a);
    ntfs_attr_free(a);
    return e;
}

static void data_sizes(const nattr *a, uint64_t *alloc, uint64_t *size) {
    if (!a) { *alloc = *size = 0; return; }
    if (a->nonres) { *alloc = a->alloc_size; *size = a->data_size; return; }
    *alloc = align8(a->vlen); *size = a->vlen;
}

/* ---------------------------------------------------------------- $ATTRIBUTE_LIST */

typedef struct { uint32_t type; const nattr *a; uint64_t ref; } alent;

/* value of $ATTRIBUTE_LIST computed from the attributes of all records (Python _alist_blob) */
static dimg_err alist_blob(const ninode *ino, bbuf *blob) {
    {
        size_t cnt = 0;
        for (size_t r = 0; r < ino_nrec(ino); r++) cnt += ino_rec(ino, r)->na;
        alent *ents = malloc((cnt ? cnt : 1) * sizeof *ents);
        if (!ents) return nomem();
        size_t k = 0;
        for (size_t r = 0; r < ino_nrec(ino); r++) {
            nrec *rec = ino_rec(ino, r);
            uint64_t ref = rec->num | (uint64_t)rec->seq << 48;
            for (size_t i = 0; i < rec->na; i++) {
                if (rec->a[i]->type == AT_ATTRIBUTE_LIST) continue;
                alent x = {rec->a[i]->type, rec->a[i], ref};
                size_t j = k++;
                while (j && attr_order(ents[j - 1].a, x.a) > 0) { ents[j] = ents[j - 1]; j--; }
                ents[j] = x;
            }
        }
        dimg_err e = DIMG_OK;
        for (size_t i = 0; i < k && !e; i++) {
            const nattr *a = ents[i].a;
            size_t length = align8(0x1A + 2 * (size_t)a->nlen);
            if ((e = bb_reserve(blob, length))) break;
            uint8_t *p = blob->p + blob->n;
            memset(p, 0, length);
            wr32(p, a->type);
            wr16(p + 4, (uint16_t)length);
            p[6] = a->nlen;
            p[7] = 0x1A;
            wr64(p + 8, (uint64_t)a->lowest_vcn);
            wr64(p + 0x10, ents[i].ref);
            wr16(p + 0x18, a->instance);
            for (size_t c = 0; c < a->nlen; c++) wr16(p + 0x1A + 2 * c, a->name[c]);
            blob->n += length;
        }
        free(ents);
        return e;
    }
}

static dimg_err store_inode(ntfs *fs, ninode *ino) {
    if (ino->has_alist) {
        bbuf blob = {0};
        dimg_err e = alist_blob(ino, &blob);
        nattr *al = rec_find(ino->base, AT_ATTRIBUTE_LIST, "");
        if (!e && !al) e = dimg_fail(DIMG_ECORRUPT, "$ATTRIBUTE_LIST is not in the base record");
        if (!e) {
            if (al->nonres) {
                e = free_runs(fs, &al->runs);
                if (!e) e = write_nonres(fs, al, blob.p, blob.n, 0);
            } else {
                e = ntfs_attr_set_value(al, blob.p, blob.n);
            }
        }
        free(blob.p);
        if (e) return e;
    }
    for (size_t i = 0; i < ino->next; i++) TRY(write_record(fs, ino->ext[i]));
    return write_record(fs, ino->base);
}

/* Free the base record: move resident $FILE_NAME and $SECURITY_DESCRIPTOR into a new extension record and
 * create $ATTRIBUTE_LIST (like ntfs-3g). Needed by a directory with a long name: SI + 255-char name + SD +
 * $INDEX_ROOT + $INDEX_ALLOCATION + $BITMAP do not fit in 1 KiB. *ok = 1 if done and the base record now fits. */
static dimg_err spill_to_extension(ntfs *fs, ninode *ino, int *ok) {
    nrec *rec = ino->base;
    *ok = 0;
    nattr *mv[64];
    size_t nmv = 0;
    for (size_t i = 0; i < rec->na && nmv < 64; i++)
        if ((rec->a[i]->type == AT_FILE_NAME || rec->a[i]->type == AT_SECURITY_DESCRIPTOR) && !rec->a[i]->nonres) mv[nmv++] = rec->a[i];
    if (!nmv) return DIMG_OK;
    nrec *ext;
    TRY(alloc_record(fs, &ext));
    ext->base_ref = ino_ref(ino);
    dimg_err e = DIMG_OK;
    for (size_t i = 0; i < nmv && !e; i++) {
        rec_remove(rec, mv[i]);
        if ((e = rec_attach(ext, mv[i]))) rec_push(rec, mv[i]);
    }
    if (e) return e; /* out of memory: leave the inode to be discarded by the caller */
    nattr *al = rec_find(rec, AT_ATTRIBUTE_LIST, "");
    int created = !al;
    if (created) {
        if (!(al = ntfs_attr_new(AT_ATTRIBUTE_LIST, "", 0))) return nomem();
        if ((e = rec_attach(rec, al))) { ntfs_attr_free(al); return e; }
    }
    TRY(ino_add_ext(ino, ext));
    if (!al->nonres) {
        bbuf blob = {0};
        e = alist_blob(ino, &blob);
        if (!e) e = ntfs_attr_set_value(al, blob.p, blob.n);
        free(blob.p);
        if (e) return e;
    }
    int fits = rec_fits(ext, fs->rs) && rec_fits(rec, fs->rs);
    if (!fits) { /* roll back */
        ino->next--;
        for (size_t i = 0; i < nmv; i++) {
            rec_remove(ext, mv[i]);
            TRY(rec_attach(rec, mv[i]));
        }
        if (created) { rec_remove(rec, al); ntfs_attr_free(al); }
        TRY(set_bits(fs, 'm', ext->num, 1, 0));
        ntfs_rec_free(ext);
        return DIMG_OK;
    }
    ino->has_alist = 1;
    *ok = 1;
    return DIMG_OK;
}

/* put a new attribute into the base record or, if full, an extension record; on failure the caller keeps a */
static dimg_err place_attr(ntfs *fs, ninode *ino, nattr *a) {
    TRY(rec_attach(ino->base, a));
    if (rec_fits(ino->base, fs->rs)) return DIMG_OK;
    rec_remove(ino->base, a);
    if (!ino->has_alist) return dimg_fail(DIMG_ENOSPC, "MFT record %" PRIu64 " is full", ino->num);
    for (size_t i = 0; i < ino->next; i++) {
        TRY(rec_attach(ino->ext[i], a));
        if (rec_fits(ino->ext[i], fs->rs)) return DIMG_OK;
        rec_remove(ino->ext[i], a);
    }
    /* deviation from Python: refuse an attribute that cannot fit even an empty record (Python fails later) */
    ntfs_attr_touch(a);
    if (rec_first(fs->rs) + attr_len(a) + 8 > fs->rs) return dimg_fail(DIMG_ENOSPC, "attribute does not fit in an MFT record");
    nrec *r;
    TRY(alloc_record(fs, &r));
    r->base_ref = ino_ref(ino);
    dimg_err e = rec_attach(r, a);
    if (!e && (e = ino_add_ext(ino, r))) rec_remove(r, a);
    if (e) { ntfs_rec_free(r); return e; }
    return DIMG_OK;
}

/* ================================================================ write: directory index */

static void patch_fn(uint8_t *k, size_t klen, uint64_t alloc, uint64_t size, uint64_t mt, uint64_t mft, uint32_t clear) {
    if (klen < 0x3C) return;
    wr64(k + 0x10, mt);
    wr64(k + 0x18, mft);
    wr64(k + 0x28, alloc);
    wr64(k + 0x30, size);
    wr32(k + 0x38, rd32(k + 0x38) & ~clear);
}

static dimg_err write_indx(ntfs *fs, const runvec *runs, uint32_t bs, int64_t vcn, const ient *ents, size_t n, int64_t end) {
    bbuf body = {0};
    dimg_err e = DIMG_OK;
    for (size_t i = 0; i < n && !e; i++) e = mk_entry(&body, ents[i].ref, ents[i].key, ents[i].klen, ents[i].sub);
    if (!e) e = mk_end(&body, end);
    size_t usa_cnt = bs / 512 + 1, eoff = align8(0x28 + 2 * usa_cnt) - 0x18;
    if (!e && eoff + body.n > bs - 0x18) e = dimg_fail(DIMG_ECORRUPT, "index block overflow");
    uint8_t *buf = e ? NULL : calloc(1, bs);
    if (!e && !buf) e = nomem();
    if (!e) {
        memcpy(buf, "INDX", 4);
        wr16(buf + 4, 0x28);
        wr16(buf + 6, (uint16_t)usa_cnt);
        wr64(buf + 0x10, (uint64_t)vcn);
        wr32(buf + 0x18, (uint32_t)eoff);
        wr32(buf + 0x1C, (uint32_t)(eoff + body.n));
        wr32(buf + 0x20, bs - 0x18);
        buf[0x24] = end >= 0 ? 1 : 0;
        memcpy(buf + 0x18 + eoff, body.p, body.n);
        ntfs_protect(buf);
        e = write_runs(fs, runs, (uint64_t)vcn * vcn_unit(fs, bs), buf, bs);
    }
    free(buf); free(body.p);
    return e;
}

/* $INDEX_ROOT value = 16-byte root header + index header + entries + END */
static dimg_err set_root_value(nattr *root, const uint8_t rv[16], const ient *ents, size_t n, const int64_t *subs, int64_t end, int large) {
    bbuf b = {0};
    dimg_err e = bb_zero(&b, 32);
    for (size_t i = 0; i < n && !e; i++) e = mk_entry(&b, ents[i].ref, ents[i].key, ents[i].klen, subs ? subs[i] : ents[i].sub);
    if (!e) e = mk_end(&b, end);
    if (!e) {
        memcpy(b.p, rv, 16);
        wr32(b.p + 16, 16);
        wr32(b.p + 20, (uint32_t)(b.n - 16));
        wr32(b.p + 24, (uint32_t)(b.n - 16));
        b.p[28] = large ? 1 : 0;
        e = ntfs_attr_set_value(root, b.p, b.n);
    }
    free(b.p);
    return e;
}

typedef struct { ient *v; size_t n; int64_t end; } bnode; /* ient.sub = child block id */
typedef struct { bnode *v; size_t n, cap; } bnodev;

static dimg_err bn_push(bnodev *bv, bnode x) {
    if (bv->n == bv->cap) {
        size_t cap = bv->cap ? bv->cap * 2 : 16;
        bnode *v = realloc(bv->v, cap * sizeof *v);
        if (!v) return nomem();
        bv->v = v; bv->cap = cap;
    }
    bv->v[bv->n++] = x;
    return DIMG_OK;
}

/* pack one B-tree level; items[i].sub = child id (or -1 on the leaf level), children[n] for internal levels */
static dimg_err pack_level(arena *ar, size_t cap, const ient *items, size_t n, const int64_t *children, bnodev *blocks,
                           ient **seps_out, size_t *nseps, int64_t **ids_out, size_t *nids) {
    int leaf = children == NULL;
    size_t end_sz = leaf ? 16 : 24;
    size_t per = cap / 16 + 2 < n ? cap / 16 + 2 : n; /* entries are >= 16 bytes: bound of one node */
    ient *seps = ar_alloc(ar, (n + 1) * sizeof *seps), *cur = ar_alloc(ar, (per + 1) * sizeof *cur);
    int64_t *ids = ar_alloc(ar, (n + 1) * sizeof *ids);
    if (!seps || !cur || !ids) return nomem();
    size_t ns = 0, ni = 0, cn = 0, size = 0;
    for (size_t i = 0; i < n; i++) {
        size_t esz = 16 + align8(items[i].klen) + (leaf ? 0 : 8);
        if (cn && size + esz + end_sz > cap) {
            ient sep = cur[--cn];
            if (!cn && leaf) return dimg_fail(DIMG_ECORRUPT, "index block too small");
            ids[ni++] = (int64_t)blocks->n;
            TRY(bn_push(blocks, (bnode){cur, cn, sep.sub}));
            seps[ns++] = (ient){sep.ref, 0, sep.key, sep.klen, -1};
            cur = ar_alloc(ar, (per + 1) * sizeof *cur);
            if (!cur) return nomem();
            cn = 0; size = 0;
        }
        cur[cn++] = (ient){items[i].ref, 0, items[i].key, items[i].klen, leaf ? -1 : children[i]};
        size += esz;
    }
    ids[ni++] = (int64_t)blocks->n;
    TRY(bn_push(blocks, (bnode){cur, cn, leaf ? -1 : children[n]}));
    *seps_out = seps; *nseps = ns; *ids_out = ids; *nids = ni;
    return DIMG_OK;
}

/* rebuild the $I30 index of a directory from sorted (ref, key) entries */
static dimg_err dir_store(ntfs *fs, ninode *ino, const ient *entries, size_t nent) {
    nrec *rec = ino->base;
    nattr *root = rec_find(rec, AT_INDEX_ROOT, "$I30");
    if (!root) return dimg_fail(DIMG_EUNSUPP, "directory index root not in base record");
    if (root->vlen < 16) return dimg_fail(DIMG_ECORRUPT, "corrupt $INDEX_ROOT");
    nattr **old_ia = NULL, *old_bm = NULL;
    size_t nold = 0;
    TRY(ino_extents(ino, AT_INDEX_ALLOCATION, "$I30", &old_ia, &nold));
    arena ar = {0};
    bnodev blocks = {0};
    runvec oldruns = {0}, add = {0}, added = {0}; /* added: clusters taken by this call (for rollback) */
    int in_loop = 0;
    nattr *ia = NULL, *bm = NULL;
    uint8_t *bits = NULL;
    dimg_err e = DIMG_OK;
    for (size_t i = 0; i < nold; i++)
        if (!rec_has(rec, old_ia[i])) {
            free(old_ia);
            return dimg_fail(DIMG_EUNSUPP, "directories with $INDEX_ALLOCATION in extension records are not supported");
        }
    old_bm = rec_find(rec, AT_BITMAP, "$I30");
    uint8_t rv[16];
    memcpy(rv, root->value, 16);
    uint32_t bs = rd32(rv + 8) ? rd32(rv + 8) : fs->ibs;
    if (bs < 512 || bs > (1u << 24)) { free(old_ia); return dimg_fail(DIMG_ECORRUPT, "bad index block size"); }
    size_t cap = bs - align8(0x28 + 2 * (bs / 512 + 1));
    uint32_t unit = vcn_unit(fs, bs);
    rv[12] = (uint8_t)(bs >= fs->cs ? bs / fs->cs : bs / 512);
    uint64_t old_alloc = nold ? old_ia[0]->alloc_size : 0;
    uint16_t old_flags = nold ? old_ia[0]->flags : 0;
    CHK(concat_runs(old_ia, nold, &oldruns));
    for (size_t i = 0; i < nold; i++) rec_remove(rec, old_ia[i]);
    if (old_bm) rec_remove(rec, old_bm);

    /* 1) small index: everything in $INDEX_ROOT */
    CHK(set_root_value(root, rv, entries, nent, NULL, -1, 0));
    if (rec_fits(rec, fs->rs)) {
        CHK(free_runs(fs, &oldruns));
        e = store_inode(fs, ino);
        goto out;
    }

    /* 2) B-tree of INDX blocks */
    ia = ntfs_attr_new(AT_INDEX_ALLOCATION, "$I30", 1);
    bm = ntfs_attr_new(AT_BITMAP, "$I30", 0);
    if (!ia || !bm) { e = nomem(); goto out; }
    CHK(runs_copy(&ia->runs, &oldruns));
    ia->alloc_size = old_alloc;
    ia->flags = old_flags;
    CHK(rec_attach(rec, ia));
    nattr *ia_keep = ia;
    ia = NULL;
    if ((e = rec_attach(rec, bm))) goto out;
    nattr *bm_keep = bm;
    bm = NULL;
    const ient *items = entries;
    size_t nitems = nent;
    in_loop = 1;
    int64_t *children = NULL;
    size_t nchildren = 0;
    for (;;) {
        ient *seps = NULL;
        int64_t *ids = NULL;
        size_t ns = 0, ni = 0;
        CHK(pack_level(&ar, cap, items, nitems, children, &blocks, &seps, &ns, &ids, &ni));
        items = seps; nitems = ns; children = ids; nchildren = ni;
        uint64_t nblk = blocks.n;
        uint64_t need = (nblk * bs + fs->cs - 1) / fs->cs, have = ia_keep->alloc_size / fs->cs;
        if (need > have) { /* ~25% spare: later splits take blocks from it */
            uint64_t spare = nblk / 4 > 1 ? nblk / 4 : 1;
            need = ((nblk + spare) * bs + fs->cs - 1) / fs->cs;
            uint64_t hint = 0;
            if (ia_keep->runs.n) {
                nrun l = ia_keep->runs.v[ia_keep->runs.n - 1];
                if (l.lcn >= 0) hint = (uint64_t)(l.lcn + l.len);
            }
            CHK(alloc_clusters(fs, need - have, hint, &add));
            int64_t vcn = (int64_t)have;
            for (size_t i = 0; i < add.n; i++) {
                CHK(ntfs_runs_push(&added, 0, add.v[i].lcn, add.v[i].len));
                CHK(ntfs_runs_push(&ia_keep->runs, vcn, add.v[i].lcn, add.v[i].len));
                vcn += add.v[i].len;
            }
            merge_runs(&ia_keep->runs);
            ia_keep->alloc_size = need * fs->cs;
        }
        ia_keep->highest_vcn = (int64_t)(ia_keep->alloc_size / fs->cs) - 1;
        uint64_t total_blocks = ia_keep->alloc_size / bs;
        ia_keep->data_size = ia_keep->init_size = total_blocks * bs;
        ntfs_attr_touch(ia_keep);
        size_t nbits = align8((size_t)((total_blocks + 7) / 8));
        free(bits);
        bits = calloc(1, nbits ? nbits : 1);
        if (!bits) { e = nomem(); goto out; }
        for (uint64_t i = 0; i < nblk; i++) bits[i >> 3] |= (uint8_t)(1u << (i & 7));
        CHK(ntfs_attr_set_value(bm_keep, bits, nbits));
        int64_t *subs = ar_alloc(&ar, (nitems + 1) * sizeof *subs);
        if (!subs) { e = nomem(); goto out; }
        for (size_t i = 0; i < nitems; i++) subs[i] = children[i] * bs / unit;
        CHK(set_root_value(root, rv, items, nitems, subs, children[nchildren - 1] * bs / unit, 1));
        if (rec_fits(rec, fs->rs)) break;
        if (nchildren == 1 && !nitems) {
            int ok = 0;
            CHK(spill_to_extension(fs, ino, &ok));
            if (ok) break;
            e = dimg_fail(DIMG_ENOSPC, "directory record %" PRIu64 " is full", ino->num);
            goto out;
        }
    }
    in_loop = 0;
    for (size_t i = 0; i < blocks.n; i++) {
        bnode *b = &blocks.v[i];
        ient *tmp = ar_alloc(&ar, (b->n + 1) * sizeof *tmp);
        if (!tmp) { e = nomem(); goto out; }
        for (size_t k = 0; k < b->n; k++) {
            tmp[k] = b->v[k];
            tmp[k].sub = b->v[k].sub >= 0 ? b->v[k].sub * bs / unit : -1;
        }
        CHK(write_indx(fs, &ia_keep->runs, bs, (int64_t)(i * bs / unit), tmp, b->n, b->end >= 0 ? b->end * bs / unit : -1));
    }
    e = store_inode(fs, ino);
out:
    if (e == DIMG_ENOSPC && in_loop && added.n) { /* nothing written yet: give the clusters back (E-BUG-14) */
        char msg[512];
        snprintf(msg, sizeof msg, "%s", dimg_errmsg());
        dimg_err fe = free_runs(fs, &added);
        e = fe ? fe : dimg_fail(e, "%s", msg);
    }
    runs_free(&added);
    for (size_t i = 0; i < nold; i++) ntfs_attr_free(old_ia[i]);
    ntfs_attr_free(old_bm);
    ntfs_attr_free(ia); ntfs_attr_free(bm);
    free(old_ia); free(blocks.v); free(bits);
    runs_free(&oldruns); runs_free(&add);
    ar_free(&ar);
    return e;
}

#ifdef NTFS_STATS /* test builds only: how often the incremental path vs the rebuild is taken */
static unsigned long st_incr, st_rebuild, st_split;
static void st_dump(void) {
    const char *p = getenv("NTFS_STATS_FILE");
    FILE *f = p ? fopen(p, "a") : NULL;
    if (f) { fprintf(f, "%lu %lu %lu\n", st_incr, st_rebuild, st_split); fclose(f); }
}
#define STAT(x) do { static int reg_; if (!reg_) { reg_ = 1; atexit(st_dump); } x; } while (0)
#else
#define STAT(x) do { } while (0)
#endif

/* ---- incremental changes of a large index (no full rebuild) */

typedef struct { int64_t vcn; ient *v; size_t n; int64_t end; } pnode; /* vcn -1 = root */

typedef struct {
    ninode *ino;
    nrec *rec;
    nattr *root, *bm_attr;
    ixsrc src;
    size_t cap;
    uint64_t nblocks;
    uint8_t *bm;
    size_t bmlen;
    int bm_dirty;
    pnode *pend;
    size_t npend, pcap;
    arena ar;
    uint8_t *blk;
} ixctx;

static void ix_close(ixctx *cx) {
    runs_free(&cx->src.runs);
    free(cx->bm); free(cx->pend); free(cx->blk);
    ar_free(&cx->ar);
}

static dimg_err ix_open(ntfs *fs, ninode *ino, ixctx *cx, int *ok) {
    memset(cx, 0, sizeof *cx);
    *ok = 0;
    nrec *rec = ino->base;
    nattr *root = rec_find(rec, AT_INDEX_ROOT, "$I30"), *bm = rec_find(rec, AT_BITMAP, "$I30");
    nattr **ia;
    size_t nia;
    TRY(ino_extents(ino, AT_INDEX_ALLOCATION, "$I30", &ia, &nia));
    int good = root && nia && bm && !bm->nonres && root->vlen > 0x1C && (root->value[0x1C] & 1);
    for (size_t i = 0; good && i < nia; i++) good = rec_has(rec, ia[i]);
    uint64_t ia_size = nia ? ia[0]->data_size : 0;
    free(ia);
    if (!good) return DIMG_OK;
    cx->ino = ino; cx->rec = rec; cx->root = root; cx->bm_attr = bm;
    TRY(index_parts(fs, ino, &cx->src));
    cx->cap = cx->src.bs - align8(0x28 + 2 * (cx->src.bs / 512 + 1));
    cx->nblocks = ia_size / cx->src.bs;
    cx->bm = malloc(bm->vlen ? bm->vlen : 1);
    cx->blk = malloc(cx->src.bs);
    if (!cx->bm || !cx->blk) { ix_close(cx); return nomem(); }
    if (bm->vlen) memcpy(cx->bm, bm->value, bm->vlen);
    cx->bmlen = bm->vlen;
    *ok = 1;
    return DIMG_OK;
}

static dimg_err ix_node(ntfs *fs, ixctx *cx, int64_t vcn, pnode *out) {
    for (size_t i = 0; i < cx->npend; i++)
        if (cx->pend[i].vcn == vcn) { *out = cx->pend[i]; return DIMG_OK; }
    ientv iv = {0};
    dimg_err e = node_entries(fs, &cx->src, &cx->ar, vcn, cx->blk, &iv);
    if (!e) {
        out->vcn = vcn;
        out->n = iv.n - 1;
        out->end = iv.v[iv.n - 1].sub;
        out->v = ar_dup(&cx->ar, iv.v, (iv.n ? iv.n : 1) * sizeof *iv.v);
        if (!out->v) e = nomem();
    }
    free(iv.v);
    return e;
}

static dimg_err ix_set(ixctx *cx, int64_t vcn, ient *v, size_t n, int64_t end) {
    for (size_t i = 0; i < cx->npend; i++)
        if (cx->pend[i].vcn == vcn) { cx->pend[i] = (pnode){vcn, v, n, end}; return DIMG_OK; }
    if (cx->npend == cx->pcap) {
        size_t cap = cx->pcap ? cx->pcap * 2 : 8;
        pnode *p = realloc(cx->pend, cap * sizeof *p);
        if (!p) return nomem();
        cx->pend = p; cx->pcap = cap;
    }
    cx->pend[cx->npend++] = (pnode){vcn, v, n, end};
    return DIMG_OK;
}

static size_t ix_size(const ient *v, size_t n, int64_t end) {
    size_t s = end >= 0 ? 24 : 16;
    for (size_t i = 0; i < n; i++) s += ent_len(v[i].klen, v[i].sub >= 0);
    return s;
}

typedef struct { const uint8_t *key; size_t klen; const uint16_t *name; size_t n; } ixtarget;
typedef struct { int64_t vcn; pnode node; size_t pos; } ixstep;

static int ix_cmp(const ntfs *fs, const ient *x, const ixtarget *t) {
    return t->key ? key_cmp(fs, x->key, x->klen, t->key, t->klen) : key_cmp_name(fs, x->key, x->klen, t->name, t->n);
}

/* descend to target: path of (vcn, node, pos) and whether it was found exactly */
static dimg_err ix_find(ntfs *fs, ixctx *cx, const ixtarget *t, ixstep *path, size_t *plen, int *hit) {
    int64_t vcn = -1;
    *plen = 0; *hit = 0;
    for (int depth = 0; depth < 33; depth++) {
        pnode node;
        TRY(ix_node(fs, cx, vcn, &node));
        size_t pos = node.n;
        int h = 0;
        for (size_t i = 0; i < node.n; i++) {
            int c = ix_cmp(fs, &node.v[i], t);
            if (c >= 0) { pos = i; h = c == 0; break; }
        }
        path[(*plen)++] = (ixstep){vcn, node, pos};
        if (h) { *hit = 1; return DIMG_OK; }
        int64_t sub = pos < node.n ? node.v[pos].sub : node.end;
        if (sub < 0) return DIMG_OK;
        vcn = sub;
    }
    return dimg_fail(DIMG_ECORRUPT, "index tree too deep");
}

static int ix_alloc_block(ixctx *cx, int64_t *vcn) {
    for (uint64_t i = 0; i < cx->nblocks && (i >> 3) < cx->bmlen; i++)
        if (!(cx->bm[i >> 3] & (1u << (i & 7)))) {
            cx->bm[i >> 3] |= (uint8_t)(1u << (i & 7));
            cx->bm_dirty = 1;
            *vcn = (int64_t)(i * cx->src.bs / cx->src.unit);
            return 1;
        }
    return 0;
}

static dimg_err ix_insert(ntfs *fs, ixctx *cx, uint64_t ref, const uint8_t *key, size_t klen, int *ok) {
    ixstep path[33];
    size_t plen;
    int hit;
    ixtarget t = {key, klen, NULL, 0};
    *ok = 0;
    TRY(ix_find(fs, cx, &t, path, &plen, &hit));
    if (hit) return DIMG_OK;
    const uint8_t *kc = ar_dup(&cx->ar, key, klen);
    if (!kc) return nomem();
    ient nw = {ref, 0, kc, klen, -1};
    while (plen) {
        ixstep st = path[--plen];
        size_t n = st.node.n + 1;
        ient *ents = ar_alloc(&cx->ar, n * sizeof *ents);
        if (!ents) return nomem();
        memcpy(ents, st.node.v, st.pos * sizeof *ents);
        ents[st.pos] = nw;
        memcpy(ents + st.pos + 1, st.node.v + st.pos, (st.node.n - st.pos) * sizeof *ents);
        if (st.vcn < 0 || ix_size(ents, n, st.node.end) <= cx->cap) {
            TRY(ix_set(cx, st.vcn, ents, n, st.node.end));
            *ok = 1;
            return DIMG_OK;
        }
        size_t m = n / 2; /* split: the median goes up */
        int64_t left;
        if (!ix_alloc_block(cx, &left)) return DIMG_OK;
        STAT(st_split++);
        TRY(ix_set(cx, left, ents, m, ents[m].sub));
        TRY(ix_set(cx, st.vcn, ents + m + 1, n - m - 1, st.node.end));
        nw = (ient){ents[m].ref, 0, ents[m].key, ents[m].klen, left};
    }
    return DIMG_OK;
}

static unsigned bm_popcount(const uint8_t *b, size_t n) {
    unsigned c = 0;
    for (size_t i = 0; i < n; i++) c += popcount8(b[i]);
    return c;
}

static dimg_err ix_delete(ntfs *fs, ixctx *cx, uint64_t num, const uint16_t *name, size_t nn, int *ok) {
    *ok = 0;
    if (bm_popcount(cx->bm, cx->bmlen) <= 2) return DIMG_OK; /* small tree: rebuild (may move into the root) */
    ixstep path[33];
    size_t plen;
    int hit;
    ixtarget t = {NULL, 0, name, nn};
    TRY(ix_find(fs, cx, &t, path, &plen, &hit));
    if (!hit) return DIMG_OK;
    ixstep st = path[plen - 1];
    if (st.vcn < 0 || st.node.v[st.pos].sub >= 0 || st.node.n < 2 || (st.node.v[st.pos].ref & REF_MASK) != num)
        return DIMG_OK; /* internal node / leaf becoming empty: rebuild */
    ient *ents = ar_alloc(&cx->ar, st.node.n * sizeof *ents);
    if (!ents) return nomem();
    memcpy(ents, st.node.v, st.pos * sizeof *ents);
    memcpy(ents + st.pos, st.node.v + st.pos + 1, (st.node.n - st.pos - 1) * sizeof *ents);
    TRY(ix_set(cx, st.vcn, ents, st.node.n - 1, st.node.end));
    *ok = 1;
    return DIMG_OK;
}

typedef struct { uint64_t num, alloc, size, mt, mft; uint32_t clear; } patch_t;

static dimg_err ix_patch(ntfs *fs, ixctx *cx, const patch_t *p, const uint16_t *name, size_t nn, int *ok) {
    *ok = 0;
    ixstep path[33];
    size_t plen;
    int hit;
    ixtarget t = {NULL, 0, name, nn};
    TRY(ix_find(fs, cx, &t, path, &plen, &hit));
    if (!hit) return DIMG_OK;
    ixstep st = path[plen - 1];
    if ((st.node.v[st.pos].ref & REF_MASK) != p->num) return DIMG_OK;
    ient *ents = ar_dup(&cx->ar, st.node.v, (st.node.n ? st.node.n : 1) * sizeof *ents);
    uint8_t *k = ents ? ar_dup(&cx->ar, ents[st.pos].key, ents[st.pos].klen) : NULL;
    if (!k) return nomem();
    patch_fn(k, ents[st.pos].klen, p->alloc, p->size, p->mt, p->mft, p->clear);
    ents[st.pos].key = k;
    TRY(ix_set(cx, st.vcn, ents, st.node.n, st.node.end));
    *ok = 1;
    return DIMG_OK;
}

static dimg_err ix_commit(ntfs *fs, ixctx *cx, int *ok) {
    *ok = 0;
    pnode *rootp = NULL;
    for (size_t i = 0; i < cx->npend; i++) if (cx->pend[i].vcn < 0) rootp = &cx->pend[i];
    if (rootp) {
        uint8_t rv[16];
        memcpy(rv, cx->root->value, 16);
        TRY(set_root_value(cx->root, rv, rootp->v, rootp->n, NULL, rootp->end, 1));
    }
    if (cx->bm_dirty) TRY(ntfs_attr_set_value(cx->bm_attr, cx->bm, cx->bmlen));
    if ((rootp || cx->bm_dirty) && !rec_fits(cx->rec, fs->rs)) return DIMG_OK;
    for (size_t i = 0; i < cx->npend; i++)
        if (cx->pend[i].vcn >= 0)
            TRY(write_indx(fs, &cx->src.runs, cx->src.bs, cx->pend[i].vcn, cx->pend[i].v, cx->pend[i].n, cx->pend[i].end));
    if (rootp || cx->bm_dirty) TRY(store_inode(fs, cx->ino));
    *ok = 1;
    return DIMG_OK;
}

typedef struct { uint16_t u[MAX_NAME]; size_t n; } u16name;

static int names_has(const u16name *names, size_t nn, const uint8_t *key, size_t klen) {
    for (size_t i = 0; i < nn; i++) if (key_name_eq(key, klen, names[i].u, names[i].n)) return 1;
    return 0;
}

static void name_from_key(const uint8_t *key, size_t klen, u16name *out) {
    const uint8_t *p;
    out->n = key_units(key, klen, &p);
    for (size_t i = 0; i < out->n; i++) out->u[i] = rd16(p + 2 * i);
}

/* stable merge sort of index entries by collation key */
static void sort_entries(const ntfs *fs, ient *v, size_t n, ient *tmp) {
    if (n < 2) return;
    size_t m = n / 2;
    sort_entries(fs, v, m, tmp);
    sort_entries(fs, v + m, n - m, tmp);
    size_t i = 0, j = m, k = 0;
    while (i < m && j < n) tmp[k++] = key_cmp(fs, v[j].key, v[j].klen, v[i].key, v[i].klen) < 0 ? v[j++] : v[i++];
    while (i < m) tmp[k++] = v[i++];
    while (j < n) tmp[k++] = v[j++];
    memcpy(v, tmp, n * sizeof *v);
}

static dimg_err dir_modify(ntfs *fs, uint64_t dir_num, uint64_t rm_num, const u16name *rm_names, size_t n_rm,
                           const ient *add, const patch_t *patch) {
    ninode *ino = NULL, *pino = NULL;
    ixctx cx;
    int have_cx = 0, ok = 1;
    arena ar = {0};
    ientv iv = {0};
    ient *tmp = NULL;
    dimg_err e;
    CHK(load_inode(fs, dir_num, &ino));
    CHK(ix_open(fs, ino, &cx, &have_cx));
    if (have_cx) {
        for (size_t i = 0; i < n_rm && ok; i++) CHK(ix_delete(fs, &cx, rm_num, rm_names[i].u, rm_names[i].n, &ok));
        if (patch && ok) {
            CHK(load_inode(fs, patch->num, &pino));
            for (size_t r = 0; r < ino_nrec(pino) && ok; r++) {
                nrec *rec = ino_rec(pino, r);
                for (size_t i = 0; i < rec->na && ok; i++) {
                    nattr *a = rec->a[i];
                    if (a->type != AT_FILE_NAME || key_parent(a->value, a->vlen) != dir_num) continue;
                    u16name nm;
                    name_from_key(a->value, a->vlen, &nm);
                    CHK(ix_patch(fs, &cx, patch, nm.u, nm.n, &ok));
                }
            }
        }
        if (add && ok) CHK(ix_insert(fs, &cx, add->ref, add->key, add->klen, &ok));
        if (ok) {
            CHK(ix_commit(fs, &cx, &ok));
            if (ok) { STAT(st_incr++); goto out; }
        }
        ino_free(ino); /* drop the unsaved changes */
        ino = NULL;
        CHK(load_inode(fs, dir_num, &ino));
    }
    CHK(iter_index(fs, ino, &ar, &iv));
    size_t k = 0;
    for (size_t i = 0; i < iv.n; i++) {
        ient x = iv.v[i];
        if (n_rm && (x.ref & REF_MASK) == rm_num && names_has(rm_names, n_rm, x.key, x.klen)) continue;
        if (patch && (x.ref & REF_MASK) == patch->num) {
            uint8_t *kc = ar_dup(&ar, x.key, x.klen);
            if (!kc) { e = nomem(); goto out; }
            patch_fn(kc, x.klen, patch->alloc, patch->size, patch->mt, patch->mft, patch->clear);
            x.key = kc;
        }
        iv.v[k++] = x;
    }
    iv.n = k;
    if (add) CHK(iv_push(&iv, *add));
    tmp = malloc((iv.n ? iv.n : 1) * sizeof *tmp);
    if (!tmp) { e = nomem(); goto out; }
    sort_entries(fs, iv.v, iv.n, tmp);
    STAT(st_rebuild++);
    e = dir_store(fs, ino, iv.v, iv.n);
out:
    if (have_cx) ix_close(&cx);
    free(tmp); free(iv.v); ar_free(&ar);
    ino_free(pino); ino_free(ino);
    return e;
}

/* ================================================================ API: write */

static dimg_err split_parent(ntfs *fs, const char *path, uint64_t *pnum, u16name *name) {
    char **parts;
    size_t np = dimg_split_path(path, &parts);
    if (!parts) return nomem();
    dimg_err e = DIMG_OK;
    if (!np) { e = dimg_fail(DIMG_EINVAL, "cannot modify root directory"); goto out; }
    const char *nm = parts[np - 1];
    if (!strcmp(nm, ".") || !strcmp(nm, "..") || !to_u16(nm, name->u, MAX_NAME, &name->n)) {
        e = dimg_fail(DIMG_EINVAL, "invalid NTFS file name: '%s'", nm);
        goto out;
    }
    size_t plen = 2;
    for (size_t i = 0; i + 1 < np; i++) plen += strlen(parts[i]) + 1;
    char *pp = malloc(plen);
    if (!pp) { e = nomem(); goto out; }
    pp[0] = '/'; pp[1] = 0;
    for (size_t i = 0; i + 1 < np; i++) { strcat(pp, parts[i]); strcat(pp, "/"); }
    arena ar = {0};
    lookup_t lk;
    e = lookup(fs, pp, &ar, &lk);
    free(pp);
    ar_free(&ar);
    if (e) goto out;
    ninode *ino;
    if ((e = load_inode(fs, lk.num, &ino))) goto out;
    if (!ino_is_dir(ino)) e = dimg_fail(DIMG_ENOTFOUND, "parent is not a directory: %s", path);
    ino_free(ino);
    *pnum = lk.num;
out:
    dimg_free_parts(parts);
    return e;
}

/* namespace of a new name (as ntfs-3g does): a valid 8.3 name is Win32&DOS, anything else POSIX */
static int name_namespace(const u16name *nm) {
    static const char ok[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'()-@^_`{}~";
    size_t dot = nm->n;
    for (size_t i = 0; i < nm->n; i++) if (nm->u[i] == '.') { dot = i; break; }
    size_t base = dot, ext = dot < nm->n ? nm->n - dot - 1 : 0;
    if (base < 1 || base > 8 || ext > 3) return NS_POSIX;
    if (dot < nm->n && !ext) return NS_POSIX;
    for (size_t i = 0; i < nm->n; i++) {
        if (i == dot) continue;
        uint16_t c = nm->u[i];
        if (c == '.' || c >= 0x80 || !c || !strchr(ok, (int)c)) return NS_POSIX;
    }
    return NS_WIN32_DOS;
}

static dimg_err fn_value(uint64_t parent_ref, const uint64_t times[4], uint32_t fattr, const u16name *nm, int ns, uint8_t *out, size_t *len) {
    size_t n = 0x42 + 2 * nm->n;
    memset(out, 0, n);
    wr64(out, parent_ref);
    for (int i = 0; i < 4; i++) wr64(out + 8 + 8 * i, times[i]);
    wr32(out + 0x38, fattr);
    out[0x40] = (uint8_t)nm->n;
    out[0x41] = (uint8_t)ns;
    for (size_t i = 0; i < nm->n; i++) wr16(out + 0x42 + 2 * i, nm->u[i]);
    *len = n;
    return DIMG_OK;
}

static dimg_err new_record(ntfs *fs, uint64_t parent_ref, const u16name *nm, int is_dir, const uint64_t times[4], nrec **out, nattr **fn_out) {
    nrec *rec;
    TRY(alloc_record(fs, &rec));
    rec->links = 1;
    if (is_dir) rec->flags |= MFT_DIRECTORY;
    uint32_t fattr = FILE_ATTR_ARCHIVE;
    uint8_t si[72] = {0}, fnv[0x42 + 2 * MAX_NAME];
    for (int i = 0; i < 4; i++) wr64(si + 8 * i, times[i]);
    wr32(si + 0x20, fattr);
    size_t fl;
    fn_value(parent_ref, times, fattr | (is_dir ? FILE_ATTR_DUP_I30 : 0), nm, name_namespace(nm), fnv, &fl);
    nattr *a = ntfs_attr_new(AT_STANDARD_INFORMATION, "", 0), *f = ntfs_attr_new(AT_FILE_NAME, "", 0),
          *sd = ntfs_attr_new(AT_SECURITY_DESCRIPTOR, "", 0);
    dimg_err e = (a && f && sd) ? DIMG_OK : nomem();
    if (!e) e = ntfs_attr_set_value(a, si, sizeof si);
    if (!e) e = ntfs_attr_set_value(f, fnv, fl);
    if (!e) e = ntfs_attr_set_value(sd, DEFAULT_SD, sizeof DEFAULT_SD);
    if (e) { ntfs_attr_free(a); ntfs_attr_free(f); ntfs_attr_free(sd); ntfs_rec_free(rec); return e; }
    f->res_flags = 1;
    e = ntfs_rec_add(rec, a);
    if (!e) e = ntfs_rec_add(rec, f); else ntfs_attr_free(f), f = NULL;
    if (!e) e = ntfs_rec_add(rec, sd); else ntfs_attr_free(sd), sd = NULL;
    if (e) { ntfs_rec_free(rec); return e; }
    *out = rec; *fn_out = f;
    return DIMG_OK;
}

static dimg_err replace_data(ntfs *fs, ninode *ino, const uint8_t *data, size_t len, uint64_t mt, uint64_t now) {
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na;) {
            nattr *a = rec->a[i];
            if (a->type == AT_DATA && !a->nlen) {
                if (a->nonres) TRY(free_runs(fs, &a->runs));
                rec_remove(rec, a);
                ntfs_attr_free(a);
            } else i++;
        }
    }
    if (!ino->has_alist) {
        nattr *d;
        TRY(new_data_attr(fs, ino->base, data, len, &d));
    } else {
        nattr *a = ntfs_attr_new(AT_DATA, "", 0);
        if (!a) return nomem();
        dimg_err e = DIMG_ENOSPC;
        if (len <= fs->rs) {
            e = ntfs_attr_set_value(a, data, len);
            if (!e) e = place_attr(fs, ino, a);
        }
        if (e == DIMG_ENOSPC) {
            free(a->value); a->value = NULL; a->vlen = 0;
            e = write_nonres(fs, a, data, len, 0);
            if (!e) {
                e = place_attr(fs, ino, a);
                if (e) free_runs(fs, &a->runs);
            }
        }
        if (e) { ntfs_attr_free(a); return e; }
    }
    uint64_t alloc, size;
    data_sizes(ino_first(ino, AT_DATA, ""), &alloc, &size);
    uint32_t clear = FILE_ATTR_COMPRESSED | FILE_ATTR_SPARSE; /* the new data is plain */
    nattr *si = ino_first(ino, AT_STANDARD_INFORMATION, "");
    if (si && si->vlen >= 0x24) {
        wr64(si->value + 8, mt);
        wr64(si->value + 0x10, now);
        wr32(si->value + 0x20, rd32(si->value + 0x20) & ~clear);
        ntfs_attr_touch(si);
    }
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na; i++)
            if (rec->a[i]->type == AT_FILE_NAME) {
                patch_fn(rec->a[i]->value, rec->a[i]->vlen, alloc, size, mt, now, clear);
                ntfs_attr_touch(rec->a[i]);
            }
    }
    return store_inode(fs, ino);
}

/* Insert the name of a new record into the parent index. On a late ENOSPC (no cluster for
 * $INDEX_ALLOCATION, "directory record N is full") the record and its clusters are released, so no
 * unreferenced record stays in $MFT (E-BUG-14). *rolled_back = 1 in that case. */
static dimg_err link_new_record(ntfs *fs, uint64_t pnum, nrec *rec, nattr *fn, int *rolled_back) {
    ient add = {rec->num | (uint64_t)rec->seq << 48, 0, fn->value, fn->vlen, -1};
    dimg_err e = dir_modify(fs, pnum, 0, NULL, 0, &add, NULL);
    if (e != DIMG_ENOSPC) return e;
    char msg[512];
    snprintf(msg, sizeof msg, "%s", dimg_errmsg());
    for (size_t i = 0; i < rec->na; i++)
        if (rec->a[i]->nonres) TRY(free_runs(fs, &rec->a[i]->runs));
    rec->flags &= (uint16_t)~(MFT_IN_USE | MFT_DIRECTORY);
    rec->seq = (uint16_t)(rec->seq + 1) ? (uint16_t)(rec->seq + 1) : 1;
    rec->links = 0;
    TRY(write_record(fs, rec));
    TRY(set_bits(fs, 'm', rec->num, 1, 0));
    *rolled_back = 1;
    return dimg_fail(e, "%s", msg);
}

static dimg_err ntfs_write_file(dimg_fs *base, const char *path, const uint8_t *data, size_t len, time_t mtime) {
    ntfs *fs = base->priv;
    TRY(check_writable(fs));
    uint64_t pnum;
    u16name nm;
    TRY(split_parent(fs, path, &pnum, &nm));
    arena ar = {0};
    ninode *parent = NULL, *ino = NULL;
    nrec *rec = NULL;
    dimg_err e;
    uint64_t ref = 0;
    const uint8_t *key;
    size_t klen;
    int found;
    CHK(load_inode(fs, pnum, &parent));
    CHK(find_in_dir(fs, parent, nm.u, nm.n, &ar, &ref, &key, &klen, &found));
    uint64_t now = now_nt(), mt = mtime ? naive_to_nt(mtime) : now;
    uint64_t need = (len + fs->cs - 1) / fs->cs;
    int64_t fr = free_clusters(fs, &e);
    if (e) goto out;
    if (found) {
        uint64_t num = ref & REF_MASK;
        CHK(load_inode(fs, num, &ino));
        if (ino_is_dir(ino)) { e = dimg_fail(DIMG_EEXIST, "is a directory: %s", path); goto out; }
        if (num < FIRST_USER_RECORD) { e = dimg_fail(DIMG_EINVAL, "refusing to overwrite system file %s", path); goto out; }
        uint64_t held = 0;
        for (size_t r = 0; r < ino_nrec(ino); r++) {
            nrec *x = ino_rec(ino, r);
            for (size_t i = 0; i < x->na; i++)
                if (x->a[i]->type == AT_DATA && !x->a[i]->nlen && x->a[i]->nonres) held += x->a[i]->alloc_size;
        }
        if (need > (uint64_t)fr + held / fs->cs) { e = dimg_fail(DIMG_ENOSPC, "not enough free space for %zu bytes", len); goto out; }
        CHK(op_begin(fs));
        e = replace_data(fs, ino, data, len, mt, now);
        if (!e) {
            patch_t p = {num, 0, 0, mt, now, FILE_ATTR_COMPRESSED | FILE_ATTR_SPARSE};
            data_sizes(ino_first(ino, AT_DATA, ""), &p.alloc, &p.size);
            e = dir_modify(fs, pnum, 0, NULL, 0, NULL, &p);
        }
        e = op_end(fs, e);
        goto out;
    }
    if (need > (uint64_t)fr) { e = dimg_fail(DIMG_ENOSPC, "not enough free space for %zu bytes", len); goto out; }
    CHK(op_begin(fs));
    int rolled = 0;
    {
        uint64_t times[4] = {now, mt, now, now};
        nattr *fn, *d;
        e = new_record(fs, ino_ref(parent), &nm, 0, times, &rec, &fn);
        if (!e) {
            e = new_data_attr(fs, rec, data, len, &d);
            if (e == DIMG_ENOSPC) {
                char msg[512];
                snprintf(msg, sizeof msg, "%s", dimg_errmsg());
                if (!set_bits(fs, 'm', rec->num, 1, 0)) rolled = 1;
                dimg_fail(e, "%s", msg);
            }
        }
        if (!e) {
            uint64_t alloc, size;
            data_sizes(d, &alloc, &size);
            patch_fn(fn->value, fn->vlen, alloc, size, mt, now, FILE_ATTR_COMPRESSED | FILE_ATTR_SPARSE);
            ntfs_attr_touch(fn);
            e = write_record(fs, rec);
        }
        if (!e) e = link_new_record(fs, pnum, rec, fn, &rolled);
    }
    e = op_end_rb(fs, e, rolled);
out:
    ntfs_rec_free(rec); ino_free(ino); ino_free(parent); ar_free(&ar);
    return e;
}

static dimg_err ntfs_mkdir(dimg_fs *base, const char *path) {
    ntfs *fs = base->priv;
    TRY(check_writable(fs));
    uint64_t pnum;
    u16name nm;
    TRY(split_parent(fs, path, &pnum, &nm));
    arena ar = {0};
    ninode *parent = NULL;
    nrec *rec = NULL;
    dimg_err e;
    uint64_t ref;
    const uint8_t *key;
    size_t klen;
    int found;
    CHK(load_inode(fs, pnum, &parent));
    CHK(find_in_dir(fs, parent, nm.u, nm.n, &ar, &ref, &key, &klen, &found));
    if (found) { e = dimg_fail(DIMG_EEXIST, "already exists: %s", path); goto out; }
    CHK(op_begin(fs));
    int rolled = 0;
    {
        uint64_t now = now_nt(), times[4] = {now, now, now, now};
        nattr *fn, *ir = NULL;
        e = new_record(fs, ino_ref(parent), &nm, 1, times, &rec, &fn);
        if (!e) {
            uint8_t v[48] = {0};
            wr32(v, AT_FILE_NAME);
            wr32(v + 4, 1);
            wr32(v + 8, fs->ibs);
            v[12] = (uint8_t)(fs->ibs >= fs->cs ? fs->ibs / fs->cs : fs->ibs / 512);
            wr32(v + 16, 16);
            wr32(v + 20, 32);
            wr32(v + 24, 32);
            ntfs_mk_end(v + 32, -1);
            ir = ntfs_attr_new(AT_INDEX_ROOT, "$I30", 0);
            e = ir ? ntfs_attr_set_value(ir, v, sizeof v) : nomem();
            if (!e) e = ntfs_rec_add(rec, ir);
            else ntfs_attr_free(ir);
        }
        if (!e) e = write_record(fs, rec);
        if (!e) e = link_new_record(fs, pnum, rec, fn, &rolled);
    }
    e = op_end_rb(fs, e, rolled);
out:
    ntfs_rec_free(rec); ino_free(parent); ar_free(&ar);
    return e;
}

/* mtime of an existing file/directory: $STANDARD_INFORMATION, $FILE_NAME and the key in the parent index */
static dimg_err ntfs_set_mtime(dimg_fs *base, const char *path, time_t mtime) {
    ntfs *fs = base->priv;
    TRY(check_writable(fs));
    arena ar = {0};
    lookup_t lk;
    ninode *ino = NULL;
    dimg_err e;
    CHK(lookup(fs, path, &ar, &lk));
    if (!lk.key || lk.num < FIRST_USER_RECORD) goto out;
    CHK(load_inode(fs, lk.num, &ino));
    uint64_t mt = naive_to_nt(mtime), now = now_nt();
    CHK(op_begin(fs));
    {
        nattr *si = ino_first(ino, AT_STANDARD_INFORMATION, "");
        if (si && si->vlen >= 0x20) {
            wr64(si->value + 8, mt);
            wr64(si->value + 0x10, now);
            ntfs_attr_touch(si);
        }
        for (size_t r = 0; r < ino_nrec(ino); r++) {
            nrec *rec = ino_rec(ino, r);
            for (size_t i = 0; i < rec->na; i++) {
                nattr *a = rec->a[i];
                if (a->type != AT_FILE_NAME || a->vlen < 0x3C) continue;
                patch_fn(a->value, a->vlen, rd64(a->value + 0x28), rd64(a->value + 0x30), mt, now, 0);
                ntfs_attr_touch(a);
            }
        }
        e = store_inode(fs, ino);
        if (!e) {
            patch_t p = {lk.num, lk.klen >= 0x38 ? rd64(lk.key + 0x28) : 0, lk.klen >= 0x38 ? rd64(lk.key + 0x30) : 0, mt, now, 0};
            e = dir_modify(fs, lk.parent, 0, NULL, 0, NULL, &p);
        }
    }
    e = op_end(fs, e);
out:
    ino_free(ino); ar_free(&ar);
    return e;
}

typedef struct { nrec *rec; nattr *a; } fnref;

static dimg_err remove_name(ntfs *fs, ninode *ino, const uint8_t *tkey, size_t tklen, uint64_t pnum) {
    size_t cnt = 0;
    for (size_t r = 0; r < ino_nrec(ino); r++)
        for (size_t i = 0; i < ino_rec(ino, r)->na; i++) cnt += ino_rec(ino, r)->a[i]->type == AT_FILE_NAME;
    fnref *fns = malloc((cnt ? cnt : 1) * sizeof *fns);
    int *mine = calloc(cnt ? cnt : 1, sizeof *mine);
    u16name *names = malloc((cnt + 1) * sizeof *names);
    dimg_err e = DIMG_OK;
    if (!fns || !mine || !names) { e = nomem(); goto out; }
    size_t k = 0;
    for (size_t r = 0; r < ino_nrec(ino); r++) {
        nrec *rec = ino_rec(ino, r);
        for (size_t i = 0; i < rec->na; i++) if (rec->a[i]->type == AT_FILE_NAME) fns[k++] = (fnref){rec, rec->a[i]};
    }
    int tns = key_ns(tkey, tklen);
    size_t nmine = 0, nnames = 0;
    for (size_t i = 0; i < cnt; i++) {
        nattr *a = fns[i].a;
        if (key_parent(a->value, a->vlen) == pnum && key_names_eq(a->value, a->vlen, tkey, tklen)) mine[i] = 1;
    }
    if (tns == NS_WIN32 || tns == NS_DOS) { /* the Win32 + DOS pair goes together */
        int twin = tns == NS_WIN32 ? NS_DOS : NS_WIN32;
        for (size_t i = 0; i < cnt; i++) {
            nattr *a = fns[i].a;
            if (!mine[i] && key_parent(a->value, a->vlen) == pnum && key_ns(a->value, a->vlen) == twin) mine[i] = 2;
        }
    }
    for (int pass = 1; pass <= 2; pass++) /* Python order: exact matches first, then the twin */
        for (size_t i = 0; i < cnt; i++)
            if (mine[i] == pass) { name_from_key(fns[i].a->value, fns[i].a->vlen, &names[nnames++]); nmine++; }
    if (!nnames) name_from_key(tkey, tklen, &names[nnames++]);
    if (nmine == cnt) {
        CHK(free_inode(fs, ino));
    } else {
        for (size_t i = 0; i < cnt; i++)
            if (mine[i]) { rec_remove(fns[i].rec, fns[i].a); ntfs_attr_free(fns[i].a); }
        ino->base->links = ino->base->links > nmine + 1 ? (uint16_t)(ino->base->links - nmine) : 1;
        CHK(store_inode(fs, ino));
    }
    e = dir_modify(fs, pnum, ino->num, names, nnames, NULL, NULL);
out:
    free(fns); free(mine); free(names);
    return e;
}

static dimg_err ntfs_remove(dimg_fs *base, const char *path) {
    ntfs *fs = base->priv;
    TRY(check_writable(fs));
    arena ar = {0};
    lookup_t lk;
    ninode *ino = NULL;
    ientv iv = {0};
    dimg_err e;
    CHK(lookup(fs, path, &ar, &lk));
    if (!lk.key) { e = dimg_fail(DIMG_EINVAL, "cannot remove root directory"); goto out; }
    if (lk.num < FIRST_USER_RECORD) { e = dimg_fail(DIMG_EINVAL, "refusing to remove system file %s", path); goto out; }
    CHK(load_inode(fs, lk.num, &ino));
    if (ino_is_dir(ino)) {
        CHK(iter_index(fs, ino, &ar, &iv));
        if (iv.n) { e = dimg_fail(DIMG_ENOTEMPTY, "directory not empty: %s", path); goto out; }
    }
    CHK(op_begin(fs));
    e = op_end(fs, remove_name(fs, ino, lk.key, lk.klen, lk.parent));
out:
    free(iv.v); ino_free(ino); ar_free(&ar);
    return e;
}

/* ================================================================ open / close / format */

static void fs_free(ntfs *fs) {
    if (!fs) return;
    free(fs->cbm); free(fs->mftbm); free(fs->up);
    runs_free(&fs->mft_runs); runs_free(&fs->mirr_runs);
    free(fs);
}

static dimg_err ntfs_close(dimg_fs *base) {
    ntfs *fs = base->priv;
    dimg_err e = fs->dev->writable ? bdev_flush(fs->dev) : DIMG_OK;
    fs_free(fs);
    return e;
}

static const struct dimg_fs_ops ntfs_ops = {
    .info = ntfs_info, .listdir = ntfs_listdir, .stat = ntfs_stat, .read_file = ntfs_read_file,
    .write_file = ntfs_write_file, .mkdir = ntfs_mkdir, .remove = ntfs_remove, .close = ntfs_close,
    .set_mtime = ntfs_set_mtime,
};

static dimg_err bootstrap_mft(ntfs *fs) {
    if (fs->mft_lcn > (UINT64_MAX / 4) / fs->cs) return dimg_fail(DIMG_ECORRUPT, "bad $MFT location");
    uint8_t *raw = malloc(fs->rs);
    if (!raw) return nomem();
    dimg_err e = bdev_read(fs->dev, fs->mft_lcn * fs->cs, raw, fs->rs);
    nrec *rec0 = NULL;
    if (!e) e = rec_parse(0, raw, fs->rs, &rec0);
    free(raw);
    if (e) return e;
    if (!rec_in_use(rec0)) { ntfs_rec_free(rec0); return dimg_fail(DIMG_ECORRUPT, "$MFT record is not valid"); }
    nattr *data = rec_find(rec0, AT_DATA, "");
    if (!data || !data->nonres) { ntfs_rec_free(rec0); return dimg_fail(DIMG_ECORRUPT, "$MFT has no $DATA"); }
    e = runs_copy(&fs->mft_runs, &data->runs);
    fs->mft_size = data->data_size;
    if (!e && rec_find(rec0, AT_ATTRIBUTE_LIST, "")) {
        ninode *ino;
        e = load_inode_from(fs, rec0, &ino);
        rec0 = NULL;
        if (!e) {
            nattr **ex;
            size_t n;
            e = ino_extents(ino, AT_DATA, "", &ex, &n);
            if (!e) {
                runvec rv = {0};
                e = concat_runs(ex, n, &rv);
                if (!e) { runs_free(&fs->mft_runs); fs->mft_runs = rv; fs->mft_size = ex[0]->data_size; }
                else runs_free(&rv);
                free(ex);
            }
            ino_free(ino);
        }
    }
    ntfs_rec_free(rec0);
    return e;
}

static dimg_err ntfs_open(bdev_t *dev, dimg_fs **out) {
    uint8_t bs[512];
    if (dev->size < 512) return dimg_fail(DIMG_EUNSUPP, "not an NTFS volume");
    TRY(bdev_read(dev, 0, bs, 512));
    if (memcmp(bs + 3, "NTFS    ", 8)) return dimg_fail(DIMG_EUNSUPP, "not an NTFS volume");
    unsigned bps = rd16(bs + 0x0B), spc_raw = bs[0x0D];
    uint64_t spc = spc_raw <= 0x80 ? spc_raw : (256 - spc_raw <= 31 ? 1ULL << (256 - spc_raw) : 0);
    if ((bps != 256 && bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) || !spc || bps * spc > (1u << 31))
        return dimg_fail(DIMG_ECORRUPT, "bad NTFS geometry");
    ntfs *fs = calloc(1, sizeof *fs);
    if (!fs) return nomem();
    fs->dev = dev;
    fs->bps = bps;
    fs->cs = (uint32_t)(bps * spc);
    fs->total_sectors = rd64(bs + 0x28);
    fs->mft_lcn = rd64(bs + 0x30);
    fs->mftmirr_lcn = rd64(bs + 0x38);
    int8_t cpr = (int8_t)bs[0x40], cpi = (int8_t)bs[0x44];
    fs->serial = rd64(bs + 0x48);
    uint64_t rs = cpr > 0 ? (uint64_t)cpr * fs->cs : (-cpr < 32 ? 1ULL << -cpr : 0);
    uint64_t ibs = cpi > 0 ? (uint64_t)cpi * fs->cs : (-cpi < 32 ? 1ULL << -cpi : 0);
    dimg_err e = DIMG_OK;
    if (rs < 512 || rs > 65536) { e = dimg_fail(DIMG_ECORRUPT, "bad MFT record size"); goto fail; }
    if (ibs < 256 || ibs > (1u << 24)) { e = dimg_fail(DIMG_ECORRUPT, "bad index block size"); goto fail; }
    fs->rs = (uint32_t)rs;
    fs->ibs = (uint32_t)ibs;
    if (fs->total_sectors > UINT64_MAX / bps) { e = dimg_fail(DIMG_ECORRUPT, "bad NTFS geometry"); goto fail; }
    fs->total_clusters = fs->total_sectors * bps / fs->cs;
    fs->read_only = !dev->writable;
    fs->nfree = -1;
    fs->up = malloc(65536 * sizeof *fs->up);
    if (!fs->up) { e = nomem(); goto fail; }
    if ((e = bootstrap_mft(fs))) goto fail;
    load_upcase(fs);
    ninode *mirr;
    if ((e = load_inode(fs, 1, &mirr))) goto fail;
    nattr *md = ino_first(mirr, AT_DATA, "");
    if (md) {
        e = runs_copy(&fs->mirr_runs, &md->runs);
        fs->mirr_count = (md->nonres ? md->data_size : 0) / fs->rs;
    }
    ino_free(mirr);
    if (e) goto fail;
    unsigned vf;
    if ((e = vol_flags(fs, -1, &vf))) goto fail;
    fs->was_dirty = vf & 1;
    fs->base.ops = &ntfs_ops;
    fs->base.driver = &dimg_ntfs_driver;
    fs->base.dev = dev;
    fs->base.priv = fs;
    *out = &fs->base;
    return DIMG_OK;
fail:
    fs_free(fs);
    return e;
}

static dimg_err parse_u64(const char *k, const char *v, int size_suffix, uint64_t *out) {
    char *end;
    unsigned long long n = strtoull(v, &end, size_suffix ? 10 : 0);
    if (size_suffix && (*end == 'k' || *end == 'K')) { n *= 1024; end++; }
    if (end == v || *end) return dimg_fail(DIMG_EINVAL, "bad value for %s: '%s'", k, v);
    *out = n;
    return DIMG_OK;
}

static dimg_err ntfs_format(bdev_t *dev, const char *label, const char *opts, dimg_fs **out) {
    ntfs_fmt p = {4096, 1024, 4096, 0, 0, 0, 0};
    if (opts && *opts) {
        char *o = strdup(opts), *save = NULL;
        if (!o) return nomem();
        dimg_err e = DIMG_OK;
        for (char *tok = strtok_r(o, ",", &save); tok && !e; tok = strtok_r(NULL, ",", &save)) {
            char *eq = strchr(tok, '=');
            const char *k = tok, *v = "";
            if (eq) { *eq = 0; v = eq + 1; }
            uint64_t n = 0;
            if (!strcmp(k, "cluster") || !strcmp(k, "cluster_size")) { if (!(e = parse_u64(k, v, 1, &n))) p.cs = n > UINT32_MAX ? 0 : (uint32_t)n; }
            else if (!strcmp(k, "mft_record") || !strcmp(k, "mft_record_size")) { if (!(e = parse_u64(k, v, 1, &n))) p.rs = n > UINT32_MAX ? 0 : (uint32_t)n; }
            else if (!strcmp(k, "index_block") || !strcmp(k, "index_block_size")) { if (!(e = parse_u64(k, v, 1, &n))) p.ibs = n > UINT32_MAX ? 0 : (uint32_t)n; }
            else if (!strcmp(k, "serial")) { if (!(e = parse_u64(k, v, 0, &n))) { p.serial = n; p.have_serial = 1; } }
            else if (!strcmp(k, "hidden_sectors")) { if (!(e = parse_u64(k, v, 0, &n))) { p.hidden = (uint32_t)n; p.have_hidden = 1; } }
            else e = dimg_fail(DIMG_EINVAL, "unknown format option '%s'", k);
        }
        free(o);
        if (e) return e;
    }
    if (!p.have_hidden || !p.hidden) {
        p.hidden = (uint32_t)(bdev_base_offset(dev) / (dev->sector_size ? dev->sector_size : 512));
        p.have_hidden = 1;
    }
    TRY(ntfs_write_layout(dev, label ? label : "", &p, now_nt()));
    TRY(bdev_flush(dev));
    dimg_fs *base;
    TRY(ntfs_open(dev, &base));
    ntfs *fs = base->priv;
    static const struct { uint64_t dir; uint64_t from, to; } dirs[2] = {{5, 0, 11}, {11, 24, 26}};
    dimg_err e = DIMG_OK;
    for (int d = 0; d < 2 && !e; d++) {
        ient ents[16], tmp[16];
        nrec *recs[16];
        size_t n = 0;
        for (uint64_t m = dirs[d].from; m <= dirs[d].to && !e; m++) {
            nrec *r;
            if ((e = read_record(fs, m, &r))) break;
            nattr *f = rec_find(r, AT_FILE_NAME, "");
            if (!f) { ntfs_rec_free(r); e = dimg_fail(DIMG_ECORRUPT, "system file %" PRIu64 " has no name", m); break; }
            recs[n] = r;
            ents[n] = (ient){m | (uint64_t)r->seq << 48, 0, f->value, f->vlen, -1};
            n++;
        }
        if (!e) {
            sort_entries(fs, ents, n, tmp);
            ninode *ino;
            e = load_inode(fs, dirs[d].dir, &ino);
            if (!e) { e = dir_store(fs, ino, ents, n); ino_free(ino); }
        }
        for (size_t i = 0; i < n; i++) ntfs_rec_free(recs[i]);
    }
    if (!e) e = bdev_flush(dev);
    if (e) { fs_free(fs); return e; }
    *out = base;
    return DIMG_OK;
}

const dimg_fs_driver dimg_ntfs_driver = {
    .name = "ntfs",
    .probe = ntfs_probe,
    .open = ntfs_open,
    .format = ntfs_format,
};
