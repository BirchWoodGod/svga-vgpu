/*
 * DriverEntry, adapter life cycle (PnP, power, interrupts), adapter queries,
 * child devices, devices and contexts.
 *
 * Written from Microsoft's public WDDM documentation (WDK, d3dkmddi.h /
 * dispmprt.h DDIs). SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"

BOOLEAN g_svk_win8_or_later;   /* set in DriverEntry (RtlGetVersion) */
BOOLEAN g_svk_wddm12;          /* registered with the WDDM 1.2 (Windows 8) interface */
#ifdef SVK_CDD_INTEROP
static const BOOLEAN g_svk_cdd_interop = TRUE;   /* experiment: CDD-DWM interop instead of GDI acceleration */
#else
static const BOOLEAN g_svk_cdd_interop = FALSE;
#endif
#include "svga3d_reg.h"
#include <acpiioct.h>
#include <stdarg.h>
#include <ntstrsafe.h>

BOOLEAN g_svk_debugcon = TRUE;

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

#define SVK_DEBUGCON_PORT 0x402

void svk_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    size_t i;

    va_start(ap, fmt);
    if (!NT_SUCCESS(RtlStringCbVPrintfA(buf, sizeof(buf), fmt, ap)))
        buf[sizeof(buf) - 1] = 0;
    va_end(ap);

    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "svgavgpu: %s", buf);
    if (g_svk_debugcon) {
        /* one rep outsb per line: KVM hands the whole string to QEMU in one
         * exit, so lines from different CPUs don't interleave */
        char line[268] = "svgavgpu: ";
        size_t n = 10;
        for (i = 0; buf[i] && n < sizeof(line); i++)
            line[n++] = buf[i];
        svk_debugcon_write(line, n);
    }
}

/* ------------------------------------------------------------------ */
/* PnP / power                                                         */
/* ------------------------------------------------------------------ */

static NTSTATUS APIENTRY SvkAddDevice(const PDEVICE_OBJECT Pdo, PVOID *MiniportDeviceContext)
{
    SVK_ADAPTER *a;

    if (Pdo == NULL || MiniportDeviceContext == NULL)
        return STATUS_INVALID_PARAMETER;
    a = ExAllocatePoolWithTag(NonPagedPool, sizeof(*a), SVK_POOL_TAG);
    if (a == NULL)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(a, sizeof(*a));
    a->Pdo = Pdo;
    KeInitializeSpinLock(&a->DmaLock);
    *MiniportDeviceContext = a;
    SVK_LOG("AddDevice %p (PDO %p)\n", a, Pdo);
    svk_log_backtrace("AddDevice");
    return STATUS_SUCCESS;
}

