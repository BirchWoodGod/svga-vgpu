/* D3D9 far-plane test for the guest (the Unigine Heaven/Valley sky dome case).
 * Their sky vertex shader sets z = w, so the dome lies exactly on the far
 * plane (z/w = 1.0) and must pass clipping and a LESSEQUAL test against a
 * depth buffer cleared to 1.0. Each strip below is drawn with a pass-through
 * vs_3_0/ps_3_0 pair at a given z and w; the read-back pixel shows whether it
 * survived. Prints to stdout. */
#include "common.h"

typedef struct { UINT W, H, Fmt, Count, MS; DWORD MSQ, Swap; HWND Wnd; BOOL Windowed, AutoDS; UINT DSFmt; DWORD Flags; UINT Rate, Interval; } PP;
typedef struct { INT Pitch; void *Bits; } LOCKED;
typedef struct { float x, y, z, w; DWORD c; } VTX;
typedef HRESULT(STDM *PFN_RELEASE)(void *);
#define RELEASE(o) do { if (o) VT(o, 2, PFN_RELEASE)(o); (o) = 0; } while (0)

__declspec(dllimport) void *WINAPI Direct3DCreate9(UINT);

/* vs_3_0: dcl_position v0; dcl_color v1; dcl_position o0; dcl_color o1; mov o0, v0; mov o1, v1 */
static const DWORD vs_code[] = {0xFFFE0300, 0x0200001F, 0x80000000, 0x900F0000, 0x0200001F, 0x8000000A, 0x900F0001,
				0x0200001F, 0x80000000, 0xE00F0000, 0x0200001F, 0x8000000A, 0xE00F0001, 0x02000001,
				0xE00F0000, 0x90E40000, 0x02000001, 0xE00F0001, 0x90E40001, 0x0000FFFF};
/* ps_3_0: dcl_color v0; mov oC0, v0 */
static const DWORD ps_code[] = {0xFFFF0300, 0x0200001F, 0x8000000A, 0x900F0000, 0x02000001, 0x800F0800, 0x90E40000, 0x0000FFFF};

struct strip { const char *name; float z, w; DWORD zenable, zfunc, color; };
static const struct strip strips[] = {
	{"z=0.5w  w=1    depth LESSEQUAL (control)", 0.5f, 1.0f, 1, 4, 0xffff0000},
	{"z=w     w=1    depth LESSEQUAL", 1.0f, 1.0f, 1, 4, 0xff00ff00},
	{"z=w     w=1234 depth LESSEQUAL (sky dome)", 1.0f, 1234.5678f, 1, 4, 0xff0000ff},
	{"z=w     w=1    depth off", 1.0f, 1.0f, 0, 4, 0xffffff00},
	{"z=w     w=1234 depth off", 1.0f, 1234.5678f, 0, 4, 0xffff00ff},
	{"z=w     w=1234 depth ALWAYS", 1.0f, 1234.5678f, 1, 8, 0xff00ffff},
	{"z=0.999999w w=1234 depth LESSEQUAL", 0.999999f, 1234.5678f, 1, 4, 0xff808080},
};
#define NSTRIPS ((int)(sizeof(strips) / sizeof(strips[0])))

