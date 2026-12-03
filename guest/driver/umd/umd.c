/*
 * svga-vgpu D3D10/11 user-mode display driver (UMD), svgaum.dll.
 *
 * Milestone 3 bring-up stage: the adapter entry points are real; every device
 * and DXGI entry point starts as a logging stub (slot number in the function
 * table), and the ones a triangle needs are implemented step by step.
 *
 * Written from Microsoft's public WDK documentation of the D3D10/11 user-mode
 * DDI (d3d10umddi.h, dxgiddi.h). SPDX-License-Identifier: MIT
 */
#include "svgaum.h"

/* ------------------------------------------------------------------ */
/* Logging: C:\svgadrv\logs\umd.log (append)                           */
/* ------------------------------------------------------------------ */

static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_log_lock;

static void log_open(void)
{
    InitializeCriticalSection(&g_log_lock);
    CreateDirectoryA("C:\\svgadrv", NULL);
    CreateDirectoryA("C:\\svgadrv\\logs", NULL);
    g_log = CreateFileA("C:\\svgadrv\\logs\\umd.log", FILE_APPEND_DATA,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
}

void svu_log(const char *fmt, ...)
{
    char buf[512];
    int n, m;
    va_list ap;
    DWORD w;

    if (g_log == INVALID_HANDLE_VALUE)
        return;
    n = wsprintfA(buf, "[%lu] ", GetCurrentProcessId());
    va_start(ap, fmt);
    m = wvsprintfA(buf + n, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&g_log_lock);
    WriteFile(g_log, buf, (DWORD)(n + m), &w, NULL);
    LeaveCriticalSection(&g_log_lock);
}

/* Log the caller chain as module+offset (match against public symbols). */
void svu_backtrace(const char *what)
{
    void *frames[62];
    USHORT n, i;
    n = RtlCaptureStackBackTrace(1, 62, frames, NULL);
    for (i = 0; i < n; i++) {
        HMODULE m = NULL;
        char name[MAX_PATH], *base;
        name[0] = '?';
        name[1] = 0;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &m)) {
            GetModuleFileNameA(m, name, sizeof(name));
        }
        base = name;
        for (char *p = name; *p; p++)
            if (*p == '\\')
                base = p + 1;
        svu_log("  %s #%u %s+0x%lx\n", what, i, base, (ULONG)((char *)frames[i] - (char *)m));
    }
}

/* ------------------------------------------------------------------ */
/* Generic stubs                                                       */
/* ------------------------------------------------------------------ */

/*
 * On x64 every function uses the same calling convention and the caller
 * cleans up, so one stub per slot can stand in for any signature. It logs
 * the table and slot (the first few times) and returns 0: S_OK for HRESULTs,
 * nothing for void functions. Size queries are always implemented for real.
 */
#define STUB_SLOTS 256

typedef struct {
    const char *table;
    LONG calls[STUB_SLOTS];
} STUB_TABLE;

static STUB_TABLE g_dev_stubs = { "dev", { 0 } };
static STUB_TABLE g_dxgi_stubs = { "dxgi", { 0 } };

static UINT_PTR stub_hit(STUB_TABLE *t, int slot)
{
    if (InterlockedIncrement(&t->calls[slot]) <= 3)
        svu_log("stub %s[%d]\n", t->table, slot);
    return 0;
}

#define S1(T, r, c) \
    static UINT_PTR APIENTRY T##_##r##_##c(void) { return stub_hit(&g_##T##_stubs, (r) * 16 + (c)); }
#define ROW(T, r) S1(T, r, 0) S1(T, r, 1) S1(T, r, 2) S1(T, r, 3) S1(T, r, 4) S1(T, r, 5) \
    S1(T, r, 6) S1(T, r, 7) S1(T, r, 8) S1(T, r, 9) S1(T, r, 10) S1(T, r, 11) S1(T, r, 12) \
    S1(T, r, 13) S1(T, r, 14) S1(T, r, 15)

ROW(dev, 0) ROW(dev, 1) ROW(dev, 2) ROW(dev, 3) ROW(dev, 4) ROW(dev, 5) ROW(dev, 6) ROW(dev, 7)
ROW(dev, 8) ROW(dev, 9) ROW(dev, 10) ROW(dev, 11) ROW(dev, 12) ROW(dev, 13) ROW(dev, 14) ROW(dev, 15)
ROW(dxgi, 0) ROW(dxgi, 1)

#define P1(T, r, c) (void *)T##_##r##_##c
#define PROW(T, r) P1(T, r, 0), P1(T, r, 1), P1(T, r, 2), P1(T, r, 3), P1(T, r, 4), P1(T, r, 5), \
    P1(T, r, 6), P1(T, r, 7), P1(T, r, 8), P1(T, r, 9), P1(T, r, 10), P1(T, r, 11), P1(T, r, 12), \
    P1(T, r, 13), P1(T, r, 14), P1(T, r, 15)

