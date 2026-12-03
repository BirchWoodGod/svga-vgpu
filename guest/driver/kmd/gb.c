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

#define SVK_CB_COUNT 8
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
 * Submit `bytes` of SVGA3D commands and wait for the device. cid is a DX
 * context id (SVGA3D_INVALID_ID for none). Milestone 2 is synchronous: one
 * buffer at a time, completion polled in the header (vmvga runs command
 * buffers asynchronously and writes `status` last).
 */
NTSTATUS svk_cb_submit(SVK_ADAPTER *a, const void *cmds, ULONG bytes, ULONG cid, ULONG *errOffset)
{
    SVGACBHeader *h;
    KIRQL irql, cbIrql;
    ULONG spins;
    NTSTATUS st = STATUS_SUCCESS;

    if (a->CbVa == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (bytes == 0 || bytes > SVK_CB_SIZE - sizeof(SVGACBHeader) || (bytes & 3))
        return STATUS_INVALID_PARAMETER;

    /* callers run at PASSIVE (allocation, context set-up) or DISPATCH (SubmitCommand) */
    KeAcquireSpinLock(&a->CbLock, &cbIrql);
    h = (SVGACBHeader *)a->CbVa;
    RtlZeroMemory(h, sizeof(*h));
    RtlCopyMemory((PUCHAR)a->CbVa + sizeof(SVGACBHeader), cmds, bytes);
    h->status = SVGA_CB_STATUS_NONE;
    h->id = ++a->CbSeq;
    h->flags = SVGA_CB_FLAG_NO_IRQ;
    h->length = bytes;
    h->ptr.pa = (ULONGLONG)a->CbPa.QuadPart + sizeof(SVGACBHeader);
    if (cid != SVGA3D_INVALID_ID) {
        h->flags |= SVGA_CB_FLAG_DX_CONTEXT;
        h->dxContext = cid;
    }
    KeMemoryBarrier();

    irql = svk_lock(&a->RegLock);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), SVGA_REG_COMMAND_HIGH);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT), (ULONG)((ULONGLONG)a->CbPa.QuadPart >> 32));
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), SVGA_REG_COMMAND_LOW);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT),
                     (ULONG)a->CbPa.QuadPart | SVGA_CB_CONTEXT_0);
    svk_unlock(&a->RegLock, irql);

    {
        static LONGLONG busy, t_last;
        static ULONG n;
        LARGE_INTEGER f, t0 = KeQueryPerformanceCounter(&f), t1;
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
            SVK_LOG("cb timing: %lu buffers, %lu ms waiting in %lu ms\n", n, (ULONG)(busy * 1000 / f.QuadPart),
                    (ULONG)((t1.QuadPart - t_last) * 1000 / f.QuadPart));
            busy = 0;
            n = 0;
            t_last = t1.QuadPart;
        }
    }
    for (spins = 0; 0 && h->status == SVGA_CB_STATUS_NONE; spins++) {
        if (spins > 2000000) {          /* ~2 s */
            SVK_LOG("cb %llu: no completion\n", h->id);
            st = STATUS_IO_TIMEOUT;
            break;
        }
        KeStallExecutionProcessor(1);
    }
    if (h->status != SVGA_CB_STATUS_COMPLETED && st == STATUS_SUCCESS) {
        SVK_LOG("cb %llu: status %u error offset %u len %u (cid %u)\n", h->id, h->status, bytes,
                h->errorOffset, cid);
        if (errOffset)
            *errOffset = h->errorOffset;
        st = STATUS_UNSUCCESSFUL;
    }
    KeReleaseSpinLock(&a->CbLock, cbIrql);
    return st;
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
    a->CbVa = svk_alloc_contig(SVK_CB_SIZE, &a->CbPa);
    if (a->CbVa == NULL)
        return STATUS_NO_MEMORY;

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
    svk_free_contig(a->CbVa);
    a->CbVa = NULL;
    for (i = 0; i < ARRAYSIZE(a->OTable); i++) {
        svk_free_contig(a->OTable[i]);
        a->OTable[i] = NULL;
    }
}
