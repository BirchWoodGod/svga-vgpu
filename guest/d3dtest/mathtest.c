/* D3D9 shader math semantics probe for the guest. Each case is a few lines of
 * vs_3_0 / ps_3_0 assembly (assembled at run time with D3DXAssembleShader
 * from a d3dx9_42.dll, e.g. the one Unigine ships) that leaves r0.x = 0.5
 * under D3D9 rules (rsq/log of |x|, 0 * inf = 0 in mul/mad/dp3), and draws
 * one strip with that value; the read-back byte is 0x80 when the rules hold
 * (NaN usually comes back as 00). Each case runs once in the vertex shader
 * and once in the pixel shader. Prints to stdout.
 *   mathtest32.exe [path\to\d3dx9_42.dll] */
#include "common.h"

typedef struct { UINT W, H, Fmt, Count, MS; DWORD MSQ, Swap; HWND Wnd; BOOL Windowed, AutoDS; UINT DSFmt; DWORD Flags; UINT Rate, Interval; } PP;
typedef struct { INT Pitch; void *Bits; } LOCKED;
typedef struct { float x, y, z, w; } VTX;
typedef HRESULT(STDM *PFN_RELEASE)(void *);
#define RELEASE(o) do { if (o) VT(o, 2, PFN_RELEASE)(o); (o) = 0; } while (0)
typedef HRESULT(WINAPI *PFN_ASM)(const char *, UINT, const void *, void *, DWORD, void **, void **);

__declspec(dllimport) void *WINAPI Direct3DCreate9(UINT);
__declspec(dllimport) WCHAR **WINAPI CommandLineToArgvW(const WCHAR *, int *);
__declspec(dllimport) WCHAR *WINAPI GetCommandLineW(void);

static const struct { const char *name, *code; } cases[] = {
	{"mul 0*rcp(0) +0.5", "rcp r1.x, c0.x\nmul r0.x, c0.x, r1.x\nadd r0.x, r0.x, c0.y\n"},
	{"mad 0*rcp(0)+0.5", "rcp r1.x, c0.x\nmad r0.x, c0.x, r1.x, c0.y\n"},
	{"dp3 (inf,0,0).(0,0,0) +0.5", "rcp r1.x, c0.x\nmov r1.yz, c0.x\ndp3 r0.x, r1, c0.x\nadd r0.x, r0.x, c0.y\n"},
	{"rsq(-4)", "rsq r0.x, c0.z\n"},
	{"log(-4)/4", "log r0.x, c0.z\nmul r0.x, r0.x, c1.x\n"},
	{"exp(-1)", "exp r0.x, -c0.w\n"},
	{"Unigine fog guard at 0",
	 "exp r5.x, -c0.x\nmov r5.x, -r5.x\nadd r5.z, r5.x, c0.w\nrcp r5.w, c0.x\nmul r5.z, r5.z, r5.w\n"
	 "mul r5.z, c0.y, r5.z\nadd r6, r5.z, -c0.y\nmov r4.w, c1.z\nmad r0.x, r4.w, r6.x, c0.y\n"},
	{"mov_sat(NaN)+0.5", "rcp r1.x, c0.x\nmul r1.x, r1.x, c0.x\nmov_sat r0.x, r1.x\nadd r0.x, r0.x, c0.y\n"},
};
#define NC ((int)(sizeof(cases) / sizeof(cases[0])))
#define DEFS "def c0, 0, 0.5, -4, 1\ndef c1, 0.25, 0.01, 0, 0\n"

static void *assemble(void *dev, PFN_ASM as, const char *head, const char *body, const char *tail, int pixel)
{
	char src[2048];
	int n = 0;
	for (const char *p = head; *p; p++) src[n++] = *p;
	for (const char *p = DEFS; *p; p++) src[n++] = *p;
	for (const char *p = body; *p; p++) src[n++] = *p;
	for (const char *p = tail; *p; p++) src[n++] = *p;
	src[n] = 0;
	void *buf = 0, *err = 0, *sh = 0;
	HRESULT hr = as(src, n, 0, 0, 0, &buf, &err);
	if (hr) {
		printf("assemble failed hr=0x%x: %s\n", (UINT)hr, err ? (char *)VT(err, 3, void *(STDM *)(void *))(err) : "");
		return 0;
	}
	const DWORD *code = VT(buf, 3, const DWORD *(STDM *)(void *))(buf);
	hr = VT(dev, pixel ? 106 : 91, HRESULT(STDM *)(void *, const DWORD *, void **))(dev, code, &sh);
	if (hr)
		printf("Create%sShader failed hr=0x%x\n", pixel ? "Pixel" : "Vertex", (UINT)hr);
	RELEASE(buf);
	return sh;
}

