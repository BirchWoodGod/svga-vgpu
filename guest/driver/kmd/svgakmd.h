/*
 * svga-vgpu guest display driver: WDDM 1.1 kernel-mode miniport for the
 * VMware SVGA II virtual device (QEMU vmvga).
 *
 * Written from scratch for this project from Microsoft's public WDK
 * documentation and the SVGA II protocol headers published with Mesa (MIT).
 * See docs/own-driver.md.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <ntddk.h>
#include <dispmprt.h>
#include <d3dkmddi.h>

#include "svga_reg.h"

#define SVK_POOL_TAG 'kvgS'

/* ------------------------------------------------------------------ */
/* Debug output                                                        */
/* ------------------------------------------------------------------ */

/*
 * svk_log() goes to DbgPrintEx (a kernel debugger, if attached) and, when
 * g_svk_debugcon is set, to I/O port 0x402: QEMU's isa-debugcon device
 * (`-device isa-debugcon,iobase=0x402,chardev=...`) writes it straight to a
 * host file. No UART set-up, and no conflict with Windows' serial driver.
 */
void svk_log(const char *fmt, ...);
extern BOOLEAN g_svk_debugcon;
extern BOOLEAN g_svk_win8_or_later;   /* driver.c */
extern BOOLEAN g_svk_wddm12;          /* driver.c: WDDM 1.2 interface (Windows 8+) */

#define SVK_LOG(...) svk_log(__VA_ARGS__)
/* the first few times per call site only (noisy per-object logs) */
#define SVK_LOG_FEW(n, ...) do { static LONG c_; if (InterlockedIncrement(&c_) <= (n)) svk_log(__VA_ARGS__); } while (0)
void svk_debugcon_write(const char *p, size_t n);
void svk_log_backtrace(const char *what);
void svk_log_acpi_children(PDEVICE_OBJECT pdo, ULONG flags);
/* Log only the first n times a site is reached (bring-up tracing). */
/* timeline (bring-up profiling): calls 3000..3399 logged with a ms timestamp */
void svk_tl(const char *what, ULONG a, ULONG b);
#define SVK_LOG_FIRST(n, ...) do { static LONG c_; if (InterlockedIncrement(&c_) <= (n)) svk_log(__VA_ARGS__); } while (0)

/*
 * Locks usable from any IRQL: some DDIs (SetVidPnSourceAddress, the
 * interrupt-synchronized ones) may run above DISPATCH_LEVEL, where
 * KeAcquireSpinLock is not allowed. Holders raise to HIGH_LEVEL so an
 * interrupt on the same CPU can never spin on a lock its thread holds.
 * Keep the critical sections short.
 */
/*
 * IRQL = CR8 on x64. The WDK header declares KeGetCurrentIrql as a kernel
 * import here, and Windows 11's kernel no longer exports it.
 */
unsigned __int64 __readcr8(void);
#define svk_irql() ((KIRQL)__readcr8())

static __inline KIRQL svk_lock(PKSPIN_LOCK l)
{
    KIRQL old = svk_irql();
    if (old < HIGH_LEVEL)
        KeRaiseIrql(HIGH_LEVEL, &old);
    KeAcquireSpinLockAtDpcLevel(l);
    return old;
}

static __inline void svk_unlock(PKSPIN_LOCK l, KIRQL old)
{
    KeReleaseSpinLockFromDpcLevel(l);
    if (old < HIGH_LEVEL)
        KeLowerIrql(old);
}

/* ------------------------------------------------------------------ */
/* Our allocation description (allocation private driver data)         */
/* ------------------------------------------------------------------ */

#include "svk_proto.h"   /* SVK_ALLOC_INFO, UMD stream commands */

/* The driver's allocation object (DXGK_ALLOCATIONINFO.hAllocation). */
typedef struct _SVK_ALLOCATION {
    SVK_ALLOC_INFO Info;
    /* Last known segment placement (from SetVidPnSourceAddress/patching). */
    UINT SegmentId;
    PHYSICAL_ADDRESS SegmentAddress;
    /* GENERIC: the guest-backed surface and the MOB over its VRAM */
    ULONG Sid;
    ULONG MobId;
    ULONGLONG BoundAddress;      /* VRAM address the MOB covers now, 0 = none */
    BOOLEAN HostDirty;           /* SVK_ALLOC_F_GDI: the device's copy is newer than VRAM */
} SVK_ALLOCATION;

