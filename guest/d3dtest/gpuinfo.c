/* What the kernel tells the D3D runtimes about each adapter, and what
 * happens when D3D11 is asked for feature level 10_0+ only:
 *   - D3DKMTQueryAdapterInfo: UMD file names for DX9/10/11/12, adapter
 *     type flags, WDDM version, registry strings
 *   - LoadLibrary of the DX10/DX11 UMDs and their OpenAdapter* exports
 *   - D3D11CreateDevice(HARDWARE, 11_1..10_0) HRESULT
 *   - modules loaded in this process afterwards (which UMD the runtime used) */
#include "common.h"

typedef struct { DWORD lo; int hi; } LUID;
typedef struct { UINT hAdapter; LUID Luid; ULONG NumOfSources; BOOL Precise; } ADAPTERINFO;
typedef struct { ULONG NumAdapters; ADAPTERINFO *pAdapters; } ENUMADAPTERS2;
typedef struct { UINT hAdapter; UINT Type; void *pData; UINT Size; } QUERYADAPTERINFO;
typedef struct { UINT Version; WCHAR Name[260]; } UMDFILENAMEINFO;
typedef struct { WCHAR Adapter[260], Bios[260], Dac[260], Chip[260]; } REGINFO;
typedef struct {
	DWORD dwSize, th32ModuleID, th32ProcessID, GlblcntUsage, ProccntUsage;
	BYTE *modBaseAddr;
	DWORD modBaseSize;
	HMODULE hModule;
	WCHAR szModule[256];
	WCHAR szExePath[260];
} MODULEENTRY32W;

__declspec(dllimport) int WINAPI D3DKMTEnumAdapters2(ENUMADAPTERS2 *);
__declspec(dllimport) int WINAPI D3DKMTQueryAdapterInfo(QUERYADAPTERINFO *);
__declspec(dllimport) HANDLE WINAPI CreateToolhelp32Snapshot(DWORD, DWORD);
__declspec(dllimport) BOOL WINAPI Module32FirstW(HANDLE, MODULEENTRY32W *);
__declspec(dllimport) BOOL WINAPI Module32NextW(HANDLE, MODULEENTRY32W *);
__declspec(dllimport) DWORD WINAPI GetLastError(void);
__declspec(dllimport) HRESULT WINAPI D3D11CreateDevice(void *, UINT, HMODULE, UINT, const UINT *, UINT, UINT, void **, UINT *,
						      void **);

static void wprint(const WCHAR *w)
{
	char b[300];
	int i = 0;
	for (; w[i] && i < 299; i++)
		b[i] = w[i] < 128 ? (char)w[i] : '?';
	b[i] = 0;
	printf("%s", b);
}

static int query(UINT h, UINT type, void *p, UINT size)
{
	QUERYADAPTERINFO q = {h, type, p, size};
	return D3DKMTQueryAdapterInfo(&q);
}

static void try_umd(const WCHAR *path)
{
	static const char *exports[] = {"OpenAdapter", "OpenAdapter10", "OpenAdapter10_2", "OpenAdapter12"};
	HMODULE m = LoadLibraryW(path);
	printf("    LoadLibrary: %s", m ? "ok" : "FAILED");
	if (!m) {
		printf(" (error %u)\n", GetLastError());
		return;
	}
	for (unsigned i = 0; i < 4; i++)
		printf(" %s=%s", exports[i], GetProcAddress(m, exports[i]) ? "yes" : "no");
	printf("\n");
}

int main(void)
{
	ADAPTERINFO ai[16];
	ENUMADAPTERS2 e = {16, ai};
	int st = D3DKMTEnumAdapters2(&e);

	printf("gpuinfo (%d-bit)\nD3DKMTEnumAdapters2: status=0x%x adapters=%u\n", (int)sizeof(void *) * 8, st, e.NumAdapters);
	for (ULONG a = 0; !st && a < e.NumAdapters; a++) {
		UINT h = ai[a].hAdapter, type = 0, ver = 0;
		static REGINFO reg;
		printf("adapter %u: handle=0x%x luid=%x:%x sources=%u\n", a, h, ai[a].Luid.hi, ai[a].Luid.lo, ai[a].NumOfSources);
		if (!query(h, 8, &reg, sizeof(reg))) {
			printf("  registry: ");
			wprint(reg.Adapter);
			printf(" / chip ");
			wprint(reg.Chip);
			printf("\n");
		}
		st = query(h, 15, &type, 4);
		printf("  adapter type: status=0x%x value=0x%x (render=%u display=%u software=%u post=%u)\n", st, type, type & 1,
		       (type >> 1) & 1, (type >> 2) & 1, (type >> 3) & 1);
		st = query(h, 13, &ver, 4);
		printf("  driver version (WDDM): status=0x%x %u\n", st, ver);
		for (UINT v = 0; v < 4; v++) {
			static UMDFILENAMEINFO u;
			u.Version = v;
			u.Name[0] = 0;
			st = query(h, 1, &u, sizeof(u));
			printf("  UMD name DX%s: status=0x%x ", v == 0 ? "9" : v == 1 ? "10" : v == 2 ? "11" : "12", st);
			wprint(u.Name);
			printf("\n");
			if (!st && u.Name[0] && v >= 1 && v <= 2)
				try_umd(u.Name);
		}
		st = 0;
	}

	static const UINT levels[] = {0xb100, 0xb000, 0xa100, 0xa000};
	void *dev = 0, *ctx = 0;
	UINT fl = 0;
	HRESULT hr = D3D11CreateDevice(0, 1, 0, 0, levels, 4, 7, &dev, &fl, &ctx);
	if (hr == (HRESULT)0x80070057) /* E_INVALIDARG: runtime without 11_1 */
		hr = D3D11CreateDevice(0, 1, 0, 0, levels + 1, 3, 7, &dev, &fl, &ctx);
	printf("D3D11CreateDevice(HARDWARE, 11_1..10_0): hr=0x%x feature level=%x\n", (UINT)hr, fl);
	hr = D3D11CreateDevice(0, 1, 0, 0, 0, 0, 7, &dev, &fl, &ctx);
	printf("D3D11CreateDevice(HARDWARE, default levels): hr=0x%x feature level=%x\n", (UINT)hr, fl);

	HANDLE snap = CreateToolhelp32Snapshot(0x8 /* TH32CS_SNAPMODULE */, 0);
	static MODULEENTRY32W me;
	me.dwSize = sizeof(me);
	printf("modules:");
	if (snap != (HANDLE)(__INTPTR_TYPE__)-1 && Module32FirstW(snap, &me)) {
		do {
			WCHAR *n = me.szModule;
			if ((n[0] | 32) == 'v' || (n[0] | 32) == 'd' || (n[0] | 32) == 'w' || (n[0] | 32) == 'u') { /* vm3d*, d3d*, dxgi*, w7x*, umdprobe */
				printf(" ");
				wprint(n);
			}
		} while (Module32NextW(snap, &me));
	}
	printf("\n");
	exit(0);
}

void mainCRTStartup(void) { exit(main()); }
