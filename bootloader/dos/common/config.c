#include <string.h>
#include "config.h"

int has_sig(const unsigned char *sec)
{
    return sec[510] == 0x55 && sec[511] == 0xAA;
}

int cfg_valid(const unsigned char *cfg)
{
    return memcmp(cfg, "ZPDB", 4) == 0 && has_sig(cfg);
}