/* ------------------------------------------------------------------ */
/* Commands in our DMA buffers                                         */
/* ------------------------------------------------------------------ */

/*
 * The "GPU" engine of milestone 1 is the CPU: DMA buffers carry these
 * packets, DxgkDdiPatch resolves allocation addresses into a pending
 * submission record, and DxgkDdiSubmitCommand executes it (copies within
 * VRAM, then SVGA FIFO updates for the screen). The SVGA3D path replaces
 * this from milestone 2 on.
 */
enum {
    SVK_OP_NOP = 0x53560000,
    SVK_OP_BLT,
    SVK_OP_COLORFILL,
    SVK_OP_DXSTREAM,     /* from DxgkDdiRender: SVK_DXSTREAM_HDR + SVGA3D commands */
    SVK_OP_GDI,          /* from DxgkDdiRenderKm: SVK_CMD_GDI (gdi.c) */
};



typedef struct _SVK_SURF_REF {
    ULONGLONG Address;    /* filled in by DxgkDdiPatch: segment address */
    ULONG AllocIndex;     /* index into the DMA buffer's allocation list */
    ULONG Pitch;
    ULONG Bpp;
    ULONG Width;
    ULONG Height;
    ULONG Rgba;           /* 1 = R8G8B8A8 layout (D3D back buffers), 0 = B8G8R8A8 */
    struct _SVK_ALLOCATION *Alloc;  /* GENERIC (guest-backed surface): blt on the device (dx.c) */
} SVK_SURF_REF;

typedef struct _SVK_CMD_HDR {
    ULONG Op;
    ULONG Size;           /* bytes, including this header */
} SVK_CMD_HDR;

/* DMA buffer content made by DxgkDdiRender from a UMD command buffer */
typedef struct _SVK_DXREF {
    SVK_ALLOCATION *Alloc;
    ULONGLONG Address;           /* segment address (Render: last known, Patch: actual) */
    ULONG Write;                 /* DXGK_ALLOCATIONLIST.WriteOperation */
} SVK_DXREF;

typedef struct _SVK_DXSTREAM_HDR {
    SVK_CMD_HDR Hdr;             /* Op = SVK_OP_DXSTREAM, Size = everything */
    PVOID Context;               /* SVK_CONTEXT* */
    ULONG NumRefs;               /* SVK_DXREF[NumRefs], in allocation-list order */
    ULONG CmdBytes;              /* then the SVGA3D commands */
} SVK_DXSTREAM_HDR;

typedef struct _SVK_CMD_BLT {
    SVK_CMD_HDR Hdr;
    SVK_SURF_REF Src;
    SVK_SURF_REF Dst;
    RECT SrcRect;
    RECT DstRect;
    ULONG Color;          /* COLORFILL */
    ULONG NumRects;       /* followed by NumRects RECTs (dst sub-rects) */
} SVK_CMD_BLT;

/*
 * DMA buffers we have seen in DxgkDdiPatch: SubmitCommand only gets the
 * physical address, and dxgkrnl skips Patch when it resubmits a buffer whose
 * allocations did not move, so the mapping is remembered per buffer.
 */
#define SVK_MAX_DMABUFS 256
/* object table capacities (ids are below these) */
#define SVK_ID_MAX_MOBS        32768
#define SVK_ID_MAX_SURFACES    32768   /* vmvga: SVGA3D_MAX_SURFACE_IDS */
#define SVK_ID_MAX_DXCONTEXTS  64
#define SVK_DMA_BUFFER_SIZE (256 * 1024)
#define SVK_MAX_CMD_BYTES 4096

typedef struct _SVK_DMABUF {
    ULONGLONG Phys;
    PUCHAR Va;
    ULONG Size;
} SVK_DMABUF;

/* ------------------------------------------------------------------ */
/* Adapter state                                                       */
/* ------------------------------------------------------------------ */

typedef struct _SVK_MODE {
    ULONG Width;
    ULONG Height;
} SVK_MODE;

#define SVK_MAX_MODES 32

