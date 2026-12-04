/*
 * D3D11 device entry points implemented on SVGA3D DX (VGPU10) commands.
 * Written from Microsoft's public D3D10/11 DDI documentation and the SVGA3D
 * protocol headers (Mesa, MIT). SPDX-License-Identifier: MIT
 */
#include "svgaum.h"
#include "svga3d_reg.h"
#include "VGPU10ShaderTokens.h"

/* ------------------------------------------------------------------ */
/* Objects                                                             */
/* ------------------------------------------------------------------ */

typedef struct _SVU_RESOURCE {
    D3DKMT_HANDLE hAlloc;        /* kernel allocation handle */
    D3D10DDI_HRTRESOURCE hRT;
    SVK_ALLOC_INFO Info;
    UINT Dimension;              /* D3D10DDIRESOURCE_TYPE */
    UINT Usage, BindFlags;
    DXGI_FORMAT Format;
    BOOL Mapped;
    D3DKMT_HANDLE hShadow;       /* present: plain copy of a back buffer (see dxgi_present) */
    UINT ShadowSid;
    /* guest-backed layout: subresource = mip + layer * Mips, images packed in that order */
    UINT Mips, Layers;
    UINT Bw, Bh, Bb;             /* block width/height in texels, bytes per block */
    UINT MappedSub, MappedType;
    UCHAR *Shadow;               /* big dynamic buffers: Map writes here (write-watched pages) */
    BOOL InRing;                 /* constant buffer: current contents live in the device's CB ring */
    struct _SVU_RESOURCE *RingChunk;
    UINT RingOff, RingIdx, RingGen; /* slice of chunk RingIdx, valid while its CbGen is RingGen */
    UCHAR *DbgCopy;              /* dbg-srvdump: last constant buffer contents written */
    UINT InitNzSrc, InitNzMem;
    UINT RefGen, RefIdx;
    struct _SVU_BUFHEAP *Heap;   /* suballocated: lives in this heap at HeapOff (no own allocation) */
    UINT HeapOff;
    BOOL Opened;                 /* OpenResource: the allocation belongs to the creator */
    BOOL Primary;                /* created with pPrimaryDesc: its flips are scanned out */
    BOOL ShadowBgra;             /* hShadow is the B8G8R8A8 scan-out copy of a flip (see dxgi_present) */
    UINT Class;                  /* leak check: live-count class (svu_timing_report) */         /* ref_sid: its allocation-list slot in submission RefGen */   /* dbg-srvdump: nonzero bytes of subresource 0 in the initial data / after the copy */
} SVU_RESOURCE;
C_ASSERT(sizeof(SVU_RESOURCE) <= SVU_OBJECT_SIZE);

#define SVU_CBRING_SIZE (128 * 1024)   /* per chunk */

/*
 * Buffer heap: Chupathingy keeps up to 16384 immutable vertex buffers (most
 * under 4 KB) and vmvga has 32768 surface ids in all, so small immutable
 * vertex/index buffers share 4 MB heap surfaces, 256-byte units handed out
 * first-fit from a bitmap. Nothing on the CPU ever writes a heap: initial
 * data goes into an upload ring chunk and a PRED_COPY_REGION puts it into
 * the heap in stream order, so a freed range can be reused at once (the
 * copy runs after every earlier draw that read the old buffer).
 */
#define SVU_HEAP_SIZE (4u << 20)
#define SVU_HEAP_UNIT 256u
#define SVU_HEAP_UNITS (SVU_HEAP_SIZE / SVU_HEAP_UNIT)
#define SVU_SUBALLOC_MAX (64u * 1024)
#define SVU_UP_SIZE (1u << 20)        /* upload ring chunk */
typedef struct _SVU_BUFHEAP {
    struct _SVU_RESOURCE *Res;
    UINT32 Used[SVU_HEAP_UNITS / 32];
    UINT FreeUnits;
    UINT Live;
} SVU_BUFHEAP;
static volatile LONG g_sub_live, g_sub_fallback, g_heap_count;
static volatile LONG g_amortized, g_destroys, g_map_upload;

static void rebind_cb(SVU_DEVICE *d, SVU_RESOURCE *r);
static void update_image(SVU_DEVICE *d, SVU_RESOURCE *r, UINT sub, const D3D10_DDI_BOX *box);
static int dbg_srvdump_on(void);
static BOOL cb_update_ring(SVU_DEVICE *d, SVU_RESOURCE *r, const void *data);
static BOOL upload_to(SVU_DEVICE *d, SVU_RESOURCE *dst, UINT dstOff, const void *data, UINT size);

/*
 * Every dynamic buffer is mapped through a write-watched shadow in system
 * memory; Unmap sends the written pages through the upload ring (constant
 * buffers: into the CB ring), in stream order, without waiting for the GPU.
 * (Was 256 KB and up only: DWM maps small dynamic vertex/constant buffers
 * with WRITE_DISCARD ~50 times a frame, and each map flushed and waited for
 * the device: docs/own-driver.md finding 63.)
 */
#define SVU_SHADOW_MIN 1

typedef struct _SVU_VIEW {
    UINT Id;                     /* cotable id: keep first (input layouts and states read it) */
    SVU_RESOURCE *Res;
    UINT Format, Dim, Mip0, Mips, Slice0, Slices;   /* as created (logging) */
    /* RTV/SRV/DSV: kept on the device's list with their define command, so
       DXGI's RotateResourceIdentities can point them at the rotated surfaces */
    struct _SVU_VIEW *Next, *Prev;
    UINT DefCmd, DestroyCmd, DefSize;
    BOOL Write;
    UINT32 Def[16];
} SVU_VIEW;

/* remember a view's define command (its sid field, at offset 4, is re-patched on rotation) */
static void view_track(SVU_DEVICE *d, SVU_VIEW *v, UINT defCmd, UINT destroyCmd, const void *def, UINT size,
                       BOOL write)
{
    v->DefCmd = defCmd;
    v->DestroyCmd = destroyCmd;
    v->DefSize = size <= sizeof(v->Def) ? size : sizeof(v->Def);
    v->Write = write;
    CopyMemory(v->Def, def, v->DefSize);
    v->Prev = NULL;
    v->Next = d->Views;
    if (v->Next)
        v->Next->Prev = v;
    d->Views = v;
}

static void view_untrack(SVU_DEVICE *d, SVU_VIEW *v)
{
    if (v->Prev)
        v->Prev->Next = v->Next;
    else if (d->Views == v)
        d->Views = v->Next;
    if (v->Next)
        v->Next->Prev = v->Prev;
    v->Next = v->Prev = NULL;
}

typedef struct _SVU_SHADER {
    UINT Id;
    UINT Type;                   /* SVGA3dShaderType */
} SVU_SHADER;

typedef struct _SVU_QUERY {
    UINT Type;                   /* D3D10DDI_QUERY */
} SVU_QUERY;

/* ------------------------------------------------------------------ */
/* Object ids                                                          */
/* ------------------------------------------------------------------ */

/* how many ids each 64 KB cotable (the KMD's SVK_COTABLE_BYTES) holds */
static UINT id_limit(UINT type)
{
    static const UINT entry[SVU_ID_TYPES] = {
        sizeof(SVGACOTableDXRTViewEntry), sizeof(SVGACOTableDXDSViewEntry),
        sizeof(SVGACOTableDXSRViewEntry), sizeof(SVGACOTableDXElementLayoutEntry),
        sizeof(SVGACOTableDXBlendStateEntry), sizeof(SVGACOTableDXDepthStencilEntry),
        sizeof(SVGACOTableDXRasterizerStateEntry), sizeof(SVGACOTableDXSamplerEntry),
        sizeof(SVGACOTableDXShaderEntry), sizeof(SVGACOTableDXQueryEntry),
    };
    UINT n = 64 * 1024 / entry[type];
    return n < SVU_ID_MAX ? n : SVU_ID_MAX;
}

static UINT id_alloc(SVU_DEVICE *d, UINT type)
{
    UINT i, n = id_limit(type);
    for (i = 0; i < n; i++) {
        if (!(d->Ids[type][i / 32] & (1u << (i % 32)))) {
            d->Ids[type][i / 32] |= 1u << (i % 32);
            return i;
        }
    }
    svu_log("out of ids (type %u)\n", type);
    return n - 1;
}

static void id_free(SVU_DEVICE *d, UINT type, UINT id)
{
    if (id < SVU_ID_MAX)
        d->Ids[type][id / 32] &= ~(1u << (id % 32));
}

#define DEV(h) ((SVU_DEVICE *)(h).pDrvPrivate)
#define RES(h) ((SVU_RESOURCE *)(h).pDrvPrivate)

/* ------------------------------------------------------------------ */
/* Command stream                                                      */
/* ------------------------------------------------------------------ */

/* time spent in the runtime's callbacks (bring-up profiling), reported every ~2 s */
static LONGLONG g_cbt[8], g_cbn[8], g_cbt_last;
static const char *const g_cbt_name[8] = { "render", "lock-init", "lock-map", "lock-unmap", "lock-ring",
                                           "lock-update", "present", "frame" };
static __inline HRESULT svu_timed_end(int slot, LONGLONG t0, HRESULT hr)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    g_cbt[slot] += t.QuadPart - t0;
    g_cbn[slot]++;
    return hr;
}
static __inline LONGLONG svu_now(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
/*
 * The start time must be taken before the call: as function arguments the
 * order is unspecified (clang evaluated the call first, so every time read
 * 0 ms and the DWM numbers in finding 56 were wrong). The comma operator is
 * a sequence point; one shared start variable (good enough for profiling).
 */
static LONGLONG g_timed_t0;          /* profiling only: a race between threads costs one sample */
#define SVU_TIMED(slot, call) (g_timed_t0 = svu_now(), svu_timed_end((slot), g_timed_t0, (call)))

static volatile LONG g_live_res;   /* resources with an allocation (leak check) */
static volatile LONG g_live_class[8]; /* vb-immutable vb ib cb tex rt/ds staging other */
static UINT res_class(UINT dim, UINT bind, UINT usage)
{
    if (usage == D3D10_DDI_USAGE_STAGING) return 6;
    if (bind & (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_DEPTH_STENCIL)) return 5;
    if (dim != D3D10DDIRESOURCE_BUFFER) return 4;
    if (bind & D3D10_DDI_BIND_CONSTANT_BUFFER) return 3;
    if (bind & D3D10_DDI_BIND_INDEX_BUFFER) return 2;
    if (bind & D3D10_DDI_BIND_VERTEX_BUFFER) return usage == D3D10_DDI_USAGE_IMMUTABLE ? 0 : 1;
    return 7;
}

static void svu_timing_report(void)
{
    LARGE_INTEGER f;
    LONGLONG now = svu_now();
    char line[400];
    int i, len;
    QueryPerformanceFrequency(&f);
    g_cbn[7]++;
    if (g_cbt_last == 0) {
        g_cbt_last = now;
        return;
    }
    if (now - g_cbt_last < 2 * f.QuadPart)
        return;
    len = wsprintfA(line, "timing %lu ms, %lu frames:", (ULONG)((now - g_cbt_last) * 1000 / f.QuadPart),
                    (ULONG)g_cbn[7]);
    for (i = 0; i < 7; i++)
        if (g_cbn[i])
            len += wsprintfA(line + len, " %s %lu ms/%lu", g_cbt_name[i], (ULONG)(g_cbt[i] * 1000 / f.QuadPart),
                             (ULONG)g_cbn[i]);
    len += wsprintfA(line + len, " live %ld (vbi %ld vb %ld ib %ld cb %ld tex %ld rt %ld stg %ld other %ld)"
                     " sub %ld heaps %ld fallback %ld destroys %ld amortized %ld map-upload %ld", g_live_res,
                     g_live_class[0], g_live_class[1], g_live_class[2], g_live_class[3], g_live_class[4],
                     g_live_class[5], g_live_class[6], g_live_class[7], g_sub_live, g_heap_count, g_sub_fallback, g_destroys, g_amortized, g_map_upload);
    line[len++] = '\n';
    line[len] = 0;
    svu_log("%s", line);
    ZeroMemory(g_cbt, sizeof(g_cbt));
    ZeroMemory(g_cbn, sizeof(g_cbn));
    g_cbt_last = now;
}

/* why the UMD submits: logged every 2000 submissions (bring-up profiling) */
static const char *const g_flush_why[] = { "other", "full", "destroy", "map", "unmap",
                                           "cb-ring-wrap", "update", "flush-ddi", "present" };
static LONG g_flush_count[10];

static void svu_flush_why(int why, SVU_DEVICE *d)
{
    LONG n;
    if (d->CmdUsed == 0)
        return;
    InterlockedIncrement(&g_flush_count[why]);
    n = InterlockedIncrement(&g_flush_count[0]);
    if (n % 2000 == 0)
        svu_log("submissions %ld: full %ld destroy %ld map %ld unmap %ld ring %ld update %ld flush %ld present %ld\n",
                n, g_flush_count[1], g_flush_count[2], g_flush_count[3], g_flush_count[4],
                g_flush_count[5], g_flush_count[6], g_flush_count[7], g_flush_count[8]);
    svu_flush(d);
    /*
     * The D3D11 runtime defers destroying objects the app has released until
     * the driver lets it do its "amortized processing" (it does so itself only
     * in Flush). Without this call DestroyResource almost never came:
     * Chupathingy's released vertex buffers piled up until all 32768 surface
     * ids were used. After the present's and Flush's submissions (DDI
     * boundaries), never nested (the runtime calls DestroyResource in it).
     */
    if ((why == 7 || why == 8) && !d->InAmortized && d->UM->pfnPerformAmortizedProcessingCb) {
        d->InAmortized = TRUE;
        d->UM->pfnPerformAmortizedProcessingCb(d->hRTCoreLayer);
        d->InAmortized = FALSE;
        InterlockedIncrement(&g_amortized);
    }
}

/*
 * Frame trace (bring-up): with C:\svgadrv\trace present, every SVGA3D
 * command of one frame (all submissions between two presents) is logged
 * with its first dwords, at most every 20 s and 12 frames per process.
 */
static int g_trace_on = -1;
/* dbg-nomul: skip draws whose blend reads the destination (multiply passes) */
static UCHAR g_blend_mul[SVU_ID_MAX];
static UINT g_cur_blend = ~0u;

/* bring-up switches: files C:\svgadrv\dbg-<name> (read once) */
static int dbg_flag(const char *name)
{
    char path[64];
    wsprintfA(path, "C:\\svgadrv\\dbg-%s", name);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}          /* -1 unknown, 0 off, 1 armed */
static BOOL g_trace_frame;
static DWORD g_trace_last;
static LONG g_trace_count;

static void trace_dump(SVU_DEVICE *d)
{
    UINT off = 0, i;
    char line[400];
    while (off + 8 <= d->CmdUsed) {
        const UINT32 *h = (const UINT32 *)((const UCHAR *)d->Cmd + off);
        UINT n = h[1] / 4, k, len;
        len = (UINT)wsprintfA(line, "T %u", h[0]);
        for (k = 0; k < n && k < 16; k++)
            len += (UINT)wsprintfA(line + len, " %x", h[2 + k]);
        /* resources referenced from this command: patch offsets inside it */
        for (i = 0; i < d->PatchUsed && len < 360; i++) {
            UINT po = d->PatchList[i].PatchOffset;
            if (po >= off + 8 && po < off + 8 + h[1])
                len += (UINT)wsprintfA(line + len, " @%u=a%x", (po - off - 8) / 4,
                                       d->AllocList[d->PatchList[i].AllocationIndex].hAllocation);
        }
        line[len++] = '\n';
        line[len] = 0;
        svu_log("%s", line);
        off += 8 + h[1];
    }
}

void svu_trace_present(void)
{
    if (g_trace_on < 0)
        g_trace_on = GetFileAttributesA("C:\\svgadrv\\trace") != INVALID_FILE_ATTRIBUTES;
    if (g_trace_frame) {
        g_trace_frame = FALSE;
        svu_log("T end of frame\n");
    }
    if (g_trace_on > 0 && GetTickCount() - g_trace_last > 20000 && g_trace_count < 12) {
        g_trace_last = GetTickCount();
        g_trace_count++;
        g_trace_frame = TRUE;
        svu_log("T frame %ld\n", g_trace_count);
    }
}

void svu_flush(SVU_DEVICE *d)
{
    if (g_trace_frame)
        trace_dump(d);
    D3DDDICB_RENDER r;
    HRESULT hr;

    if (d->CmdUsed == 0)
        return;
    ZeroMemory(&r, sizeof(r));
    r.CommandLength = d->CmdUsed;
    r.CommandOffset = 0;
    r.NumAllocations = d->AllocUsed;
    r.NumPatchLocations = d->PatchUsed;
    r.hContext = d->hContext;
    hr = SVU_TIMED(0, d->KT->pfnRenderCb(d->hRTDevice.handle, &r));
    if (FAILED(hr))
        svu_log("RenderCb failed 0x%x\n", hr);
    d->Cmd = r.pNewCommandBuffer;
    d->CmdSize = r.NewCommandBufferSize;
    d->AllocList = r.pNewAllocationList;
    d->AllocSize = r.NewAllocationListSize;
    d->PatchList = r.pNewPatchLocationList;
    d->PatchSize = r.NewPatchLocationListSize;
    d->CmdUsed = d->AllocUsed = d->PatchUsed = 0;
    d->AllocGen++;
    d->CbAdvance = TRUE;
    d->UpAdvance = TRUE;
}

/* Reserve room for one command (id + body); returns the body. */
static void *cmd(SVU_DEVICE *d, UINT id, UINT body)
{
    SVGA3dCmdHeader *h;
    UINT need = sizeof(*h) + body;
    /* keep well inside the buffer: the KMD adds its own header per submission */
    if (d->CmdUsed + need > d->CmdSize / 2 || d->AllocUsed + 40 > d->AllocSize ||
        d->PatchUsed + 40 > d->PatchSize)
        svu_flush_why(1, d);
    h = (SVGA3dCmdHeader *)((UCHAR *)d->Cmd + d->CmdUsed);
    h->id = id;
    h->size = body;
    ZeroMemory(h + 1, body);
    d->CmdUsed += need;
    return h + 1;
}

/* Reference a resource's surface id at `field` (inside the current stream). */
static void ref_sid(SVU_DEVICE *d, UINT32 *field, SVU_RESOURCE *r, BOOL write)
{
    UINT i;
    *field = SVGA3D_INVALID_ID;
    if (r == NULL)
        return;
    if (r->Heap)
        r = r->Heap->Res;          /* suballocated: the heap's surface (callers add HeapOff) */
    /* the resource remembers its slot in this submission's allocation list
       instead of searching the list for every reference) */
    i = r->RefIdx;
    if (r->RefGen != d->AllocGen || i >= d->AllocUsed || d->AllocList[i].hAllocation != r->hAlloc) {
        for (i = 0; i < d->AllocUsed; i++)
            if (d->AllocList[i].hAllocation == r->hAlloc)
                break;
        if (i == d->AllocUsed) {
            d->AllocList[i].hAllocation = r->hAlloc;
            d->AllocList[i].Value = 0;
            d->AllocUsed++;
        }
        r->RefGen = d->AllocGen;
        r->RefIdx = i;
    }
    if (write)
        d->AllocList[i].WriteOperation = 1;
    ZeroMemory(&d->PatchList[d->PatchUsed], sizeof(d->PatchList[0]));
    d->PatchList[d->PatchUsed].AllocationIndex = i;
    d->PatchList[d->PatchUsed].PatchOffset = (UINT)((UCHAR *)field - (UCHAR *)d->Cmd);
    d->PatchUsed++;
}

/* ------------------------------------------------------------------ */
/* Formats                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    DXGI_FORMAT Dxgi;
    UINT16 Svga;
    UINT8 Bw, Bb;                /* block width (= height) in texels, bytes per block */
    UINT8 Kind;                  /* 0 colour, 1 depth, 2 compressed */
} SVU_FORMAT;

