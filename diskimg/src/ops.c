#include "ops.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LLU(x) ((unsigned long long)(x))


static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static time_t to_naive(time_t t) {
    struct tm l;
    if (!localtime_r(&t, &l)) return t;
    return (time_t)(days_from_civil(l.tm_year + 1900, (unsigned)l.tm_mon + 1, (unsigned)l.tm_mday) * 86400 +
                    l.tm_hour * 3600 + l.tm_min * 60 + l.tm_sec);
}

static time_t from_naive(time_t t) {
    struct tm g;
    if (!gmtime_r(&t, &g)) return t;
    g.tm_isdst = -1;
    return mktime(&g);
}

/* ---------------------------------------------------------------- цель */

typedef struct {
    bdev_t *img, *dev; /* dev = img или срез раздела */
    int dev_is_slice;
    const dimg_fs_driver *drv;
    dimg_fs *fs;
    dimg_part *parts;
    size_t nparts;
    int have_mbr;
    dimg_err mbr_code;
    char mbr_msg[512];
    int sel; /* индекс выбранного раздела, 0 = весь образ */
} target_t;

static void target_close(target_t *t, dimg_err *err) {
    if (t->fs) {
        dimg_err e = t->fs->ops->close(t->fs);
        if (e && !*err) *err = e;
        t->fs = NULL;
    }
    if (t->dev_is_slice && t->dev) bdev_close(t->dev);
    if (t->img) bdev_close(t->img);
    free(t->parts);
    memset(t, 0, sizeof *t);
}

static dimg_err use_slice(target_t *t, const dimg_part *p, bdev_t **out) {
    return bdev_slice(t->img, p->lba_start * 512, p->sectors * 512, out);
}

/* registry.locate */
static dimg_err locate(target_t *t, int part) {
    if (part < 0) {
        if ((t->drv = dimg_probe_fs(t->img))) { t->dev = t->img; return DIMG_OK; }
        if (!t->have_mbr) return dimg_fail(DIMG_EUNSUPP, "no supported filesystem found (no partition table)");
        for (size_t i = 0; i < t->nparts; i++) {
            dimg_part *p = &t->parts[i];
            if (p->is_extended || (p->lba_start + p->sectors) * 512 > t->img->size) continue;
            bdev_t *sl;
            if (use_slice(t, p, &sl)) continue;
            if ((t->drv = dimg_probe_fs(sl))) {
                t->dev = sl;
                t->dev_is_slice = 1;
                t->sel = p->index;
                return DIMG_OK;
            }
            bdev_close(sl);
        }
        return dimg_fail(DIMG_EUNSUPP, "no partition with a supported filesystem found");
    }
    if (!t->have_mbr) return dimg_fail(t->mbr_code, "%s", t->mbr_msg);
    for (size_t i = 0; i < t->nparts; i++) {
        dimg_part *p = &t->parts[i];
        if (p->index != part) continue;
        if (p->is_extended) return dimg_fail(DIMG_EINVAL, "partition %d is an extended container", part);
        if ((p->lba_start + p->sectors) * 512 > t->img->size) return dimg_fail(DIMG_ECORRUPT, "partition %d extends beyond the image", part);
        bdev_t *sl;
        dimg_err e = use_slice(t, p, &sl);
        if (e) return e;
        if (!(t->drv = dimg_probe_fs(sl))) {
            bdev_close(sl);
            return dimg_fail(DIMG_EUNSUPP, "partition %d: unsupported or unrecognized filesystem", part);
        }
        t->dev = sl;
        t->dev_is_slice = 1;
        t->sel = p->index;
        return DIMG_OK;
    }
    return dimg_fail(DIMG_ENOTFOUND, "no such partition: %d", part);
}

/* Открывает образ, читает MBR и ищет ФС. Если locate_err != NULL, ошибка поиска ФС не фатальна. */
static dimg_err open_base(const char *image, int part, int writable, target_t *t, dimg_err *locate_err) {
    memset(t, 0, sizeof *t);
    dimg_err e = dimg_open_image(image, writable, &t->img);
    if (e) return e;
    t->mbr_code = dimg_mbr_read(t->img, &t->parts, &t->nparts);
    if (t->mbr_code == DIMG_OK) t->have_mbr = 1;
    else snprintf(t->mbr_msg, sizeof t->mbr_msg, "%s", dimg_errmsg());
    e = locate(t, part);
    if (e) {
        if (locate_err) { *locate_err = e; return DIMG_OK; }
        dimg_err x = e;
        target_close(t, &x);
        return e;
    }
    return DIMG_OK;
}

