#ifndef ENTROPY_H
#define ENTROPY_H

void ent_init(void);
void ent_event(unsigned key);
void ent_bytes(unsigned char *out, unsigned n);

#endif
