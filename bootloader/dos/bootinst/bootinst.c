#include <stdio.h>
#include <string.h>
#include "config.h"
#include "disk.h"
#include "ui.h"
#include "stage1.h"
#include "stage2.h"

static unsigned char mbr[SECTOR], sec[SECTOR];

static const unsigned char default_salt_hash[48] = {
    'Z', 'P', 'D', '-', 'd', 'e', 'f', 'a', 'u', 'l', 't', '-', 's', 'a', 'l', 't',
    0x3c, 0x86, 0xeb, 0xdc, 0xbf, 0x30, 0x17, 0x47, 0xb6, 0xa2, 0xed, 0xfb, 0xe1, 0xc8, 0x25, 0x2a,
    0x66, 0x6b, 0x95, 0xb1, 0x62, 0x6a, 0xd3, 0x24, 0x05, 0xd2, 0xef, 0x10, 0x0f, 0x8b, 0x4f, 0xbe
};

static void cfg_default(unsigned char *cfg)
{
    memset(cfg, 0, SECTOR);
    memcpy(cfg, "ZPDB", 4);
    cfg[4] = 1;
    cfg[CFG_FLAGS] = 1;
    cfg[6] = 60;
    memcpy(cfg + CFG_SALT, default_salt_hash, 48);
    cfg[152] = 3;
    cfg[153] = 3;
    cfg[155] = 10;
    cfg[156] = 30;
    cfg[510] = 0x55;
    cfg[511] = 0xAA;
}

static int fail(const char *msg)
{
    printf("BOOTINST: %s\n", msg);
    return 1;
}

static int write_lba(unsigned long lba, const unsigned char *buf)
{
    int e = disk_write_verify(DRIVE, lba, buf);

    if (e)
        printf("BOOTINST: writing LBA %lu failed (error %03Xh).\n", lba, e);
    return e;
}

static unsigned long get32(const unsigned char *p)
{
    return p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

int main(void)
{
    unsigned long start, lba, off;
    int i;

    puts("Boot manager installing...\n");
    puts("Checking extensions...");
    if (!disk_has_ext(DRIVE))
        return fail("no hard disk, or the BIOS has no INT 13h extensions (LBA).");
    puts("Done\nChecking MBR...");
    if (disk_read(DRIVE, 0, mbr))
        return fail("cannot read the MBR.");
    puts("Done\nChecking signature...");
    if (!has_sig(mbr))
        return fail("LBA 0 has no 0x55AA signature: not an MBR disk. Nothing was written.");
    puts("Done");

    for (i = 0; i < 4; i++) {
        const unsigned char *e = mbr + CODE_SIZE + 16 * i;
        start = get32(e + 8);
        if (e[4] != 0 && start < MIN_PART_LBA) {
            printf("BOOTINST: partition %d starts at LBA %lu (< %d): no room for the boot\n"
                   "Nothing was written.\n", i + 1, start, MIN_PART_LBA);
            return 1;
        }
    }
    for (lba = LBA_CFG; lba <= LBA_BACKUP; lba++) {
        if (disk_read(DRIVE, lba, sec))
            return fail("cannot read LBA 1 to 34.");
        for (i = 0; i < SECTOR; i++)
            if (sec[i]) {
                printf("BOOTINST: LBA 1 to 34 are not empty (first non-zero sector: LBA %lu):\n"
                       "the boot manager or another loader is already there. Nothing was written.\n",
                       lba);
                return 1;
            }
    }

    puts("\nThe boot manager will be installed on the first hard disk.\n"
         "The password \"admin\" are default for bootloader.\n");
    if (!ui_yes_no("\nInstall? (Y/N) "))
        return fail("cancelled, nothing was written.");

    if (write_lba(LBA_BACKUP, mbr))
        return fail("the MBR was not changed.");

    for (lba = 0; lba < STAGE2_SECTORS; lba++) {
        off = lba * SECTOR;
        memset(sec, 0, SECTOR);
        if (off < stage2_bin_len)
            memcpy(sec, stage2_bin + off,
                   stage2_bin_len - off > SECTOR ? SECTOR : (unsigned)(stage2_bin_len - off));
        if (write_lba(LBA_STAGE2 + lba, sec))
            return fail("the MBR was not changed.");
    }
    cfg_default(sec);
    if (write_lba(LBA_CFG, sec))
        return fail("the MBR was not changed.");
    memcpy(mbr, stage1_bin, CODE_SIZE);
    if (write_lba(0, mbr))
        return fail("writing the MBR failed.");
    puts("Installed. Restart the computer to start the boot manager.");
    return 0;
}