static dimg_err open_fs(const char *image, int part, int writable, target_t *t) {
    dimg_err e = open_base(image, part, writable, t, NULL);
    if (e) return e;
    e = t->drv->open(t->dev, &t->fs);
    if (e) {
        dimg_err x = e;
        target_close(t, &x);
    }
    return e;
}

/* ---------------------------------------------------------------- пути */

static char *norm_path(const char *p) {
    char **parts;
    size_t n = dimg_split_path(p, &parts);
    char *out = malloc(strlen(p) + 2);
    if (!out || !parts) { free(out); dimg_free_parts(parts); return NULL; }
    out[0] = 0;
    if (n == 0) strcpy(out, "/");
    for (size_t i = 0; i < n; i++) {
        strcat(out, "/");
        strcat(out, parts[i]);
    }
    dimg_free_parts(parts);
    return out;
}

static char *join(const char *dir, const char *name) {
    size_t l = strlen(dir);
    while (l && dir[l - 1] == '/') l--;
    char *r = malloc(l + strlen(name) + 2);
    if (!r) return NULL;
    memcpy(r, dir, l);
    r[l] = '/';
    strcpy(r + l + 1, name);
    return r;
}

static dimg_err nomem(void) { return dimg_fail(DIMG_ENOMEM, "out of memory"); }

