/*
 * Present, patching and the milestone-1 "GPU": DMA buffers hold SVK_CMD_*
 * packets; DxgkDdiPatch resolves allocation addresses in place and remembers
 * the buffer's virtual address; DxgkDdiSubmitCommand runs the submitted range
 * on the CPU and reports the fence done.
 *
 * Written from Microsoft's public WDDM scheduling documentation.
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"

/* ------------------------------------------------------------------ */
/* Present (GDI/CDD blts from shadow surface to primary)               */
/* ------------------------------------------------------------------ */

/* Present/Render get a context or (WDDM 1.1 implicit context) the device */
static SVK_ADAPTER *svk_handle_adapter(HANDLE h)
{
    if (h && ((SVK_DEVICE *)h)->Magic == SVK_DEVICE_MAGIC)
        return ((SVK_DEVICE *)h)->Adapter;
    if (h && ((SVK_CONTEXT *)h)->Magic == SVK_CONTEXT_MAGIC)
        return ((SVK_CONTEXT *)h)->Device->Adapter;
    return NULL;
}

static void fill_surf(SVK_SURF_REF *s, const DXGK_ALLOCATIONLIST *al, ULONG index)
{
    const SVK_ALLOCATION *alloc = al->hDeviceSpecificAllocation;
    RtlZeroMemory(s, sizeof(*s));
    s->AllocIndex = index;
    /*
     * Pre-patch with the allocation's current address: when it doesn't move
     * before submission, dxgkrnl skips DxgkDdiPatch for this buffer.
     */
    if (al->SegmentId != 0)
        s->Address = (ULONGLONG)al->PhysicalAddress.QuadPart;
    if (alloc) {
        s->Pitch = alloc->Info.Pitch;
        s->Bpp = alloc->Info.Bpp;
        s->Width = alloc->Info.Width;
        s->Height = alloc->Info.Height;
        s->Rgba = alloc->Info.Rgba;
        if (alloc->Info.Magic == SVK_ALLOC_MAGIC)  /* svk_dx_present_blt checks the types */
            s->Alloc = (SVK_ALLOCATION *)alloc;
    }
}