static NTSTATUS find_resources(SVK_ADAPTER *a)
{
    PCM_RESOURCE_LIST list = a->DeviceInfo.TranslatedResourceList;
    ULONG f, i, nmem = 0;
    PHYSICAL_ADDRESS mem[2] = { 0 };
    ULONG memLen[2] = { 0 };

    if (list == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (f = 0; f < list->Count; f++) {
        PCM_PARTIAL_RESOURCE_LIST pl = &list->List[f].PartialResourceList;
        for (i = 0; i < pl->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &pl->PartialDescriptors[i];
            switch (d->Type) {
            case CmResourceTypePort:
                if (a->IoBase == 0)
                    a->IoBase = (ULONG_PTR)d->u.Port.Start.QuadPart;
                break;
            case CmResourceTypeMemory:
                if (nmem < 2) {
                    mem[nmem] = d->u.Memory.Start;
                    memLen[nmem] = d->u.Memory.Length;
                    nmem++;
                }
                break;
            case CmResourceTypeInterrupt:
                a->HaveInterrupt = TRUE;
                break;
            default:
                break;
            }
        }
    }
    if (a->IoBase == 0 || nmem < 2) {
        SVK_LOG("resources: io 0x%llx, %u memory ranges: not an SVGA II device\n",
                (ULONGLONG)a->IoBase, nmem);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* PCI BAR order: BAR1 = VRAM, BAR2 = FIFO. */
    a->VramPhys = mem[0];
    a->VramBarSize = memLen[0];
    a->FifoPhys = mem[1];
    a->FifoBarSize = memLen[1];
    SVK_LOG("resources: io 0x%llx vram 0x%llx+0x%x fifo 0x%llx+0x%x irq %u\n",
            (ULONGLONG)a->IoBase, a->VramPhys.QuadPart, a->VramBarSize,
            a->FifoPhys.QuadPart, a->FifoBarSize, a->HaveInterrupt);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkStartDevice(const PVOID MiniportDeviceContext,
                                        PDXGK_START_INFO DxgkStartInfo,
                                        PDXGKRNL_INTERFACE DxgkInterface,
                                        PULONG NumberOfVideoPresentSources,
                                        PULONG NumberOfChildren)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    NTSTATUS st;
    ULONG fb, fbStart;

    UNREFERENCED_PARAMETER(DxgkStartInfo);
    SVK_LOG("StartDevice at %lu ms since boot (interface size %u version 0x%x)\n",
            (ULONG)(KeQueryInterruptTime() / 10000), DxgkInterface->Size, DxgkInterface->Version);
    /* built with the Windows 8 headers: Windows 7's DXGKRNL_INTERFACE is shorter */
    RtlZeroMemory(&a->Dxgk, sizeof(a->Dxgk));
    RtlCopyMemory(&a->Dxgk, DxgkInterface, min(DxgkInterface->Size, sizeof(a->Dxgk)));
    st = a->Dxgk.DxgkCbGetDeviceInformation(a->Dxgk.DeviceHandle, &a->DeviceInfo);
    if (!NT_SUCCESS(st)) {
        SVK_LOG("StartDevice: GetDeviceInformation 0x%x\n", st);
        return st;
    }
    st = find_resources(a);
    if (!NT_SUCCESS(st))
        return st;

    /* If the two memory BARs came in the other order, the device knows. */
    st = svk_hw_init(a);
    if (!NT_SUCCESS(st)) {
        SVK_LOG("StartDevice: hw init 0x%x\n", st);
        return st;
    }
    fbStart = svk_reg_read(a, SVGA_REG_FB_START);
    fb = (ULONG)a->VramPhys.QuadPart;
    if (fbStart != 0 && fbStart != fb)
        SVK_LOG("warning: SVGA_REG_FB_START 0x%x != first memory BAR 0x%x\n", fbStart, fb);

    a->DmaBufs = ExAllocatePoolWithTag(NonPagedPool, sizeof(SVK_DMABUF) * SVK_MAX_DMABUFS,
                                       SVK_POOL_TAG);
    if (a->DmaBufs == NULL)
        return STATUS_NO_MEMORY;

    svk_build_mode_list(a);
    svk_gb_init(a);            /* 3D/DX object model; failure leaves 2D working */
    if (a->GbReady)
        svk_cb_timer_start(a);
    a->SourceVisible = TRUE;
    a->Started = TRUE;
    *NumberOfVideoPresentSources = 1;
    *NumberOfChildren = 1;
#ifdef SVK_GDB_PAUSE
    {
        /* debug build: show the callers' addresses, then wait for gdb */
        LARGE_INTEGER t;
        svk_log_backtrace("StartDevice");
        SVK_LOG("pausing %u s for the debugger\n", SVK_GDB_PAUSE);
        t.QuadPart = -10000000LL * SVK_GDB_PAUSE;
        KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
#endif
    SVK_LOG("StartDevice ok: %u modes\n", a->NumModes);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkStopDevice(const PVOID MiniportDeviceContext)
{
    SVK_LOG("StopDevice\n");
    return svk_stop_device(MiniportDeviceContext, FALSE);
}

/* StopDevice, and StopDeviceAndReleasePostDisplayOwnership (release = TRUE, wddm12.c) */
NTSTATUS svk_stop_device(SVK_ADAPTER *a, BOOLEAN release)
{
    UNREFERENCED_PARAMETER(release);
    svk_log_backtrace("StopDevice");
    svk_vsync_stop(a);
    svk_cb_drain(a);
    svk_cb_timer_stop(a);
    if (a->CbIrq && (a->Caps & SVGA_CAP_IRQMASK))
        svk_reg_write(a, SVGA_REG_IRQMASK, 0);
    a->CbIrq = FALSE;
    KeFlushQueuedDpcs();
    svk_hw_shutdown(a);
    svk_gb_shutdown(a);
    if (a->DmaBufs) {
        ExFreePoolWithTag(a->DmaBufs, SVK_POOL_TAG);
        a->DmaBufs = NULL;
    }
    a->NumDmaBufs = 0;
    a->Started = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkRemoveDevice(const PVOID MiniportDeviceContext)
{
    SVK_LOG("RemoveDevice\n");
    svk_log_backtrace("RemoveDevice");
    ExFreePoolWithTag(MiniportDeviceContext, SVK_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkDispatchIoRequest(const PVOID MiniportDeviceContext,
                                              ULONG VidPnSourceId,
                                              PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkSetPowerState(const PVOID MiniportDeviceContext,
                                          ULONG DeviceUid,
                                          DEVICE_POWER_STATE DevicePowerState,
                                          POWER_ACTION ActionType)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    UNREFERENCED_PARAMETER(ActionType);
    SVK_LOG("SetPowerState uid 0x%x D%d\n", DeviceUid, (int)DevicePowerState - 1);
    if (DeviceUid == DISPLAY_ADAPTER_HW_ID && DevicePowerState == PowerDeviceD0 &&
        a->Started && a->PrimaryValid) {
        svk_set_scanout(a, a->CurWidth, a->CurHeight, a->CurPitch,
                        a->PrimaryAddress - (ULONGLONG)a->VramPhys.QuadPart);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkNotifyAcpiEvent(const PVOID MiniportDeviceContext,
                                            DXGK_EVENT_TYPE EventType, ULONG Event,
                                            PVOID Argument, PULONG AcpiFlags)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Argument);
    SVK_LOG("NotifyAcpiEvent type %d event 0x%x\n", (int)EventType, Event);
    UNREFERENCED_PARAMETER(AcpiFlags);
    return STATUS_SUCCESS;
}

/* Called at high IRQL before a bugcheck / on reset: give the screen to VGA. */
static VOID APIENTRY SvkResetDevice(const PVOID MiniportDeviceContext)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    if (a->IoBase) {
        WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), SVGA_REG_ENABLE);
        WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT), SVGA_REG_ENABLE_DISABLE);
    }
}

static VOID APIENTRY SvkUnload(VOID)
{
    SVK_LOG("Unload\n");
}

static NTSTATUS APIENTRY SvkQueryInterface(const PVOID MiniportDeviceContext,
                                           PQUERY_INTERFACE QueryInterface)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    SVK_LOG("QueryInterface v%u size %u\n", QueryInterface->Version, QueryInterface->Size);
    return STATUS_NOT_SUPPORTED;
}

static VOID APIENTRY SvkControlEtwLogging(BOOLEAN Enable, ULONG Flags, UCHAR Level)
{
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

/* ------------------------------------------------------------------ */
/* Interrupts                                                          */
/* ------------------------------------------------------------------ */

static BOOLEAN APIENTRY SvkInterruptRoutine(const PVOID MiniportDeviceContext, ULONG MessageNumber)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    ULONG status;
    UNREFERENCED_PARAMETER(MessageNumber);
    if (a->IoBase == 0 || !(a->Caps & SVGA_CAP_IRQMASK))
        return FALSE;
    /* The line may be shared: only claim it if the device raised it. */
    status = READ_PORT_ULONG((PULONG)(a->IoBase + SVGA_IRQSTATUS_PORT));
    if (status == 0)
        return FALSE;
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_IRQSTATUS_PORT), status);
    /* command buffers finished: the DPC reports their fences */
    a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    return TRUE;
}