static const char *last_comp(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* ---------------------------------------------------------------- info */

static const char *kv_get(char **lines, size_t n, const char *key, size_t *idx) {
    size_t kl = strlen(key);
    for (size_t i = 0; i < n; i++)
        if (!strncmp(lines[i], key, kl) && lines[i][kl] == ':') {
            const char *v = lines[i] + kl + 1;
            while (*v == ' ') v++;
            *idx = i;
            return v;
        }
    return NULL;
}

dimg_err op_info(const char *image, int part) {
    target_t t;
    dimg_err le = DIMG_OK;
    dimg_err e = open_base(image, part, 0, &t, &le);
    if (e) return e;
    char buf[512];
    if (dimg_vhd_describe(t.img, buf, sizeof buf)) printf("Container: %s\n", buf);
    else printf("Container: raw\n");
    printf("Size: %llu bytes\n", LLU(t.img->size));
    if (t.have_mbr && t.nparts) {
        printf("Partitions:\n");
        printf("  #  Boot  Type  Name              Start (LBA)     Sectors  Size\n");
        for (size_t i = 0; i < t.nparts; i++) {
            dimg_part *p = &t.parts[i];
            const char *nm = dimg_mbr_type_name(p->type);
            char hex[8];
            if (!nm) { snprintf(hex, sizeof hex, "0x%02X", p->type); nm = hex; }
            char size[40];
            snprintf(size, sizeof size, "%llu bytes", LLU(p->sectors * 512));
            printf("  %-2d %-5s 0x%02X  %-16s %12llu %11llu  %s%s\n", p->index, p->bootable ? "*" : " ", p->type, nm,
                   LLU(p->lba_start), LLU(p->sectors), size, (!le && t.sel == p->index) ? " <-" : "");
        }
    } else {
        printf("Partitions: none\n");
    }
    fflush(stdout);
    if (le) {
        target_close(&t, &e);
        return le;
    }
    e = t.drv->open(t.dev, &t.fs);
    if (!e) {
        char *ib = calloc(1, 16384);
        if (!ib) e = nomem();
        else {
            e = t.fs->ops->info(t.fs, ib, 16384);
            if (!e) {
                char *lines[128];
                size_t n = 0;
                for (char *l = ib; *l && n < 128;) {
                    char *nl = strchr(l, '\n');
                    if (nl) *nl = 0;
                    if (*l) lines[n++] = l;
                    if (!nl) break;
                    l = nl + 1;
                }
                size_t idx, used[128] = {0};
                printf("Filesystem:\n");
                const char *v;
                if ((v = kv_get(lines, n, "type", &idx))) used[idx] = 1;
                printf("  Type: %s\n", v ? v : t.drv->name);
                if ((v = kv_get(lines, n, "label", &idx))) used[idx] = 1;
                printf("  Label: %s\n", v ? v : "");
                if ((v = kv_get(lines, n, "cluster_size", &idx))) { used[idx] = 1; printf("  Cluster size: %s\n", v); }
                else if ((v = kv_get(lines, n, "block_size", &idx))) { used[idx] = 1; printf("  Block size: %s\n", v); }
                if ((v = kv_get(lines, n, "total_bytes", &idx))) { used[idx] = 1; printf("  Total: %s bytes\n", v); }
                if ((v = kv_get(lines, n, "free_bytes", &idx))) { used[idx] = 1; printf("  Free: %s bytes\n", v); }
                if ((v = kv_get(lines, n, "fs", &idx))) used[idx] = 1;
                if ((v = kv_get(lines, n, "cluster_size", &idx))) used[idx] = 1;
                if ((v = kv_get(lines, n, "block_size", &idx))) used[idx] = 1;
                for (size_t i = 0; i < n; i++)
                    if (!used[i]) printf("  %s\n", lines[i]);
            }
            free(ib);
        }
    }
    fflush(stdout);
    target_close(&t, &e);
    return e;
}

/* ---------------------------------------------------------------- ls */

static int cmp_entry(const void *a, const void *b) {
    const dimg_entry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;
    return dimg_strcasecmp_utf8(x->name, y->name);
}

static void print_entry(const dimg_entry *en, const char *name, int longfmt) {
    if (longfmt) {
        char tm[32] = "                ";
        if (en->mtime) {
            struct tm g;
            time_t m = en->mtime;
            if (gmtime_r(&m, &g)) strftime(tm, sizeof tm, "%Y-%m-%d %H:%M", &g);
        }
        char sz[32];
        if (en->is_dir) snprintf(sz, sizeof sz, "<DIR>");
        else snprintf(sz, sizeof sz, "%llu", LLU(en->size));
        printf("%s  %10s  %s\n", tm, sz, name);
    } else {
        printf("%s%s\n", name, en->is_dir ? "/" : "");
    }
}

static dimg_err ls_dir(dimg_fs *fs, const char *path, const char *prefix, int longfmt, int rec) {
    dimg_entry *ents;
    size_t n;
    dimg_err e = fs->ops->listdir(fs, path, &ents, &n);
    if (e) return e;
    if (n > 1) qsort(ents, n, sizeof *ents, cmp_entry);
    for (size_t i = 0; i < n && !e; i++) {
        size_t pl = strlen(prefix);
        char *name = malloc(pl + strlen(ents[i].name) + 1);
        if (!name) { e = nomem(); break; }
        sprintf(name, "%s%s", prefix, ents[i].name);
        print_entry(&ents[i], name, longfmt);
        if (rec && ents[i].is_dir) {
            char *sub = join(path, ents[i].name);
            char *np = malloc(strlen(name) + 2);
            if (!sub || !np) e = nomem();
            else {
                sprintf(np, "%s/", name);
                e = ls_dir(fs, sub, np, longfmt, rec);
            }
            free(sub);
            free(np);
        }
        free(name);
    }
    free(ents);
    return e;
}

dimg_err op_ls(const char *image, int part, const char *path, int longfmt, int rec) {
    target_t t;
    dimg_err e = open_fs(image, part, 0, &t);
    if (e) return e;
    char *p = norm_path(path ? path : "/");
    if (!p) e = nomem();
    else {
        dimg_entry st;
        e = t.fs->ops->stat(t.fs, p, &st);
        if (!e) {
            if (st.is_dir) e = ls_dir(t.fs, p, "", longfmt, rec);
            else print_entry(&st, st.name, longfmt);
        }
        free(p);
    }
    fflush(stdout);
    target_close(&t, &e);
    return e;
}

/* ---------------------------------------------------------------- cat */

dimg_err op_cat(const char *image, int part, const char *path) {
    target_t t;
    dimg_err e = open_fs(image, part, 0, &t);
    if (e) return e;
    char *p = norm_path(path);
    if (!p) e = nomem();
    else {
        dimg_entry st;
        uint8_t *data = NULL;
        size_t len = 0;
        e = t.fs->ops->stat(t.fs, p, &st);
        if (!e && st.is_dir) e = dimg_fail(DIMG_EINVAL, "is a directory: %s", p);
        if (!e) e = t.fs->ops->read_file(t.fs, p, &data, &len);
        if (!e) {
            if (len && fwrite(data, 1, len, stdout) != len) e = dimg_fail(DIMG_EIO, "write to stdout failed");
            free(data);
        }
        free(p);
    }
    if (fflush(stdout) != 0 && !e) e = dimg_fail(DIMG_EIO, "write to stdout failed");
    target_close(&t, &e);
    return e;
}

/* ---------------------------------------------------------------- extract */

static dimg_err mkdirs_host(const char *path) {
    char *s = strdup(path);
    if (!s) return nomem();
    for (char *p = s + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(s, 0777) != 0 && errno != EEXIST) goto bad;
        *p = '/';
    }
    if (mkdir(s, 0777) != 0 && errno != EEXIST) goto bad;
    free(s);
    return DIMG_OK;
bad:;
    int er = errno;
    free(s);
    return dimg_fail(DIMG_EIO, "%s: %s", path, strerror(er));
}

