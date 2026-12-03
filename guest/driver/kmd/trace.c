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
        SVK_LOG("  %s #%u %s+0x%llx (%p)\n", what, i, name, (ULONGLONG)off, frames[i]);
    }
    if (mods)
        ExFreePoolWithTag(mods, SVK_POOL_TAG);
}

/*
 * Debug aid: ask ACPI for the adapter's child devices the way the display
 * kernel does at start (IOCTL_ACPI_ENUM_CHILDREN down our PDO's stack) and
 * log the answer: status, size, names.
 */
#include <acpiioct.h>

void svk_log_acpi_children(PDEVICE_OBJECT pdo, ULONG flags)
{
    ACPI_ENUM_CHILDREN_INPUT_BUFFER in;
    UCHAR outbuf[512];
    ACPI_ENUM_CHILDREN_OUTPUT_BUFFER *out = (ACPI_ENUM_CHILDREN_OUTPUT_BUFFER *)outbuf;
    ULONG sizes[2] = { sizeof(ACPI_ENUM_CHILDREN_OUTPUT_BUFFER), sizeof(outbuf) };
    ULONG k;

    for (k = 0; k < 2; k++) {
        PDEVICE_OBJECT top = IoGetAttachedDeviceReference(pdo);
        KEVENT ev;
        IO_STATUS_BLOCK iosb;
        PIRP irp;
        NTSTATUS st;

        RtlZeroMemory(&in, sizeof(in));
        RtlZeroMemory(outbuf, sizeof(outbuf));
        in.Signature = ACPI_ENUM_CHILDREN_INPUT_BUFFER_SIGNATURE;
        in.Flags = flags;
        KeInitializeEvent(&ev, NotificationEvent, FALSE);
        irp = IoBuildDeviceIoControlRequest(IOCTL_ACPI_ENUM_CHILDREN, top, &in, sizeof(in),
                                            out, sizes[k], FALSE, &ev, &iosb);
        if (irp == NULL) {
            ObDereferenceObject(top);
            return;
        }
        st = IoCallDriver(top, irp);
        if (st == STATUS_PENDING) {
            KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
            st = iosb.Status;
        }
        ObDereferenceObject(top);
        SVK_LOG("acpi enum children flags %u outsize %u: status 0x%x info %llu sig 0x%x n %u\n", flags,
                sizes[k], st, (ULONGLONG)iosb.Information, out->Signature, out->NumberOfChildren);
        if (NT_SUCCESS(st)) {
            PACPI_ENUM_CHILD c = &out->Children[0];
            ULONG i;
            for (i = 0; i < out->NumberOfChildren && (PUCHAR)c < outbuf + sizeof(outbuf) - 8; i++) {
                SVK_LOG("  child %u flags 0x%x name %s\n", i, c->Flags, c->Name);
                c = ACPI_ENUM_CHILD_NEXT(c);
            }
        }
    }
}
