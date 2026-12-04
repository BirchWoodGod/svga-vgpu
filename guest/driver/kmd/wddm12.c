/*
 * WDDM 1.2 (DXGKDDI_INTERFACE_VERSION_WIN8) entry points, used on Windows 8
 * and later only; Windows 7 gets the WDDM 1.1 interface (driver.c).
 *
 * From Microsoft's public "WDDM 1.2 features" pages: a full graphics driver
 * that reports the Windows 8 interface must implement the mandatory features
 * (dxgkrnl falls back to the Basic Display Driver otherwise):
 *  - PnP start/stop and seamless transitions: DxgkDdiStopDeviceAndRelease-
 *    PostDisplayOwnership, DxgkDdiSystemDisplayEnable/Write (SupportNonVGA);
 *  - TDR per engine: DxgkDdiQueryDependentEngineGroup, QueryEngineStatus,
 *    ResetEngine (SupportPerEngineTDR);
 *  - GPU preemption caps (we preempt at DMA buffer boundaries);
 *  - optimized rotation (SupportSmoothRotation; we only have identity);
 *  - container id: DxgkDdiGetChildContainerId.
 *
 * Hand-over to the next owner of the display (Basic Display Driver, the
 * bugcheck screen): the device goes back to its legacy SVGA framebuffer
 * (ENABLE without CONFIG_DONE: vmvga then scans VRAM at FB_OFFSET directly,
 * no FIFO or screen object needed), in the current mode at 32 bpp.
 *
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"

/* Legacy framebuffer in the current mode; returns the pitch, 0 on failure. */
static ULONG svk_legacy_fb(SVK_ADAPTER *a, ULONG *w, ULONG *h, ULONG *fbOffset)
{
    ULONG pitch;
    *w = a->CurWidth ? a->CurWidth : 1024;
    *h = a->CurHeight ? a->CurHeight : 768;
    if (a->IoBase == 0)
        return 0;
    /*
     * Registers only: this can run at any IRQL (bugcheck). CONFIG_DONE stays
     * set: QEMU's vmvga shows its VGA core instead of the SVGA framebuffer
     * while it is clear (with whatever VBE mode the firmware left: a 1280-wide
     * scan of our 1024-wide picture, seen with the Basic Display Driver).
     */
    svk_reg_write(a, SVGA_REG_ENABLE, SVGA_REG_ENABLE_DISABLE);
    svk_reg_write(a, SVGA_REG_WIDTH, *w);
    svk_reg_write(a, SVGA_REG_HEIGHT, *h);
    svk_reg_write(a, SVGA_REG_BITS_PER_PIXEL, 32);
    svk_reg_write(a, SVGA_REG_ENABLE, SVGA_REG_ENABLE_ENABLE);
    svk_reg_write(a, SVGA_REG_CONFIG_DONE, 1);
    pitch = svk_reg_read(a, SVGA_REG_BYTES_PER_LINE);
    *fbOffset = svk_reg_read(a, SVGA_REG_FB_OFFSET);
    a->ScreenDefined = FALSE;
    return pitch;
}

NTSTATUS APIENTRY SvkStopDeviceAndReleasePostDisplayOwnership(const PVOID MiniportDeviceContext,
                                                             D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                                             PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    ULONG w, h, pitch, off = 0;
    NTSTATUS st;

    SVK_LOG("StopDeviceAndReleasePostDisplayOwnership target %u\n", TargetId);
    st = svk_stop_device(a, TRUE);
    pitch = svk_legacy_fb(a, &w, &h, &off);
    if (pitch == 0)
        return STATUS_UNSUCCESSFUL;
    RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    DisplayInfo->Width = w;
    DisplayInfo->Height = h;
    DisplayInfo->Pitch = pitch;
    DisplayInfo->ColorFormat = D3DDDIFMT_X8R8G8B8;
    DisplayInfo->PhysicAddress.QuadPart = a->VramPhys.QuadPart + off;
    DisplayInfo->TargetId = TargetId;
    DisplayInfo->AcpiId = 0x100;
    /* the next owner starts from a black screen */
    {
        PHYSICAL_ADDRESS pa = DisplayInfo->PhysicAddress;
        PVOID va = MmMapIoSpace(pa, (SIZE_T)pitch * h, MmWriteCombined);
        if (va) {
            RtlZeroMemory(va, (SIZE_T)pitch * h);
            MmUnmapIoSpace(va, (SIZE_T)pitch * h);
        }
    }
    SVK_LOG("released display: %ux%u pitch %u at 0x%llx (stop 0x%x)\n", w, h, pitch,
            (ULONGLONG)DisplayInfo->PhysicAddress.QuadPart, st);
    return STATUS_SUCCESS;
}

