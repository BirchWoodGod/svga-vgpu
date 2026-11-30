/* umdprobe64.dll: a logging pass-through for the D3D10/11 user-mode driver
 * slots (UserModeDriverName entries 2 and 3). Logs every OpenAdapter* call
 * the runtimes make, with the interface/version they ask for and the
 * real driver's HRESULT, to C:\ProgramData\win7ext\umdprobe.log.
 * Target: HKLM\SOFTWARE\win7ext\umdprobe "Target" (REG_SZ, full path). */
#include "common.h"

typedef void *HKEY;
__declspec(dllimport) long WINAPI RegOpenKeyExW(HKEY, const WCHAR *, UINT, UINT, HKEY *);
__declspec(dllimport) long WINAPI RegQueryValueExW(HKEY, const WCHAR *, UINT *, UINT *, void *, UINT *);
__declspec(dllimport) long WINAPI RegCloseKey(HKEY);
__declspec(dllimport) HANDLE WINAPI CreateFileW(const WCHAR *, UINT, UINT, void *, UINT, UINT, HANDLE);
__declspec(dllimport) BOOL WINAPI WriteFile(HANDLE, const void *, UINT, UINT *, void *);
__declspec(dllimport) BOOL WINAPI CloseHandle(HANDLE);
__declspec(dllimport) UINT WINAPI GetCurrentProcessId(void);
__declspec(dllimport) int __cdecl _snprintf(char *, SIZE_T, const char *, ...);
__declspec(dllimport) UINT WINAPI GetModuleFileNameW(HMODULE, WCHAR *, UINT);

#define HKLM ((HKEY)(__INTPTR_TYPE__)(int)0x80000002)

static void logf(const char *fmt, const char *s, UINT a, UINT b)
{
	char buf[400], exe[200];
	WCHAR w[260];
	UINT n, i, done;
	HANDLE f;

	w[0] = 0;
	GetModuleFileNameW(0, w, 260);
	for (i = 0; w[i] && i < 199; i++)
		exe[i] = w[i] < 128 ? (char)w[i] : '?';
	exe[i] = 0;
	n = (UINT)_snprintf(buf, sizeof(buf), "[%u %s] ", GetCurrentProcessId(), exe);
	n += (UINT)_snprintf(buf + n, sizeof(buf) - n - 2, fmt, s ? s : "", a, b);
	buf[n++] = '\r';
	buf[n++] = '\n';
	f = CreateFileW(L"C:\\ProgramData\\win7ext\\umdprobe.log", 4 /* FILE_APPEND_DATA */, 3, 0, 4 /* OPEN_ALWAYS */, 0, 0);
	if (f == (HANDLE)(__INTPTR_TYPE__)-1)
		return;
	WriteFile(f, buf, n, &done, 0);
	CloseHandle(f);
}

static HMODULE real(void)
{
	static HMODULE m;
	WCHAR path[400];
	HKEY k;
	if (m)
		return m;
	path[0] = 0;
	if (RegOpenKeyExW(HKLM, L"SOFTWARE\\win7ext\\umdprobe", 0, 0x0101, &k) == 0) {
		UINT type, size = sizeof(path) - 2;
		if (RegQueryValueExW(k, L"Target", 0, &type, path, &size) == 0 && type == 1)
			path[size / 2] = 0;
		else
			path[0] = 0;
		RegCloseKey(k);
	}
	m = path[0] ? LoadLibraryW(path) : 0;
	logf("load real driver: %s", m ? "ok" : "FAILED", 0, 0);
	return m;
}

/* D3D10DDIARG_OPENADAPTER: hRTAdapter, hAdapter, Interface, Version, ... */
typedef struct { void *hRT, *h; UINT Interface, Version; } OPENARG10;
typedef HRESULT(WINAPI *OPEN)(void *);

static HRESULT forward(const char *name, void *arg, int is10)
{
	HMODULE m = real();
	OPEN f = m ? (OPEN)GetProcAddress(m, name) : 0;
	OPENARG10 *a = arg;
	HRESULT hr;
	if (!f) {
		logf("missing export %s", name, 0, 0);
		return (HRESULT)0x80004005;
	}
	if (is10)
		logf("call %s Interface=0x%x Version=0x%x", name, a->Interface, a->Version);
	else
		logf("call %s", name, 0, 0);
	hr = f(arg);
	logf("%s -> hr=0x%x", name, (UINT)hr, 0);
	return hr;
}

/* D3D10_2DDI_ADAPTERFUNCS: CalcPrivateDeviceSize, CreateDevice, CloseAdapter,
 * GetSupportedVersions, GetCaps. Wrapped to log what the driver reports. */
typedef HRESULT(WINAPI *GETVERSIONS)(void *, UINT *, unsigned long long *);
typedef HRESULT(WINAPI *GETCAPS)(void *, const UINT *);
typedef struct { UINT Type; void *pInfo; void *pData; UINT DataSize; } GETCAPSARG;
static GETVERSIONS real_versions;
static GETCAPS real_caps;

static HRESULT WINAPI my_versions(void *h, UINT *n, unsigned long long *v)
{
	HRESULT hr = real_versions(h, n, v);
	logf("GetSupportedVersions%s -> hr=0x%x count=%u", "", (UINT)hr, n ? *n : 0);
	if (!hr && n && v)
		for (UINT i = 0; i < *n && i < 32; i++) {
			char t[40];
			_snprintf(t, sizeof(t), "%08x%08x", (UINT)(v[i] >> 32), (UINT)v[i]);
			logf("  version 0x%s (entry %u)", t, i, 0);
		}
	return hr;
}

static HRESULT WINAPI my_caps(void *h, const UINT *argp)
{
	const GETCAPSARG *a = (const GETCAPSARG *)argp;
	HRESULT hr = real_caps(h, argp);
	UINT first = 0;
	if (!hr && a->pData && a->DataSize >= 4)
		first = *(UINT *)a->pData;
	logf("GetCaps%s type=%u -> hr=0x%x", "", a->Type, (UINT)hr);
	if (first)
		logf("%s  type %u data[0]=0x%x (130 = 3DPIPELINESUPPORT: bit0 10_0, bit1 10_1, bit2 11_0, bit3 11_1)", "", a->Type, first);
	return hr;
}

static void wrap(void *arg)
{
	void **funcs = *(void ***)((char *)arg + 32);
	if (!funcs)
		return;
	if (funcs[3] != (void *)my_versions) {
		real_versions = (GETVERSIONS)funcs[3];
		funcs[3] = (void *)my_versions;
	}
	if (funcs[4] != (void *)my_caps) {
		real_caps = (GETCAPS)funcs[4];
		funcs[4] = (void *)my_caps;
	}
}

HRESULT WINAPI OpenAdapter(void *a) { return forward("OpenAdapter", a, 0); }
HRESULT WINAPI OpenAdapter10(void *a) { return forward("OpenAdapter10", a, 1); }
HRESULT WINAPI OpenAdapter10_2(void *a)
{
	HRESULT hr = forward("OpenAdapter10_2", a, 1);
	if (!hr)
		wrap(a);
	return hr;
}
HRESULT WINAPI OpenAdapter12(void *a) { return forward("OpenAdapter12", a, 1); }

int WINAPI DllMain(HANDLE i, UINT r, void *p) { return 1; }
