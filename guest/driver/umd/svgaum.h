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

/* id spaces (one per SVGA cotable we use) */
enum { SVU_ID_RTV, SVU_ID_DSV, SVU_ID_SRV, SVU_ID_ELEMENT, SVU_ID_BLEND, SVU_ID_DEPTH,
       SVU_ID_RAST, SVU_ID_SAMPLER, SVU_ID_SHADER, SVU_ID_QUERY, SVU_ID_TYPES };
#define SVU_ID_MAX 2048

/* every driver-private object (resource, view, state, shader...) gets this much */
#define SVU_OBJECT_SIZE 256

typedef struct _SVU_ADAPTER {
    D3D10DDI_HRTADAPTER hRTAdapter;
    const D3DDDI_ADAPTERCALLBACKS *Callbacks;
} SVU_ADAPTER;

#define SVU_UP_CHUNKS 8          /* upload ring: chunks used in turn, one per submission at least */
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
    UINT AllocGen;               /* bumped per submission (ref_sid's cache) */
    D3DDDI_PATCHLOCATIONLIST *PatchList;
    UINT PatchSize, PatchUsed;
    UINT NextViewId, NextShaderId;      /* unused (ids come from Ids[]) */
    /* object ids per DX cotable (svu_id_alloc in dx.c): one bit per id */
    UINT32 Ids[SVU_ID_TYPES][SVU_ID_MAX / 32];
    /* constant buffer upload ring (dx.c): UpdateSubresourceUP on a constant
       buffer writes a fresh slice here instead of waiting for the GPU */
    void *CbChunk[8];            /* SVU_RESOURCE, 128 KB each, used round robin */
    UINT CbCur, CbRingOff;
    UINT CbGen[8];               /* bumped each time a chunk is reused: older slices are gone */
    BOOL CbRingFailed;
    BOOL CbAdvance;              /* a submission happened: start a fresh chunk */
    void *BoundCb[3][16];        /* SVU_RESOURCE bound per VS/PS/GS slot */
    /* bound pixel-stage state, for the dbg-white / dbg-srvdump switches */
    void *PsSrv[16];             /* SVU_VIEW */
    UINT PsSampler[16];
    UINT CurShader[3];           /* VS, PS, GS shader ids */
    void *White[3];              /* SVU_VIEW: white 2D, cube, 3D textures (dbg-white) */
    void *Views;                 /* live SVU_VIEWs (dx.c): redefined when resources rotate */
    /* small immutable vertex/index buffers live in shared 4 MB heaps (dx.c,
       buffer heap): one surface id per heap instead of one per buffer */
    void *BufHeap[256];          /* SVU_BUFHEAP */
    UINT BufHeaps, BufHeapCur;
    /* their initial data goes through this upload ring, then a GPU copy */
    void *UpChunk[SVU_UP_CHUNKS]; /* SVU_RESOURCE, 1 MB each */
    UINT UpGen[SVU_UP_CHUNKS];   /* AllocGen when last written (unsubmitted use) */
    UINT UpCur, UpOff;
    BOOL UpAdvance;              /* a submission happened: start a fresh chunk */
    BOOL UpFailed;
    BOOL InAmortized;            /* inside pfnPerformAmortizedProcessingCb */
} SVU_DEVICE;

void svu_log(const char *fmt, ...);
/* log only the first n times this line runs */
#define SVU_LOG_FEW(n, ...) do { static LONG c_; if (InterlockedIncrement(&c_) <= (n)) svu_log(__VA_ARGS__); } while (0)
void svu_backtrace(const char *what);
int svu_is_size_slot(size_t slot);
void svu_device_funcs(SVU_DEVICE *dev, D3D11DDI_DEVICEFUNCS *f);
HRESULT svu_device_init(SVU_DEVICE *dev);
void svu_flush(SVU_DEVICE *dev);
void svu_device_fini(SVU_DEVICE *dev);
void svu_d3d10_1_funcs(const D3D11DDI_DEVICEFUNCS *t, D3D10_1DDI_DEVICEFUNCS *f);
void svu_d3d10_0_funcs(const D3D11DDI_DEVICEFUNCS *t, D3D10DDI_DEVICEFUNCS *f);
void svu_dxgi_funcs(SVU_DEVICE *dev, DXGI1_1_DDI_BASE_FUNCTIONS *f);
