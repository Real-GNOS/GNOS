/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kstring.c — freestanding string/memory primitives. (GPLv2)
 */
#include <gnos/kstring.h>
#include <gnos/heap.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t       *d = dst;
    const uint8_t *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t       *d = dst;
    const uint8_t *s = src;
    if (d == s || n == 0)
        return dst;
    if (d < s) {
        while (n--)
            *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;
    while (n--)
        *d++ = (uint8_t)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    for (; n; n--, x++, y++)
        if (*x != *y)
            return (int)*x - (int)*y;
    return 0;
}

size_t strlen(const char *s)
{
    const char *p = s;
    while (*p)
        p++;
    return (size_t)(p - s);
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b)
            return (int)(uint8_t)*a - (int)(uint8_t)*b;
        if (!*a)
            return 0;
    }
    return 0;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++)
        dst[i] = src[i];
    for (; i < n; i++)
        dst[i] = 0;
    return dst;
}

/* The first occurrence of `c` in `s`, or NULL.  FatFs takes or leaves a
 * path separator with this, and the kernel had never needed to look for a
 * single character inside a string before. */
char *strchr(const char *s, int c)
{
    if (!s)
        return NULL;
    char ch = (char)c;
    for (; *s; s++)
        if (*s == ch)
            return (char *)s;
    return ch == 0 ? (char *)s : NULL;
}

/* Append `src` to the end of `dst`; `dst` must have room.  FatFs and the
 * ACPICA core both build path names this way. */
char *strcat(char *dst, const char *src)
{
    char *d = dst;
    while (*d)
        d++;
    while ((*d++ = *src++))
        ;
    return dst;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++))
        ;
    return dst;
}

/* Append at most n characters plus a terminator. */
char *strncat(char *dst, const char *src, size_t n)
{
    char *d = dst;
    while (*d)
        d++;
    while (n-- && *src)
        *d++ = *src++;
    *d = 0;
    return dst;
}

int streq(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}

char *kstrdup(const char *s)
{
    if (!s)
        return 0;
    size_t n = strlen(s) + 1;
    char  *p = kmalloc(n);
    if (!p)
        return 0;
    memcpy(p, s, n);
    return p;
}
