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
    UINT RingOff;
} SVU_RESOURCE;

#define SVU_CBRING_SIZE (128 * 1024)   /* per chunk */

static void rebind_cb(SVU_DEVICE *d, SVU_RESOURCE *r);

/* dynamic buffers at least this big are mapped through a write-watched shadow */
#define SVU_SHADOW_MIN (256 * 1024)

typedef struct _SVU_VIEW {
    UINT Id;                     /* cotable id: keep first (input layouts and states read it) */
    SVU_RESOURCE *Res;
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

/* why the UMD submits: logged every 2000 submissions (bring-up profiling) */
static const char *const g_flush_why[] = { "other", "full", "destroy", "map", "unmap",
                                           "cb-ring-wrap", "update", "flush-ddi", "present" };
static LONG g_flush_count[9];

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
}

void svu_flush(SVU_DEVICE *d)
{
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
    hr = d->KT->pfnRenderCb(d->hRTDevice.handle, &r);
    if (FAILED(hr))
        svu_log("RenderCb failed 0x%x\n", hr);
    d->Cmd = r.pNewCommandBuffer;
    d->CmdSize = r.NewCommandBufferSize;
    d->AllocList = r.pNewAllocationList;
    d->AllocSize = r.NewAllocationListSize;
    d->PatchList = r.pNewPatchLocationList;
    d->PatchSize = r.NewPatchLocationListSize;
    d->CmdUsed = d->AllocUsed = d->PatchUsed = 0;
    d->CbAdvance = TRUE;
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
    for (i = 0; i < d->AllocUsed; i++)
        if (d->AllocList[i].hAllocation == r->hAlloc)
            break;
    if (i == d->AllocUsed) {
        d->AllocList[i].hAllocation = r->hAlloc;
        d->AllocList[i].Value = 0;
        d->AllocUsed++;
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
    if (a->BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE)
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
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    {
        static LONG n;
        if (FAILED(hr) || (a->BindFlags & (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_DEPTH_STENCIL)) ||
            InterlockedIncrement(&n) <= 200)
            svu_log("CreateResource dim %u fmt %u %ux%ux%u mips %u layers %u bind 0x%x usage %u misc 0x%x cpu 0x%x size %u -> 0x%x\n",
                    a->ResourceDimension, a->Format, w, h, r->Info.Depth, r->Mips, r->Layers,
                    a->BindFlags, a->Usage, a->MiscFlags, a->MapFlags, r->Info.Size, hr);
    }
    if (FAILED(hr)) {
        d->UM->pfnSetErrorCb(d->hRTCoreLayer, hr);
        return;
    }
    r->hAlloc = ai.hAllocation;
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER && a->Usage == D3D10_DDI_USAGE_DYNAMIC &&
        r->Info.Size >= SVU_SHADOW_MIN) {
        r->Shadow = VirtualAlloc(NULL, r->Info.Size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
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
        if (SUCCEEDED(d->KT->pfnLockCb(d->hRTDevice.handle, &lk))) {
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
            ul.NumAllocations = 1;
            ul.phAllocations = &r->hAlloc;
            d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
            u = cmd(d, SVGA_3D_CMD_UPDATE_GB_SURFACE, sizeof(*u));
            ref_sid(d, &u->sid, r, TRUE);
        }
    }
}

static void APIENTRY destroy_resource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    D3DDDICB_DEALLOCATE de;
    UINT st, slot;
    svu_flush_why(2, d);
    for (st = 0; st < 3; st++)
        for (slot = 0; slot < 16; slot++)
            if (d->BoundCb[st][slot] == r)
                d->BoundCb[st][slot] = NULL;
    if (r->Shadow) {
        VirtualFree(r->Shadow, 0, MEM_RELEASE);
        r->Shadow = NULL;
    }
    if (r->hAlloc == 0)
        return;
    ZeroMemory(&de, sizeof(de));
    de.NumAllocations = 1;
    de.HandleList = &r->hAlloc;
    d->KT->pfnDeallocateCb(d->hRTDevice.handle, &de);
    r->hAlloc = 0;
}

