#ifndef NTFS_PRIV_H
#define NTFS_PRIV_H

#include "diskimg.h"

#define AT_STANDARD_INFORMATION 0x10u
#define AT_ATTRIBUTE_LIST 0x20u
#define AT_FILE_NAME 0x30u
#define AT_SECURITY_DESCRIPTOR 0x50u
#define AT_VOLUME_NAME 0x60u
#define AT_VOLUME_INFORMATION 0x70u
#define AT_DATA 0x80u
#define AT_INDEX_ROOT 0x90u
#define AT_INDEX_ALLOCATION 0xA0u
#define AT_BITMAP 0xB0u
#define AT_END 0xFFFFFFFFu

#define MFT_IN_USE 0x0001u
#define MFT_DIRECTORY 0x0002u

#define NTFS_EPOCH 11644473600LL /* seconds between 1601-01-01 and 1970-01-01 */

/* data run: lcn < 0 = sparse */
typedef struct { int64_t vcn, lcn, len; } nrun;
typedef struct { nrun *v; size_t n, cap; } runvec;

/* MFT attribute. raw keeps the on-disk bytes until the attribute is changed (touch). */
typedef struct {
    uint32_t type;
    uint16_t name[255];
    uint8_t nlen;
    uint16_t flags, instance;
    int nonres;
    uint8_t *value;
    size_t vlen;
    uint8_t res_flags;
    int64_t lowest_vcn, highest_vcn;
    runvec runs;
    uint16_t comp_unit;
    uint64_t alloc_size, data_size, init_size, comp_size;
    uint8_t *raw;
    size_t rawlen;
} nattr;

/* MFT record (fixups removed) */
typedef struct {
    uint64_t num;
    int valid;
    uint16_t usn;
    uint64_t lsn;
    uint16_t seq, links, flags;
    uint64_t base_ref;
    uint16_t next_inst;
    nattr **a;
    size_t na, cap;
} nrec;

nattr *ntfs_attr_new(uint32_t type, const char *ascii_name, int nonres);
void ntfs_attr_free(nattr *a);
void ntfs_attr_touch(nattr *a);
dimg_err ntfs_attr_set_value(nattr *a, const void *v, size_t n);
dimg_err ntfs_runs_push(runvec *rv, int64_t vcn, int64_t lcn, int64_t len);

nrec *ntfs_rec_new(uint64_t num);
void ntfs_rec_free(nrec *r);
/* Appends a (ownership moves to r) and assigns the next instance number. On ENOMEM a is freed. */
dimg_err ntfs_rec_add(nrec *r, nattr *a);
/* Serialize into buf[rs] (sorts attributes like Python). DIMG_ENOSPC if it does not fit. */
dimg_err ntfs_rec_build(nrec *r, uint32_t rs, uint8_t *buf);
/* Apply update sequence (fixups) before writing. */
void ntfs_protect(uint8_t *buf);
/* $UpCase table (65536 entries) compatible with mkntfs. */
void ntfs_build_upcase(uint16_t *tab);
/* Index END entry; sub < 0 = no subnode. Returns length (16 or 24); out must hold 24 bytes. */
size_t ntfs_mk_end(uint8_t *out, int64_t sub);

typedef struct {
    uint32_t cs, rs, ibs;
    uint64_t serial;
    int have_serial;
    uint32_t hidden;
    int have_hidden;
} ntfs_fmt;

/* Writes boot sector, system files and the MFT (ntfs_format.c). Directory indexes are built afterwards by ntfs.c. */
dimg_err ntfs_write_layout(bdev_t *dev, const char *label, const ntfs_fmt *p, uint64_t now_nt);

#endif