static const SVU_FORMAT g_formats[] = {
    { DXGI_FORMAT_R32G32B32A32_TYPELESS, SVGA3D_R32G32B32A32_TYPELESS, 1, 16, 0 },
    { DXGI_FORMAT_R32G32B32A32_FLOAT,    SVGA3D_R32G32B32A32_FLOAT,    1, 16, 0 },
    { DXGI_FORMAT_R32G32B32A32_UINT,     SVGA3D_R32G32B32A32_UINT,     1, 16, 0 },
    { DXGI_FORMAT_R32G32B32A32_SINT,     SVGA3D_R32G32B32A32_SINT,     1, 16, 0 },
    { DXGI_FORMAT_R32G32B32_TYPELESS,    SVGA3D_R32G32B32_TYPELESS,    1, 12, 0 },
    { DXGI_FORMAT_R32G32B32_FLOAT,       SVGA3D_R32G32B32_FLOAT,       1, 12, 0 },
    { DXGI_FORMAT_R32G32B32_UINT,        SVGA3D_R32G32B32_UINT,        1, 12, 0 },
    { DXGI_FORMAT_R32G32B32_SINT,        SVGA3D_R32G32B32_SINT,        1, 12, 0 },
    { DXGI_FORMAT_R16G16B16A16_TYPELESS, SVGA3D_R16G16B16A16_TYPELESS, 1, 8, 0 },
    { DXGI_FORMAT_R16G16B16A16_FLOAT,    SVGA3D_R16G16B16A16_FLOAT,    1, 8, 0 },
    { DXGI_FORMAT_R16G16B16A16_UNORM,    SVGA3D_R16G16B16A16_UNORM,    1, 8, 0 },
    { DXGI_FORMAT_R16G16B16A16_UINT,     SVGA3D_R16G16B16A16_UINT,     1, 8, 0 },
    { DXGI_FORMAT_R16G16B16A16_SNORM,    SVGA3D_R16G16B16A16_SNORM,    1, 8, 0 },
    { DXGI_FORMAT_R16G16B16A16_SINT,     SVGA3D_R16G16B16A16_SINT,     1, 8, 0 },
    { DXGI_FORMAT_R32G32_TYPELESS,       SVGA3D_R32G32_TYPELESS,       1, 8, 0 },
    { DXGI_FORMAT_R32G32_FLOAT,          SVGA3D_R32G32_FLOAT,          1, 8, 0 },
    { DXGI_FORMAT_R32G32_UINT,           SVGA3D_R32G32_UINT,           1, 8, 0 },
    { DXGI_FORMAT_R32G32_SINT,           SVGA3D_R32G32_SINT,           1, 8, 0 },
    { DXGI_FORMAT_R32G8X24_TYPELESS,     SVGA3D_R32G8X24_TYPELESS,     1, 8, 1 },
    { DXGI_FORMAT_D32_FLOAT_S8X24_UINT,  SVGA3D_D32_FLOAT_S8X24_UINT,  1, 8, 1 },
    { DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, SVGA3D_R32_FLOAT_X8X24,    1, 8, 0 },
    { DXGI_FORMAT_R10G10B10A2_TYPELESS,  SVGA3D_R10G10B10A2_TYPELESS,  1, 4, 0 },
    { DXGI_FORMAT_R10G10B10A2_UNORM,     SVGA3D_R10G10B10A2_UNORM,     1, 4, 0 },
    { DXGI_FORMAT_R10G10B10A2_UINT,      SVGA3D_R10G10B10A2_UINT,      1, 4, 0 },
    { DXGI_FORMAT_R11G11B10_FLOAT,       SVGA3D_R11G11B10_FLOAT,       1, 4, 0 },
    { DXGI_FORMAT_R8G8B8A8_TYPELESS,     SVGA3D_R8G8B8A8_TYPELESS,     1, 4, 0 },
    { DXGI_FORMAT_R8G8B8A8_UNORM,        SVGA3D_R8G8B8A8_UNORM,        1, 4, 0 },
    { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,   SVGA3D_R8G8B8A8_UNORM_SRGB,   1, 4, 0 },
    { DXGI_FORMAT_R8G8B8A8_UINT,         SVGA3D_R8G8B8A8_UINT,         1, 4, 0 },
    { DXGI_FORMAT_R8G8B8A8_SNORM,        SVGA3D_R8G8B8A8_SNORM,        1, 4, 0 },
    { DXGI_FORMAT_R8G8B8A8_SINT,         SVGA3D_R8G8B8A8_SINT,         1, 4, 0 },
    { DXGI_FORMAT_R16G16_TYPELESS,       SVGA3D_R16G16_TYPELESS,       1, 4, 0 },
    { DXGI_FORMAT_R16G16_FLOAT,          SVGA3D_R16G16_FLOAT,          1, 4, 0 },
    { DXGI_FORMAT_R16G16_UNORM,          SVGA3D_R16G16_UNORM,          1, 4, 0 },
    { DXGI_FORMAT_R16G16_UINT,           SVGA3D_R16G16_UINT,           1, 4, 0 },
    { DXGI_FORMAT_R16G16_SNORM,          SVGA3D_R16G16_SNORM,          1, 4, 0 },
    { DXGI_FORMAT_R16G16_SINT,           SVGA3D_R16G16_SINT,           1, 4, 0 },
    { DXGI_FORMAT_R32_TYPELESS,          SVGA3D_R32_TYPELESS,          1, 4, 0 },
    { DXGI_FORMAT_D32_FLOAT,             SVGA3D_D32_FLOAT,             1, 4, 1 },
    { DXGI_FORMAT_R32_FLOAT,             SVGA3D_R32_FLOAT,             1, 4, 0 },
    { DXGI_FORMAT_R32_UINT,              SVGA3D_R32_UINT,              1, 4, 0 },
    { DXGI_FORMAT_R32_SINT,              SVGA3D_R32_SINT,              1, 4, 0 },
    { DXGI_FORMAT_R24G8_TYPELESS,        SVGA3D_R24G8_TYPELESS,        1, 4, 1 },
    { DXGI_FORMAT_D24_UNORM_S8_UINT,     SVGA3D_D24_UNORM_S8_UINT,     1, 4, 1 },
    { DXGI_FORMAT_R24_UNORM_X8_TYPELESS, SVGA3D_R24_UNORM_X8,          1, 4, 0 },
    { DXGI_FORMAT_X24_TYPELESS_G8_UINT,  SVGA3D_X24_G8_UINT,           1, 4, 0 },
    { DXGI_FORMAT_R8G8_TYPELESS,         SVGA3D_R8G8_TYPELESS,         1, 2, 0 },
    { DXGI_FORMAT_R8G8_UNORM,            SVGA3D_R8G8_UNORM,            1, 2, 0 },
    { DXGI_FORMAT_R8G8_UINT,             SVGA3D_R8G8_UINT,             1, 2, 0 },
    { DXGI_FORMAT_R8G8_SNORM,            SVGA3D_R8G8_SNORM,            1, 2, 0 },
    { DXGI_FORMAT_R8G8_SINT,             SVGA3D_R8G8_SINT,             1, 2, 0 },
    { DXGI_FORMAT_R16_TYPELESS,          SVGA3D_R16_TYPELESS,          1, 2, 0 },
    { DXGI_FORMAT_R16_FLOAT,             SVGA3D_R16_FLOAT,             1, 2, 0 },
    { DXGI_FORMAT_D16_UNORM,             SVGA3D_D16_UNORM,             1, 2, 1 },
    { DXGI_FORMAT_R16_UNORM,             SVGA3D_R16_UNORM,             1, 2, 0 },
    { DXGI_FORMAT_R16_UINT,              SVGA3D_R16_UINT,              1, 2, 0 },
    { DXGI_FORMAT_R16_SNORM,             SVGA3D_R16_SNORM,             1, 2, 0 },
    { DXGI_FORMAT_R16_SINT,              SVGA3D_R16_SINT,              1, 2, 0 },
    { DXGI_FORMAT_R8_TYPELESS,           SVGA3D_R8_TYPELESS,           1, 1, 0 },
    { DXGI_FORMAT_R8_UNORM,              SVGA3D_R8_UNORM,              1, 1, 0 },
    { DXGI_FORMAT_R8_UINT,               SVGA3D_R8_UINT,               1, 1, 0 },
    { DXGI_FORMAT_R8_SNORM,              SVGA3D_R8_SNORM,              1, 1, 0 },
    { DXGI_FORMAT_R8_SINT,               SVGA3D_R8_SINT,               1, 1, 0 },
    { DXGI_FORMAT_A8_UNORM,              SVGA3D_A8_UNORM,              1, 1, 0 },
    { DXGI_FORMAT_R9G9B9E5_SHAREDEXP,    SVGA3D_R9G9B9E5_SHAREDEXP,    1, 4, 0 },
    { DXGI_FORMAT_BC1_TYPELESS,          SVGA3D_BC1_TYPELESS,          4, 8, 2 },
    { DXGI_FORMAT_BC1_UNORM,             SVGA3D_BC1_UNORM,             4, 8, 2 },
    { DXGI_FORMAT_BC1_UNORM_SRGB,        SVGA3D_BC1_UNORM_SRGB,        4, 8, 2 },
    { DXGI_FORMAT_BC2_TYPELESS,          SVGA3D_BC2_TYPELESS,          4, 16, 2 },
    { DXGI_FORMAT_BC2_UNORM,             SVGA3D_BC2_UNORM,             4, 16, 2 },
    { DXGI_FORMAT_BC2_UNORM_SRGB,        SVGA3D_BC2_UNORM_SRGB,        4, 16, 2 },
    { DXGI_FORMAT_BC3_TYPELESS,          SVGA3D_BC3_TYPELESS,          4, 16, 2 },
    { DXGI_FORMAT_BC3_UNORM,             SVGA3D_BC3_UNORM,             4, 16, 2 },
    { DXGI_FORMAT_BC3_UNORM_SRGB,        SVGA3D_BC3_UNORM_SRGB,        4, 16, 2 },
    { DXGI_FORMAT_BC4_TYPELESS,          SVGA3D_BC4_TYPELESS,          4, 8, 2 },
    { DXGI_FORMAT_BC4_UNORM,             SVGA3D_BC4_UNORM,             4, 8, 2 },
    { DXGI_FORMAT_BC4_SNORM,             SVGA3D_BC4_SNORM,             4, 8, 2 },
    { DXGI_FORMAT_BC5_TYPELESS,          SVGA3D_BC5_TYPELESS,          4, 16, 2 },
    { DXGI_FORMAT_BC5_UNORM,             SVGA3D_BC5_UNORM,             4, 16, 2 },
    { DXGI_FORMAT_BC5_SNORM,             SVGA3D_BC5_SNORM,             4, 16, 2 },
    { DXGI_FORMAT_B5G6R5_UNORM,          SVGA3D_B5G6R5_UNORM,          1, 2, 0 },
    { DXGI_FORMAT_B5G5R5A1_UNORM,        SVGA3D_B5G5R5A1_UNORM,        1, 2, 0 },
    { DXGI_FORMAT_B8G8R8A8_UNORM,        SVGA3D_B8G8R8A8_UNORM,        1, 4, 0 },
    { DXGI_FORMAT_B8G8R8X8_UNORM,        SVGA3D_B8G8R8X8_UNORM,        1, 4, 0 },
    { DXGI_FORMAT_B8G8R8A8_TYPELESS,     SVGA3D_B8G8R8A8_TYPELESS,     1, 4, 0 },
    { DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,   SVGA3D_B8G8R8A8_UNORM_SRGB,   1, 4, 0 },
    { DXGI_FORMAT_B8G8R8X8_TYPELESS,     SVGA3D_B8G8R8X8_TYPELESS,     1, 4, 0 },
    { DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,   SVGA3D_B8G8R8X8_UNORM_SRGB,   1, 4, 0 },
    { DXGI_FORMAT_BC7_TYPELESS,          SVGA3D_BC7_TYPELESS,          4, 16, 2 },
    { DXGI_FORMAT_BC7_UNORM,             SVGA3D_BC7_UNORM,             4, 16, 2 },
    { DXGI_FORMAT_BC7_UNORM_SRGB,        SVGA3D_BC7_UNORM_SRGB,        4, 16, 2 },
};

static const SVU_FORMAT *find_format(DXGI_FORMAT f)
{
    UINT i;
    for (i = 0; i < ARRAYSIZE(g_formats); i++)
        if (g_formats[i].Dxgi == f)
            return &g_formats[i];
    return NULL;
}

/* SVGA format; bpp = bits per texel for uncompressed formats; rgba = R8G8B8A8 layout (present blt swaps) */
static UINT svga_format(DXGI_FORMAT f, UINT *bpp, UINT *rgba)
{
    const SVU_FORMAT *e = find_format(f);
    *rgba = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
            f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    if (f == DXGI_FORMAT_UNKNOWN) {
        *bpp = 8;
        return SVGA3D_BUFFER;
    }
    if (e == NULL) {
        *bpp = 32;
        return SVGA3D_FORMAT_INVALID;
    }
    *bpp = e->Bw == 1 ? e->Bb * 8 : 0;
    return e->Svga;
}

static void APIENTRY check_format_support(D3D10DDI_HDEVICE h, DXGI_FORMAT f, UINT *pSupport)
{
    const SVU_FORMAT *e = find_format(f);
    (void)h;
    *pSupport = 0;
    if (e == NULL)
        return;
    *pSupport = D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
    if (e->Kind == 0)
        *pSupport |= D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET | D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
}

static void APIENTRY check_ms_quality(D3D10DDI_HDEVICE h, DXGI_FORMAT f, UINT count, UINT *pLevels)
{
    (void)h;
    (void)f;
    *pLevels = count == 1 ? 1 : 0;
}

static void APIENTRY check_counter_info(D3D10DDI_HDEVICE h, D3D10DDI_COUNTER_INFO *p)
{
    (void)h;
    ZeroMemory(p, sizeof(*p));
}

/* ------------------------------------------------------------------ */
/* Resources                                                           */
/* ------------------------------------------------------------------ */

static UINT mip_dim(UINT x, UINT m)
{
    x >>= m;
    return x ? x : 1;
}

/* Where subresource `sub` lives in the allocation (tightly packed, as vmvga lays out GB surfaces). */
static UINT sub_layout(const SVU_RESOURCE *r, UINT sub, UINT *pitch, UINT *slice, UINT *rows, UINT *depth)
{
    UINT mip = sub % r->Mips, layer = sub / r->Mips, m, off = 0, chain = 0;
    UINT p = 0, rr = 0, d = 1;
    for (m = 0; m < r->Mips; m++) {
        UINT w = mip_dim(r->Info.Width, m), h = mip_dim(r->Info.Height, m);
        UINT dd = r->Dimension == D3D10DDIRESOURCE_TEXTURE3D ? mip_dim(r->Info.Depth, m) : 1;
        UINT pp = (w + r->Bw - 1) / r->Bw * r->Bb, hh = (h + r->Bh - 1) / r->Bh;
        if (m == mip) {
            off = chain;
            p = pp;
            rr = hh;
            d = dd;
        }
        chain += pp * hh * dd;
    }
    if (pitch) *pitch = p;
    if (slice) *slice = p * rr;
    if (rows) *rows = rr;
    if (depth) *depth = d;
    return layer * chain + off;
}

static UINT total_size(const SVU_RESOURCE *r)
{
    return sub_layout(r, r->Mips * r->Layers, NULL, NULL, NULL, NULL);
}

/* a driver-internal buffer surface with its own allocation (heaps, upload ring) */
static SVU_RESOURCE *plain_buffer(SVU_DEVICE *d, UINT size, UINT bind, UINT surfaceFlags)
{
    SVU_RESOURCE *r;
    D3DDDICB_ALLOCATE al;
    D3DDDI_ALLOCATIONINFO ai;
    UINT bpp, rgba;
    HRESULT hr;
    r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r));
    if (r == NULL)
        return NULL;
    r->Dimension = D3D10DDIRESOURCE_BUFFER;
    r->Format = DXGI_FORMAT_UNKNOWN;
    r->BindFlags = bind;
    r->Mips = r->Layers = 1;
    r->Bw = r->Bh = r->Bb = 1;
    r->Info.Magic = SVK_ALLOC_MAGIC;
    r->Info.Type = SVK_ALLOC_GENERIC;
    r->Info.SvgaFormat = svga_format(DXGI_FORMAT_UNKNOWN, &bpp, &rgba);
    r->Info.Bpp = 8;
    r->Info.Width = size;
    r->Info.Height = r->Info.Depth = r->Info.MipLevels = r->Info.ArraySize = 1;
    r->Info.Pitch = r->Info.Size = size;
    r->Info.SurfaceFlags = surfaceFlags;
    ZeroMemory(&ai, sizeof(ai));
    ai.pPrivateDriverData = &r->Info;
    ai.PrivateDriverDataSize = sizeof(r->Info);
    ZeroMemory(&al, sizeof(al));
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    if (FAILED(hr)) {
        svu_log("internal buffer %u KB -> 0x%x\n", size / 1024, hr);
        HeapFree(GetProcessHeap(), 0, r);
        return NULL;
    }
    r->hAlloc = ai.hAllocation;
    return r;
}

static void plain_buffer_free(SVU_DEVICE *d, SVU_RESOURCE *r)
{
    D3DDDICB_DEALLOCATE de;
    ZeroMemory(&de, sizeof(de));
    de.NumAllocations = 1;
    de.HandleList = &r->hAlloc;
    d->KT->pfnDeallocateCb(d->hRTDevice.handle, &de);
    HeapFree(GetProcessHeap(), 0, r);
}

/* first run of k free units in a heap, or -1 */
static int heap_find(const SVU_BUFHEAP *h, UINT k)
{
    UINT i = 0, run = 0;
    if (h->FreeUnits < k)
        return -1;
    while (i < SVU_HEAP_UNITS) {
        UINT32 w = h->Used[i >> 5];
        if ((i & 31) == 0 && w == 0xFFFFFFFFu) {
            run = 0;
            i += 32;
            continue;
        }
        if ((i & 31) == 0 && w == 0) {
            run += 32;
            i += 32;
            if (run >= k)
                return (int)(i - run);
            continue;
        }
        if (w & (1u << (i & 31)))
            run = 0;
        else if (++run >= k)
            return (int)(i + 1 - run);
        i++;
    }
    return -1;
}

static void heap_mark(SVU_BUFHEAP *h, UINT first, UINT k, BOOL used)
{
    UINT i;
    for (i = first; i < first + k; i++) {
        if (used)
            h->Used[i >> 5] |= 1u << (i & 31);
        else
            h->Used[i >> 5] &= ~(1u << (i & 31));
    }
    if (used) {
        h->FreeUnits -= k;
        h->Live++;
    } else {
        h->FreeUnits += k;
        h->Live--;
    }
}

/* a range of `size` bytes in some heap (a new heap when none has room) */
static SVU_BUFHEAP *heap_alloc(SVU_DEVICE *d, UINT size, UINT *off)
{
    UINT k = (size + SVU_HEAP_UNIT - 1) / SVU_HEAP_UNIT, i;
    SVU_BUFHEAP *h;
    int at;
    if (d->BufHeapCur < d->BufHeaps && (at = heap_find(d->BufHeap[d->BufHeapCur], k)) >= 0) {
        h = d->BufHeap[d->BufHeapCur];
    } else {
        h = NULL;
        at = -1;
        for (i = 0; i < d->BufHeaps; i++) {
            if ((at = heap_find(d->BufHeap[i], k)) >= 0) {
                h = d->BufHeap[i];
                d->BufHeapCur = i;
                break;
            }
        }
        if (h == NULL) {
            if (d->BufHeaps >= ARRAYSIZE(d->BufHeap))
                return NULL;
            h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h));
            if (h == NULL)
                return NULL;
            h->Res = plain_buffer(d, SVU_HEAP_SIZE, D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER,
                                  SVGA3D_SURFACE_BIND_VERTEX_BUFFER | SVGA3D_SURFACE_BIND_INDEX_BUFFER);
            if (h->Res == NULL) {
                HeapFree(GetProcessHeap(), 0, h);
                return NULL;
            }
            h->FreeUnits = SVU_HEAP_UNITS;
            d->BufHeapCur = d->BufHeaps;
            d->BufHeap[d->BufHeaps++] = h;
            InterlockedIncrement(&g_heap_count);
            if (d->BufHeaps <= 4 || d->BufHeaps % 16 == 0)
                svu_log("buffer heap %u (%u MB)\n", d->BufHeaps, SVU_HEAP_SIZE >> 20);
            at = 0;
        }
    }
    heap_mark(h, (UINT)at, k, TRUE);
    *off = (UINT)at * SVU_HEAP_UNIT;
    return h;
}