/* Bugcheck screen: any IRQL, no allocations, no locks. */
NTSTATUS SvkSystemDisplayEnable(PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, UINT *Width, UINT *Height,
                                D3DDDIFORMAT *ColorFormat)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    ULONG w, h, pitch, off = 0;
    UNREFERENCED_PARAMETER(TargetId);
    UNREFERENCED_PARAMETER(Flags);
    pitch = svk_legacy_fb(a, &w, &h, &off);
    if (pitch == 0 || a->Vram == NULL)
        return STATUS_UNSUCCESSFUL;
    a->SysFbOffset = off;
    a->SysFbPitch = pitch;
    a->SysFbWidth = w;
    a->SysFbHeight = h;
    *Width = w;
    *Height = h;
    *ColorFormat = D3DDDIFMT_X8R8G8B8;
    return STATUS_SUCCESS;
}

VOID SvkSystemDisplayWrite(PVOID MiniportDeviceContext, PVOID Source, UINT SourceWidth, UINT SourceHeight,
                           UINT SourceStride, UINT PositionX, UINT PositionY)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    UINT y, w, h;
    if (a->Vram == NULL || a->SysFbPitch == 0 || PositionX >= a->SysFbWidth || PositionY >= a->SysFbHeight)
        return;
    w = min(SourceWidth, a->SysFbWidth - PositionX);
    h = min(SourceHeight, a->SysFbHeight - PositionY);
    for (y = 0; y < h; y++)
        RtlCopyMemory(a->Vram + a->SysFbOffset + (SIZE_T)(PositionY + y) * a->SysFbPitch + PositionX * 4,
                      (PUCHAR)Source + (SIZE_T)y * SourceStride, (SIZE_T)w * 4);
}

/* One engine: resetting it affects nothing else. */
NTSTATUS APIENTRY SvkQueryDependentEngineGroup(const HANDLE hAdapter, DXGKARG_QUERYDEPENDENTENGINEGROUP *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    SVK_LOG_FEW(4, "QueryDependentEngineGroup node %u engine %u\n", pArg->NodeOrdinal, pArg->EngineOrdinal);
    pArg->DependentNodeOrdinalMask = 0;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkQueryEngineStatus(const HANDLE hAdapter, DXGKARG_QUERYENGINESTATUS *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    SVK_LOG_FEW(8, "QueryEngineStatus node %u: fences submitted %u completed %u, buffers in flight %u\n",
                pArg->NodeOrdinal, a->LastSubmittedFence, a->LastCompletedFence, a->CbBusy);
    pArg->EngineStatus.Value = 0;
    pArg->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

/*
 * No engine-only reset on vmvga: fail, and dxgkrnl falls back to resetting
 * the whole adapter (DxgkDdiResetFromTimeout), as before.
 */
NTSTATUS APIENTRY SvkResetEngine(const HANDLE hAdapter, DXGKARG_RESETENGINE *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    SVK_LOG("ResetEngine node %u engine %u: fences submitted %u completed %u -> adapter reset\n",
            pArg->NodeOrdinal, pArg->EngineOrdinal, a->LastSubmittedFence, a->LastCompletedFence);
    return STATUS_UNSUCCESSFUL;
}

/* Virtual monitor: nothing to add to what dxgkrnl knows. */
NTSTATUS SvkGetChildContainerId(PVOID MiniportDeviceContext, ULONG ChildUid, PDXGK_CHILD_CONTAINER_ID ContainerId)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(ContainerId);
    SVK_LOG_FEW(4, "GetChildContainerId uid %u\n", ChildUid);
    return STATUS_SUCCESS;
}
