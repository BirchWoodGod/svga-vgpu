/*
 * The few C runtime pieces the compiler may emit calls to; the UMD links no
 * CRT. SPDX-License-Identifier: MIT
 */
#include <stddef.h>

#pragma function(memset, memcpy)
void *memset(void *d, int c, size_t n)
{
    unsigned char *p = d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *p = d;
    const unsigned char *q = s;
    while (n--)
        *p++ = *q++;
    return d;
}

int _fltused = 0;