static VOID APIENTRY SvkDpcRoutine(const PVOID MiniportDeviceContext)
{
    SVK_ADAPTER *a = MiniportDeviceContext;
    svk_cb_poll(a, TRUE);
    a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
}

/* backup for a lost interrupt: poll the command-buffer ring every timer tick */
static VOID svk_cb_timer_dpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    SVK_ADAPTER *a = Context;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    if (a->CbBusy)
        svk_cb_poll(a, FALSE);
}

void svk_cb_timer_start(SVK_ADAPTER *a)
{
    LARGE_INTEGER due;
    KeInitializeTimer(&a->CbTimer);
    KeInitializeDpc(&a->CbDpc, svk_cb_timer_dpc, a);
    due.QuadPart = -10000;                      /* 1 ms */
    KeSetTimerEx(&a->CbTimer, due, 1, &a->CbDpc);
}

void svk_cb_timer_stop(SVK_ADAPTER *a)
{
    if (a->CbDpc.DeferredRoutine)
        KeCancelTimer(&a->CbTimer);
}

typedef struct _SVK_NOTIFY_CTX {
    SVK_ADAPTER *Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
} SVK_NOTIFY_CTX;

static BOOLEAN svk_notify_sync(PVOID Context)
{
    SVK_NOTIFY_CTX *c = Context;
    c->Adapter->Dxgk.DxgkCbNotifyInterrupt(c->Adapter->Dxgk.DeviceHandle, &c->Data);
    return TRUE;
}

/*
 * Report a finished (or preempted) DMA buffer to the scheduler as if the
 * GPU had raised an interrupt: DxgkCbNotifyInterrupt must run at the
 * device's interrupt IRQL, which DxgkCbSynchronizeExecution gives us.
 */
static void complete_fence(SVK_ADAPTER *a, UINT fence, BOOLEAN preempted, UINT preemptFence, BOOLEAN queueDpc);

void svk_complete_fence(SVK_ADAPTER *a, UINT fence, BOOLEAN preempted, UINT preemptFence)
{
    complete_fence(a, fence, preempted, preemptFence, TRUE);
}

void svk_complete_fence_ex(SVK_ADAPTER *a, UINT fence, BOOLEAN queueDpc)
{
    complete_fence(a, fence, FALSE, 0, queueDpc);
}

static void complete_fence(SVK_ADAPTER *a, UINT fence, BOOLEAN preempted, UINT preemptFence, BOOLEAN queueDpc)
{
    SVK_NOTIFY_CTX c;
    BOOLEAN ret = FALSE;
    NTSTATUS st;

    RtlZeroMemory(&c, sizeof(c));
    c.Adapter = a;
    if (preempted) {
        c.Data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
        c.Data.DmaPreempted.PreemptionFenceId = preemptFence;
        c.Data.DmaPreempted.LastCompletedFenceId = fence;
    } else {
        a->LastCompletedFence = fence;
        c.Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        c.Data.DmaCompleted.SubmissionFenceId = fence;
    }
    if (svk_irql() > DISPATCH_LEVEL) {
        /* Already at device IRQL (called inside a synchronized routine). */
        svk_notify_sync(&c);
    } else {
        st = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, svk_notify_sync, &c, 0, &ret);
        if (!NT_SUCCESS(st))
            SVK_LOG("SynchronizeExecution failed 0x%x (fence %u)\n", st, fence);
    }
    {
        static LONG once;
        if (InterlockedExchange(&once, 1) == 0)
            SVK_LOG("first fence %u completed at IRQL %u\n", fence, (ULONG)svk_irql());
    }
    if (queueDpc)
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
}

/*
 * vmvga has no vertical blank interrupt, so a 60 Hz timer stands in for it
 * while dxgkrnl has CRTC_VSYNC enabled: D3D presents with a sync interval
 * and WaitForVBlank wait for these notifications (without them a game that
 * paces itself on the display blocks forever).
 */
void svk_tl(const char *what, ULONG a, ULONG b)
{
    static volatile LONG n;
    static LARGE_INTEGER t0;
    LONG k = InterlockedIncrement(&n);
    LARGE_INTEGER f, t;
    if (k < 3000 || k >= 3400)
        return;
    t = KeQueryPerformanceCounter(&f);
    if (k == 3000)
        t0 = t;
    SVK_LOG("TL %lu.%03lu %s %lu %lu\n", (ULONG)((t.QuadPart - t0.QuadPart) * 1000 / f.QuadPart),
            (ULONG)((t.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart % 1000), what, a, b);
}

static VOID svk_vsync_dpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    SVK_ADAPTER *a = Context;
    SVK_NOTIFY_CTX c;
    BOOLEAN ret = FALSE;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    if (!a->Started)
        return;
    /*
     * vmvga shows VRAM only on an explicit blit. On Windows 8+ DWM flips
     * between buffers of its own without a present blt we could hook: every
     * tick, copy the newest flip whose readback has landed (SVK_UCMD_FLIP,
     * hw.c). Windows 7 presents through our present blt (which updates the
     * screen itself).
     */
    if (a->ScreenDefined && g_svk_win8_or_later)
        svk_flip_show(a);
    if (g_svk_win8_or_later && ++a->StTick % 120 == 0) {
        ULONGLONG now = KeQueryInterruptTime();     /* 100 ns units */
        ULONG ms = a->StLast ? (ULONG)((now - a->StLast) / 10000) : 0;
        a->StLast = now;
        SVK_LOG("screen t=%lu ms (+%lu): flips %ld shown %ld, vsyncs %ld, presents %ld (blt %ld), primary blts %ld, "
                "refreshes %ld, mmio flips %ld, source 0x%llx (primary 0x%llx)\n", (ULONG)(now / 10000), ms,
                InterlockedExchange(&a->StFlips, 0), InterlockedExchange(&a->StFlipsShown, 0),
                InterlockedExchange(&a->StVsync, 0), InterlockedExchange(&a->StPresents, 0),
                InterlockedExchange(&a->StPresBlt, 0), InterlockedExchange(&a->StPresPrim, 0),
                InterlockedExchange(&a->StRefresh, 0), InterlockedExchange(&a->StMmioFlips, 0), a->ShowAddress,
                a->PrimaryAddress);
    }
    if (!a->VsyncOn)
        return;
    svk_tl("vsync", 0, 0);
    InterlockedIncrement(&a->StVsync);
    RtlZeroMemory(&c, sizeof(c));
    c.Adapter = a;
    c.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
    c.Data.CrtcVsync.VidPnTargetId = 0;
    c.Data.CrtcVsync.PhysicalAddress.QuadPart = (LONGLONG)a->PrimaryAddress;
    a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, svk_notify_sync, &c, 0, &ret);
    a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
}

