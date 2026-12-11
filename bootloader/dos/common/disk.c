#include <dos.h>
#include <string.h>
#include "disk.h"

static unsigned char verify_buf[SECTOR];

int disk_has_ext(unsigned char drive)
{
    union REGS r;

    memset(&r, 0, sizeof(r));
    r.h.ah = 0x41;
    r.x.bx = 0x55AA;
    r.h.dl = drive;
    int86(0x13, &r, &r);
    return !r.x.cflag && r.x.bx == 0xAA55 && (r.x.cx & 1);
}
static int xfer(unsigned char fn, unsigned char drive, unsigned long lba, void *buf)
{
    static unsigned char dap[16];      /* in DS, addressed as DS:SI */
    void __far *fbuf = buf;
    union REGS r;
    struct SREGS s;

    memset(dap, 0, sizeof(dap));
    dap[0] = 16;
    dap[2] = 1;
    *(unsigned *)(dap + 4) = FP_OFF(fbuf);
    *(unsigned *)(dap + 6) = FP_SEG(fbuf);
    *(unsigned long *)(dap + 8) = lba;

    segread(&s);
    memset(&r, 0, sizeof(r));
    r.h.ah = fn;
    r.h.dl = drive;
    r.x.si = (unsigned)dap;
    int86x(0x13, &r, &r, &s);
    if (!r.x.cflag)
        return 0;
    return r.h.ah ? r.h.ah : 0x100;
}

int disk_read(unsigned char drive, unsigned long lba, void *buf)
{
    return xfer(0x42, drive, lba, buf);
}

int disk_write_verify(unsigned char drive, unsigned long lba, const void *buf)
{
    int e = xfer(0x43, drive, lba, (void *)buf);

    if (!e)
        e = disk_read(drive, lba, verify_buf);
    if (!e && memcmp(verify_buf, buf, SECTOR) != 0)
        e = DISK_EVERIFY;
    return e;
}