static void set_mtime(const char *path, time_t m) {
    if (!m) return;
    time_t r = from_naive(m);
    struct timespec ts[2] = {{r, 0}, {r, 0}};
    utimensat(AT_FDCWD, path, ts, 0);
}

static dimg_err safe_name(const char *n) {
    if (!n[0] || !strcmp(n, ".") || !strcmp(n, "..") || strchr(n, '/') || strchr(n, '\\'))
        return dimg_fail(DIMG_EINVAL, "unsafe file name in image: '%s'", n);
    return DIMG_OK;
}

static dimg_err extract_file(dimg_fs *fs, const char *src, const char *dst, time_t mtime) {
    struct stat hs;
    if (stat(dst, &hs) == 0 && S_ISDIR(hs.st_mode)) return dimg_fail(DIMG_EIO, "is a directory: %s", dst);
    uint8_t *data;
    size_t len;
    dimg_err e = fs->ops->read_file(fs, src, &data, &len);
    if (e) return e;
    FILE *f = fopen(dst, "wb");
    if (!f) e = dimg_fail(DIMG_EIO, "%s: %s", dst, strerror(errno));
    else {
        int bad = (len && fwrite(data, 1, len, f) != len);
        if (fclose(f) != 0) bad = 1;
        if (bad) e = dimg_fail(DIMG_EIO, "%s: %s", dst, strerror(errno));
        else set_mtime(dst, mtime);
    }
    free(data);
    if (!e && dimg_verbose) fprintf(stderr, "extract %s\n", src);
    return e;
}

static dimg_err extract_dir(dimg_fs *fs, const char *src, const char *dst) {
    dimg_err e = mkdirs_host(dst);
    if (e) return e;
    dimg_entry *ents;
    size_t n;
    if ((e = fs->ops->listdir(fs, src, &ents, &n))) return e;
    for (size_t i = 0; i < n && !e; i++) {
        if ((e = safe_name(ents[i].name))) break;
        char *s = join(src, ents[i].name), *d = join(dst, ents[i].name);
        if (!s || !d) e = nomem();
        else if (ents[i].is_dir) e = extract_dir(fs, s, d);
        else e = extract_file(fs, s, d, ents[i].mtime);
        free(s);
        free(d);
    }
    free(ents);
    if (!e && strcmp(src, "/")) {
        dimg_entry st;
        if (fs->ops->stat(fs, src, &st) == DIMG_OK) set_mtime(dst, st.mtime);
    }
    return e;
}

dimg_err op_extract(const char *image, int part, char **paths, int npaths, const char *outdir) {
    target_t t;
    dimg_err e = open_fs(image, part, 0, &t);
    if (e) return e;
    char *def[1] = {"/"};
    if (npaths == 0) { paths = def; npaths = 1; }
    for (int i = 0; i < npaths && !e; i++) {
        char *p = norm_path(paths[i]);
        if (!p) { e = nomem(); break; }
        dimg_entry st;
        e = t.fs->ops->stat(t.fs, p, &st);
        if (!e) e = mkdirs_host(outdir);
        if (!e) {
            if (!strcmp(p, "/")) e = extract_dir(t.fs, "/", outdir);
            else {
                const char *base = last_comp(p);
                if (!(e = safe_name(base))) {
                    char *d = join(outdir, base);
                    if (!d) e = nomem();
                    else e = st.is_dir ? extract_dir(t.fs, p, d) : extract_file(t.fs, p, d, st.mtime);
                    free(d);
                }
            }
        }
        free(p);
    }
    target_close(&t, &e);
    return e;
}

