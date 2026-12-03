/*
 * D3D10.0 and D3D10.1 device tables on top of the D3D11 implementation.
 *
 * Windows 8+ DXGI decides an adapter's class by creating D3D10.1 and D3D10.0
 * devices (IDXGIAdapter::CheckInterfaceSupport); Windows 11's DWM treats an
 * adapter where both fail as feature level 9 only. D3D10.x and D3D11 share
 * most DDIs with identical signatures, so the 10.x tables reuse the D3D11
 * entry points and convert the few argument structs that differ.
 * SPDX-License-Identifier: MIT
 */

/* members with the same name and type in the D3D10.0, D3D10.1 and D3D11 tables */
#define SVU_D3D10_COMMON(C) \
    C(CalcPrivateDepthStencilStateSize) C(CalcPrivateElementLayoutSize) C(CalcPrivateOpenedResourceSize) C(CalcPrivateQuerySize) \
    C(CalcPrivateRasterizerStateSize) C(CalcPrivateRenderTargetViewSize) C(CalcPrivateSamplerSize) C(CalcPrivateShaderSize) \
    C(CheckCounter) C(CheckCounterInfo) C(CheckFormatSupport) C(CheckMultisampleQualityLevels) \
    C(ClearDepthStencilView) C(ClearRenderTargetView) C(CreateDepthStencilState) C(CreateElementLayout) \
    C(CreateGeometryShader) C(CreatePixelShader) C(CreateQuery) C(CreateRasterizerState) \
    C(CreateRenderTargetView) C(CreateSampler) C(CreateVertexShader) C(DefaultConstantBufferUpdateSubresourceUP) \
    C(DestroyBlendState) C(DestroyDepthStencilState) C(DestroyDepthStencilView) C(DestroyDevice) \
    C(DestroyElementLayout) C(DestroyQuery) C(DestroyRasterizerState) C(DestroyRenderTargetView) \
    C(DestroyResource) C(DestroySampler) C(DestroyShader) C(DestroyShaderResourceView) \
    C(Draw) C(DrawAuto) C(DrawIndexed) C(DrawIndexedInstanced) \
    C(DrawInstanced) C(DynamicConstantBufferMapDiscard) C(DynamicConstantBufferUnmap) C(DynamicIABufferMapDiscard) \
    C(DynamicIABufferMapNoOverwrite) C(DynamicIABufferUnmap) C(DynamicResourceMapDiscard) C(DynamicResourceUnmap) \
    C(Flush) C(GenMips) C(GsSetConstantBuffers) C(GsSetSamplers) \
    C(GsSetShader) C(GsSetShaderResources) C(IaSetIndexBuffer) C(IaSetInputLayout) \
    C(IaSetTopology) C(IaSetVertexBuffers) C(OpenResource) C(PsSetConstantBuffers) \
    C(PsSetSamplers) C(PsSetShader) C(PsSetShaderResources) C(QueryBegin) \
    C(QueryEnd) C(QueryGetData) C(ResourceCopy) C(ResourceCopyRegion) \
    C(ResourceIsStagingBusy) C(ResourceMap) C(ResourceReadAfterWriteHazard) C(ResourceResolveSubresource) \
    C(ResourceUnmap) C(ResourceUpdateSubresourceUP) C(SetBlendState) C(SetDepthStencilState) \
    C(SetPredication) C(SetRasterizerState) C(SetScissorRects) C(SetTextFilterSize) \
    C(SetViewports) C(ShaderResourceViewReadAfterWriteHazard) C(SoSetTargets) C(StagingResourceMap) \
    C(StagingResourceUnmap) C(VsSetConstantBuffers) C(VsSetSamplers) C(VsSetShader) \
    C(VsSetShaderResources)

static void APIENTRY d10_create_resource(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATERESOURCE *a,
                                         D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRT)
{
    D3D11DDIARG_CREATERESOURCE b;
    ZeroMemory(&b, sizeof(b));
    b.pMipInfoList = a->pMipInfoList;
    b.pInitialDataUP = a->pInitialDataUP;
    b.ResourceDimension = a->ResourceDimension;
    b.Usage = a->Usage;
    b.BindFlags = a->BindFlags;
    b.MapFlags = a->MapFlags;
    b.MiscFlags = a->MiscFlags;
    b.Format = a->Format;
    b.SampleDesc = a->SampleDesc;
    b.MipLevels = a->MipLevels;
    b.ArraySize = a->ArraySize;
    b.pPrimaryDesc = a->pPrimaryDesc;
    create_resource(hDev, &b, hRes, hRT);
}

/* D3D10.1 and D3D11 views differ only by the BufferEx union member */
static void APIENTRY d10_1_create_srv(D3D10DDI_HDEVICE hDev, const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *a,
                                      D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRT)
{
    D3D11DDIARG_CREATESHADERRESOURCEVIEW b;
    ZeroMemory(&b, sizeof(b));
    b.hDrvResource = a->hDrvResource;
    b.Format = a->Format;
    b.ResourceDimension = a->ResourceDimension;
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER)
        b.Buffer = a->Buffer;
    else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D)
        b.Tex3D = a->Tex3D;
    else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE)
        b.TexCube = a->TexCube;
    else
        b.Tex2D = a->Tex2D;
    create_srv(hDev, &b, hView, hRT);
}

