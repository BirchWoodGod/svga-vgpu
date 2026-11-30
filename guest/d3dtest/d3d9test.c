/* D3D9 smoke test for the guest: adapter info, caps, the vendor formats the
 * UMD shim adds, then a clear (blue) + triangle (green) for ~20 s, and the
 * centre pixel read back. Prints to stdout. */
#include "common.h"

typedef struct { char Driver[512], Description[512], DeviceName[32]; unsigned long long DriverVersion;
	DWORD VendorId, DeviceId, SubSysId, Revision; GUID Id; DWORD WHQLLevel; } ADAPTER_ID;
typedef struct { UINT W, H, Fmt, Count, MS; DWORD MSQ, Swap; HWND Wnd; BOOL Windowed, AutoDS; UINT DSFmt; DWORD Flags; UINT Rate, Interval; } PP;
typedef struct { INT Pitch; void *Bits; } LOCKED;
#define FOURCC(a, b, c, d) ((UINT)(a) | ((UINT)(b) << 8) | ((UINT)(c) << 16) | ((UINT)(d) << 24))
typedef struct { float x, y, z, rhw; DWORD c; } VTX;
typedef struct { float x, y, z, rhw, u, v, w; } VTX3;
typedef struct { INT RowPitch, SlicePitch; void *Bits; } LOCKEDBOX;

typedef HRESULT(STDM *PFN_RELEASE)(void *);
#define RELEASE(o) do { if (o) VT(o, 2, PFN_RELEASE)(o); (o) = 0; } while (0)

/* Vendor NULL render target (as games use it for depth-only passes):
 * create it, bind it with a depth buffer, draw, restore. */
static void test_null_rt(void *dev, const VTX *tri)
{
	void *tex = 0, *surf = 0, *ds = 0, *oldrt = 0, *oldds = 0;
	HRESULT hr;

	hr = VT(dev, 23, HRESULT(STDM *)(void *, UINT, UINT, UINT, DWORD, UINT, UINT, void **, void *))(
		dev, 256, 256, 1, 1 /* RENDERTARGET */, FOURCC('N', 'U', 'L', 'L'), 0 /* DEFAULT */, &tex, 0);
	printf("NULL rt: CreateTexture hr=0x%x\n", (UINT)hr);
	if (hr)
		return;
	hr = VT(tex, 18, HRESULT(STDM *)(void *, UINT, void **))(tex, 0, &surf);
	hr |= VT(dev, 29, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, DWORD, BOOL, void **, void *))(
		dev, 256, 256, 75 /* D24S8 */, 0, 0, 0, &ds, 0);
	hr |= VT(dev, 38, HRESULT(STDM *)(void *, DWORD, void **))(dev, 0, &oldrt);
	VT(dev, 40, HRESULT(STDM *)(void *, void **))(dev, &oldds); /* may be none */
	printf("NULL rt: surface + depth buffer hr=0x%x\n", (UINT)hr);
	if (!hr) {
		HRESULT a = VT(dev, 37, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, surf);
		HRESULT b = VT(dev, 39, HRESULT(STDM *)(void *, void *))(dev, ds);
		HRESULT c = VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 2 /* ZBUFFER */, 0, 1.0f, 0);
		VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 7 /* ZENABLE */, 1);
		VT(dev, 41, HRESULT(STDM *)(void *))(dev);
		VT(dev, 89, HRESULT(STDM *)(void *, DWORD))(dev, 0x44);
		HRESULT d = VT(dev, 83, HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))(dev, 4, 1, tri, sizeof(VTX));
		VT(dev, 42, HRESULT(STDM *)(void *))(dev);
		VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 7, 0);
		printf("NULL rt: SetRenderTarget=0x%x SetDepthStencil=0x%x Clear=0x%x Draw=0x%x\n", (UINT)a, (UINT)b, (UINT)c,
		       (UINT)d);
		VT(dev, 37, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, oldrt);
		VT(dev, 39, HRESULT(STDM *)(void *, void *))(dev, oldds);
	}
	RELEASE(oldrt);
	RELEASE(oldds);
	RELEASE(ds);
	RELEASE(surf);
	RELEASE(tex);
}

/* DXT1 volume texture, every block solid red; drawn once at the screen
 * centre (3D texcoords) so the frame read back shows whether the guest's
 * data reached the host. Returns the texture (kept for the frame loop). */
