/*
 * Display modes and VidPN handling: one video present source (0) driving one
 * always-connected target (0), 32 bpp, no scaling or rotation.
 *
 * Written from Microsoft's public WDDM VidPN documentation.
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"

static const SVK_MODE k_modes[] = {
    { 640, 480 },   { 800, 600 },   { 1024, 768 },  { 1152, 864 },
    { 1280, 720 },  { 1280, 768 },  { 1280, 800 },  { 1280, 960 },
    { 1280, 1024 }, { 1360, 768 },  { 1366, 768 },  { 1400, 1050 },
    { 1440, 900 },  { 1600, 900 },  { 1600, 1200 }, { 1680, 1050 },
    { 1920, 1080 }, { 1920, 1200 }, { 2560, 1440 }, { 2560, 1600 },
    { 3840, 2160 },
};

#define SVK_PREFERRED_W 1024
#define SVK_PREFERRED_H 768

static ULONG mode_pitch(ULONG width)
{
    return width * 4;
}

void svk_build_mode_list(SVK_ADAPTER *a)
{
    ULONG i;
    a->NumModes = 0;
    for (i = 0; i < ARRAYSIZE(k_modes) && a->NumModes < SVK_MAX_MODES; i++) {
        const SVK_MODE *m = &k_modes[i];
        if (a->MaxWidth && m->Width > a->MaxWidth)
            continue;
        if (a->MaxHeight && m->Height > a->MaxHeight)
            continue;
        /* Leave room for at least a primary and a shadow copy in VRAM. */
        if ((ULONGLONG)mode_pitch(m->Width) * m->Height * 2 > a->VramSize)
            continue;
        a->Modes[a->NumModes++] = *m;
    }
}

static BOOLEAN have_mode(SVK_ADAPTER *a, ULONG w, ULONG h)
{
    ULONG i;
    for (i = 0; i < a->NumModes; i++)
        if (a->Modes[i].Width == w && a->Modes[i].Height == h)
            return TRUE;
    return FALSE;
}

static void fill_signal_info(D3DKMDT_VIDEO_SIGNAL_INFO *s, ULONG w, ULONG h)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->TotalSize.cx = w;
    s->TotalSize.cy = h;
    s->ActiveSize.cx = w;
    s->ActiveSize.cy = h;
    s->VSyncFreq.Numerator = 60;
    s->VSyncFreq.Denominator = 1;
    s->HSyncFreq.Numerator = 60 * h;
    s->HSyncFreq.Denominator = 1;
    s->PixelRate = (SIZE_T)w * h * 60;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

/* ------------------------------------------------------------------ */
/* Mode sets                                                           */
/* ------------------------------------------------------------------ */