static void APIENTRY resource_copy(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst, D3D10DDI_HRESOURCE hSrc)
{
    SVU_DEVICE *d = DEV(hDev);
    SVGA3dCmdDXPredCopy *c = cmd(d, SVGA_3D_CMD_DX_PRED_COPY, sizeof(*c));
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

    if (r->InRing) {
        r->InRing = FALSE;        /* mapped in place again: its slots go back to it */
        rebind_cb(d, r);
    }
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
    hr = d->KT->pfnLockCb(d->hRTDevice.handle, &lk);
    if (FAILED(hr) && lk.Flags.IgnoreSync) {
        /* VidMm refuses IgnoreSync for our VRAM segment: wait the old way */
        SVU_LOG_FEW(8, "Map type %u: IgnoreSync lock -> 0x%x, retrying\n", type, hr);
        /* a failed LockCb can leave output fields set: start from a clean struct */
        ZeroMemory(&lk, sizeof(lk));
        lk.hAllocation = r->hAlloc;
        svu_flush_why(3, d);
        hr = d->KT->pfnLockCb(d->hRTDevice.handle, &lk);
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
        static PVOID pages[65536];   /* 256 MB of 4 KB pages */
        ULONG_PTR n = ARRAYSIZE(pages), i;
        ULONG psize;
        UINT lo = ~0u, hi = 0;
        D3DDDICB_LOCK lk;
        r->Mapped = FALSE;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, r->Shadow, r->Info.Size, pages, &n, &psize) != 0 || n == 0)
            return;
        ZeroMemory(&lk, sizeof(lk));
        lk.hAllocation = r->hAlloc;
        if (r->MappedType == D3D10_DDI_MAP_WRITE_NOOVERWRITE)
            lk.Flags.IgnoreSync = 1;
        else
            svu_flush_why(4, d);                   /* queued draws still read the old contents */
        if (FAILED(d->KT->pfnLockCb(d->hRTDevice.handle, &lk))) {
            ZeroMemory(&lk, sizeof(lk));
            lk.hAllocation = r->hAlloc;
            svu_flush_why(4, d);
            if (FAILED(d->KT->pfnLockCb(d->hRTDevice.handle, &lk)))
                return;
        }
        for (i = 0; i < n; i++) {
            UINT off = (UINT)((UCHAR *)pages[i] - r->Shadow);
            UINT len = off + psize > r->Info.Size ? r->Info.Size - off : psize;
            CopyMemory((UCHAR *)lk.pData + off, r->Shadow + off, len);
            if (off < lo) lo = off;
            if (off + len > hi) hi = off + len;
        }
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
        d->CbCur = (d->CbCur + 1) % 8;
        d->CbRingOff = 0;
        d->CbAdvance = FALSE;
    }
    ring = cb_ring(d, d->CbCur);
    if (ring == NULL)
        return FALSE;
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = ring->hAlloc;
    lk.Flags.WriteOnly = 1;
    hr = d->KT->pfnLockCb(d->hRTDevice.handle, &lk);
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
    r->InRing = TRUE;
    r->RingChunk = ring;
    r->RingOff = d->CbRingOff;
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
    if (FAILED(d->KT->pfnLockCb(d->hRTDevice.handle, &lk)))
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
    c->box.x = dx;
    c->box.y = dy;
    c->box.z = dz;
    if (box) {
        c->box.srcx = box->left;
        c->box.srcy = box->top;
        c->box.srcz = box->front;
        c->box.w = box->right - box->left;
        c->box.h = box->bottom - box->top;
        c->box.d = box->back - box->front;
    } else {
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
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_SHADERRESOURCE_VIEW, sizeof(*c));
    c->shaderResourceViewId = v->Id;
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
    view_track(d, v, SVGA_3D_CMD_DX_DEFINE_SHADERRESOURCE_VIEW, SVGA_3D_CMD_DX_DESTROY_SHADERRESOURCE_VIEW, c,
               sizeof(*c), FALSE);
}

static void APIENTRY destroy_srv(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hView)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDestroyShaderResourceView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_SHADERRESOURCE_VIEW, sizeof(*c));
    c->shaderResourceViewId = v->Id;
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

static void create_shader(SVU_DEVICE *d, const UINT *code, D3D10DDI_HSHADER hShader, UINT type,
                          const D3D10DDIARG_STAGE_IO_SIGNATURES *sig)
{
    SVU_SHADER *s = hShader.pDrvPrivate;
    UINT bytes = code[1] * 4;               /* token 1 = program length in DWORDs */
    UINT nin = sig ? sig->NumInputSignatureEntries : 0;
    UINT nout = sig ? sig->NumOutputSignatureEntries : 0;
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
        e->minPrecision = 0;
    }
    svu_log("CreateShader id %u type %u %u bytes, signatures %u in %u out\n", s->Id, type, bytes, nin, nout);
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
        c->perRT[i].srcBlend = (uint8)rt->SrcBlend;
        c->perRT[i].destBlend = (uint8)rt->DestBlend;
        c->perRT[i].blendOp = (uint8)rt->BlendOp;
        c->perRT[i].srcBlendAlpha = (uint8)rt->SrcBlendAlpha;
        c->perRT[i].destBlendAlpha = (uint8)rt->DestBlendAlpha;
        c->perRT[i].blendOpAlpha = (uint8)rt->BlendOpAlpha;
        c->perRT[i].renderTargetWriteMask = rt->RenderTargetWriteMask;
    }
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
    c->depthWriteMask = (SVGA3dDepthWriteMask)a->DepthWriteMask;
    c->depthFunc = (SVGA3dComparisonFunc)a->DepthFunc;
    c->stencilEnable = (uint8)a->StencilEnable;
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
    c->frontCounterClockwise = (uint8)a->FrontCounterClockwise;
    c->depthBias = a->DepthBias;
    c->depthBiasClamp = a->DepthBiasClamp;
    c->slopeScaledDepthBias = a->SlopeScaledDepthBias;
    c->depthClipEnable = (uint8)a->DepthClipEnable;
    c->scissorEnable = (uint8)a->ScissorEnable;
    c->multisampleEnable = (SVGA3dMultisampleRastEnable)a->MultisampleEnable;
    c->antialiasedLineEnable = (uint8)a->AntialiasedLineEnable;
    c->lineWidth = 1.0f;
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
    for (i = 0; i < n; i++)
        ids[i] = state_id(v[i].pDrvPrivate);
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
    for (i = 0; i < n; i++)
        ids[i] = state_id(v[i].pDrvPrivate);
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
        ref_sid(d, &vb[i].sid, r && r->hAlloc ? r : NULL, FALSE);
        vb[i].stride = strides[i];
        vb[i].offset = offsets[i];
    }
}

