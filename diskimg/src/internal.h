/* Внутренние объявления */
#ifndef DISKIMG_INTERNAL_H
#define DISKIMG_INTERNAL_H

#include "diskimg.h"

/* VHD: описание устройства одной строкой; 0 если bdev не VHD. */
int dimg_vhd_describe(bdev_t *d, char *buf, size_t len);
/* MBR: имя типа раздела или NULL. */
const char *dimg_mbr_type_name(uint8_t type);

extern int dimg_verbose;

/* stubs.c */
int dimg_driver_is_stub(const dimg_fs_driver *d);

/* pread/pwrite с повтором (bdev.c) */
dimg_err dimg_pread_full(int fd, uint64_t off, void *buf, size_t len);
dimg_err dimg_pwrite_full(int fd, uint64_t off, const void *buf, size_t len);

#endif
