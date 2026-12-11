#include <stdio.h>
#include <string.h>
#include "config.h"
#include "disk.h"
#include "entropy.h"
#include "sha256.h"
#include "ui.h"

static unsigned char cfg[SECTOR], h[32];
static char p1[PW_MAX + 1], p2[PW_MAX + 1];

static void pw_hash(const unsigned char *salt, const char *pw, int len,
                    unsigned char out[32])
{
    sha256_ctx c;

    sha256_init(&c);
    sha256_update(&c, salt, 16);
    sha256_update(&c, pw, len);
    sha256_final(&c, out);
}

static int done(int rc, const char *msg)
{
    memset(p1, 0, sizeof(p1));
    memset(p2, 0, sizeof(p2));
    memset(h, 0, sizeof(h));
    memset(cfg, 0, sizeof(cfg));
    printf(rc ? "CHPASS: %s\n" : "%s\n", msg);
    return rc;
}

int main(void)
{
    int n1, n2;

    ent_init();
    ui_on_key = ent_event;
    if (!disk_has_ext(DRIVE) || disk_read(DRIVE, LBA_CFG, cfg) || !cfg_valid(cfg))
        return done(1, "the ZPD boot manager is not installed (run BOOTINST).");

    n1 = ui_password("Old password: ", p1);
    pw_hash(cfg + CFG_SALT, p1, n1, h);
    if (memcmp(h, cfg + CFG_HASH, 32) != 0)
        return done(1, "wrong password, nothing was changed.");

    n1 = ui_password("New password (1..32 characters): ", p1);
    n2 = ui_password("Repeat new password: ", p2);
    if (n1 != n2 || memcmp(p1, p2, n1) != 0)
        return done(1, "the passwords do not match, nothing was changed.");

    ent_bytes(cfg + CFG_SALT, 16);
    pw_hash(cfg + CFG_SALT, p1, n1, cfg + CFG_HASH);
    cfg[CFG_FLAGS] |= 1;
    if (disk_write_verify(DRIVE, LBA_CFG, cfg))
        return done(1, "writing LBA 1 failed.");
    return done(0, "Password changed.");
}