/*
 * Copy `size` bytes to (dst, dstOff) through the upload ring: 4 chunks of
 * 1 MB used in turn. A chunk is locked without IgnoreSync, so VidMm waits for
 * submitted work that still reads it; one used by commands not yet
 * submitted is flushed first.
 */
static BOOL upload_to(SVU_DEVICE *d, SVU_RESOURCE *dst, UINT dstOff, const void *data, UINT size)
{
    UINT need = (size + 255) & ~255u, cur;
    SVU_RESOURCE *up;
    D3DDDICB_LOCK lk;
    D3DDDICB_UNLOCK ul;
    D3D10_DDI_BOX box;
    SVGA3dCmdDXPredCopyRegion *c;
    HRESULT hr;
    if (d->UpFailed || need > SVU_UP_SIZE)
        return FALSE;
    if (dst->Dimension != D3D10DDIRESOURCE_BUFFER || dstOff > dst->Info.Width || size > dst->Info.Width - dstOff) {
        /* never let the device copy past a buffer's end (host GPU fault) */
        SVU_LOG_FEW(10, "upload ring: refused copy of %u bytes at %u into a %u-byte resource (dim %u)\n", size, dstOff,
                    dst->Info.Width, dst->Dimension);
        return FALSE;
    }
    /*
     * Locking a chunk waits for submitted work that reads it: after each
     * submission move on to the next chunk, so the lock waits only for work
     * SVU_UP_CHUNKS submissions back (Map of dynamic buffers comes here on
     * every Unmap).
     */
    if (d->UpOff + need > SVU_UP_SIZE || (d->UpAdvance && d->UpOff)) {
        d->UpCur = (d->UpCur + 1) % SVU_UP_CHUNKS;
        d->UpOff = 0;
        if (d->UpChunk[d->UpCur] && d->UpGen[d->UpCur] == d->AllocGen)
            svu_flush_why(5, d);
    }
    d->UpAdvance = FALSE;
    cur = d->UpCur;
    if (d->UpChunk[cur] == NULL) {
        d->UpChunk[cur] = plain_buffer(d, SVU_UP_SIZE, D3D10_DDI_BIND_VERTEX_BUFFER,
                                       SVGA3D_SURFACE_BIND_VERTEX_BUFFER);
        if (d->UpChunk[cur] == NULL) {
            d->UpFailed = TRUE;
            return FALSE;
        }
    }
    up = d->UpChunk[cur];
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = up->hAlloc;
    lk.Flags.WriteOnly = 1;
    hr = SVU_TIMED(1, d->KT->pfnLockCb(d->hRTDevice.handle, &lk));
    if (FAILED(hr)) {
        SVU_LOG_FEW(5, "upload ring: lock failed 0x%x\n", hr);
        return FALSE;
    }
    CopyMemory((UCHAR *)lk.pData + d->UpOff, data, size);
    ul.NumAllocations = 1;
    ul.phAllocations = &up->hAlloc;
    d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
    box.left = d->UpOff;
    box.right = d->UpOff + size;
    box.top = box.front = 0;
    box.bottom = box.back = 1;
    update_image(d, up, 0, &box);
    c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY_REGION, sizeof(*c));
    ref_sid(d, &c->dstSid, dst, TRUE);
    ref_sid(d, &c->srcSid, up, FALSE);
    c->dstSubResource = 0;
    c->srcSubResource = 0;
    c->box.x = dstOff;
    c->box.srcx = d->UpOff;
    c->box.w = size;
    c->box.h = c->box.d = 1;
    d->UpGen[cur] = d->AllocGen;     /* after cmd(), which may have flushed */
    d->UpOff += need;
    return TRUE;
}

/* place a small immutable VB/IB in a heap; FALSE: make it the normal way */
static BOOL create_suballocated(SVU_DEVICE *d, SVU_RESOURCE *r, const D3D11DDIARG_CREATERESOURCE *a)
{
    SVU_BUFHEAP *h;
    UINT off, size = r->Info.Size;
    static int enabled = -1;
    if (enabled < 0) {
        enabled = !dbg_flag("nosuballoc");
        svu_log("buffer suballocation %s\n", enabled ? "on" : "off (dbg-nosuballoc)");
    }
    if (!enabled || a->ResourceDimension != D3D10DDIRESOURCE_BUFFER || a->Usage != D3D10_DDI_USAGE_IMMUTABLE ||
        a->MiscFlags != 0 || size == 0 || size > SVU_SUBALLOC_MAX || a->pInitialDataUP == NULL ||
        a->pInitialDataUP[0].pSysMem == NULL ||
        (a->BindFlags & ~(D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER)) != 0)
        return FALSE;
    h = heap_alloc(d, size, &off);
    if (h == NULL) {
        InterlockedIncrement(&g_sub_fallback);
        return FALSE;
    }
    if (!upload_to(d, h->Res, off, a->pInitialDataUP[0].pSysMem, size)) {
        heap_mark(h, off / SVU_HEAP_UNIT, (size + SVU_HEAP_UNIT - 1) / SVU_HEAP_UNIT, FALSE);
        InterlockedIncrement(&g_sub_fallback);
        return FALSE;
    }
    r->Heap = h;
    r->HeapOff = off;
    InterlockedIncrement(&g_sub_live);
    return TRUE;
}

static void heaps_free(SVU_DEVICE *d)
{
    UINT i;
    for (i = 0; i < d->BufHeaps; i++) {
        SVU_BUFHEAP *h = d->BufHeap[i];
        plain_buffer_free(d, h->Res);
        HeapFree(GetProcessHeap(), 0, h);
        d->BufHeap[i] = NULL;
        InterlockedDecrement(&g_heap_count);
    }
    d->BufHeaps = 0;
    for (i = 0; i < SVU_UP_CHUNKS; i++) {
        if (d->UpChunk[i])
            plain_buffer_free(d, d->UpChunk[i]);
        d->UpChunk[i] = NULL;
    }
}

static void APIENTRY create_resource(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATERESOURCE *a,
                                     D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    const SVU_FORMAT *fe = find_format(a->Format);
    D3DDDICB_ALLOCATE al;
    D3DDDI_ALLOCATIONINFO ai;
    UINT bpp, rgba, w, h;
    HRESULT hr;

    ZeroMemory(r, sizeof(*r));
    r->hRT = hRT;
    r->Dimension = a->ResourceDimension;
    r->Usage = a->Usage;
    r->BindFlags = a->BindFlags;
    r->Format = a->Format;
    w = a->pMipInfoList[0].TexelWidth;
    h = a->pMipInfoList[0].TexelHeight ? a->pMipInfoList[0].TexelHeight : 1;
    r->Mips = a->MipLevels ? a->MipLevels : 1;
    r->Layers = a->ArraySize ? a->ArraySize : 1;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && r->Layers % 6)
        r->Layers *= 6;
    r->Bw = r->Bh = fe ? fe->Bw : 1;
    r->Bb = fe ? fe->Bb : (a->Format == DXGI_FORMAT_UNKNOWN ? 1 : 4);

    r->Info.Magic = SVK_ALLOC_MAGIC;
    r->Info.Type = SVK_ALLOC_GENERIC;
    r->Info.SvgaFormat = svga_format(a->Format, &bpp, &rgba);
    r->Info.Bpp = bpp ? bpp : 32;
    r->Info.Rgba = rgba;
    r->Info.Width = w;
    r->Info.Height = h;
    r->Info.Depth = a->pMipInfoList[0].TexelDepth ? a->pMipInfoList[0].TexelDepth : 1;
    r->Info.MipLevels = r->Mips;
    r->Info.ArraySize = r->Layers;
    r->Info.SampleCount = a->SampleDesc.Count;
    r->Info.Pitch = (w + r->Bw - 1) / r->Bw * r->Bb;
    r->Info.Size = total_size(r);
    if (a->BindFlags & D3D10_DDI_BIND_RENDER_TARGET)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_BIND_RENDER_TARGET | SVGA3D_SURFACE_HINT_RENDERTARGET;
    /*
     * Swap chain buffers can also be read by a DX_PRESENTBLT (format
     * conversion of a flip, dxgi_present): that samples them.
     */
    if (a->BindFlags & (D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_PRESENT))
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_BIND_SHADER_RESOURCE;
    if (a->BindFlags & D3D10_DDI_BIND_VERTEX_BUFFER)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_BIND_VERTEX_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_INDEX_BUFFER)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_BIND_INDEX_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_CONSTANT_BUFFER)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_BIND_CONSTANT_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_DEPTH_STENCIL)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_BIND_DEPTH_STENCIL;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_CUBEMAP;
    else if (r->Layers > 1)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_ARRAY;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D)
        r->Info.SurfaceFlags |= SVGA3D_SURFACE_1D;
    if (r->Info.SvgaFormat == SVGA3D_FORMAT_INVALID) {
        svu_log("CreateResource: no SVGA format for DXGI %u, using RGBA8\n", a->Format);
        r->Info.SvgaFormat = SVGA3D_R8G8B8A8_UNORM;
    }

    ZeroMemory(&ai, sizeof(ai));
    ai.pPrivateDriverData = &r->Info;
    ai.PrivateDriverDataSize = sizeof(r->Info);
    ai.VidPnSourceId = a->pPrimaryDesc ? a->pPrimaryDesc->VidPnSourceId : 0;
    ai.Flags.Primary = a->pPrimaryDesc != NULL;
    ZeroMemory(&al, sizeof(al));
    al.hResource = hRT.handle;
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    if (a->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) {
        /*
         * Windows 11's dxgkrnl refuses a shared allocation that the KMD makes
         * CPU visible (AllocateCb -> E_INVALIDARG; DWM and the shell share
         * their surfaces). Windows 7 accepts it. Shared resources aren't mapped.
         */
        r->Info.Flags |= SVK_ALLOC_F_SHARED | SVK_ALLOC_F_NOCPU;
    }
    if (a->pPrimaryDesc)
        SVU_LOG_FEW(12, "CreateResource primary: source %u flags 0x%x mode %ux%u fmt %u misc 0x%x bind 0x%x\n",
                    a->pPrimaryDesc->VidPnSourceId, a->pPrimaryDesc->Flags, a->pPrimaryDesc->ModeDesc.Width,
                    a->pPrimaryDesc->ModeDesc.Height, a->pPrimaryDesc->ModeDesc.Format, a->MiscFlags,
                    a->BindFlags);
    if (create_suballocated(d, r, a))
        return;
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    {
        static LONG n;
        if (FAILED(hr) || (a->BindFlags & (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_DEPTH_STENCIL)) ||
            a->ResourceDimension != D3D10DDIRESOURCE_BUFFER ||
            InterlockedIncrement(&n) <= 3000)
            svu_log("CreateResource dim %u fmt %u %ux%ux%u mips %u layers %u bind 0x%x usage %u misc 0x%x cpu 0x%x size %u init %u -> 0x%x a%x\n",
                    a->ResourceDimension, a->Format, w, h, r->Info.Depth, r->Mips, r->Layers,
                    a->BindFlags, a->Usage, a->MiscFlags, a->MapFlags, r->Info.Size, a->pInitialDataUP != NULL, hr, ai.hAllocation);
    }
    if (FAILED(hr)) {
        d->UM->pfnSetErrorCb(d->hRTCoreLayer, hr);
        return;
    }
    r->hAlloc = ai.hAllocation;
    r->Primary = a->pPrimaryDesc != NULL;
    InterlockedIncrement(&g_live_res);
    r->Class = res_class(a->ResourceDimension, a->BindFlags, a->Usage);
    InterlockedIncrement(&g_live_class[r->Class]);
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER && a->Usage == D3D10_DDI_USAGE_DYNAMIC &&
        r->Info.Size >= SVU_SHADOW_MIN) {
        r->Shadow = VirtualAlloc(NULL, r->Info.Size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (r->Shadow && a->pInitialDataUP && a->pInitialDataUP[0].pSysMem)
            CopyMemory(r->Shadow, a->pInitialDataUP[0].pSysMem, r->Info.Width < r->Info.Size ? r->Info.Width : r->Info.Size);
        if (r->Shadow)
            ResetWriteWatch(r->Shadow, r->Info.Size);
    }

    if (a->pInitialDataUP) {
        D3DDDICB_LOCK lk;
        D3DDDICB_UNLOCK ul;
        SVGA3dCmdUpdateGBSurface *u;
        UINT s, n = r->Mips * r->Layers;
        ZeroMemory(&lk, sizeof(lk));
        lk.hAllocation = r->hAlloc;
        if (SUCCEEDED(SVU_TIMED(1, d->KT->pfnLockCb(d->hRTDevice.handle, &lk)))) {
            for (s = 0; s < n; s++) {
                const UCHAR *src = a->pInitialDataUP[s].pSysMem;
                UINT pitch, slice, rows, depth, y, z, off;
                if (src == NULL)
                    continue;
                off = sub_layout(r, s, &pitch, &slice, &rows, &depth);
                for (z = 0; z < depth; z++) {
                    for (y = 0; y < rows; y++) {
                        UINT sp = a->pInitialDataUP[s].SysMemPitch ? a->pInitialDataUP[s].SysMemPitch : pitch;
                        UINT ss = a->pInitialDataUP[s].SysMemSlicePitch ? a->pInitialDataUP[s].SysMemSlicePitch : sp * rows;
                        CopyMemory((UCHAR *)lk.pData + off + z * slice + y * pitch, src + z * ss + y * sp, pitch);
                    }
                }
            }
            if (dbg_srvdump_on() && a->ResourceDimension != D3D10DDIRESOURCE_BUFFER && a->pInitialDataUP[0].pSysMem) {
                UINT pitch, slice, rows, depth, i, off0 = sub_layout(r, 0, &pitch, &slice, &rows, &depth);
                const UCHAR *m = (const UCHAR *)lk.pData + off0, *src0 = a->pInitialDataUP[0].pSysMem;
                UINT sp = a->pInitialDataUP[0].SysMemPitch ? a->pInitialDataUP[0].SysMemPitch : pitch, y;
                for (i = 0; i < slice; i++)
                    r->InitNzMem += m[i] != 0;
                for (y = 0; y < rows; y++)
                    for (i = 0; i < pitch; i++)
                        r->InitNzSrc += src0[y * sp + i] != 0;
                svu_log("init a%x fmt %u %ux%u: nz src %u mem %u of %u (pData %p pitch %u sp %u)\n", r->hAlloc,
                        a->Format, w, h, r->InitNzSrc, r->InitNzMem, slice, lk.pData, pitch, sp);
            }
            ul.NumAllocations = 1;
            ul.phAllocations = &r->hAlloc;
            d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
            /*
             * Per subresource (UPDATE_GB_IMAGE), not UPDATE_GB_SURFACE: the
             * host path for image updates is the one the rest of the driver
             * uses (and is known good for buffers).
             */
            (void)u;
            for (s = 0; s < n; s++)
                if (a->pInitialDataUP[s].pSysMem)
                    update_image(d, r, s, NULL);
        }
    }
}

static void APIENTRY destroy_resource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    D3DDDICB_DEALLOCATE de;
    UINT st, slot;
    InterlockedIncrement(&g_destroys);
    if (r->Heap) {
        /* later uses of the range come after this buffer's draws in the stream */
        heap_mark(r->Heap, r->HeapOff / SVU_HEAP_UNIT, (r->Info.Size + SVU_HEAP_UNIT - 1) / SVU_HEAP_UNIT, FALSE);
        r->Heap = NULL;
        InterlockedDecrement(&g_sub_live);
        return;
    }
    svu_flush_why(2, d);
    for (st = 0; st < 3; st++)
        for (slot = 0; slot < 16; slot++)
            if (d->BoundCb[st][slot] == r)
                d->BoundCb[st][slot] = NULL;
    if (r->Shadow) {
        VirtualFree(r->Shadow, 0, MEM_RELEASE);
        r->Shadow = NULL;
    }
    if (r->DbgCopy) {
        HeapFree(GetProcessHeap(), 0, r->DbgCopy);
        r->DbgCopy = NULL;
    }
    if (r->hShadow) {
        /* the present/flip copy (make_shadow, make_bgra_shadow) */
        ZeroMemory(&de, sizeof(de));
        de.NumAllocations = 1;
        de.HandleList = &r->hShadow;
        d->KT->pfnDeallocateCb(d->hRTDevice.handle, &de);
        r->hShadow = 0;
    }
    if (r->hAlloc == 0 || r->Opened) {
        r->hAlloc = 0;
        return;
    }
    ZeroMemory(&de, sizeof(de));
    de.NumAllocations = 1;
    de.HandleList = &r->hAlloc;
    d->KT->pfnDeallocateCb(d->hRTDevice.handle, &de);
    InterlockedDecrement(&g_live_res);
    InterlockedDecrement(&g_live_class[r->Class & 7]);
    r->hAlloc = 0;
}

/*
 * OpenResource: another device's shared resource (Windows 11's DWM opens the
 * shell's and apps' surfaces: taskbar, Start menu, windows). Until now this
 * was a logging stub, so DWM used opened resources whose driver data was
 * whatever the runtime's memory held (random allocation handle, and since the
 * buffer heap a random Heap pointer: DWM crashed in ref_sid/destroy_resource).
 * The allocation's private data is the creator's SVK_ALLOC_INFO; the rest of
 * the description is derived from it.
 */
static void APIENTRY open_resource(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_OPENRESOURCE *a,
                                   D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRT)
{
    SVU_RESOURCE *r = RES(hRes);
    const SVK_ALLOC_INFO *in;
    UINT i;
    UNREFERENCED_PARAMETER(hDev);

    ZeroMemory(r, sizeof(*r));
    r->hRT = hRT;
    r->Opened = TRUE;
    r->Mips = r->Layers = 1;
    r->Bw = r->Bh = 1;
    r->Bb = 4;
    r->Dimension = D3D10DDIRESOURCE_TEXTURE2D;
    if (a->NumAllocations < 1 || a->pOpenAllocationInfo == NULL) {
        svu_log("OpenResource: no allocation\n");
        return;
    }
    r->hAlloc = a->pOpenAllocationInfo[0].hAllocation;
    in = a->pOpenAllocationInfo[0].pPrivateDriverData;
    if (in == NULL || a->pOpenAllocationInfo[0].PrivateDriverDataSize < sizeof(*in) || in->Magic != SVK_ALLOC_MAGIC) {
        SVU_LOG_FEW(10, "OpenResource: a%x has no driver data (%u bytes)\n", r->hAlloc,
                    a->pOpenAllocationInfo[0].PrivateDriverDataSize);
        return;
    }
    r->Info = *in;
    r->Mips = in->MipLevels ? in->MipLevels : 1;
    r->Layers = in->ArraySize ? in->ArraySize : 1;
    r->Format = DXGI_FORMAT_UNKNOWN;
    for (i = 0; i < ARRAYSIZE(g_formats); i++)
        if (g_formats[i].Svga == in->SvgaFormat) {
            r->Format = g_formats[i].Dxgi;
            r->Bw = r->Bh = g_formats[i].Bw;
            r->Bb = g_formats[i].Bb;
            break;
        }
    if (in->SurfaceFlags & SVGA3D_SURFACE_CUBEMAP)
        r->Dimension = D3D10DDIRESOURCE_TEXTURECUBE;
    else if (in->SurfaceFlags & SVGA3D_SURFACE_1D)
        r->Dimension = D3D10DDIRESOURCE_TEXTURE1D;
    else if (in->Depth > 1)
        r->Dimension = D3D10DDIRESOURCE_TEXTURE3D;
    else if (in->SvgaFormat == SVGA3D_BUFFER || (in->SurfaceFlags & (SVGA3D_SURFACE_BIND_VERTEX_BUFFER |
             SVGA3D_SURFACE_BIND_INDEX_BUFFER | SVGA3D_SURFACE_BIND_CONSTANT_BUFFER)))
        r->Dimension = D3D10DDIRESOURCE_BUFFER;
    if (r->Dimension == D3D10DDIRESOURCE_BUFFER) {
        r->Bb = 1;
        r->Format = DXGI_FORMAT_UNKNOWN;
    }
    if (in->SurfaceFlags & SVGA3D_SURFACE_BIND_RENDER_TARGET)
        r->BindFlags |= D3D10_DDI_BIND_RENDER_TARGET;
    if (in->SurfaceFlags & SVGA3D_SURFACE_BIND_SHADER_RESOURCE)
        r->BindFlags |= D3D10_DDI_BIND_SHADER_RESOURCE;
    if (in->SurfaceFlags & SVGA3D_SURFACE_BIND_DEPTH_STENCIL)
        r->BindFlags |= D3D10_DDI_BIND_DEPTH_STENCIL;
    SVU_LOG_FEW(40, "OpenResource a%x type %u %ux%u svga fmt %u dim %u flags 0x%x\n", r->hAlloc, in->Type,
                in->Width, in->Height, in->SvgaFormat, r->Dimension, (UINT)in->SurfaceFlags);
}

