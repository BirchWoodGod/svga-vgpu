/* D3D9 render target clear test for the guest (the Unigine Heaven sky case:
 * its HDR buffer, A16B16G16R16F, is cleared to the sky colour every frame).
 * For each format: create a render target texture, fill it by clearing to
 * colour A, clear again to colour B (whole target, then a rect), and read it
 * back with GetRenderTargetData. Prints to stdout. */
#include "common.h"

typedef struct { UINT W, H, Fmt, Count, MS; DWORD MSQ, Swap; HWND Wnd; BOOL Windowed, AutoDS; UINT DSFmt; DWORD Flags; UINT Rate, Interval; } PP;
typedef struct { INT Pitch; void *Bits; } LOCKED;
typedef struct { INT x1, y1, x2, y2; } RECT;
typedef HRESULT(STDM *PFN_RELEASE)(void *);
#define RELEASE(o) do { if (o) VT(o, 2, PFN_RELEASE)(o); (o) = 0; } while (0)

__declspec(dllimport) void *WINAPI Direct3DCreate9(UINT);

static float half2f(unsigned short h)
{
	unsigned e = h >> 10 & 31, m = h & 1023;
	if (e == 31)
		return m ? -999.0f : 65536.0f;
	float v = e ? (1024 + m) / 1024.0f : m / 1024.0f;
	int ex = e ? (int)e - 15 : -14;
	while (ex > 0) v *= 2, ex--;
	while (ex < 0) v /= 2, ex++;
	return h & 0x8000 ? -v : v;
}

/* read pixel (x, y) as floats r g b a */
static void readpx(UINT fmt, LOCKED *l, int x, int y, float *o)
{
	BYTE *p = (BYTE *)l->Bits + y * l->Pitch;
	o[0] = o[1] = o[2] = o[3] = -1;
	if (fmt == 113) { /* A16B16G16R16F: r g b a halves */
		unsigned short *h = (unsigned short *)p + x * 4;
		for (int i = 0; i < 4; i++) o[i] = half2f(h[i]);
	} else if (fmt == 116) { /* A32B32G32R32F */
		float *f = (float *)p + x * 4;
		for (int i = 0; i < 4; i++) o[i] = f[i];
	} else if (fmt == 114) { /* R32F */
		o[0] = ((float *)p)[x];
	} else if (fmt == 111) { /* R16F */
		o[0] = half2f(((unsigned short *)p)[x]);
	} else if (fmt == 112) { /* G16R16F */
		o[0] = half2f(((unsigned short *)p)[x * 2]), o[1] = half2f(((unsigned short *)p)[x * 2 + 1]);
	} else if (fmt == 21 || fmt == 22) {
		DWORD c = ((DWORD *)p)[x];
		o[0] = (c >> 16 & 255) / 255.0f, o[1] = (c >> 8 & 255) / 255.0f, o[2] = (c & 255) / 255.0f, o[3] = (c >> 24) / 255.0f;
	} else if (fmt == 36) { /* A16B16G16R16 */
		unsigned short *h = (unsigned short *)p + x * 4;
		for (int i = 0; i < 4; i++) o[i] = h[i] / 65535.0f;
	}
}

static int near(float a, float b) { return a - b < 0.01f && b - a < 0.01f; }