/* ---------------------------------------------------------------- mkdir / add */

#define ISO_MAX_DEPTH 8
static size_t fs_max_depth(const dimg_fs *fs) { return fs->driver == &dimg_iso_driver ? ISO_MAX_DEPTH : 0; }

/* новый каталог глубже предела ФС - отказ до любых изменений */
static dimg_err check_depth(const dimg_fs *fs, size_t depth) {
    size_t lim = fs_max_depth(fs);
    if (lim && depth > lim) return dimg_fail(DIMG_EINVAL, "ISO 9660: directory depth > %d", ISO_MAX_DEPTH);
    return DIMG_OK;
}

/* mkdir -p; если создавать придётся глубже предела ФС, ничего не создаётся */
static dimg_err mkdir_p(dimg_fs *fs, const char *path) {
    char **parts;
    size_t n = dimg_split_path(path, &parts);
    if (!parts) return nomem();
    char *cur = calloc(1, strlen(path) + 2);
    dimg_err e = DIMG_OK;
    if (!cur) e = nomem();
    int missing = 0;
    for (size_t i = 0; i < n && !e; i++) {
        strcat(cur, "/");
        strcat(cur, parts[i]);
        if (missing) { e = fs->ops->mkdir(fs, cur); continue; }
        dimg_entry st;
        dimg_err se = fs->ops->stat(fs, cur, &st);
        if (se == DIMG_OK) {
            if (!st.is_dir) e = dimg_fail(DIMG_EEXIST, "exists and is not a directory: %s", cur);
        } else if (se == DIMG_ENOTFOUND) {
            missing = 1;
            e = check_depth(fs, n);
            if (!e) e = fs->ops->mkdir(fs, cur);
        } else {
            e = se;
        }
    }
    free(cur);
    dimg_free_parts(parts);
    return e;
}

static dimg_err read_host_file(const char *path, uint8_t **data, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return dimg_fail(DIMG_ENOTFOUND, "%s: %s", path, strerror(errno));
    size_t cap = 65536, n = 0;
    uint8_t *b = malloc(cap);
    while (b) {
        size_t r = fread(b + n, 1, cap - n, f);
        n += r;
        if (n < cap) break;
        cap *= 2;
        uint8_t *nb = realloc(b, cap);
        if (!nb) { free(b); b = NULL; break; }
        b = nb;
    }
    int bad = ferror(f);
    fclose(f);
    if (!b) return nomem();
    if (bad) { free(b); return dimg_fail(DIMG_EIO, "cannot read %s", path); }
    *data = b;
    *len = n;
    return DIMG_OK;
}

static dimg_err add_file(dimg_fs *fs, const char *src, const char *target) {
    dimg_entry ex;
    dimg_err e = fs->ops->stat(fs, target, &ex);
    if (e == DIMG_OK) {
        if (ex.is_dir) return dimg_fail(DIMG_EEXIST, "is a directory: %s", target);
    } else if (e != DIMG_ENOTFOUND) {
        return e;
    }
    struct stat hs;
    uint8_t *data = NULL;
    size_t len = 0;
    if (stat(src, &hs) != 0) return dimg_fail(DIMG_ENOTFOUND, "%s: %s", src, strerror(errno));
    if ((e = read_host_file(src, &data, &len))) return e;
    e = fs->ops->write_file(fs, target, data, len, to_naive(hs.st_mtime));
    free(data);
    if (!e && dimg_verbose) fprintf(stderr, "add %s\n", target);
    return e;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* mtime каталога образа = mtime исходного каталога (после записи содержимого) */
static dimg_err set_dir_mtime(dimg_fs *fs, const char *target, const char *src) {
    struct stat hs;
    if (!fs->ops->set_mtime || stat(src, &hs) != 0) return DIMG_OK;
    return fs->ops->set_mtime(fs, target, to_naive(hs.st_mtime));
}

/* число уровней подкаталогов внутри src (как add_dir: ссылки на каталоги не считаются) */
static size_t src_depth(const char *src) {
    DIR *d = opendir(src);
    if (!d) return 0;
    size_t best = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *s = join(src, de->d_name);
        struct stat ls;
        if (s && lstat(s, &ls) == 0 && S_ISDIR(ls.st_mode)) {
            size_t k = 1 + src_depth(s);
            if (k > best) best = k;
        }
        free(s);
    }
    closedir(d);
    return best;
}