static void APIENTRY ia_set_index_buffer(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hBuf, DXGI_FORMAT fmt, UINT offset)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = hBuf.pDrvPrivate;
    UINT bpp, rgba;
    SVGA3dCmdDXSetIndexBuffer *c = cmd(d, SVGA_3D_CMD_DX_SET_INDEX_BUFFER, sizeof(*c));
    ref_sid(d, &c->sid, r && r->hAlloc ? r : NULL, FALSE);
    c->format = r ? svga_format(fmt, &bpp, &rgba) : SVGA3D_R16_UINT;
    c->offset = offset;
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

static void APIENTRY draw(D3D10DDI_HDEVICE hDev, UINT count, UINT start)
{
    SVGA3dCmdDXDraw *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW, sizeof(*c));
    c->vertexCount = count;
    c->startVertexLocation = start;
}

static void APIENTRY draw_indexed(D3D10DDI_HDEVICE hDev, UINT count, UINT start, INT base)
{
    SVGA3dCmdDXDrawIndexed *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW_INDEXED, sizeof(*c));
    c->indexCount = count;
    c->startIndexLocation = start;
    c->baseVertexLocation = base;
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
    SVGA3dCmdDXDrawIndexedInstanced *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW_INDEXED_INSTANCED, sizeof(*c));
    c->indexCountPerInstance = count;
    c->instanceCount = instances;
    c->startIndexLocation = start;
    c->baseVertexLocation = base;
    c->startInstanceLocation = startInst;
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

static HRESULT APIENTRY dxgi_present(DXGI_DDI_ARG_PRESENT *p)
{
    SVU_DEVICE *d = (SVU_DEVICE *)p->hDevice;
    SVU_RESOURCE *src = (SVU_RESOURCE *)p->hSurfaceToPresent;
    SVU_RESOURCE *dst = (SVU_RESOURCE *)p->hDstResource;
    DXGIDDICB_PRESENT cb;
    HRESULT hr;

    /*
     * Milestone 3: the picture goes through guest memory. Copy the back
     * buffer into its shadow, read that into the shadow's allocation, and let
     * the kernel's present blt copy it to the screen.
     */
    if (p->Flags.Flip && src) {
        /*
         * Flip (Windows 11's DWM): the back buffer itself becomes the scan-out
         * surface. Read the GPU copy back into its own allocation (its MOB
         * lives in VRAM); the kernel then points the screen object at it in
         * DxgkDdiSetVidPnSourceAddress.
         */
        SVGA3dCmdReadbackGBSurface *rb = cmd(d, SVGA_3D_CMD_READBACK_GB_SURFACE, sizeof(*rb));
        ref_sid(d, &rb->sid, src, TRUE);
        svu_flush_why(8, d);
        ZeroMemory(&cb, sizeof(cb));
        cb.hSrcAllocation = src->hAlloc;
        cb.pDXGIContext = p->pDXGIContext;
        cb.hContext = d->hContext;
        hr = d->DXGI->pfnPresentCb(d->hRTDevice.handle, &cb);
        SVU_LOG_FEW(12, "flip present: src alloc 0x%x primary %u interval %u -> 0x%x\n", src->hAlloc,
                    src->Info.Type, p->FlipInterval, hr);
        if (FAILED(hr))
            SVU_LOG_FEW(20, "PresentCb (flip) 0x%x: src %ux%u type %u flags 0x%x\n", hr, src->Info.Width,
                        src->Info.Height, src->Info.Type, src->Info.Flags);
        return hr;
    }
    if (src && (src->hShadow || make_shadow(d, src))) {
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
    ZeroMemory(&cb, sizeof(cb));
    cb.hSrcAllocation = src ? (src->hShadow ? src->hShadow : src->hAlloc) : 0;
    cb.hDstAllocation = dst ? dst->hAlloc : 0;
    cb.pDXGIContext = p->pDXGIContext;
    cb.hContext = d->hContext;
    hr = d->DXGI->pfnPresentCb(d->hRTDevice.handle, &cb);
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
    if (w > src->Info.Width) w = src->Info.Width;
    if (h > src->Info.Height) h = src->Info.Height;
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
