/*
 * D3D11 device entry points implemented on SVGA3D DX (VGPU10) commands.
 * Written from Microsoft's public D3D10/11 DDI documentation and the SVGA3D
 * protocol headers (Mesa, MIT). SPDX-License-Identifier: MIT
 */
#include "svgaum.h"
#include "svga3d_reg.h"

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
} SVU_RESOURCE;

typedef struct _SVU_VIEW {
    UINT Id;                     /* cotable id */
    SVU_RESOURCE *Res;
} SVU_VIEW;

typedef struct _SVU_SHADER {
    UINT Id;
    UINT Type;                   /* SVGA3dShaderType */
} SVU_SHADER;

#define DEV(h) ((SVU_DEVICE *)(h).pDrvPrivate)
#define RES(h) ((SVU_RESOURCE *)(h).pDrvPrivate)

/* ------------------------------------------------------------------ */
/* Command stream                                                      */
/* ------------------------------------------------------------------ */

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
}

/* Reserve room for one command (id + body); returns the body. */
static void *cmd(SVU_DEVICE *d, UINT id, UINT body)
{
    SVGA3dCmdHeader *h;
    UINT need = sizeof(*h) + body;
    /* keep well inside the buffer: the KMD adds its own header per submission */
    if (d->CmdUsed + need > d->CmdSize / 2 || d->AllocUsed + 4 > d->AllocSize ||
        d->PatchUsed + 8 > d->PatchSize)
        svu_flush(d);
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

static UINT svga_format(DXGI_FORMAT f, UINT *bpp, UINT *rgba)
{
    *bpp = 32;
    *rgba = 0;
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:      *rgba = 1; return SVGA3D_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: *rgba = 1; return SVGA3D_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:   *rgba = 1; return SVGA3D_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:      return SVGA3D_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM:      return SVGA3D_B8G8R8X8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return SVGA3D_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:   return SVGA3D_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:  *bpp = 128; return SVGA3D_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:  *bpp = 64; return SVGA3D_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32_FLOAT:           return SVGA3D_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT:           return SVGA3D_D32_FLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:   return SVGA3D_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R32_UINT:            return SVGA3D_R32_UINT;
    case DXGI_FORMAT_R16_UINT:            *bpp = 16; return SVGA3D_R16_UINT;
    case DXGI_FORMAT_R8_UNORM:            *bpp = 8; return SVGA3D_R8_UNORM;
    case DXGI_FORMAT_UNKNOWN:             *bpp = 8; return SVGA3D_BUFFER;
    default:                              return SVGA3D_FORMAT_INVALID;
    }
}

