/* Таблица разделов MBR */
#include "internal.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SECTOR 512u
#define ALIGN 2048ll /* секторов = 1 MiB */

static int is_ext(uint8_t t) { return t == 0x05 || t == 0x0F || t == 0x85; }

const char *dimg_mbr_type_name(uint8_t t) {
    switch (t) {
    case 0x01: return "FAT12";
    case 0x04: return "FAT16 <32M";
    case 0x05: return "Extended";
    case 0x06: return "FAT16";
    case 0x07: return "NTFS/HPFS/exFAT";
    case 0x0B: return "FAT32 CHS";
    case 0x0C: return "FAT32 LBA";
    case 0x0E: return "FAT16 LBA";
    case 0x0F: return "Extended LBA";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux";
    case 0x85: return "Linux extended";
    case 0xEE: return "GPT protective";
    }
    return NULL;
}

static dimg_err push(dimg_part **arr, size_t *n, size_t *cap, dimg_part p) {
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 8;
        dimg_part *t = realloc(*arr, nc * sizeof **arr);
        if (!t) return dimg_fail(DIMG_ENOMEM, "out of memory");
        *arr = t;
        *cap = nc;
    }
    (*arr)[(*n)++] = p;
    return DIMG_OK;
}

dimg_err dimg_mbr_read(bdev_t *d, dimg_part **parts, size_t *count) {
    uint8_t mbr[SECTOR];
    dimg_part *res = NULL;
    size_t n = 0, cap = 0;
    dimg_err e;
    *parts = NULL;
    *count = 0;
    if (d->size < SECTOR) return dimg_fail(DIMG_ENOTFOUND, "device too small for MBR");
    if ((e = bdev_read(d, 0, mbr, SECTOR))) return e;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return dimg_fail(DIMG_ENOTFOUND, "no MBR signature (0x55AA)");
    int ext = -1;
    for (int i = 0; i < 4; i++) {
        const uint8_t *r = mbr + 446 + 16 * i;
        uint8_t boot = r[0], type = r[4];
        uint32_t lba = rd32(r + 8), cnt = rd32(r + 12);
        if (type == 0xEE) { free(res); return dimg_fail(DIMG_EUNSUPP, "GPT partition table is not supported (protective MBR 0xEE)"); }
        if (type == 0 || cnt == 0) continue;
        if (boot != 0 && boot != 0x80) { free(res); return dimg_fail(DIMG_ECORRUPT, "invalid boot flag 0x%02X in MBR entry %d", boot, i + 1); }
        dimg_part p = {i + 1, type, boot == 0x80, is_ext(type), lba, cnt};
        if ((e = push(&res, &n, &cap, p))) { free(res); return e; }
        if (p.is_extended && ext < 0) ext = (int)(n - 1);
    }
    if (ext >= 0) {
        uint64_t ext_start = res[ext].lba_start, ebr = ext_start;
        int idx = 5;
        size_t nlog = 0;
        uint64_t seen[1100];
        size_t nseen = 0;
        for (;;) {
            for (size_t i = 0; i < nseen; i++)
                if (seen[i] == ebr) { free(res); return dimg_fail(DIMG_ECORRUPT, "corrupt EBR chain"); }
            if ((ebr + 1) * SECTOR > d->size || nseen >= 1100) { free(res); return dimg_fail(DIMG_ECORRUPT, "corrupt EBR chain"); }
            seen[nseen++] = ebr;
            uint8_t sec[SECTOR];
            if ((e = bdev_read(d, ebr * SECTOR, sec, SECTOR))) { free(res); return e; }
            if (sec[510] != 0x55 || sec[511] != 0xAA) {
                free(res);
                return dimg_fail(DIMG_ECORRUPT, "EBR at LBA %llu has no 0x55AA signature", (unsigned long long)ebr);
            }
            const uint8_t *e0 = sec + 446, *e1 = sec + 462;
            if (e0[4] != 0 && rd32(e0 + 12) != 0) {
                dimg_part p = {idx++, e0[4], e0[0] == 0x80, 0, ebr + rd32(e0 + 8), rd32(e0 + 12)};
                p.is_extended = is_ext(p.type);
                if ((e = push(&res, &n, &cap, p))) { free(res); return e; }
                nlog++;
            }
            if (e1[4] == 0 || rd32(e1 + 12) == 0) break;
            ebr = ext_start + rd32(e1 + 8);
            if (nlog > 1000) { free(res); return dimg_fail(DIMG_ECORRUPT, "EBR chain too long"); }
        }
    }
    *parts = res;
    *count = n;
    return DIMG_OK;
}

/* ---------------------------------------------------------------- создание */

static void chs(uint8_t *out, uint64_t lba) {
    uint64_t c = lba / (255 * 63), rem = lba % (255 * 63);
    if (c > 1023) { out[0] = 0xFE; out[1] = 0xFF; out[2] = 0xFF; return; }
    uint64_t h = rem / 63, s = rem % 63;
    out[0] = (uint8_t)h;
    out[1] = (uint8_t)((s + 1) | ((c >> 8) << 6));
    out[2] = (uint8_t)(c & 0xFF);
}

