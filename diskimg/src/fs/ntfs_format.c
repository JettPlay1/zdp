/* NTFS 3.1 formatting */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "ntfs_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ntfs_tables.h"

#define F(x) do { if ((e = (x)) != DIMG_OK) goto out; } while (0)

static const char BOOT_MSG[] = "This is not a bootable disk (NTFS volume made by diskimg).\r\n";

static size_t a8(size_t n) { return (n + 7) & ~(size_t)7; }
static uint64_t ncl_(uint64_t b, uint64_t cs) { return b ? (b + cs - 1) / cs : 1; }
static int is_pow2(uint32_t v) { return v && !(v & (v - 1)); }
static unsigned log2u(uint64_t v) { unsigned n = 0; while (v > 1) { v >>= 1; n++; } return n; }

static uint32_t sd_hash(const uint8_t *sd, size_t len) {
    uint32_t h = 0;
    for (size_t i = 0; i + 4 <= len; i += 4) h = rd32(sd + i) + ((h << 3) | (h >> 29));
    return h;
}

static uint64_t logfile_size(uint64_t vol) {
    const uint64_t mb = 1024 * 1024;
    if (vol < 2 * mb) return 256 * 1024;
    if (vol < 4 * mb) return 512 * 1024;
    if (vol < 400 * mb) return 2 * mb;
    return vol / 200 < 64 * mb ? vol / 200 : 64 * mb;
}

/* view index entry ($SII, $SDH, $O, $Q) */
static size_t vi_entry(uint8_t *out, const uint8_t *key, size_t klen, const uint8_t *data, size_t dlen, const uint8_t *pad, size_t plen) {
    size_t length = (16 + klen + dlen + plen + 7) & ~(size_t)7;
    memset(out, 0, length);
    wr16(out, (uint16_t)(16 + klen));
    wr16(out + 2, (uint16_t)dlen);
    wr16(out + 8, (uint16_t)length);
    wr16(out + 10, (uint16_t)klen);
    memcpy(out + 16, key, klen);
    memcpy(out + 16 + klen, data, dlen);
    if (plen) memcpy(out + 16 + klen + dlen, pad, plen);
    return length;
}

typedef struct {
    uint32_t cs, rs, ibs;
    uint64_t now;
    nrec **recs;
} fctx;

static dimg_err add_attr(nrec *r, uint32_t type, const char *name, int nonres, const void *val, size_t vlen, nattr **out) {
    nattr *a = ntfs_attr_new(type, name, nonres);
    if (!a) return dimg_fail(DIMG_ENOMEM, "out of memory");
    if (!nonres) {
        dimg_err e = ntfs_attr_set_value(a, val, vlen);
        if (e) { ntfs_attr_free(a); return e; }
    }
    dimg_err e = ntfs_rec_add(r, a);
    if (!e && out) *out = a;
    return e;
}

static dimg_err si(fctx *c, nrec *r, uint32_t fattr, uint32_t secid) {
    uint8_t v[72] = {0};
    for (int i = 0; i < 4; i++) wr64(v + 8 * i, c->now);
    wr32(v + 0x20, fattr);
    wr32(v + 0x34, secid);
    return add_attr(r, AT_STANDARD_INFORMATION, "", 0, v, sizeof v, NULL);
}

static dimg_err fn(fctx *c, nrec *r, const char *name, uint64_t parent, uint32_t fattr, uint64_t alloc, uint64_t size) {
    uint8_t v[0x42 + 64] = {0};
    size_t n = strlen(name);
    wr64(v, parent);
    for (int i = 0; i < 4; i++) wr64(v + 8 + 8 * i, c->now);
    wr64(v + 0x28, alloc);
    wr64(v + 0x30, size);
    wr32(v + 0x38, fattr);
    v[0x40] = (uint8_t)n;
    v[0x41] = 3;
    for (size_t i = 0; i < n; i++) wr16(v + 0x42 + 2 * i, (uint8_t)name[i]);
    nattr *a = NULL;
    dimg_err e = add_attr(r, AT_FILE_NAME, "", 0, v, 0x42 + 2 * n, &a);
    if (!e) a->res_flags = 1;
    r->links = 1;
    return e;
}

