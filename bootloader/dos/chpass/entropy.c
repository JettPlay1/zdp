#include <conio.h>
#include <dos.h>
#include <string.h>
#include "entropy.h"
#include "sha256.h"

static sha256_ctx pool;
static unsigned events;

static void mix_clocks(void)
{
    union REGS r;
    unsigned pit;

    _disable();
    outp(0x43, 0x00);
    pit = inp(0x40);
    pit |= inp(0x40) << 8;
    _enable();
    sha256_update(&pool, &pit, sizeof(pit));
    r.h.ah = 0x00;
    int86(0x1A, &r, &r);
    sha256_update(&pool, &r.x.cx, 2);
    sha256_update(&pool, &r.x.dx, 2);
}

void ent_init(void)
{
    union REGS r;

    sha256_init(&pool);
    mix_clocks();
    r.h.ah = 0x02;
    int86(0x1A, &r, &r);
    sha256_update(&pool, &r, sizeof(r));
    r.h.ah = 0x04;
    int86(0x1A, &r, &r);
    sha256_update(&pool, &r, sizeof(r));
}

void ent_event(unsigned key)
{
    events++;
    sha256_update(&pool, &key, sizeof(key));
    sha256_update(&pool, &events, sizeof(events));
    mix_clocks();
}

void ent_bytes(unsigned char *out, unsigned n)
{
    unsigned char d[32];

    mix_clocks();
    sha256_final(&pool, d);
    memcpy(out, d, n > 32 ? 32 : n);
    memset(d, 0, sizeof(d));
}
