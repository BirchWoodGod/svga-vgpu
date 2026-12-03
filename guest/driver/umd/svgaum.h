/*
 * svga-vgpu D3D10/11 user-mode driver: shared declarations.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <windows.h>
/* the DDI headers use the kernel status type */
typedef LONG NTSTATUS;
#include <d3d10umddi.h>
#include <stdarg.h>
#include "svk_proto.h"

/* every driver-private object (resource, view, state, shader...) gets this much */
#define SVU_OBJECT_SIZE 256

typedef struct _SVU_ADAPTER {
    D3D10DDI_HRTADAPTER hRTAdapter;
    const D3DDDI_ADAPTERCALLBACKS *Callbacks;
} SVU_ADAPTER;

typedef struct _SVU_DEVICE {
    SVU_ADAPTER *Adapter;
    D3D10DDI_HRTDEVICE hRTDevice;
    D3D10DDI_HRTCORELAYER hRTCoreLayer;
    const D3DDDI_DEVICECALLBACKS *KT;                   /* kernel thunks (pfnRenderCb...) */
    const D3D11DDI_CORELAYER_DEVICECALLBACKS *UM;        /* runtime (pfnSetErrorCb...) */
    DXGI_DDI_BASE_CALLBACKS *DXGI;

    /* command stream into the runtime's buffers (dx.c) */
    HANDLE hContext;
    void *Cmd;
    UINT CmdSize, CmdUsed;
    D3DDDI_ALLOCATIONLIST *AllocList;
    UINT AllocSize, AllocUsed;
    D3DDDI_PATCHLOCATIONLIST *PatchList;
    UINT PatchSize, PatchUsed;
    UINT NextViewId, NextShaderId;
} SVU_DEVICE;

void svu_log(const char *fmt, ...);
void svu_backtrace(const char *what);
int svu_is_size_slot(size_t slot);
void svu_device_funcs(SVU_DEVICE *dev, D3D11DDI_DEVICEFUNCS *f);
HRESULT svu_device_init(SVU_DEVICE *dev);
void svu_flush(SVU_DEVICE *dev);
void svu_dxgi_funcs(SVU_DEVICE *dev, DXGI1_1_DDI_BASE_FUNCTIONS *f);
