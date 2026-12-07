#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local char g_msg[512];

dimg_err dimg_fail(dimg_err code, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_msg, sizeof g_msg, fmt, ap);
    va_end(ap);
    return code;
}

const char *dimg_errmsg(void) { return g_msg[0] ? g_msg : "unknown error"; }

const char *dimg_strerror(dimg_err code) {
    switch (code) {
    case DIMG_OK: return "ok";
    case DIMG_ENOTFOUND: return "not found";
    case DIMG_EEXIST: return "already exists";
    case DIMG_ENOSPC: return "no space left";
    case DIMG_ECORRUPT: return "corrupt image";
    case DIMG_EUNSUPP: return "unsupported";
    case DIMG_EIO: return "I/O error";
    case DIMG_EINVAL: return "invalid argument";
    case DIMG_ENOMEM: return "out of memory";
    case DIMG_EROFS: return "read-only";
    case DIMG_ENOTEMPTY: return "directory not empty";
    }
    return "error";
}

/* ---------------------------------------------------------------- пути */

size_t dimg_split_path(const char *path, char ***parts) {
    size_t len = strlen(path), n = 0;
    char **arr = malloc((len / 2 + 2) * sizeof(char *) + len + 1);
    if (!arr) { *parts = NULL; return 0; }
    char *buf = (char *)(arr + (len / 2 + 2));
    memcpy(buf, path, len + 1);
    char *p = buf;
    while (*p) {
        while (*p == '/' || *p == '\\') *p++ = 0;
        if (!*p) break;
        arr[n++] = p;
        while (*p && *p != '/' && *p != '\\') p++;
    }
    arr[n] = NULL;
    *parts = arr;
    return n;
}

void dimg_free_parts(char **parts) { free(parts); }

/* ---------------------------------------------------------------- UTF */

static int dec8(const unsigned char *s, uint32_t *cp) {
    unsigned c = s[0];
    if (c < 0x80) { *cp = c; return 1; }
    if (c >= 0xC2 && c < 0xE0 && (s[1] & 0xC0) == 0x80) {
        *cp = (c & 0x1F) << 6 | (s[1] & 0x3F);
        return 2;
    }
    if (c >= 0xE0 && c < 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        uint32_t v = (c & 0x0F) << 12 | (s[1] & 0x3F) << 6 | (s[2] & 0x3F);
        if (v >= 0x800 && !(v >= 0xD800 && v < 0xE000)) { *cp = v; return 3; }
    }
    if (c >= 0xF0 && c < 0xF5 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        uint32_t v = (c & 0x07) << 18 | (s[1] & 0x3F) << 12 | (s[2] & 0x3F) << 6 | (s[3] & 0x3F);
        if (v >= 0x10000 && v <= 0x10FFFF) { *cp = v; return 4; }
    }
    *cp = 0xFFFD;
    return 1;
}

/* Возвращает число записанных uint16 (без NUL) */
size_t dimg_utf8_to_utf16le(const char *src, uint16_t *dst, size_t dstcap) {
    size_t n = 0;
    const unsigned char *s = (const unsigned char *)src;
    while (*s) {
        uint32_t cp;
        s += dec8(s, &cp);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            if (dst) {
                if (n + 2 > dstcap) break;
                dst[n] = (uint16_t)(0xD800 | (cp >> 10));
                dst[n + 1] = (uint16_t)(0xDC00 | (cp & 0x3FF));
            }
            n += 2;
        } else {
            if (dst && n + 1 > dstcap) break;
            if (dst) dst[n] = (uint16_t)cp;
            n++;
        }
    }
    return n;
}

/* srclen — в единицах uint16 возвращает длину в байтах */
size_t dimg_utf16le_to_utf8(const uint16_t *src, size_t srclen, char *dst, size_t dstcap) {
    size_t n = 0;
    for (size_t i = 0; i < srclen; i++) {
        uint32_t cp = src[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < srclen && src[i + 1] >= 0xDC00 && src[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (src[i + 1] - 0xDC00);
            i++;
        } else if (cp >= 0xD800 && cp < 0xE000) {
            cp = 0xFFFD;
        }
        unsigned char tmp[4];
        size_t l;
        if (cp < 0x80) { tmp[0] = (unsigned char)cp; l = 1; }
        else if (cp < 0x800) { tmp[0] = (unsigned char)(0xC0 | cp >> 6); tmp[1] = (unsigned char)(0x80 | (cp & 0x3F)); l = 2; }
        else if (cp < 0x10000) {
            tmp[0] = (unsigned char)(0xE0 | cp >> 12); tmp[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[2] = (unsigned char)(0x80 | (cp & 0x3F)); l = 3;
        } else {
            tmp[0] = (unsigned char)(0xF0 | cp >> 18); tmp[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
            tmp[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F)); tmp[3] = (unsigned char)(0x80 | (cp & 0x3F)); l = 4;
        }
        if (dst) {
            if (n + l + 1 > dstcap) break;
            memcpy(dst + n, tmp, l);
        }
        n += l;
    }
    if (dst && n < dstcap) dst[n] = 0;
    return n;
}

static uint32_t fold(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c >= 0x100 && c <= 0x137) return c | 1;
    if (c >= 0x139 && c <= 0x148) return (c & 1) ? c + 1 : c;
    if (c >= 0x14A && c <= 0x177) return c | 1;
    if (c >= 0x391 && c <= 0x3A9) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}

int dimg_strcasecmp_utf8(const char *a, const char *b) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    while (*x && *y) {
        uint32_t ca, cb;
        x += dec8(x, &ca);
        y += dec8(y, &cb);
        ca = fold(ca);
        cb = fold(cb);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return (*x ? 1 : 0) - (*y ? 1 : 0);
}
int dimg_verbose;