/* lcn < 0 = sparse; init < 0 = size */
static dimg_err data_nr(fctx *c, nrec *r, int64_t lcn, uint64_t clusters, uint64_t size, const char *name, int64_t init) {
    nattr *a = NULL;
    dimg_err e = add_attr(r, AT_DATA, name, 1, NULL, 0, &a);
    if (e) return e;
    e = ntfs_runs_push(&a->runs, 0, lcn, (int64_t)clusters);
    a->highest_vcn = (int64_t)clusters - 1;
    a->alloc_size = clusters * c->cs;
    a->data_size = size;
    a->init_size = init < 0 ? size : (uint64_t)init;
    return e;
}

static dimg_err iroot(fctx *c, nrec *r, const char *name, uint32_t atype, uint32_t coll, const uint8_t *ents, size_t elen) {
    uint8_t v[1024];
    size_t body = elen + 16;
    if (32 + body > sizeof v) return dimg_fail(DIMG_EINVAL, "index root too large");
    memset(v, 0, sizeof v);
    wr32(v, atype);
    wr32(v + 4, coll);
    wr32(v + 8, c->ibs);
    v[12] = (uint8_t)(c->ibs >= c->cs ? c->ibs / c->cs : c->ibs / 512);
    wr32(v + 16, 16);
    wr32(v + 20, (uint32_t)(16 + body));
    wr32(v + 24, (uint32_t)(16 + body));
    if (elen) memcpy(v + 32, ents, elen);
    ntfs_mk_end(v + 32 + elen, -1);
    return add_attr(r, AT_INDEX_ROOT, name, 0, v, 32 + body, NULL);
}

typedef struct { uint64_t lcn, n; } span;

static dimg_err dev_fill(bdev_t *dev, uint64_t off, uint64_t len, uint8_t byte) {
    size_t chunk = len < (1u << 20) ? (size_t)len : (1u << 20);
    if (!chunk) return DIMG_OK;
    uint8_t *b = malloc(chunk);
    if (!b) return dimg_fail(DIMG_ENOMEM, "out of memory");
    memset(b, byte, chunk);
    dimg_err e = DIMG_OK;
    while (len && !e) {
        size_t n = len < chunk ? (size_t)len : chunk;
        e = bdev_write(dev, off, b, n);
        off += n; len -= n;
    }
    free(b);
    return e;
}

/* write data at lcn and zero the rest of `clusters` */
static dimg_err put(bdev_t *dev, uint32_t cs, uint64_t lcn, const uint8_t *data, size_t len, uint64_t clusters) {
    dimg_err e = bdev_write(dev, lcn * cs, data, len);
    if (!e) e = dev_fill(dev, lcn * cs + len, clusters * cs - len, 0);
    return e;
}