static dimg_err add_dir(dimg_fs *fs, const char *src, const char *target) {
    DIR *d = opendir(src);
    if (!d) return dimg_fail(DIMG_EIO, "%s: %s", src, strerror(errno));
    char **names = NULL;
    size_t nn = 0, cap = 0;
    dimg_err e = DIMG_OK;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (nn == cap) {
            cap = cap ? cap * 2 : 16;
            char **t = realloc(names, cap * sizeof *names);
            if (!t) { e = nomem(); break; }
            names = t;
        }
        if (!(names[nn] = strdup(de->d_name))) { e = nomem(); break; }
        nn++;
    }
    closedir(d);
    if (nn > 1) qsort(names, nn, sizeof *names, cmp_str);
    for (size_t i = 0; i < nn; i++) {
        if (!e) {
            char *s = join(src, names[i]), *t = join(target, names[i]);
            struct stat ls, hs;
            int link = 0, ok = 0;
            if (!s || !t) e = nomem();
            else {
                link = lstat(s, &ls) == 0 && S_ISLNK(ls.st_mode);
                ok = stat(s, &hs) == 0;
            }
            if (e) { /* nomem */ }
            else if (ok && link && S_ISDIR(hs.st_mode)) {
                /* ссылки на каталоги внутри дерева не обходятся */
                fflush(stdout);
                fprintf(stderr, "diskimg: warning: skipping symbolic link to a directory: %s\n", s);
            } else if (ok && S_ISDIR(hs.st_mode)) {
                e = mkdir_p(fs, t);
                if (!e) e = add_dir(fs, s, t);
                if (!e) e = set_dir_mtime(fs, t, s);
            } else if (ok && S_ISREG(hs.st_mode)) e = add_file(fs, s, t);
            else if (dimg_verbose) fprintf(stderr, "skip %s (not a regular file)\n", s);
            free(s);
            free(t);
        }
        free(names[i]);
    }
    free(names);
    return e;
}

/* лексическая abspath */
static char *abs_basename(const char *src) {
    char cwd[PATH_MAX];
    size_t cap = strlen(src) + PATH_MAX + 2;
    char *full = malloc(cap), *out = calloc(1, cap);
    if (!full || !out) { free(full); free(out); return NULL; }
    if (src[0] == '/') strcpy(full, src);
    else {
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(full, cap, "%s/%s", cwd, src);
    }
    char **parts;
    size_t n = dimg_split_path(full, &parts), k = 0;
    char **stack = calloc(n + 1, sizeof *stack);
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(parts[i], ".")) continue;
        if (!strcmp(parts[i], "..")) { if (k) k--; continue; }
        stack[k++] = parts[i];
    }
    strcpy(out, k ? stack[k - 1] : "");
    free(stack);
    dimg_free_parts(parts);
    free(full);
    return out;
}

/* ops.add_tree */
static dimg_err add_tree(dimg_fs *fs, const char *src, const char *dest, int contents_only) {
    char *dd = norm_path(dest);
    if (!dd) return nomem();
    struct stat hs;
    int is_dir = stat(src, &hs) == 0 && S_ISDIR(hs.st_mode);
    dimg_err e = DIMG_OK;
    if (is_dir && fs_max_depth(fs)) { /* отказ до любых изменений, если дерево глубже предела */
        size_t extra = (contents_only ? 0 : 1) + src_depth(src);
        if (extra) {
            char **parts;
            size_t n = dimg_split_path(dd, &parts);
            dimg_free_parts(parts);
            e = check_depth(fs, n + extra);
        }
    }
    if (!e) e = mkdir_p(fs, dd);
    if (e) { free(dd); return e; }
    if (is_dir) {
        if (contents_only) e = add_dir(fs, src, dd);
        else {
            char *name = abs_basename(src);
            char *target = name ? join(dd, name) : NULL;
            if (!target) e = nomem();
            else {
                e = mkdir_p(fs, target);
                if (!e) e = add_dir(fs, src, target);
                if (!e) e = set_dir_mtime(fs, target, src);
            }
            free(name);
            free(target);
        }
    } else if (stat(src, &hs) == 0 && S_ISREG(hs.st_mode)) {
        char *target = join(dd, last_comp(src));
        if (!target) e = nomem();
        else e = add_file(fs, src, target);
        free(target);
    } else {
        e = dimg_fail(DIMG_ENOTFOUND, "%s: no such file or directory", src);
    }
    free(dd);
    return e;
}

