/*
 * Video memory: one CPU-visible linear segment covering VRAM (BAR1),
 * allocations, and the paging operations the memory manager asks for.
 *
 * Written from Microsoft's public WDDM memory-management documentation.
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"
#include "svga3d_reg.h"

#define SVK_PAGING_BUFFER_SIZE (64 * 1024)

/*
 * Segment 1 = VRAM. Its "GPU" addresses are the BAR1 physical addresses, so
 * an allocation's segment address minus VramPhys is its VRAM offset (what
 * the SVGA device calls an offset into SVGA_GMR_FRAMEBUFFER).
 */
NTSTATUS svk_query_segments(SVK_ADAPTER *a, DXGK_QUERYSEGMENTOUT *out)
{
    if (out->pSegmentDescriptor == NULL) {
        out->NbSegment = 1;
        return STATUS_SUCCESS;
    }
    if (out->NbSegment < 1)
        return STATUS_BUFFER_TOO_SMALL;

    RtlZeroMemory(&out->pSegmentDescriptor[0], sizeof(out->pSegmentDescriptor[0]));
    out->pSegmentDescriptor[0].BaseAddress = a->VramPhys;
    out->pSegmentDescriptor[0].CpuTranslatedAddress = a->VramPhys;
    out->pSegmentDescriptor[0].Size = a->VramSize & ~(SIZE_T)(PAGE_SIZE - 1);
    out->pSegmentDescriptor[0].NbOfBanks = 0;
    out->pSegmentDescriptor[0].pBankRangeTable = NULL;
    out->pSegmentDescriptor[0].CommitLimit = out->pSegmentDescriptor[0].Size;
    out->pSegmentDescriptor[0].Flags.Value = 0;
    out->pSegmentDescriptor[0].Flags.CpuVisible = 1;
    out->NbSegment = 1;
    out->PagingBufferSegmentId = 0;
    out->PagingBufferSize = SVK_PAGING_BUFFER_SIZE;
    out->PagingBufferPrivateDataSize = 0;
    SVK_LOG("QuerySegment: VRAM 0x%llx size 0x%llx\n",
            a->VramPhys.QuadPart, (ULONGLONG)out->pSegmentDescriptor[0].Size);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Allocations                                                         */
/* ------------------------------------------------------------------ */

NTSTATUS APIENTRY SvkGetStandardAllocationDriverData(const HANDLE hAdapter,
                                                     DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pArg)
{
    SVK_ALLOC_INFO info;
    UNREFERENCED_PARAMETER(hAdapter);

    RtlZeroMemory(&info, sizeof(info));
    info.Magic = SVK_ALLOC_MAGIC;
    info.Bpp = 32;

    switch (pArg->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE: {
        D3DKMDT_SHAREDPRIMARYSURFACEDATA *p = pArg->pCreateSharedPrimarySurfaceData;
        info.Type = SVK_ALLOC_PRIMARY;
        info.Width = p->Width;
        info.Height = p->Height;
        info.Format = p->Format;
        info.SourceId = p->VidPnSourceId;
        info.RefreshNum = p->RefreshRate.Numerator;
        info.RefreshDen = p->RefreshRate.Denominator;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE: {
        D3DKMDT_SHADOWSURFACEDATA *p = pArg->pCreateShadowSurfaceData;
        info.Type = SVK_ALLOC_SHADOW;
        info.Width = p->Width;
        info.Height = p->Height;
        info.Format = p->Format;
        p->Pitch = p->Width * 4;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE: {
        D3DKMDT_STAGINGSURFACEDATA *p = pArg->pCreateStagingSurfaceData;
        info.Type = SVK_ALLOC_STAGING;
        info.Width = p->Width;
        info.Height = p->Height;
        info.Format = D3DDDIFMT_X8R8G8B8;
        p->Pitch = p->Width * 4;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE: {
        /*
         * Windows 8+ with GDI acceleration (gdi.c). TEXTURE: a window's
         * redirection surface; DWM opens it as a texture and DXGI presents
         * into it, so it is a guest-backed B8G8R8A8 surface over its VRAM.
         * Staging and lookup surfaces are linear VRAM the CPU engine uses.
         * EXISTINGSYSMEM needs an aperture segment (system pages): not here.
         */
        D3DKMDT_GDISURFACEDATA *p = pArg->pCreateGdiSurfaceData;
        static LONG logged;
        if (InterlockedIncrement(&logged) <= 40)
            SVK_LOG("GetStandardAllocationDriverData: GDI surface type %d %ux%u format %d\n", (int)p->Type, p->Width,
                    p->Height, (int)p->Format);
#ifndef SVK_GDI_ACCEL
        /*
         * Off by default: with it the redirection surfaces are textures and
         * DXGI presents into them on the device (about twice the app's fps),
         * but the desktop wallpaper and icons go missing (docs/own-driver.md
         * findings 61 and 68; DWM's slow compositions were the UMD's, 64).
         */
        return STATUS_NOT_SUPPORTED;
#endif
        if (!g_svk_win8_or_later || p->Width == 0 || p->Height == 0)
            return STATUS_NOT_SUPPORTED;
        info.Width = p->Width;
        info.Height = p->Height;
        info.Format = p->Format;
        info.Bpp = p->Format == D3DDDIFMT_A8 ? 8 : 32;
        info.Flags = SVK_ALLOC_F_GDI;
        switch (p->Type) {
        case D3DKMDT_GDISURFACE_TEXTURE:
            info.Type = SVK_ALLOC_GENERIC;
            info.SvgaFormat = SVGA3D_B8G8R8A8_UNORM;
            info.SurfaceFlags = SVGA3D_SURFACE_BIND_SHADER_RESOURCE | SVGA3D_SURFACE_BIND_RENDER_TARGET |
                                SVGA3D_SURFACE_HINT_RENDERTARGET;
            info.Depth = info.MipLevels = info.ArraySize = info.SampleCount = 1;
            info.Flags |= SVK_ALLOC_F_SHARED | SVK_ALLOC_F_NOCPU;
            break;
        case D3DKMDT_GDISURFACE_STAGING_CPUVISIBLE:
        case D3DKMDT_GDISURFACE_STAGING:
        case D3DKMDT_GDISURFACE_LOOKUPTABLE:
            info.Type = SVK_ALLOC_GDI;
            break;
        default:
            return STATUS_NOT_SUPPORTED;
        }
        /* packed rows: a guest-backed surface's memory layout (AlignmentShift = 2) */
        info.Pitch = (info.Width * info.Bpp / 8 + 3) & ~3u;
        info.Size = info.Pitch * info.Height;
        p->Pitch = info.Pitch;
        goto have_info;
    }
    default:
        SVK_LOG("GetStandardAllocationDriverData: type %d not supported\n",
                (int)pArg->StandardAllocationType);
        return STATUS_NOT_SUPPORTED;
    }
    info.Pitch = info.Width * 4;
    info.Size = info.Pitch * info.Height;
have_info:
    pArg->ResourcePrivateDriverDataSize = 0;
    if (pArg->pAllocationPrivateDriverData == NULL) {
        pArg->AllocationPrivateDriverDataSize = sizeof(SVK_ALLOC_INFO);
        return STATUS_SUCCESS;
    }
    if (pArg->AllocationPrivateDriverDataSize < sizeof(SVK_ALLOC_INFO))
        return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(pArg->pAllocationPrivateDriverData, &info, sizeof(info));
    pArg->AllocationPrivateDriverDataSize = sizeof(SVK_ALLOC_INFO);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkCreateAllocation(const HANDLE hAdapter, DXGKARG_CREATEALLOCATION *pArg)
{
    UINT i;

    if (pArg->NumAllocations && pArg->pAllocationInfo[0].pPrivateDriverData &&
        pArg->pAllocationInfo[0].PrivateDriverDataSize >= sizeof(SVK_ALLOC_INFO) &&
        (((const SVK_ALLOC_INFO *)pArg->pAllocationInfo[0].pPrivateDriverData)->Flags & SVK_ALLOC_F_SHARED))
        SVK_LOG_FEW(30, "CreateAllocation shared: flags 0x%x n %u resource data %u alloc data %u\n",
                    pArg->Flags.Value, pArg->NumAllocations, pArg->PrivateDriverDataSize,
                    pArg->pAllocationInfo[0].PrivateDriverDataSize);

    for (i = 0; i < pArg->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *ai = &pArg->pAllocationInfo[i];
        SVK_ALLOCATION *alloc;
        const SVK_ALLOC_INFO *in = ai->pPrivateDriverData;

        if (in == NULL || ai->PrivateDriverDataSize < sizeof(SVK_ALLOC_INFO) ||
            in->Magic != SVK_ALLOC_MAGIC || in->Size == 0) {
            SVK_LOG("CreateAllocation: bad private data (size %u)\n", ai->PrivateDriverDataSize);
            return STATUS_INVALID_PARAMETER;
        }
        alloc = ExAllocatePoolWithTag(NonPagedPool, sizeof(*alloc), SVK_POOL_TAG);
        if (alloc == NULL)
            return STATUS_NO_MEMORY;
        RtlZeroMemory(alloc, sizeof(*alloc));
        alloc->Info = *in;

        ai->hAllocation = alloc;
        ai->Alignment = PAGE_SIZE;
        ai->Size = ROUND_TO_PAGES(in->Size);
        ai->PitchAlignedSize = 0;
        ai->HintedBank.Value = 0;
        ai->PreferredSegment.Value = 0;
        ai->SupportedReadSegmentSet = 1 << (SVK_SEGMENT_VRAM - 1);
        ai->SupportedWriteSegmentSet = 1 << (SVK_SEGMENT_VRAM - 1);
        ai->EvictionSegmentSet = 0;
        ai->MaximumRenamingListLength = 0;
        ai->Flags.Value = 0;
        ai->Flags.CpuVisible = (in->Flags & SVK_ALLOC_F_NOCPU) ? 0 : 1;
        ai->pAllocationUsageHint = NULL;
        ai->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
        if (in->Type == SVK_ALLOC_PRIMARY) {
            /* The scan-out surface must not move while it is visible. */
            ai->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_MAXIMUM;
        }
        if (in->Type == SVK_ALLOC_GENERIC) {
            NTSTATUS st = svk_dx_define_surface(hAdapter, alloc);
            if (!NT_SUCCESS(st)) {
                ExFreePoolWithTag(alloc, SVK_POOL_TAG);
                ai->hAllocation = NULL;
                return st;
            }
        }
        SVK_LOG_FEW(40, "CreateAllocation: type %u %ux%u pitch %u size 0x%llx -> %p\n",
                in->Type, in->Width, in->Height, in->Pitch, (ULONGLONG)ai->Size, alloc);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkDestroyAllocation(const HANDLE hAdapter, const DXGKARG_DESTROYALLOCATION *pArg)
{
    UINT i;
    for (i = 0; i < pArg->NumAllocations; i++) {
        SVK_ALLOCATION *alloc = pArg->pAllocationList[i];
        if (alloc == NULL)
            continue;
        if (alloc->Sid)          /* GENERIC, or a staging allocation's present proxy (dx.c) */
            svk_dx_destroy_surface(hAdapter, alloc);
        ExFreePoolWithTag(alloc, SVK_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkDescribeAllocation(const HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *pArg)
{
    SVK_ALLOCATION *alloc = pArg->hAllocation;
    UNREFERENCED_PARAMETER(hAdapter);
    pArg->Width = alloc->Info.Width;
    pArg->Height = alloc->Info.Height;
    pArg->Format = alloc->Info.Format;
    pArg->MultisampleMethod.NumSamples = 0;
    pArg->MultisampleMethod.NumQualityLevels = 0;
    pArg->RefreshRate.Numerator = alloc->Info.RefreshNum;
    pArg->RefreshRate.Denominator = alloc->Info.RefreshDen;
    pArg->PrivateDriverFormatAttribute = 0;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkOpenAllocation(const HANDLE hDevice, const DXGKARG_OPENALLOCATION *pArg)
{
    SVK_DEVICE *d = hDevice;
    UINT i;
    for (i = 0; i < pArg->NumAllocations; i++) {
        DXGK_OPENALLOCATIONINFO *oi = &pArg->pOpenAllocation[i];
        DXGKARGCB_GETHANDLEDATA hd;
        RtlZeroMemory(&hd, sizeof(hd));
        hd.hObject = oi->hAllocation;
        hd.Type = DXGK_HANDLE_ALLOCATION;
        /* Our device-specific handle is simply the adapter-wide allocation. */
        oi->hDeviceSpecificAllocation = d->Adapter->Dxgk.DxgkCbGetHandleData(&hd);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkCloseAllocation(const HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *pArg)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Paging                                                              */
/* ------------------------------------------------------------------ */

static PUCHAR vram_ptr(SVK_ADAPTER *a, LONGLONG segAddr, SIZE_T len)
{
    ULONGLONG off;
    if ((ULONGLONG)segAddr < (ULONGLONG)a->VramPhys.QuadPart)
        return NULL;
    off = (ULONGLONG)segAddr - (ULONGLONG)a->VramPhys.QuadPart;
    if (off + len > a->VramSize)
        return NULL;
    return a->Vram + off;
}

/*
 * Paging operations run on the CPU right here, while the memory manager
 * builds the paging buffer, after draining the command-buffer ring (gb.c)
 * so no queued device work still uses the memory; the paging buffer itself
 * only gets a NOP.
 */
NTSTATUS APIENTRY SvkBuildPagingBuffer(const HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *pArg)
{
    svk_tl(pArg->Operation == DXGK_OPERATION_TRANSFER ? "paging-transfer" : "paging", (ULONG)pArg->Operation,
           pArg->Operation == DXGK_OPERATION_TRANSFER ?
               (pArg->Transfer.Source.SegmentId << 28 | pArg->Transfer.Destination.SegmentId << 24 |
                (ULONG)(pArg->Transfer.TransferSize >> 12)) : 0);
    SVK_ADAPTER *a = hAdapter;
    SVK_CMD_HDR nop;

    if (pArg->DmaSize < sizeof(nop))
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;

    SVK_LOG_FIRST(40, "Paging op %d\n", (int)pArg->Operation);
    svk_cb_drain(a);              /* copies below run on the CPU now */
    switch (pArg->Operation) {
    case DXGK_OPERATION_TRANSFER: {
        {
            const SVK_ALLOCATION *ta = pArg->Transfer.hAllocation;
            static volatile LONG tn;
            LONG k = InterlockedIncrement(&tn);
            if (ta && (k <= 20 || k % 200 == 0))
                SVK_LOG("transfer #%ld seg %u->%u size 0x%llx alloc type %u %ux%u fmt %u flags 0x%llx\n", k,
                        pArg->Transfer.Source.SegmentId, pArg->Transfer.Destination.SegmentId,
                        (ULONGLONG)pArg->Transfer.TransferSize, ta->Info.Type, ta->Info.Width, ta->Info.Height,
                        ta->Info.SvgaFormat, ta->Info.SurfaceFlags);
        }
        SIZE_T size = pArg->Transfer.TransferSize;
        UINT off = pArg->Transfer.TransferOffset;
        PUCHAR src = NULL, dst = NULL;
        if (pArg->Transfer.Source.SegmentId == SVK_SEGMENT_VRAM)
            src = vram_ptr(a, pArg->Transfer.Source.SegmentAddress.QuadPart + off, size);
        else if (pArg->Transfer.Source.SegmentId == 0 && pArg->Transfer.Source.pMdl) {
            PUCHAR base = MmGetSystemAddressForMdlSafe(pArg->Transfer.Source.pMdl, NormalPagePriority);
            if (base)
                src = base + (SIZE_T)pArg->Transfer.MdlOffset * PAGE_SIZE + (off & (PAGE_SIZE - 1));
        }
        if (pArg->Transfer.Destination.SegmentId == SVK_SEGMENT_VRAM)
            dst = vram_ptr(a, pArg->Transfer.Destination.SegmentAddress.QuadPart + off, size);
        else if (pArg->Transfer.Destination.SegmentId == 0 && pArg->Transfer.Destination.pMdl) {
            PUCHAR base = MmGetSystemAddressForMdlSafe(pArg->Transfer.Destination.pMdl, NormalPagePriority);
            if (base)
                dst = base + (SIZE_T)pArg->Transfer.MdlOffset * PAGE_SIZE + (off & (PAGE_SIZE - 1));
        }
        if (src == NULL || dst == NULL) {
            SVK_LOG("paging transfer: seg %u -> seg %u size 0x%llx: cannot map\n",
                    pArg->Transfer.Source.SegmentId, pArg->Transfer.Destination.SegmentId,
                    (ULONGLONG)size);
            return STATUS_INVALID_PARAMETER;
        }
        SVK_LOG_FIRST(20, "  transfer %u->%u size 0x%llx off 0x%x mdloff %u\n",
                      pArg->Transfer.Source.SegmentId, pArg->Transfer.Destination.SegmentId,
                      (ULONGLONG)size, off, pArg->Transfer.MdlOffset);
        RtlCopyMemory(dst, src, size);
        if (pArg->Transfer.Source.SegmentId == SVK_SEGMENT_VRAM)
            svk_screen_paging(a, (ULONGLONG)pArg->Transfer.Source.SegmentAddress.QuadPart + off,
                              pArg->Transfer.Destination.SegmentId == SVK_SEGMENT_VRAM
                                  ? (ULONGLONG)pArg->Transfer.Destination.SegmentAddress.QuadPart + off : 0,
                              size);
        break;
    }
    case DXGK_OPERATION_FILL: {
        PULONG p = (PULONG)vram_ptr(a, pArg->Fill.Destination.SegmentAddress.QuadPart,
                                    pArg->Fill.FillSize);
        SIZE_T n;
        if (pArg->Fill.Destination.SegmentId != SVK_SEGMENT_VRAM || p == NULL)
            return STATUS_INVALID_PARAMETER;
        for (n = 0; n < pArg->Fill.FillSize / 4; n++)
            p[n] = pArg->Fill.FillPattern;
        break;
    }
    case DXGK_OPERATION_DISCARD_CONTENT:
        break;
    default:
        SVK_LOG("BuildPagingBuffer: operation %d not supported\n", (int)pArg->Operation);
        return STATUS_NOT_SUPPORTED;
    }

    nop.Op = SVK_OP_NOP;
    nop.Size = sizeof(nop);
    RtlCopyMemory(pArg->pDmaBuffer, &nop, sizeof(nop));
    pArg->pDmaBuffer = (PUCHAR)pArg->pDmaBuffer + sizeof(nop);
    return STATUS_SUCCESS;
}
