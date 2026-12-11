#ifndef UI_H
#define UI_H

#define PW_MAX 32

int ui_password(const char *prompt, char *buf);

extern void (*ui_on_key)(unsigned key);

int ui_yes_no(const char *prompt);

#endif