static void APIENTRY resource_copy_region(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst, UINT dstSub,
                                          UINT dx, UINT dy, UINT dz, D3D10DDI_HRESOURCE hSrc, UINT srcSub,
                                          const D3D10_DDI_BOX *box);

static void APIENTRY resource_copy(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst, D3D10DDI_HRESOURCE hSrc)
{
    SVU_DEVICE *d = DEV(hDev);
    SVGA3dCmdDXPredCopy *c;
    if (RES(hDst)->Heap || RES(hSrc)->Heap) {
        /* a suballocated buffer is a range of its heap */
        resource_copy_region(hDev, hDst, 0, 0, 0, 0, hSrc, 0, NULL);
        return;
    }
    c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY, sizeof(*c));
    ref_sid(d, &c->dstSid, RES(hDst), TRUE);
    ref_sid(d, &c->srcSid, RES(hSrc), FALSE);
}

static void APIENTRY resource_map(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT sub,
                                  D3D10_DDI_MAP type, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    D3DDDICB_LOCK lk;
    UINT off, pitch, slice;
    HRESULT hr;
    (void)flags;

    if (r->Shadow && type != D3D10_DDI_MAP_READ && type != D3D10_DDI_MAP_READWRITE) {
        /* the GPU copy is updated at Unmap from the pages written */
        r->Mapped = TRUE;
        r->MappedSub = sub;
        r->MappedType = type;
        out->pData = r->Shadow;
        out->RowPitch = r->Info.Width;
        out->DepthPitch = r->Info.Width;
        return;
    }
    if (r->InRing) {
        r->InRing = FALSE;        /* mapped in place again: its slots go back to it */
        rebind_cb(d, r);
    }
    if (type == D3D10_DDI_MAP_READ || type == D3D10_DDI_MAP_READWRITE) {
        SVGA3dCmdReadbackGBSurface *rb = cmd(d, SVGA_3D_CMD_READBACK_GB_SURFACE, sizeof(*rb));
        ref_sid(d, &rb->sid, r, TRUE);
    }
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = r->hAlloc;
    if (type == D3D10_DDI_MAP_WRITE_NOOVERWRITE)
        lk.Flags.IgnoreSync = 1;  /* the app promises not to touch what queued draws read */
    else
        svu_flush_why(3, d);
    hr = SVU_TIMED(2, d->KT->pfnLockCb(d->hRTDevice.handle, &lk));
    if (FAILED(hr) && lk.Flags.IgnoreSync) {
        /* VidMm refuses IgnoreSync for our VRAM segment: wait the old way */
        SVU_LOG_FEW(8, "Map type %u: IgnoreSync lock -> 0x%x, retrying\n", type, hr);
        /* a failed LockCb can leave output fields set: start from a clean struct */
        ZeroMemory(&lk, sizeof(lk));
        lk.hAllocation = r->hAlloc;
        svu_flush_why(3, d);
        hr = SVU_TIMED(2, d->KT->pfnLockCb(d->hRTDevice.handle, &lk));
    }
    if (FAILED(hr)) {
        svu_log("Map type %u sub %u -> 0x%x (res %p dim %u bind 0x%x usage %u size %u mapped %u hAlloc 0x%x)\n",
                type, sub, hr, r, r->Dimension, r->BindFlags, r->Usage, r->Info.Size, r->Mapped,
                (UINT)r->hAlloc);
        d->UM->pfnSetErrorCb(d->hRTCoreLayer, hr);
        return;
    }
    off = sub_layout(r, sub, &pitch, &slice, NULL, NULL);
    r->Mapped = TRUE;
    r->MappedSub = sub;
    r->MappedType = type;
    out->pData = (UCHAR *)lk.pData + off;
    out->RowPitch = pitch;
    out->DepthPitch = slice;
}

static void update_image(SVU_DEVICE *d, SVU_RESOURCE *r, UINT sub, const D3D10_DDI_BOX *box)
{
    SVGA3dCmdUpdateGBImage *u = cmd(d, SVGA_3D_CMD_UPDATE_GB_IMAGE, sizeof(*u));
    UINT mip = sub % r->Mips;
    ref_sid(d, &u->image.sid, r, TRUE);
    u->image.face = sub / r->Mips;
    u->image.mipmap = mip;
    if (box) {
        u->box.x = box->left;
        u->box.y = box->top;
        u->box.z = box->front;
        u->box.w = box->right - box->left;
        u->box.h = box->bottom - box->top;
        u->box.d = box->back - box->front;
    } else {
        u->box.w = mip_dim(r->Info.Width, mip);
        u->box.h = mip_dim(r->Info.Height, mip);
        u->box.d = r->Dimension == D3D10DDIRESOURCE_TEXTURE3D ? mip_dim(r->Info.Depth, mip) : 1;
    }
}

static void APIENTRY resource_unmap(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT sub)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    D3DDDICB_UNLOCK ul;
    (void)sub;
    if (!r->Mapped)
        return;
    if (r->Shadow && r->MappedType != D3D10_DDI_MAP_READ && r->MappedType != D3D10_DDI_MAP_READWRITE) {
        /*
         * Per call, not static: every dynamic buffer comes here now, from any
         * of the process's threads (DWM has several devices), and a shared
         * page list raced into garbage ranges.
         */
        PVOID stackPages[64], *pages = stackPages;
        ULONG_PTR maxp = ((ULONG_PTR)r->Info.Size + 4095) / 4096, n, i;
        ULONG psize;
        UINT lo = ~0u, hi = 0, wr;
        D3DDDICB_LOCK lk;
        r->Mapped = FALSE;
        if (maxp > ARRAYSIZE(stackPages) &&
            (pages = HeapAlloc(GetProcessHeap(), 0, maxp * sizeof(PVOID))) == NULL)
            return;
        n = maxp;
        wr = GetWriteWatch(WRITE_WATCH_FLAG_RESET, r->Shadow, r->Info.Size, pages, &n, &psize);
        for (i = 0; wr == 0 && i < n; i++) {
            UINT off = (UINT)((UCHAR *)pages[i] - r->Shadow);
            UINT len;
            if ((UCHAR *)pages[i] < r->Shadow || off >= r->Info.Size)
                continue;
            len = off + psize > r->Info.Size ? r->Info.Size - off : psize;
            if (off < lo) lo = off;
            if (off + len > hi) hi = off + len;
        }
        if (pages != stackPages)
            HeapFree(GetProcessHeap(), 0, pages);
        if (wr != 0 || hi == 0)
            return;
        /*
         * A buffer's bytes are Info.Width; Info.Size can be larger (a typed
         * buffer's layout counts 4 bytes per "texel"). A device copy past the
         * end of the buffer surface made the host GPU fault (amdgpu reset,
         * "context is guilty of a hard recovery").
         */
        if (hi > r->Info.Width)
            hi = r->Info.Width;
        if (lo >= hi)
            return;
        /*
         * No GPU round trip: the written range goes through the upload ring,
         * with a copy into the buffer queued after the draws that read the old
         * contents (constant buffers too: no renaming, their bindings stay).
         */
        if (r->InRing) {
            r->InRing = FALSE;
            rebind_cb(d, r);
            lo = 0;
            hi = r->Info.Width;
        }
        {
            UINT at = lo;
            while (at < hi) {
                UINT len = hi - at > SVU_UP_SIZE ? SVU_UP_SIZE : hi - at;
                if (!upload_to(d, r, at, r->Shadow + at, len))
                    break;
                at += len;
            }
            if (at >= hi) {
                InterlockedIncrement(&g_map_upload);
                return;
            }
            lo = at;        /* upload ring unavailable: the rest the old way */
        }
        ZeroMemory(&lk, sizeof(lk));
        lk.hAllocation = r->hAlloc;
        if (r->MappedType == D3D10_DDI_MAP_WRITE_NOOVERWRITE)
            lk.Flags.IgnoreSync = 1;
        else
            svu_flush_why(4, d);                   /* queued draws still read the old contents */
        if (FAILED(SVU_TIMED(3, d->KT->pfnLockCb(d->hRTDevice.handle, &lk)))) {
            ZeroMemory(&lk, sizeof(lk));
            lk.hAllocation = r->hAlloc;
            svu_flush_why(4, d);
            if (FAILED(SVU_TIMED(3, d->KT->pfnLockCb(d->hRTDevice.handle, &lk))))
                return;
        }
        CopyMemory((UCHAR *)lk.pData + lo, r->Shadow + lo, hi - lo);
        ul.NumAllocations = 1;
        ul.phAllocations = &r->hAlloc;
        d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
        {
            D3D10_DDI_BOX box = { (LONG)lo, 0, 0, (LONG)hi, 1, 1 };
            update_image(d, r, 0, &box);
        }
        return;
    }
    ul.NumAllocations = 1;
    ul.phAllocations = &r->hAlloc;
    d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
    r->Mapped = FALSE;
    /* the host copy needs the new data (staging uploads too: a copy reads the host copy) */
    if (r->MappedType != D3D10_DDI_MAP_READ)
        update_image(d, r, r->MappedSub, NULL);
}

static SVU_RESOURCE *cb_ring(SVU_DEVICE *d, UINT idx)
{
    SVU_RESOURCE *r;
    D3DDDICB_ALLOCATE al;
    D3DDDI_ALLOCATIONINFO ai;
    UINT bpp, rgba;
    HRESULT hr;

    if (d->CbChunk[idx] || d->CbRingFailed)
        return d->CbChunk[idx];
    r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r));
    if (r == NULL) {
        d->CbRingFailed = TRUE;
        return NULL;
    }
    r->Dimension = D3D10DDIRESOURCE_BUFFER;
    r->Format = DXGI_FORMAT_UNKNOWN;
    r->BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;
    r->Mips = r->Layers = 1;
    r->Bw = r->Bh = r->Bb = 1;
    r->Info.Magic = SVK_ALLOC_MAGIC;
    r->Info.Type = SVK_ALLOC_GENERIC;
    r->Info.SvgaFormat = svga_format(DXGI_FORMAT_UNKNOWN, &bpp, &rgba);
    r->Info.Bpp = 8;
    r->Info.Width = SVU_CBRING_SIZE;
    r->Info.Height = r->Info.Depth = r->Info.MipLevels = r->Info.ArraySize = 1;
    r->Info.Pitch = r->Info.Size = SVU_CBRING_SIZE;
    r->Info.SurfaceFlags = SVGA3D_SURFACE_BIND_CONSTANT_BUFFER;
    ZeroMemory(&ai, sizeof(ai));
    ai.pPrivateDriverData = &r->Info;
    ai.PrivateDriverDataSize = sizeof(r->Info);
    ZeroMemory(&al, sizeof(al));
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    if (idx == 0 || FAILED(hr))
        svu_log("constant buffer ring chunk %u (%u KB) -> 0x%x\n", idx, SVU_CBRING_SIZE / 1024, hr);
    if (FAILED(hr)) {
        HeapFree(GetProcessHeap(), 0, r);
        d->CbRingFailed = TRUE;
        return NULL;
    }
    r->hAlloc = ai.hAllocation;
    d->CbChunk[idx] = r;
    return r;
}

/*
 * Constant buffer update without a GPU round trip per call: the data goes
 * to a fresh slice of one of 8 ring chunks (separate allocations), its host
 * copy is updated in stream order and the buffer's slots are rebound to it.
 * After each submission writing moves to the next chunk, so locking a chunk
 * (which waits for submitted work that uses it) rarely has to wait. Chunks
 * can't stay locked: VidMm refuses to render with a locked allocation and
 * IgnoreSync locks of our VRAM segment.
 */
static BOOL cb_update_ring(SVU_DEVICE *d, SVU_RESOURCE *r, const void *data)
{
    SVU_RESOURCE *ring;
    UINT size = r->Info.Width, need = (size + 255) & ~255u;
    D3DDDICB_LOCK lk;
    D3DDDICB_UNLOCK ul;
    D3D10_DDI_BOX box;
    HRESULT hr;

    if (need == 0 || need > 64 * 1024 || d->CbRingFailed)
        return FALSE;
    if (d->CbAdvance || d->CbRingOff + need > SVU_CBRING_SIZE) {
        UINT st, slot;
        d->CbCur = (d->CbCur + 1) % 8;
        d->CbRingOff = 0;
        d->CbAdvance = FALSE;
        /*
         * This chunk is about to be overwritten: constant buffers still bound
         * to slices of it go back to their own buffers (which got a copy of
         * every ring update, below). Without this a buffer written once and
         * then used for many frames read whatever later went into its old
         * slice (DWM: garbage constants, host GPU hang).
         */
        d->CbGen[d->CbCur]++;
        for (st = 0; st < 3; st++)
            for (slot = 0; slot < 16; slot++) {
                SVU_RESOURCE *b = d->BoundCb[st][slot];
                if (b && b->InRing && b->RingIdx == d->CbCur) {
                    b->InRing = FALSE;
                    rebind_cb(d, b);
                }
            }
    }
    ring = cb_ring(d, d->CbCur);
    if (ring == NULL)
        return FALSE;
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = ring->hAlloc;
    lk.Flags.WriteOnly = 1;
    hr = SVU_TIMED(4, d->KT->pfnLockCb(d->hRTDevice.handle, &lk));
    if (FAILED(hr)) {
        static LONG m;
        if (InterlockedIncrement(&m) <= 5)
            svu_log("cb ring: lock failed 0x%x\n", hr);
        return FALSE;
    }
    CopyMemory((UCHAR *)lk.pData + d->CbRingOff, data, size);
    ul.NumAllocations = 1;
    ul.phAllocations = &ring->hAlloc;
    d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
    box.left = d->CbRingOff;
    box.right = d->CbRingOff + size;
    box.top = box.front = 0;
    box.bottom = box.back = 1;
    update_image(d, ring, 0, &box);
    {
        /* keep the buffer's own copy current too (rebinding to it later is then always right) */
        SVGA3dCmdDXPredCopyRegion *c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY_REGION, sizeof(*c));
        ref_sid(d, &c->dstSid, r, TRUE);
        ref_sid(d, &c->srcSid, ring, FALSE);
        c->box.x = 0;
        c->box.srcx = d->CbRingOff;
        c->box.w = size;
        c->box.h = c->box.d = 1;
    }
    r->InRing = TRUE;
    r->RingChunk = ring;
    r->RingOff = d->CbRingOff;
    r->RingIdx = d->CbCur;
    r->RingGen = d->CbGen[d->CbCur];
    d->CbRingOff += need;
    rebind_cb(d, r);
    return TRUE;
}

static void APIENTRY update_subresource_up(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT sub,
                                           const D3D10_DDI_BOX *box, const VOID *data, UINT rowPitch,
                                           UINT depthPitch)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    D3DDDICB_LOCK lk;
    D3DDDICB_UNLOCK ul;
    UINT off, pitch, slice, rows, depth, x0 = 0, y0 = 0, z0 = 0, bytes, nrows, nz, y, z;
    UINT mip = sub % r->Mips;

    if (r->hAlloc == 0 || data == NULL)
        return;
    {
        static LONG n;
        LONG k = InterlockedIncrement(&n);
        if (k <= 40 || k % 1000 == 0)
            svu_log("UpdateSubresourceUP #%ld bind 0x%x usage %u dim %u width %u sub %u box %d,%d-%d,%d\n", k, r->BindFlags,
                    r->Usage, r->Dimension, r->Info.Width, sub, box ? (int)box->left : -1, box ? (int)box->top : -1,
                    box ? (int)box->right : -1, box ? (int)box->bottom : -1);
    }
    if ((r->BindFlags & D3D10_DDI_BIND_CONSTANT_BUFFER) && dbg_srvdump_on() &&
        (box == NULL || (box->left == 0 && (UINT)box->right >= r->Info.Width))) {
        if (r->DbgCopy == NULL)
            r->DbgCopy = HeapAlloc(GetProcessHeap(), 0, r->Info.Width);
        if (r->DbgCopy)
            CopyMemory(r->DbgCopy, data, r->Info.Width);
    }
    if ((r->BindFlags & D3D10_DDI_BIND_CONSTANT_BUFFER) &&
        (box == NULL || (box->left == 0 && (UINT)box->right >= r->Info.Width)) && cb_update_ring(d, r, data))
        return;
    if (r->InRing) {
        r->InRing = FALSE;        /* written in place again: its slots go back to it */
        rebind_cb(d, r);
    }
    off = sub_layout(r, sub, &pitch, &slice, &rows, &depth);
    if (box) {
        x0 = box->left / r->Bw * r->Bb;
        y0 = box->top / r->Bh;
        z0 = box->front;
        bytes = (box->right - box->left + r->Bw - 1) / r->Bw * r->Bb;
        nrows = (box->bottom - box->top + r->Bh - 1) / r->Bh;
        nz = box->back - box->front;
    } else {
        bytes = pitch;
        nrows = rows;
        nz = depth;
    }
    if (r->Dimension == D3D10DDIRESOURCE_BUFFER) {
        nrows = 1;
        nz = 1;
    }
    svu_flush_why(6, d);                   /* earlier draws see the old contents */
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = r->hAlloc;
    if (FAILED(SVU_TIMED(5, d->KT->pfnLockCb(d->hRTDevice.handle, &lk))))
        return;
    for (z = 0; z < nz; z++)
        for (y = 0; y < nrows; y++)
            CopyMemory((UCHAR *)lk.pData + off + (z0 + z) * slice + (y0 + y) * pitch + x0,
                       (const UCHAR *)data + z * depthPitch + y * rowPitch, bytes);
    ul.NumAllocations = 1;
    ul.phAllocations = &r->hAlloc;
    d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
    (void)mip;
    update_image(d, r, sub, box);
}

static void APIENTRY resource_copy_region(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst, UINT dstSub,
                                          UINT dx, UINT dy, UINT dz, D3D10DDI_HRESOURCE hSrc, UINT srcSub,
                                          const D3D10_DDI_BOX *box)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *src = RES(hSrc);
    SVGA3dCmdDXPredCopyRegion *c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY_REGION, sizeof(*c));
    UINT mip = srcSub % src->Mips;
    ref_sid(d, &c->dstSid, RES(hDst), TRUE);
    ref_sid(d, &c->srcSid, src, FALSE);
    c->dstSubResource = dstSub;
    c->srcSubResource = srcSub;
    c->box.x = dx + (RES(hDst)->Heap ? RES(hDst)->HeapOff : 0);
    c->box.y = dy;
    c->box.z = dz;
    if (box) {
        c->box.srcx = box->left + (src->Heap ? src->HeapOff : 0);
        c->box.srcy = box->top;
        c->box.srcz = box->front;
        c->box.w = box->right - box->left;
        c->box.h = box->bottom - box->top;
        c->box.d = box->back - box->front;
    } else {
        c->box.srcx = src->Heap ? src->HeapOff : 0;
        c->box.w = mip_dim(src->Info.Width, mip);
        c->box.h = mip_dim(src->Info.Height, mip);
        c->box.d = src->Dimension == D3D10DDIRESOURCE_TEXTURE3D ? mip_dim(src->Info.Depth, mip) : 1;
    }
}

/* ------------------------------------------------------------------ */
/* Views                                                               */
/* ------------------------------------------------------------------ */