static void *test_dxt_volume(void *dev, UINT fmt, UINT pool)
{
	void *vol = 0;
	LOCKEDBOX b;
	HRESULT hr;

	hr = VT(dev, 24, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, DWORD, UINT, UINT, void **, void *))(
		dev, 16, 16, 4, 1, 0, fmt, pool, &vol, 0);
	printf("DXT volume (%c%c%c%c, pool %u): CreateVolumeTexture hr=0x%x\n", fmt & 0xff, (fmt >> 8) & 0xff,
	       (fmt >> 16) & 0xff, fmt >> 24, pool, (UINT)hr);
	if (hr)
		return 0;
	hr = VT(vol, 19, HRESULT(STDM *)(void *, UINT, LOCKEDBOX *, void *, DWORD))(vol, 0, &b, 0, 0);
	printf("DXT volume: LockBox hr=0x%x row=%d slice=%d\n", (UINT)hr, hr ? 0 : b.RowPitch, hr ? 0 : b.SlicePitch);
	if (hr) {
		RELEASE(vol);
		return 0;
	}
	for (int z = 0; z < 4; z++)
		for (int by = 0; by < 4; by++)
			for (int bx = 0; bx < 4; bx++) {
				BYTE *blk = (BYTE *)b.Bits + z * b.SlicePitch + by * b.RowPitch + bx * 8;
				/* DXT1: color0=0xF800 (red), color1=0, all indices 0 */
				blk[0] = 0x00, blk[1] = 0xF8, blk[2] = 0, blk[3] = 0;
				blk[4] = blk[5] = blk[6] = blk[7] = 0;
			}
	VT(vol, 20, HRESULT(STDM *)(void *, UINT))(vol, 0);
	return vol;
}

static HRESULT draw_volume_quad(void *dev, void *vol)
{
	VTX3 q[4] = {{280, 260, 0.5f, 1, 0.5f, 0.5f, 0.5f}, {360, 260, 0.5f, 1, 0.5f, 0.5f, 0.5f},
		     {280, 340, 0.5f, 1, 0.5f, 0.5f, 0.5f}, {360, 340, 0.5f, 1, 0.5f, 0.5f, 0.5f}};
	HRESULT hr;
	VT(dev, 65, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, vol);
	VT(dev, 67, HRESULT(STDM *)(void *, DWORD, UINT, DWORD))(dev, 0, 1 /* COLOROP */, 2 /* SELECTARG1 */);
	VT(dev, 67, HRESULT(STDM *)(void *, DWORD, UINT, DWORD))(dev, 0, 2 /* COLORARG1 */, 2 /* TEXTURE */);
	VT(dev, 89, HRESULT(STDM *)(void *, DWORD))(dev, 0x4 | 0x100 | 0x10000); /* XYZRHW|TEX1|TEXCOORDSIZE3(0) */
	hr = VT(dev, 83, HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))(dev, 5 /* TRISTRIP */, 2, q, sizeof(VTX3));
	VT(dev, 65, HRESULT(STDM *)(void *, DWORD, void *))(dev, 0, 0);
	VT(dev, 67, HRESULT(STDM *)(void *, DWORD, UINT, DWORD))(dev, 0, 1, 3 /* SELECTARG2 */);
	VT(dev, 67, HRESULT(STDM *)(void *, DWORD, UINT, DWORD))(dev, 0, 3 /* COLORARG2 */, 0 /* DIFFUSE */);
	return hr;
}

__declspec(dllimport) void *WINAPI Direct3DCreate9(UINT);


static void check(void *d3d, const char *name, UINT usage, UINT rtype, UINT fmt)
{
	HRESULT hr = VT(d3d, 10, HRESULT(STDM *)(void *, UINT, UINT, UINT, DWORD, UINT, UINT))(d3d, 0, 1, 22, usage, rtype, fmt);
	printf("  %-28s %s (0x%08x)\n", name, hr == 0 ? "yes" : "no", (UINT)hr);
}

