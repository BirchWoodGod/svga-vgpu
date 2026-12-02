/* D3D9 texture format sampling test for the guest: fills small 2D and volume
 * textures of the formats Unigine's D3D9 renderer uses (luminance/alpha and
 * 16-bit formats among them) with a known texel, samples them with a ps_2_0
 * texld and reads back what the shader saw: RGB on the left of each row,
 * alpha (replicated) on the right. D3D9 defines L8 as (L, L, L, 1), A8L8 as
 * (L, L, L, A) and A8 as (0, 0, 0, A). Prints to stdout. */
#include "common.h"

typedef struct { UINT W, H, Fmt, Count, MS; DWORD MSQ, Swap; HWND Wnd; BOOL Windowed, AutoDS; UINT DSFmt; DWORD Flags; UINT Rate, Interval; } PP;
typedef struct { INT Pitch; void *Bits; } LOCKED;
typedef struct { INT RowPitch, SlicePitch; void *Bits; } LOCKEDBOX;
typedef struct { float x, y, z, rhw, u, v, w; } VTX;
typedef HRESULT(STDM *PFN_RELEASE)(void *);
#define RELEASE(o) do { if (o) VT(o, 2, PFN_RELEASE)(o); (o) = 0; } while (0)

__declspec(dllimport) void *WINAPI Direct3DCreate9(UINT);

/* ps_2_0: dcl t0.xyz; dcl_{2d,volume} s0; texld r0, t0, s0; mov r1, r0 (or r0.w); mov oC0, r1 */
static DWORD ps_code[] = {0xFFFF0200, 0x0200001F, 0x80000000, 0xB0070000, 0x0200001F, 0x90000000, 0xA00F0800,
			  0x03000042, 0x800F0000, 0xB0E40000, 0xA0E40800, 0x02000001, 0x800F0001, 0x80E40000,
			  0x02000001, 0x800F0800, 0x80E40001, 0x0000FFFF};

struct fmt { const char *name; UINT fmt, bpp; DWORD texel, want_rgb, want_a; };
static const struct fmt fmts[] = {
	{"L8", 50, 1, 0x80, 0x808080, 0xff},
	{"A8L8", 51, 2, 0xc040, 0x404040, 0xc0},
	{"A8", 28, 1, 0x80, 0x000000, 0x80},
	{"L16", 81, 2, 0x8000, 0x808080, 0xff},
	{"A4R4G4B4", 26, 2, 0x84cf, 0x44ccff, 0x88},
	{"X8R8G8B8", 22, 4, 0x00123456, 0x123456, 0xff},
	{"A8R8G8B8", 21, 4, 0x80123456, 0x123456, 0x80},
};
#define NF ((int)(sizeof(fmts) / sizeof(fmts[0])))
#define NROWS (2 * NF)

static void fill(BYTE *p, UINT bpp, DWORD v, int n)
{
	for (int i = 0; i < n; i++)
		for (UINT b = 0; b < bpp; b++)
			p[i * bpp + b] = (BYTE)(v >> (8 * b));
}

static void *make_tex(void *dev, const struct fmt *f, int volume)
{
	void *t = 0;
	HRESULT hr;
	if (volume) {
		LOCKEDBOX b;
		hr = VT(dev, 24, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, DWORD, UINT, UINT, void **, void *))(
			dev, 4, 4, 4, 1, 0, f->fmt, 1 /* MANAGED */, &t, 0);
		if (hr || VT(t, 19, HRESULT(STDM *)(void *, UINT, LOCKEDBOX *, void *, DWORD))(t, 0, &b, 0, 0)) {
			printf("  %-9s volume: create/lock failed hr=0x%x\n", f->name, (UINT)hr);
			RELEASE(t);
			return 0;
		}
		for (int z = 0; z < 4; z++)
			for (int y = 0; y < 4; y++)
				fill((BYTE *)b.Bits + z * b.SlicePitch + y * b.RowPitch, f->bpp, f->texel, 4);
	} else {
		LOCKED l;
		hr = VT(dev, 23, HRESULT(STDM *)(void *, UINT, UINT, UINT, DWORD, UINT, UINT, void **, void *))(
			dev, 4, 4, 1, 0, f->fmt, 1 /* MANAGED */, &t, 0);
		if (hr || VT(t, 19, HRESULT(STDM *)(void *, UINT, LOCKED *, void *, DWORD))(t, 0, &l, 0, 0)) {
			printf("  %-9s 2D: create/lock failed hr=0x%x\n", f->name, (UINT)hr);
			RELEASE(t);
			return 0;
		}
		for (int y = 0; y < 4; y++)
			fill((BYTE *)l.Bits + y * l.Pitch, f->bpp, f->texel, 4);
	}
	VT(t, 20, HRESULT(STDM *)(void *, UINT))(t, 0);
	return t;
}