static void APIENTRY create_rtv(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATERENDERTARGETVIEW *a,
                                D3D10DDI_HRENDERTARGETVIEW hView, D3D10DDI_HRTRENDERTARGETVIEW hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDefineRenderTargetView *c;
    UINT bpp, rgba;
    (void)hRT;
    v->Id = id_alloc(d, SVU_ID_RTV);
    v->Res = RES(a->hDrvResource);
    svu_log("view %s id %u a%x fmt %u dim %u\n", "RTV", v->Id, v->Res ? v->Res->hAlloc : 0, a->Format, a->ResourceDimension);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_RENDERTARGET_VIEW, sizeof(*c));
    c->renderTargetViewId = v->Id;
    ref_sid(d, &c->sid, v->Res, TRUE);
    c->format = svga_format(a->Format, &bpp, &rgba);
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER) {
        c->resourceDimension = SVGA3D_RESOURCE_BUFFER;
        c->desc.buffer.firstElement = a->Buffer.FirstElement;
        c->desc.buffer.numElements = a->Buffer.NumElements;
    } else {
        c->resourceDimension = a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ? SVGA3D_RESOURCE_TEXTURE2D
                                                                                   : a->ResourceDimension;
        c->desc.tex.mipSlice = a->Tex2D.MipSlice;
        c->desc.tex.firstArraySlice = a->Tex2D.FirstArraySlice;
        c->desc.tex.arraySize = a->Tex2D.ArraySize ? a->Tex2D.ArraySize : 1;
    }
    view_track(d, v, SVGA_3D_CMD_DX_DEFINE_RENDERTARGET_VIEW, SVGA_3D_CMD_DX_DESTROY_RENDERTARGET_VIEW, c,
               sizeof(*c), TRUE);
}

static void APIENTRY destroy_rtv(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hView)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDestroyRenderTargetView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_RENDERTARGET_VIEW, sizeof(*c));
    c->renderTargetViewId = v->Id;
    id_free(DEV(hDev), SVU_ID_RTV, v->Id);
    view_untrack(DEV(hDev), v);
}

static void APIENTRY create_srv(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *a,
                                D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDefineShaderResourceView *c;
    UINT bpp, rgba;
    (void)hRT;
    v->Id = id_alloc(d, SVU_ID_SRV);
    v->Res = RES(a->hDrvResource);
    svu_log("view %s id %u a%x fmt %u dim %u mip %u+%u slice %u+%u\n", "SRV", v->Id, v->Res ? v->Res->hAlloc : 0,
            a->Format, a->ResourceDimension, a->Tex2D.MostDetailedMip, a->Tex2D.MipLevels,
            a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_SHADERRESOURCE_VIEW, sizeof(*c));
    c->shaderResourceViewId = v->Id;
    v->Format = a->Format;
    v->Dim = a->ResourceDimension;
    ref_sid(d, &c->sid, v->Res, FALSE);
    c->format = svga_format(a->Format, &bpp, &rgba);
    c->resourceDimension = a->ResourceDimension;
    switch (a->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        c->desc.buffer.firstElement = a->Buffer.FirstElement;
        c->desc.buffer.numElements = a->Buffer.NumElements;
        break;
    case D3D11DDIRESOURCE_BUFFEREX:
        c->desc.bufferex.firstElement = a->BufferEx.FirstElement;
        c->desc.bufferex.numElements = a->BufferEx.NumElements;
        c->desc.bufferex.flags = a->BufferEx.Flags;
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        c->desc.tex.mostDetailedMip = a->Tex3D.MostDetailedMip;
        c->desc.tex.mipLevels = a->Tex3D.MipLevels;
        c->desc.tex.arraySize = 1;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        c->desc.tex.mostDetailedMip = a->TexCube.MostDetailedMip;
        c->desc.tex.mipLevels = a->TexCube.MipLevels;
        c->desc.tex.firstArraySlice = a->TexCube.First2DArrayFace;
        c->desc.tex.arraySize = a->TexCube.NumCubes;
        break;
    default:   /* 1D and 2D have the same layout */
        c->desc.tex.mostDetailedMip = a->Tex2D.MostDetailedMip;
        c->desc.tex.firstArraySlice = a->Tex2D.FirstArraySlice;
        c->desc.tex.mipLevels = a->Tex2D.MipLevels;
        c->desc.tex.arraySize = a->Tex2D.ArraySize;
        break;
    }
    v->Mip0 = c->desc.tex.mostDetailedMip;
    v->Mips = c->desc.tex.mipLevels;
    v->Slice0 = c->desc.tex.firstArraySlice;
    v->Slices = c->desc.tex.arraySize;
    view_track(d, v, SVGA_3D_CMD_DX_DEFINE_SHADERRESOURCE_VIEW, SVGA_3D_CMD_DX_DESTROY_SHADERRESOURCE_VIEW, c,
               sizeof(*c), FALSE);
}

static void APIENTRY destroy_srv(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hView)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDestroyShaderResourceView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_SHADERRESOURCE_VIEW, sizeof(*c));
    UINT i;
    c->shaderResourceViewId = v->Id;
    for (i = 0; i < 16; i++)
        if (DEV(hDev)->PsSrv[i] == v)
            DEV(hDev)->PsSrv[i] = NULL;
    id_free(DEV(hDev), SVU_ID_SRV, v->Id);
    view_untrack(DEV(hDev), v);
}

static void APIENTRY gen_mips(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hView)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXGenMips *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_GENMIPS, sizeof(*c));
    c->shaderResourceViewId = v->Id;
}

static void APIENTRY create_dsv(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *a,
                                D3D10DDI_HDEPTHSTENCILVIEW hView, D3D10DDI_HRTDEPTHSTENCILVIEW hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDefineDepthStencilView *c;
    UINT bpp, rgba;
    (void)hRT;
    v->Id = id_alloc(d, SVU_ID_DSV);
    v->Res = RES(a->hDrvResource);
    svu_log("view %s id %u a%x fmt %u dim %u\n", "DSV", v->Id, v->Res ? v->Res->hAlloc : 0, a->Format, a->ResourceDimension);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_DEPTHSTENCIL_VIEW, sizeof(*c));
    c->depthStencilViewId = v->Id;
    ref_sid(d, &c->sid, v->Res, TRUE);
    c->format = svga_format(a->Format, &bpp, &rgba);
    c->resourceDimension = a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ? SVGA3D_RESOURCE_TEXTURE2D
                                                                               : a->ResourceDimension;
    c->mipSlice = a->Tex2D.MipSlice;
    c->firstArraySlice = a->Tex2D.FirstArraySlice;
    c->arraySize = a->Tex2D.ArraySize ? a->Tex2D.ArraySize : 1;
    c->flags = (SVGA3DCreateDSViewFlags)a->Flags;
    view_track(d, v, SVGA_3D_CMD_DX_DEFINE_DEPTHSTENCIL_VIEW, SVGA_3D_CMD_DX_DESTROY_DEPTHSTENCIL_VIEW, c,
               sizeof(*c), TRUE);
}

static void APIENTRY destroy_dsv(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hView)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDestroyDepthStencilView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_DEPTHSTENCIL_VIEW, sizeof(*c));
    c->depthStencilViewId = v->Id;
    id_free(DEV(hDev), SVU_ID_DSV, v->Id);
    view_untrack(DEV(hDev), v);
}

static void APIENTRY clear_dsv(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hView, UINT flags,
                               FLOAT depth, UINT8 stencil)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXClearDepthStencilView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_CLEAR_DEPTHSTENCIL_VIEW, sizeof(*c));
    c->flags = (UINT16)(((flags & D3D10_DDI_CLEAR_DEPTH) ? SVGA3D_CLEAR_DEPTH : 0) |
                        ((flags & D3D10_DDI_CLEAR_STENCIL) ? SVGA3D_CLEAR_STENCIL : 0));
    c->stencil = stencil;
    c->depthStencilViewId = v->Id;
    c->depth = depth;
}

static void APIENTRY clear_rtv(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hView, FLOAT rgba[4])
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXClearRenderTargetView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_CLEAR_RENDERTARGET_VIEW, sizeof(*c));
    c->renderTargetViewId = v->Id;
    c->rgba.r = rgba[0];
    c->rgba.g = rgba[1];
    c->rgba.b = rgba[2];
    c->rgba.a = rgba[3];
}

static void APIENTRY set_render_targets(D3D10DDI_HDEVICE hDev, const D3D10DDI_HRENDERTARGETVIEW *rtvs,
                                        UINT n, UINT clear, D3D10DDI_HDEPTHSTENCILVIEW dsv,
                                        const D3D11DDI_HUNORDEREDACCESSVIEW *uavs, const UINT *counts,
                                        UINT uavStart, UINT nUav, UINT uavFirst, UINT uavCount)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT i, total = n + clear;
    SVGA3dCmdDXSetRenderTargets *c;
    UINT32 *ids;
    (void)uavs; (void)counts; (void)uavStart; (void)nUav; (void)uavFirst; (void)uavCount;
    c = cmd(d, SVGA_3D_CMD_DX_SET_RENDERTARGETS, sizeof(*c) + total * sizeof(UINT32));
    c->depthStencilViewId = dsv.pDrvPrivate ? ((SVU_VIEW *)dsv.pDrvPrivate)->Id : SVGA3D_INVALID_ID;
    ids = (UINT32 *)(c + 1);
    for (i = 0; i < total; i++)
        ids[i] = (i < n && rtvs[i].pDrvPrivate) ? ((SVU_VIEW *)rtvs[i].pDrvPrivate)->Id : SVGA3D_INVALID_ID;
}

static void APIENTRY set_viewports(D3D10DDI_HDEVICE hDev, UINT n, UINT clear, const D3D10_DDI_VIEWPORT *vp)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT i;
    SVGA3dViewport *out;
    (void)clear;
    out = (SVGA3dViewport *)((SVGA3dCmdDXSetViewports *)cmd(d, SVGA_3D_CMD_DX_SET_VIEWPORTS,
                              sizeof(SVGA3dCmdDXSetViewports) + n * sizeof(SVGA3dViewport)) + 1);
    for (i = 0; i < n; i++) {
        out[i].x = vp[i].TopLeftX;
        out[i].y = vp[i].TopLeftY;
        out[i].width = vp[i].Width;
        out[i].height = vp[i].Height;
        out[i].minDepth = vp[i].MinDepth;
        out[i].maxDepth = vp[i].MaxDepth;
    }
}

/* ------------------------------------------------------------------ */
/* Shaders and drawing                                                 */
/* ------------------------------------------------------------------ */

/*
 * The shader token stream as the runtime gives it, followed by vmvga's
 * signature block (SVGA3dDXShaderSignatureHeader + entries) built from the
 * DDI's stage I/O signatures, so the host knows the system values
 * (SV_Position, SV_VertexID...) without guessing.
 */
/*
 * Interpolation mode of each pixel shader input register (dcl_input_ps*).
 * The DDI's signatures carry no component types and vmvga refuses a generic
 * input whose type it can't infer (int and float uses): an interpolated
 * input is float by definition, so we can say so.
 */
static void ps_input_interp(const UINT *code, UINT interp[32])
{
    UINT len = code[1], i = 2;
    while (i < len) {
        UINT tok = code[i], op = tok & 0x7ff;
        UINT n = op == VGPU10_OPCODE_CUSTOMDATA ? code[i + 1] : (tok >> 24) & 0x7f;
        if (n == 0)
            break;
        if (op == VGPU10_OPCODE_DCL_INPUT_PS || op == VGPU10_OPCODE_DCL_INPUT_PS_SGV ||
            op == VGPU10_OPCODE_DCL_INPUT_PS_SIV) {
            UINT j = i + 1, k;
            while ((code[j - 1] & 0x80000000u) && j < i + n)   /* extended opcode tokens */
                j++;
            k = j + 1 + ((code[j] & 0x80000000u) ? 1 : 0);     /* skip an extended operand token */
            if (k < i + n && code[k] < 32)
                interp[code[k]] = (tok >> 11) & 0xf;
        }
        i += n;
    }
}

/*
 * One signature entry per generic register: HLSL packs several variables
 * into one register (e.g. a scalar in .x and a vector in .yzw), and the
 * DDI lists them as separate entries without names. vmvga names generic
 * entries by their order and links VS outputs to PS inputs by those
 * names, so a PS input covering components of two packed VS outputs read
 * zeros for some of them (Chupathingy a10: vertex colors -> black map,
 * finding 28). Merging the masks keeps whole registers linked.
 */
static UINT merge_signature(const D3D10DDIARG_SIGNATURE_ENTRY *in, UINT n, D3D10DDIARG_SIGNATURE_ENTRY *out)
{
    UINT i, j, m = 0;
    for (i = 0; i < n && m < 64; i++) {
        if (in[i].SystemValue == 0) {
            for (j = 0; j < m; j++)
                if (out[j].SystemValue == 0 && out[j].Register == in[i].Register)
                    break;
            if (j < m) {
                out[j].Mask |= in[i].Mask;
                continue;
            }
        }
        out[m++] = in[i];
    }
    return m;
}

static void create_shader(SVU_DEVICE *d, const UINT *code, D3D10DDI_HSHADER hShader, UINT type,
                          const D3D10DDIARG_STAGE_IO_SIGNATURES *sig)
{
    SVU_SHADER *s = hShader.pDrvPrivate;
    UINT bytes = code[1] * 4;               /* token 1 = program length in DWORDs */
    D3D10DDIARG_SIGNATURE_ENTRY ins[64], outs[64];
    D3D10DDIARG_STAGE_IO_SIGNATURES merged;
    UINT nin = merge_signature(sig ? sig->pInputSignature : NULL, sig ? sig->NumInputSignatureEntries : 0, ins);
    UINT nout = merge_signature(sig ? sig->pOutputSignature : NULL, sig ? sig->NumOutputSignatureEntries : 0, outs);
    UINT sigBytes = sizeof(SVGA3dDXShaderSignatureHeader) + (nin + nout) * sizeof(SVGA3dDXShaderSignatureEntry);
    SVK_UCMD_SHADER_BODY *b;
    SVGA3dDXShaderSignatureHeader *sh;
    SVGA3dDXShaderSignatureEntry *e;
    UINT i, interp[32];

    ZeroMemory(interp, sizeof(interp));
    if (type == SVGA3D_SHADERTYPE_PS)
        ps_input_interp(code, interp);
    s->Id = id_alloc(d, SVU_ID_SHADER);
    s->Type = type;
    b = cmd(d, SVK_UCMD_SHADER, sizeof(*b) + bytes + sigBytes);
    b->ShaderId = s->Id;
    b->Type = type;
    b->Bytes = bytes + sigBytes;
    CopyMemory(b + 1, code, bytes);
    sh = (SVGA3dDXShaderSignatureHeader *)((UCHAR *)(b + 1) + bytes);
    sh->headerVersion = SVGADX_SIGNATURE_HEADER_VERSION_0;
    sh->numInputSignatures = nin;
    sh->numOutputSignatures = nout;
    sh->numPatchConstantSignatures = 0;
    e = (SVGA3dDXShaderSignatureEntry *)(sh + 1);
    merged.pInputSignature = ins;
    merged.pOutputSignature = outs;
    sig = &merged;
    for (i = 0; i < nin + nout; i++, e++) {
        const D3D10DDIARG_SIGNATURE_ENTRY *in = i < nin ? &sig->pInputSignature[i]
                                                         : &sig->pOutputSignature[i - nin];
        e->registerIndex = in->Register;
        e->semanticName = (SVGA3dDXSignatureSemanticName)in->SystemValue;   /* same numbering */
        e->mask = in->Mask;
        e->componentType = SVGADX_SIGNATURE_REGISTER_COMPONENT_UNKNOWN;     /* host infers */
        if (i < nin && type == SVGA3D_SHADERTYPE_PS && in->SystemValue == 0 && in->Register < 32 &&
            interp[in->Register] >= VGPU10_INTERPOLATION_LINEAR)
            e->componentType = SVGADX_SIGNATURE_REGISTER_COMPONENT_FLOAT;
        /*
         * Vertex/geometry shader outputs feed the interpolators: float. vmvga
         * refuses an output it can't type ("integer-ambiguous", e.g. a
         * register written by a mov of a value also used as an int), and
         * the whole map then drew nothing (Chupathingy a10, finding 27).
         */
        if (i >= nin && type != SVGA3D_SHADERTYPE_PS && in->SystemValue == 0)
            e->componentType = SVGADX_SIGNATURE_REGISTER_COMPONENT_FLOAT;
        e->minPrecision = 0;
    }
    svu_log("CreateShader id %u type %u %u bytes, signatures %u in %u out\n", s->Id, type, bytes, nin, nout);
    {
        /* dbg-dumpsh: C:\svgadrv\logs\sh-<id>.bin = type, nin, nout, entries (4 dwords each), code */
        static int dump = -1;
        if (dump < 0)
            dump = dbg_flag("dumpsh");
        if (dump > 0) {
            char path[64];
            HANDLE f;
            DWORD w;
            wsprintfA(path, "C:\\svgadrv\\logs\\sh-%u.bin", s->Id);
            f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                UINT hdr[3] = { type, nin, nout }, k;
                WriteFile(f, hdr, sizeof(hdr), &w, NULL);
                for (k = 0; k < nin + nout; k++) {
                    const D3D10DDIARG_SIGNATURE_ENTRY *x = k < nin ? &ins[k] : &outs[k - nin];
                    UINT ent[4] = { (UINT)x->SystemValue, x->Register, x->Mask, 0 };
                    WriteFile(f, ent, sizeof(ent), &w, NULL);
                }
                WriteFile(f, code, bytes, &w, NULL);
                CloseHandle(f);
            }
        }
    }
}

static void APIENTRY create_vs(D3D10DDI_HDEVICE hDev, const UINT *code, D3D10DDI_HSHADER hShader,
                               D3D10DDI_HRTSHADER hRT, const D3D10DDIARG_STAGE_IO_SIGNATURES *sig)
{
    (void)hRT;
    create_shader(DEV(hDev), code, hShader, SVGA3D_SHADERTYPE_VS, sig);
}

static void APIENTRY create_ps(D3D10DDI_HDEVICE hDev, const UINT *code, D3D10DDI_HSHADER hShader,
                               D3D10DDI_HRTSHADER hRT, const D3D10DDIARG_STAGE_IO_SIGNATURES *sig)
{
    (void)hRT;
    create_shader(DEV(hDev), code, hShader, SVGA3D_SHADERTYPE_PS, sig);
}

static void APIENTRY destroy_shader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hShader)
{
    SVU_SHADER *s = hShader.pDrvPrivate;
    SVGA3dCmdDXDestroyShader *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_SHADER, sizeof(*c));
    c->shaderId = s->Id;
    id_free(DEV(hDev), SVU_ID_SHADER, s->Id);
}

static void set_shader(SVU_DEVICE *d, D3D10DDI_HSHADER h, UINT type)
{
    SVGA3dCmdDXSetShader *c = cmd(d, SVGA_3D_CMD_DX_SET_SHADER, sizeof(*c));
    c->shaderId = h.pDrvPrivate ? ((SVU_SHADER *)h.pDrvPrivate)->Id : SVGA3D_INVALID_ID;
    c->type = type;
    if (type - SVGA3D_SHADERTYPE_VS < 3)
        d->CurShader[type - SVGA3D_SHADERTYPE_VS] = c->shaderId;
}

static void APIENTRY vs_set_shader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER h) { set_shader(DEV(hDev), h, SVGA3D_SHADERTYPE_VS); }
static void APIENTRY ps_set_shader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER h) { set_shader(DEV(hDev), h, SVGA3D_SHADERTYPE_PS); }

static void APIENTRY ia_set_topology(D3D10DDI_HDEVICE hDev, D3D10_DDI_PRIMITIVE_TOPOLOGY t)
{
    SVGA3dCmdDXSetTopology *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_TOPOLOGY, sizeof(*c));
    switch (t) {
    case D3D10_DDI_PRIMITIVE_TOPOLOGY_POINTLIST:     c->topology = SVGA3D_PRIMITIVE_POINTLIST; break;
    case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST:      c->topology = SVGA3D_PRIMITIVE_LINELIST; break;
    case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP:     c->topology = SVGA3D_PRIMITIVE_LINESTRIP; break;
    case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: c->topology = SVGA3D_PRIMITIVE_TRIANGLESTRIP; break;
    default:                                         c->topology = SVGA3D_PRIMITIVE_TRIANGLELIST; break;
    }
}

static void APIENTRY ia_set_input_layout(D3D10DDI_HDEVICE hDev, D3D10DDI_HELEMENTLAYOUT h)
{
    SVGA3dCmdDXSetInputLayout *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_INPUT_LAYOUT, sizeof(*c));
    c->elementLayoutId = h.pDrvPrivate ? *(UINT *)h.pDrvPrivate : SVGA3D_INVALID_ID;
}

