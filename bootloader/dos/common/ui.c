/* Console input through getch(). */
#include <conio.h>
#include <stdio.h>
#include "ui.h"

#define K_ENTER 0x0D
#define K_BS    0x08

void (*ui_on_key)(unsigned key);

/* next key; extended keys (0 or 0xE0 prefix, e.g. arrows) come back as
   0x100 + scan, so their second byte is not taken as a character */
static unsigned key(void)
{
    unsigned k;

    fflush(stdout);
    k = getch();
    if (k == 0 || k == 0xE0)
        k = 0x100 + getch();
    if (ui_on_key)
        ui_on_key(k);
    return k;
}

int ui_password(const char *prompt, char *buf)
{
    int n = 0;
    unsigned k;

    fputs(prompt, stdout);
    for (;;) {
        k = key();
        if (k == K_ENTER && n > 0) {
            buf[n] = 0;
            putchar('\n');
            return n;
        }
        if (k == K_BS && n > 0) {
            buf[--n] = 0;
            fputs("\b \b", stdout);
        } else if (k >= 0x20 && k <= 0x7E && n < PW_MAX) {
            buf[n++] = (char)k;
            putchar('*');
        }
    }
}

int ui_yes_no(const char *prompt)
{
    unsigned k;

    fputs(prompt, stdout);
    do
        k = key();
    while (k != 'y' && k != 'Y' && k != 'n' && k != 'N');
    printf("%c\n", k == 'y' || k == 'Y' ? 'Y' : 'N');
    return k == 'y' || k == 'Y';
}