NTSTATUS APIENTRY SvkPresent(const HANDLE hContext, DXGKARG_PRESENT *pArg)
{
    svk_tl("present", 0, 0);
    SVK_ADAPTER *ad = svk_handle_adapter(hContext);
    if (ad)
        InterlockedIncrement(&ad->StPresents);
    SVK_CMD_BLT *cmd = pArg->pDmaBuffer;
    ULONG nrects = pArg->SubRectCnt;
    ULONG size;
    D3DDDI_PATCHLOCATIONLIST *pl = pArg->pPatchLocationListOut;
    UNREFERENCED_PARAMETER(hContext);

    SVK_LOG_FIRST(20, "Present flags 0x%x src %d,%d-%d,%d dst %d,%d-%d,%d rects %u\n", pArg->Flags.Value,
                  pArg->SrcRect.left, pArg->SrcRect.top, pArg->SrcRect.right, pArg->SrcRect.bottom,
                  pArg->DstRect.left, pArg->DstRect.top, pArg->DstRect.right, pArg->DstRect.bottom,
                  pArg->SubRectCnt);
    SVK_LOG_FIRST(20, "  present dma va %p phys 0x%llx seg %u src seg %u 0x%llx dst seg %u 0x%llx\n",
                  pArg->pDmaBuffer, (ULONGLONG)pArg->DmaBufferPhysicalAddress.QuadPart, pArg->DmaBufferSegmentId,
                  pArg->pAllocationList[0].SegmentId, (ULONGLONG)pArg->pAllocationList[0].PhysicalAddress.QuadPart,
                  pArg->pAllocationList[1].SegmentId, (ULONGLONG)pArg->pAllocationList[1].PhysicalAddress.QuadPart);
    if (pArg->Flags.Flip) {
        SVK_LOG_FEW(20, "Present flip: src seg %u 0x%llx\n", pArg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId,
                    (ULONGLONG)pArg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].PhysicalAddress.QuadPart);
        /*
         * Flip: nothing to copy. The UMD has read the back buffer into its
         * allocation; when this buffer completes dxgkrnl calls
         * DxgkDdiSetVidPnSourceAddress with that allocation and the screen
         * object follows it.
         */
        SVK_CMD_HDR *nop = pArg->pDmaBuffer;
        if (pArg->DmaSize < sizeof(*nop) || pArg->PatchLocationListOutSize < 1)
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        nop->Op = SVK_OP_NOP;
        nop->Size = sizeof(*nop);
        RtlZeroMemory(pl, sizeof(*pl));
        pl[0].AllocationIndex = DXGK_PRESENT_SOURCE_INDEX;
        pArg->pPatchLocationListOut = pl + 1;
        pArg->pDmaBuffer = (PUCHAR)pArg->pDmaBuffer + sizeof(*nop);
        return STATUS_SUCCESS;
    }
    if (!pArg->Flags.Blt && !pArg->Flags.ColorFill) {
        SVK_LOG("Present: flags 0x%x not supported\n", pArg->Flags.Value);
        return STATUS_NOT_SUPPORTED;
    }
    size = sizeof(SVK_CMD_BLT) + nrects * sizeof(RECT);
    if (size > SVK_MAX_CMD_BYTES)
        return STATUS_INVALID_PARAMETER;
    if (pArg->DmaSize < size || pArg->PatchLocationListOutSize < 2)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;

    RtlZeroMemory(cmd, sizeof(*cmd));
    cmd->Hdr.Op = pArg->Flags.ColorFill ? SVK_OP_COLORFILL : SVK_OP_BLT;
    if (pArg->Flags.Blt && ad)
        InterlockedIncrement(&ad->StPresBlt);
    cmd->Hdr.Size = size;
    if (pArg->Flags.Blt)
        fill_surf(&cmd->Src, &pArg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX],
                  DXGK_PRESENT_SOURCE_INDEX);
    fill_surf(&cmd->Dst, &pArg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX],
              DXGK_PRESENT_DESTINATION_INDEX);
    {
        const SVK_ALLOCATION *sa = pArg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation;
        const SVK_ALLOCATION *da = pArg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation;
        SVK_LOG_FEW(12, "Present: src type %u %ux%u fmt %u flags 0x%llx, dst type %u %ux%u fmt %u flags 0x%llx\n",
                    sa ? sa->Info.Type : 0, sa ? sa->Info.Width : 0, sa ? sa->Info.Height : 0,
                    sa ? sa->Info.SvgaFormat : 0, sa ? sa->Info.SurfaceFlags : 0, da ? da->Info.Type : 0,
                    da ? da->Info.Width : 0, da ? da->Info.Height : 0, da ? da->Info.SvgaFormat : 0,
                    da ? da->Info.SurfaceFlags : 0);
    }
    cmd->SrcRect = pArg->SrcRect;
    cmd->DstRect = pArg->DstRect;
    cmd->Color = pArg->Color;
    cmd->NumRects = nrects;
    if (nrects)
        RtlCopyMemory(cmd + 1, pArg->pDstSubRects, nrects * sizeof(RECT));

    /*
     * Patch locations tell the memory manager which allocations this buffer
     * uses. Our Patch resolves addresses through AllocIndex instead of the
     * patch offsets, so it doesn't matter where in the DMA buffer we are.
     */
    RtlZeroMemory(pl, 2 * sizeof(*pl));
    if (pArg->Flags.Blt) {
        pl[0].AllocationIndex = DXGK_PRESENT_SOURCE_INDEX;
        pl[0].PatchOffset = (UINT)FIELD_OFFSET(SVK_CMD_BLT, Src.Address);
        pl++;
    }
    pl[0].AllocationIndex = DXGK_PRESENT_DESTINATION_INDEX;
    pl[0].PatchOffset = (UINT)FIELD_OFFSET(SVK_CMD_BLT, Dst.Address);
    pl++;
    pArg->pPatchLocationListOut = pl;
    pArg->pDmaBuffer = (PUCHAR)pArg->pDmaBuffer + size;
    return STATUS_SUCCESS;
}

