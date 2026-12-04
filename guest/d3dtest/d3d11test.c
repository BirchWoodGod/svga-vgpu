/* D3D11 smoke test for the guest: feature level, adapter, then a clear (red)
 * + triangle (green, SV_VertexID, shaders compiled with the in-box
 * d3dcompiler_47.dll) for ~20 s, and the centre pixel read back. */
#include "common.h"

__declspec(dllimport) const WCHAR *WINAPI GetCommandLineW(void);

typedef struct { UINT W, H, RateN, RateD, Fmt, Scan, Scale, SCount, SQual, Usage, Count; HWND Wnd; BOOL Windowed; UINT Swap, Flags; } SCD;
typedef struct { WCHAR Desc[128]; UINT Ven, Dev, Sub, Rev; SIZE_T Ded, DedSys, Shared; DWORD luid[2]; } ADESC;
typedef struct { UINT W, H, Mips, Array, Fmt, SCount, SQual, Usage, Bind, Cpu, Misc; } T2D;
typedef struct { void *Data; UINT Row, Depth; } MAPPED;
typedef struct { float x, y, w, h, mn, mx; } VP;

__declspec(dllimport) HRESULT WINAPI D3D11CreateDevice(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, void **, UINT *, void **);
__declspec(dllimport) HRESULT WINAPI D3D11CreateDeviceAndSwapChain(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, const SCD *, void **,
								  void **, UINT *, void **);
typedef HRESULT(WINAPI *COMPILE)(const void *, SIZE_T, const char *, const void *, void *, const char *, const char *, UINT, UINT, void **, void **);

static const GUID IID_Tex2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID IID_DXGIDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};

static const char VS[] = "float4 main(uint i:SV_VertexID):SV_Position{"
			 "float2 p[3]={float2(0,0.75),float2(0.75,-0.75),float2(-0.75,-0.75)};return float4(p[i],0,1);}";
static const char PS[] = "float4 main():SV_Target{return float4(0,1,0,1);}";

static void *compile(COMPILE c, const char *src, SIZE_T n, const char *target)
{
	void *code = 0, *err = 0;
	HRESULT hr = c(src, n - 1, "t", 0, 0, "main", target, 0, 0, &code, &err);
	printf("D3DCompile %s: hr=0x%x\n", target, (UINT)hr);
	if (err)
		printf("  %s\n", VT(err, 3, const char *(STDM *)(void *))(err));
	return code;
}

