/*
 * Debug aid: log the caller chain as module+offset (e.g. dxgkrnl.sys+0x1234),
 * so a DDI call sequence can be matched against the caller's public symbols.
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"
#include <aux_klib.h>

/* exported by ntoskrnl since XP; declared in user-mode headers only */
NTSYSAPI USHORT NTAPI RtlCaptureStackBackTrace(ULONG FramesToSkip, ULONG FramesToCapture,
                                               PVOID *BackTrace, PULONG BackTraceHash);

void svk_log_backtrace(const char *what)
{
    PVOID frames[12];
    USHORT n, i, m;
    ULONG size = 0;
    PAUX_MODULE_EXTENDED_INFO mods = NULL;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    n = RtlCaptureStackBackTrace(1, ARRAYSIZE(frames), frames, NULL);
    if (NT_SUCCESS(AuxKlibInitialize()) &&
        NT_SUCCESS(AuxKlibQueryModuleInformation(&size, sizeof(AUX_MODULE_EXTENDED_INFO), NULL)) && size) {
        mods = ExAllocatePoolWithTag(PagedPool, size, SVK_POOL_TAG);
        if (mods && !NT_SUCCESS(AuxKlibQueryModuleInformation(&size, sizeof(AUX_MODULE_EXTENDED_INFO), mods))) {
            ExFreePoolWithTag(mods, SVK_POOL_TAG);
            mods = NULL;
        }
    }
    for (i = 0; i < n; i++) {
        const char *name = "?";
        ULONG_PTR off = (ULONG_PTR)frames[i];
        if (mods) {
            for (m = 0; m < size / sizeof(AUX_MODULE_EXTENDED_INFO); m++) {
                ULONG_PTR base = (ULONG_PTR)mods[m].BasicInfo.ImageBase;
                if (off >= base && off < base + mods[m].ImageSize) {
                    name = (const char *)mods[m].FullPathName + mods[m].FileNameOffset;
                    off -= base;
                    break;
                }
            }
        }
        SVK_LOG("  %s #%u %s+0x%llx\n", what, i, name, (ULONGLONG)off);
    }
    if (mods)
        ExFreePoolWithTag(mods, SVK_POOL_TAG);
}