/*
 * DxgkDdiRenderKm: GDI hardware acceleration (kernel-mode command buffers from
 * CDD). We report PresentationCaps.SupportKernelModeCommandBuffer because
 * dxgkrnl calls a WDDM 1.1 driver without it "WDDM 1.0" (KMT driver version
 * 1000), and Windows 11's DWM then caps the adapter at feature level 9_3.
 * Bring-up: log the operations and emit an empty DMA buffer.
 */
NTSTATUS APIENTRY SvkRender(const HANDLE hContext, DXGKARG_RENDER *pArg)
{
    SVK_ADAPTER *a = svk_handle_adapter(hContext);
    if (a == NULL)
        return STATUS_INVALID_PARAMETER;
    return svk_gdi_render(a, pArg);     /* gdi.c */
}

/* ------------------------------------------------------------------ */
/* Patch: resolve addresses, queue a pending record                    */
/* ------------------------------------------------------------------ */

static void resolve_surf(SVK_SURF_REF *s, const DXGK_ALLOCATIONLIST *list, UINT n)
{
    s->Address = 0;
    if (s->AllocIndex >= n || list[s->AllocIndex].SegmentId == 0) {
        SVK_LOG("Patch: allocation %u not in a segment\n", s->AllocIndex);
        return;
    }
    s->Address = (ULONGLONG)list[s->AllocIndex].PhysicalAddress.QuadPart;
}

/* Fill in segment addresses in our copy of the submitted commands. */
static void resolve(UCHAR *data, ULONG bytes, const DXGK_ALLOCATIONLIST *list, UINT n)
{
    ULONG off = 0;
    while (off + sizeof(SVK_CMD_HDR) <= bytes) {
        SVK_CMD_HDR *h = (SVK_CMD_HDR *)(data + off);
        if (h->Size < sizeof(SVK_CMD_HDR) || off + h->Size > bytes)
            break;
        if (h->Op == SVK_OP_DXSTREAM) {
            SVK_DXSTREAM_HDR *s = (SVK_DXSTREAM_HDR *)h;
            SVK_DXREF *refs = (SVK_DXREF *)(s + 1);
            ULONG i;
            for (i = 0; i < s->NumRefs && i < n; i++)
                if (list[i].SegmentId)
                    refs[i].Address = (ULONGLONG)list[i].PhysicalAddress.QuadPart;
        }
        if (h->Op == SVK_OP_GDI && h->Size >= sizeof(SVK_CMD_GDI))
            svk_gdi_resolve((SVK_CMD_GDI *)h, list, n);
        if (h->Op == SVK_OP_BLT || h->Op == SVK_OP_COLORFILL) {
            SVK_CMD_BLT *c = (SVK_CMD_BLT *)h;
            if (h->Op == SVK_OP_BLT)
                resolve_surf(&c->Src, list, n);
            resolve_surf(&c->Dst, list, n);
        }
        off += h->Size;
    }
}

static void remember_dmabuf(SVK_ADAPTER *a, ULONGLONG phys, PUCHAR va, ULONG size)
{
    KIRQL irql;
    ULONG i;
    irql = svk_lock(&a->DmaLock);
    for (i = 0; i < a->NumDmaBufs; i++) {
        if (a->DmaBufs[i].Phys == phys) {
            a->DmaBufs[i].Va = va;
            a->DmaBufs[i].Size = size;
            break;
        }
    }
    if (i == a->NumDmaBufs) {
        if (a->NumDmaBufs < SVK_MAX_DMABUFS) {
            a->DmaBufs[a->NumDmaBufs].Phys = phys;
            a->DmaBufs[a->NumDmaBufs].Va = va;
            a->DmaBufs[a->NumDmaBufs].Size = size;
            a->NumDmaBufs++;
        } else {
            /* Windows 11 keeps making new DMA buffers: replace the oldest entry */
            i = a->DmaNext++ % SVK_MAX_DMABUFS;
            a->DmaBufs[i].Phys = phys;
            a->DmaBufs[i].Va = va;
            a->DmaBufs[i].Size = size;
        }
    }
    svk_unlock(&a->DmaLock, irql);
}