/*
 * A KTIMER fires on the system clock tick (15.6 ms by default), so a 16 ms
 * period comes out as alternating 15.6/31.2 ms: ~40 vblanks a second, and
 * DWM composes at most once per vblank. Windows 8.1+ has high-resolution
 * timers (ExAllocateTimer with EX_TIMER_HIGH_RESOLUTION): looked up at run
 * time, so the driver still loads on Windows 7 (KTIMER there).
 */
typedef PVOID (NTAPI *SVK_EXALLOCATETIMER)(PVOID Callback, PVOID Context, ULONG Attributes);
typedef BOOLEAN (NTAPI *SVK_EXSETTIMER)(PVOID Timer, LONGLONG DueTime, LONGLONG Period, PVOID Parameters);
typedef BOOLEAN (NTAPI *SVK_EXCANCELTIMER)(PVOID Timer, PVOID Parameters);
#define SVK_EX_TIMER_HIGH_RESOLUTION 0x4
static SVK_EXSETTIMER g_svk_ex_set_timer;
static SVK_EXCANCELTIMER g_svk_ex_cancel_timer;

static VOID NTAPI svk_vsync_hrtimer(PVOID Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    svk_vsync_dpc(NULL, Context, NULL, NULL);
}

void svk_vsync_stop(SVK_ADAPTER *a)
{
    if (!a->VsyncInit)
        return;
    InterlockedExchange(&a->VsyncOn, 0);
    InterlockedExchange(&a->VsyncTimerOn, 0);
    if (a->VsyncHrTimer)
        g_svk_ex_cancel_timer(a->VsyncHrTimer, NULL);
    else
        KeCancelTimer(&a->VsyncTimer);
    KeFlushQueuedDpcs();
}

static void svk_vsync_enable(SVK_ADAPTER *a, BOOLEAN on)
{
    if (!a->VsyncInit) {
        UNICODE_STRING n1, n2, n3;
        SVK_EXALLOCATETIMER alloc;
        KeInitializeTimer(&a->VsyncTimer);
        KeInitializeDpc(&a->VsyncDpc, svk_vsync_dpc, a);
        RtlInitUnicodeString(&n1, L"ExAllocateTimer");
        RtlInitUnicodeString(&n2, L"ExSetTimer");
        RtlInitUnicodeString(&n3, L"ExCancelTimer");
        alloc = (SVK_EXALLOCATETIMER)MmGetSystemRoutineAddress(&n1);
        g_svk_ex_set_timer = (SVK_EXSETTIMER)MmGetSystemRoutineAddress(&n2);
        g_svk_ex_cancel_timer = (SVK_EXCANCELTIMER)MmGetSystemRoutineAddress(&n3);
        if (alloc && g_svk_ex_set_timer && g_svk_ex_cancel_timer)
            a->VsyncHrTimer = alloc((PVOID)svk_vsync_hrtimer, a, SVK_EX_TIMER_HIGH_RESOLUTION);
        SVK_LOG("vsync timer: %s\n", a->VsyncHrTimer ? "high resolution (16.67 ms)" : "KTIMER (system tick)");
        a->VsyncInit = TRUE;
    }
    /*
     * The timer keeps running once started (it also refreshes a flipped D3D
     * scan-out, which must not stop when dxgkrnl turns vsync interrupts off);
     * VsyncOn only gates the CRTC_VSYNC notifications.
     */
    InterlockedExchange(&a->VsyncOn, on ? 1 : 0);
    if (on && InterlockedExchange(&a->VsyncTimerOn, 1) == 0) {
        if (a->VsyncHrTimer) {
            g_svk_ex_set_timer(a->VsyncHrTimer, -166667, 166667, NULL);   /* 60 Hz, 100 ns units */
        } else {
            LARGE_INTEGER due;
            due.QuadPart = -166667;                     /* 16.7 ms, relative */
            KeSetTimerEx(&a->VsyncTimer, due, 16, &a->VsyncDpc);
        }
    }
}

