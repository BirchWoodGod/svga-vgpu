/* Which D3D11CreateDevice flags does the driver pass? Windows 11's DWM uses
 * 0xa9 (+0x1000) with feature levels 12_1..9_1; print the result of each. */
#include "common.h"

__declspec(dllimport) HRESULT WINAPI D3D11CreateDevice(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, void **, UINT *,
							void **);

int main(void)
{
	static const UINT levels[] = {0xc100, 0xc000, 0xb100, 0xb000, 0xa100, 0xa000, 0x9300, 0x9200, 0x9100};
	static const UINT flags[] = {0, 0x1, 0x8, 0x20, 0x80, 0x29, 0xa9, 0x1000, 0x10a9, 0x800, 0x100};
	UINT i, j;
	for (j = 0; j < 3; j++) {
		const UINT *lv = j == 0 ? levels : j == 1 ? levels + 2 : levels + 3;
		UINT n = j == 0 ? 9 : j == 1 ? 7 : 6;
		for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
			void *dev = 0, *ctx = 0;
			UINT fl = 0;
			HRESULT hr = D3D11CreateDevice(0, 1, 0, flags[i], lv, n, 7, &dev, &fl, &ctx);
			printf("levels from %x (%u): flags 0x%x -> hr=0x%x fl=%x\n", lv[0], n, flags[i], (UINT)hr, fl);
			if (ctx)
				VT(ctx, 2, ULONG(STDM *)(void *))(ctx);
			if (dev)
				VT(dev, 2, ULONG(STDM *)(void *))(dev);
		}
	}
	{
		/* as DWM does it: an explicit adapter, driver type UNKNOWN */
		static const GUID IID_Factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
		typedef HRESULT(WINAPI * CF)(const GUID *, void **);
		HMODULE m = LoadLibraryW(L"dxgi.dll");
		CF cf = m ? (CF)GetProcAddress(m, "CreateDXGIFactory1") : 0;
		void *f = 0, *ad = 0;
		HRESULT hr = cf ? cf(&IID_Factory1, &f) : (HRESULT)0x80004005;
		printf("CreateDXGIFactory1 hr=0x%x\n", (UINT)hr);
		if (f && !VT(f, 7, HRESULT(STDM *)(void *, UINT, void **))(f, 0, &ad)) {
			for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
				void *dev = 0, *ctx = 0;
				UINT fl = 0;
				hr = D3D11CreateDevice(ad, 0, 0, flags[i], levels, 9, 7, &dev, &fl, &ctx);
				printf("adapter 0, UNKNOWN: flags 0x%x -> hr=0x%x fl=%x\n", flags[i], (UINT)hr, fl);
				if (ctx)
					VT(ctx, 2, ULONG(STDM *)(void *))(ctx);
				if (dev)
					VT(dev, 2, ULONG(STDM *)(void *))(dev);
			}
		}
	}
	exit(0);
}
void mainCRTStartup(void) { exit(main()); }