static PUCHAR find_dmabuf(SVK_ADAPTER *a, ULONGLONG phys, ULONG *size)
{
    KIRQL irql;
    ULONG i;
    PUCHAR va = NULL;
    irql = svk_lock(&a->DmaLock);
    for (i = 0; i < a->NumDmaBufs; i++) {
        if (a->DmaBufs[i].Phys == phys) {
            va = a->DmaBufs[i].Va;
            *size = a->DmaBufs[i].Size;
            break;
        }
    }
    svk_unlock(&a->DmaLock, irql);
    /*
     * The cache can be stale: dxgkrnl (Windows 11 often) frees DMA buffers and
     * the same physical pages come back under another mapping. Trust a cached
     * VA only while it still maps that physical address; reading a dead one at
     * DISPATCH_LEVEL is bugcheck 0xD1.
     */
    if (va != NULL && (!MmIsAddressValid(va) || (ULONGLONG)MmGetPhysicalAddress(va).QuadPart != phys))
        va = NULL;
    if (va == NULL) {
        /*
         * A buffer Patch never saw. DMA buffers live in nonpaged system
         * memory (DmaBufferSegmentSet = 0), so the kernel can translate.
         */
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)phys;
        va = MmGetVirtualForPhysical(pa);
        if (va != NULL && !MmIsAddressValid(va))
            va = NULL;
        if (va) {
            *size = SVK_DMA_BUFFER_SIZE;
            remember_dmabuf(a, phys, va, SVK_DMA_BUFFER_SIZE);
        }
    }
    return va;
}

