/* Microsoft VHD */
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SECTOR 512u
#define DISK_FIXED 2u
#define DISK_DYNAMIC 3u
#define DISK_DIFF 4u
#define DEFAULT_BLOCK (2u * 1024 * 1024)
#define UNALLOC 0xFFFFFFFFu
#define NO_OFFSET 0xFFFFFFFFFFFFFFFFull
#define EPOCH_2000 946684800ll
#define MAX_SIZE (2040ull * 1024 * 1024 * 1024)

typedef struct {
    int fd;
    unsigned disk_type;
    uint64_t footer_pos;
    uint64_t table_off;
    uint32_t max_entries, block_size, bm_len;
    uint32_t *bat;
    uint8_t **bm; /* кэш bitmap по индексу блока */
    uint32_t cyl, heads, spt;
} vhd_t;

static const struct bdev_ops vhd_ops;

static uint32_t checksum(const uint8_t *b, size_t len, size_t zero_at) {
    uint32_t s = 0;
    for (size_t i = 0; i < len; i++)
        if (i < zero_at || i >= zero_at + 4) s += b[i];
    return ~s;
}

static void chs_geometry(uint64_t size, uint32_t *cyl, uint32_t *heads, uint32_t *spt) {
    uint64_t total = size / SECTOR, cth;
    uint64_t h, s;
    if (total > 65535ull * 16 * 255) total = 65535ull * 16 * 255;
    if (total >= 65535ull * 16 * 63) {
        s = 255; h = 16;
        cth = total / s;
    } else {
        s = 17;
        cth = total / s;
        h = (cth + 1023) / 1024;
        if (h < 4) h = 4;
        if (cth >= h * 1024 || h > 16) {
            s = 31; h = 16;
            cth = total / s;
        }
        if (cth >= h * 1024) {
            s = 63; h = 16;
            cth = total / s;
        }
    }
    *cyl = (uint32_t)(cth / h);
    *heads = (uint32_t)h;
    *spt = (uint32_t)s;
}

static uint64_t round_to_chs(uint64_t size) {
    uint64_t n = (size + SECTOR - 1) / SECTOR;
    if (n >= 65535ull * 16 * 255) return n * SECTOR;
    for (int i = 0; i < 64; i++) {
        uint32_t c, h, s;
        chs_geometry(n * SECTOR, &c, &h, &s);
        uint64_t prod = (uint64_t)c * h * s;
        if (prod == n) return n * SECTOR;
        n = prod > n ? prod : (uint64_t)(c + 1) * h * s;
    }
    return (size + SECTOR - 1) / SECTOR * SECTOR;
}