dimg_err ntfs_write_layout(bdev_t *dev, const char *label, const ntfs_fmt *p, uint64_t now) {
    uint32_t bps = dev->sector_size ? dev->sector_size : 512;
    uint32_t cs = p->cs, rs = p->rs, ibs = p->ibs;
    const char *what[3] = {"cluster size", "MFT record size", "index block size"};
    uint32_t vals[3] = {cs, rs, ibs};
    for (int i = 0; i < 3; i++)
        if (!is_pow2(vals[i]) || vals[i] < 256) return dimg_fail(DIMG_EINVAL, "%s must be a power of two", what[i]);
    if (!(bps <= cs && cs <= 65536u * 32) || cs / bps > 32768) return dimg_fail(DIMG_EINVAL, "unsupported cluster size %u", cs);
    if (rs < 1024 || rs > 4096 || ibs < 1024 || ibs > 65536) return dimg_fail(DIMG_EINVAL, "unsupported MFT record / index block size");
    uint16_t lab[64];
    size_t lablen = dimg_utf8_to_utf16le(label, NULL, 0);
    if (lablen > 32) return dimg_fail(DIMG_EINVAL, "volume label is longer than 32 characters");
    lablen = dimg_utf8_to_utf16le(label, lab, 64);
    if (dev->size < 2 * (uint64_t)bps) return dimg_fail(DIMG_ENOSPC, "volume too small for NTFS (min 1 MiB)");
    uint64_t total_sectors = dev->size / bps - 1;
    uint64_t nclu = total_sectors * bps / cs, vol = nclu * cs;
    if (vol < 1024 * 1024) return dimg_fail(DIMG_ENOSPC, "volume too small for NTFS (min 1 MiB)");

    /* ------------------------------------------------------------ layout */
    span used[16];
    size_t nused = 0;
    uint64_t nxt = 0;
#define NCL(b) ncl_((uint64_t)(b), cs)
#define TAKE(cnt, at, outv) do { uint64_t l_ = (at) == UINT64_MAX ? nxt : (at); \
        if (l_ + (cnt) > nclu) return dimg_fail(DIMG_ENOSPC, "volume too small for NTFS metadata"); \
        used[nused++] = (span){l_, (cnt)}; if ((at) == UINT64_MAX) nxt = l_ + (cnt); outv = l_; } while (0)
    uint64_t boot_clu = NCL(8192), tmp;
    TAKE(boot_clu, UINT64_MAX, tmp);
    (void)tmp;
    uint64_t nrecs = cs / rs > 64 ? cs / rs : 64;
    uint64_t mft_clu = NCL(nrecs * rs);
    nrecs = mft_clu * cs / rs;
    uint64_t mftbm_lcn, mft_lcn;
    TAKE(1, UINT64_MAX, mftbm_lcn);
    mft_lcn = nxt > 16384 / cs ? nxt : 16384 / cs;
    nxt = mft_lcn;
    TAKE(mft_clu, UINT64_MAX, tmp);
    uint64_t mirr_recs = cs / rs > 4 ? cs / rs : 4, mirr_size = mirr_recs * rs;
    uint8_t attrdef[2560];
    memset(attrdef, 0, sizeof attrdef);
    for (size_t i = 0; i < sizeof ATTRDEF / sizeof ATTRDEF[0]; i++) {
        uint8_t *e = attrdef + 160 * i;
        for (size_t k = 0; ATTRDEF[i].name[k]; k++) wr16(e + 2 * k, (uint8_t)ATTRDEF[i].name[k]);
        wr32(e + 128, ATTRDEF[i].type);
        wr32(e + 132, 0);
        wr32(e + 136, ATTRDEF[i].coll);
        wr32(e + 140, ATTRDEF[i].flags);
        wr64(e + 144, (uint64_t)ATTRDEF[i].min);
        wr64(e + 152, (uint64_t)ATTRDEF[i].max);
    }
    uint64_t attrdef_lcn, bitmap_lcn, upcase_lcn, sds_lcn, mirr_lcn, log_lcn;
    TAKE(NCL(sizeof attrdef), UINT64_MAX, attrdef_lcn);
    size_t bm_bytes = a8((size_t)((nclu + 7) / 8));
    TAKE(NCL(bm_bytes), UINT64_MAX, bitmap_lcn);
    TAKE(NCL(131072), UINT64_MAX, upcase_lcn);
    /* $Secure:$SDS: two descriptors + mirror copy 256 KiB further */
    uint8_t sds[512];
    size_t sdsn = 0;
    struct { uint32_t sid, hash; uint64_t off; uint32_t len; } sdl[2];
    const uint8_t *sdv[2] = {SD_100, SD_101};
    size_t sdlen[2] = {sizeof SD_100, sizeof SD_101};
    for (int i = 0; i < 2; i++) {
        uint32_t h = sd_hash(sdv[i], sdlen[i]);
        sdl[i].sid = 0x100 + (uint32_t)i; sdl[i].hash = h; sdl[i].off = sdsn; sdl[i].len = (uint32_t)(20 + sdlen[i]);
        wr32(sds + sdsn, h); wr32(sds + sdsn + 4, sdl[i].sid); wr64(sds + sdsn + 8, sdsn); wr32(sds + sdsn + 16, sdl[i].len);
        memcpy(sds + sdsn + 20, sdv[i], sdlen[i]);
        sdsn += 20 + sdlen[i];
        while (sdsn % 16) sds[sdsn++] = 0;
    }
    size_t last_len = (size_t)(sdl[1].off + sdl[1].len), sds_total = 0x40000 + last_len;
    TAKE(NCL(sds_total), UINT64_MAX, sds_lcn);
    uint64_t log_clu = NCL(logfile_size(vol)), log_size = log_clu * cs;
    uint64_t mirr_clu = NCL(mirr_size);
    uint64_t mid = nclu / 2 >= mirr_clu && nclu / 2 - mirr_clu > nxt ? nclu / 2 - mirr_clu : nxt;
    if (mid + mirr_clu + log_clu > nclu) mid = nxt;
    TAKE(mirr_clu, mid, mirr_lcn);
    TAKE(log_clu, mid + mirr_clu, log_lcn);
    if (log_lcn + log_clu > nclu) return dimg_fail(DIMG_ENOSPC, "volume too small for NTFS metadata");