#define SVK_CB_SLOTS 24          /* < SVGA_CB_MAX_QUEUED_PER_CONTEXT (32) */
typedef struct _SVK_CBSLOT {
    PVOID Va;                    /* SVGACBHeader + commands */
    PHYSICAL_ADDRESS Pa;
    UINT Fence;                  /* scheduler fence to report when this buffer is done (0: none) */
} SVK_CBSLOT;

/* a flip from the UMD: shown once LastCompletedFence reaches Fence */
#define SVK_MAX_FLIPS 8
typedef struct _SVK_FLIP {
    ULONGLONG Address;
    ULONG Pitch;
    UINT Fence;
} SVK_FLIP;

typedef struct _SVK_ADAPTER {
    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    DXGK_DEVICE_INFO DeviceInfo;
    BOOLEAN Started;

    /* PCI resources */
    ULONG_PTR IoBase;            /* BAR0: index/value ports */
    PHYSICAL_ADDRESS VramPhys;   /* BAR1: VRAM (framebuffer) */
    ULONG VramBarSize;
    PHYSICAL_ADDRESS FifoPhys;   /* BAR2: command FIFO */
    ULONG FifoBarSize;
    BOOLEAN HaveInterrupt;

    /* SVGA device */
    ULONG SvgaId;
    ULONG Caps;
    ULONG Caps2;
    ULONG FifoCaps;
    ULONG VramSize;              /* SVGA_REG_VRAM_SIZE */
    ULONG FbSize;                /* SVGA_REG_FB_SIZE */
    ULONG FifoSize;              /* SVGA_REG_MEM_SIZE */
    ULONG MaxWidth;
    ULONG MaxHeight;
    volatile ULONG *Fifo;        /* mapped BAR2 */
    PUCHAR Vram;                 /* mapped BAR1 (cached, see vram mapping note) */
    KSPIN_LOCK RegLock;          /* index/value port pair */
    KSPIN_LOCK FifoLock;
    BOOLEAN ScreenObjects;       /* SVGA_FIFO_CAP_SCREEN_OBJECT(_2) */

    /* Modes and the current scan-out */
    SVK_MODE Modes[SVK_MAX_MODES];
    ULONG NumModes;
    ULONG CurWidth;
    ULONG CurHeight;
    ULONG CurPitch;
    BOOLEAN ScreenDefined;
    BOOLEAN SourceVisible;
    ULONGLONG PrimaryAddress;    /* segment address of the visible primary */
    BOOLEAN PrimaryValid;
    BOOLEAN ScanoutIsD3D;        /* scan-out is a flipped D3D surface (DWM): refreshed at vsync */
    ULONG VsyncTicks;
    BOOLEAN DwmFlips;            /* DWM's flips reach us (SVK_UCMD_FLIP): the GDI primary is stale */
    ULONG PrimaryWait;           /* ticks left before a new scan-out shows the primary after all */
    /*
     * The screen object has no backing store: vmvga keeps its own copy, filled
     * by BLIT_GMRFB_TO_SCREEN from whatever VRAM the GMRFB points at (hw.c).
     * ScreenLock keeps each GMRFB definition together with its blit.
     */
    KSPIN_LOCK ScreenLock;
    ULONGLONG ShowAddress;       /* segment address the screen is refreshed from */
    ULONG ShowPitch;
    ULONGLONG GmrfbOffset;       /* GMRFB as last defined (VRAM offset, pitch) */
    ULONG GmrfbPitch;
    BOOLEAN GmrfbValid;
    SVK_FLIP Flips[SVK_MAX_FLIPS]; /* UMD flips (SVK_UCMD_FLIP) waiting for their DMA buffer */
    ULONG FlipFirst, FlipCount;
    volatile LONG StFlips, StFlipsShown, StPresPrim, StRefresh;   /* screen statistics */
    volatile LONG StVsync, StPresents, StPresBlt, StMmioFlips;
    ULONG StTick;
    ULONGLONG StLast;

    /* Scheduler state */
    volatile UINT LastSubmittedFence;
    volatile UINT LastCompletedFence;
    KSPIN_LOCK DmaLock;
    ULONG DmaNext;               /* next slot to replace when the table is full */
    SVK_DMABUF *DmaBufs;         /* SVK_MAX_DMABUFS entries */
    ULONG NumDmaBufs;
    ULONG VsyncCount;

    /* 3D object model (gb.c) */
    BOOLEAN GbReady;
    KSPIN_LOCK CbLock;
    SVK_CBSLOT Cb[SVK_CB_SLOTS]; /* command buffer ring (gb.c) */
    ULONG CbHead, CbTail;        /* next to use, oldest in flight */
    volatile ULONG CbBusy;       /* buffers in flight */
    ULONG CbAsyncCount;
    volatile LONG LiveSurfaces;  /* defined GB surfaces (leak check) */
    BOOLEAN CbIrq;               /* async buffers raise SVGA_IRQFLAG_COMMAND_BUFFER */
    BOOLEAN CbSync;              /* registry/debug: wait for every buffer (old behaviour) */
    KTIMER CbTimer;              /* backup poll while buffers are in flight */
    KDPC CbDpc;
    ULONGLONG CbSeq;
    PVOID OTable[8];             /* object tables by SVGAOTableType */
    /* object ids, recycled (Windows 11's DWM makes and frees thousands) */
    KSPIN_LOCK IdLock;
    ULONG SidMap[SVK_ID_MAX_SURFACES / 32];
    ULONG MobMap[SVK_ID_MAX_MOBS / 32];
    ULONG CidMap[SVK_ID_MAX_DXCONTEXTS / 32];
    /* emulated vertical blank: a 60 Hz timer while dxgkrnl wants CRTC_VSYNC */
    KTIMER VsyncTimer;
    KDPC VsyncDpc;
    BOOLEAN VsyncInit;
    PVOID VsyncHrTimer;          /* Windows 8.1+: high-resolution EX_TIMER (driver.c) */
    volatile LONG VsyncOn;
    volatile LONG VsyncTimerOn;
    /* bugcheck screen (wddm12.c): legacy framebuffer layout */
    ULONG SysFbOffset, SysFbPitch, SysFbWidth, SysFbHeight;
} SVK_ADAPTER;