int main(void)
{
	static const struct { const char *name; UINT fmt; int ch; } fmts[] = {
		{"A8R8G8B8", 21, 4}, {"X8R8G8B8", 22, 3}, {"A16B16G16R16", 36, 4}, {"R16F", 111, 1},
		{"G16R16F", 112, 2}, {"A16B16G16R16F", 113, 4}, {"R32F", 114, 1}, {"A32B32G32R32F", 116, 4},
	};
	void *d3d = Direct3DCreate9(32), *dev = 0;
	PP pp = {0};
	HRESULT hr;
	int bad = 0;

	printf("cleartest (%d-bit)\n", (int)sizeof(void *) * 8);
	if (!d3d)
		exit(1);
	HWND wnd = make_window(L"cleartest", 320, 240);
	pp.W = 320, pp.H = 240, pp.Fmt = 22, pp.Count = 1, pp.Swap = 1, pp.Wnd = wnd, pp.Windowed = 1, pp.Interval = 0x80000000;
	hr = VT(d3d, 16, HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, PP *, void **))(d3d, 0, 1, wnd, 0x40, &pp, &dev);
	printf("CreateDevice: hr=0x%x\n", (UINT)hr);
	if (hr)
		exit(2);
	void *bb = 0;
	VT(dev, 38, HRESULT(STDM *)(void *, DWORD, void **))(dev, 0, &bb);
	for (int f = 0; f < (int)(sizeof(fmts) / sizeof(fmts[0])); f++) {
		void *tex = 0, *rt = 0, *sys = 0;
		UINT W = 256, H = 128;
		hr = VT(dev, 23, HRESULT(STDM *)(void *, UINT, UINT, UINT, DWORD, UINT, UINT, void **, void *))(
			dev, W, H, 1, 1 /* RENDERTARGET */, fmts[f].fmt, 0, &tex, 0);
		if (hr) {
			printf("  %-14s CreateTexture hr=0x%x (skipped)\n", fmts[f].name, (UINT)hr);
			continue;
		}
		VT(tex, 18, HRESULT(STDM *)(void *, UINT, void **))(tex, 0, &rt);
		VT(dev, 36, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, void **, void *))(dev, W, H, fmts[f].fmt, 2, &sys, 0);
		VT(dev, 37, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, rt);
		/* A: 0xff4080c0 everywhere; B: 0x80102030 whole target; C: 0xffff0000 in a rect */
		static const DWORD cols[3] = {0xff4080c0, 0x80102030, 0xffff0000};
		RECT r = {16, 16, 64, 48};
		HRESULT h1 = VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 1, cols[0], 1.0f, 0);
		VT(dev, 41, HRESULT(STDM *)(void *))(dev);
		VT(dev, 42, HRESULT(STDM *)(void *))(dev);
		HRESULT h2 = VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 1, cols[1], 1.0f, 0);
		HRESULT h3 = VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 1, &r, 1, cols[2], 1.0f, 0);
		VT(dev, 37, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, bb);
		hr = VT(dev, 32, HRESULT(STDM *)(void *, void *, void *))(dev, rt, sys);
		LOCKED l;
		if (!hr && !VT(sys, 13, HRESULT(STDM *)(void *, LOCKED *, void *, DWORD))(sys, &l, 0, 0x10)) {
			float a[4], b[4];
			readpx(fmts[f].fmt, &l, 200, 100, a); /* whole-target clear B */
			readpx(fmts[f].fmt, &l, 32, 32, b);   /* rect clear C */
			float wa[4] = {0x10 / 255.0f, 0x20 / 255.0f, 0x30 / 255.0f, 0x80 / 255.0f}, wb[4] = {1, 0, 0, 1};
			int ok = 1;
			for (int i = 0; i < fmts[f].ch; i++)
				ok &= near(a[i], wa[i]) && near(b[i], wb[i]);
			bad += !ok;
			printf("  %-14s clear hr=%x/%x/%x  full=(%.3f %.3f %.3f %.3f) want (0.063 0.125 0.188 0.502)  rect=(%.3f %.3f %.3f %.3f) want (1 0 0 1)  %s\n",
			       fmts[f].name, (UINT)h1, (UINT)h2, (UINT)h3, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3],
			       ok ? "OK" : "WRONG");
			VT(sys, 14, HRESULT(STDM *)(void *))(sys);
		} else
			printf("  %-14s readback failed hr=0x%x\n", fmts[f].name, (UINT)hr);
		RELEASE(sys);
		RELEASE(rt);
		RELEASE(tex);
	}
	printf("%s\n", bad ? "FAIL" : "all OK");
	exit(bad);
}

void mainCRTStartup(void) { exit(main()); }