/* D3D10.0 cube views have no First2DArrayFace/NumCubes (one cube) */
static void APIENTRY d10_0_create_srv(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATESHADERRESOURCEVIEW *a,
                                      D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRT)
{
    D3D11DDIARG_CREATESHADERRESOURCEVIEW b;
    ZeroMemory(&b, sizeof(b));
    b.hDrvResource = a->hDrvResource;
    b.Format = a->Format;
    b.ResourceDimension = a->ResourceDimension;
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER) {
        b.Buffer = a->Buffer;
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
        b.Tex3D = a->Tex3D;
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
        b.TexCube.MostDetailedMip = a->TexCube.MostDetailedMip;
        b.TexCube.MipLevels = a->TexCube.MipLevels;
        b.TexCube.First2DArrayFace = 0;
        b.TexCube.NumCubes = 1;
    } else {
        b.Tex2D = a->Tex2D;
    }
    create_srv(hDev, &b, hView, hRT);
}

static void APIENTRY d10_create_dsv(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *a,
                                    D3D10DDI_HDEPTHSTENCILVIEW hView, D3D10DDI_HRTDEPTHSTENCILVIEW hRT)
{
    D3D11DDIARG_CREATEDEPTHSTENCILVIEW b;
    ZeroMemory(&b, sizeof(b));
    b.hDrvResource = a->hDrvResource;
    b.Format = a->Format;
    b.ResourceDimension = a->ResourceDimension;
    b.Flags = 0;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE)
        b.TexCube = a->TexCube;
    else
        b.Tex2D = a->Tex2D;   /* 1D has the same layout */
    create_dsv(hDev, &b, hView, hRT);
}

static void APIENTRY d10_set_render_targets(D3D10DDI_HDEVICE hDev, const D3D10DDI_HRENDERTARGETVIEW *rtvs,
                                            UINT n, UINT clear, D3D10DDI_HDEPTHSTENCILVIEW dsv)
{
    set_render_targets(hDev, rtvs, n, clear, dsv, NULL, NULL, 0, 0, 0, 0);
}

/* D3D10.0 blend: one blend function for all render targets */
static void APIENTRY d10_0_create_blend_state(D3D10DDI_HDEVICE hDev, const D3D10_DDI_BLEND_DESC *a,
                                              D3D10DDI_HBLENDSTATE h, D3D10DDI_HRTBLENDSTATE hRT)
{
    D3D10_1_DDI_BLEND_DESC b;
    UINT i;
    ZeroMemory(&b, sizeof(b));
    b.AlphaToCoverageEnable = a->AlphaToCoverageEnable;
    b.IndependentBlendEnable = TRUE;
    for (i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
        b.RenderTarget[i].BlendEnable = a->BlendEnable[i];
        b.RenderTarget[i].SrcBlend = a->SrcBlend;
        b.RenderTarget[i].DestBlend = a->DestBlend;
        b.RenderTarget[i].BlendOp = a->BlendOp;
        b.RenderTarget[i].SrcBlendAlpha = a->SrcBlendAlpha;
        b.RenderTarget[i].DestBlendAlpha = a->DestBlendAlpha;
        b.RenderTarget[i].BlendOpAlpha = a->BlendOpAlpha;
        b.RenderTarget[i].RenderTargetWriteMask = a->RenderTargetWriteMask[i];
    }
    create_blend_state(hDev, &b, h, hRT);
}

static void APIENTRY d10_relocate(D3D10DDI_HDEVICE hDev, void *funcs)
{
    (void)hDev;
    (void)funcs;   /* our entry points don't keep a pointer to the table */
}

#define SVU_COPY(m) f->pfn##m = (void *)t->pfn##m;
#define SVU_D3D10_FIXUPS(f) \
    (f)->pfnCalcPrivateResourceSize = (void *)calc_private_size; \
    (f)->pfnCalcPrivateShaderResourceViewSize = (void *)calc_private_size; \
    (f)->pfnCalcPrivateDepthStencilViewSize = (void *)calc_private_size; \
    (f)->pfnCalcPrivateGeometryShaderWithStreamOutput = (void *)calc_private_size; \
    (f)->pfnCalcPrivateBlendStateSize = (void *)calc_private_size; \
    (f)->pfnCreateGeometryShaderWithStreamOutput = (void *)t->pfnCreateGeometryShaderWithStreamOutput; \
    (f)->pfnCreateResource = d10_create_resource; \
    (f)->pfnCreateDepthStencilView = d10_create_dsv; \
    (f)->pfnSetRenderTargets = d10_set_render_targets; \
    (f)->pfnRelocateDeviceFuncs = (void *)d10_relocate;

/* t: the device's full D3D11 table (stubs + implemented entry points) */
void svu_d3d10_1_funcs(const D3D11DDI_DEVICEFUNCS *t, D3D10_1DDI_DEVICEFUNCS *f)
{
    ZeroMemory(f, sizeof(*f));
    SVU_D3D10_COMMON(SVU_COPY)
    SVU_D3D10_FIXUPS(f)
    f->pfnCreateShaderResourceView = d10_1_create_srv;
    f->pfnCreateBlendState = t->pfnCreateBlendState;
    f->pfnResourceConvert = t->pfnResourceCopy;
    f->pfnResourceConvertRegion = t->pfnResourceCopyRegion;
}

void svu_d3d10_0_funcs(const D3D11DDI_DEVICEFUNCS *t, D3D10DDI_DEVICEFUNCS *f)
{
    ZeroMemory(f, sizeof(*f));
    SVU_D3D10_COMMON(SVU_COPY)
    SVU_D3D10_FIXUPS(f)
    f->pfnCreateShaderResourceView = d10_0_create_srv;
    f->pfnCreateBlendState = d10_0_create_blend_state;
}
