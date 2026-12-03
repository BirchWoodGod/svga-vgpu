/*
 * The implemented D3D11 device and DXGI entry points (the rest are logging
 * stubs, see umd.c). SPDX-License-Identifier: MIT
 */
#include "svgaum.h"
#include <stddef.h>

#define SLOT(m) (offsetof(D3D11DDI_DEVICEFUNCS, m) / sizeof(void *))

int svu_is_size_slot(size_t s)
{
    return s == SLOT(pfnCalcPrivateResourceSize) || s == SLOT(pfnCalcPrivateOpenedResourceSize) ||
           s == SLOT(pfnCalcPrivateShaderResourceViewSize) ||
           s == SLOT(pfnCalcPrivateRenderTargetViewSize) ||
           s == SLOT(pfnCalcPrivateDepthStencilViewSize) || s == SLOT(pfnCalcPrivateElementLayoutSize) ||
           s == SLOT(pfnCalcPrivateBlendStateSize) || s == SLOT(pfnCalcPrivateDepthStencilStateSize) ||
           s == SLOT(pfnCalcPrivateRasterizerStateSize) || s == SLOT(pfnCalcPrivateShaderSize) ||
           s == SLOT(pfnCalcPrivateGeometryShaderWithStreamOutput) ||
           s == SLOT(pfnCalcPrivateSamplerSize) || s == SLOT(pfnCalcPrivateQuerySize) ||
           s == SLOT(pfnCalcPrivateDeferredContextSize) || s == SLOT(pfnCalcPrivateCommandListSize) ||
           s == SLOT(pfnCalcPrivateTessellationShaderSize) ||
           s == SLOT(pfnCalcPrivateUnorderedAccessViewSize);
}

void svu_device_funcs(SVU_DEVICE *dev, D3D11DDI_DEVICEFUNCS *f)
{
    (void)dev;
    (void)f;
}

void svu_dxgi_funcs(SVU_DEVICE *dev, DXGI1_1_DDI_BASE_FUNCTIONS *f)
{
    (void)dev;
    (void)f;
}