int main(void)
{
	void *d3d = Direct3DCreate9(32), *dev = 0, *vs = 0, *ps = 0, *bb = 0, *sys = 0;
	PP pp = {0};
	HRESULT hr;

	printf("skytest (%d-bit)\n", (int)sizeof(void *) * 8);
	if (!d3d)
		exit(1);
	HWND wnd = make_window(L"skytest", 640, 480);
	pp.W = 640, pp.H = 480, pp.Fmt = 22 /* X8R8G8B8 */, pp.Count = 1, pp.Swap = 1, pp.Wnd = wnd, pp.Windowed = 1;
	pp.AutoDS = 1, pp.DSFmt = 75 /* D24S8 */, pp.Interval = 0x80000000;
	hr = VT(d3d, 16, HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, PP *, void **))(d3d, 0, 1, wnd, 0x40, &pp, &dev);
	printf("CreateDevice: hr=0x%x\n", (UINT)hr);
	if (hr)
		exit(2);
	hr = VT(dev, 91, HRESULT(STDM *)(void *, const DWORD *, void **))(dev, vs_code, &vs);
	hr |= VT(dev, 106, HRESULT(STDM *)(void *, const DWORD *, void **))(dev, ps_code, &ps);
	printf("shaders: hr=0x%x\n", (UINT)hr);
	if (hr)
		exit(3);

	DWORD t0 = GetTickCount(), frames = 0;
	while (GetTickCount() - t0 < 10000) {
		pump();
		VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 3, 0xff000000, 1.0f, 0);
		VT(dev, 41, HRESULT(STDM *)(void *))(dev);
		VT(dev, 92, HRESULT(STDM *)(void *, void *))(dev, vs);
		VT(dev, 107, HRESULT(STDM *)(void *, void *))(dev, ps);
		VT(dev, 89, HRESULT(STDM *)(void *, DWORD))(dev, 0x4002 | 0x40); /* XYZW | DIFFUSE */
		VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 22 /* CULLMODE */, 1 /* NONE */);
		for (int i = 0; i < NSTRIPS; i++) {
			const struct strip *s = &strips[i];
			float y0 = 1.0f - 2.0f * i / NSTRIPS, y1 = 1.0f - 2.0f * (i + 1) / NSTRIPS, w = s->w;
			VTX q[4] = {{-w, y0 * w, s->z * w, w, s->color}, {w, y0 * w, s->z * w, w, s->color},
				    {-w, y1 * w, s->z * w, w, s->color}, {w, y1 * w, s->z * w, w, s->color}};
			VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 7 /* ZENABLE */, s->zenable);
			VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 23 /* ZFUNC */, s->zfunc);
			VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 14 /* ZWRITEENABLE */, 0);
			VT(dev, 83, HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))(dev, 5 /* TRISTRIP */, 2, q, sizeof(VTX));
		}
		VT(dev, 42, HRESULT(STDM *)(void *))(dev);
		if (GetTickCount() - t0 > 9000 && !bb) {
			hr = VT(dev, 18, HRESULT(STDM *)(void *, UINT, UINT, UINT, void **))(dev, 0, 0, 0, &bb);
			hr |= VT(dev, 36, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, void **, void *))(dev, 640, 480, 22, 2, &sys, 0);
			hr |= VT(dev, 32, HRESULT(STDM *)(void *, void *, void *))(dev, bb, sys);
			LOCKED lr;
			if (!hr && !VT(sys, 13, HRESULT(STDM *)(void *, LOCKED *, void *, DWORD))(sys, &lr, 0, 0x10)) {
				for (int i = 0; i < NSTRIPS; i++) {
					UINT y = (UINT)((i + 0.5f) * 480 / NSTRIPS);
					DWORD c = *(DWORD *)((char *)lr.Bits + y * lr.Pitch + 320 * 4) & 0xffffff;
					DWORD want = strips[i].color & 0xffffff;
					printf("  %-40s %06x want %06x %s\n", strips[i].name, c, want, c == want ? "OK" : "LOST");
				}
				VT(sys, 14, HRESULT(STDM *)(void *))(sys);
			} else
				printf("readback failed hr=0x%x\n", (UINT)hr);
		}
		if (VT(dev, 17, HRESULT(STDM *)(void *, void *, void *, HWND, void *))(dev, 0, 0, 0, 0))
			break;
		frames++;
	}
	printf("frames=%u\n", frames);
	RELEASE(sys);
	RELEASE(bb);
	RELEASE(vs);
	RELEASE(ps);
	RELEASE(dev);
	exit(0);
}

void mainCRTStartup(void) { exit(main()); }