#define SVK_DEVICE_MAGIC  0x44564b53   /* 'SKVD' */
#define SVK_CONTEXT_MAGIC 0x43564b53   /* 'SKVC' */

typedef struct _SVK_CONTEXT SVK_CONTEXT;

typedef struct _SVK_DEVICE {
    ULONG Magic;                 /* SVK_DEVICE_MAGIC */
    SVK_ADAPTER *Adapter;
    HANDLE hDevice;
    SVK_CONTEXT *DxContext;      /* the device's context with a DX context id */
} SVK_DEVICE;

typedef struct _SVK_CONTEXT {
    ULONG Magic;                 /* SVK_CONTEXT_MAGIC */
    SVK_DEVICE *Device;
    UINT NodeOrdinal;
    ULONG Cid;                   /* DX context id, SVGA3D_INVALID_ID = none */
    PVOID CoTable[12];           /* SVGA_COTABLE_* backing (contiguous) */
    ULONG CoTableMob[12];
    PVOID CtxMob;                /* SVGADXContextMobFormat */
    ULONG CtxMobId;
    struct _SVK_SHADER_MOB *ShaderMobs;  /* shader code MOBs, freed with the context */
} SVK_CONTEXT;

typedef struct _SVK_SHADER_MOB {
    struct _SVK_SHADER_MOB *Next;
    ULONG MobId;
    PVOID Mem;
} SVK_SHADER_MOB;

ULONG svk_id_get(SVK_ADAPTER *a, ULONG *map, ULONG max);
void svk_id_put(SVK_ADAPTER *a, ULONG *map, ULONG max, ULONG id);

/* driver.c */
NTSTATUS svk_stop_device(SVK_ADAPTER *a, BOOLEAN release);
void svk_vsync_stop(SVK_ADAPTER *a);

/* wddm12.c: WDDM 1.2 entry points (Windows 8 and later) */
DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP SvkStopDeviceAndReleasePostDisplayOwnership;
DXGKDDI_SYSTEM_DISPLAY_ENABLE SvkSystemDisplayEnable;
DXGKDDI_SYSTEM_DISPLAY_WRITE SvkSystemDisplayWrite;
DXGKDDI_QUERYDEPENDENTENGINEGROUP SvkQueryDependentEngineGroup;
DXGKDDI_QUERYENGINESTATUS SvkQueryEngineStatus;
DXGKDDI_RESETENGINE SvkResetEngine;
DXGKDDI_GET_CHILD_CONTAINER_ID SvkGetChildContainerId;