int main(void)
{
	void *d3d = Direct3DCreate9(32), *dev = 0, *bb = 0, *sys = 0, *vs[NC][2] = {{0}}, *ps[NC][2] = {{0}};
	PP pp = {0};
	HRESULT hr;
	int argc = 0;
	WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	HMODULE dx = LoadLibraryW(argc > 1 ? argv[1] : L"d3dx9_42.dll");
	PFN_ASM as = dx ? (PFN_ASM)GetProcAddress(dx, "D3DXAssembleShader") : 0;

	printf("mathtest (%d-bit)\n", (int)sizeof(void *) * 8);
	if (!d3d || !as) {
		printf("no d3d9 or no D3DXAssembleShader (pass the path of a d3dx9_42.dll)\n");
		exit(1);
	}
	HWND wnd = make_window(L"mathtest", 640, 480);
	pp.W = 640, pp.H = 480, pp.Fmt = 22, pp.Count = 1, pp.Swap = 1, pp.Wnd = wnd, pp.Windowed = 1, pp.Interval = 0x80000000;
	hr = VT(d3d, 16, HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, PP *, void **))(d3d, 0, 1, wnd, 0x40, &pp, &dev);
	printf("CreateDevice: hr=0x%x\n", (UINT)hr);
	if (hr)
		exit(2);
	for (int i = 0; i < NC; i++) {
		/* [i][0]: computed in the vertex shader; [i][1]: in the pixel shader */
		vs[i][0] = assemble(dev, as, "vs_3_0\ndcl_position v0\ndcl_position o0\ndcl_texcoord0 o1\n", cases[i].code,
				    "mov o0, v0\nmov o1, r0.x\n", 0);
		ps[i][0] = assemble(dev, as, "ps_3_0\ndcl_texcoord0 v0\n", "", "mov oC0, v0\n", 1);
		vs[i][1] = assemble(dev, as, "vs_3_0\ndcl_position v0\ndcl_position o0\ndcl_texcoord0 o1\n", "",
				    "mov o0, v0\nmov o1, v0\n", 0);
		ps[i][1] = assemble(dev, as, "ps_3_0\ndcl_texcoord0 v0\n", cases[i].code, "mov oC0, r0.x\n", 1);
	}

	DWORD t0 = GetTickCount();
	while (GetTickCount() - t0 < 6000) {
		pump();
		VT(dev, 43, HRESULT(STDM *)(void *, DWORD, void *, DWORD, DWORD, float, DWORD))(dev, 0, 0, 1, 0xff7f007f, 1.0f, 0);
		VT(dev, 41, HRESULT(STDM *)(void *))(dev);
		VT(dev, 89, HRESULT(STDM *)(void *, DWORD))(dev, 0x4002); /* XYZW */
		VT(dev, 57, HRESULT(STDM *)(void *, UINT, DWORD))(dev, 22, 1);
		for (int i = 0; i < NC; i++)
			for (int s = 0; s < 2; s++) {
				if (!vs[i][s] || !ps[i][s])
					continue;
				float y0 = 1.0f - 2.0f * i / NC, y1 = 1.0f - 2.0f * (i + 1) / NC, x0 = s ? 0 : -1, x1 = s ? 1 : 0;
				VTX q[4] = {{x0, y0, 0.5f, 1}, {x1, y0, 0.5f, 1}, {x0, y1, 0.5f, 1}, {x1, y1, 0.5f, 1}};
				VT(dev, 92, HRESULT(STDM *)(void *, void *))(dev, vs[i][s]);
				VT(dev, 107, HRESULT(STDM *)(void *, void *))(dev, ps[i][s]);
				VT(dev, 83, HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))(dev, 5, 2, q, sizeof(VTX));
			}
		VT(dev, 42, HRESULT(STDM *)(void *))(dev);
		if (GetTickCount() - t0 > 5000 && !bb) {
			hr = VT(dev, 18, HRESULT(STDM *)(void *, UINT, UINT, UINT, void **))(dev, 0, 0, 0, &bb);
			hr |= VT(dev, 36, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, void **, void *))(dev, 640, 480, 22, 2, &sys, 0);
			hr |= VT(dev, 32, HRESULT(STDM *)(void *, void *, void *))(dev, bb, sys);
			LOCKED lr;
			if (!hr && !VT(sys, 13, HRESULT(STDM *)(void *, LOCKED *, void *, DWORD))(sys, &lr, 0, 0x10)) {
				for (int i = 0; i < NC; i++) {
					int y = (int)((i + 0.5f) * 480 / NC);
					DWORD v = *(DWORD *)((char *)lr.Bits + y * lr.Pitch + 160 * 4) >> 16 & 0xff;
					DWORD p = *(DWORD *)((char *)lr.Bits + y * lr.Pitch + 480 * 4) >> 16 & 0xff;
					printf("  %-28s VS %02x %-4s  PS %02x %s\n", cases[i].name, v, v == 0x80 ? "OK" : "DIFF", p,
					       p == 0x80 ? "OK" : "DIFF");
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