dimg_err op_add(const char *image, int part, char **srcs, int nsrc, const char *dest) {
    struct stat hs;
    for (int i = 0; i < nsrc; i++)
        if (stat(srcs[i], &hs) != 0) return dimg_fail(DIMG_ENOTFOUND, "%s: no such file or directory", srcs[i]);
    target_t t;
    dimg_err e = open_fs(image, part, 1, &t);
    if (e) return e;
    for (int i = 0; i < nsrc && !e; i++) e = add_tree(t.fs, srcs[i], dest ? dest : "/", 0);
    target_close(&t, &e);
    return e;
}

/* ---------------------------------------------------------------- rm / mkdir */

static dimg_err remove_tree(dimg_fs *fs, const char *path, int rec) {
    dimg_entry st;
    dimg_err e = fs->ops->stat(fs, path, &st);
    if (e) return e;
    if (st.is_dir) {
        if (!rec) return dimg_fail(DIMG_EINVAL, "is a directory (use -r): %s", path);
        dimg_entry *ents;
        size_t n;
        if ((e = fs->ops->listdir(fs, path, &ents, &n))) return e;
        for (size_t i = 0; i < n && !e; i++) {
            char *c = join(path, ents[i].name);
            e = c ? remove_tree(fs, c, rec) : nomem();
            free(c);
        }
        free(ents);
        if (e) return e;
    }
    e = fs->ops->remove(fs, path);
    if (!e && dimg_verbose) fprintf(stderr, "remove %s\n", path);
    return e;
}

dimg_err op_rm(const char *image, int part, char **paths, int npaths, int rec) {
    target_t t;
    dimg_err e = open_fs(image, part, 1, &t);
    if (e) return e;
    for (int i = 0; i < npaths && !e; i++) {
        char *p = norm_path(paths[i]);
        if (!p) e = nomem();
        else if (!strcmp(p, "/")) e = dimg_fail(DIMG_EINVAL, "refusing to remove the root directory");
        else e = remove_tree(t.fs, p, rec);
        free(p);
    }
    target_close(&t, &e);
    return e;
}

dimg_err op_mkdir(const char *image, int part, const char *path, int parents) {
    target_t t;
    dimg_err e = open_fs(image, part, 1, &t);
    if (e) return e;
    if (parents) e = mkdir_p(t.fs, path);
    else {
        char *p = norm_path(path);
        e = p ? t.fs->ops->mkdir(t.fs, p) : nomem();
        free(p);
    }
    target_close(&t, &e);
    return e;
}

/* ---------------------------------------------------------------- create */

static const struct { const char *n; uint64_t v; } floppies[] = {
    {"360K", 368640}, {"720K", 737280}, {"1.2M", 1228800}, {"1.44M", 1474560}, {"2.88M", 2949120}};

static const char *floppy_key(const char *s) {
    for (size_t i = 0; i < sizeof floppies / sizeof *floppies; i++)
        if (!strcasecmp(s, floppies[i].n)) return floppies[i].n;
    return NULL;
}

/* regex: (\d+(\.\d+)?)\s*([KMGT]?)B? (после upper/strip) */
static int parse_size(const char *s, uint64_t *out) {
    const char *k = floppy_key(s);
    if (k) {
        for (size_t i = 0; i < sizeof floppies / sizeof *floppies; i++)
            if (floppies[i].n == k) *out = floppies[i].v;
        return 1;
    }
    while (*s == ' ' || *s == '\t') s++;
    const char *p = s;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') p++;
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    char num[64];
    size_t nl = (size_t)(p - s);
    if (nl >= sizeof num) return 0;
    memcpy(num, s, nl);
    num[nl] = 0;
    while (*p == ' ' || *p == '\t') p++;
    double mul = 1;
    switch (*p) {
    case 'k': case 'K': mul = 1024.0; p++; break;
    case 'm': case 'M': mul = 1048576.0; p++; break;
    case 'g': case 'G': mul = 1073741824.0; p++; break;
    case 't': case 'T': mul = 1099511627776.0; p++; break;
    default: break;
    }
    if (*p == 'b' || *p == 'B') p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p) return 0;
    double v = strtod(num, NULL) * mul;
    if (v < 1 || v > 9e18) return 0;
    *out = (uint64_t)v;
    return 1;
}