static void random_bytes(uint8_t *p, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < n) {
            ssize_t r = read(fd, p + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    for (; got < n; got++) p[got] = (uint8_t)(rand() >> 3);
}

static void build_footer(uint8_t *f, uint64_t size, uint32_t disk_type, uint64_t data_offset) {
    uint32_t cyl, heads, spt;
    chs_geometry(size, &cyl, &heads, &spt);
    long long ts = (long long)time(NULL) - EPOCH_2000;
    if (ts < 0) ts = 0;
    memset(f, 0, SECTOR);
    memcpy(f, "conectix", 8);
    wrbe32(f + 8, 2);
    wrbe32(f + 12, 0x00010000);
    wrbe64(f + 16, data_offset);
    wrbe32(f + 24, (uint32_t)ts);
    memcpy(f + 28, "dimg", 4);
    wrbe32(f + 32, 0x00010000);
    wrbe32(f + 36, 0x5769326B); /* "Wi2k" */
    wrbe64(f + 40, size);
    wrbe64(f + 48, size);
    wrbe16(f + 56, (uint16_t)cyl);
    f[58] = (uint8_t)heads;
    f[59] = (uint8_t)spt;
    wrbe32(f + 60, disk_type);
    random_bytes(f + 68, 16);
    wrbe32(f + 64, checksum(f, SECTOR, 64));
}

static int footer_valid(const uint8_t *b) {
    return memcmp(b, "conectix", 8) == 0 && rdbe32(b + 64) == checksum(b, SECTOR, 64);
}

/* 0 нет footer; 1 в конце; 2 копия в начале */
static int read_footer(int fd, uint64_t fsize, uint8_t *out) {
    if (fsize < SECTOR) return 0;
    if (dimg_pread_full(fd, fsize - SECTOR, out, SECTOR) == DIMG_OK && footer_valid(out)) return 1;
    if (fsize >= 2 * SECTOR && dimg_pread_full(fd, 0, out, SECTOR) == DIMG_OK && footer_valid(out)) return 2;
    return 0;
}

int dimg_vhd_probe(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    off_t end = lseek(fd, 0, SEEK_END);
    uint8_t f[SECTOR];
    int r = end > 0 && read_footer(fd, (uint64_t)end, f) != 0;
    close(fd);
    return r;
}

/* ---------------------------------------------------------------- bdev */

static int bit_get(const uint8_t *bm, uint64_t s) { return (bm[s >> 3] & (0x80 >> (s & 7))) != 0; }

static dimg_err get_bitmap(vhd_t *v, uint32_t idx, uint8_t **out) {
    if (!v->bm[idx]) {
        uint8_t *bm = malloc(v->bm_len);
        if (!bm) return dimg_fail(DIMG_ENOMEM, "out of memory");
        dimg_err e = dimg_pread_full(v->fd, (uint64_t)v->bat[idx] * SECTOR, bm, v->bm_len);
        if (e) {
            free(bm);
            return dimg_fail(DIMG_ECORRUPT, "VHD sector bitmap truncated");
        }
        v->bm[idx] = bm;
    }
    *out = v->bm[idx];
    return DIMG_OK;
}

static dimg_err pread_zero_pad(int fd, uint64_t off, uint8_t *buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(fd, buf + done, len - done, (off_t)(off + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return dimg_fail(DIMG_EIO, "read error: %s", strerror(errno));
        }
        if (r == 0) break;
        done += (size_t)r;
    }
    if (done < len) memset(buf + done, 0, len - done);
    return DIMG_OK;
}

static dimg_err read_block(vhd_t *v, uint32_t idx, uint64_t boff, size_t n, uint8_t *out) {
    uint8_t *bm;
    dimg_err e = get_bitmap(v, idx, &bm);
    if (e) return e;
    uint64_t data_base = (uint64_t)v->bat[idx] * SECTOR + v->bm_len;
    uint64_t s0 = boff / SECTOR, s1 = (boff + n - 1) / SECTOR + 1;
    uint64_t s = s0;
    while (s < s1) {
        int state = bit_get(bm, s);
        uint64_t a = s++;
        while (s < s1 && bit_get(bm, s) == state) s++;
        uint64_t lo = a * SECTOR > boff ? a * SECTOR : boff;
        uint64_t hi = s * SECTOR < boff + n ? s * SECTOR : boff + n;
        if (state) {
            e = pread_zero_pad(v->fd, data_base + lo, out + (lo - boff), (size_t)(hi - lo));
            if (e) return e;
        } else {
            memset(out + (lo - boff), 0, (size_t)(hi - lo));
        }
    }
    return DIMG_OK;
}

static dimg_err vhd_read(bdev_t *d, uint64_t off, void *buf, size_t len) {
    vhd_t *v = d->priv;
    if (off > d->size || len > d->size - off)
        return dimg_fail(DIMG_EINVAL, "read out of range: %llu+%zu > %llu", (unsigned long long)off, len, (unsigned long long)d->size);
    if (v->disk_type == DISK_FIXED) return dimg_pread_full(v->fd, off, buf, len);
    uint8_t *out = buf;
    uint64_t end = off + len;
    while (off < end) {
        uint32_t idx = (uint32_t)(off / v->block_size);
        uint64_t boff = off % v->block_size;
        size_t n = (size_t)((end - off) < (v->block_size - boff) ? (end - off) : (v->block_size - boff));
        if (v->bat[idx] == UNALLOC) {
            memset(out, 0, n);
        } else {
            dimg_err e = read_block(v, idx, boff, n, out);
            if (e) return e;
        }
        out += n;
        off += n;
    }
    return DIMG_OK;
}

static dimg_err alloc_block(vhd_t *v, uint32_t idx) {
    uint64_t new_off = (v->footer_pos + SECTOR - 1) / SECTOR * SECTOR;
    uint64_t total = (uint64_t)v->bm_len + v->block_size;
    uint64_t footer_new = new_off + total;
    uint8_t footer[SECTOR], be[4];
    uint8_t *bm = calloc(1, v->bm_len);
    if (!bm) return dimg_fail(DIMG_ENOMEM, "out of memory");
    dimg_err e = dimg_pread_full(v->fd, 0, footer, SECTOR); /* копия footer в начале */
    if (!e) e = dimg_pwrite_full(v->fd, new_off, bm, v->bm_len);
    if (!e && ftruncate(v->fd, (off_t)footer_new) != 0) e = dimg_fail(DIMG_EIO, "cannot extend VHD: %s", strerror(errno));
    if (!e) e = dimg_pwrite_full(v->fd, footer_new, footer, SECTOR);
    wrbe32(be, (uint32_t)(new_off / SECTOR));
    if (!e) e = dimg_pwrite_full(v->fd, v->table_off + (uint64_t)idx * 4, be, 4);
    if (e) { free(bm); return e; }
    v->bat[idx] = (uint32_t)(new_off / SECTOR);
    free(v->bm[idx]);
    v->bm[idx] = bm;
    v->footer_pos = footer_new;
    return DIMG_OK;
}

static dimg_err write_block(vhd_t *v, uint32_t idx, uint64_t boff, const uint8_t *data, size_t n) {
    uint8_t *bm;
    dimg_err e = get_bitmap(v, idx, &bm);
    if (e) return e;
    uint64_t base = (uint64_t)v->bat[idx] * SECTOR, data_base = base + v->bm_len;
    uint64_t s0 = boff / SECTOR, s1 = (boff + n - 1) / SECTOR + 1;
    static const uint8_t zero[SECTOR];
    uint64_t edge[2] = {s0, s1 - 1};
    int partial[2] = {boff % SECTOR != 0, (boff + n) % SECTOR != 0};
    for (int i = 0; i < 2; i++) {
        if (partial[i] && !bit_get(bm, edge[i])) {
            e = dimg_pwrite_full(v->fd, data_base + edge[i] * SECTOR, zero, SECTOR);
            if (e) return e;
        }
    }
    e = dimg_pwrite_full(v->fd, data_base + boff, data, n);
    if (e) return e;
    int changed = 0;
    for (uint64_t s = s0; s < s1; s++) {
        uint8_t bit = (uint8_t)(0x80 >> (s & 7));
        if (!(bm[s >> 3] & bit)) { bm[s >> 3] |= bit; changed = 1; }
    }
    if (changed) {
        uint64_t b0 = s0 >> 3, b1 = ((s1 - 1) >> 3) + 1;
        e = dimg_pwrite_full(v->fd, base + b0, bm + b0, (size_t)(b1 - b0));
    }
    return e;
}

static dimg_err vhd_write(bdev_t *d, uint64_t off, const void *buf, size_t len) {
    vhd_t *v = d->priv;
    if (!d->writable) return dimg_fail(DIMG_EROFS, "device opened read-only");
    if (off > d->size || len > d->size - off)
        return dimg_fail(DIMG_EINVAL, "write out of range: %llu+%zu > %llu", (unsigned long long)off, len, (unsigned long long)d->size);
    if (v->disk_type == DISK_FIXED) return dimg_pwrite_full(v->fd, off, buf, len);
    const uint8_t *p = buf;
    size_t pos = 0;
    while (pos < len) {
        uint32_t idx = (uint32_t)((off + pos) / v->block_size);
        uint64_t boff = (off + pos) % v->block_size;
        size_t n = (size_t)((len - pos) < (v->block_size - boff) ? (len - pos) : (v->block_size - boff));
        dimg_err e = DIMG_OK;
        if (v->bat[idx] == UNALLOC) e = alloc_block(v, idx);
        if (!e) e = write_block(v, idx, boff, p + pos, n);
        if (e) return e;
        pos += n;
    }
    return DIMG_OK;
}

static void vhd_close(bdev_t *d) {
    vhd_t *v = d->priv;
    if (v->bm)
        for (uint32_t i = 0; i < v->max_entries; i++) free(v->bm[i]);
    free(v->bm);
    free(v->bat);
    if (v->fd >= 0) close(v->fd);
    free(v);
    free(d);
}

static const struct bdev_ops vhd_ops = {vhd_read, vhd_write, NULL, NULL, vhd_close};

/* ---------------------------------------------------------------- open */

static dimg_err load(int fd, int writable, bdev_t **out) {
    struct stat st;
    if (fstat(fd, &st) != 0) return dimg_fail(DIMG_EIO, "fstat failed: %s", strerror(errno));
    uint64_t fsize = (uint64_t)st.st_size;
    uint8_t ft[SECTOR];
    int where = read_footer(fd, fsize, ft);
    if (!where) return dimg_fail(DIMG_ECORRUPT, "not a VHD: no valid 'conectix' footer");
    unsigned dtype = rdbe32(ft + 60);
    uint64_t size = rdbe64(ft + 48);
    if (dtype == DISK_DIFF) return dimg_fail(DIMG_EUNSUPP, "differencing VHD is unsupported");
    if (dtype == DISK_FIXED) {
        if (fsize < size) return dimg_fail(DIMG_ECORRUPT, "fixed VHD is truncated");
    } else if (dtype != DISK_DYNAMIC) {
        return dimg_fail(DIMG_EUNSUPP, "unsupported VHD disk type %u", dtype);
    }
    bdev_t *d = calloc(1, sizeof *d);
    vhd_t *v = calloc(1, sizeof *v);
    if (!d || !v) { free(d); free(v); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    d->ops = &vhd_ops;
    d->priv = v;
    d->size = size;
    d->sector_size = 512;
    d->writable = writable;
    v->fd = -1;
    v->disk_type = dtype;
    v->cyl = rdbe16(ft + 56);
    v->heads = ft[58];
    v->spt = ft[59];
    v->footer_pos = where == 1 ? fsize - SECTOR : fsize;
    dimg_err e = DIMG_OK;
    if (dtype == DISK_DYNAMIC) {
        uint64_t off = rdbe64(ft + 16);
        uint8_t h[1024];
        if (off == NO_OFFSET || off > fsize || off + 1024 > fsize) {
            e = dimg_fail(DIMG_ECORRUPT, "bad dynamic VHD header offset");
        } else if ((e = dimg_pread_full(fd, off, h, 1024)) != DIMG_OK) {
        } else if (memcmp(h, "cxsparse", 8) != 0) {
            e = dimg_fail(DIMG_ECORRUPT, "bad dynamic VHD header (no 'cxsparse')");
        } else if (rdbe32(h + 36) != checksum(h, 1024, 36)) {
            e = dimg_fail(DIMG_ECORRUPT, "dynamic VHD header checksum mismatch");
        } else {
            v->table_off = rdbe64(h + 16);
            v->max_entries = rdbe32(h + 28);
            v->block_size = rdbe32(h + 32);
            uint32_t bs = v->block_size;
            if (bs < SECTOR || (bs & (bs - 1))) {
                e = dimg_fail(DIMG_ECORRUPT, "bad VHD block size %u", bs);
            } else if ((uint64_t)v->max_entries * bs < size) {
                e = dimg_fail(DIMG_ECORRUPT, "VHD BAT too small for disk size");
            } else if (v->table_off > fsize || (uint64_t)v->max_entries * 4 > fsize - v->table_off) {
                e = dimg_fail(DIMG_ECORRUPT, "VHD BAT truncated");
            } else {
                uint32_t bm_bytes = (bs / SECTOR + 7) / 8;
                v->bm_len = (bm_bytes + SECTOR - 1) / SECTOR * SECTOR;
                size_t nb = (size_t)v->max_entries * 4;
                uint8_t *raw = malloc(nb ? nb : 1);
                v->bat = malloc((size_t)v->max_entries * sizeof(uint32_t) + 1);
                v->bm = calloc((size_t)v->max_entries + 1, sizeof(uint8_t *));
                if (!raw || !v->bat || !v->bm) {
                    e = dimg_fail(DIMG_ENOMEM, "out of memory");
                } else if (!(e = dimg_pread_full(fd, v->table_off, raw, nb))) {
                    for (uint32_t i = 0; i < v->max_entries; i++) v->bat[i] = rdbe32(raw + 4 * (size_t)i);
                }
                free(raw);
            }
        }
    }
    if (e) {
        vhd_close(d); /* fd ещё не принадлежит v */
        return e;
    }
    v->fd = fd;
    *out = d;
    return DIMG_OK;
}

dimg_err bdev_vhd_open(const char *path, int writable, bdev_t **out) {
    int fd = open(path, writable ? O_RDWR : O_RDONLY);
    if (fd < 0) return dimg_fail(errno == ENOENT ? DIMG_ENOTFOUND : DIMG_EIO, "cannot open %s: %s", path, strerror(errno));
    dimg_err e = load(fd, writable, out);
    if (e) close(fd);
    return e;
}

dimg_err bdev_vhd_create(const char *path, uint64_t size, int dynamic, bdev_t **out) {
    if (size == 0) return dimg_fail(DIMG_EINVAL, "VHD size must be positive");
    if (size > MAX_SIZE) return dimg_fail(DIMG_EINVAL, "VHD size exceeds format limit (~2040 GiB)");
    size = round_to_chs(size);
    if (size > MAX_SIZE) return dimg_fail(DIMG_EINVAL, "VHD size exceeds format limit (~2040 GiB)");
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return dimg_fail(DIMG_EIO, "cannot create %s: %s", path, strerror(errno));
    uint8_t footer[SECTOR];
    dimg_err e = DIMG_OK;
    if (!dynamic) {
        build_footer(footer, size, DISK_FIXED, NO_OFFSET);
        if (ftruncate(fd, (off_t)size) != 0) e = dimg_fail(DIMG_EIO, "cannot size %s: %s", path, strerror(errno));
        if (!e) e = dimg_pwrite_full(fd, size, footer, SECTOR);
    } else {
        uint32_t bs = DEFAULT_BLOCK;
        uint64_t entries = (size + bs - 1) / bs;
        uint64_t bat_len = (entries * 4 + SECTOR - 1) / SECTOR * SECTOR;
        uint8_t h[1024];
        build_footer(footer, size, DISK_DYNAMIC, SECTOR);
        memset(h, 0, sizeof h);
        memcpy(h, "cxsparse", 8);
        wrbe64(h + 8, NO_OFFSET);
        wrbe64(h + 16, 3 * SECTOR);
        wrbe32(h + 24, 0x00010000);
        wrbe32(h + 28, (uint32_t)entries);
        wrbe32(h + 32, bs);
        wrbe32(h + 36, checksum(h, 1024, 36));
        uint8_t *bat = malloc((size_t)bat_len);
        if (!bat) {
            e = dimg_fail(DIMG_ENOMEM, "out of memory");
        } else {
            memset(bat, 0xFF, (size_t)bat_len);
            e = dimg_pwrite_full(fd, 0, footer, SECTOR);
            if (!e) e = dimg_pwrite_full(fd, SECTOR, h, 1024);
            if (!e) e = dimg_pwrite_full(fd, 3 * SECTOR, bat, (size_t)bat_len);
            if (!e) e = dimg_pwrite_full(fd, 3 * SECTOR + bat_len, footer, SECTOR);
            free(bat);
        }
    }
    close(fd);
    if (e) return e;
    return bdev_vhd_open(path, 1, out);
}

int dimg_vhd_describe(bdev_t *d, char *buf, size_t len) {
    if (d->ops != &vhd_ops) return 0;
    vhd_t *v = d->priv;
    snprintf(buf, len, "VHD (%s)", v->disk_type == DISK_FIXED ? "fixed" : "dynamic");
    return 1;
}
