/*
 * x86 port I/O and CR8 access for clang-cl. The WDK's READ_PORT_* / WRITE_PORT_* macros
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

/* CR8 = task priority register = IRQL on x64 (used by KeRaiseIrql/KeLowerIrql). */
unsigned __int64 __readcr8(void)
{
    unsigned __int64 v;
    __asm__ __volatile__("mov %%cr8, %0" : "=r"(v));
    return v;
}

void __writecr8(unsigned __int64 v)
{
    __asm__ __volatile__("mov %0, %%cr8" : : "r"(v) : "memory");
}

/* write a whole buffer to the debug port with one string instruction */
void svk_debugcon_write(const char *p, size_t n)
{
    __asm__ __volatile__("rep outsb" : "+S"(p), "+c"(n) : "d"((unsigned short)0x402) : "memory");
}
