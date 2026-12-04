/* Swap chain creation, step by step (diagnosis of DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
 * in session 0): factory, adapter, outputs, display devices, D3D11CreateDevice on that
 * adapter, then IDXGIFactory::CreateSwapChain for a window with the blt and flip models.
 * 30 attempts a second apart; details for the first and for failures. */
#include "common.h"

typedef struct { UINT W, H, RateN, RateD, Fmt, Scan, Scale, SCount, SQual, Usage, Count; HWND Wnd; BOOL Windowed; UINT Swap, Flags; } SCD;
typedef struct { WCHAR Desc[128]; UINT Ven, Dev, Sub, Rev; SIZE_T Ded, DedSys, Shared; DWORD luid[2]; UINT Flags; } ADESC1;
typedef struct { WCHAR Name[32]; INT l, t, r, b; BOOL Attached; UINT Rot; HMONITOR Mon; } ODESC;
typedef struct { DWORD cb; WCHAR Name[32]; WCHAR String[128]; DWORD State; WCHAR Id[128]; WCHAR Key[128]; } DISPDEV;

__declspec(dllimport) HRESULT WINAPI D3D11CreateDevice(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, void **, UINT *, void **);

static const GUID IID_Factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};

static void narrow(char *o, const WCHAR *w, int n)
{
	int i;
	for (i = 0; i < n - 1 && w[i]; i++)
		o[i] = (char)w[i];
	o[i] = 0;
}

static int verbose;
#define V(...) do { if (verbose) printf(__VA_ARGS__); } while (0)

static int attempt(int k, HWND w)
{
	typedef HRESULT(WINAPI * CF)(const GUID *, void **);
	typedef BOOL(WINAPI * EDD)(const WCHAR *, DWORD, DISPDEV *, DWORD);
	static const UINT levels[] = {0xb000, 0xa100, 0xa000};
	CF cf = (CF)GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1");
	EDD edd = (EDD)GetProcAddress(LoadLibraryW(L"user32.dll"), "EnumDisplayDevicesW");
	void *f = 0, *ad = 0, *out = 0, *dev = 0, *ctx = 0, *sc = 0;
	char s[160];
	HRESULT hr;
	UINT fl = 0, i, ok = 0;

	V("-- attempt %d at %u ms\n", k, GetTickCount());
	for (i = 0; edd && i < 4; i++) {
		DISPDEV dd;
		dd.cb = sizeof(dd);
		if (!edd(0, i, &dd, 0))
			break;
		narrow(s, dd.Name, 32);
		V("display device %u: %s state 0x%x\n", i, s, dd.State);
	}
	hr = cf(&IID_Factory1, &f);
	V("CreateDXGIFactory1 hr=0x%x\n", (UINT)hr);
	if (hr)
		return 0;
	for (i = 0; i < 4; i++) {
		void *a = 0;
		ADESC1 d;
		if (VT(f, 12, HRESULT(STDM *)(void *, UINT, void **))(f, i, &a))
			break;
		VT(a, 10, HRESULT(STDM *)(void *, ADESC1 *))(a, &d);
		narrow(s, d.Desc, 128);
		V("adapter %u: %s ven %04x flags 0x%x luid %x:%x\n", i, s, d.Ven, d.Flags, d.luid[1], d.luid[0]);
		if (i == 0)
			ad = a;
	}
	if (!ad)
		return 0;
	for (i = 0; i < 4; i++) {
		void *o = 0;
		ODESC od;
		hr = VT(ad, 7, HRESULT(STDM *)(void *, UINT, void **))(ad, i, &o);
		if (hr) {
			V("EnumOutputs(%u) hr=0x%x\n", i, (UINT)hr);
			break;
		}
		VT(o, 7, HRESULT(STDM *)(void *, ODESC *))(o, &od);
		narrow(s, od.Name, 32);
		V("output %u: %s %d,%d-%d,%d attached %u\n", i, s, od.l, od.t, od.r, od.b, od.Attached);
		if (!out)
			out = o;
	}
	hr = D3D11CreateDevice(ad, 0 /* UNKNOWN: explicit adapter */, 0, 0, levels, 3, 7, &dev, &fl, &ctx);
	V("D3D11CreateDevice(adapter 0) hr=0x%x fl %x\n", (UINT)hr, fl);
	if (hr)
		return 0;
	for (i = 0; i < 3; i++) {
		static const UINT effect[] = {0 /* DISCARD */, 3 /* FLIP_SEQUENTIAL */, 4 /* FLIP_DISCARD */};
		static const UINT fmt[] = {28, 87, 87};
		SCD d = {0};
		d.W = 640;
		d.H = 480;
		d.Fmt = fmt[i];
		d.SCount = 1;
		d.Usage = 0x20;
		d.Count = i ? 2 : 1;
		d.Wnd = w;
		d.Windowed = 1;
		d.Swap = effect[i];
		sc = 0;
		hr = VT(f, 10, HRESULT(STDM *)(void *, void *, SCD *, void **))(f, dev, &d, &sc);
		V("CreateSwapChain(effect %u fmt %u) hr=0x%x\n", effect[i], fmt[i], (UINT)hr);
		if (!hr) {
			ok++;
			HRESULT p = VT(sc, 8, HRESULT(STDM *)(void *, UINT, UINT))(sc, 0, 0);
			V("  Present hr=0x%x\n", (UINT)p);
			VT(sc, 2, ULONG(STDM *)(void *))(sc);
		}
	}
	printf("t=%u ms: swap chains ok %u of 3\n", GetTickCount(), ok);
	VT(ctx, 2, ULONG(STDM *)(void *))(ctx);
	VT(dev, 2, ULONG(STDM *)(void *))(dev);
	VT(f, 2, ULONG(STDM *)(void *))(f);
	return ok == 3;
}

int main(void)
{
	int n = 30, k;
	printf("swapprobe (%d-bit)\n", (int)sizeof(void *) * 8);
	HWND w = make_window(L"swapprobe", 640, 480);
	for (k = 1; k <= n; k++) {
		pump();
		verbose = k == 1;
		if (!attempt(k, w) && !verbose) {
			verbose = 1;     /* again with details */
			attempt(k, w);
		}
		Sleep(1000);
	}
	return 0;
}

void mainCRTStartup(void) { exit(main()); }