int main(void)
{
	void *d3d = Direct3DCreate9(32), *dev = 0, *bb = 0, *sys = 0, *ps[2][2] = {{0}}, *tex[NROWS] = {0};
	PP pp = {0};
	HRESULT hr;

	printf("fmttest (%d-bit)\n", (int)sizeof(void *) * 8);
	if (!d3d)
		exit(1);
	HWND wnd = make_window(L"fmttest", 640, 480);
	pp.W = 640, pp.H = 480, pp.Fmt = 22, pp.Count = 1, pp.Swap = 1, pp.Wnd = wnd, pp.Windowed = 1, pp.Interval = 0x80000000;
	hr = VT(d3d, 16, HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, PP *, void **))(d3d, 0, 1, wnd, 0x40, &pp, &dev);
	printf("CreateDevice: hr=0x%x\n", (UINT)hr);
	if (hr)
		exit(2);
	for (int vol = 0; vol < 2; vol++)
		for (int alpha = 0; alpha < 2; alpha++) {
			ps_code[5] = vol ? 0xA0000000 : 0x90000000;
			ps_code[13] = alpha ? 0x80FF0000 : 0x80E40000;
			hr = VT(dev, 106, HRESULT(STDM *)(void *, const DWORD *, void **))(dev, ps_code, &ps[vol][alpha]);
			if (hr)
				printf("CreatePixelShader(vol=%d alpha=%d) hr=0x%x\n", vol, alpha, (UINT)hr);
		}
	for (int r = 0; r < NROWS; r++)
		tex[r] = make_tex(dev, &fmts[r / 2], r & 1);

	DWORD t0 = GetTickCount();
	while (GetTickCount() - t0 < 6000) {
		pump();
		VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 1, 0xff7f007f, 1.0f, 0);
		VT(dev, 41, HRESULT(STDM *)(void *))(dev);
		VT(dev, 89, HRESULT(STDM *)(void *, DWORD))(dev, 0x4 | 0x100 | 0x10000); /* XYZRHW|TEX1|TEXCOORDSIZE3(0) */
		for (int r = 0; r < NROWS; r++) {
			if (!tex[r])
				continue;
			float y0 = r * 480.0f / NROWS, y1 = (r + 1) * 480.0f / NROWS;
			VT(dev, 65, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, tex[r]);
			for (int a = 0; a < 2; a++) {
				float x0 = a ? 320 : 0, x1 = a ? 640 : 320;
				VTX q[4] = {{x0, y0, 0.5f, 1, 0.5f, 0.5f, 0.5f}, {x1, y0, 0.5f, 1, 0.5f, 0.5f, 0.5f},
					    {x0, y1, 0.5f, 1, 0.5f, 0.5f, 0.5f}, {x1, y1, 0.5f, 1, 0.5f, 0.5f, 0.5f}};
				VT(dev, 107, HRESULT(STDM *)(void *, void *))(dev, ps[r & 1][a]);
				VT(dev, 83, HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))(dev, 5, 2, q, sizeof(VTX));
			}
		}
		VT(dev, 65, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, 0);
		VT(dev, 42, HRESULT(STDM *)(void *))(dev);
		if (GetTickCount() - t0 > 5000 && !bb) {
			hr = VT(dev, 18, HRESULT(STDM *)(void *, UINT, UINT, UINT, void **))(dev, 0, 0, 0, &bb);
			hr |= VT(dev, 36, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, void **, void *))(dev, 640, 480, 22, 2, &sys, 0);
			hr |= VT(dev, 32, HRESULT(STDM *)(void *, void *, void *))(dev, bb, sys);
			LOCKED lr;
			if (!hr && !VT(sys, 13, HRESULT(STDM *)(void *, LOCKED *, void *, DWORD))(sys, &lr, 0, 0x10)) {
				for (int r = 0; r < NROWS; r++) {
					const struct fmt *f = &fmts[r / 2];
					int y = (int)((r + 0.5f) * 480 / NROWS);
					DWORD rgb = *(DWORD *)((char *)lr.Bits + y * lr.Pitch + 160 * 4) & 0xffffff;
					DWORD a = *(DWORD *)((char *)lr.Bits + y * lr.Pitch + 480 * 4) & 0xff;
					int ok = rgb == f->want_rgb && a == f->want_a;
					printf("  %-9s %-6s rgb=%06x a=%02x  want rgb=%06x a=%02x  %s\n", f->name, r & 1 ? "volume" : "2D",
					       rgb, a, f->want_rgb, f->want_a, tex[r] ? (ok ? "OK" : "WRONG") : "n/a");
				}
				VT(sys, 14, HRESULT(STDM *)(void *))(sys);
			} else
				printf("readback failed hr=0x%x\n", (UINT)hr);
		}
		if (VT(dev, 17, HRESULT(STDM *)(void *, void *, void *, HWND, void *))(dev, 0, 0, 0, 0))
			break;
	}
	exit(0);
}

void mainCRTStartup(void) { exit(main()); }