static void pack_entry(uint8_t *o, int bootable, uint8_t type, uint64_t lba, uint64_t n) {
    memset(o, 0, 16);
    if (n == 0) return;
    o[0] = bootable ? 0x80 : 0;
    chs(o + 1, lba);
    o[4] = type;
    chs(o + 5, lba + n - 1);
    wr32(o + 8, (uint32_t)lba);
    wr32(o + 12, (uint32_t)n);
}

static int64_t up(int64_t x) { return (x + ALIGN - 1) / ALIGN * ALIGN; }

static dimg_err place(int64_t lba, const dimg_part_spec *spec, int64_t overhead, int64_t limit, int64_t *out) {
    int64_t n;
    if (spec->size == 0) {
        int64_t rem = limit - lba - overhead;
        n = rem >= ALIGN ? rem / ALIGN * ALIGN : rem;
    } else {
        int64_t sec = (int64_t)((spec->size + SECTOR - 1) / SECTOR);
        n = up(sec);
        if (lba + overhead + n > limit) n = sec;
    }
    if (n <= 0 || lba + overhead + n > limit) return dimg_fail(DIMG_ENOSPC, "partitions do not fit on the device");
    *out = n;
    return DIMG_OK;
}

dimg_err dimg_mbr_create(bdev_t *d, const dimg_part_spec *specs, size_t count) {
    if (count == 0) return dimg_fail(DIMG_EINVAL, "no partitions requested");
    if (d->size < SECTOR) return dimg_fail(DIMG_EINVAL, "device too small for MBR");
    int64_t total = (int64_t)(d->size / SECTOR);
    for (size_t i = 0; i < count; i++) {
        if (specs[i].type == 0) return dimg_fail(DIMG_EINVAL, "invalid partition type 0x%02X", specs[i].type);
        if (specs[i].size == 0 && i != count - 1) return dimg_fail(DIMG_EINVAL, "only the last partition may have size 0");
    }
    int use_ext = count > 4;
    size_t nprim = use_ext ? 3 : count;
    uint8_t entries[4][16];
    memset(entries, 0, sizeof entries);
    size_t nent = 0;
    int64_t lba = ALIGN;
    dimg_err e;
    for (size_t i = 0; i < nprim; i++) {
        int64_t n;
        if ((e = place(lba, &specs[i], 0, total, &n))) return e;
        if (lba + n > 0xFFFFFFFFll) return dimg_fail(DIMG_ENOSPC, "MBR cannot address sectors beyond 2 TiB");
        pack_entry(entries[nent++], specs[i].bootable, specs[i].type, (uint64_t)lba, (uint64_t)n);
        lba += up(n);
    }
    size_t nlog = use_ext ? count - 3 : 0;
    int64_t *spos = NULL, *slen = NULL;
    uint8_t (*ebrs)[SECTOR] = NULL;
    if (use_ext) {
        spos = malloc(nlog * sizeof *spos);
        slen = malloc(nlog * sizeof *slen);
        ebrs = calloc(nlog, SECTOR);
        if (!spos || !slen || !ebrs) { e = dimg_fail(DIMG_ENOMEM, "out of memory"); goto done; }
        int64_t ext_start = lba, pos = ext_start;
        for (size_t j = 0; j < nlog; j++) {
            int64_t n;
            if ((e = place(pos, &specs[3 + j], ALIGN, total, &n))) goto done;
            spos[j] = pos;
            slen[j] = n;
            pos += up(ALIGN + n);
        }
        int64_t ext_end = spos[nlog - 1] + ALIGN + slen[nlog - 1];
        pack_entry(entries[nent++], 0, 0x05, (uint64_t)ext_start, (uint64_t)(ext_end - ext_start));
        for (size_t j = 0; j < nlog; j++) {
            uint8_t *sec = ebrs[j];
            pack_entry(sec + 446, specs[3 + j].bootable, specs[3 + j].type, (uint64_t)(spos[j] + ALIGN), (uint64_t)slen[j]);
            wr32(sec + 446 + 8, (uint32_t)ALIGN); /* LBA относителен самого EBR */
            if (j + 1 < nlog) {
                int64_t nstart = spos[j + 1], nlen = ALIGN + slen[j + 1];
                pack_entry(sec + 462, 0, 0x05, (uint64_t)nstart, (uint64_t)nlen);
                wr32(sec + 462 + 8, (uint32_t)(nstart - ext_start));
            }
            sec[510] = 0x55;
            sec[511] = 0xAA;
        }
    }
    {
        uint8_t old[SECTOR], mbr[SECTOR];
        if ((e = bdev_read(d, 0, old, SECTOR))) goto done;
        memset(mbr, 0, sizeof mbr);
        memcpy(mbr, old, 440);
        uint32_t sig = 0;
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) { if (read(fd, &sig, 4) != 4) sig = 0; close(fd); }
        if (!sig) sig = 1;
        wr32(mbr + 440, sig);
        for (int i = 0; i < 4; i++) memcpy(mbr + 446 + 16 * i, entries[i], 16);
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
        for (size_t j = 0; j < nlog; j++)
            if ((e = bdev_write(d, (uint64_t)spos[j] * SECTOR, ebrs[j], SECTOR))) goto done;
        if ((e = bdev_write(d, 0, mbr, SECTOR))) goto done;
        e = bdev_flush(d);
    }
done:
    free(spos);
    free(slen);
    free(ebrs);
    return e;
}