int main(void)
{
	void *d3d = Direct3DCreate9(32), *dev = 0, *bb = 0, *sys = 0;
	ADAPTER_ID id;
	DWORD caps[128];
	PP pp = {0};
	HRESULT hr;

	printf("d3d9test (%d-bit)\n", (int)sizeof(void *) * 8);
	if (!d3d) {
		printf("Direct3DCreate9 failed\n");
		exit(1);
	}
	hr = VT(d3d, 5, HRESULT(STDM *)(void *, UINT, DWORD, ADAPTER_ID *))(d3d, 0, 0, &id);
	printf("adapter: hr=0x%x driver=%s desc=%s ver=%u.%u.%u.%u ven=%04x dev=%04x\n", (UINT)hr, id.Driver, id.Description,
	       (UINT)(id.DriverVersion >> 48), (UINT)(id.DriverVersion >> 32) & 0xffff, (UINT)(id.DriverVersion >> 16) & 0xffff,
	       (UINT)id.DriverVersion & 0xffff, id.VendorId, id.DeviceId);
	hr = VT(d3d, 14, HRESULT(STDM *)(void *, UINT, UINT, void *))(d3d, 0, 1, caps);
	printf("caps: hr=0x%x VS=%x PS=%x MaxTex=%ux%u MaxVolume=%u DevCaps=%08x\n", (UINT)hr, caps[49], caps[51], caps[22],
	       caps[23], caps[24], caps[7]);

	printf("formats (adapter X8R8G8B8):\n");
	check(d3d, "NULL as render target", 1, 1, FOURCC('N', 'U', 'L', 'L'));
	check(d3d, "INTZ depth texture", 2, 3, FOURCC('I', 'N', 'T', 'Z'));
	check(d3d, "DF24 depth texture", 2, 3, FOURCC('D', 'F', '2', '4'));
	check(d3d, "DF16 depth texture", 2, 3, FOURCC('D', 'F', '1', '6'));
	check(d3d, "ATI1 texture", 0, 3, FOURCC('A', 'T', 'I', '1'));
	check(d3d, "ATI2 texture", 0, 3, FOURCC('A', 'T', 'I', '2'));
	check(d3d, "DXT1 texture", 0, 3, FOURCC('D', 'X', 'T', '1'));
	check(d3d, "DXT1 volume texture", 0, 4, FOURCC('D', 'X', 'T', '1'));
	check(d3d, "DXT5 volume texture", 0, 4, FOURCC('D', 'X', 'T', '5'));
	check(d3d, "A16B16G16R16F rt texture", 1, 3, 113);
	check(d3d, "R32F rt texture", 1, 3, 114);
	check(d3d, "A2R10G10B10 rt texture", 1, 3, 35);

	HWND w = make_window(L"d3d9test", 640, 480);
	pp.W = 640;
	pp.H = 480;
	pp.Fmt = 22; /* X8R8G8B8 */
	pp.Count = 1;
	pp.Swap = 1; /* DISCARD */
	pp.Wnd = w;
	pp.Windowed = 1;
	pp.Interval = 0x80000000; /* IMMEDIATE */
	/* HAL, HARDWARE_VERTEXPROCESSING (0x40) */
	hr = VT(d3d, 16, HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, PP *, void **))(d3d, 0, 1, w, 0x40, &pp, &dev);
	printf("CreateDevice: hr=0x%x\n", (UINT)hr);
	if (hr) {
		hr = VT(d3d, 16, HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, PP *, void **))(d3d, 0, 1, w, 0x20, &pp, &dev);
		printf("CreateDevice (software vp): hr=0x%x\n", (UINT)hr);
		if (hr)
			exit(2);
	}
	VTX tri[3] = {{320, 60, 0.5f, 1, 0xff00ff00}, {560, 420, 0.5f, 1, 0xff00ff00}, {80, 420, 0.5f, 1, 0xff00ff00}};
	test_null_rt(dev, tri);
	void *vol = test_dxt_volume(dev, FOURCC('D', 'X', 'T', '1'), 1 /* MANAGED */);
	if (!vol)
		vol = test_dxt_volume(dev, FOURCC('D', 'X', 'T', '1'), 0 /* DEFAULT */);
	HRESULT vhr = 0;
	DWORD t0 = GetTickCount(), frames = 0;
	HRESULT phr = 0;
	while (GetTickCount() - t0 < 20000) {
		pump();
		VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 1, 0xff0000ff, 1.0f, 0);
		VT(dev, 41, HRESULT(STDM *)(void *))(dev);
		VT(dev, 89, HRESULT(STDM *)(void *, DWORD))(dev, 0x44); /* XYZRHW|DIFFUSE */
		hr = VT(dev, 83, HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))(dev, 4, 1, tri, sizeof(VTX));
		if (vol)
			vhr = draw_volume_quad(dev, vol);
		VT(dev, 42, HRESULT(STDM *)(void *))(dev);
		if (frames == 0)
			printf("DrawPrimitiveUP: hr=0x%x%s volume quad hr=0x%x\n", (UINT)hr, vol ? "" : " (no volume texture)", (UINT)vhr);
		if (GetTickCount() - t0 > 19000 && !bb) {
			/* read back before Present while the frame is in the back buffer */
			hr = VT(dev, 18, HRESULT(STDM *)(void *, UINT, UINT, UINT, void **))(dev, 0, 0, 0, &bb);
			hr |= VT(dev, 36, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, void **, void *))(dev, 640, 480, 22, 2, &sys, 0);
			hr |= VT(dev, 32, HRESULT(STDM *)(void *, void *, void *))(dev, bb, sys);
			LOCKED lr;
			if (!hr && !VT(sys, 13, HRESULT(STDM *)(void *, LOCKED *, void *, DWORD))(sys, &lr, 0, 0x10)) {
				DWORD c = *(DWORD *)((char *)lr.Bits + 300 * lr.Pitch + 320 * 4);
				DWORD k = *(DWORD *)((char *)lr.Bits + 20 * lr.Pitch + 20 * 4);
				DWORD t = *(DWORD *)((char *)lr.Bits + 400 * lr.Pitch + 320 * 4);
				printf("readback: centre=%06x (want %s) triangle=%06x (want 00ff00) corner=%06x (want 0000ff)\n",
				       c & 0xffffff, vol ? "ff0000, volume texture" : "00ff00, no volume texture", t & 0xffffff,
				       k & 0xffffff);
				VT(sys, 14, HRESULT(STDM *)(void *))(sys);
			} else
				printf("readback failed hr=0x%x\n", (UINT)hr);
		}
		phr = VT(dev, 17, HRESULT(STDM *)(void *, void *, void *, HWND, void *))(dev, 0, 0, 0, 0);
		if (phr)
			break;
		frames++;
	}
	printf("frames=%u in %u ms, last Present hr=0x%x\n", frames, GetTickCount() - t0, (UINT)phr);
	exit(0);
}

void mainCRTStartup(void) { exit(main()); }
