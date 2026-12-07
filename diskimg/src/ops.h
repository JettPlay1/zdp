/* Операции верхнего уровня */
#ifndef DISKIMG_OPS_H
#define DISKIMG_OPS_H

#include "internal.h"

/* part: номер раздела или -1 (автовыбор). */
dimg_err op_info(const char *image, int part);
dimg_err op_ls(const char *image, int part, const char *path, int longfmt, int recursive);
dimg_err op_cat(const char *image, int part, const char *path);
dimg_err op_extract(const char *image, int part, char **paths, int npaths, const char *outdir);
dimg_err op_add(const char *image, int part, char **srcs, int nsrc, const char *dest);
dimg_err op_rm(const char *image, int part, char **paths, int npaths, int recursive);
dimg_err op_mkdir(const char *image, int part, const char *path, int parents);

typedef struct {
    const char *fs;        /* fat12|fat16|fat32|ntfs|iso9660 */
    const char *size;      /* может быть NULL */
    const char *container; /* raw|vhd-fixed|vhd-dynamic, NULL = raw */
    const char *label;
    const char *from;
} create_opts;

dimg_err op_create(const char *image, const create_opts *o, int *usage);

#endif
