/*
 * The DX (VGPU10) path: guest-backed surfaces for D3D resources, one DX
 * context per D3D context, and execution of the UMD's SVGA3D command streams.
 *
 * Memory: every D3D resource is an allocation in the VRAM segment. Its MOB
 * covers the allocation's current VRAM range (RANGE format, i.e. physically
 * contiguous) and is (re)defined and bound to the surface whenever the
 * allocation is used at a new address. Command buffers run synchronously.
 *
 * Protocol facts from svga3d_*.h (Mesa, MIT) and our vmvga device code.
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"
#include "svga3d_reg.h"

#define SVK_COTABLE_BYTES (64 * 1024)

typedef struct _SVK_CMDBUF {
    UCHAR *Buf;
    ULONG Used;
    ULONG Cap;
} SVK_CMDBUF;

static void *put(SVK_CMDBUF *c, ULONG id, ULONG body)
{
    SVGA3dCmdHeader *h;
    if (c->Used + sizeof(*h) + body > c->Cap)
        return NULL;
    h = (SVGA3dCmdHeader *)(c->Buf + c->Used);
    h->id = id;
    h->size = body;
    RtlZeroMemory(h + 1, body);
    c->Used += sizeof(*h) + body;
    return h + 1;
}

static NTSTATUS run(SVK_ADAPTER *a, SVK_CMDBUF *c, ULONG cid)
{
    NTSTATUS st = STATUS_SUCCESS;
    if (c->Used)
        st = svk_cb_submit(a, c->Buf, c->Used, cid, NULL);
    c->Used = 0;
    return st;
}

/* rendering: queue without waiting (gb.c) */
static void run_async(SVK_ADAPTER *a, SVK_CMDBUF *c, ULONG cid)
{
    if (c->Used)
        svk_cb_submit_ex(a, c->Buf, c->Used, cid, NULL, a->CbSync);
    c->Used = 0;
}

static void free_mobid(SVK_ADAPTER *a, ULONG id)
{
    svk_id_put(a, a->MobMap, SVK_ID_MAX_MOBS, id);
}

static ULONG new_mobid(SVK_ADAPTER *a)
{
    return svk_id_get(a, a->MobMap, SVK_ID_MAX_MOBS);
}

/* DEFINE_GB_MOB64 over physically contiguous memory */
static void put_mob(SVK_CMDBUF *c, ULONG mobid, ULONGLONG pa, ULONG size)
{
    SVGA3dCmdDefineGBMob64 *m = put(c, SVGA_3D_CMD_DEFINE_GB_MOB64, sizeof(*m));
    if (m) {
        m->mobid = mobid;
        m->ptDepth = SVGA3D_MOBFMT_RANGE;
        m->base = pa >> PAGE_SHIFT;
        m->sizeInBytes = size;
    }
}

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */
/* ------------------------------------------------------------------ */