int main(void)
{
	static const UINT levels[] = {0xb100, 0xb000, 0xa100, 0xa000, 0x9300, 0x9200, 0x9100};
	void *sc = 0, *dev = 0, *ctx = 0, *dxgi = 0, *ad = 0, *bb = 0, *rtv = 0, *vs = 0, *ps = 0, *st = 0;
	UINT fl = 0;
	HRESULT hr;
	SCD d = {0};

	/* "d3d11test fs": full screen (DXGI flips between primaries; R8G8B8A8 like many games) */
	const WCHAR *cl = GetCommandLineW();
	/*
	 * "d3d11test off": no window and no swap chain, the frames go into a
	 * render-target texture. For session 0 (services): DXGI has no outputs
	 * there ("If you call this API in a Session 0 process, it returns
	 * DXGI_ERROR_NOT_CURRENTLY_AVAILABLE", IDXGIAdapter::EnumOutputs), so a
	 * window swap chain fails unless session 0 happened to get the console's
	 * display device at boot.
	 */
	/* "d3d11test flip": windowed flip-model swap chain (FLIP_SEQUENTIAL, 2 buffers): DWM composes the buffers itself */
	/* "vsync": Present(1, 0) instead of Present(0, 0); "cap": at most ~60 frames a second (Sleep) */
	int fs = 0, off = 0, flip = 0, vsync = 0, cap = 0;
	for (; cl && *cl; cl++) {
		if (cl[0] == ' ' && cl[1] == 'v' && cl[2] == 's' && cl[3] == 'y')
			vsync = 1;
		if (cl[0] == ' ' && cl[1] == 'c' && cl[2] == 'a' && cl[3] == 'p')
			cap = 1;
		if (cl[0] == ' ' && cl[1] == 'f' && cl[2] == 'l' && cl[3] == 'i' && cl[4] == 'p')
			flip = 1;
		if (cl[0] == ' ' && cl[1] == 'f' && cl[2] == 's')
			fs = 1;
		if (cl[0] == ' ' && cl[1] == 'o' && cl[2] == 'f' && cl[3] == 'f')
			off = 1;
	}
	printf("d3d11test (%d-bit)%s%s%s\n", (int)sizeof(void *) * 8,
	       fs ? " full screen" : off ? " offscreen" : flip ? " flip model" : "", vsync ? " vsync" : "", cap ? " cap60" : "");
	HWND w = off ? 0 : make_window(L"d3d11test", 640, 480);
	d.W = 640;
	d.H = 480;
	d.Fmt = 28; /* R8G8B8A8_UNORM */
	d.SCount = 1;
	d.Usage = 0x20;
	d.Count = fs ? 2 : 1;
	d.Wnd = w;
	d.Windowed = !fs;
	if (flip && !fs) {
		d.Count = 2;
		d.Swap = 3; /* DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL */
	}
	if (fs) {
		d.W = 1024;
		d.H = 768;
		d.RateN = 60;
		d.RateD = 1;
	}
	if (off) {
		hr = D3D11CreateDevice(0, 1, 0, 0, levels, 7, 7, &dev, &fl, &ctx);
		if (hr)
			hr = D3D11CreateDevice(0, 1, 0, 0, levels + 1, 6, 7, &dev, &fl, &ctx);
		printf("D3D11CreateDevice(HARDWARE): hr=0x%x feature level=%x\n", (UINT)hr, fl);
	} else {
		hr = D3D11CreateDeviceAndSwapChain(0, 1, 0, 0, levels, 7, 7, &d, &sc, &dev, &fl, &ctx);
		if (hr) /* 11_1 unknown to the runtime is E_INVALIDARG on old systems */
			hr = D3D11CreateDeviceAndSwapChain(0, 1, 0, 0, levels + 1, 6, 7, &d, &sc, &dev, &fl, &ctx);
		printf("D3D11CreateDeviceAndSwapChain(HARDWARE): hr=0x%x feature level=%x\n", (UINT)hr, fl);
	}
	if (hr)
		exit(2);
	if (!VT(dev, 0, HRESULT(STDM *)(void *, const GUID *, void **))(dev, &IID_DXGIDevice, &dxgi) &&
	    !VT(dxgi, 7, HRESULT(STDM *)(void *, void **))(dxgi, &ad)) {
		ADESC a;
		char name[129];
		VT(ad, 8, HRESULT(STDM *)(void *, ADESC *))(ad, &a);
		for (int i = 0; i < 128; i++)
			name[i] = (char)a.Desc[i];
		name[128] = 0;
		printf("adapter: %s ven=%04x dev=%04x dedicated=%u MB shared=%u MB\n", name, a.Ven, a.Dev, (UINT)(a.Ded >> 20),
		       (UINT)(a.Shared >> 20));
	}
	if (fs) {
		BOOL on = 0;
		HRESULT f = VT(sc, 10, HRESULT(STDM *)(void *, BOOL, void *))(sc, 1, 0);
		VT(sc, 11, HRESULT(STDM *)(void *, BOOL *, void **))(sc, &on, 0);
		printf("SetFullscreenState(TRUE): hr=0x%x, full screen now %u\n", (UINT)f, on);
	}
	if (off) {
		T2D rt = {d.W, d.H, 1, 1, 28, 1, 0, 0 /* DEFAULT */, 0x20 /* RENDER_TARGET */, 0, 0};
		hr = VT(dev, 5, HRESULT(STDM *)(void *, const T2D *, const void *, void **))(dev, &rt, 0, &bb);
	} else
		hr = VT(sc, 9, HRESULT(STDM *)(void *, UINT, const GUID *, void **))(sc, 0, &IID_Tex2D, &bb);
	hr |= VT(dev, 9, HRESULT(STDM *)(void *, void *, void *, void **))(dev, bb, 0, &rtv);
	printf("backbuffer + RTV: hr=0x%x\n", (UINT)hr);

	COMPILE c = (COMPILE)GetProcAddress(LoadLibraryW(L"d3dcompiler_47.dll"), "D3DCompile");
	int draw = 0;
	if (c && fl >= 0xa000) {
		void *vb = compile(c, VS, sizeof(VS), "vs_4_0"), *pb = compile(c, PS, sizeof(PS), "ps_4_0");
		if (vb && pb) {
			hr = VT(dev, 12, HRESULT(STDM *)(void *, const void *, SIZE_T, void *, void **))(
				dev, VT(vb, 3, void *(STDM *)(void *))(vb), VT(vb, 4, SIZE_T(STDM *)(void *))(vb), 0, &vs);
			hr |= VT(dev, 15, HRESULT(STDM *)(void *, const void *, SIZE_T, void *, void **))(
				dev, VT(pb, 3, void *(STDM *)(void *))(pb), VT(pb, 4, SIZE_T(STDM *)(void *))(pb), 0, &ps);
			printf("CreateVertexShader/PixelShader: hr=0x%x\n", (UINT)hr);
			draw = !hr;
		}
	} else
		printf("no draw: d3dcompiler_47 %s, feature level %x\n", c ? "ok" : "missing", fl);

	T2D td = {d.W, d.H, 1, 1, 28, 1, 0, 3 /* STAGING */, 0, 0x20000 /* CPU READ */, 0};
	VT(dev, 5, HRESULT(STDM *)(void *, const T2D *, const void *, void **))(dev, &td, 0, &st);

	static const float red[4] = {1, 0, 0, 1};
	VP vp = {0, 0, (float)d.W, (float)d.H, 0, 1};
	/* DXGI_FRAME_STATISTICS: PresentCount, PresentRefreshCount, SyncRefreshCount, SyncQPCTime, SyncGPUTime */
	typedef struct { UINT Present, PresentRefresh, SyncRefresh; long long Qpc, Gpu; } FSTAT;
	FSTAT fs0 = {0}, fs1 = {0};
	HRESULT fsh0 = 1, fsh1 = 1;
	DWORD t0 = GetTickCount(), frames = 0, tf0 = 0;
	HRESULT phr = 0;
	int read = 0;
	while (GetTickCount() - t0 < 20000) {
		pump();
		VT(ctx, 33, void(STDM *)(void *, UINT, void **, void *))(ctx, 1, &rtv, 0);
		VT(ctx, 44, void(STDM *)(void *, UINT, const VP *))(ctx, 1, &vp);
		VT(ctx, 50, void(STDM *)(void *, void *, const float *))(ctx, rtv, red);
		if (draw) {
			VT(ctx, 17, void(STDM *)(void *, void *))(ctx, 0);
			VT(ctx, 24, void(STDM *)(void *, UINT))(ctx, 4); /* TRIANGLELIST */
			VT(ctx, 11, void(STDM *)(void *, void *, void *, UINT))(ctx, vs, 0, 0);
			VT(ctx, 9, void(STDM *)(void *, void *, void *, UINT))(ctx, ps, 0, 0);
			VT(ctx, 13, void(STDM *)(void *, UINT, UINT))(ctx, 3, 0);
		}
		if (GetTickCount() - t0 > 19000 && !read && st) {
			MAPPED m;
			read = 1;
			VT(ctx, 47, void(STDM *)(void *, void *, void *))(ctx, st, bb);
			hr = VT(ctx, 14, HRESULT(STDM *)(void *, void *, UINT, UINT, UINT, MAPPED *))(ctx, st, 0, 1, 0, &m);
			if (!hr) {
				DWORD cpx = *(DWORD *)((char *)m.Data + d.H * 5 / 8 * m.Row + d.W / 2 * 4);
				DWORD k = *(DWORD *)((char *)m.Data + 20 * m.Row + 20 * 4);
				/* RGBA in memory: little-endian DWORD 0xAABBGGRR */
				printf("readback: centre=%06x (want 00ff00 as BBGGRR) corner=%06x (want 0000ff)\n", cpx & 0xffffff,
				       k & 0xffffff);
				VT(ctx, 15, void(STDM *)(void *, void *, UINT))(ctx, st, 0);
			} else
				printf("Map failed hr=0x%x\n", (UINT)hr);
		}
		if (off) {
			VT(ctx, 111, void(STDM *)(void *))(ctx); /* Flush */
			if ((frames & 63) == 63 && st) {      /* wait for the device now and then */
				MAPPED m;
				VT(ctx, 47, void(STDM *)(void *, void *, void *))(ctx, st, bb);
				if (!VT(ctx, 14, HRESULT(STDM *)(void *, void *, UINT, UINT, UINT, MAPPED *))(ctx, st, 0, 1, 0, &m))
					VT(ctx, 15, void(STDM *)(void *, void *, UINT))(ctx, st, 0);
			}
		} else
			phr = VT(sc, 8, HRESULT(STDM *)(void *, UINT, UINT))(sc, vsync ? 1 : 0, 0);
		if (cap) {
			DWORD due = t0 + (frames + 1) * 50 / 3; /* 16.7 ms a frame */
			DWORD now = GetTickCount();
			if ((int)(due - now) > 0)
				Sleep(due - now);
		}
		if (phr)
			break;
		frames++;
		if (sc && frames == 60) {
			fsh0 = VT(sc, 16, HRESULT(STDM *)(void *, FSTAT *))(sc, &fs0); /* GetFrameStatistics */
			tf0 = GetTickCount();
		}
	}
	printf("frames=%u in %u ms, last Present hr=0x%x\n", frames, GetTickCount() - t0, (UINT)phr);
	if (sc && tf0) {
		DWORD ms = GetTickCount() - tf0;
		fsh1 = VT(sc, 16, HRESULT(STDM *)(void *, FSTAT *))(sc, &fs1);
		printf("frame statistics hr=0x%x/0x%x: presents shown %u, vblanks %u in %u ms (%.1f shown/s)\n", (UINT)fsh0,
		       (UINT)fsh1, fs1.Present - fs0.Present, fs1.SyncRefresh - fs0.SyncRefresh, ms,
		       ms ? (fs1.Present - fs0.Present) * 1000.0 / ms : 0.0);
	}
	if (fs) {
		BOOL on = 0;
		VT(sc, 11, HRESULT(STDM *)(void *, BOOL *, void **))(sc, &on, 0);
		printf("full screen at the end: %u\n", on);
		VT(sc, 10, HRESULT(STDM *)(void *, BOOL, void *))(sc, 0, 0);
	}
	exit(0);
}

void mainCRTStartup(void) { exit(main()); }