static NTSTATUS APIENTRY SvkControlInterrupt(const HANDLE hAdapter,
                                             const DXGK_INTERRUPT_TYPE InterruptType,
                                             BOOLEAN EnableInterrupt)
{
    SVK_ADAPTER *a = hAdapter;
    SVK_LOG_FEW(20, "ControlInterrupt type %d enable %u\n", (int)InterruptType, EnableInterrupt);
    svk_tl("ctlint", (ULONG)InterruptType, EnableInterrupt);
    if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC)
        svk_vsync_enable(a, EnableInterrupt);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkGetScanLine(const HANDLE hAdapter, DXGKARG_GETSCANLINE *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    /* Virtual display: pretend to be in vertical blank half the time. */
    a->VsyncCount++;
    pArg->InVerticalBlank = (a->VsyncCount & 1) != 0;
    pArg->ScanLine = pArg->InVerticalBlank ? 0 : a->CurHeight / 2;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Adapter info                                                        */
/* ------------------------------------------------------------------ */

static NTSTATUS APIENTRY SvkQueryAdapterInfo(const HANDLE hAdapter,
                                             const DXGKARG_QUERYADAPTERINFO *pArg)
{
    SVK_ADAPTER *a = hAdapter;

    SVK_LOG("QueryAdapterInfo type %d in %u out %u\n", (int)pArg->Type, pArg->InputDataSize, pArg->OutputDataSize);
    switch (pArg->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *caps = pArg->pOutputData;
        /* Windows 7's structure ends before the WDDM 1.2 members */
        const ULONG win7size = FIELD_OFFSET(DXGK_DRIVERCAPS, PreemptionCaps);
        const BOOLEAN wddm12 = g_svk_wddm12 && pArg->OutputDataSize >= sizeof(*caps);
        if (pArg->OutputDataSize < win7size)
            return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(caps, wddm12 ? sizeof(*caps) : win7size);
        caps->HighestAcceptableAddress.QuadPart = -1;
        caps->MaxAllocationListSlotId = 16;
        caps->ApertureSegmentCommitLimit = 0;
        caps->MaxPointerWidth = 0;          /* software cursor in milestone 1 */
        caps->MaxPointerHeight = 0;
        caps->PointerCaps.Value = 0;
        caps->InterruptMessageNumber = 0;
        caps->NumberOfSwizzlingRanges = 0;
        caps->MaxOverlays = 0;
        caps->GammaRampCaps.Value = 0;
        caps->PresentationCaps.Value = 0;
        caps->PresentationCaps.NoScreenToScreenBlt = 1;
        caps->PresentationCaps.NoOverlapScreenBlt = 1;
        /* Without this bit Windows 8+'s dxgkrnl reports a WDDM 1.1 driver as
           WDDM 1.0 (KMT driver version 1000) and Windows 11's DWM limits it to
           FL 9_3. Windows 7's CDD would send its GDI drawing to RenderKm, which
           doesn't draw yet, so only from Windows 8 on (its CDD sent nothing). */
        caps->PresentationCaps.SupportKernelModeCommandBuffer = g_svk_win8_or_later && !g_svk_cdd_interop;
#ifdef SVK_GDI_ACCEL
        if (caps->PresentationCaps.SupportKernelModeCommandBuffer) {
            /*
             * GDI acceleration on the CPU engine (gdi.c): 4-byte pitches,
             * textures up to 16384, no blends/stretches within one surface
             * (CDD uses a temporary then), no ClearType temporary needed.
             */
            caps->PresentationCaps.AlignmentShift = 2;
            caps->PresentationCaps.MaxTextureWidthShift = 3;
            caps->PresentationCaps.MaxTextureHeightShift = 3;
            caps->PresentationCaps.NoSameBitmapAlphaBlend = 1;
            caps->PresentationCaps.NoSameBitmapStretchBlt = 1;
            caps->PresentationCaps.NoSameBitmapTransparentBlt = 1;
            caps->PresentationCaps.NoSameBitmapOverlappedAlphaBlend = 1;
            caps->PresentationCaps.NoSameBitmapOverlappedStretchBlt = 1;
            caps->PresentationCaps.NoTempSurfaceForClearTypeBlend = 1;
        }
#endif
#ifdef SVK_CDD_INTEROP
        caps->PresentationCaps.DriverSupportsCddDwmInterop = g_svk_cdd_interop;
#endif
        caps->MaxQueuedFlipOnVSync = 0;
        caps->FlipCaps.Value = 0;
        caps->SchedulingCaps.Value = 0;
        caps->MemoryManagementCaps.Value = 0;
        caps->MemoryManagementCaps.PagingNode = 0;
        caps->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
        caps->WDDMVersion = DXGKDDI_WDDMv1;
        if (wddm12) {
            /* without this dxgkrnl keeps treating us as WDDM 1.1 (KMT driver version 1105) */
            caps->WDDMVersion = DXGKDDI_WDDMv1_2;
            /*
             * WDDM 1.2 mandatory features (wddm12.c): preemption between DMA
             * buffers, per-engine TDR entry points, PnP stop with hand-over of
             * the display (non-VGA), rotation without a mode change (we only
             * have identity).
             */
            caps->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
            caps->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
            caps->SchedulingCaps.PreemptionAware = 1;
            caps->SchedulingCaps.MultiEngineAware = 1;   /* Patch/Submit don't use the device handle */
            /*
             * Windows 8 preemption needs MMIO flips on the next vsync: dxgkrnl
             * then calls SetVidPnSourceAddress for every flip (vidpn.c) and
             * takes the address in our CRTC_VSYNC notification as done.
             */
            caps->FlipCaps.FlipOnVSyncMmIo = 1;
            /* any allocation dxgkrnl flips to is a 32-bit surface in VRAM we can scan out */
            caps->SupportDirectFlip = TRUE;
            caps->SupportNonVGA = TRUE;
            caps->SupportSmoothRotation = TRUE;
            caps->SupportPerEngineTDR = TRUE;
        }
        SVK_LOG("QueryAdapterInfo DRIVERCAPS (size %u, WDDM %s)\n", pArg->OutputDataSize, wddm12 ? "1.2" : "1.1");
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_QUERYSEGMENT: {
        DXGK_QUERYSEGMENTOUT *out = pArg->pOutputData;
        if (pArg->OutputDataSize < sizeof(*out))
            return STATUS_BUFFER_TOO_SMALL;
        return svk_query_segments(a, out);
    }
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        /* Nothing for a user-mode driver yet (milestone 2). */
        if (pArg->OutputDataSize < sizeof(ULONG))
            return STATUS_BUFFER_TOO_SMALL;
        *(ULONG *)pArg->pOutputData = a->Caps;
        return STATUS_SUCCESS;
    default:
        SVK_LOG("QueryAdapterInfo type %d not supported\n", (int)pArg->Type);
        return STATUS_NOT_SUPPORTED;
    }
}

/* ------------------------------------------------------------------ */
/* Child devices: one always-connected virtual monitor                 */
/* ------------------------------------------------------------------ */

static NTSTATUS APIENTRY SvkQueryChildRelations(const PVOID MiniportDeviceContext,
                                                PDXGK_CHILD_DESCRIPTOR ChildRelations,
                                                ULONG ChildRelationsSize)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    SVK_LOG("QueryChildRelations size %u\n", ChildRelationsSize);
    /* The array has NumberOfChildren + 1 entries, the last one zeroed. */
    if (ChildRelationsSize < 2 * sizeof(DXGK_CHILD_DESCRIPTOR))
        return STATUS_BUFFER_TOO_SMALL;
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_OTHER;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].AcpiUid = 0x100;   /* = _ADR of the output in vmvga's ACPI node (patch 0018) */
    ChildRelations[0].ChildUid = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkQueryChildStatus(const PVOID MiniportDeviceContext,
                                             PDXGK_CHILD_STATUS ChildStatus,
                                             BOOLEAN NonDestructiveOnly)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    SVK_LOG("QueryChildStatus uid %u type %d\n", ChildStatus->ChildUid, (int)ChildStatus->Type);
    switch (ChildStatus->Type) {
    case StatusConnection:
        ChildStatus->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    case StatusRotation:
        ChildStatus->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS APIENTRY SvkQueryDeviceDescriptor(const PVOID MiniportDeviceContext,
                                                  ULONG ChildUid,
                                                  PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(ChildUid);
    SVK_LOG("QueryDeviceDescriptor uid %u offset %u length %u\n", ChildUid,
            DeviceDescriptor->DescriptorOffset, DeviceDescriptor->DescriptorLength);
    /* No EDID yet: Windows falls back to the modes from RecommendMonitorModes. */
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

/* ------------------------------------------------------------------ */
/* Devices and contexts                                                */
/* ------------------------------------------------------------------ */


static NTSTATUS APIENTRY SvkCreateDevice(const HANDLE hAdapter, DXGKARG_CREATEDEVICE *pArg)
{
    SVK_DEVICE *d = ExAllocatePoolWithTag(NonPagedPool, sizeof(*d), SVK_POOL_TAG);
    if (d == NULL)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(d, sizeof(*d));
    d->Magic = SVK_DEVICE_MAGIC;
    d->Adapter = hAdapter;
    d->hDevice = pArg->hDevice;
    pArg->hDevice = d;
    /*
     * pInfo shares a union with Flags: only drivers that are not
     * MultiEngineAware fill it (WDDM 1.2 here is: the DMA buffer sizes come
     * from CreateContext's DXGK_CONTEXTINFO instead).
     */
    if (!g_svk_wddm12 && pArg->pInfo) {
        pArg->pInfo->DmaBufferSize = SVK_DMA_BUFFER_SIZE;
        pArg->pInfo->DmaBufferSegmentSet = 0;
        pArg->pInfo->DmaBufferPrivateDataSize = 0;
        pArg->pInfo->AllocationListSize = 256;
        pArg->pInfo->PatchLocationListSize = 4096;
    }
    SVK_LOG_FEW(40, "CreateDevice %p\n", d);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkDestroyDevice(const HANDLE hDevice)
{
    SVK_DEVICE *dev = hDevice;
    if (dev->DxContext && dev->DxContext->Device == dev) {
        /* the implicit context's DX context (see SvkRenderDx) */
        svk_dx_destroy_context(dev->Adapter, dev->DxContext);
        ExFreePoolWithTag(dev->DxContext, SVK_POOL_TAG);
        dev->DxContext = NULL;
    }
    ExFreePoolWithTag(hDevice, SVK_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkCreateContext(const HANDLE hDevice, DXGKARG_CREATECONTEXT *pArg)
{
    SVK_CONTEXT *c = ExAllocatePoolWithTag(NonPagedPool, sizeof(*c), SVK_POOL_TAG);
    if (c == NULL)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(c, sizeof(*c));
    SVK_LOG("CreateContext device %p node %u flags 0x%x gb %u\n", hDevice, pArg->NodeOrdinal,
            pArg->Flags.Value, ((SVK_DEVICE *)hDevice)->Adapter->GbReady);
    c->Magic = SVK_CONTEXT_MAGIC;
    c->Device = hDevice;
    c->NodeOrdinal = pArg->NodeOrdinal;
    c->Cid = SVGA3D_INVALID_ID;
    /* Contexts from the D3D runtime (not the system/GDI one) get a DX context. */
    if (!pArg->Flags.SystemContext && c->Device->Adapter->GbReady &&
        NT_SUCCESS(svk_dx_create_context(c->Device->Adapter, c)) && c->Device->DxContext == NULL)
        c->Device->DxContext = c;
    pArg->hContext = c;
    pArg->ContextInfo.DmaBufferSize = SVK_DMA_BUFFER_SIZE;
    pArg->ContextInfo.DmaBufferSegmentSet = 0;
    pArg->ContextInfo.DmaBufferPrivateDataSize = 0;
    pArg->ContextInfo.AllocationListSize = 256;
    pArg->ContextInfo.PatchLocationListSize = 4096;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkDestroyContext(const HANDLE hContext)
{
    SVK_CONTEXT *c = hContext;
    if (c->Device->DxContext == c)
        c->Device->DxContext = NULL;
    if (c->Cid != SVGA3D_INVALID_ID)
        svk_dx_destroy_context(c->Device->Adapter, c);
    ExFreePoolWithTag(hContext, SVK_POOL_TAG);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Things milestone 1 does not do                                      */
/* ------------------------------------------------------------------ */

static NTSTATUS APIENTRY SvkAcquireSwizzlingRange(const HANDLE hAdapter, DXGKARG_ACQUIRESWIZZLINGRANGE *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkReleaseSwizzlingRange(const HANDLE hAdapter, const DXGKARG_RELEASESWIZZLINGRANGE *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkSetPalette(const HANDLE hAdapter, const DXGKARG_SETPALETTE *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkSetPointerPosition(const HANDLE hAdapter, const DXGKARG_SETPOINTERPOSITION *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkSetPointerShape(const HANDLE hAdapter, const DXGKARG_SETPOINTERSHAPE *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkResetFromTimeout(const HANDLE hAdapter)
{
    SVK_ADAPTER *a = hAdapter;
    UNREFERENCED_PARAMETER(a);
    SVK_LOG("ResetFromTimeout\n");
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkRestartFromTimeout(const HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    SVK_LOG("RestartFromTimeout\n");
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkEscape(const HANDLE hAdapter, const DXGKARG_ESCAPE *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (pArg->pPrivateDriverData && pArg->PrivateDriverDataSize > sizeof(UINT) &&
        pArg->PrivateDriverDataSize <= 1024 &&
        *(const UINT *)pArg->pPrivateDriverData == SVK_ESCAPE_LOG) {
        char line[512];
        const char *t = (const char *)pArg->pPrivateDriverData + sizeof(UINT);
        UINT n = pArg->PrivateDriverDataSize - sizeof(UINT);
        if (n > sizeof(line) - 1)
            n = sizeof(line) - 1;
        RtlCopyMemory(line, t, n);
        line[n] = 0;
        SVK_LOG("umd%s", line);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkCollectDbgInfo(const HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkStopCapture(const HANDLE hAdapter, const DXGKARG_STOPCAPTURE *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SvkCreateOverlay(const HANDLE hAdapter, DXGKARG_CREATEOVERLAY *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkUpdateOverlay(const HANDLE hOverlay, const DXGKARG_UPDATEOVERLAY *pArg)
{
    UNREFERENCED_PARAMETER(hOverlay);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkFlipOverlay(const HANDLE hOverlay, const DXGKARG_FLIPOVERLAY *pArg)
{
    UNREFERENCED_PARAMETER(hOverlay);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkDestroyOverlay(const HANDLE hOverlay)
{
    UNREFERENCED_PARAMETER(hOverlay);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkSetDisplayPrivateDriverFormat(const HANDLE hDevice,
                                                          DXGKARG_SETDISPLAYPRIVATEDRIVERFORMAT *pArg)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY SvkQueryVidPnHWCapability(const HANDLE hAdapter,
                                                   DXGKARG_QUERYVIDPNHWCAPABILITY *pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    pArg->VidPnHWCaps.DriverRotation = 0;
    pArg->VidPnHWCaps.DriverScaling = 0;
    pArg->VidPnHWCaps.DriverCloning = 0;
    pArg->VidPnHWCaps.DriverColorConvert = 0;
    pArg->VidPnHWCaps.DriverLinkedAdapaterOutput = 0;
    pArg->VidPnHWCaps.DriverRemoteDisplay = 0;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* DriverEntry                                                         */
/* ------------------------------------------------------------------ */

DRIVER_INITIALIZE DriverEntry;

/* a DWORD value in the service key (0 if missing) */
static ULONG svk_reg_dword(PUNICODE_STRING RegistryPath, PCWSTR name)
{
    ULONG v = 0, def = 0;
    RTL_QUERY_REGISTRY_TABLE q[2];
    RtlZeroMemory(q, sizeof(q));
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = (PWSTR)name;
    q[0].EntryContext = &v;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD;
    q[0].DefaultData = &def;
    q[0].DefaultLength = sizeof(def);
    if (!NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, RegistryPath->Buffer, q, NULL, NULL)))
        return 0;
    return v;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA d;
    NTSTATUS st;

    {
        /* breadcrumb for systems without a working debug port: service key value */
        ULONG mark = 1;
        RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, RegistryPath->Buffer, L"SvkDriverEntry",
                              REG_DWORD, &mark, sizeof(mark));
    }
    SVK_LOG("DriverEntry at %lu ms since boot (built " __DATE__ " " __TIME__ ")\n",
            (ULONG)(KeQueryInterruptTime() / 10000));
    {
        RTL_OSVERSIONINFOW v;
        RtlZeroMemory(&v, sizeof(v));
        v.dwOSVersionInfoSize = sizeof(v);
        if (NT_SUCCESS(RtlGetVersion(&v)))
            g_svk_win8_or_later = v.dwMajorVersion > 6 || (v.dwMajorVersion == 6 && v.dwMinorVersion >= 2);
        SVK_LOG("Windows %u.%u build %u\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
    svk_log_backtrace("DriverEntry");

    RtlZeroMemory(&d, sizeof(d));
    /*
     * Windows 8 and later: the WDDM 1.2 interface. Its presents and DWM
     * redirection differ from what Windows 8+ does for a WDDM 1.1 driver
     * (see docs/own-driver.md). Windows 7 only knows WDDM 1.1. Registry
     * value SvkWddm11 = 1 in the service key keeps 1.1 on Windows 8+.
     */
    g_svk_wddm12 = g_svk_win8_or_later && !svk_reg_dword(RegistryPath, L"SvkWddm11");
#ifdef SVK_FORCE_WDDM11
    g_svk_wddm12 = FALSE;                       /* test builds (KMD_DEFS=-DSVK_FORCE_WDDM11) */
#endif
    d.Version = g_svk_wddm12 ? DXGKDDI_INTERFACE_VERSION_WIN8 : DXGKDDI_INTERFACE_VERSION_WIN7;
    SVK_LOG("DDI interface 0x%x (WDDM %s)\n", d.Version, g_svk_wddm12 ? "1.2" : "1.1");

    d.DxgkDdiAddDevice = SvkAddDevice;
    d.DxgkDdiStartDevice = SvkStartDevice;
    d.DxgkDdiStopDevice = SvkStopDevice;
    d.DxgkDdiRemoveDevice = SvkRemoveDevice;
    d.DxgkDdiDispatchIoRequest = SvkDispatchIoRequest;
    d.DxgkDdiInterruptRoutine = SvkInterruptRoutine;
    d.DxgkDdiDpcRoutine = SvkDpcRoutine;
    d.DxgkDdiQueryChildRelations = SvkQueryChildRelations;
    d.DxgkDdiQueryChildStatus = SvkQueryChildStatus;
    d.DxgkDdiQueryDeviceDescriptor = SvkQueryDeviceDescriptor;
    d.DxgkDdiSetPowerState = SvkSetPowerState;
    d.DxgkDdiNotifyAcpiEvent = SvkNotifyAcpiEvent;
    d.DxgkDdiResetDevice = SvkResetDevice;
    d.DxgkDdiUnload = SvkUnload;
    d.DxgkDdiQueryInterface = SvkQueryInterface;
    d.DxgkDdiControlEtwLogging = SvkControlEtwLogging;

    d.DxgkDdiQueryAdapterInfo = SvkQueryAdapterInfo;
    d.DxgkDdiCreateDevice = SvkCreateDevice;
    d.DxgkDdiCreateAllocation = SvkCreateAllocation;
    d.DxgkDdiDestroyAllocation = SvkDestroyAllocation;
    d.DxgkDdiDescribeAllocation = SvkDescribeAllocation;
    d.DxgkDdiGetStandardAllocationDriverData = SvkGetStandardAllocationDriverData;
    d.DxgkDdiAcquireSwizzlingRange = SvkAcquireSwizzlingRange;
    d.DxgkDdiReleaseSwizzlingRange = SvkReleaseSwizzlingRange;
    d.DxgkDdiPatch = SvkPatch;
    d.DxgkDdiSubmitCommand = SvkSubmitCommand;
    d.DxgkDdiPreemptCommand = SvkPreemptCommand;
    d.DxgkDdiBuildPagingBuffer = SvkBuildPagingBuffer;
    d.DxgkDdiSetPalette = SvkSetPalette;
    d.DxgkDdiSetPointerPosition = SvkSetPointerPosition;
    d.DxgkDdiSetPointerShape = SvkSetPointerShape;
    d.DxgkDdiResetFromTimeout = SvkResetFromTimeout;
    d.DxgkDdiRestartFromTimeout = SvkRestartFromTimeout;
    d.DxgkDdiEscape = SvkEscape;
    d.DxgkDdiCollectDbgInfo = SvkCollectDbgInfo;
    d.DxgkDdiQueryCurrentFence = SvkQueryCurrentFence;
    d.DxgkDdiIsSupportedVidPn = SvkIsSupportedVidPn;
    d.DxgkDdiRecommendFunctionalVidPn = SvkRecommendFunctionalVidPn;
    d.DxgkDdiEnumVidPnCofuncModality = SvkEnumVidPnCofuncModality;
    d.DxgkDdiSetVidPnSourceAddress = SvkSetVidPnSourceAddress;
    d.DxgkDdiSetVidPnSourceVisibility = SvkSetVidPnSourceVisibility;
    d.DxgkDdiCommitVidPn = SvkCommitVidPn;
    d.DxgkDdiUpdateActiveVidPnPresentPath = SvkUpdateActiveVidPnPresentPath;
    d.DxgkDdiRecommendMonitorModes = SvkRecommendMonitorModes;
    d.DxgkDdiRecommendVidPnTopology = SvkRecommendVidPnTopology;
    d.DxgkDdiGetScanLine = SvkGetScanLine;
    d.DxgkDdiStopCapture = SvkStopCapture;
    d.DxgkDdiControlInterrupt = SvkControlInterrupt;
    d.DxgkDdiCreateOverlay = SvkCreateOverlay;

    d.DxgkDdiDestroyDevice = SvkDestroyDevice;
    d.DxgkDdiOpenAllocation = SvkOpenAllocation;
    d.DxgkDdiCloseAllocation = SvkCloseAllocation;
    d.DxgkDdiRender = SvkRenderDx;
    d.DxgkDdiPresent = SvkPresent;

    d.DxgkDdiUpdateOverlay = SvkUpdateOverlay;
    d.DxgkDdiFlipOverlay = SvkFlipOverlay;
    d.DxgkDdiDestroyOverlay = SvkDestroyOverlay;

    d.DxgkDdiCreateContext = SvkCreateContext;
    d.DxgkDdiDestroyContext = SvkDestroyContext;

    /*
     * No DxgkDdiLinkDevice: it is optional (linked multi-GPU adapters), and
     * when present Windows 7 calls it right after AddDevice and treats any
     * failure as fatal (AddDevice -> RemoveDevice, adapter left on VGA).
     */
    d.DxgkDdiSetDisplayPrivateDriverFormat = SvkSetDisplayPrivateDriverFormat;

    /* Win7 entries: kernel-mode GDI render (SupportKernelModeCommandBuffer)
       and the CCD capability query. */
    d.DxgkDdiRenderKm = SvkRender;
    d.DxgkDdiQueryVidPnHWCapability = SvkQueryVidPnHWCapability;

    if (g_svk_wddm12) {
        d.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = SvkStopDeviceAndReleasePostDisplayOwnership;
        d.DxgkDdiSystemDisplayEnable = SvkSystemDisplayEnable;
        d.DxgkDdiSystemDisplayWrite = SvkSystemDisplayWrite;
        d.DxgkDdiQueryDependentEngineGroup = SvkQueryDependentEngineGroup;
        d.DxgkDdiQueryEngineStatus = SvkQueryEngineStatus;
        d.DxgkDdiResetEngine = SvkResetEngine;
        d.DxgkDdiGetChildContainerId = SvkGetChildContainerId;
    }

    st = DxgkInitialize(DriverObject, RegistryPath, &d);
    SVK_LOG("DxgkInitialize -> 0x%08x\n", st);
    RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, RegistryPath->Buffer, L"SvkDxgkInitialize",
                          REG_DWORD, &st, sizeof(st));
    return st;
}