NTSTATUS svk_dx_define_surface(SVK_ADAPTER *a, SVK_ALLOCATION *alloc)
{
    UCHAR buf[256];
    SVK_CMDBUF c = { buf, 0, sizeof(buf) };
    SVGA3dCmdDefineGBSurface_v2 *d;
    NTSTATUS st;

    if (!a->GbReady)
        return STATUS_DEVICE_NOT_READY;
    alloc->Sid = svk_id_get(a, a->SidMap, SVK_ID_MAX_SURFACES);
    alloc->MobId = new_mobid(a);
    if (alloc->Sid == 0 || alloc->MobId == 0) {
        svk_id_put(a, a->SidMap, SVK_ID_MAX_SURFACES, alloc->Sid);
        free_mobid(a, alloc->MobId);
        alloc->Sid = alloc->MobId = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    alloc->BoundAddress = 0;
    d = put(&c, SVGA_3D_CMD_DEFINE_GB_SURFACE_V2, sizeof(*d));
    d->sid = alloc->Sid;
    d->surfaceFlags = (SVGA3dSurface1Flags)alloc->Info.SurfaceFlags;
    d->format = (SVGA3dSurfaceFormat)alloc->Info.SvgaFormat;
    d->numMipLevels = alloc->Info.MipLevels ? alloc->Info.MipLevels : 1;
    d->multisampleCount = alloc->Info.SampleCount > 1 ? alloc->Info.SampleCount : 0;
    d->autogenFilter = SVGA3D_TEX_FILTER_NONE;
    d->size.width = alloc->Info.Width;
    d->size.height = alloc->Info.Height ? alloc->Info.Height : 1;
    d->size.depth = alloc->Info.Depth ? alloc->Info.Depth : 1;
    d->arraySize = alloc->Info.ArraySize > 1 ? alloc->Info.ArraySize : 0;
    /* queued, not waited for: commands that use the surface come after it in
       the device's in-order queue (Chupathingy makes and frees ~10 a frame) */
    run_async(a, &c, SVGA3D_INVALID_ID);
    InterlockedIncrement(&a->LiveSurfaces);
    st = STATUS_SUCCESS;
    if (!NT_SUCCESS(st))
        SVK_LOG_FEW(200, "dx: surface sid %u fmt %u %ux%ux%u mips %u array %u ms %u flags 0x%llx size 0x%x FAILED 0x%x\n",
                    alloc->Sid, alloc->Info.SvgaFormat, alloc->Info.Width, alloc->Info.Height, alloc->Info.Depth,
                    alloc->Info.MipLevels, alloc->Info.ArraySize, alloc->Info.SampleCount,
                    alloc->Info.SurfaceFlags, alloc->Info.Size, st);
    else
        SVK_LOG_FEW(40, "dx: surface sid %u fmt %u %ux%u flags 0x%llx size 0x%x -> 0x%x\n", alloc->Sid,
                alloc->Info.SvgaFormat, alloc->Info.Width, alloc->Info.Height,
                alloc->Info.SurfaceFlags, alloc->Info.Size, st);
    return st;
}

void svk_dx_destroy_surface(SVK_ADAPTER *a, SVK_ALLOCATION *alloc)
{
    UCHAR buf[128];
    SVK_CMDBUF c = { buf, 0, sizeof(buf) };
    if (!a->GbReady || alloc->Sid == 0)
        return;
    ((SVGA3dCmdDestroyGBSurface *)put(&c, SVGA_3D_CMD_DESTROY_GB_SURFACE, sizeof(SVGA3dCmdDestroyGBSurface)))->sid = alloc->Sid;
    if (alloc->BoundAddress)
        ((SVGA3dCmdDestroyGBMob *)put(&c, SVGA_3D_CMD_DESTROY_GB_MOB, sizeof(SVGA3dCmdDestroyGBMob)))->mobid = alloc->MobId;
    run_async(a, &c, SVGA3D_INVALID_ID);  /* after every queued use of it */
    InterlockedDecrement(&a->LiveSurfaces);
    svk_id_put(a, a->SidMap, SVK_ID_MAX_SURFACES, alloc->Sid);
    free_mobid(a, alloc->MobId);
    alloc->Sid = alloc->MobId = 0;
    alloc->BoundAddress = 0;
}

/* Make sure the surface's MOB covers its current VRAM range. */
static void bind_surface(SVK_CMDBUF *c, SVK_ALLOCATION *alloc, ULONGLONG addr)
{
    SVGA3dCmdBindGBSurface *b;
    if (alloc->Sid == 0 || addr == 0 || alloc->BoundAddress == addr)
        return;
    if (alloc->BoundAddress)
        ((SVGA3dCmdDestroyGBMob *)put(c, SVGA_3D_CMD_DESTROY_GB_MOB, sizeof(SVGA3dCmdDestroyGBMob)))->mobid = alloc->MobId;
    put_mob(c, alloc->MobId, addr, (ULONG)ROUND_TO_PAGES(alloc->Info.Size));
    b = put(c, SVGA_3D_CMD_BIND_GB_SURFACE, sizeof(*b));
    if (b) {
        b->sid = alloc->Sid;
        b->mobid = alloc->MobId;
    }
    SVK_LOG_FIRST(40, "dx: bind sid %u mob %u at 0x%llx\n", alloc->Sid, alloc->MobId, addr);
    alloc->BoundAddress = addr;
}

/* ------------------------------------------------------------------ */
/* DX contexts                                                         */
/* ------------------------------------------------------------------ */

NTSTATUS svk_dx_create_context(SVK_ADAPTER *a, SVK_CONTEXT *ctx)
{
    UCHAR buf[1024];
    SVK_CMDBUF c = { buf, 0, sizeof(buf) };
    PHYSICAL_ADDRESS pa;
    ULONG i, cid = svk_id_get(a, a->CidMap, SVK_ID_MAX_DXCONTEXTS);
    NTSTATUS st;
    SVGA3dCmdDXBindContext *bc;

    SVK_LOG_FEW(40, "dx: create context (cid %u)\n", cid);
    if (cid == 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    ctx->ShaderMobs = NULL;
    ((SVGA3dCmdDXDefineContext *)put(&c, SVGA_3D_CMD_DX_DEFINE_CONTEXT, sizeof(SVGA3dCmdDXDefineContext)))->cid = cid;

    ctx->CtxMob = svk_alloc_contig(ROUND_TO_PAGES(sizeof(SVGADXContextMobFormat)), &pa);
    if (ctx->CtxMob == NULL) {
        SVK_LOG("dx: no memory for the context MOB\n");
        return STATUS_NO_MEMORY;
    }
    ctx->CtxMobId = new_mobid(a);
    put_mob(&c, ctx->CtxMobId, (ULONGLONG)pa.QuadPart, (ULONG)ROUND_TO_PAGES(sizeof(SVGADXContextMobFormat)));
    bc = put(&c, SVGA_3D_CMD_DX_BIND_CONTEXT, sizeof(*bc));
    bc->cid = cid;
    bc->mobid = ctx->CtxMobId;
    bc->validContents = 0;

    for (i = 0; i < SVGA_COTABLE_MAX; i++) {
        SVGA3dCmdDXSetCOTable *t;
        ctx->CoTable[i] = svk_alloc_contig(SVK_COTABLE_BYTES, &pa);
        if (ctx->CoTable[i] == NULL) {
            SVK_LOG("dx: no memory for cotable %u\n", i);
            return STATUS_NO_MEMORY;
        }
        ctx->CoTableMob[i] = new_mobid(a);
        put_mob(&c, ctx->CoTableMob[i], (ULONGLONG)pa.QuadPart, SVK_COTABLE_BYTES);
        t = put(&c, SVGA_3D_CMD_DX_SET_COTABLE, sizeof(*t));
        t->cid = cid;
        t->mobid = ctx->CoTableMob[i];
        t->type = (SVGACOTableType)i;
        t->validSizeInBytes = 0;
    }
    st = run(a, &c, SVGA3D_INVALID_ID);
    SVK_LOG_FEW(100, "dx: context cid %u -> 0x%x\n", cid, st);
    if (NT_SUCCESS(st))
        ctx->Cid = cid;
    else
        svk_id_put(a, a->CidMap, SVK_ID_MAX_DXCONTEXTS, cid);
    return st;
}

void svk_dx_destroy_context(SVK_ADAPTER *a, SVK_CONTEXT *ctx)
{
    UCHAR buf[64];
    SVK_CMDBUF c = { buf, 0, sizeof(buf) };
    ULONG i;
    if (ctx->Cid == SVGA3D_INVALID_ID || ctx->Cid == 0)
        return;
    ((SVGA3dCmdDXDestroyContext *)put(&c, SVGA_3D_CMD_DX_DESTROY_CONTEXT, sizeof(SVGA3dCmdDXDestroyContext)))->cid = ctx->Cid;
    run(a, &c, SVGA3D_INVALID_ID);
    /* then its MOBs (context, cotables, shader code) and their memory */
    for (i = 0; i <= SVGA_COTABLE_MAX; i++) {
        ULONG id = i < SVGA_COTABLE_MAX ? ctx->CoTableMob[i] : ctx->CtxMobId;
        PVOID *mem = i < SVGA_COTABLE_MAX ? &ctx->CoTable[i] : &ctx->CtxMob;
        if (id) {
            ((SVGA3dCmdDestroyGBMob *)put(&c, SVGA_3D_CMD_DESTROY_GB_MOB, sizeof(SVGA3dCmdDestroyGBMob)))->mobid = id;
            run(a, &c, SVGA3D_INVALID_ID);
            free_mobid(a, id);
        }
        if (*mem) {
            svk_free_contig(*mem);
            *mem = NULL;
        }
        if (i < SVGA_COTABLE_MAX)
            ctx->CoTableMob[i] = 0;
        else
            ctx->CtxMobId = 0;
    }
    while (ctx->ShaderMobs) {
        SVK_SHADER_MOB *m = ctx->ShaderMobs;
        ctx->ShaderMobs = m->Next;
        ((SVGA3dCmdDestroyGBMob *)put(&c, SVGA_3D_CMD_DESTROY_GB_MOB, sizeof(SVGA3dCmdDestroyGBMob)))->mobid = m->MobId;
        run(a, &c, SVGA3D_INVALID_ID);
        free_mobid(a, m->MobId);
        svk_free_contig(m->Mem);
        ExFreePoolWithTag(m, SVK_POOL_TAG);
    }
    svk_id_put(a, a->CidMap, SVK_ID_MAX_DXCONTEXTS, ctx->Cid);
    ctx->Cid = SVGA3D_INVALID_ID;
}

/* ------------------------------------------------------------------ */
/* Render: UMD command buffer -> DMA buffer                            */
/* ------------------------------------------------------------------ */

NTSTATUS APIENTRY SvkRenderDx(const HANDLE hContext, DXGKARG_RENDER *pArg)
{
    svk_tl("render", pArg->CommandLength, 0);
    /* Windows 7 passes the device here, not the context: accept both. */
    SVK_CONTEXT *ctx = hContext;
    SVK_DXSTREAM_HDR *h = pArg->pDmaBuffer;
    SVK_DXREF *refs;
    UCHAR *cmds;
    ULONG need, i;

    if (ctx && ctx->Magic == SVK_DEVICE_MAGIC) {
        /*
         * Not multi-engine aware: Windows 7 gives each device one implicit
         * context (no DxgkDdiCreateContext) and passes the device here.
         * Its DX context is created on the first render.
         */
        SVK_DEVICE *dev = (SVK_DEVICE *)hContext;
        if (dev->DxContext == NULL && dev->Adapter->GbReady) {
            SVK_CONTEXT *c = ExAllocatePoolWithTag(NonPagedPool, sizeof(*c), SVK_POOL_TAG);
            if (c) {
                RtlZeroMemory(c, sizeof(*c));
                c->Magic = SVK_CONTEXT_MAGIC;
                c->Device = dev;
                c->Cid = SVGA3D_INVALID_ID;
                if (NT_SUCCESS(svk_dx_create_context(dev->Adapter, c)))
                    dev->DxContext = c;
                else
                    ExFreePoolWithTag(c, SVK_POOL_TAG);
            }
        }
        ctx = dev->DxContext;
    } else if (ctx && ctx->Magic != SVK_CONTEXT_MAGIC) {
        ctx = NULL;
    }
    need = sizeof(*h) + pArg->AllocationListSize * sizeof(SVK_DXREF) + pArg->CommandLength;
    if (pArg->DmaSize < need)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;   /* our DMA buffers are sized for it */

    h->Hdr.Op = SVK_OP_DXSTREAM;
    h->Hdr.Size = need;
    h->Context = ctx;
    h->NumRefs = pArg->AllocationListSize;
    h->CmdBytes = pArg->CommandLength;
    refs = (SVK_DXREF *)(h + 1);
    cmds = (UCHAR *)(refs + h->NumRefs);

    for (i = 0; i < h->NumRefs; i++) {
        const DXGK_ALLOCATIONLIST *al = &pArg->pAllocationList[i];
        refs[i].Alloc = al->hDeviceSpecificAllocation;
        refs[i].Address = al->SegmentId ? (ULONGLONG)al->PhysicalAddress.QuadPart : 0;
    }
    RtlCopyMemory(cmds, pArg->pCommand, pArg->CommandLength);

    /* surface ids: the UMD put a patch location wherever one goes */
    for (i = 0; i < pArg->PatchLocationListInSize; i++) {
        const D3DDDI_PATCHLOCATIONLIST *pl = &pArg->pPatchLocationListIn[i];
        SVK_ALLOCATION *alloc;
        if (pl->AllocationIndex >= h->NumRefs || pl->PatchOffset + 4 > pArg->CommandLength)
            continue;
        alloc = refs[pl->AllocationIndex].Alloc;
        *(ULONG UNALIGNED *)(cmds + pl->PatchOffset) = alloc ? alloc->Sid : SVGA3D_INVALID_ID;
    }

    /* Nothing for the memory manager to patch: one location per allocation
       keeps it aware that the buffer references them. */
    for (i = 0; i < h->NumRefs && i < pArg->PatchLocationListOutSize; i++) {
        RtlZeroMemory(&pArg->pPatchLocationListOut[i], sizeof(pArg->pPatchLocationListOut[i]));
        pArg->pPatchLocationListOut[i].AllocationIndex = i;
        pArg->pPatchLocationListOut[i].PatchOffset =
            (UINT)((UCHAR *)&refs[i].Address - (UCHAR *)h);
    }
    pArg->pPatchLocationListOut += i;
    pArg->pDmaBuffer = (UCHAR *)pArg->pDmaBuffer + need;
    SVK_LOG_FIRST(10, "Render: %u bytes, %u allocations, %u sid patches\n", pArg->CommandLength,
                  h->NumRefs, pArg->PatchLocationListInSize);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Execution                                                           */
/* ------------------------------------------------------------------ */

static void upload_shader(SVK_ADAPTER *a, SVK_CONTEXT *ctx, const SVK_UCMD_SHADER_BODY *b)
{
    UCHAR buf[256];
    SVK_CMDBUF c = { buf, 0, sizeof(buf) };
    PHYSICAL_ADDRESS pa;
    SVGA3dCmdDXDefineShader *d;
    SVGA3dCmdDXBindShader *bs;
    ULONG mobid, size = (ULONG)ROUND_TO_PAGES(b->Bytes);
    PVOID mem = svk_alloc_contig(size, &pa);
    NTSTATUS st;

    if (mem == NULL)
        return;
    RtlCopyMemory(mem, b + 1, b->Bytes);
    mobid = new_mobid(a);
    {
        SVK_SHADER_MOB *m = ExAllocatePoolWithTag(NonPagedPool, sizeof(*m), SVK_POOL_TAG);
        if (m == NULL || mobid == 0) {
            if (m)
                ExFreePoolWithTag(m, SVK_POOL_TAG);
            free_mobid(a, mobid);
            svk_free_contig(mem);
            return;
        }
        m->MobId = mobid;
        m->Mem = mem;
        m->Next = ctx->ShaderMobs;
        ctx->ShaderMobs = m;
    }
    put_mob(&c, mobid, (ULONGLONG)pa.QuadPart, size);
    run(a, &c, SVGA3D_INVALID_ID);
    d = put(&c, SVGA_3D_CMD_DX_DEFINE_SHADER, sizeof(*d));
    d->shaderId = b->ShaderId;
    d->type = (SVGA3dShaderType)b->Type;
    d->sizeInBytes = b->Bytes;
    bs = put(&c, SVGA_3D_CMD_DX_BIND_SHADER, sizeof(*bs));
    bs->cid = ctx->Cid;
    bs->shid = b->ShaderId;
    bs->mobid = mobid;
    bs->offsetInBytes = 0;
    st = run(a, &c, ctx->Cid);
    SVK_LOG_FIRST(20, "dx: shader %u type %u %u bytes mob %u -> 0x%x\n", b->ShaderId, b->Type,
                  b->Bytes, mobid, st);
    /* the shader memory and MOB go with the context (svk_dx_destroy_context) */
}

/* SVK_UCMD_FLIP: the allocation with surface id `sid` is DWM's new front buffer */
static void queue_flip(SVK_ADAPTER *a, const SVK_DXSTREAM_HDR *h, ULONG sid)
{
    const SVK_DXREF *refs = (const SVK_DXREF *)(h + 1);
    ULONG i;
    if (!g_svk_win8_or_later)
        return;
    for (i = 0; i < h->NumRefs; i++) {
        const SVK_ALLOCATION *al = refs[i].Alloc;
        if (al == NULL || al->Sid != sid || refs[i].Address == 0)
            continue;
        if (al->Info.Width < a->CurWidth || al->Info.Height < a->CurHeight || al->Info.Pitch == 0 ||
            al->Info.Bpp != 32) {
            SVK_LOG_FEW(10, "flip: %ux%u pitch %u bpp %u doesn't fit the %ux%u screen\n", al->Info.Width,
                        al->Info.Height, al->Info.Pitch, al->Info.Bpp, a->CurWidth, a->CurHeight);
            return;
        }
        svk_flip_queue(a, refs[i].Address, al->Info.Pitch, a->LastSubmittedFence);
        return;
    }
    SVK_LOG_FEW(10, "flip: sid %u not in the allocation list\n", sid);
}

void svk_execute_dx(SVK_ADAPTER *a, const SVK_DXSTREAM_HDR *h)
{
    SVK_CONTEXT *ctx = h->Context;
    const SVK_DXREF *refs = (const SVK_DXREF *)(h + 1);
    const UCHAR *cmds = (const UCHAR *)(refs + h->NumRefs);
    UCHAR bind[2048];
    SVK_CMDBUF c = { bind, 0, sizeof(bind) };
    ULONG i, off, start;
    NTSTATUS st;

    if (ctx == NULL || ctx->Cid == SVGA3D_INVALID_ID)
        return;

    /* 1. surfaces at their current addresses */
    for (i = 0; i < h->NumRefs; i++) {
        if (refs[i].Alloc && refs[i].Alloc->Info.Type == SVK_ALLOC_GENERIC)
            bind_surface(&c, refs[i].Alloc, refs[i].Address);
        if (c.Used > c.Cap - 128)
            run_async(a, &c, SVGA3D_INVALID_ID);
    }
    run_async(a, &c, SVGA3D_INVALID_ID);

    /* 2. the stream: device commands in runs, private ones handled here */
    off = start = 0;
    while (off + sizeof(SVGA3dCmdHeader) <= h->CmdBytes) {
        const SVGA3dCmdHeader *ch = (const SVGA3dCmdHeader *)(cmds + off);
        ULONG len = sizeof(*ch) + ch->size;
        if (off + len > h->CmdBytes)
            break;
        if (ch->id >= SVK_UCMD_BASE && ch->id < SVK_UCMD_BASE + 0x100) {
            if (off > start) {
                st = svk_cb_submit_ex(a, cmds + start, off - start, ctx->Cid, NULL, a->CbSync);
                if (!NT_SUCCESS(st))
                    SVK_LOG_FIRST(20, "dx: stream run failed 0x%x\n", st);
            }
            if (ch->id == SVK_UCMD_SHADER && ch->size >= sizeof(SVK_UCMD_SHADER_BODY))
                upload_shader(a, ctx, (const SVK_UCMD_SHADER_BODY *)(ch + 1));
            if (ch->id == SVK_UCMD_FLIP && ch->size >= sizeof(ULONG))
                queue_flip(a, h, *(const ULONG UNALIGNED *)(ch + 1));
            start = off + len;
        }
        off += len;
    }
    if (h->CmdBytes > start) {
        ULONG err = 0;
        st = svk_cb_submit_ex(a, cmds + start, h->CmdBytes - start, ctx->Cid, &err, a->CbSync);
        if (!NT_SUCCESS(st)) {
            const SVGA3dCmdHeader *bad = (const SVGA3dCmdHeader *)(cmds + start + err);
            SVK_LOG_FIRST(20, "dx: stream failed 0x%x at +%u (cmd %u)\n", st, err,
                          err + sizeof(*bad) <= h->CmdBytes - start ? bad->id : 0);
        }
    }
}
