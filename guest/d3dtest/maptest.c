/* Map fresh dynamic buffers the way Windows 11's DWM does (first map
 * WRITE_NO_OVERWRITE) and print each HRESULT. */
#include "common.h"

__declspec(dllimport) HRESULT WINAPI D3D11CreateDevice(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, void **, UINT *,
							void **);
typedef struct { UINT ByteWidth, Usage, BindFlags, CPUAccessFlags, MiscFlags, StructureByteStride; } BUFDESC;
typedef struct { void *pData; UINT RowPitch, DepthPitch; } MAPPED;

static HRESULT map(void *ctx, void *buf, UINT type)
{
	MAPPED m = {0};
	HRESULT hr = VT(ctx, 14, HRESULT(STDM *)(void *, void *, UINT, UINT, UINT, MAPPED *))(ctx, buf, 0, type, 0, &m);
	if (hr == 0) {
		*(volatile UINT *)m.pData = 0x12345678;
		VT(ctx, 15, void(STDM *)(void *, void *, UINT))(ctx, buf, 0);
	}
	return hr;
}

static void one(UINT bind, UINT size, UINT first, UINT second)
{
	static const UINT level = 0xb000;
	void *dev = 0, *ctx = 0, *buf = 0;
	UINT fl = 0;
	BUFDESC d = {size, 2, bind, 0x10000, 0, 0};
	HRESULT hr = D3D11CreateDevice(0, 1, 0, 0x20, &level, 1, 7, &dev, &fl, &ctx), h1, h2, hr2;
	if (hr) {
		printf("D3D11CreateDevice hr=0x%x\n", (UINT)hr);
		return;
	}
	hr = VT(dev, 3, HRESULT(STDM *)(void *, const BUFDESC *, const void *, void **))(dev, &d, 0, &buf);
	if (hr == 0) {
		h1 = map(ctx, buf, first);
		h2 = map(ctx, buf, second);
		hr2 = VT(dev, 3, HRESULT(STDM *)(void *, const BUFDESC *, const void *, void **))(dev, &d, 0, &buf);
		printf("bind %u size %u: map %u -> 0x%x, then map %u -> 0x%x; device after: 0x%x\n", bind, size, first, (UINT)h1,
		       second, (UINT)h2, (UINT)hr2);
	} else {
		printf("bind %u size %u: CreateBuffer hr=0x%x\n", bind, size, (UINT)hr);
	}
	VT(ctx, 2, ULONG(STDM *)(void *))(ctx);
	VT(dev, 2, ULONG(STDM *)(void *))(dev);
}

int main(void)
{
	one(1, 144, 4, 5);
	one(1, 144, 5, 4);
	one(2, 16000, 4, 5);
	one(2, 16000, 5, 4);
	one(1, 160000, 4, 4);
	exit(0);
}
void mainCRTStartup(void) { exit(main()); }