static void APIENTRY check_format_support(D3D10DDI_HDEVICE h, DXGI_FORMAT f, UINT *pSupport)
{
    UINT bpp, rgba;
    (void)h;
    *pSupport = 0;
    if (svga_format(f, &bpp, &rgba) == SVGA3D_FORMAT_INVALID)
        return;
    *pSupport = D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE | D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET |
                D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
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

static void APIENTRY create_resource(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATERESOURCE *a,
                                     D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRT)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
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

    r->Info.Magic = SVK_ALLOC_MAGIC;
    r->Info.Type = SVK_ALLOC_GENERIC;
    r->Info.SvgaFormat = svga_format(a->Format, &bpp, &rgba);
    r->Info.Bpp = bpp;
    r->Info.Rgba = rgba;
    r->Info.Width = w;
    r->Info.Height = h;
    r->Info.Depth = a->pMipInfoList[0].TexelDepth ? a->pMipInfoList[0].TexelDepth : 1;
    r->Info.MipLevels = a->MipLevels;
    r->Info.ArraySize = a->ArraySize;
    r->Info.SampleCount = a->SampleDesc.Count;
    r->Info.Pitch = (w * bpp / 8 + 3) & ~3u;
    r->Info.Size = r->Info.Pitch * h * r->Info.Depth;      /* TODO: mips and arrays */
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
    if (r->Info.SvgaFormat == SVGA3D_FORMAT_INVALID)
        r->Info.SvgaFormat = SVGA3D_R8G8B8A8_UNORM;

    ZeroMemory(&ai, sizeof(ai));
    ai.pPrivateDriverData = &r->Info;
    ai.PrivateDriverDataSize = sizeof(r->Info);
    ai.VidPnSourceId = a->pPrimaryDesc ? a->pPrimaryDesc->VidPnSourceId : 0;
    ai.Flags.Primary = a->pPrimaryDesc != NULL;
    ZeroMemory(&al, sizeof(al));
    al.hResource = hRT.handle;
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    hr = d->KT->pfnAllocateCb(d->hRTDevice.handle, &al);
    svu_log("CreateResource dim %u fmt %u %ux%u bind 0x%x usage %u -> 0x%x alloc 0x%x\n",
            a->ResourceDimension, a->Format, w, h, a->BindFlags, a->Usage, hr, ai.hAllocation);
    if (FAILED(hr)) {
        d->UM->pfnSetErrorCb(d->hRTCoreLayer, hr);
        return;
    }
    r->hAlloc = ai.hAllocation;

    if (a->pInitialDataUP && a->pInitialDataUP[0].pSysMem) {
        D3DDDICB_LOCK lk;
        D3DDDICB_UNLOCK ul;
        SVGA3dCmdUpdateGBSurface *u;
        UINT y, row = w * bpp / 8;
        ZeroMemory(&lk, sizeof(lk));
        lk.hAllocation = r->hAlloc;
        if (SUCCEEDED(d->KT->pfnLockCb(d->hRTDevice.handle, &lk))) {
            const UCHAR *src = a->pInitialDataUP[0].pSysMem;
            UINT spitch = a->pInitialDataUP[0].SysMemPitch ? a->pInitialDataUP[0].SysMemPitch : row;
            for (y = 0; y < h; y++)
                CopyMemory((UCHAR *)lk.pData + y * r->Info.Pitch, src + y * spitch, row);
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
    svu_flush(d);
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
    HRESULT hr;
    (void)sub;
    (void)flags;

    if (type == D3D10_DDI_MAP_READ || type == D3D10_DDI_MAP_READWRITE) {
        SVGA3dCmdReadbackGBSurface *rb = cmd(d, SVGA_3D_CMD_READBACK_GB_SURFACE, sizeof(*rb));
        ref_sid(d, &rb->sid, r, TRUE);
    }
    svu_flush(d);
    ZeroMemory(&lk, sizeof(lk));
    lk.hAllocation = r->hAlloc;
    hr = d->KT->pfnLockCb(d->hRTDevice.handle, &lk);
    svu_log("Map type %u -> 0x%x %p pitch %u\n", type, hr, lk.pData, r->Info.Pitch);
    if (FAILED(hr)) {
        d->UM->pfnSetErrorCb(d->hRTCoreLayer, hr);
        return;
    }
    r->Mapped = TRUE;
    out->pData = lk.pData;
    out->RowPitch = r->Info.Pitch;
    out->DepthPitch = r->Info.Pitch * r->Info.Height;
}

static void APIENTRY resource_unmap(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT sub)
{
    SVU_DEVICE *d = DEV(hDev);
    SVU_RESOURCE *r = RES(hRes);
    D3DDDICB_UNLOCK ul;
    (void)sub;
    if (!r->Mapped)
        return;
    ul.NumAllocations = 1;
    ul.phAllocations = &r->hAlloc;
    d->KT->pfnUnlockCb(d->hRTDevice.handle, &ul);
    r->Mapped = FALSE;
    if (r->BindFlags) {           /* GPU-visible: the host copy needs the new data */
        SVGA3dCmdUpdateGBSurface *u = cmd(d, SVGA_3D_CMD_UPDATE_GB_SURFACE, sizeof(*u));
        ref_sid(d, &u->sid, r, TRUE);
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
    v->Id = d->NextViewId++;
    v->Res = RES(a->hDrvResource);
    c = cmd(d, SVGA_3D_CMD_DX_DEFINE_RENDERTARGET_VIEW, sizeof(*c));
    c->renderTargetViewId = v->Id;
    ref_sid(d, &c->sid, v->Res, TRUE);
    c->format = svga_format(a->Format, &bpp, &rgba);
    c->resourceDimension = SVGA3D_RESOURCE_TEXTURE2D;
    c->desc.tex.mipSlice = a->Tex2D.MipSlice;
    c->desc.tex.firstArraySlice = a->Tex2D.FirstArraySlice;
    c->desc.tex.arraySize = a->Tex2D.ArraySize ? a->Tex2D.ArraySize : 1;
}

static void APIENTRY destroy_rtv(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hView)
{
    SVU_VIEW *v = hView.pDrvPrivate;
    SVGA3dCmdDXDestroyRenderTargetView *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DESTROY_RENDERTARGET_VIEW, sizeof(*c));
    c->renderTargetViewId = v->Id;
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
    UINT i;

    s->Id = d->NextShaderId++;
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
        e->componentType = 0;                                               /* unknown: host decides */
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

/*
 * Pipeline state objects: milestone 3 keeps the host defaults (no state
 * object ids yet) but must pass the sample mask and stencil reference: the
 * DX context starts with sample mask 0, which masks every pixel of a draw.
 */
static void APIENTRY set_blend_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE h, const FLOAT factor[4], UINT mask)
{
    SVGA3dCmdDXSetBlendState *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_BLEND_STATE, sizeof(*c));
    (void)h;
    c->blendId = SVGA3D_INVALID_ID;
    c->blendFactor[0] = factor[0];
    c->blendFactor[1] = factor[1];
    c->blendFactor[2] = factor[2];
    c->blendFactor[3] = factor[3];
    c->sampleMask = mask;
}

static void APIENTRY set_depth_stencil_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE h, UINT ref)
{
    SVGA3dCmdDXSetDepthStencilState *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_DEPTHSTENCIL_STATE, sizeof(*c));
    (void)h;
    c->depthStencilId = SVGA3D_INVALID_ID;
    c->stencilRef = ref;
}