#undef TAKE

    dimg_err e = DIMG_OK;
    uint8_t *bm = calloc(1, bm_bytes), *mftbm = NULL, *mft_img = NULL, *upcase = NULL, *sds_data = NULL;
    uint16_t *uptab = NULL;
    fctx c = {cs, rs, ibs, now, NULL};
    c.recs = calloc((size_t)nrecs, sizeof *c.recs);
    if (!bm || !c.recs) { e = dimg_fail(DIMG_ENOMEM, "out of memory"); goto out; }
    /* ------------------------------------------------------------ cluster bitmap */
    for (size_t k = 0; k < nused; k++)
        for (uint64_t i = used[k].lcn; i < used[k].lcn + used[k].n; i++) bm[i >> 3] |= (uint8_t)(1u << (i & 7));
    for (uint64_t i = nclu; i < (uint64_t)bm_bytes * 8; i++) bm[i >> 3] |= (uint8_t)(1u << (i & 7));

    /* ------------------------------------------------------------ MFT records */
    const uint64_t root_ref = 5 | 5ULL << 48, ext_ref = 11 | 11ULL << 48;
    for (uint64_t n = 0; n < nrecs; n++) {
        nrec *r = ntfs_rec_new(n);
        if (!r) { e = dimg_fail(DIMG_ENOMEM, "out of memory"); goto out; }
        r->valid = 1;
        r->seq = (uint16_t)(n > 0 && n < 24 ? n : 1);
        r->flags = (n < 16) ? MFT_IN_USE : 0;
        c.recs[n] = r;
    }
    nrec **R = c.recs;
    const uint32_t sys = 0x06; /* HIDDEN | SYSTEM */
    nattr *a = NULL;
    /* 0 $MFT */
    F(si(&c, R[0], sys, 0x100));
    F(fn(&c, R[0], "$MFT", root_ref, sys, mft_clu * cs, nrecs * rs));
    F(data_nr(&c, R[0], (int64_t)mft_lcn, mft_clu, nrecs * rs, "", -1));
    F(add_attr(R[0], AT_BITMAP, "", 1, NULL, 0, &a));
    F(ntfs_runs_push(&a->runs, 0, (int64_t)mftbm_lcn, 1));
    a->highest_vcn = 0; a->alloc_size = cs;
    a->data_size = a->init_size = a8((size_t)((nrecs + 7) / 8));
    /* 1 $MFTMirr */
    F(si(&c, R[1], sys, 0x100));
    F(fn(&c, R[1], "$MFTMirr", root_ref, sys, mirr_clu * cs, mirr_size));
    F(data_nr(&c, R[1], (int64_t)mirr_lcn, mirr_clu, mirr_size, "", -1));
    /* 2 $LogFile */
    F(si(&c, R[2], sys, 0x100));
    F(fn(&c, R[2], "$LogFile", root_ref, sys, log_size, log_size));
    F(data_nr(&c, R[2], (int64_t)log_lcn, log_clu, log_size, "", -1));
    /* 3 $Volume */
    F(si(&c, R[3], sys, 0x100));
    F(fn(&c, R[3], "$Volume", root_ref, sys, 0, 0));
    {
        uint8_t lb[64];
        for (size_t i = 0; i < lablen; i++) wr16(lb + 2 * i, lab[i]);
        F(add_attr(R[3], AT_VOLUME_NAME, "", 0, lb, 2 * lablen, NULL));
        uint8_t vi[12] = {0, 0, 0, 0, 0, 0, 0, 0, 3, 1, 0, 0};
        F(add_attr(R[3], AT_VOLUME_INFORMATION, "", 0, vi, sizeof vi, NULL));
        F(add_attr(R[3], AT_DATA, "", 0, NULL, 0, NULL));
    }
    /* 4 $AttrDef */
    F(si(&c, R[4], sys, 0x100));
    F(fn(&c, R[4], "$AttrDef", root_ref, sys, NCL(sizeof attrdef) * cs, sizeof attrdef));
    F(data_nr(&c, R[4], (int64_t)attrdef_lcn, NCL(sizeof attrdef), sizeof attrdef, "", -1));
    /* 5 root directory */
    R[5]->flags = MFT_IN_USE | MFT_DIRECTORY;
    F(si(&c, R[5], sys | 0x20, 0));
    F(fn(&c, R[5], ".", root_ref, sys | 0x10000000, 0, 0));
    F(add_attr(R[5], AT_SECURITY_DESCRIPTOR, "", 0, DEFAULT_SD, sizeof DEFAULT_SD, NULL));
    F(iroot(&c, R[5], "$I30", AT_FILE_NAME, 1, NULL, 0));
    /* 6 $Bitmap */
    F(si(&c, R[6], sys, 0x100));
    F(fn(&c, R[6], "$Bitmap", root_ref, sys, NCL(bm_bytes) * cs, bm_bytes));
    F(data_nr(&c, R[6], (int64_t)bitmap_lcn, NCL(bm_bytes), bm_bytes, "", -1));
    /* 7 $Boot */
    F(si(&c, R[7], sys, 0x100));
    F(fn(&c, R[7], "$Boot", root_ref, sys, boot_clu * cs, boot_clu * cs));
    F(data_nr(&c, R[7], 0, boot_clu, boot_clu * cs, "", -1));
    /* 8 $BadClus */
    F(si(&c, R[8], sys, 0x100));
    F(fn(&c, R[8], "$BadClus", root_ref, sys, 0, 0));
    F(add_attr(R[8], AT_DATA, "", 0, NULL, 0, NULL));
    F(data_nr(&c, R[8], -1, nclu, nclu * cs, "$Bad", 0));
    /* 9 $Secure */
    R[9]->flags = 0x9;
    F(si(&c, R[9], 0x20000006, 0x101));
    F(fn(&c, R[9], "$Secure", root_ref, 0x20000006, 0, 0));
    F(data_nr(&c, R[9], (int64_t)sds_lcn, NCL(sds_total), sds_total, "$SDS", -1));
    {
        uint8_t ents[512], key[8], dat[20];
        size_t n = 0;
        int order[2] = {0, 1};
        if (sdl[1].hash < sdl[0].hash || (sdl[1].hash == sdl[0].hash && sdl[1].sid < sdl[0].sid)) { order[0] = 1; order[1] = 0; }
        for (int k = 0; k < 2; k++) {
            int i = order[k];
            wr32(key, sdl[i].hash); wr32(key + 4, sdl[i].sid);
            wr32(dat, sdl[i].hash); wr32(dat + 4, sdl[i].sid); wr64(dat + 8, sdl[i].off); wr32(dat + 16, sdl[i].len);
            n += vi_entry(ents + n, key, 8, dat, 20, (const uint8_t *)"I\0I\0", 4);
        }
        F(iroot(&c, R[9], "$SDH", 0, 0x12, ents, n));
        n = 0;
        for (int i = 0; i < 2; i++) {
            wr32(key, sdl[i].sid);
            wr32(dat, sdl[i].hash); wr32(dat + 4, sdl[i].sid); wr64(dat + 8, sdl[i].off); wr32(dat + 16, sdl[i].len);
            n += vi_entry(ents + n, key, 4, dat, 20, NULL, 0);
        }
        F(iroot(&c, R[9], "$SII", 0, 0x10, ents, n));
    }
    /* 10 $UpCase */
    F(si(&c, R[10], sys, 0x100));
    F(fn(&c, R[10], "$UpCase", root_ref, sys, NCL(131072) * cs, 131072));
    F(data_nr(&c, R[10], (int64_t)upcase_lcn, NCL(131072), 131072, "", -1));
    F(add_attr(R[10], AT_DATA, "$Info", 0, UPCASE_INFO, sizeof UPCASE_INFO, NULL));
    /* 11 $Extend */
    R[11]->flags = MFT_IN_USE | MFT_DIRECTORY;
    F(si(&c, R[11], sys, 0x101));
    F(fn(&c, R[11], "$Extend", root_ref, sys | 0x10000000, 0, 0));
    F(iroot(&c, R[11], "$I30", AT_FILE_NAME, 1, NULL, 0));
    /* 12..15 reserved (in use, nameless) */
    for (int n = 12; n < 16; n++) {
        F(si(&c, R[n], sys, 0x100));
        F(add_attr(R[n], AT_DATA, "", 0, NULL, 0, NULL));
    }
    /* 24 $Quota, 25 $ObjId, 26 $Reparse */
    {
        const uint16_t vfl = 0x1 | 0x4 | 0x8;
        const uint32_t vattr = 0x20000026;
        R[24]->flags = vfl;
        F(si(&c, R[24], vattr, 0x101));
        F(fn(&c, R[24], "$Quota", ext_ref, vattr, 0, 0));
        uint8_t ents[512], key[4], d[4], qd[64];
        wr32(d, 0x100);
        size_t n = vi_entry(ents, SID_ADMINS, sizeof SID_ADMINS, d, 4, NULL, 0);
        F(iroot(&c, R[24], "$O", 0, 0x11, ents, n));
        memset(qd, 0, sizeof qd);
        wr32(qd, 2); wr32(qd + 4, 1); wr64(qd + 8, 0); wr64(qd + 16, now);
        wr64(qd + 24, UINT64_MAX); wr64(qd + 32, UINT64_MAX); wr64(qd + 40, 0);
        memcpy(qd + 48, SID_ADMINS, sizeof SID_ADMINS);
        wr32(key, 1);
        n = vi_entry(ents, key, 4, qd, 48, NULL, 0);
        wr32(key, 0x100);
        n += vi_entry(ents + n, key, 4, qd, 48 + sizeof SID_ADMINS, NULL, 0);
        F(iroot(&c, R[24], "$Q", 0, 0x10, ents, n));
        R[25]->flags = vfl;
        F(si(&c, R[25], vattr, 0x101));
        F(fn(&c, R[25], "$ObjId", ext_ref, vattr, 0, 0));
        F(iroot(&c, R[25], "$O", 0, 0x13, NULL, 0));
        R[26]->flags = vfl;
        F(si(&c, R[26], vattr, 0x101));
        F(fn(&c, R[26], "$Reparse", ext_ref, vattr, 0, 0));
        F(iroot(&c, R[26], "$R", 0, 0x13, NULL, 0));
    }
    size_t mftbm_len = a8((size_t)((nrecs + 7) / 8));
    mftbm = calloc(1, mftbm_len);
    if (!mftbm) { e = dimg_fail(DIMG_ENOMEM, "out of memory"); goto out; }
    for (int n = 0; n < 27; n++)
        if (n < 16 || n >= 24) mftbm[n >> 3] |= (uint8_t)(1u << (n & 7));

    /* ------------------------------------------------------------ boot sector */
    uint64_t spc = cs / bps;
    uint8_t spc_b = (uint8_t)(spc <= 0x80 ? spc : 256 - log2u(spc));
    uint8_t cpr = (uint8_t)(rs >= cs ? rs / cs : 256 - log2u(rs));
    uint8_t cpi = (uint8_t)(ibs >= cs ? ibs / cs : 256 - log2u(ibs));
    uint64_t serial = p->serial;
    if (!p->have_serial) {
        FILE *f = fopen("/dev/urandom", "rb");
        if (!f || fread(&serial, 8, 1, f) != 1) serial = (uint64_t)time(NULL) * 6364136223846793005ULL + (uint64_t)clock();
        if (f) fclose(f);
    }
    uint8_t boot[4096];
    memset(boot, 0, sizeof boot);
    boot[0] = 0xEB; boot[1] = 0x52; boot[2] = 0x90;
    memcpy(boot + 3, "NTFS    ", 8);
    wr16(boot + 0x0B, (uint16_t)bps);
    boot[0x0D] = spc_b;
    boot[0x15] = 0xF8;
    wr16(boot + 0x18, 63);
    wr16(boot + 0x1A, 255);
    wr32(boot + 0x1C, p->hidden);
    wr32(boot + 0x24, 0x00800080);
    wr64(boot + 0x28, total_sectors);
    wr64(boot + 0x30, mft_lcn);
    wr64(boot + 0x38, mirr_lcn);
    boot[0x40] = cpr;
    boot[0x44] = cpi;
    wr64(boot + 0x48, serial);
    {
        static const uint8_t code_tail[] = {0xAC, 0x08, 0xC0, 0x74, 0x09, 0xB4, 0x0E, 0xBB, 0x07, 0x00,
                                            0xCD, 0x10, 0xEB, 0xF2, 0xF4, 0xEB, 0xFD};
        uint8_t *cd = boot + 0x54;
        cd[0] = 0x31; cd[1] = 0xC0; cd[2] = 0x8E; cd[3] = 0xD8; cd[4] = 0xBE;
        wr16(cd + 5, 0x7C00 + 0x54 + 24);
        memcpy(cd + 7, code_tail, sizeof code_tail);
        memcpy(cd + 24, BOOT_MSG, sizeof BOOT_MSG); /* includes the terminating NUL */
    }
    boot[510] = 0x55; boot[511] = 0xAA;

    /* ------------------------------------------------------------ write to the device */
    F(put(dev, cs, 0, boot, bps, boot_clu));
    F(bdev_write(dev, total_sectors * bps, boot, bps)); /* backup copy in the last sector */
    F(put(dev, cs, mftbm_lcn, mftbm, mftbm_len, 1));
    F(put(dev, cs, attrdef_lcn, attrdef, sizeof attrdef, NCL(sizeof attrdef)));
    F(put(dev, cs, bitmap_lcn, bm, bm_bytes, NCL(bm_bytes)));
    uptab = malloc(65536 * sizeof *uptab);
    upcase = malloc(131072);
    sds_data = calloc(1, sds_total);
    mft_img = calloc(1, (size_t)(mft_clu * cs));
    if (!uptab || !upcase || !sds_data || !mft_img) { e = dimg_fail(DIMG_ENOMEM, "out of memory"); goto out; }
    ntfs_build_upcase(uptab);
    for (size_t i = 0; i < 65536; i++) wr16(upcase + 2 * i, uptab[i]);
    F(put(dev, cs, upcase_lcn, upcase, 131072, NCL(131072)));
    memcpy(sds_data, sds, sdsn);
    memcpy(sds_data + 0x40000, sds, last_len);
    F(put(dev, cs, sds_lcn, sds_data, sds_total, NCL(sds_total)));
    F(dev_fill(dev, log_lcn * cs, log_size, 0xFF));
    for (uint64_t n = 0; n < nrecs; n++) {
        F(ntfs_rec_build(R[n], rs, mft_img + n * rs));
        ntfs_protect(mft_img + n * rs);
    }
    F(bdev_write(dev, mft_lcn * cs, mft_img, (size_t)(mft_clu * cs)));
    F(put(dev, cs, mirr_lcn, mft_img, (size_t)mirr_size, mirr_clu));
#undef NCL
out:
    if (c.recs) for (uint64_t n = 0; n < nrecs; n++) ntfs_rec_free(c.recs[n]);
    free(c.recs); free(bm); free(mftbm); free(mft_img); free(upcase); free(uptab); free(sds_data);
    return e;
}