static void *const g_dev_stub_ptrs[STUB_SLOTS] = {
    PROW(dev, 0), PROW(dev, 1), PROW(dev, 2), PROW(dev, 3), PROW(dev, 4), PROW(dev, 5),
    PROW(dev, 6), PROW(dev, 7), PROW(dev, 8), PROW(dev, 9), PROW(dev, 10), PROW(dev, 11),
    PROW(dev, 12), PROW(dev, 13), PROW(dev, 14), PROW(dev, 15),
};
static void *const g_dxgi_stub_ptrs[32] = { PROW(dxgi, 0), PROW(dxgi, 1) };

static void fill_stubs(void *table, size_t bytes, void *const *stubs, size_t nstubs)
{
    void **slot = table;
    size_t i, n = bytes / sizeof(void *);
    for (i = 0; i < n && i < nstubs; i++)
        slot[i] = stubs[i];
}

/* ------------------------------------------------------------------ */
/* Device                                                              */
/* ------------------------------------------------------------------ */

/* All CalcPrivate*Size functions: one generous size for every object. */
static SIZE_T APIENTRY calc_private_size(void)
{
    return SVU_OBJECT_SIZE;
}

static void APIENTRY destroy_device(D3D10DDI_HDEVICE hDevice)
{
    svu_log("DestroyDevice %p\n", hDevice.pDrvPrivate);
    svu_device_fini(hDevice.pDrvPrivate);
}

