/* Which feature levels does D3D11CreateDevice give on this adapter, one level
 * at a time, and what does IDXGIAdapter::CheckInterfaceSupport say for
 * ID3D10Device1 / ID3D10Device (Windows 11's DWM decides on these)? */
#include "common.h"

__declspec(dllimport) HRESULT WINAPI D3D11CreateDevice(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, void **, UINT *,
							void **);

int main(void)
{
	static const UINT levels[] = {0xb000, 0xa100, 0xa000, 0x9300};
	static const UINT flags[] = {0, 0x20};
	static const GUID IID_Factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
	static const GUID IID_D3D10Device1 = {0x9b7e4c8f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
	static const GUID IID_D3D10Device = {0x9b7e4c0f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
	typedef HRESULT(WINAPI * CF)(const GUID *, void **);
	HMODULE m = LoadLibraryW(L"dxgi.dll");
	CF cf = m ? (CF)GetProcAddress(m, "CreateDXGIFactory1") : 0;
	void *f = 0, *ad = 0;
	UINT i, j;
	HRESULT hr = cf ? cf(&IID_Factory1, &f) : (HRESULT)0x80004005;
	printf("CreateDXGIFactory1 hr=0x%x\n", (UINT)hr);
	if (f && !VT(f, 7, HRESULT(STDM *)(void *, UINT, void **))(f, 0, &ad)) {
		long long ver = 0;
		hr = VT(ad, 9, HRESULT(STDM *)(void *, const GUID *, long long *))(ad, &IID_D3D10Device1, &ver);
		printf("CheckInterfaceSupport(ID3D10Device1) hr=0x%x umd %x\n", (UINT)hr, (UINT)(ver >> 32));
		hr = VT(ad, 9, HRESULT(STDM *)(void *, const GUID *, long long *))(ad, &IID_D3D10Device, &ver);
		printf("CheckInterfaceSupport(ID3D10Device) hr=0x%x umd %x\n", (UINT)hr, (UINT)(ver >> 32));
		for (j = 0; j < sizeof(flags) / sizeof(flags[0]); j++)
			for (i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
				void *dev = 0, *ctx = 0;
				UINT fl = 0;
				hr = D3D11CreateDevice(ad, 0, 0, flags[j], &levels[i], 1, 7, &dev, &fl, &ctx);
				printf("adapter 0: level %x flags 0x%x -> hr=0x%x fl=%x\n", levels[i], flags[j], (UINT)hr, fl);
				if (ctx)
					VT(ctx, 2, ULONG(STDM *)(void *))(ctx);
				if (dev)
					VT(dev, 2, ULONG(STDM *)(void *))(dev);
			}
	}
	exit(0);
}
void mainCRTStartup(void) { exit(main()); }
