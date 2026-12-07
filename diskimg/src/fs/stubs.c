#include "internal.h"

static int stub_probe(bdev_t *d) { (void)d; return 0; }
static dimg_err stub_open(bdev_t *d, dimg_fs **out) {
    (void)d; (void)out;
    return dimg_fail(DIMG_EUNSUPP, "file system driver is not available");
}
static dimg_err stub_format(bdev_t *d, const char *label, const char *opts, dimg_fs **out) {
    (void)d; (void)label; (void)opts; (void)out;
    return dimg_fail(DIMG_EUNSUPP, "file system driver is not available");
}

__attribute__((weak)) const dimg_fs_driver dimg_fat_driver = {"fat", stub_probe, stub_open, stub_format};
__attribute__((weak)) const dimg_fs_driver dimg_ntfs_driver = {"ntfs", stub_probe, stub_open, stub_format};
__attribute__((weak)) const dimg_fs_driver dimg_iso_driver = {"iso9660", stub_probe, stub_open, stub_format};

__attribute__((weak)) const dimg_fs_driver *dimg_probe_fs(bdev_t *d) {
    const dimg_fs_driver *order[3] = {&dimg_iso_driver, &dimg_ntfs_driver, &dimg_fat_driver};
    for (int i = 0; i < 3; i++)
        if (order[i]->probe(d)) return order[i];
    return NULL;
}

int dimg_driver_is_stub(const dimg_fs_driver *d) { return d->open == stub_open; }