NTSTATUS APIENTRY SvkPatch(const HANDLE hAdapter, const DXGKARG_PATCH *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    PUCHAR buf = pArg->pDmaBuffer;
    UINT start = pArg->DmaBufferSubmissionStartOffset, end = pArg->DmaBufferSubmissionEndOffset;

    SVK_LOG_FIRST(40, "Patch fence %u phys 0x%llx va %p range %u-%u allocs %u seg0 %u addr0 0x%llx\n",
                  pArg->SubmissionFenceId, (ULONGLONG)pArg->DmaBufferPhysicalAddress.QuadPart, buf,
                  start, end, pArg->AllocationListSize,
                  pArg->AllocationListSize ? pArg->pAllocationList[0].SegmentId : 99,
                  pArg->AllocationListSize ? (ULONGLONG)pArg->pAllocationList[0].PhysicalAddress.QuadPart : 0);
    remember_dmabuf(a, (ULONGLONG)pArg->DmaBufferPhysicalAddress.QuadPart, buf, pArg->DmaBufferSize);
    /* Resolve addresses in place: the buffer may be resubmitted unpatched. */
    if (end > start && end <= pArg->DmaBufferSize)
        resolve(buf + start, end - start, pArg->pAllocationList, pArg->AllocationListSize);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Execution                                                           */
/* ------------------------------------------------------------------ */

static PUCHAR surf_ptr(SVK_ADAPTER *a, const SVK_SURF_REF *s, LONG x, LONG y)
{
    ULONGLONG off;
    if (s->Address < (ULONGLONG)a->VramPhys.QuadPart)
        return NULL;
    off = s->Address - (ULONGLONG)a->VramPhys.QuadPart + (ULONGLONG)y * s->Pitch + (ULONGLONG)x * 4;
    if (off >= a->VramSize)
        return NULL;
    return a->Vram + off;
}

static BOOLEAN clip_rect(const SVK_SURF_REF *s, RECT *r)
{
    if (r->left < 0) r->left = 0;
    if (r->top < 0) r->top = 0;
    if (s->Width && r->right > (LONG)s->Width) r->right = (LONG)s->Width;
    if (s->Height && r->bottom > (LONG)s->Height) r->bottom = (LONG)s->Height;
    return r->right > r->left && r->bottom > r->top;
}

static void exec_rect(SVK_ADAPTER *a, const SVK_CMD_BLT *c, RECT d)
{
    LONG y, w, h, dx, dy;
    BOOLEAN toPrimary;

    /* Sub-rects are in destination coordinates; source is offset alike. */
    dx = c->SrcRect.left - c->DstRect.left;
    dy = c->SrcRect.top - c->DstRect.top;
    if (!clip_rect(&c->Dst, &d))
        return;
    w = d.right - d.left;
    h = d.bottom - d.top;
    SVK_LOG_FIRST(20, "exec op 0x%x src 0x%llx dst 0x%llx rect %d,%d %dx%d\n", c->Hdr.Op, c->Src.Address,
                  c->Dst.Address, d.left, d.top, w, h);
    for (y = 0; y < h; y++) {
        PUCHAR dst = surf_ptr(a, &c->Dst, d.left, d.top + y);
        if (dst == NULL || dst + (SIZE_T)w * 4 > a->Vram + a->VramSize)
            return;
        if (c->Hdr.Op == SVK_OP_BLT) {
            PUCHAR src = surf_ptr(a, &c->Src, d.left + dx, d.top + dy + y);
            if (src == NULL || src + (SIZE_T)w * 4 > a->Vram + a->VramSize)
                return;
            if (c->Src.Rgba == c->Dst.Rgba) {
                RtlMoveMemory(dst, src, (SIZE_T)w * 4);
            } else {
                LONG x;
                for (x = 0; x < w; x++) {
                    ULONG v = ((PULONG)src)[x];
                    ((PULONG)dst)[x] = (v & 0xff00ff00) | ((v >> 16) & 0xff) | ((v & 0xff) << 16);
                }
            }
        } else {
            LONG x;
            for (x = 0; x < w; x++)
                ((PULONG)dst)[x] = c->Color;
        }
    }
    /*
     * Update the screen even while the source is "invisible": Windows 11
     * hides it when DWM takes ownership of the source (SetVidPnSourceOwner ->
     * EnsureGdiOutput) and then, for a WDDM 1.1 driver, turns DWM's flips into
     * blts to this primary without making it visible again. vmvga can't blank
     * the screen anyway.
     */
    toPrimary = a->PrimaryValid && c->Dst.Address == a->PrimaryAddress;
    if (toPrimary)
        svk_update_rect(a, d.left, d.top, w, h);
}

void svk_execute(SVK_ADAPTER *a, const UCHAR *data, ULONG bytes)
{
    ULONG off = 0;
    while (off + sizeof(SVK_CMD_HDR) <= bytes) {
        const SVK_CMD_HDR *h = (const SVK_CMD_HDR *)(data + off);
        if (h->Size < sizeof(SVK_CMD_HDR) || off + h->Size > bytes)
            break;
        switch (h->Op) {
        case SVK_OP_NOP:
            break;
        case SVK_OP_GDI:
            if (h->Size >= sizeof(SVK_CMD_GDI) &&
                sizeof(SVK_CMD_GDI) + ((const SVK_CMD_GDI *)h)->NumRects * sizeof(RECT) <= h->Size)
                svk_gdi_execute(a, (const SVK_CMD_GDI *)h);
            break;
        case SVK_OP_DXSTREAM:
            /* DWM's flips reach the screen through SVK_UCMD_FLIP (dx.c, hw.c) */
            svk_execute_dx(a, (const SVK_DXSTREAM_HDR *)h);
            break;
        case SVK_OP_BLT:
        case SVK_OP_COLORFILL: {
            const SVK_CMD_BLT *c = (const SVK_CMD_BLT *)h;
            const RECT *rects = (const RECT *)(c + 1);
            ULONG i;
            if (sizeof(*c) + c->NumRects * sizeof(RECT) > h->Size)
                break;
            /*
             * D3D surface to D3D surface (a windowed app's back buffer into
             * DWM's redirection surface on Windows 8+): a PRESENTBLT on the
             * device, queued behind the app's rendering. The CPU copy below
             * waits for the device to go idle and copies through guest
             * memory: ~100 of those a second kept dxgkrnl's scheduler busy
             * and DWM composed only ~8 frames a second.
             */
            if (h->Op == SVK_OP_BLT && svk_dx_present_blt(a, c, rects, c->NumRects))
                break;
            /* a GDI texture the device wrote (DXGI present) comes back to VRAM first */
            if (h->Op == SVK_OP_BLT)
                svk_gdi_cpu_begin(a, c->Src.Alloc, c->Src.Address, NULL);
            svk_gdi_cpu_begin(a, c->Dst.Alloc, c->Dst.Address, NULL);
            svk_cb_drain(a);         /* the CPU reads/writes what queued commands may still touch */
            if (c->NumRects == 0)
                exec_rect(a, c, c->DstRect);
            for (i = 0; i < c->NumRects; i++)
                exec_rect(a, c, rects[i]);
            svk_gdi_cpu_end(a, c->Dst.Alloc, c->Dst.Address, &c->DstRect);   /* GDI texture: refresh */
            break;
        }
        default:
            SVK_LOG("execute: unknown op 0x%x\n", h->Op);
            break;
        }
        off += h->Size;
    }
}

NTSTATUS APIENTRY SvkSubmitCommand(const HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *pArg)
{
    SVK_ADAPTER *a = hAdapter;

    if (!a->CbIrq && a->HaveInterrupt && (a->Caps & SVGA_CAP_IRQMASK) && !a->CbSync) {
        /* first submission: dxgkrnl has connected our interrupt by now */
        a->CbIrq = TRUE;
        svk_reg_write(a, SVGA_REG_IRQMASK, SVGA_IRQFLAG_COMMAND_BUFFER | SVGA_IRQFLAG_ERROR);
        SVK_LOG("command buffers: async, interrupt on completion\n");
    }
    a->LastSubmittedFence = pArg->SubmissionFenceId;
    svk_tl("submit", pArg->SubmissionFenceId, pArg->Flags.Paging);
    SVK_LOG_FIRST(40, "Submit fence %u paging %u phys 0x%llx range %u-%u\n", pArg->SubmissionFenceId,
                  pArg->Flags.Paging, (ULONGLONG)pArg->DmaBufferPhysicalAddress.QuadPart,
                  pArg->DmaBufferSubmissionStartOffset, pArg->DmaBufferSubmissionEndOffset);
    if (pArg->Flags.ContextSwitch) {
        /* WDDM 1.2 preemption: a switch to the null context, no DMA buffer */
        SVK_LOG_FEW(4, "Submit: context switch, fence %u\n", pArg->SubmissionFenceId);
    } else if (!pArg->Flags.Paging) {
        ULONG size = 0;
        PUCHAR va = find_dmabuf(a, (ULONGLONG)pArg->DmaBufferPhysicalAddress.QuadPart, &size);
        if (va == NULL)
            SVK_LOG_FIRST(10, "Submit: unknown DMA buffer 0x%llx (fence %u)\n",
                          (ULONGLONG)pArg->DmaBufferPhysicalAddress.QuadPart, pArg->SubmissionFenceId);
        else if (pArg->DmaBufferSubmissionEndOffset <= size &&
                 pArg->DmaBufferSubmissionEndOffset > pArg->DmaBufferSubmissionStartOffset)
            svk_execute(a, va + pArg->DmaBufferSubmissionStartOffset,
                        pArg->DmaBufferSubmissionEndOffset - pArg->DmaBufferSubmissionStartOffset);
    }
    /* Paging buffers already ran in BuildPagingBuffer. The fence is reported
       when the device has run this buffer's commands (gb.c). */
    svk_cb_fence(a, pArg->SubmissionFenceId);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkPreemptCommand(const HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    /* No mid-buffer preemption: let the device finish what is queued. */
    svk_cb_drain(a);
    svk_complete_fence(a, a->LastCompletedFence, TRUE, pArg->PreemptionFenceId);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkQueryCurrentFence(const HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    svk_tl("queryfence", a->LastCompletedFence, 0);
    pArg->CurrentFence = a->LastCompletedFence;
    return STATUS_SUCCESS;
}
