/* Блочные устройства */
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

dimg_err bdev_resize(bdev_t *d, uint64_t new_size) {
    if (!d->ops->resize) return dimg_fail(DIMG_EUNSUPP, "device cannot be resized");
    if (!d->writable) return dimg_fail(DIMG_EROFS, "device opened read-only");
    return d->ops->resize(d, new_size);
}

void bdev_close(bdev_t *d) {
    if (d) d->ops->close(d);
}

/* ---------------------------------------------------------------- file */

dimg_err dimg_pread_full(int fd, uint64_t off, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len) {
        ssize_t r = pread(fd, p, len, (off_t)off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return dimg_fail(DIMG_EIO, "read error: %s", strerror(errno));
        }
        if (r == 0) return dimg_fail(DIMG_EIO, "unexpected end of file at offset %llu", (unsigned long long)off);
        p += r; off += (uint64_t)r; len -= (size_t)r;
    }
    return DIMG_OK;
}

dimg_err dimg_pwrite_full(int fd, uint64_t off, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        ssize_t r = pwrite(fd, p, len, (off_t)off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return dimg_fail(errno == ENOSPC ? DIMG_ENOSPC : DIMG_EIO, "write error: %s", strerror(errno));
        }
        p += r; off += (uint64_t)r; len -= (size_t)r;
    }
    return DIMG_OK;
}

static int range_bad(const bdev_t *d, uint64_t off, size_t len) {
    return off > d->size || len > d->size - off;
}

static dimg_err file_read(bdev_t *d, uint64_t off, void *buf, size_t len) {
    if (range_bad(d, off, len))
        return dimg_fail(DIMG_EINVAL, "read out of range: %llu+%zu > %llu", (unsigned long long)off, len, (unsigned long long)d->size);
    return dimg_pread_full((int)(intptr_t)d->priv, off, buf, len);
}

static dimg_err file_write(bdev_t *d, uint64_t off, const void *buf, size_t len) {
    if (!d->writable) return dimg_fail(DIMG_EROFS, "device opened read-only");
    if (range_bad(d, off, len))
        return dimg_fail(DIMG_EINVAL, "write out of range: %llu+%zu > %llu", (unsigned long long)off, len, (unsigned long long)d->size);
    return dimg_pwrite_full((int)(intptr_t)d->priv, off, buf, len);
}

static dimg_err file_resize(bdev_t *d, uint64_t new_size) {
    if (ftruncate((int)(intptr_t)d->priv, (off_t)new_size) != 0)
        return dimg_fail(DIMG_EIO, "resize failed: %s", strerror(errno));
    d->size = new_size;
    return DIMG_OK;
}

static void file_close(bdev_t *d) {
    close((int)(intptr_t)d->priv);
    free(d);
}

static const struct bdev_ops file_ops = {file_read, file_write, NULL, file_resize, file_close};

static dimg_err file_wrap(int fd, int writable, bdev_t **out) {
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) { close(fd); return dimg_fail(DIMG_EIO, "cannot determine size: %s", strerror(errno)); }
    bdev_t *d = calloc(1, sizeof *d);
    if (!d) { close(fd); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    d->ops = &file_ops;
    d->size = (uint64_t)end;
    d->sector_size = 512;
    d->writable = writable;
    d->priv = (void *)(intptr_t)fd;
    *out = d;
    return DIMG_OK;
}

dimg_err bdev_file_open(const char *path, int writable, bdev_t **out) {
    int fd = open(path, writable ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        return dimg_fail(errno == ENOENT ? DIMG_ENOTFOUND : DIMG_EIO, "%s: %s", path, strerror(errno));
    }
    return file_wrap(fd, writable, out);
}

dimg_err bdev_file_create(const char *path, uint64_t size, bdev_t **out) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return dimg_fail(DIMG_EIO, "cannot create %s: %s", path, strerror(errno));
    if (ftruncate(fd, (off_t)size) != 0) {
        int e = errno;
        close(fd);
        return dimg_fail(DIMG_EIO, "cannot size %s: %s", path, strerror(e));
    }
    return file_wrap(fd, 1, out);
}

/* ---------------------------------------------------------------- slice */

struct slice {
    bdev_t *parent;
    uint64_t off;
};

static dimg_err slice_read(bdev_t *d, uint64_t off, void *buf, size_t len) {
    struct slice *s = d->priv;
    if (range_bad(d, off, len)) return dimg_fail(DIMG_EINVAL, "slice read out of range");
    return bdev_read(s->parent, s->off + off, buf, len);
}

static dimg_err slice_write(bdev_t *d, uint64_t off, const void *buf, size_t len) {
    struct slice *s = d->priv;
    if (!d->writable) return dimg_fail(DIMG_EROFS, "device opened read-only");
    if (range_bad(d, off, len)) return dimg_fail(DIMG_EINVAL, "slice write out of range");
    return bdev_write(s->parent, s->off + off, buf, len);
}

static dimg_err slice_flush(bdev_t *d) { return bdev_flush(((struct slice *)d->priv)->parent); }

static void slice_close(bdev_t *d) {
    free(d->priv);
    free(d);
}

static const struct bdev_ops slice_ops = {slice_read, slice_write, slice_flush, NULL, slice_close};

dimg_err bdev_slice(bdev_t *parent, uint64_t off, uint64_t size, bdev_t **out) {
    if (off > parent->size || size > parent->size - off)
        return dimg_fail(DIMG_EINVAL, "slice %llu+%llu exceeds device size %llu", (unsigned long long)off,
                         (unsigned long long)size, (unsigned long long)parent->size);
    bdev_t *d = calloc(1, sizeof *d);
    struct slice *s = calloc(1, sizeof *s);
    if (!d || !s) { free(d); free(s); return dimg_fail(DIMG_ENOMEM, "out of memory"); }
    s->parent = parent;
    s->off = off;
    d->ops = &slice_ops;
    d->size = size;
    d->sector_size = parent->sector_size;
    d->writable = parent->writable;
    d->priv = s;
    *out = d;
    return DIMG_OK;
}

/* ---------------------------------------------------------------- autodetect */

dimg_err dimg_open_image(const char *path, int writable, bdev_t **out) {
    struct stat st;
    if (stat(path, &st) != 0)
        return dimg_fail(errno == ENOENT ? DIMG_ENOTFOUND : DIMG_EIO, "%s: %s", path, strerror(errno));
    if (dimg_vhd_probe(path)) return bdev_vhd_open(path, writable, out);
    return bdev_file_open(path, writable, out);
}

/* Абсолютное смещение от корневого устройства */
uint64_t bdev_base_offset(bdev_t *d) {
    if (d->ops == &slice_ops) {
        struct slice *s = d->priv;
        return bdev_base_offset(s->parent) + s->off;
    }
    return 0;
}
