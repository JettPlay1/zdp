#ifndef DISKIMG_H
#define DISKIMG_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef enum {
    DIMG_OK = 0,
    DIMG_ENOTFOUND,
    DIMG_EEXIST,
    DIMG_ENOSPC,
    DIMG_ECORRUPT,
    DIMG_EUNSUPP,
    DIMG_EIO,
    DIMG_EINVAL,
    DIMG_ENOMEM,
    DIMG_EROFS,
    DIMG_ENOTEMPTY,
} dimg_err;

/* Устанавливает текст ошибки (printf-формат) и возвращает code */
dimg_err dimg_fail(dimg_err code, const char *fmt, ...);
const char *dimg_errmsg(void);
const char *dimg_strerror(dimg_err code);

/* ------------------------------------------------------------ block device */

typedef struct bdev bdev_t;

struct bdev_ops {
    dimg_err (*read)(bdev_t *d, uint64_t off, void *buf, size_t len);
    dimg_err (*write)(bdev_t *d, uint64_t off, const void *buf, size_t len);
    dimg_err (*flush)(bdev_t *d);
    dimg_err (*resize)(bdev_t *d, uint64_t new_size);
    void (*close)(bdev_t *d);
};

struct bdev {
    const struct bdev_ops *ops;
    uint64_t size;
    uint32_t sector_size; /* 512 */
    int writable;
    void *priv;
};

static inline dimg_err bdev_read(bdev_t *d, uint64_t off, void *buf, size_t len) { return d->ops->read(d, off, buf, len); }
static inline dimg_err bdev_write(bdev_t *d, uint64_t off, const void *buf, size_t len) { return d->ops->write(d, off, buf, len); }
static inline dimg_err bdev_flush(bdev_t *d) { return d->ops->flush ? d->ops->flush(d) : DIMG_OK; }
dimg_err bdev_resize(bdev_t *d, uint64_t new_size);
void bdev_close(bdev_t *d);

dimg_err bdev_file_open(const char *path, int writable, bdev_t **out);
dimg_err bdev_file_create(const char *path, uint64_t size, bdev_t **out);
/* Окно внутри parent; parent не закрывается вместе со срезом. */
dimg_err bdev_slice(bdev_t *parent, uint64_t off, uint64_t size, bdev_t **out);
/* Абсолютное смещение устройства от начала корневого (0 для файла/VHD, сумма offset для срезов).
 * Нужно FAT для поля hidden sectors. */
uint64_t bdev_base_offset(bdev_t *d);

/* VHD (src/container/vhd.c) */
int dimg_vhd_probe(const char *path);
dimg_err bdev_vhd_open(const char *path, int writable, bdev_t **out);
dimg_err bdev_vhd_create(const char *path, uint64_t size, int dynamic, bdev_t **out);

/* Открыть образ с автоопределением контейнера (raw | vhd). */
dimg_err dimg_open_image(const char *path, int writable, bdev_t **out);

/* MBR (src/container/mbr.c) */
typedef struct {
    int index;          /* 1 - 4 первичные, 5+ логические */
    uint8_t type;
    int bootable;
    int is_extended;
    uint64_t lba_start;
    uint64_t sectors;
} dimg_part;

dimg_err dimg_mbr_read(bdev_t *d, dimg_part **parts, size_t *count);

typedef struct {
    uint8_t type;
    uint64_t size; /* байт; 0 = до конца диска (только последний) */
    int bootable;
} dimg_part_spec;

dimg_err dimg_mbr_create(bdev_t *d, const dimg_part_spec *specs, size_t count);

/* ------------------------------------------------------------ file system */

#define DIMG_ATTR_RO     0x01
#define DIMG_ATTR_HIDDEN 0x02
#define DIMG_ATTR_SYSTEM 0x04
#define DIMG_ATTR_ARCH   0x20
#define DIMG_ATTR_COMPRESSED 0x800
#define DIMG_ATTR_ENCRYPTED  0x4000

/* 255 символов UTF-16 -> до 765 байт UTF-8 + NUL */
#define DIMG_NAME_MAX 768

typedef struct {
    char name[DIMG_NAME_MAX];  /* UTF-8 */
    int is_dir;
    uint64_t size;
    time_t mtime;    /* 0 = неизвестно */
    uint32_t attrs;
} dimg_entry;

typedef struct dimg_fs dimg_fs;

typedef struct {
    const char *name;  /* "fat", "ntfs", "iso9660" */
    int (*probe)(bdev_t *d);
    dimg_err (*open)(bdev_t *d, dimg_fs **out);
    /* opts: "fat_type=12|16|32", "floppy=1.44M", "cluster=4096" через запятую; может быть NULL */
    dimg_err (*format)(bdev_t *d, const char *label, const char *opts, dimg_fs **out);
} dimg_fs_driver;

struct dimg_fs_ops {
    /* info: человекочитаемые строки "key: value\n" */
    dimg_err (*info)(dimg_fs *fs, char *buf, size_t buflen);
    dimg_err (*listdir)(dimg_fs *fs, const char *path, dimg_entry **entries, size_t *count);
    dimg_err (*stat)(dimg_fs *fs, const char *path, dimg_entry *out);
    dimg_err (*read_file)(dimg_fs *fs, const char *path, uint8_t **data, size_t *len);
    dimg_err (*write_file)(dimg_fs *fs, const char *path, const uint8_t *data, size_t len, time_t mtime);
    dimg_err (*mkdir)(dimg_fs *fs, const char *path);
    dimg_err (*remove)(dimg_fs *fs, const char *path);
    dimg_err (*close)(dimg_fs *fs);
    dimg_err (*set_mtime)(dimg_fs *fs, const char *path, time_t mtime);
};

struct dimg_fs {
    const struct dimg_fs_ops *ops;
    const dimg_fs_driver *driver;
    bdev_t *dev;
    void *priv;
};

extern const dimg_fs_driver dimg_fat_driver;
extern const dimg_fs_driver dimg_ntfs_driver;
extern const dimg_fs_driver dimg_iso_driver;

const dimg_fs_driver *dimg_probe_fs(bdev_t *d);

/* ------------------------------------------------------------ util (src/util.c) */

size_t dimg_split_path(const char *path, char ***parts);
void dimg_free_parts(char **parts);
/* UTF-8 <-> UTF-16LE */
size_t dimg_utf8_to_utf16le(const char *src, uint16_t *dst, size_t dstcap);
size_t dimg_utf16le_to_utf8(const uint16_t *src, size_t srclen, char *dst, size_t dstcap);
int dimg_strcasecmp_utf8(const char *a, const char *b);

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }
static inline uint16_t rdbe16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t rdbe32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t rdbe64(const uint8_t *p) { return (uint64_t)rdbe32(p) << 32 | rdbe32(p + 4); }
static inline void wrbe16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wrbe32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }
static inline void wrbe64(uint8_t *p, uint64_t v) { wrbe32(p, (uint32_t)(v >> 32)); wrbe32(p + 4, (uint32_t)v); }

#endif