/* ------------------------------------------------------------------ */
/* Input layouts and pipeline state objects                            */
/* ------------------------------------------------------------------ */

static void APIENTRY create_element_layout(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATEELEMENTLAYOUT *a,
                                           D3D10DDI_HELEMENTLAYOUT h, D3D10DDI_HRTELEMENTLAYOUT hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT *id = h.pDrvPrivate, i, n = a->NumElements, bpp, rgba;
    SVGA3dCmdDXDefineElementLayout *c;
    SVGA3dInputElementDesc *e;
    (void)hRT;
    *id = id_alloc(d, SVU_ID_ELEMENT);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_ELEMENTLAYOUT, sizeof(*c) + n * sizeof(*e));
    c->elementLayoutId = *id;
    e = (SVGA3dInputElementDesc *)(c + 1);
    for (i = 0; i < n; i++) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC *in = &a->pVertexElements[i];
        e[i].inputSlot = in->InputSlot;
        e[i].alignedByteOffset = in->AlignedByteOffset;
        e[i].format = svga_format(in->Format, &bpp, &rgba);
        e[i].inputSlotClass = in->InputSlotClass;
        e[i].instanceDataStepRate = in->InstanceDataStepRate;
        e[i].inputRegister = in->InputRegister;
    }
}

static void APIENTRY destroy_element_layout(D3D10DDI_HDEVICE hDev, D3D10DDI_HELEMENTLAYOUT h)
{
    UINT id = *(UINT *)h.pDrvPrivate;
    ((SVGA3dCmdDXDestroyElementLayout *)cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_ELEMENTLAYOUT,
                                            sizeof(SVGA3dCmdDXDestroyElementLayout)))->elementLayoutId = id;
    id_free(DEV(hDev), SVU_ID_ELEMENT, id);
}

/* D3D10_DDI_BLEND -> SVGA3dBlendOp: equal up to SRC_ALPHA_SAT (11); D3D has no
   12/13, so BLEND_FACTOR (14) and the dual-source factors shift down by two. */
static uint8 svga_blend(UINT b)
{
    return (uint8)(b >= 14 && b <= 19 ? b - 2 : b);
}

static void APIENTRY create_blend_state(D3D10DDI_HDEVICE hDev, const D3D10_1_DDI_BLEND_DESC *a,
                                        D3D10DDI_HBLENDSTATE h, D3D10DDI_HRTBLENDSTATE hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT *id = h.pDrvPrivate, i;
    SVGA3dCmdDXDefineBlendState *c;
    (void)hRT;
    *id = id_alloc(d, SVU_ID_BLEND);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_BLEND_STATE, sizeof(*c));
    c->blendId = *id;
    c->alphaToCoverageEnable = (uint8)a->AlphaToCoverageEnable;
    c->independentBlendEnable = (uint8)a->IndependentBlendEnable;
    for (i = 0; i < SVGA3D_DX_MAX_RENDER_TARGETS && i < 8; i++) {
        const D3D10_DDI_RENDER_TARGET_BLEND_DESC1 *rt = &a->RenderTarget[a->IndependentBlendEnable ? i : 0];
        c->perRT[i].blendEnable = (uint8)rt->BlendEnable;
        c->perRT[i].srcBlend = svga_blend(rt->SrcBlend);
        c->perRT[i].destBlend = svga_blend(rt->DestBlend);
        c->perRT[i].blendOp = (uint8)rt->BlendOp;
        c->perRT[i].srcBlendAlpha = svga_blend(rt->SrcBlendAlpha);
        c->perRT[i].destBlendAlpha = svga_blend(rt->DestBlendAlpha);
        c->perRT[i].blendOpAlpha = (uint8)rt->BlendOpAlpha;
        c->perRT[i].renderTargetWriteMask = rt->RenderTargetWriteMask;
    }
    {
        const D3D10_DDI_RENDER_TARGET_BLEND_DESC1 *rt0 = &a->RenderTarget[0];
        if (*id < SVU_ID_MAX)
            g_blend_mul[*id] = (UCHAR)(rt0->BlendEnable &&
                               ((rt0->SrcBlend >= 7 && rt0->SrcBlend <= 10) ||
                                (rt0->DestBlend >= 3 && rt0->DestBlend <= 10 && rt0->DestBlend != 5 &&
                                 rt0->DestBlend != 6)) ? (rt0->SrcBlend == 9 && rt0->DestBlend == 1 ? (rt0->RenderTargetWriteMask == 0x7 ? 3 : 2) : 1) : 0);
    }
    svu_log("blend state %u: enable %u src %u dst %u op %u srcA %u dstA %u opA %u mask 0x%x a2c %u\n", *id,
            a->RenderTarget[0].BlendEnable, a->RenderTarget[0].SrcBlend, a->RenderTarget[0].DestBlend,
            a->RenderTarget[0].BlendOp, a->RenderTarget[0].SrcBlendAlpha, a->RenderTarget[0].DestBlendAlpha,
            a->RenderTarget[0].BlendOpAlpha, a->RenderTarget[0].RenderTargetWriteMask, a->AlphaToCoverageEnable);
}

static void APIENTRY destroy_blend_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE h)
{
    UINT id = *(UINT *)h.pDrvPrivate;
    ((SVGA3dCmdDXDestroyBlendState *)cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_BLEND_STATE,
                                         sizeof(SVGA3dCmdDXDestroyBlendState)))->blendId = id;
    id_free(DEV(hDev), SVU_ID_BLEND, id);
}

static void APIENTRY create_depth_stencil_state(D3D10DDI_HDEVICE hDev, const D3D10_DDI_DEPTH_STENCIL_DESC *a,
                                                D3D10DDI_HDEPTHSTENCILSTATE h, D3D10DDI_HRTDEPTHSTENCILSTATE hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT *id = h.pDrvPrivate;
    SVGA3dCmdDXDefineDepthStencilState *c;
    (void)hRT;
    *id = id_alloc(d, SVU_ID_DEPTH);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_DEPTHSTENCIL_STATE, sizeof(*c));
    c->depthStencilId = *id;
    c->depthEnable = (uint8)a->DepthEnable;
    {
        static int nodepth = -1;
        if (nodepth < 0)
            nodepth = dbg_flag("nodepth");
        if (nodepth)
            c->depthEnable = 0;
    }
    c->depthWriteMask = (SVGA3dDepthWriteMask)a->DepthWriteMask;
    c->depthFunc = (SVGA3dComparisonFunc)a->DepthFunc;
    c->stencilEnable = (uint8)a->StencilEnable;
    {
        static int nostencil = -1;
        if (nostencil < 0)
            nostencil = dbg_flag("nostencil");
        if (nostencil)
            c->stencilEnable = 0;
    }
    c->frontEnable = (uint8)a->FrontEnable;
    c->backEnable = (uint8)a->BackEnable;
    c->stencilReadMask = a->StencilReadMask;
    c->stencilWriteMask = a->StencilWriteMask;
    c->frontStencilFailOp = (uint8)a->FrontFace.StencilFailOp;
    c->frontStencilDepthFailOp = (uint8)a->FrontFace.StencilDepthFailOp;
    c->frontStencilPassOp = (uint8)a->FrontFace.StencilPassOp;
    c->frontStencilFunc = (SVGA3dComparisonFunc)a->FrontFace.StencilFunc;
    c->backStencilFailOp = (uint8)a->BackFace.StencilFailOp;
    c->backStencilDepthFailOp = (uint8)a->BackFace.StencilDepthFailOp;
    c->backStencilPassOp = (uint8)a->BackFace.StencilPassOp;
    c->backStencilFunc = (SVGA3dComparisonFunc)a->BackFace.StencilFunc;
    svu_log("depth state %u: enable %u write %u func %u stencil %u rd 0x%x wr 0x%x front %u/%u/%u func %u back %u/%u/%u func %u\n",
            *id, a->DepthEnable, a->DepthWriteMask, a->DepthFunc, a->StencilEnable, a->StencilReadMask,
            a->StencilWriteMask, a->FrontFace.StencilFailOp, a->FrontFace.StencilDepthFailOp,
            a->FrontFace.StencilPassOp, a->FrontFace.StencilFunc, a->BackFace.StencilFailOp,
            a->BackFace.StencilDepthFailOp, a->BackFace.StencilPassOp, a->BackFace.StencilFunc);
}

static void APIENTRY destroy_depth_stencil_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE h)
{
    UINT id = *(UINT *)h.pDrvPrivate;
    ((SVGA3dCmdDXDestroyDepthStencilState *)cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_DEPTHSTENCIL_STATE,
                                                sizeof(SVGA3dCmdDXDestroyDepthStencilState)))->depthStencilId = id;
    id_free(DEV(hDev), SVU_ID_DEPTH, id);
}

static void APIENTRY create_rasterizer_state(D3D10DDI_HDEVICE hDev, const D3D10_DDI_RASTERIZER_DESC *a,
                                             D3D10DDI_HRASTERIZERSTATE h, D3D10DDI_HRTRASTERIZERSTATE hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT *id = h.pDrvPrivate;
    SVGA3dCmdDXDefineRasterizerState *c;
    (void)hRT;
    *id = id_alloc(d, SVU_ID_RAST);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE, sizeof(*c));
    c->rasterizerId = *id;
    c->fillMode = (uint8)a->FillMode;
    c->cullMode = (SVGA3dCullMode)a->CullMode;
    {
        static int nocull = -1;
        if (nocull < 0)
            nocull = dbg_flag("nocull");
        if (nocull) {
            c->cullMode = SVGA3D_CULL_NONE;
            c->scissorEnable = 0;
        }
    }
    c->frontCounterClockwise = (uint8)a->FrontCounterClockwise;
    c->depthBias = a->DepthBias;
    c->depthBiasClamp = a->DepthBiasClamp;
    c->slopeScaledDepthBias = a->SlopeScaledDepthBias;
    c->depthClipEnable = (uint8)a->DepthClipEnable;
    c->scissorEnable = dbg_flag("nocull") ? 0 : (uint8)a->ScissorEnable;
    c->multisampleEnable = (SVGA3dMultisampleRastEnable)a->MultisampleEnable;
    c->antialiasedLineEnable = (uint8)a->AntialiasedLineEnable;
    c->lineWidth = 1.0f;
    svu_log("raster state %u: fill %u cull %u ccw %u clip %u scissor %u\n", *id, a->FillMode, a->CullMode,
            a->FrontCounterClockwise, a->DepthClipEnable, a->ScissorEnable);
}

static void APIENTRY destroy_rasterizer_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE h)
{
    UINT id = *(UINT *)h.pDrvPrivate;
    ((SVGA3dCmdDXDestroyRasterizerState *)cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_RASTERIZER_STATE,
                                              sizeof(SVGA3dCmdDXDestroyRasterizerState)))->rasterizerId = id;
    id_free(DEV(hDev), SVU_ID_RAST, id);
}

static void APIENTRY create_sampler(D3D10DDI_HDEVICE hDev, const D3D10_DDI_SAMPLER_DESC *a,
                                    D3D10DDI_HSAMPLER h, D3D10DDI_HRTSAMPLER hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT *id = h.pDrvPrivate;
    SVGA3dCmdDXDefineSamplerState *c;
    (void)hRT;
    *id = id_alloc(d, SVU_ID_SAMPLER);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_SAMPLER_STATE, sizeof(*c));
    c->samplerId = *id;
    c->filter = (SVGA3dFilter)a->Filter;       /* same bit layout as D3D10_FILTER */
    c->addressU = (uint8)a->AddressU;
    c->addressV = (uint8)a->AddressV;
    c->addressW = (uint8)a->AddressW;
    c->mipLODBias = a->MipLODBias;
    c->maxAnisotropy = (uint8)a->MaxAnisotropy;
    c->comparisonFunc = (SVGA3dComparisonFunc)a->ComparisonFunc;
    c->borderColor.value[0] = a->BorderColor[0];
    c->borderColor.value[1] = a->BorderColor[1];
    c->borderColor.value[2] = a->BorderColor[2];
    c->borderColor.value[3] = a->BorderColor[3];
    c->minLOD = a->MinLOD;
    c->maxLOD = a->MaxLOD;
    {
        static int mip0 = -1;
        if (mip0 < 0)
            mip0 = dbg_flag("mip0");
        if (mip0)
            c->minLOD = c->maxLOD = 0.0f;
    }
    svu_log("sampler %u: filter 0x%x addr %u/%u/%u lod %d..%d bias %d cmp %u\n", *id, a->Filter, a->AddressU,
            a->AddressV, a->AddressW, (int)a->MinLOD, (int)a->MaxLOD, (int)a->MipLODBias, a->ComparisonFunc);
}

static void APIENTRY destroy_sampler(D3D10DDI_HDEVICE hDev, D3D10DDI_HSAMPLER h)
{
    UINT id = *(UINT *)h.pDrvPrivate;
    ((SVGA3dCmdDXDestroySamplerState *)cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_SAMPLER_STATE,
                                           sizeof(SVGA3dCmdDXDestroySamplerState)))->samplerId = id;
    id_free(DEV(hDev), SVU_ID_SAMPLER, id);
}

static UINT state_id(const void *p)
{
    return p ? *(const UINT *)p : SVGA3D_INVALID_ID;
}

static void APIENTRY set_blend_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE h, const FLOAT factor[4], UINT mask)
{
    SVGA3dCmdDXSetBlendState *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_BLEND_STATE, sizeof(*c));
    c->blendId = state_id(h.pDrvPrivate);
    g_cur_blend = c->blendId;
    c->blendFactor[0] = factor[0];
    c->blendFactor[1] = factor[1];
    c->blendFactor[2] = factor[2];
    c->blendFactor[3] = factor[3];
    c->sampleMask = mask;          /* a new DX context has 0, which masks every pixel */
}

static void APIENTRY set_depth_stencil_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE h, UINT ref)
{
    SVGA3dCmdDXSetDepthStencilState *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_DEPTHSTENCIL_STATE, sizeof(*c));
    c->depthStencilId = state_id(h.pDrvPrivate);
    c->stencilRef = ref;
}

static void APIENTRY set_rasterizer_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE h)
{
    SVGA3dCmdDXSetRasterizerState *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_RASTERIZER_STATE, sizeof(*c));
    c->rasterizerId = state_id(h.pDrvPrivate);
}

/* ------------------------------------------------------------------ */
/* Stage bindings                                                      */
/* ------------------------------------------------------------------ */

static void bind_cb(SVU_DEVICE *d, UINT type, UINT slot, SVU_RESOURCE *r)
{
    SVGA3dCmdDXSetSingleConstantBuffer *c = cmd(d, SVGA_3D_CMD_DX_SET_SINGLE_CONSTANT_BUFFER, sizeof(*c));
    c->slot = slot;
    c->type = type;
    if (r && r->InRing && (r->RingChunk == NULL || r->RingGen != d->CbGen[r->RingIdx]))
        r->InRing = FALSE;         /* its slice was reused since: the own buffer has the data */
    if (r && r->hAlloc && r->InRing && r->RingChunk) {
        ref_sid(d, &c->sid, r->RingChunk, FALSE);
        c->offsetInBytes = r->RingOff;
    } else {
        ref_sid(d, &c->sid, r && r->hAlloc ? r : NULL, FALSE);
        c->offsetInBytes = 0;
    }
    c->sizeInBytes = r && r->hAlloc ? r->Info.Width : 0;
}

static void set_cbs(SVU_DEVICE *d, UINT type, UINT start, UINT n, const D3D10DDI_HRESOURCE *bufs)
{
    UINT i, st = type - SVGA3D_SHADERTYPE_VS;
    for (i = 0; i < n; i++) {
        SVU_RESOURCE *r = bufs[i].pDrvPrivate;
        if (st < 3 && start + i < 16)
            d->BoundCb[st][start + i] = r;
        bind_cb(d, type, start + i, r);
    }
}

/* A constant buffer's contents moved (into or out of the ring): rebind its slots. */
static void rebind_cb(SVU_DEVICE *d, SVU_RESOURCE *r)
{
    UINT st, slot;
    for (st = 0; st < 3; st++)
        for (slot = 0; slot < 16; slot++)
            if (d->BoundCb[st][slot] == r)
                bind_cb(d, SVGA3D_SHADERTYPE_VS + st, slot, r);
}

static void APIENTRY vs_set_cbs(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HRESOURCE *b) { set_cbs(DEV(h), SVGA3D_SHADERTYPE_VS, s, n, b); }
static void APIENTRY ps_set_cbs(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HRESOURCE *b) { set_cbs(DEV(h), SVGA3D_SHADERTYPE_PS, s, n, b); }
static void APIENTRY gs_set_cbs(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HRESOURCE *b) { set_cbs(DEV(h), SVGA3D_SHADERTYPE_GS, s, n, b); }

static void set_srvs(SVU_DEVICE *d, UINT type, UINT start, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *v)
{
    UINT i, *ids;
    SVGA3dCmdDXSetShaderResources *c = cmd(d, SVGA_3D_CMD_DX_SET_SHADER_RESOURCES, sizeof(*c) + n * sizeof(UINT));
    c->startView = start;
    c->type = type;
    ids = (UINT *)(c + 1);
    for (i = 0; i < n; i++) {
        ids[i] = state_id(v[i].pDrvPrivate);
        if (type == SVGA3D_SHADERTYPE_PS && start + i < 16)
            d->PsSrv[start + i] = v[i].pDrvPrivate;
    }
}

static void APIENTRY vs_set_srvs(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *v) { set_srvs(DEV(h), SVGA3D_SHADERTYPE_VS, s, n, v); }
static void APIENTRY ps_set_srvs(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *v) { set_srvs(DEV(h), SVGA3D_SHADERTYPE_PS, s, n, v); }
static void APIENTRY gs_set_srvs(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *v) { set_srvs(DEV(h), SVGA3D_SHADERTYPE_GS, s, n, v); }

static void set_samplers(SVU_DEVICE *d, UINT type, UINT start, UINT n, const D3D10DDI_HSAMPLER *v)
{
    UINT i, *ids;
    SVGA3dCmdDXSetSamplers *c = cmd(d, SVGA_3D_CMD_DX_SET_SAMPLERS, sizeof(*c) + n * sizeof(UINT));
    c->startSampler = start;
    c->type = type;
    ids = (UINT *)(c + 1);
    for (i = 0; i < n; i++) {
        ids[i] = state_id(v[i].pDrvPrivate);
        if (type == SVGA3D_SHADERTYPE_PS && start + i < 16)
            d->PsSampler[start + i] = ids[i];
    }
}

static void APIENTRY vs_set_samplers(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HSAMPLER *v) { set_samplers(DEV(h), SVGA3D_SHADERTYPE_VS, s, n, v); }
static void APIENTRY ps_set_samplers(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HSAMPLER *v) { set_samplers(DEV(h), SVGA3D_SHADERTYPE_PS, s, n, v); }
static void APIENTRY gs_set_samplers(D3D10DDI_HDEVICE h, UINT s, UINT n, const D3D10DDI_HSAMPLER *v) { set_samplers(DEV(h), SVGA3D_SHADERTYPE_GS, s, n, v); }

static void APIENTRY ia_set_vertex_buffers(D3D10DDI_HDEVICE hDev, UINT start, UINT n, const D3D10DDI_HRESOURCE *bufs,
                                           const UINT *strides, const UINT *offsets)
{
    SVU_DEVICE *d = DEV(hDev);
    UINT i;
    SVGA3dCmdDXSetVertexBuffers *c = cmd(d, SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS, sizeof(*c) + n * sizeof(SVGA3dVertexBuffer));
    SVGA3dVertexBuffer *vb = (SVGA3dVertexBuffer *)(c + 1);
    c->startBuffer = start;
    for (i = 0; i < n; i++) {
        SVU_RESOURCE *r = bufs[i].pDrvPrivate;
        ref_sid(d, &vb[i].sid, r && (r->hAlloc || r->Heap) ? r : NULL, FALSE);
        vb[i].stride = strides[i];
        vb[i].offset = offsets[i] + (r && r->Heap ? r->HeapOff : 0);
    }
}

