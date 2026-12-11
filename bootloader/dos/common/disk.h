#ifndef DISK_H
#define DISK_H

#define SECTOR 512
#define DISK_EVERIFY 0x200

int disk_has_ext(unsigned char drive);

int disk_read(unsigned char drive, unsigned long lba, void *buf);

int disk_write_verify(unsigned char drive, unsigned long lba, const void *buf);

#endif
