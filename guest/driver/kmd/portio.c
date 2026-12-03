/*
 * x86 port I/O for clang-cl. The WDK's READ_PORT_* / WRITE_PORT_* macros
 * expand to the MSVC intrinsics __inbyte/__outdword/...; clang declares but
 * does not implement them, so they are provided here with inline assembly.
 * SPDX-License-Identifier: MIT
 */
#include <ntddk.h>

unsigned char __inbyte(unsigned short port)
{
    unsigned char v;
    __asm__ __volatile__("inb %w1, %b0" : "=a"(v) : "Nd"(port));
    return v;
}

unsigned short __inword(unsigned short port)
{
    unsigned short v;
    __asm__ __volatile__("inw %w1, %w0" : "=a"(v) : "Nd"(port));
    return v;
}

unsigned long __indword(unsigned short port)
{
    unsigned long v;
    __asm__ __volatile__("inl %w1, %k0" : "=a"(v) : "Nd"(port));
    return v;
}

void __outbyte(unsigned short port, unsigned char v)
{
    __asm__ __volatile__("outb %b0, %w1" : : "a"(v), "Nd"(port));
}

void __outword(unsigned short port, unsigned short v)
{
    __asm__ __volatile__("outw %w0, %w1" : : "a"(v), "Nd"(port));
}

void __outdword(unsigned short port, unsigned long v)
{
    __asm__ __volatile__("outl %k0, %w1" : : "a"(v), "Nd"(port));
}