dimg_err op_create(const char *image, const create_opts *o, int *usage) {
    *usage = 0;
    const char *fsn = o->fs;
    const char *cont = o->container ? o->container : "raw";
    int is_iso = !strcmp(fsn, "iso9660"), fat = 0;
    uint8_t ptype = 0;
    if (!strcmp(fsn, "fat12")) { fat = 12; ptype = 0x01; }
    else if (!strcmp(fsn, "fat16")) { fat = 16; ptype = 0x06; }
    else if (!strcmp(fsn, "fat32")) { fat = 32; ptype = 0x0C; }
    else if (!strcmp(fsn, "ntfs")) ptype = 0x07;
    else if (!is_iso) { *usage = 1; return dimg_fail(DIMG_EINVAL, "invalid --fs '%s'", fsn); }
    int vhd = 0, dyn = 0, raw = !strcmp(cont, "raw");
    if (!strcmp(cont, "vhd-fixed")) vhd = 1;
    else if (!strcmp(cont, "vhd-dynamic")) vhd = dyn = 1;
    else if (!raw) { *usage = 1; return dimg_fail(DIMG_EINVAL, "invalid --container '%s'", cont); }

    if (access(image, F_OK) == 0) return dimg_fail(DIMG_EEXIST, "already exists: %s", image);
    struct stat hs;
    if (o->from && !(stat(o->from, &hs) == 0 && S_ISDIR(hs.st_mode)))
        return dimg_fail(DIMG_ENOTFOUND, "not a directory: %s", o->from);
    uint64_t size = 0;
    if (is_iso) {
        if (!raw) { *usage = 1; return dimg_fail(DIMG_EINVAL, "iso9660 supports only --container raw"); }
        /* размер ISO определяется содержимым (образ пересобирается целиком) */
        if (o->size) fprintf(stderr, "diskimg: warning: --size is ignored for iso9660\n");
    } else {
        if (!o->size) { *usage = 1; return dimg_fail(DIMG_EINVAL, "--size is required"); }
        if (!parse_size(o->size, &size)) { *usage = 1; return dimg_fail(DIMG_EINVAL, "invalid size: '%s'", o->size); }
    }
    const char *floppy = (fat == 12 && raw && o->size) ? floppy_key(o->size) : NULL;
    const dimg_fs_driver *drv = is_iso ? &dimg_iso_driver : fat ? &dimg_fat_driver : &dimg_ntfs_driver;
    if (dimg_driver_is_stub(drv)) return dimg_fail(DIMG_EUNSUPP, "%s: not supported (driver unavailable)", fsn);
    int use_mbr = !is_iso && !floppy && (!raw || fat != 12);

    bdev_t *img = NULL, *slice = NULL;
    dimg_fs *fs = NULL;
    dimg_err e;
    if (vhd) e = bdev_vhd_create(image, size, dyn, &img);
    else e = bdev_file_create(image, size, &img);
    if (e) { unlink(image); return e; }
    if (use_mbr) {
        dimg_part_spec sp = {ptype, 0, 0};
        dimg_part *parts = NULL;
        size_t np = 0;
        e = dimg_mbr_create(img, &sp, 1);
        if (!e) e = dimg_mbr_read(img, &parts, &np);
        if (!e && np == 0) e = dimg_fail(DIMG_ECORRUPT, "partition table is empty");
        if (!e) e = bdev_slice(img, parts[0].lba_start * 512, parts[0].sectors * 512, &slice);
        free(parts);
    }
    if (!e) {
        char opts[96] = "";
        if (fat) snprintf(opts, sizeof opts, "fat_type=%d", fat);
        if (floppy) snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%sfloppy=%s", opts[0] ? "," : "", floppy);
        e = drv->format(slice ? slice : img, o->label ? o->label : "", opts[0] ? opts : NULL, &fs);
    }
    if (!e && o->from) e = add_tree(fs, o->from, "/", 1);
    if (fs) {
        dimg_err ce = fs->ops->close(fs);
        if (ce && !e) e = ce;
    }
    if (slice) bdev_close(slice);
    bdev_close(img);
    if (e) unlink(image);
    return e;
}