/* gdi.c: GDI hardware acceleration (RenderKm) on the CPU engine */
#define SVK_GDI_REFS 4
typedef struct _SVK_CMD_GDI {
    SVK_CMD_HDR Hdr;             /* Op = SVK_OP_GDI, Size = all, sub-rects follow */
    DXGK_RENDERKM_COMMAND Cmd;   /* pSubRects not valid here: the rects follow */
    SVK_SURF_REF Ref[SVK_GDI_REFS]; /* by role: 0 dst, 1 src, 2 alpha (ClearType), 3 gamma table */
    ULONG NumRects;
} SVK_CMD_GDI;
NTSTATUS svk_gdi_render(SVK_ADAPTER *a, DXGKARG_RENDER *pArg);
void svk_gdi_execute(SVK_ADAPTER *a, const SVK_CMD_GDI *c);
void svk_gdi_cpu_begin(SVK_ADAPTER *a, SVK_ALLOCATION *al, ULONGLONG addr, const RECT *r);
void svk_gdi_cpu_end(SVK_ADAPTER *a, SVK_ALLOCATION *al, ULONGLONG addr, const RECT *r);
void svk_gdi_resolve(SVK_CMD_GDI *c, const DXGK_ALLOCATIONLIST *list, UINT n);

/* Segment ids (1-based in DXGK). */
#define SVK_SEGMENT_VRAM 1

/* ------------------------------------------------------------------ */
/* hw.c                                                                */
/* ------------------------------------------------------------------ */
ULONG svk_reg_read(SVK_ADAPTER *a, ULONG index);
void svk_reg_write(SVK_ADAPTER *a, ULONG index, ULONG value);
NTSTATUS svk_hw_init(SVK_ADAPTER *a);
void svk_hw_shutdown(SVK_ADAPTER *a);
void svk_fifo_write_cmd(SVK_ADAPTER *a, const ULONG *words, ULONG count);
void svk_fifo_sync(SVK_ADAPTER *a);
NTSTATUS svk_set_scanout(SVK_ADAPTER *a, ULONG width, ULONG height,
                         ULONG pitch, ULONGLONG vramOffset);
void svk_screen_blank(SVK_ADAPTER *a, BOOLEAN blank);
void svk_update_rect(SVK_ADAPTER *a, LONG x, LONG y, LONG w, LONG h);
void svk_screen_refresh(SVK_ADAPTER *a);
void svk_flip_queue(SVK_ADAPTER *a, ULONGLONG address, ULONG pitch, UINT fence);
void svk_flip_show(SVK_ADAPTER *a);
void svk_screen_paging(SVK_ADAPTER *a, ULONGLONG src, ULONGLONG dst, ULONGLONG size);
void svk_vga_mode(SVK_ADAPTER *a);

/* ------------------------------------------------------------------ */
/* gb.c                                                                */
/* ------------------------------------------------------------------ */
PVOID svk_alloc_contig(SIZE_T size, PHYSICAL_ADDRESS *pa);
void svk_free_contig(PVOID va);
NTSTATUS svk_cb_submit(SVK_ADAPTER *a, const void *cmds, ULONG bytes, ULONG cid, ULONG *errOffset);
NTSTATUS svk_cb_submit_ex(SVK_ADAPTER *a, const void *cmds, ULONG bytes, ULONG cid, ULONG *errOffset, BOOLEAN wait);
void svk_cb_fence(SVK_ADAPTER *a, UINT fence);
void svk_cb_poll(SVK_ADAPTER *a, BOOLEAN fromDpc);
void svk_cb_drain(SVK_ADAPTER *a);
void svk_cb_timer_start(SVK_ADAPTER *a);
void svk_cb_timer_stop(SVK_ADAPTER *a);
NTSTATUS svk_gb_init(SVK_ADAPTER *a);

