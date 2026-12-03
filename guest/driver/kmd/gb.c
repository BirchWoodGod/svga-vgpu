/*
 * The device's 3D object model (needed for the VGPU10/DX command set):
 * command buffers, guest-backed object tables, MOBs.
 *
 * Protocol facts: svga_reg.h / svga3d_cmd.h (Mesa, MIT) and our vmvga device
 * code (what it accepts: DX commands only from command buffers carrying a
 * DX context id; object tables must be set before MOBs, surfaces or DX
 * contexts exist; MOB memory can be a physically contiguous RANGE).
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"
#include "svga3d_reg.h"

#define SVK_CB_SIZE  (288 * 1024)       /* header + commands per buffer */

/* object table capacities (ids are below these) */
#define SVK_MAX_MOBS      SVK_ID_MAX_MOBS
#define SVK_MAX_SURFACES  SVK_ID_MAX_SURFACES
#define SVK_MAX_DXCONTEXTS SVK_ID_MAX_DXCONTEXTS
#define SVK_MAX_STS       1

/* ------------------------------------------------------------------ */
/* Physically contiguous memory                                        */
/* ------------------------------------------------------------------ */

PVOID svk_alloc_contig(SIZE_T size, PHYSICAL_ADDRESS *pa)
{
    PHYSICAL_ADDRESS low, high, boundary;
    PVOID va;
    low.QuadPart = 0;
    high.QuadPart = -1;
    boundary.QuadPart = 0;
    va = MmAllocateContiguousMemorySpecifyCache(size, low, high, boundary, MmCached);
    if (va) {
        RtlZeroMemory(va, size);
        *pa = MmGetPhysicalAddress(va);
    }
    return va;
}

void svk_free_contig(PVOID va)
{
    if (va)
        MmFreeContiguousMemory(va);
}

/* ------------------------------------------------------------------ */
/* Object ids: 1..max-1 (0 stays unused), recycled                     */
/* ------------------------------------------------------------------ */

ULONG svk_id_get(SVK_ADAPTER *a, ULONG *map, ULONG max)
{
    KIRQL irql = svk_lock(&a->IdLock);
    ULONG id, k, w;
    /* word-wise scan from a moving start (the tables hold up to 32768 ids) */
    static ULONG hint[3];
    ULONG *h = &hint[map == a->SidMap ? 0 : map == a->MobMap ? 1 : 2];
    for (k = 0; k < max / 32; k++) {
        w = (*h + k) % (max / 32);
        if (map[w] != 0xffffffffu) {
            for (id = w * 32; id < w * 32 + 32; id++) {
                if (id != 0 && (map[id / 32] & (1u << (id % 32))) == 0) {
                    map[id / 32] |= 1u << (id % 32);
                    *h = w;
                    svk_unlock(&a->IdLock, irql);
                    return id;
                }
            }
        }
    }
    svk_unlock(&a->IdLock, irql);
    SVK_LOG_FEW(10, "ids: none left below %u\n", max);
    return 0;
}

void svk_id_put(SVK_ADAPTER *a, ULONG *map, ULONG max, ULONG id)
{
    KIRQL irql;
    if (id == 0 || id >= max)
        return;
    irql = svk_lock(&a->IdLock);
    map[id / 32] &= ~(1u << (id % 32));
    svk_unlock(&a->IdLock, irql);
}

/* ------------------------------------------------------------------ */
/* Command buffers                                                     */
/* ------------------------------------------------------------------ */

/*
 * Command buffers are a ring of SVK_CB_SLOTS buffers (header + commands
 * each). vmvga copies the commands when the buffer is submitted, queues it
 * (at most SVGA_CB_MAX_QUEUED_PER_CONTEXT per context), runs the queue in
 * order on its own time and writes `status` into our header last.
 *
 *   svk_cb_submit(..., wait = TRUE)   submit and spin until done (set-up paths)
 *   svk_cb_submit(..., wait = FALSE)  submit and return (rendering): the
 *                                     scheduler fence of the DMA buffer is
 *                                     attached to its last command buffer
 *                                     (svk_cb_fence) and reported when the
 *                                     device finishes it (svk_cb_poll, from
 *                                     the command-buffer interrupt's DPC,
 *                                     the next submission or a backup timer).
 *
 * Until 2026-12-03 every buffer was waited for in SubmitCommand at
 * DISPATCH_LEVEL: 25-35% of the guest's wall time (doc finding 34).
 */
static SVGACBHeader *slot_hdr(SVK_ADAPTER *a, ULONG i)
{
    return (SVGACBHeader *)a->Cb[i].Va;
}

