#ifndef CONFIG_H
#define CONFIG_H

#define DRIVE           0x80
#define LBA_CFG         1
#define LBA_STAGE2      2
#define STAGE2_SECTORS  32
#define LBA_BACKUP      34
#define MIN_PART_LBA    35
#define CODE_SIZE       446

#define CFG_FLAGS       5
#define CFG_SALT        8
#define CFG_HASH        24

int has_sig(const unsigned char *sec);
int cfg_valid(const unsigned char *cfg);

#endif