/* dx.c */
NTSTATUS svk_dx_create_context(SVK_ADAPTER *a, SVK_CONTEXT *c);
void svk_dx_destroy_context(SVK_ADAPTER *a, SVK_CONTEXT *c);
NTSTATUS svk_dx_define_surface(SVK_ADAPTER *a, SVK_ALLOCATION *alloc);
void svk_dx_destroy_surface(SVK_ADAPTER *a, SVK_ALLOCATION *alloc);
void svk_execute_dx(SVK_ADAPTER *a, const SVK_DXSTREAM_HDR *s);
BOOLEAN svk_dx_present_blt(SVK_ADAPTER *a, const struct _SVK_CMD_BLT *c, const RECT *rects, ULONG n);
NTSTATUS APIENTRY SvkRenderDx(const HANDLE hContext, DXGKARG_RENDER *pArg);
void svk_gb_shutdown(SVK_ADAPTER *a);

/* ------------------------------------------------------------------ */
/* vidpn.c                                                             */
/* ------------------------------------------------------------------ */
void svk_build_mode_list(SVK_ADAPTER *a);
NTSTATUS APIENTRY SvkIsSupportedVidPn(const HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *pArg);
NTSTATUS APIENTRY SvkRecommendFunctionalVidPn(const HANDLE hAdapter, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const pArg);
NTSTATUS APIENTRY SvkEnumVidPnCofuncModality(const HANDLE hAdapter, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pArg);
NTSTATUS APIENTRY SvkSetVidPnSourceAddress(const HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEADDRESS *pArg);
NTSTATUS APIENTRY SvkSetVidPnSourceVisibility(const HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEVISIBILITY *pArg);
NTSTATUS APIENTRY SvkCommitVidPn(const HANDLE hAdapter, const DXGKARG_COMMITVIDPN *const pArg);
NTSTATUS APIENTRY SvkUpdateActiveVidPnPresentPath(const HANDLE hAdapter, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const pArg);
NTSTATUS APIENTRY SvkRecommendMonitorModes(const HANDLE hAdapter, const DXGKARG_RECOMMENDMONITORMODES *const pArg);
NTSTATUS APIENTRY SvkRecommendVidPnTopology(const HANDLE hAdapter, const DXGKARG_RECOMMENDVIDPNTOPOLOGY *const pArg);

/* ------------------------------------------------------------------ */
/* memory.c                                                            */
/* ------------------------------------------------------------------ */
NTSTATUS svk_query_segments(SVK_ADAPTER *a, DXGK_QUERYSEGMENTOUT *out);
NTSTATUS APIENTRY SvkCreateAllocation(const HANDLE hAdapter, DXGKARG_CREATEALLOCATION *pArg);
NTSTATUS APIENTRY SvkDestroyAllocation(const HANDLE hAdapter, const DXGKARG_DESTROYALLOCATION *pArg);
NTSTATUS APIENTRY SvkDescribeAllocation(const HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *pArg);
NTSTATUS APIENTRY SvkGetStandardAllocationDriverData(const HANDLE hAdapter, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pArg);
NTSTATUS APIENTRY SvkOpenAllocation(const HANDLE hDevice, const DXGKARG_OPENALLOCATION *pArg);
NTSTATUS APIENTRY SvkCloseAllocation(const HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *pArg);
NTSTATUS APIENTRY SvkBuildPagingBuffer(const HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *pArg);

/* ------------------------------------------------------------------ */
/* present.c                                                           */
/* ------------------------------------------------------------------ */
NTSTATUS APIENTRY SvkPresent(const HANDLE hContext, DXGKARG_PRESENT *pArg);
NTSTATUS APIENTRY SvkRender(const HANDLE hContext, DXGKARG_RENDER *pArg);
NTSTATUS APIENTRY SvkPatch(const HANDLE hAdapter, const DXGKARG_PATCH *pArg);
NTSTATUS APIENTRY SvkSubmitCommand(const HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *pArg);
NTSTATUS APIENTRY SvkPreemptCommand(const HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *pArg);
NTSTATUS APIENTRY SvkQueryCurrentFence(const HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *pArg);
void svk_complete_fence(SVK_ADAPTER *a, UINT fence, BOOLEAN preempted, UINT preemptFence);
void svk_complete_fence_ex(SVK_ADAPTER *a, UINT fence, BOOLEAN queueDpc);
void svk_execute(SVK_ADAPTER *a, const UCHAR *data, ULONG bytes);