static void APIENTRY ia_set_index_buffer(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hBuf, DXGI_FORMAT fmt, UINT offset)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = hBuf.pDrvPrivate;
    UINT bpp, rgba;
    SVGA3dCmdDXSetIndexBuffer *c = cmd(d, SVGA_3D_CMD_DX_SET_INDEX_BUFFER, sizeof(*c));
    ref_sid(d, &c->sid, r && (r->hAlloc || r->Heap) ? r : NULL, FALSE);
    c->format = r ? svga_format(fmt, &bpp, &rgba) : SVGA3D_R16_UINT;
    c->offset = offset + (r && r->Heap ? r->HeapOff : 0);
}

static void APIENTRY set_scissor_rects(D3D10DDI_HDEVICE hDev, UINT n, UINT clear, const D3D10_DDI_RECT *rc)
{
    UINT i;
    SVGA3dCmdDXSetScissorRects *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_SCISSORRECTS, sizeof(*c) + n * sizeof(SVGASignedRect));
    SVGASignedRect *out = (SVGASignedRect *)(c + 1);
    (void)clear;
    for (i = 0; i < n; i++) {
        out[i].left = rc[i].left;
        out[i].top = rc[i].top;
        out[i].right = rc[i].right;
        out[i].bottom = rc[i].bottom;
    }
}

/* ------------------------------------------------------------------ */
/* Queries: answered at once (everything runs synchronously)           */
/* ------------------------------------------------------------------ */

static void APIENTRY create_query(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATEQUERY *a, D3D10DDI_HQUERY h,
                                  D3D10DDI_HRTQUERY hRT)
{
    (void)hDev;
    (void)hRT;
    ((SVU_QUERY *)h.pDrvPrivate)->Type = a->Query;
}

static void APIENTRY query_nop(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY h)
{
    (void)hDev;
    (void)h;
}

static void APIENTRY query_get_data(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY h, VOID *data, UINT size, UINT flags)
{
    SVU_QUERY *q = h.pDrvPrivate;
    LARGE_INTEGER t;
    (void)hDev;
    (void)flags;
    if (data == NULL || size == 0)
        return;
    ZeroMemory(data, size);
    switch (q->Type) {
    case D3D10DDI_QUERY_EVENT:
    case D3D10DDI_QUERY_OCCLUSIONPREDICATE:
        *(BOOL *)data = TRUE;
        break;
    case D3D10DDI_QUERY_OCCLUSION:
        if (size >= sizeof(UINT64))
            *(UINT64 *)data = 1;
        break;
    case D3D10DDI_QUERY_TIMESTAMP:
        QueryPerformanceCounter(&t);
        if (size >= sizeof(UINT64))
            *(UINT64 *)data = (UINT64)t.QuadPart;
        break;
    case D3D10DDI_QUERY_TIMESTAMPDISJOINT:
        QueryPerformanceFrequency(&t);
        if (size >= sizeof(UINT64))
            *(UINT64 *)data = (UINT64)t.QuadPart;     /* Frequency; Disjoint stays FALSE */
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Texture debugging (finding 33): dbg-white, dbg-srvdump              */
/* ------------------------------------------------------------------ */

static int g_srvdump = -1, g_white = -1;
static DWORD g_white_t0, g_dump_t0;
static int g_white_phase = -1;
static UINT g_dumped;

static int dbg_srvdump_on(void)
{
    if (g_srvdump < 0)
        g_srvdump = dbg_flag("srvdump");
    return g_srvdump > 0;
}

/* a 4x4 white texture (2D, cube or 3D) and a view of it, for dbg-white */
static SVU_VIEW *white_view(SVU_DEVICE *d, UINT dim)
{
    UINT k = dim == D3D10DDIRESOURCE_TEXTURECUBE ? 1 : dim == D3D10DDIRESOURCE_TEXTURE3D ? 2 : 0;
    static UINT32 texels[4 * 4 * 4];
    D3D10DDI_MIPINFO mi;
    D3D10_DDIARG_SUBRESOURCE_UP init[6];
    D3D11DDIARG_CREATERESOURCE cr;
    D3D11DDIARG_CREATESHADERRESOURCEVIEW sv;
    D3D10DDI_HRESOURCE hr;
    D3D10DDI_HRTRESOURCE hrt;
    D3D10DDI_HSHADERRESOURCEVIEW hv;
    D3D10DDI_HRTSHADERRESOURCEVIEW hvrt;
    SVU_RESOURCE *r;
    SVU_VIEW *v;
    UINT i;

    if (d->White[k])
        return d->White[k];
    r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, SVU_OBJECT_SIZE);
    v = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, SVU_OBJECT_SIZE);
    if (r == NULL || v == NULL)
        return NULL;
    for (i = 0; i < ARRAYSIZE(texels); i++)
        texels[i] = 0xffffffff;
    ZeroMemory(&mi, sizeof(mi));
    mi.TexelWidth = mi.TexelHeight = 4;
    mi.TexelDepth = k == 2 ? 4 : 1;
    mi.PhysicalWidth = mi.PhysicalHeight = 4;
    mi.PhysicalDepth = mi.TexelDepth;
    for (i = 0; i < 6; i++) {
        init[i].pSysMem = texels;
        init[i].SysMemPitch = 16;
        init[i].SysMemSlicePitch = 64;
    }
    ZeroMemory(&cr, sizeof(cr));
    cr.pMipInfoList = &mi;
    cr.pInitialDataUP = init;
    cr.ResourceDimension = k == 1 ? D3D10DDIRESOURCE_TEXTURECUBE : k == 2 ? D3D10DDIRESOURCE_TEXTURE3D
                                                                       : D3D10DDIRESOURCE_TEXTURE2D;
    cr.Usage = D3D10_DDI_USAGE_DEFAULT;
    cr.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
    cr.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cr.SampleDesc.Count = 1;
    cr.MipLevels = 1;
    cr.ArraySize = k == 1 ? 6 : 1;
    hr.pDrvPrivate = r;
    hrt.handle = NULL;
    create_resource((D3D10DDI_HDEVICE){ d }, &cr, hr, hrt);
    if (r->hAlloc == 0)
        return NULL;
    ZeroMemory(&sv, sizeof(sv));
    sv.hDrvResource = hr;
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ResourceDimension = cr.ResourceDimension;
    if (k == 1) {
        sv.TexCube.MipLevels = 1;
        sv.TexCube.NumCubes = 1;
    } else if (k == 2) {
        sv.Tex3D.MipLevels = 1;
    } else {
        sv.Tex2D.MipLevels = 1;
        sv.Tex2D.ArraySize = 1;
    }
    hv.pDrvPrivate = v;
    hvrt.handle = NULL;
    create_srv((D3D10DDI_HDEVICE){ d }, &sv, hv, hvrt);
    d->White[k] = v;
    svu_log("dbg-white: white texture dim %u view %u\n", cr.ResourceDimension, v->Id);
    return v;
}

static void set_one_srv(SVU_DEVICE *d, UINT slot, UINT id)
{
    SVGA3dCmdDXSetShaderResources *c = cmd(d, SVGA_3D_CMD_DX_SET_SHADER_RESOURCES, sizeof(*c) + sizeof(UINT));
    c->startView = slot;
    c->type = SVGA3D_SHADERTYPE_PS;
    *(UINT *)(c + 1) = id;
}

/* 1 if this draw is the RGBA DEST_COLOR*src multiply pass (finding 32) */
static int is_mul_pass(void)
{
    return g_cur_blend < SVU_ID_MAX && g_blend_mul[g_cur_blend] == 2;
}

static const char *fourcc_hex(const UCHAR *p, UINT n, char *buf)
{
    UINT i, len = 0;
    for (i = 0; i < n; i++)
        len += (UINT)wsprintfA(buf + len, "%02x", p[i]);
    buf[len] = 0;
    return buf;
}

/* checksum + nonzero count of one subresource of an allocation as the guest sees it now */
static BOOL sub_stats(SVU_DEVICE *d, SVU_RESOURCE *r, UINT sub, UINT *sum, UINT *nz, UCHAR first[16], HANDLE file)
{
    D3DDDICB_LOCK lk;
    D3DDDICB_UNLOCK ul;
    UINT off, pitch, slice, rows, depth, size, i, s = 0, z = 0;
    const UCHAR *p;
    DWORD w;
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = r->hAlloc;
    if (FAILED(d->KT->pfnLockCb(d->hRTDevice.handle, &lk)))
        return FALSE;
    off = sub_layout(r, sub, &pitch, &slice, &rows, &depth);
    size = slice * depth;
    p = (const UCHAR *)lk.pData + off;
    for (i = 0; i < size; i++) {
        s = s * 31 + p[i];
        z += p[i] != 0;
    }
    CopyMemory(first, p, size < 16 ? size : 16);
    if (file != INVALID_HANDLE_VALUE) {
        UINT hdr[8] = { r->Format, mip_dim(r->Info.Width, sub % r->Mips), mip_dim(r->Info.Height, sub % r->Mips),
                        pitch, rows, depth, size, sub };
        WriteFile(file, hdr, sizeof(hdr), &w, NULL);
        WriteFile(file, p, size, &w, NULL);
    }
    ul.NumAllocations = 1;
    ul.phAllocations = &r->hAlloc;
    d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
    *sum = s;
    *nz = z;
    return TRUE;
}

/*
 * dbg-srvdump: for the first few multiply-pass draws 20 s after the map
 * starts, log the pixel stage's views/samplers/constant buffer and each
 * view's top mip before and after a READBACK_GB_SURFACE (guest copy vs the
 * host's copy), raw data in C:\svgadrv\logs\srv-<n>-<slot>.bin.
 */
static void srv_dump(SVU_DEVICE *d)
{
    UINT slot, n = g_dumped++;
    char hex[40], hex2[40];
    svu_log("srvdump %u: vs %u ps %u blend %u\n", n, d->CurShader[0], d->CurShader[1], g_cur_blend);
    for (slot = 0; slot < 8; slot++) {
        SVU_VIEW *v = d->PsSrv[slot];
        SVU_RESOURCE *r = v ? v->Res : NULL;
        UINT sum0 = 0, nz0 = 0, sum1 = 0, nz1 = 0, sub;
        UCHAR f0[16] = { 0 }, f1[16] = { 0 };
        char path[64];
        HANDLE f;
        if (v == NULL)
            continue;
        svu_log("  t%u: view %u fmt %u dim %u mips %u+%u slices %u+%u sampler %u | res a%x fmt %u %ux%ux%u mips %u layers %u usage %u size %u\n",
                slot, v->Id, v->Format, v->Dim, v->Mip0, v->Mips, v->Slice0, v->Slices, d->PsSampler[slot],
                r ? r->hAlloc : 0, r ? r->Format : 0, r ? r->Info.Width : 0, r ? r->Info.Height : 0,
                r ? r->Info.Depth : 0, r ? r->Mips : 0, r ? r->Layers : 0, r ? r->Usage : 0, r ? r->Info.Size : 0);
        if (r == NULL || r->hAlloc == 0 || r->Dimension == D3D10DDIRESOURCE_BUFFER)
            continue;
        sub = v->Mip0 < r->Mips ? v->Mip0 : 0;
        svu_flush(d);
        sub_stats(d, r, sub, &sum0, &nz0, f0, INVALID_HANDLE_VALUE);
        {
            SVGA3dCmdReadbackGBSurface *rb = cmd(d, SVGA_3D_CMD_READBACK_GB_SURFACE, sizeof(*rb));
            ref_sid(d, &rb->sid, r, TRUE);
        }
        svu_flush(d);
        wsprintfA(path, "C:\\svgadrv\\logs\\srv-%u-%u.bin", n, slot);
        f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        sub_stats(d, r, sub, &sum1, &nz1, f1, f);
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        svu_log("    init nz src %u mem %u\n", r->InitNzSrc, r->InitNzMem);
        svu_log("    sub %u guest sum %08x nz %u [%s] | host sum %08x nz %u [%s]\n", sub, sum0, nz0,
                fourcc_hex(f0, 16, hex), sum1, nz1, fourcc_hex(f1, 16, hex2));
    }
    for (slot = 0; slot < 4; slot++) {
        SVU_RESOURCE *cb = d->BoundCb[1][slot];
        UINT i;
        if (cb == NULL)
            continue;
        svu_log("  cb%u: width %u ring %u off %u copy %u\n", slot, cb->Info.Width, cb->InRing, cb->RingOff,
                cb->DbgCopy != NULL);
        for (i = 0; cb->DbgCopy && i < cb->Info.Width / 16 && i < 48; i++) {
            const float *x = (const float *)(cb->DbgCopy + i * 16);
            svu_log("    [%u] %d %d %d %d (x1000)\n", i, (int)(x[0] * 1000), (int)(x[1] * 1000), (int)(x[2] * 1000),
                    (int)(x[3] * 1000));
        }
    }
}

/* before a draw: returns a mask of PS slots replaced by white views (restore after the draw) */
static UINT dbg_pre_draw(SVU_DEVICE *d)
{
    UINT mask = 0, slot;
    if (g_white < 0)
        g_white = dbg_flag("white");
    if ((g_white <= 0 && !dbg_srvdump_on()) || !is_mul_pass())
        return 0;
    if (dbg_srvdump_on()) {
        if (g_dump_t0 == 0)
            g_dump_t0 = GetTickCount();
        if (GetTickCount() - g_dump_t0 > 20000 && g_dumped < 3)
            srv_dump(d);
    }
    if (g_white > 0) {
        int phase;
        if (g_white_t0 == 0)
            g_white_t0 = GetTickCount();
        /* 0: nothing, 1-4: slot 0-3 white, 5: slots 0-3 white; 8 s each */
        phase = (int)(((GetTickCount() - g_white_t0) / 8000) % 6);
        if (phase != g_white_phase) {
            g_white_phase = phase;
            svu_log("dbg-white phase %d at %lu\n", phase, GetTickCount());
        }
        for (slot = 0; slot < 4; slot++) {
            SVU_VIEW *v = d->PsSrv[slot], *w;
            if (!(phase == 5 || phase == (int)slot + 1) || v == NULL)
                continue;
            w = white_view(d, v->Dim);
            if (w == NULL)
                continue;
            set_one_srv(d, slot, w->Id);
            mask |= 1u << slot;
        }
    }
    return mask;
}

static void dbg_post_draw(SVU_DEVICE *d, UINT mask)
{
    UINT slot;
    for (slot = 0; mask; slot++, mask >>= 1)
        if (mask & 1)
            set_one_srv(d, slot, state_id(d->PsSrv[slot]));
}

static void APIENTRY draw(D3D10DDI_HDEVICE hDev, UINT count, UINT start)
{
    UINT m = dbg_pre_draw(DEV(hDev));
    SVGA3dCmdDXDraw *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW, sizeof(*c));
    c->vertexCount = count;
    c->startVertexLocation = start;
    dbg_post_draw(DEV(hDev), m);
}

/*
 * dbg-bisect: draw only the first K indexed draws of each frame, K rising by
 * 25 every 3 s (logged), to find a draw that blacks out the picture.
 */
static int g_bisect = -1;
static int g_nomul = -1;
static UINT g_bisect_k, g_frame_draws;
static DWORD g_bisect_t;

void svu_bisect_present(void)
{
    if (g_bisect < 0)
        g_bisect = dbg_flag("bisect");
    if (g_bisect > 0) {
        if (g_bisect_t == 0)
            g_bisect_t = GetTickCount();
        if (g_frame_draws < 150)        /* menus: wait for the map */
            g_bisect_t = GetTickCount();
        else if (GetTickCount() - g_bisect_t > 3000) {
            g_bisect_t = GetTickCount();
            g_bisect_k += 25;
            svu_log("bisect: %u of %u draws\n", g_bisect_k, g_frame_draws);
        }
    }
    g_frame_draws = 0;
}

static void APIENTRY draw_indexed(D3D10DDI_HDEVICE hDev, UINT count, UINT start, INT base)
{
    SVGA3dCmdDXDrawIndexed *c;
    UINT m;
    if (g_bisect > 0 && g_frame_draws++ >= g_bisect_k)
        return;
    if (g_nomul < 0)
        g_nomul = dbg_flag("nomul") ? 1 : dbg_flag("nomul2") ? 2 : dbg_flag("nomul3") ? 3 : 0;
    if (g_nomul > 0 && g_cur_blend < SVU_ID_MAX && (g_nomul == 3 ? g_blend_mul[g_cur_blend] == 3 : g_blend_mul[g_cur_blend] >= (g_nomul == 2 ? 2 : 1)))
        return;
    m = dbg_pre_draw(DEV(hDev));
    c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW_INDEXED, sizeof(*c));
    c->indexCount = count;
    c->startIndexLocation = start;
    c->baseVertexLocation = base;
    dbg_post_draw(DEV(hDev), m);
}

static void APIENTRY draw_instanced(D3D10DDI_HDEVICE hDev, UINT count, UINT instances, UINT start, UINT startInst)
{
    SVGA3dCmdDXDrawInstanced *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW_INSTANCED, sizeof(*c));
    c->vertexCountPerInstance = count;
    c->instanceCount = instances;
    c->startVertexLocation = start;
    c->startInstanceLocation = startInst;
}

static void APIENTRY draw_indexed_instanced(D3D10DDI_HDEVICE hDev, UINT count, UINT instances, UINT start,
                                            INT base, UINT startInst)
{
    UINT m = dbg_pre_draw(DEV(hDev));
    SVGA3dCmdDXDrawIndexedInstanced *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW_INDEXED_INSTANCED, sizeof(*c));
    c->indexCountPerInstance = count;
    c->instanceCount = instances;
    c->startIndexLocation = start;
    c->baseVertexLocation = base;
    c->startInstanceLocation = startInst;
    dbg_post_draw(DEV(hDev), m);
}

static void APIENTRY flush(D3D10DDI_HDEVICE hDev)
{
    svu_flush_why(7, DEV(hDev));
}

/* ------------------------------------------------------------------ */
/* DXGI                                                                */
/* ------------------------------------------------------------------ */

/*
 * A plain (no bind flags) surface with the same size and format as `r`, as a
 * driver-internal allocation. vmvga reads render targets back only through
 * such a copy.
 */
static BOOL make_shadow(SVU_DEVICE *d, SVU_RESOURCE *r)
{
    D3DDDICB_ALLOCATE al;
    D3DDDI_ALLOCATIONINFO ai;
    SVK_ALLOC_INFO info = r->Info;
    HRESULT hr;

    info.SurfaceFlags = 0;
    ZeroMemory(&ai, sizeof(ai));
    ai.pPrivateDriverData = &info;
    ai.PrivateDriverDataSize = sizeof(info);
    ZeroMemory(&al, sizeof(al));
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    svu_log("present shadow for %ux%u -> 0x%x alloc 0x%x\n", info.Width, info.Height, hr, ai.hAllocation);
    if (FAILED(hr))
        return FALSE;
    r->hShadow = ai.hAllocation;
    return TRUE;
}

/* Windows 8 or later (KUSER_SHARED_DATA NtMajorVersion/NtMinorVersion: no manifest needed) */
static BOOL svu_win8_or_later(void)
{
    ULONG major = *(volatile ULONG *)(ULONG_PTR)0x7FFE026C, minor = *(volatile ULONG *)(ULONG_PTR)0x7FFE0270;
    return major > 6 || (major == 6 && minor >= 2);
}

/* scan-out (vmvga GMRFB) layout: 32-bit B8G8R8A8/X8 */
static BOOL scanout_format(UINT f)
{
    return f == SVGA3D_B8G8R8A8_UNORM || f == SVGA3D_B8G8R8X8_UNORM || f == SVGA3D_B8G8R8A8_UNORM_SRGB ||
           f == SVGA3D_B8G8R8X8_UNORM_SRGB || f == SVGA3D_A8R8G8B8 || f == SVGA3D_X8R8G8B8;
}

/*
 * A B8G8R8A8 copy of a flip buffer in another format (R8G8B8A8 swap chains of
 * full-screen games, 10-bit or FP16 ones): the screen can only show BGRX.
 * Render target so DX_PRESENTBLT can draw into it.
 */