static void APIENTRY set_rasterizer_state(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE h)
{
    SVGA3dCmdDXSetRasterizerState *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_SET_RASTERIZER_STATE, sizeof(*c));
    (void)h;
    c->rasterizerId = SVGA3D_INVALID_ID;
}

static void APIENTRY draw(D3D10DDI_HDEVICE hDev, UINT count, UINT start)
{
    SVGA3dCmdDXDraw *c = cmd(DEV(hDev), SVGA_3D_CMD_DX_DRAW, sizeof(*c));
    c->vertexCount = count;
    c->startVertexLocation = start;
}

static void APIENTRY flush(D3D10DDI_HDEVICE hDev)
{
    svu_flush(DEV(hDev));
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
    svu_flush(d);
    ZeroMemory(&cb, sizeof(cb));
    cb.hSrcAllocation = src ? (src->hShadow ? src->hShadow : src->hAlloc) : 0;
    cb.hDstAllocation = dst ? dst->hAlloc : 0;
    cb.pDXGIContext = p->pDXGIContext;
    cb.hContext = d->hContext;
    hr = d->DXGI->pfnPresentCb(d->hRTDevice.handle, &cb);
    if (FAILED(hr))
        svu_log("PresentCb 0x%x\n", hr);
    return hr;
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
}

void svu_dxgi_funcs(SVU_DEVICE *d, DXGI1_1_DDI_BASE_FUNCTIONS *f)
{
    (void)d;
    f->pfnPresent = dxgi_present;
    f->pfnGetGammaCaps = dxgi_get_gamma_caps;
    f->pfnSetDisplayMode = (void *)dxgi_ok;
    f->pfnSetResourcePriority = (void *)dxgi_ok;
    f->pfnQueryResourceResidency = (void *)dxgi_ok;
}