static NTSTATUS add_source_modes(SVK_ADAPTER *a, D3DKMDT_HVIDPNSOURCEMODESET hSet,
                                 const DXGK_VIDPNSOURCEMODESET_INTERFACE *si,
                                 ULONG onlyW, ULONG onlyH)
{
    ULONG i;
    NTSTATUS st;
    for (i = 0; i < a->NumModes; i++) {
        D3DKMDT_VIDPN_SOURCE_MODE *m;
        ULONG w = a->Modes[i].Width, h = a->Modes[i].Height;
        if (onlyW && (w != onlyW || h != onlyH))
            continue;
        st = si->pfnCreateNewModeInfo(hSet, &m);
        if (!NT_SUCCESS(st))
            return st;
        m->Type = D3DKMDT_RMT_GRAPHICS;
        m->Format.Graphics.PrimSurfSize.cx = w;
        m->Format.Graphics.PrimSurfSize.cy = h;
        m->Format.Graphics.VisibleRegionSize.cx = w;
        m->Format.Graphics.VisibleRegionSize.cy = h;
        m->Format.Graphics.Stride = mode_pitch(w);
        m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        m->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
        m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        st = si->pfnAddMode(hSet, m);
        if (!NT_SUCCESS(st)) {
            si->pfnReleaseModeInfo(hSet, m);
            if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                return st;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS add_target_modes(SVK_ADAPTER *a, D3DKMDT_HVIDPNTARGETMODESET hSet,
                                 const DXGK_VIDPNTARGETMODESET_INTERFACE *ti,
                                 ULONG onlyW, ULONG onlyH)
{
    ULONG i;
    NTSTATUS st;
    for (i = 0; i < a->NumModes; i++) {
        D3DKMDT_VIDPN_TARGET_MODE *m;
        ULONG w = a->Modes[i].Width, h = a->Modes[i].Height;
        if (onlyW && (w != onlyW || h != onlyH))
            continue;
        st = ti->pfnCreateNewModeInfo(hSet, &m);
        if (!NT_SUCCESS(st))
            return st;
        fill_signal_info(&m->VideoSignalInfo, w, h);
        m->Preference = (w == SVK_PREFERRED_W && h == SVK_PREFERRED_H)
                            ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        st = ti->pfnAddMode(hSet, m);
        if (!NT_SUCCESS(st)) {
            ti->pfnReleaseModeInfo(hSet, m);
            if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                return st;
        }
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* DDIs                                                                */
/* ------------------------------------------------------------------ */

NTSTATUS APIENTRY SvkIsSupportedVidPn(const HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    const DXGK_VIDPN_INTERFACE *vi;
    D3DKMDT_HVIDPNTOPOLOGY hTop;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    NTSTATUS st;
    BOOLEAN ok = TRUE;

    pArg->IsVidPnSupported = FALSE;
    if (pArg->hDesiredVidPn == 0) {
        pArg->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    st = a->Dxgk.DxgkCbQueryVidPnInterface(pArg->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (!NT_SUCCESS(st))
        return st;
    st = vi->pfnGetTopology(pArg->hDesiredVidPn, &hTop, &ti);
    if (!NT_SUCCESS(st))
        return st;

    st = ti->pfnAcquireFirstPathInfo(hTop, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        if (path->VidPnSourceId != 0 || path->VidPnTargetId != 0)
            ok = FALSE;
        st = ti->pfnAcquireNextPathInfo(hTop, path, &next);
        ti->pfnReleasePathInfo(hTop, path);
        path = (st == STATUS_SUCCESS) ? next : NULL;
    }
    if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET &&
        st != STATUS_GRAPHICS_DATASET_IS_EMPTY)
        return st;

    if (ok) {
        /* A pinned source mode must be one of ours. */
        D3DKMDT_HVIDPNSOURCEMODESET hSrc;
        const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
        const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
        if (NT_SUCCESS(vi->pfnAcquireSourceModeSet(pArg->hDesiredVidPn, 0, &hSrc, &si))) {
            if (NT_SUCCESS(si->pfnAcquirePinnedModeInfo(hSrc, &pinned)) && pinned) {
                if (pinned->Type != D3DKMDT_RMT_GRAPHICS ||
                    !have_mode(a, pinned->Format.Graphics.PrimSurfSize.cx,
                               pinned->Format.Graphics.PrimSurfSize.cy))
                    ok = FALSE;
                si->pfnReleaseModeInfo(hSrc, pinned);
            }
            vi->pfnReleaseSourceModeSet(pArg->hDesiredVidPn, hSrc);
        }
    }
    pArg->IsVidPnSupported = ok;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkRecommendFunctionalVidPn(const HANDLE hAdapter,
                                              const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

NTSTATUS APIENTRY SvkRecommendVidPnTopology(const HANDLE hAdapter,
                                            const DXGKARG_RECOMMENDVIDPNTOPOLOGY *const pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY;
}

NTSTATUS APIENTRY SvkEnumVidPnCofuncModality(const HANDLE hAdapter,
                                             const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pArg)
{
    SVK_ADAPTER *a = hAdapter;
    D3DKMDT_HVIDPN hVidPn = pArg->hConstrainingVidPn;
    const DXGK_VIDPN_INTERFACE *vi;
    D3DKMDT_HVIDPNTOPOLOGY hTop;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    NTSTATUS st;

    st = a->Dxgk.DxgkCbQueryVidPnInterface(hVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (!NT_SUCCESS(st))
        return st;
    st = vi->pfnGetTopology(hVidPn, &hTop, &ti);
    if (!NT_SUCCESS(st))
        return st;

    st = ti->pfnAcquireFirstPathInfo(hTop, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        D3DDDI_VIDEO_PRESENT_SOURCE_ID src = path->VidPnSourceId;
        D3DDDI_VIDEO_PRESENT_TARGET_ID tgt = path->VidPnTargetId;
        D3DKMDT_HVIDPNSOURCEMODESET hSrc;
        const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
        D3DKMDT_HVIDPNTARGETMODESET hTgt;
        const DXGK_VIDPNTARGETMODESET_INTERFACE *tmi;
        const D3DKMDT_VIDPN_SOURCE_MODE *srcPinned = NULL;
        const D3DKMDT_VIDPN_TARGET_MODE *tgtPinned = NULL;
        ULONG srcW = 0, srcH = 0, tgtW = 0, tgtH = 0;
        D3DKMDT_VIDPN_PRESENT_PATH upd;

        /* What is pinned already? */
        if (NT_SUCCESS(vi->pfnAcquireSourceModeSet(hVidPn, src, &hSrc, &si))) {
            if (NT_SUCCESS(si->pfnAcquirePinnedModeInfo(hSrc, &srcPinned)) && srcPinned) {
                srcW = srcPinned->Format.Graphics.PrimSurfSize.cx;
                srcH = srcPinned->Format.Graphics.PrimSurfSize.cy;
                si->pfnReleaseModeInfo(hSrc, srcPinned);
            }
            vi->pfnReleaseSourceModeSet(hVidPn, hSrc);
        }
        if (NT_SUCCESS(vi->pfnAcquireTargetModeSet(hVidPn, tgt, &hTgt, &tmi))) {
            if (NT_SUCCESS(tmi->pfnAcquirePinnedModeInfo(hTgt, &tgtPinned)) && tgtPinned) {
                tgtW = tgtPinned->VideoSignalInfo.ActiveSize.cx;
                tgtH = tgtPinned->VideoSignalInfo.ActiveSize.cy;
                tmi->pfnReleaseModeInfo(hTgt, tgtPinned);
            }
            vi->pfnReleaseTargetModeSet(hVidPn, hTgt);
        }

        /* Source: unless it is the pivot or pinned, offer what fits the target. */
        if (!(pArg->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE && pArg->EnumPivot.VidPnSourceId == src) &&
            srcW == 0) {
            st = vi->pfnCreateNewSourceModeSet(hVidPn, src, &hSrc, &si);
            if (NT_SUCCESS(st)) {
                st = add_source_modes(a, hSrc, si, tgtW, tgtH);
                if (NT_SUCCESS(st))
                    st = vi->pfnAssignSourceModeSet(hVidPn, src, hSrc);
                else
                    vi->pfnReleaseSourceModeSet(hVidPn, hSrc);
            }
            if (!NT_SUCCESS(st))
                SVK_LOG("cofunc: source mode set 0x%x\n", st);
        }

        /* Target: same, constrained by the pinned source mode (no scaling). */
        if (!(pArg->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET && pArg->EnumPivot.VidPnTargetId == tgt) &&
            tgtW == 0) {
            st = vi->pfnCreateNewTargetModeSet(hVidPn, tgt, &hTgt, &tmi);
            if (NT_SUCCESS(st)) {
                st = add_target_modes(a, hTgt, tmi, srcW, srcH);
                if (NT_SUCCESS(st))
                    st = vi->pfnAssignTargetModeSet(hVidPn, tgt, hTgt);
                else
                    vi->pfnReleaseTargetModeSet(hVidPn, hTgt);
            }
            if (!NT_SUCCESS(st))
                SVK_LOG("cofunc: target mode set 0x%x\n", st);
        }

        /* Path: identity scaling and rotation only. */
        upd = *path;
        if (upd.ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED &&
            pArg->EnumPivotType != D3DKMDT_EPT_SCALING) {
            RtlZeroMemory(&upd.ContentTransformation.ScalingSupport,
                          sizeof(upd.ContentTransformation.ScalingSupport));
            upd.ContentTransformation.ScalingSupport.Identity = 1;
        }
        if (upd.ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED &&
            pArg->EnumPivotType != D3DKMDT_EPT_ROTATION) {
            RtlZeroMemory(&upd.ContentTransformation.RotationSupport,
                          sizeof(upd.ContentTransformation.RotationSupport));
            upd.ContentTransformation.RotationSupport.Identity = 1;
        }
        ti->pfnUpdatePathSupportInfo(hTop, &upd);

        st = ti->pfnAcquireNextPathInfo(hTop, path, &next);
        ti->pfnReleasePathInfo(hTop, path);
        path = (st == STATUS_SUCCESS) ? next : NULL;
    }
    if (st == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || st == STATUS_GRAPHICS_DATASET_IS_EMPTY)
        st = STATUS_SUCCESS;
    return st;
}

NTSTATUS APIENTRY SvkCommitVidPn(const HANDLE hAdapter, const DXGKARG_COMMITVIDPN *const pArg)
{
    SVK_ADAPTER *a = hAdapter;
    const DXGK_VIDPN_INTERFACE *vi;
    D3DKMDT_HVIDPNTOPOLOGY hTop;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    D3DKMDT_HVIDPNSOURCEMODESET hSrc;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    SIZE_T numPaths = 0;
    NTSTATUS st;

    if (pArg->AffectedVidPnSourceId != 0 && pArg->AffectedVidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_SUCCESS;
    st = a->Dxgk.DxgkCbQueryVidPnInterface(pArg->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (!NT_SUCCESS(st))
        return st;
    st = vi->pfnGetTopology(pArg->hFunctionalVidPn, &hTop, &ti);
    if (!NT_SUCCESS(st))
        return st;
    st = ti->pfnGetNumPathsFromSource(hTop, 0, &numPaths);
    if (!NT_SUCCESS(st) || numPaths == 0) {
        SVK_LOG("CommitVidPn: source 0 has no path (display off)\n");
        a->PrimaryValid = FALSE;
        return STATUS_SUCCESS;
    }

    st = vi->pfnAcquireSourceModeSet(pArg->hFunctionalVidPn, 0, &hSrc, &si);
    if (!NT_SUCCESS(st))
        return st;
    st = si->pfnAcquirePinnedModeInfo(hSrc, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        a->CurWidth = pinned->Format.Graphics.PrimSurfSize.cx;
        a->CurHeight = pinned->Format.Graphics.PrimSurfSize.cy;
        a->CurPitch = pinned->Format.Graphics.Stride;
        si->pfnReleaseModeInfo(hSrc, pinned);
        SVK_LOG("CommitVidPn: %ux%u pitch %u (primary alloc %p)\n",
                a->CurWidth, a->CurHeight, a->CurPitch, pArg->hPrimaryAllocation);
    }
    vi->pfnReleaseSourceModeSet(pArg->hFunctionalVidPn, hSrc);
    /* The scan-out itself changes in SetVidPnSourceAddress (ModeChange). */
    a->PrimaryValid = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkSetVidPnSourceAddress(const HANDLE hAdapter,
                                           const DXGKARG_SETVIDPNSOURCEADDRESS *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    SVK_ALLOCATION *alloc = pArg->hAllocation;
    ULONG w = a->CurWidth, h = a->CurHeight, pitch = a->CurPitch;
    ULONGLONG addr = (ULONGLONG)pArg->PrimaryAddress.QuadPart;
    NTSTATUS st;

    if (pArg->VidPnSourceId != 0)
        return STATUS_INVALID_PARAMETER;
    if (pArg->PrimarySegment != SVK_SEGMENT_VRAM) {
        SVK_LOG("SetVidPnSourceAddress: segment %u not VRAM\n", pArg->PrimarySegment);
        return STATUS_INVALID_PARAMETER;
    }
    if (alloc && alloc->Info.Magic == SVK_ALLOC_MAGIC) {
        w = alloc->Info.Width;
        h = alloc->Info.Height;
        pitch = alloc->Info.Pitch;
        alloc->SegmentId = pArg->PrimarySegment;
        alloc->SegmentAddress = pArg->PrimaryAddress;
    }
    if (w == 0 || h == 0)
        return STATUS_INVALID_PARAMETER;
    /*
     * WDDM 1.2 MMIO flip (FlipOnVSyncMmIo): dxgkrnl calls this when a flip's
     * DMA buffer has run, so the buffer's VRAM already holds the picture (the
     * UMD reads flipped buffers back). Same mode: no new screen object, just
     * show that address from the next vsync tick on; the tick's CRTC_VSYNC
     * notification carries it (PrimaryAddress), which completes the flip.
     */
    if (g_svk_wddm12 && !pArg->Flags.ModeChange && (pArg->Flags.FlipOnNextVSync || pArg->Flags.FlipImmediate) &&
        a->ScreenDefined && w == a->CurWidth && h == a->CurHeight &&
        addr >= (ULONGLONG)a->VramPhys.QuadPart &&
        addr + (ULONGLONG)pitch * h <= (ULONGLONG)a->VramPhys.QuadPart + a->VramSize) {
        SVK_LOG_FEW(10, "SetVidPnSourceAddress flip: 0x%llx pitch %u flags 0x%x alloc type %u\n", addr, pitch,
                    pArg->Flags.Value, alloc && alloc->Info.Magic == SVK_ALLOC_MAGIC ? alloc->Info.Type : 99);
        svk_flip_queue(a, addr, pitch, a->LastCompletedFence);
        InterlockedDecrement(&a->StFlips);
        InterlockedIncrement(&a->StMmioFlips);
        a->PrimaryAddress = addr;
        a->PrimaryValid = TRUE;
        return STATUS_SUCCESS;
    }
    if (addr < (ULONGLONG)a->VramPhys.QuadPart ||
        addr + (ULONGLONG)pitch * h > (ULONGLONG)a->VramPhys.QuadPart + a->VramSize) {
        SVK_LOG("SetVidPnSourceAddress: 0x%llx outside VRAM\n", addr);
        return STATUS_INVALID_PARAMETER;
    }
    SVK_LOG("SetVidPnSourceAddress at %lu ms: 0x%llx %ux%u pitch %u flags 0x%x alloc %p type %u\n",
            (ULONG)(KeQueryInterruptTime() / 10000), addr, w, h, pitch, pArg->Flags.Value, alloc,
            alloc && alloc->Info.Magic == SVK_ALLOC_MAGIC ? alloc->Info.Type : 99);
    st = svk_set_scanout(a, w, h, pitch, addr - (ULONGLONG)a->VramPhys.QuadPart);
    if (NT_SUCCESS(st)) {
        a->PrimaryAddress = addr;
        a->PrimaryValid = TRUE;
        /*
         * A flipped D3D surface (Windows 11's DWM) changes without any present
         * blt reaching us, and vmvga shows VRAM only on an explicit blit: the
         * vsync tick refreshes the screen object while this is the case.
         */
        a->ScanoutIsD3D = alloc && alloc->Info.Magic == SVK_ALLOC_MAGIC && alloc->Info.Type == SVK_ALLOC_GENERIC;
    }
    return st;
}

NTSTATUS APIENTRY SvkSetVidPnSourceVisibility(const HANDLE hAdapter,
                                              const DXGKARG_SETVIDPNSOURCEVISIBILITY *pArg)
{
    SVK_ADAPTER *a = hAdapter;
    if (pArg->VidPnSourceId != 0 && pArg->VidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_SUCCESS;
    a->SourceVisible = pArg->Visible;
    svk_screen_blank(a, !pArg->Visible);
    if (!pArg->Visible) {
        static LONG n;
        if (InterlockedIncrement(&n) <= 6)
            svk_log_backtrace("SetVisibility(FALSE)");
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkUpdateActiveVidPnPresentPath(const HANDLE hAdapter,
                                                  const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArg);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY SvkRecommendMonitorModes(const HANDLE hAdapter,
                                           const DXGKARG_RECOMMENDMONITORMODES *const pArg)
{
    SVK_ADAPTER *a = hAdapter;
    const DXGK_MONITORSOURCEMODESET_INTERFACE *mi = pArg->pMonitorSourceModeSetInterface;
    ULONG i;
    NTSTATUS st;

    for (i = 0; i < a->NumModes; i++) {
        D3DKMDT_MONITOR_SOURCE_MODE *m;
        ULONG w = a->Modes[i].Width, h = a->Modes[i].Height;
        st = mi->pfnCreateNewModeInfo(pArg->hMonitorSourceModeSet, &m);
        if (!NT_SUCCESS(st))
            return st;
        fill_signal_info(&m->VideoSignalInfo, w, h);
        m->ColorBasis = D3DKMDT_CB_SRGB;
        m->ColorCoeffDynamicRanges.FirstChannel = 8;
        m->ColorCoeffDynamicRanges.SecondChannel = 8;
        m->ColorCoeffDynamicRanges.ThirdChannel = 8;
        m->ColorCoeffDynamicRanges.FourthChannel = 0;
        m->Origin = D3DKMDT_MCO_DRIVER;
        m->Preference = (w == SVK_PREFERRED_W && h == SVK_PREFERRED_H)
                            ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        st = mi->pfnAddMode(pArg->hMonitorSourceModeSet, m);
        if (!NT_SUCCESS(st)) {
            mi->pfnReleaseModeInfo(pArg->hMonitorSourceModeSet, m);
            if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                SVK_LOG("RecommendMonitorModes: add %ux%u 0x%x\n", w, h, st);
        }
    }
    return STATUS_SUCCESS;
}