static BOOL make_bgra_shadow(SVU_DEVICE *d, SVU_RESOURCE *r)
{
    D3DDDICB_ALLOCATE al;
    D3DDDI_ALLOCATIONINFO ai;
    SVK_ALLOC_INFO info = r->Info;
    HRESULT hr;

    info.SvgaFormat = SVGA3D_B8G8R8A8_UNORM;
    info.Bpp = 32;
    info.Rgba = 0;
    info.Depth = info.MipLevels = info.ArraySize = info.SampleCount = 1;
    info.Pitch = info.Width * 4;
    info.Size = info.Pitch * info.Height;
    info.SurfaceFlags = SVGA3D_SURFACE_BIND_RENDER_TARGET | SVGA3D_SURFACE_HINT_RENDERTARGET;
    info.Flags = 0;
    ZeroMemory(&ai, sizeof(ai));
    ai.pPrivateDriverData = &info;
    ai.PrivateDriverDataSize = sizeof(info);
    ZeroMemory(&al, sizeof(al));
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    svu_log("flip: B8G8R8A8 copy for a %ux%u format %u buffer -> 0x%x alloc 0x%x\n", info.Width, info.Height,
            r->Info.SvgaFormat, hr, ai.hAllocation);
    if (FAILED(hr))
        return FALSE;
    r->hShadow = ai.hAllocation;
    r->ShadowBgra = TRUE;
    return TRUE;
}

static HRESULT APIENTRY dxgi_present(DXGI_DDI_ARG_PRESENT *p)
{
    SVU_DEVICE *d = (SVU_DEVICE *)p->hDevice;
    SVU_RESOURCE *src = (SVU_RESOURCE *)p->hSurfaceToPresent;
    SVU_RESOURCE *dst = (SVU_RESOURCE *)p->hDstResource;
    DXGIDDICB_PRESENT cb;
    HRESULT hr;
    BOOL gpu;
    void svu_trace_present(void);
    if (g_trace_frame && src)
        svu_log("T present src a%x\n", src->hAlloc);

    /*
     * Milestone 3: the picture goes through guest memory. Copy the back
     * buffer into its shadow, read that into the shadow's allocation, and let
     * the kernel's present blt copy it to the screen.
     */
    if (p->Flags.Flip && src) {
        /*
         * Flip (Windows 11's DWM): the back buffer itself becomes the scan-out
         * surface. Read the GPU copy back into its own allocation (its MOB
         * lives in VRAM); the KMD copies that to the screen once it has landed.
         */
        SVU_RESOURCE conv, *show = src;
        SVGA3dCmdReadbackGBSurface *rb;
        if (!scanout_format(src->Info.SvgaFormat) && src->Primary &&
            ((src->hShadow && src->ShadowBgra) || (!src->hShadow && make_bgra_shadow(d, src)))) {
            /* the screen shows BGRX only: convert into the buffer's B8G8R8A8 copy and show that */
            SVGA3dCmdDXPresentBlt *pb = cmd(d, SVGA_3D_CMD_DX_PRESENTBLT, sizeof(*pb));
            ZeroMemory(&conv, sizeof(conv));
            conv.hAlloc = src->hShadow;
            ref_sid(d, &pb->srcSid, src, FALSE);
            ref_sid(d, &pb->dstSid, &conv, TRUE);
            pb->srcSubResource = pb->destSubResource = 0;
            pb->boxSrc.x = pb->boxSrc.y = pb->boxSrc.z = 0;
            pb->boxSrc.w = src->Info.Width;
            pb->boxSrc.h = src->Info.Height;
            pb->boxSrc.d = 1;
            pb->boxDest = pb->boxSrc;
            pb->mode = 0;
            show = &conv;
        }
        rb = cmd(d, SVGA_3D_CMD_READBACK_GB_SURFACE, sizeof(*rb));
        ref_sid(d, &rb->sid, show, TRUE);
        /*
         * dxgkrnl doesn't hand a WDDM 1.1 driver these flips (no Present with
         * Flags.Flip, no SetVidPnSourceAddress), so tell the KMD which
         * allocation is the new front buffer. Only for primaries: a windowed
         * flip-model swap chain's buffers go to DWM, not to the screen.
         */
        if (src->Primary)
            ref_sid(d, (UINT32 *)cmd(d, SVK_UCMD_FLIP, sizeof(UINT32)), show, FALSE);
        svu_flush_why(8, d);
        ZeroMemory(&cb, sizeof(cb));
        cb.hSrcAllocation = src->hAlloc;
        cb.pDXGIContext = p->pDXGIContext;
        cb.hContext = d->hContext;
        svu_timing_report();
        hr = SVU_TIMED(6, d->DXGI->pfnPresentCb(d->hRTDevice.handle, &cb));
        SVU_LOG_FEW(12, "flip present: src alloc 0x%x primary %u interval %u -> 0x%x\n", src->hAlloc,
                    src->Info.Type, p->FlipInterval, hr);
        if (FAILED(hr))
            SVU_LOG_FEW(20, "PresentCb (flip) 0x%x: src %ux%u type %u flags 0x%x\n", hr, src->Info.Width,
                        src->Info.Height, src->Info.Type, src->Info.Flags);
        return hr;
    }
    /*
     * Into another D3D surface, or on Windows 8+ into the staging surface
     * dxgkrnl gives a windowed swap chain (no destination for us here): the
     * KMD copies on the device with a PRESENTBLT from the back buffer itself
     * (svk_dx_present_blt), no read back through a shadow copy and no CPU
     * copy that waits for the device to go idle.
     */
    gpu = src && src->hAlloc && !src->Heap && src->Info.Magic == SVK_ALLOC_MAGIC &&
          src->Info.Type == SVK_ALLOC_GENERIC && (src->Info.SurfaceFlags & SVGA3D_SURFACE_BIND_SHADER_RESOURCE) &&
          (dst ? dst->hAlloc && !dst->Heap && dst->Info.Magic == SVK_ALLOC_MAGIC &&
                     dst->Info.Type == SVK_ALLOC_GENERIC
               : svu_win8_or_later());
    if (!gpu && src && (src->hShadow || make_shadow(d, src))) {
        SVU_RESOURCE sh;
        SVGA3dCmdDXPredCopy *c;
        SVGA3dCmdReadbackGBSurface *rb;
        ZeroMemory(&sh, sizeof(sh));
        sh.hAlloc = src->hShadow;
        c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY, sizeof(*c));
        ref_sid(d, &c->dstSid, &sh, TRUE);
        ref_sid(d, &c->srcSid, src, FALSE);
        rb = cmd(d, SVGA_3D_CMD_READBACK_GB_SURFACE, sizeof(*rb));
        ref_sid(d, &rb->sid, &sh, TRUE);
    }
    svu_flush_why(8, d);
    svu_trace_present();
    svu_timing_report();
    {
        void svu_bisect_present(void);
        svu_bisect_present();
    }
    ZeroMemory(&cb, sizeof(cb));
    cb.hSrcAllocation = src ? (src->hShadow && !gpu ? src->hShadow : src->hAlloc) : 0;
    cb.hDstAllocation = dst ? dst->hAlloc : 0;
    cb.pDXGIContext = p->pDXGIContext;
    cb.hContext = d->hContext;
    hr = SVU_TIMED(6, d->DXGI->pfnPresentCb(d->hRTDevice.handle, &cb));
    if (FAILED(hr))
        SVU_LOG_FEW(20, "PresentCb 0x%x: flags 0x%x interval %u src %p (%ux%u type %u flags 0x%x shadow 0x%x) "
                    "dst %p (type %u alloc 0x%x)\n", hr, p->Flags.Value, p->FlipInterval, src,
                    src ? src->Info.Width : 0, src ? src->Info.Height : 0, src ? src->Info.Type : 0,
                    src ? src->Info.Flags : 0, src ? src->hShadow : 0, dst, dst ? dst->Info.Type : 0,
                    dst ? dst->hAlloc : 0);
    return hr;
}

/*
 * Flip-model swap chains (Windows 11's DWM): after each flip the runtime
 * rotates which allocation each buffer handle stands for (0 <= 1, 1 <= 2, ...).
 * The driver data moves with the allocation, the runtime handle stays, and
 * every view of a rotated resource is redefined against its new surface.
 */
static HRESULT APIENTRY dxgi_rotate(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *p)
{
    SVU_DEVICE *d = (SVU_DEVICE *)p->hDevice;
    SVU_RESOURCE first, *r, *next;
    SVU_VIEW *v;
    UINT i, j;
    if (p->Resources < 2)
        return S_OK;
    SVU_LOG_FEW(4, "RotateResourceIdentities %u resources\n", p->Resources);
    first = *(SVU_RESOURCE *)p->pResources[0];
    for (i = 0; i < p->Resources; i++) {
        D3D10DDI_HRTRESOURCE hRT;
        r = (SVU_RESOURCE *)p->pResources[i];
        next = i + 1 < p->Resources ? (SVU_RESOURCE *)p->pResources[i + 1] : &first;
        hRT = r->hRT;
        *r = *next;
        r->hRT = hRT;
    }
    for (v = d->Views; v; v = v->Next) {
        for (j = 0; j < p->Resources; j++)
            if (v->Res == (SVU_RESOURCE *)p->pResources[j])
                break;
        if (j == p->Resources || v->DefSize < 8)
            continue;
        *(UINT32 *)cmd(d, v->DestroyCmd, sizeof(UINT32)) = v->Id;
        {
            UINT32 *c = cmd(d, v->DefCmd, v->DefSize);
            CopyMemory(c, v->Def, v->DefSize);
            ref_sid(d, &c[1], v->Res, v->Write);
        }
    }
    return S_OK;
}

/* DXGI Blt (windowed present into a differently sized buffer, format changes): a plain region copy */
static HRESULT APIENTRY dxgi_blt(DXGI_DDI_ARG_BLT *p)
{
    SVU_DEVICE *d = (SVU_DEVICE *)p->hDevice;
    SVU_RESOURCE *dst = (SVU_RESOURCE *)p->hDstResource, *src = (SVU_RESOURCE *)p->hSrcResource;
    SVGA3dCmdDXPredCopyRegion *c;
    UINT w, h;
    if (!dst || !src)
        return S_OK;
    w = p->DstRight - p->DstLeft;
    h = p->DstBottom - p->DstTop;
    if (src->Info.SvgaFormat != dst->Info.SvgaFormat || w != src->Info.Width || h != src->Info.Height) {
        /*
         * Format conversion or stretch: full-screen DXGI keeps an R8G8B8A8
         * back buffer and Blts it into a B8G8R8A8 primary (the mode's format)
         * before each flip. A region copy can't convert (the host refuses copies
         * between format groups), DX_PRESENTBLT draws with a sampler.
         */
        SVGA3dCmdDXPresentBlt *pb = cmd(d, SVGA_3D_CMD_DX_PRESENTBLT, sizeof(*pb));
        ref_sid(d, &pb->srcSid, src, FALSE);
        ref_sid(d, &pb->dstSid, dst, TRUE);
        pb->srcSubResource = p->SrcSubresource;
        pb->destSubResource = p->DstSubresource;
        pb->boxSrc.x = pb->boxSrc.y = pb->boxSrc.z = 0;
        pb->boxSrc.w = src->Info.Width;
        pb->boxSrc.h = src->Info.Height;
        pb->boxSrc.d = 1;
        pb->boxDest.x = p->DstLeft;
        pb->boxDest.y = p->DstTop;
        pb->boxDest.z = 0;
        pb->boxDest.w = w;
        pb->boxDest.h = h;
        pb->boxDest.d = 1;
        pb->mode = (w != src->Info.Width || h != src->Info.Height) ? SVGADX_PRESENTBLT_LINEAR : 0;
        {
            static LONG n;
            if (InterlockedIncrement(&n) <= 5)
                svu_log("DXGI Blt (present blt) %ux%u fmt %u -> %u,%u %ux%u fmt %u\n", src->Info.Width,
                        src->Info.Height, src->Info.SvgaFormat, p->DstLeft, p->DstTop, w, h, dst->Info.SvgaFormat);
        }
        goto done;
    }
    c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY_REGION, sizeof(*c));
    ref_sid(d, &c->dstSid, dst, TRUE);
    ref_sid(d, &c->srcSid, src, FALSE);
    c->dstSubResource = p->DstSubresource;
    c->srcSubResource = p->SrcSubresource;
    c->box.x = p->DstLeft;
    c->box.y = p->DstTop;
    c->box.w = w;
    c->box.h = h;
    c->box.d = 1;
    {
        static LONG n;
        if (InterlockedIncrement(&n) <= 5)
            svu_log("DXGI Blt %ux%u -> %u,%u %ux%u\n", src->Info.Width, src->Info.Height, p->DstLeft, p->DstTop, w, h);
    }
done:
    /*
     * Present flag: DXGI's redirected present (windowed, DWM on) copies the
     * back buffer into a surface shared with DWM. The runtime ties its present
     * history token (what tells DWM about the new frame) to the driver's next
     * command buffer submission: the driver must answer such a Blt with
     * exactly one pfnRenderCb ("WDDM PresentHistory" logo test; "DXGI
     * Presentation Path": the blt is atomic). Queued until a later flush, DWM
     * would hear of the frame late or with another frame's work.
     */
    if (p->Flags.Present) {
        static LONG n;
        if (InterlockedIncrement(&n) <= 5)
            svu_log("DXGI Blt with Present flag: submitting\n");
        svu_flush_why(9, d);        /* not 8: no amortized processing inside the runtime's Blt */
    }
    return S_OK;
}

static HRESULT APIENTRY dxgi_get_gamma_caps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *p)
{
    ZeroMemory(p->pGammaCapabilities, sizeof(*p->pGammaCapabilities));
    return S_OK;
}

static HRESULT APIENTRY dxgi_ok(void *p)
{
    (void)p;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Table                                                               */
/* ------------------------------------------------------------------ */

void svu_device_fini(SVU_DEVICE *d)
{
    UINT i;
    svu_flush(d);
    heaps_free(d);
    for (i = 0; i < 8; i++) {
        SVU_RESOURCE *ring = d->CbChunk[i];
        D3DDDICB_DEALLOCATE de;
        if (ring == NULL)
            continue;
        ZeroMemory(&de, sizeof(de));
        de.NumAllocations = 1;
        de.HandleList = &ring->hAlloc;
        d->KT->pfnDeallocateCb(d->hRTDevice.handle, &de);
        HeapFree(GetProcessHeap(), 0, ring);
        d->CbChunk[i] = NULL;
    }
}

HRESULT svu_device_init(SVU_DEVICE *d)
{
    D3DDDICB_CREATECONTEXT cc;
    HRESULT hr;
    ZeroMemory(&cc, sizeof(cc));
    hr = d->KT->pfnCreateContextCb(d->hRTDevice.handle, &cc);
    svu_log("CreateContextCb -> 0x%x cmd %p size %u allocs %u patches %u\n", hr, cc.pCommandBuffer,
            cc.CommandBufferSize, cc.AllocationListSize, cc.PatchLocationListSize);
    if (FAILED(hr))
        return hr;
    d->hContext = cc.hContext;
    d->Cmd = cc.pCommandBuffer;
    d->CmdSize = cc.CommandBufferSize;
    d->AllocList = cc.pAllocationList;
    d->AllocSize = cc.AllocationListSize;
    d->PatchList = cc.pPatchLocationList;
    d->PatchSize = cc.PatchLocationListSize;
    d->NextViewId = 0;
    d->NextShaderId = 0;
    ZeroMemory(d->Ids, sizeof(d->Ids));
    return S_OK;
}

void svu_device_funcs(SVU_DEVICE *d, D3D11DDI_DEVICEFUNCS *f)
{
    (void)d;
    f->pfnCheckFormatSupport = check_format_support;
    f->pfnCheckMultisampleQualityLevels = check_ms_quality;
    f->pfnCheckCounterInfo = check_counter_info;
    f->pfnCreateResource = create_resource;
    f->pfnDestroyResource = destroy_resource;
    f->pfnOpenResource = open_resource;
    f->pfnResourceCopy = resource_copy;
    f->pfnStagingResourceMap = resource_map;
    f->pfnStagingResourceUnmap = resource_unmap;
    f->pfnResourceMap = resource_map;
    f->pfnResourceUnmap = resource_unmap;
    f->pfnDynamicIABufferMapDiscard = resource_map;
    f->pfnDynamicIABufferMapNoOverwrite = resource_map;
    f->pfnDynamicIABufferUnmap = resource_unmap;
    f->pfnDynamicConstantBufferMapDiscard = resource_map;
    f->pfnDynamicConstantBufferUnmap = resource_unmap;
    f->pfnDynamicResourceMapDiscard = resource_map;
    f->pfnDynamicResourceUnmap = resource_unmap;
    f->pfnCreateRenderTargetView = create_rtv;
    f->pfnDestroyRenderTargetView = destroy_rtv;
    f->pfnClearRenderTargetView = clear_rtv;
    f->pfnSetRenderTargets = set_render_targets;
    f->pfnSetViewports = set_viewports;
    f->pfnCreateVertexShader = create_vs;
    f->pfnCreatePixelShader = create_ps;
    f->pfnDestroyShader = destroy_shader;
    f->pfnVsSetShader = vs_set_shader;
    f->pfnPsSetShader = ps_set_shader;
    f->pfnIaSetTopology = ia_set_topology;
    f->pfnIaSetInputLayout = ia_set_input_layout;
    f->pfnDraw = draw;
    f->pfnSetBlendState = set_blend_state;
    f->pfnSetDepthStencilState = set_depth_stencil_state;
    f->pfnSetRasterizerState = set_rasterizer_state;
    f->pfnFlush = flush;

    f->pfnResourceCopyRegion = resource_copy_region;
    f->pfnResourceUpdateSubresourceUP = update_subresource_up;
    f->pfnDefaultConstantBufferUpdateSubresourceUP = update_subresource_up;
    f->pfnCreateShaderResourceView = create_srv;
    f->pfnDestroyShaderResourceView = destroy_srv;
    f->pfnGenMips = gen_mips;
    f->pfnCreateDepthStencilView = create_dsv;
    f->pfnDestroyDepthStencilView = destroy_dsv;
    f->pfnClearDepthStencilView = clear_dsv;
    f->pfnCreateElementLayout = create_element_layout;
    f->pfnDestroyElementLayout = destroy_element_layout;
    f->pfnCreateBlendState = create_blend_state;
    f->pfnDestroyBlendState = destroy_blend_state;
    f->pfnCreateDepthStencilState = create_depth_stencil_state;
    f->pfnDestroyDepthStencilState = destroy_depth_stencil_state;
    f->pfnCreateRasterizerState = create_rasterizer_state;
    f->pfnDestroyRasterizerState = destroy_rasterizer_state;
    f->pfnCreateSampler = create_sampler;
    f->pfnDestroySampler = destroy_sampler;
    f->pfnVsSetConstantBuffers = vs_set_cbs;
    f->pfnPsSetConstantBuffers = ps_set_cbs;
    f->pfnGsSetConstantBuffers = gs_set_cbs;
    f->pfnVsSetShaderResources = vs_set_srvs;
    f->pfnPsSetShaderResources = ps_set_srvs;
    f->pfnGsSetShaderResources = gs_set_srvs;
    f->pfnVsSetSamplers = vs_set_samplers;
    f->pfnPsSetSamplers = ps_set_samplers;
    f->pfnGsSetSamplers = gs_set_samplers;
    f->pfnIaSetVertexBuffers = ia_set_vertex_buffers;
    f->pfnIaSetIndexBuffer = ia_set_index_buffer;
    f->pfnDrawIndexed = draw_indexed;
    f->pfnDrawInstanced = draw_instanced;
    f->pfnDrawIndexedInstanced = draw_indexed_instanced;
    f->pfnSetScissorRects = set_scissor_rects;
    f->pfnCreateQuery = create_query;
    f->pfnDestroyQuery = query_nop;
    f->pfnQueryBegin = query_nop;
    f->pfnQueryEnd = query_nop;
    f->pfnQueryGetData = query_get_data;
}

void svu_dxgi_funcs(SVU_DEVICE *d, DXGI1_1_DDI_BASE_FUNCTIONS *f)
{
    (void)d;
    f->pfnPresent = dxgi_present;
    f->pfnBlt = dxgi_blt;
    f->pfnRotateResourceIdentities = dxgi_rotate;
    f->pfnGetGammaCaps = dxgi_get_gamma_caps;
    f->pfnSetDisplayMode = (void *)dxgi_ok;
    f->pfnSetResourcePriority = (void *)dxgi_ok;
    f->pfnQueryResourceResidency = (void *)dxgi_ok;
}