static HRESULT APIENTRY create_device(D3D10DDI_HADAPTER hAdapter, D3D10DDIARG_CREATEDEVICE *pArg)
{
    SVU_DEVICE *dev = pArg->hDrvDevice.pDrvPrivate;
    D3D11DDI_DEVICEFUNCS t11, *f;
    UINT major = pArg->Interface >> 16, minor = pArg->Interface & 0xffff;
    void **slot;
    size_t i;

    svu_log("CreateDevice interface 0x%x version 0x%x flags 0x%x\n",
            pArg->Interface, pArg->Version, pArg->Flags);
    if (major != 11 && major != 10)
        return E_NOTIMPL;
    ZeroMemory(dev, sizeof(*dev));
    dev->Adapter = hAdapter.pDrvPrivate;
    dev->hRTDevice = pArg->hRTDevice;
    dev->hRTCoreLayer = pArg->hRTCoreLayer;
    dev->KT = pArg->pKTCallbacks;
    /* the D3D10 core-layer callbacks are a prefix of the D3D11 ones (we use pfnSetErrorCb) */
    dev->UM = pArg->p11UMCallbacks;
    dev->DXGI = pArg->DXGIBaseDDI.pDXGIBaseCallbacks;

    /* D3D10.x devices get the D3D11 entry points through a converted table (d3d10.c) */
    f = major == 11 ? pArg->p11DeviceFuncs : &t11;
    fill_stubs(f, sizeof(*f), g_dev_stub_ptrs, STUB_SLOTS);
    /* every CalcPrivate*Size slot returns our object size */
    slot = (void **)f;
    for (i = 0; i < sizeof(*f) / sizeof(void *); i++) {
        if (svu_is_size_slot(i))
            slot[i] = (void *)calc_private_size;
    }
    f->pfnDestroyDevice = destroy_device;
    svu_device_funcs(dev, f);
    if (major == 10) {
        /* D3D10.0 interfaces (minor 1, 3, 6, 9); the rest of major 10 is D3D10.1 */
        if (minor == D3D10_0_DDI_MINOR_VERSION || minor == D3D10_0_x_DDI_MINOR_VERSION ||
            minor == D3D10_0_x_vista_DDI_MINOR_VERSION || minor == D3D10_0_7_DDI_MINOR_VERSION)
            svu_d3d10_0_funcs(&t11, pArg->pDeviceFuncs);
        else
            svu_d3d10_1_funcs(&t11, pArg->p10_1DeviceFuncs);
    }
    if (FAILED(svu_device_init(dev)))
        return E_FAIL;

    fill_stubs(pArg->DXGIBaseDDI.pDXGIDDIBaseFunctions2, sizeof(DXGI1_1_DDI_BASE_FUNCTIONS),
               g_dxgi_stub_ptrs, 32);
    svu_dxgi_funcs(dev, pArg->DXGIBaseDDI.pDXGIDDIBaseFunctions2);
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Adapter                                                             */
/* ------------------------------------------------------------------ */

static SIZE_T APIENTRY calc_private_device_size(D3D10DDI_HADAPTER hAdapter,
                                                const D3D10DDIARG_CALCPRIVATEDEVICESIZE *pArg)
{
    (void)hAdapter;
    svu_log("CalcPrivateDeviceSize interface 0x%x version 0x%x\n", pArg->Interface, pArg->Version);
    return sizeof(SVU_DEVICE);
}

static HRESULT APIENTRY close_adapter(D3D10DDI_HADAPTER hAdapter)
{
    svu_log("CloseAdapter\n");
    svu_backtrace("CloseAdapter");
    HeapFree(GetProcessHeap(), 0, hAdapter.pDrvPrivate);
    return S_OK;
}

static HRESULT APIENTRY get_supported_versions(D3D10DDI_HADAPTER hAdapter, UINT32 *puEntries,
                                               UINT64 *pVersions)
{
    /* Windows 7's runtimes ask for the "_7" interface versions. */
    static const UINT64 v[] = {
        D3D10_0_DDI_SUPPORTED, D3D10_0_7_DDI_SUPPORTED,
        D3D10_1_DDI_SUPPORTED, D3D10_1_7_DDI_SUPPORTED,
        D3D11_0_DDI_SUPPORTED, D3D11_0_7_DDI_SUPPORTED,
        /*
         * Windows 8+ runtimes: DXGI's CheckInterfaceSupport(ID3D10Device[1])
         * looks for these; without them Windows 11's DWM decides the adapter
         * is feature level 9 only and asks for D3D9 levels (DXGI_ERROR_UNSUPPORTED).
         * D3D10.x devices reuse the D3D11 code (d3d10.c).
         */
        D3D10_0_x_DDI_SUPPORTED, D3D10_1_x_DDI_SUPPORTED,
    };
    UINT32 i;
    (void)hAdapter;
    if (pVersions == NULL) {
        *puEntries = ARRAYSIZE(v);
        return S_OK;
    }
    for (i = 0; i < *puEntries && i < ARRAYSIZE(v); i++)
        pVersions[i] = v[i];
    *puEntries = i;
    svu_log("GetSupportedVersions -> %u\n", i);
    return S_OK;
}

static HRESULT APIENTRY get_caps(D3D10DDI_HADAPTER hAdapter, const D3D10_2DDIARG_GETCAPS *pArg)
{
    (void)hAdapter;
    svu_log("GetCaps type %d size %u\n", (int)pArg->Type, pArg->DataSize);
    if (pArg->pData && pArg->DataSize)
        ZeroMemory(pArg->pData, pArg->DataSize);
    switch ((int)pArg->Type) {
    case D3D11DDICAPS_THREADING:     /* no free threading, no driver command lists */
        return S_OK;
    case D3D11DDICAPS_SHADER:
        /*
         * The runtime refuses feature level 11_0 without this bit
         * (DXGI_ERROR_DRIVER_INTERNAL_ERROR from device creation): FL 11
         * hardware also runs compute shaders on SM 4.x. No doubles yet.
         */
        ((D3D11DDI_SHADER_CAPS *)pArg->pData)->Caps =
            D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X;
        return S_OK;
    case D3D11DDICAPS_3DPIPELINESUPPORT:
        ((D3D11DDI_3DPIPELINESUPPORT_CAPS *)pArg->pData)->Caps =
            D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |
            D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
            D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
        return S_OK;
    default:
        return S_OK;
    }
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pArg)
{
    SVU_ADAPTER *a;

    svu_log("OpenAdapter10_2 interface 0x%x version 0x%x\n", pArg->Interface, pArg->Version);
    a = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*a));
    if (a == NULL)
        return E_OUTOFMEMORY;
    a->hRTAdapter = pArg->hRTAdapter;
    a->Callbacks = pArg->pAdapterCallbacks;
    pArg->hAdapter.pDrvPrivate = a;
    pArg->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = calc_private_device_size;
    pArg->pAdapterFuncs_2->pfnCreateDevice = create_device;
    pArg->pAdapterFuncs_2->pfnCloseAdapter = close_adapter;
    pArg->pAdapterFuncs_2->pfnGetSupportedVersions = get_supported_versions;
    pArg->pAdapterFuncs_2->pfnGetCaps = get_caps;
    return S_OK;
}

/* Not supported (yet): logged so we can see which runtime asks. */
__declspec(dllexport) HRESULT APIENTRY OpenAdapter10(D3D10DDIARG_OPENADAPTER *pArg)
{
    svu_log("OpenAdapter10 interface 0x%x version 0x%x\n", pArg->Interface, pArg->Version);
    return E_NOTIMPL;
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter(void *pArg)
{
    (void)pArg;
    svu_log("OpenAdapter (D3D9) - not supported\n");
    return E_NOTIMPL;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        char exe[MAX_PATH];
        log_open();
        exe[0] = 0;
        GetModuleFileNameA(NULL, exe, sizeof(exe));
        svu_log("svgaum.dll loaded by %s\n", exe);
    }
    return TRUE;
}