/* Retire finished buffers from the tail (CbLock held). Returns the newest fence they carried (0: none). */
static UINT cb_retire(SVK_ADAPTER *a)
{
    UINT fence = 0;
    while (a->CbBusy) {
        SVK_CBSLOT *t = &a->Cb[a->CbTail];
        volatile SVGACBHeader *h = slot_hdr(a, a->CbTail);
        ULONG st = h->status;
        if (st == SVGA_CB_STATUS_NONE)
            break;
        if (st != SVGA_CB_STATUS_COMPLETED)
            SVK_LOG_FEW(40, "cb %llu: status %u error offset %u len %u (cid %u, async)\n", h->id, st,
                        h->errorOffset, h->length, h->dxContext);
        if (t->Fence)
            fence = t->Fence;
        t->Fence = 0;
        a->CbTail = (a->CbTail + 1) % SVK_CB_SLOTS;
        a->CbBusy--;
    }
    return fence;
}

/* Report a fence that the device finished (CbLock held: fences stay in order). */
static void cb_signal(SVK_ADAPTER *a, UINT fence, BOOLEAN fromDpc)
{
    if (fence == 0)
        return;
    svk_complete_fence_ex(a, fence, !fromDpc);
}

/* Poll the ring (DPC, timer, submissions): report what finished. */
void svk_cb_poll(SVK_ADAPTER *a, BOOLEAN fromDpc)
{
    KIRQL irql;
    if (a->CbBusy == 0 || a->Cb[0].Va == NULL)
        return;
    KeAcquireSpinLock(&a->CbLock, &irql);
    cb_signal(a, cb_retire(a), fromDpc);
    KeReleaseSpinLock(&a->CbLock, irql);
}

/* Spin until slot i is done (CbLock held). */
static NTSTATUS cb_wait_slot(SVK_ADAPTER *a, ULONG i)
{
    volatile SVGACBHeader *h = slot_hdr(a, i);
    ULONG spins;
    static LONGLONG busy, t_last;
    static ULONG n;
    LARGE_INTEGER f, t0 = KeQueryPerformanceCounter(&f), t1;
    NTSTATUS st = STATUS_SUCCESS;
    for (spins = 0; h->status == SVGA_CB_STATUS_NONE; spins++) {
        if (spins > 2000000) {          /* ~2 s */
            SVK_LOG("cb %llu: no completion\n", h->id);
            st = STATUS_IO_TIMEOUT;
            break;
        }
        KeStallExecutionProcessor(1);
    }
    t1 = KeQueryPerformanceCounter(NULL);
    busy += t1.QuadPart - t0.QuadPart;
    n++;
    if (t_last == 0)
        t_last = t1.QuadPart;
    if (t1.QuadPart - t_last > 2 * f.QuadPart) {
        SVK_LOG("cb timing: %lu waits, %lu ms waiting in %lu ms (%lu submitted async), %ld surfaces\n", n,
                (ULONG)(busy * 1000 / f.QuadPart), (ULONG)((t1.QuadPart - t_last) * 1000 / f.QuadPart),
                a->CbAsyncCount, a->LiveSurfaces);
        busy = 0;
        n = 0;
        a->CbAsyncCount = 0;
        t_last = t1.QuadPart;
    }
    return st;
}

NTSTATUS svk_cb_submit_ex(SVK_ADAPTER *a, const void *cmds, ULONG bytes, ULONG cid, ULONG *errOffset, BOOLEAN wait)
{
    SVGACBHeader *h;
    KIRQL irql, cbIrql;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG i;
    UINT fence;

    if (a->Cb[0].Va == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (bytes == 0 || bytes > SVK_CB_SIZE - sizeof(SVGACBHeader) || (bytes & 3))
        return STATUS_INVALID_PARAMETER;

    /* callers run at PASSIVE (allocation, context set-up) or DISPATCH (SubmitCommand) */
    KeAcquireSpinLock(&a->CbLock, &cbIrql);
    fence = cb_retire(a);
    if (a->CbBusy == SVK_CB_SLOTS) {
        /* ring full: wait for the oldest */
        cb_wait_slot(a, a->CbTail);
        {
            UINT f2 = cb_retire(a);
            if (f2)
                fence = f2;
        }
        if (a->CbBusy == SVK_CB_SLOTS) {
            /* the device lost it: drop the slot so we don't hang */
            a->CbTail = (a->CbTail + 1) % SVK_CB_SLOTS;
            a->CbBusy--;
        }
    }
    cb_signal(a, fence, FALSE);
    i = a->CbHead;
    h = slot_hdr(a, i);
    RtlZeroMemory(h, sizeof(*h));
    RtlCopyMemory((PUCHAR)h + sizeof(SVGACBHeader), cmds, bytes);
    h->status = SVGA_CB_STATUS_NONE;
    h->id = ++a->CbSeq;
    /* async buffers interrupt on completion (if we have the interrupt) */
    h->flags = (wait || !a->CbIrq) ? SVGA_CB_FLAG_NO_IRQ : 0;
    h->length = bytes;
    h->ptr.pa = (ULONGLONG)a->Cb[i].Pa.QuadPart + sizeof(SVGACBHeader);
    if (cid != SVGA3D_INVALID_ID) {
        h->flags |= SVGA_CB_FLAG_DX_CONTEXT;
        h->dxContext = cid;
    }
    a->Cb[i].Fence = 0;
    a->CbHead = (i + 1) % SVK_CB_SLOTS;
    a->CbBusy++;
    KeMemoryBarrier();

    irql = svk_lock(&a->RegLock);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), SVGA_REG_COMMAND_HIGH);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT), (ULONG)((ULONGLONG)a->Cb[i].Pa.QuadPart >> 32));
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), SVGA_REG_COMMAND_LOW);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT),
                     (ULONG)a->Cb[i].Pa.QuadPart | SVGA_CB_CONTEXT_0);
    svk_unlock(&a->RegLock, irql);

    if (h->status == SVGA_CB_STATUS_QUEUE_FULL)
        SVK_LOG_FEW(20, "cb %llu: queue full (%lu busy)\n", h->id, a->CbBusy);
    if (wait) {
        st = cb_wait_slot(a, i);
        if (h->status != SVGA_CB_STATUS_COMPLETED && st == STATUS_SUCCESS) {
            SVK_LOG("cb %llu: status %u error offset %u len %u (cid %u)\n", h->id, h->status, h->errorOffset,
                    bytes, cid);
            if (errOffset)
                *errOffset = h->errorOffset;
            st = STATUS_UNSUCCESSFUL;
        }
        /* the device runs the queue in order: everything before it is done too */
        cb_signal(a, cb_retire(a), FALSE);
    } else {
        a->CbAsyncCount++;
    }
    KeReleaseSpinLock(&a->CbLock, cbIrql);
    return st;
}

NTSTATUS svk_cb_submit(SVK_ADAPTER *a, const void *cmds, ULONG bytes, ULONG cid, ULONG *errOffset)
{
    return svk_cb_submit_ex(a, cmds, bytes, cid, errOffset, TRUE);
}

/*
 * The DMA buffer with scheduler fence `fence` has been handed to the device:
 * report it now if nothing is in flight, else when the newest buffer is done.
 */
void svk_cb_fence(SVK_ADAPTER *a, UINT fence)
{
    KIRQL irql;
    if (a->Cb[0].Va == NULL) {
        svk_complete_fence(a, fence, FALSE, 0);
        return;
    }
    KeAcquireSpinLock(&a->CbLock, &irql);
    cb_signal(a, cb_retire(a), FALSE);
    if (a->CbBusy == 0)
        svk_complete_fence(a, fence, FALSE, 0);
    else
        a->Cb[(a->CbHead + SVK_CB_SLOTS - 1) % SVK_CB_SLOTS].Fence = fence;
    KeReleaseSpinLock(&a->CbLock, irql);
}

/* Wait until the device has run everything submitted (CPU access to what it uses: blits, paging, preemption). */
void svk_cb_drain(SVK_ADAPTER *a)
{
    KIRQL irql;
    if (a->Cb[0].Va == NULL || a->CbBusy == 0)
        return;
    KeAcquireSpinLock(&a->CbLock, &irql);
    while (a->CbBusy) {
        if (!NT_SUCCESS(cb_wait_slot(a, (a->CbHead + SVK_CB_SLOTS - 1) % SVK_CB_SLOTS)))
            break;
        cb_signal(a, cb_retire(a), FALSE);
    }
    KeReleaseSpinLock(&a->CbLock, irql);
}

/* Append one SVGA3D command (id + body) to a small command stream. */
typedef struct _SVK_CMDS {
    UCHAR Buf[1024];
    ULONG Used;
} SVK_CMDS;

static void *cmd_put(SVK_CMDS *c, ULONG id, ULONG bodySize)
{
    SVGA3dCmdHeader *hdr;
    if (c->Used + sizeof(*hdr) + bodySize > sizeof(c->Buf))
        return NULL;
    hdr = (SVGA3dCmdHeader *)(c->Buf + c->Used);
    hdr->id = id;
    hdr->size = bodySize;
    c->Used += sizeof(*hdr) + bodySize;
    RtlZeroMemory(hdr + 1, bodySize);
    return hdr + 1;
}

/* ------------------------------------------------------------------ */
/* Object tables                                                       */
/* ------------------------------------------------------------------ */

static NTSTATUS set_otable(SVK_ADAPTER *a, SVK_CMDS *c, SVGAOTableType type, ULONG entrySize, ULONG count)
{
    SVGA3dCmdSetOTableBase64 *b;
    SIZE_T size = ROUND_TO_PAGES((SIZE_T)entrySize * count);
    PHYSICAL_ADDRESS pa;
    PVOID va = svk_alloc_contig(size, &pa);
    if (va == NULL)
        return STATUS_NO_MEMORY;
    a->OTable[type] = va;
    b = cmd_put(c, SVGA_3D_CMD_SET_OTABLE_BASE64, sizeof(*b));
    if (b == NULL)
        return STATUS_BUFFER_OVERFLOW;
    b->type = type;
    b->baseAddress = (PPN64)((ULONGLONG)pa.QuadPart >> PAGE_SHIFT);
    b->sizeInBytes = (ULONG)size;
    b->validSizeInBytes = 0;
    b->ptDepth = SVGA3D_MOBFMT_RANGE;
    return STATUS_SUCCESS;
}

NTSTATUS svk_gb_init(SVK_ADAPTER *a)
{
    SVK_CMDS c;
    NTSTATUS st;
    ULONG need = SVGA_CAP_COMMAND_BUFFERS | SVGA_CAP_GBOBJECTS | SVGA_CAP_DX;

    if ((a->Caps & need) != need) {
        SVK_LOG("gb: device has no DX path (caps 0x%08x): 2D only\n", a->Caps);
        return STATUS_NOT_SUPPORTED;
    }
    KeInitializeSpinLock(&a->CbLock);
    KeInitializeSpinLock(&a->IdLock);
    RtlZeroMemory(a->SidMap, sizeof(a->SidMap));
    RtlZeroMemory(a->MobMap, sizeof(a->MobMap));
    RtlZeroMemory(a->CidMap, sizeof(a->CidMap));
    /* vmvga ignores command buffers (other than device-context ones) while the
       device is disabled; StartDevice runs before the first mode set. */
    svk_reg_write(a, SVGA_REG_ENABLE, SVGA_REG_ENABLE_ENABLE);
    {
        ULONG i;
        for (i = 0; i < SVK_CB_SLOTS; i++) {
            a->Cb[i].Va = svk_alloc_contig(SVK_CB_SIZE, &a->Cb[i].Pa);
            if (a->Cb[i].Va == NULL)
                return STATUS_NO_MEMORY;
        }
        a->CbHead = a->CbTail = a->CbBusy = 0;
    }

    RtlZeroMemory(&c, sizeof(c));
    st = set_otable(a, &c, SVGA_OTABLE_MOB, sizeof(SVGAOTableMobEntry), SVK_MAX_MOBS);
    if (NT_SUCCESS(st))
        st = set_otable(a, &c, SVGA_OTABLE_SURFACE, sizeof(SVGAOTableSurfaceEntry), SVK_MAX_SURFACES);
    if (NT_SUCCESS(st))
        st = set_otable(a, &c, SVGA_OTABLE_SCREENTARGET, sizeof(SVGAOTableScreenTargetEntry), SVK_MAX_STS);
    if (NT_SUCCESS(st))
        st = set_otable(a, &c, SVGA_OTABLE_DXCONTEXT, sizeof(SVGAOTableDXContextEntry), SVK_MAX_DXCONTEXTS);
    if (NT_SUCCESS(st))
        st = svk_cb_submit(a, c.Buf, c.Used, SVGA3D_INVALID_ID, NULL);
    SVK_LOG("gb: object tables 0x%x\n", st);
    if (!NT_SUCCESS(st))
        return st;

    /* Self-test: a DX context can be defined and destroyed. */
    RtlZeroMemory(&c, sizeof(c));
    ((SVGA3dCmdDXDefineContext *)cmd_put(&c, SVGA_3D_CMD_DX_DEFINE_CONTEXT,
                                         sizeof(SVGA3dCmdDXDefineContext)))->cid = 0;
    ((SVGA3dCmdDXDestroyContext *)cmd_put(&c, SVGA_3D_CMD_DX_DESTROY_CONTEXT,
                                          sizeof(SVGA3dCmdDXDestroyContext)))->cid = 0;
    st = svk_cb_submit(a, c.Buf, c.Used, SVGA3D_INVALID_ID, NULL);
    SVK_LOG("gb: DX context define/destroy self-test 0x%x\n", st);
    a->GbReady = NT_SUCCESS(st);
    return st;
}

void svk_gb_shutdown(SVK_ADAPTER *a)
{
    ULONG i;
    /* The device keeps pointers to the tables: only free once it is reset. */
    a->GbReady = FALSE;
    for (i = 0; i < SVK_CB_SLOTS; i++) {
        svk_free_contig(a->Cb[i].Va);
        a->Cb[i].Va = NULL;
    }
    a->CbBusy = 0;
    for (i = 0; i < ARRAYSIZE(a->OTable); i++) {
        svk_free_contig(a->OTable[i]);
        a->OTable[i] = NULL;
    }
}
