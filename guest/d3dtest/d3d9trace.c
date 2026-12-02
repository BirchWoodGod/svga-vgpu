/* d3d9trace: diagnostic D3D9 proxy (32-bit). Put it next to a program as
 * d3d9.dll; it loads the system d3d9.dll, patches the device vtable and
 * writes one frame of draw calls to d3d9trace.txt in the current directory:
 * per draw the shaders (hash), render target / depth formats, viewport,
 * a set of render states, bound textures (type, format, size) with their
 * sampler states, and vertex/pixel shader constants c0-c31 / c0-c15; at the
 * end the bytecode of every shader used, as hex. The frame is the first one
 * presented D3D9TRACE_MS milliseconds (default 45000) after CreateDevice.
 *
 * D3D9TRACE_PS_PATCH=<hash>:<file>: replace that pixel shader at creation by
 * the D3DX-assembled source in <file> (needs d3dx9_42.dll next to the program),
 * D3D9TRACE_VS_PATCH likewise for a vertex shader. For bisecting a shader's
 * inputs/outputs. Diagnostic only, not for normal use. */
#include "common.h"

__declspec(dllimport) BOOL WINAPI VirtualProtect(void *, SIZE_T, DWORD, DWORD *);
__declspec(dllimport) DWORD WINAPI GetEnvironmentVariableA(const char *, char *, DWORD);
__declspec(dllimport) HANDLE WINAPI CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
__declspec(dllimport) HANDLE WINAPI CreateFileA(const char *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
__declspec(dllimport) BOOL WINAPI ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
__declspec(dllimport) BOOL WINAPI WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
__declspec(dllimport) BOOL WINAPI CloseHandle(HANDLE);
__declspec(dllimport) int _snprintf(char *, SIZE_T, const char *, ...);
__declspec(dllimport) void *malloc(SIZE_T);
__declspec(dllimport) void *memcpy(void *, const void *, SIZE_T);
__declspec(dllimport) int atoi(const char *);
__declspec(dllimport) unsigned long strtoul(const char *, char **, int);

typedef HRESULT(STDM *PFN)();
static HANDLE logf = (HANDLE)-1;
static char lbuf[4096];
#define LOG(...) do { int n_ = _snprintf(lbuf, sizeof(lbuf), __VA_ARGS__); DWORD w_; if (n_ > 0 && logf != (HANDLE)-1) WriteFile(logf, lbuf, n_, &w_, 0); } while (0)

/* shader table: object -> bytecode copy + hash */
#define MAXSH 8192
static struct sh { void *obj; DWORD hash, len, used; DWORD *code; int pixel; } shs[MAXSH];
static int nsh;
static void *cur_vs, *cur_ps;
static DWORD t_create, capture_ms = 45000;
static int state; /* 0 waiting, 1 capturing, 2 done */
static int draws;

static PFN real_CreateDevice, real_Present, real_CreateVS, real_CreatePS, real_SetVS, real_SetPS, real_DP, real_DIP,
	real_DPUP, real_DIPUP, real_Clear, real_SetRT;

static DWORD fnv(const DWORD *c, DWORD len)
{
	DWORD h = 2166136261u;
	for (DWORD i = 0; i < len * 4; i++)
		h = (h ^ ((const BYTE *)c)[i]) * 16777619u;
	return h;
}
static DWORD code_len(const DWORD *c)
{
	DWORD n = 1;
	while (c[n] != 0x0000FFFF)
		n++;
	return n + 1;
}
static struct sh *find(void *obj)
{
	for (int i = nsh - 1; i >= 0; i--) /* newest first: addresses get reused */
		if (shs[i].obj == obj)
			return &shs[i];
	return 0;
}

/* optional replacement shaders */
typedef HRESULT(WINAPI *PFN_ASM)(const char *, UINT, const void *, void *, DWORD, void **, void **);
static DWORD patch_hash[2];
static DWORD *patch_code[2];
static void load_patch(int pixel)
{
	char v[300], src[16384];
	if (!GetEnvironmentVariableA(pixel ? "D3D9TRACE_PS_PATCH" : "D3D9TRACE_VS_PATCH", v, sizeof(v)))
		return;
	char *colon = v;
	while (*colon && *colon != ':')
		colon++;
	if (!*colon)
		return;
	*colon = 0;
	patch_hash[pixel] = strtoul(v, 0, 16);
	HANDLE f = CreateFileA(colon + 1, 0x80000000, 1, 0, 3, 0, 0);
	DWORD n = 0;
	if (f == (HANDLE)-1 || !ReadFile(f, src, sizeof(src) - 1, &n, 0)) {
		LOG("patch: cannot read %s\n", colon + 1);
		return;
	}
	CloseHandle(f);
	src[n] = 0;
	HMODULE dx = LoadLibraryW(L"d3dx9_42.dll");
	PFN_ASM as = dx ? (PFN_ASM)GetProcAddress(dx, "D3DXAssembleShader") : 0;
	void *buf = 0, *err = 0;
	HRESULT hr = as ? as(src, n, 0, 0, 0, &buf, &err) : -1;
	if (hr) {
		LOG("patch: assemble %s failed hr=0x%x %s\n", colon + 1, (UINT)hr,
		    err ? (char *)VT(err, 3, void *(STDM *)(void *))(err) : "");
		return;
	}
	const DWORD *c = VT(buf, 3, const DWORD *(STDM *)(void *))(buf);
	DWORD len = code_len(c);
	patch_code[pixel] = malloc(len * 4);
	memcpy(patch_code[pixel], c, len * 4);
	LOG("patch: %s shader %08x <- %s (%u tokens)\n", pixel ? "pixel" : "vertex", patch_hash[pixel], colon + 1, len);
}

static HRESULT create_shader(int pixel, void *dev, const DWORD *code, void **out)
{
	DWORD len = code_len(code), h = fnv(code, len);
	const DWORD *use = code;
	if (patch_code[pixel] && h == patch_hash[pixel]) {
		use = patch_code[pixel];
		LOG("patch: replaced %s shader %08x\n", pixel ? "pixel" : "vertex", h);
	}
	HRESULT hr = ((HRESULT(STDM *)(void *, const DWORD *, void **))(pixel ? real_CreatePS : real_CreateVS))(dev, use, out);
	if (!hr && nsh < MAXSH) {
		struct sh *s = &shs[nsh++];
		s->obj = *out, s->hash = h, s->len = len, s->pixel = pixel, s->used = 0;
		s->code = malloc(len * 4);
		memcpy(s->code, code, len * 4);
	}
	return hr;
}
static HRESULT STDM hk_CreateVS(void *dev, const DWORD *code, void **out) { return create_shader(0, dev, code, out); }
static HRESULT STDM hk_CreatePS(void *dev, const DWORD *code, void **out) { return create_shader(1, dev, code, out); }
static HRESULT STDM hk_SetVS(void *dev, void *s) { cur_vs = s; return ((HRESULT(STDM *)(void *, void *))real_SetVS)(dev, s); }
static HRESULT STDM hk_SetPS(void *dev, void *s) { cur_ps = s; return ((HRESULT(STDM *)(void *, void *))real_SetPS)(dev, s); }

typedef struct { UINT Format, Type; DWORD Usage; UINT Pool, MS; DWORD MSQ; UINT W, H; } SDESC;
typedef struct { UINT Format, Type; DWORD Usage; UINT Pool, W, H, D; } VDESC;
typedef struct { DWORD X, Y, W, H; float MinZ, MaxZ; } VP;
typedef struct { INT Pitch; void *Bits; } LOCKED;

static const char *rsname[] = {[7] = "ZENABLE", [8] = "FILL", [14] = "ZWRITE", [15] = "ATEST", [19] = "SRCBLEND",
			       [20] = "DSTBLEND", [22] = "CULL", [23] = "ZFUNC", [24] = "AREF", [25] = "AFUNC",
			       [27] = "BLEND", [28] = "FOG", [52] = "STENCIL", [136] = "CLIPPING", [152] = "CLIPPLANES",
			       [168] = "CWRITE", [171] = "BLENDOP", [174] = "SCISSOR", [175] = "SLOPEBIAS",
			       [185] = "ADAPTIVETESS_Y", [194] = "SRGBWRITE", [195] = "DEPTHBIAS", [206] = "SEPALPHA",
			       [207] = "SRCBLENDA", [208] = "DSTBLENDA", [209] = "BLENDOPA", [190] = "CWRITE1"};

static void surf_desc(const char *what, void *s) /* consumes a reference to s */
{
	if (!s) {
		LOG(" %s=none", what);
		return;
	}
	SDESC d;
	VT(s, 12, HRESULT(STDM *)(void *, SDESC *))(s, &d);
	LOG(" %s=%p fmt=%u %ux%u", what, s, d.Format, d.W, d.H);
	VT(s, 2, ULONG(STDM *)(void *))(s);
}

static void log_draw(void *dev, const char *kind, UINT a, UINT b, UINT n)
{
	struct sh *vs = find(cur_vs), *ps = find(cur_ps);
	for (int k = 0; k < 2; k++) {
		struct sh *s = k ? ps : vs;
		if (!s || s->used)
			continue;
		s->used = 1;
		LOG("shader %08x %s %u tokens:", s->hash, s->pixel ? "ps" : "vs", s->len);
		for (DWORD i = 0; i < s->len; i++)
			LOG(" %08x", s->code[i]);
		LOG("\n");
	}
	LOG("draw %d %s(%u,%u,%u) vs=%08x ps=%08x\n", draws++, kind, a, b, n, vs ? vs->hash : 0, ps ? ps->hash : 0);
	void *rt = 0, *ds = 0;
	VT(dev, 38, HRESULT(STDM *)(void *, DWORD, void **))(dev, 0, &rt);
	VT(dev, 40, HRESULT(STDM *)(void *, void **))(dev, &ds);
	LOG(" ");
	surf_desc("rt0", rt);
	surf_desc("ds", ds);
	for (int i = 1; i < 4; i++) {
		void *r = 0;
		if (!VT(dev, 38, HRESULT(STDM *)(void *, DWORD, void **))(dev, i, &r) && r) {
			char n[8] = {'r', 't', (char)('0' + i), 0};
			surf_desc(n, r);
		}
	}
	VP vp;
	VT(dev, 48, HRESULT(STDM *)(void *, VP *))(dev, &vp);
	LOG(" vp=%u,%u %ux%u z=%g..%g\n ", vp.X, vp.Y, vp.W, vp.H, vp.MinZ, vp.MaxZ);
	for (int i = 0; i < (int)(sizeof(rsname) / sizeof(rsname[0])); i++) {
		if (!rsname[i])
			continue;
		DWORD v = 0;
		VT(dev, 58, HRESULT(STDM *)(void *, UINT, DWORD *))(dev, i, &v);
		LOG(" %s=%x", rsname[i], v);
	}
	LOG("\n");
	static const UINT stages[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 257, 258, 259, 260};
	for (int i = 0; i < 20; i++) {
		void *t = 0;
		VT(dev, 64, HRESULT(STDM *)(void *, DWORD, void **))(dev, stages[i], &t);
		if (!t)
			continue;
		UINT type = VT(t, 10, UINT(STDM *)(void *))(t);
		DWORD lv = VT(t, 13, DWORD(STDM *)(void *))(t);
		if (type == 4) {
			VDESC d;
			VT(t, 17, HRESULT(STDM *)(void *, UINT, VDESC *))(t, 0, &d);
			LOG("  s%u: %p volume fmt=%u %ux%ux%u lv=%u usage=%x", stages[i], t, d.Format, d.W, d.H, d.D, lv, d.Usage);
		} else {
			SDESC d;
			VT(t, 17, HRESULT(STDM *)(void *, UINT, SDESC *))(t, 0, &d);
			LOG("  s%u: %p %s fmt=%u %ux%u lv=%u usage=%x", stages[i], t, type == 5 ? "cube" : "2d", d.Format, d.W, d.H, lv,
			    d.Usage);
		}
		LOG(" samp");
		for (UINT ss = 1; ss <= 13; ss++) {
			DWORD v = 0;
			VT(dev, 68, HRESULT(STDM *)(void *, DWORD, UINT, DWORD *))(dev, stages[i], ss, &v);
			LOG(" %x", v);
		}
		LOG("\n");
		VT(t, 2, ULONG(STDM *)(void *))(t);
	}
	float c[32 * 4];
	VT(dev, 95, HRESULT(STDM *)(void *, UINT, float *, UINT))(dev, 0, c, 32);
	for (int i = 0; i < 32; i++)
		LOG("  vc%d %g %g %g %g\n", i, c[i * 4], c[i * 4 + 1], c[i * 4 + 2], c[i * 4 + 3]);
	VT(dev, 110, HRESULT(STDM *)(void *, UINT, float *, UINT))(dev, 0, c, 16);
	for (int i = 0; i < 16; i++)
		LOG("  pc%d %g %g %g %g\n", i, c[i * 4], c[i * 4 + 1], c[i * 4 + 2], c[i * 4 + 3]);
}

/* After a draw: read render target 0 back and log a few pixels (fractions of
 * the size), for following one pixel through the frame. */
static float half2f(unsigned short h)
{
	unsigned e = h >> 10 & 31, m = h & 1023;
	float v;
	if (e == 31) /* printed as 1e+09 (inf) or 7.77778e+06 (NaN) */
		return m ? 7777777.0f : (h & 0x8000 ? -1e9f : 1e9f);
	v = e ? (1024 + m) / 1024.0f : m / 1024.0f;
	int ex = e ? (int)e - 15 : -14;
	while (ex > 0) v *= 2, ex--;
	while (ex < 0) v /= 2, ex++;
	return h & 0x8000 ? -v : v;
}
static void *rb_surf;
static SDESC rb_desc;
static void log_pixels(void *dev)
{
	static const float pts[][2] = {{0.5f, 0.04f}, {0.15f, 0.12f}, {0.85f, 0.12f}, {0.5f, 0.3f}, {0.5f, 0.7f}};
	void *rt = 0;
	SDESC d;
	if (VT(dev, 38, HRESULT(STDM *)(void *, DWORD, void **))(dev, 0, &rt) || !rt)
		return;
	VT(rt, 12, HRESULT(STDM *)(void *, SDESC *))(rt, &d);
	if (d.Format != 113 && d.Format != 21 && d.Format != 22) {
		VT(rt, 2, ULONG(STDM *)(void *))(rt);
		return;
	}
	if (!rb_surf || rb_desc.Format != d.Format || rb_desc.W != d.W || rb_desc.H != d.H) {
		if (rb_surf)
			VT(rb_surf, 2, ULONG(STDM *)(void *))(rb_surf);
		rb_surf = 0;
		VT(dev, 36, HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, void **, void *))(dev, d.W, d.H, d.Format, 2, &rb_surf, 0);
		rb_desc = d;
	}
	LOCKED l;
	if (rb_surf && !VT(dev, 32, HRESULT(STDM *)(void *, void *, void *))(dev, rt, rb_surf) &&
	    !VT(rb_surf, 13, HRESULT(STDM *)(void *, LOCKED *, void *, DWORD))(rb_surf, &l, 0, 0x10)) {
		LOG("  px");
		for (int i = 0; i < 5; i++) {
			UINT x = (UINT)(pts[i][0] * d.W), y = (UINT)(pts[i][1] * d.H);
			BYTE *p = (BYTE *)l.Bits + y * l.Pitch;
			if (d.Format == 113) {
				unsigned short *h = (unsigned short *)p + x * 4;
				LOG(" (%g %g %g %g)", half2f(h[0]), half2f(h[1]), half2f(h[2]), half2f(h[3]));
			} else
				LOG(" %08x", ((DWORD *)p)[x]);
		}
		LOG("\n");
		VT(rb_surf, 14, HRESULT(STDM *)(void *))(rb_surf);
	}
	VT(rt, 2, ULONG(STDM *)(void *))(rt);
}
static HRESULT STDM hk_DP(void *dev, UINT t, UINT s, UINT n)
{
	if (state == 1) log_draw(dev, "DP", t, s, n);
	HRESULT hr = ((HRESULT(STDM *)(void *, UINT, UINT, UINT))real_DP)(dev, t, s, n);
	if (state == 1) log_pixels(dev);
	return hr;
}
static HRESULT STDM hk_DIP(void *dev, UINT t, INT bv, UINT mi, UINT nv, UINT si, UINT pc)
{
	if (state == 1) log_draw(dev, "DIP", t, nv, pc);
	HRESULT hr = ((HRESULT(STDM *)(void *, UINT, INT, UINT, UINT, UINT, UINT))real_DIP)(dev, t, bv, mi, nv, si, pc);
	if (state == 1) log_pixels(dev);
	return hr;
}
static HRESULT STDM hk_DPUP(void *dev, UINT t, UINT n, const void *d, UINT st)
{
	if (state == 1) log_draw(dev, "DPUP", t, n, st);
	return ((HRESULT(STDM *)(void *, UINT, UINT, const void *, UINT))real_DPUP)(dev, t, n, d, st);
}
static HRESULT STDM hk_DIPUP(void *dev, UINT t, UINT mi, UINT nv, UINT pc, const void *i, UINT f, const void *d, UINT st)
{
	if (state == 1) log_draw(dev, "DIPUP", t, nv, pc);
	return ((HRESULT(STDM *)(void *, UINT, UINT, UINT, UINT, const void *, UINT, const void *, UINT))real_DIPUP)(
		dev, t, mi, nv, pc, i, f, d, st);
}
static HRESULT STDM hk_Clear(void *dev, DWORD n, const void *r, DWORD fl, DWORD col, float z, DWORD st)
{
	if (state == 1) {
		void *rt = 0;
		VT(dev, 38, HRESULT(STDM *)(void *, DWORD, void **))(dev, 0, &rt);
		LOG("clear rects=%u flags=%x color=%08x z=%g stencil=%u", n, fl, col, z, st);
		surf_desc("rt0", rt);
		LOG("\n");
	}
	HRESULT hr = ((HRESULT(STDM *)(void *, DWORD, const void *, DWORD, DWORD, float, DWORD))real_Clear)(dev, n, r, fl, col, z, st);
	if (state == 1) log_pixels(dev);
	return hr;
}
static HRESULT STDM hk_SetRT(void *dev, DWORD i, void *s)
{
	if (state == 1) {
		LOG("setrt %u", i);
		if (s) {
			VT(s, 1, ULONG(STDM *)(void *))(s);
			surf_desc("", s);
		}
		LOG("\n");
	}
	return ((HRESULT(STDM *)(void *, DWORD, void *))real_SetRT)(dev, i, s);
}
static void frame_boundary(void *dev);
static PFN real_SCPresent;
static void *the_dev;
static int in_present; /* device Present may forward to the swap chain's */
static HRESULT STDM hk_SCPresent(void *sc, const void *a, const void *b, HWND w, const void *r, DWORD fl)
{
	if (!in_present)
		frame_boundary(the_dev);
	return ((HRESULT(STDM *)(void *, const void *, const void *, HWND, const void *, DWORD))real_SCPresent)(sc, a, b, w, r, fl);
}
static HRESULT STDM hk_Present(void *dev, const void *a, const void *b, HWND w, const void *r)
{
	frame_boundary(dev);
	in_present = 1;
	HRESULT hr = ((HRESULT(STDM *)(void *, const void *, const void *, HWND, const void *))real_Present)(dev, a, b, w, r);
	in_present = 0;
	return hr;
}
static void frame_boundary(void *dev)
{
	if (state == 1) {
		state = 2;
		LOG("== end of frame, %d draws\n", draws);
		CloseHandle(logf);
		logf = (HANDLE)-1;
	} else if (state == 0 && GetTickCount() - t_create >= capture_ms) {
		state = 1;
		LOG("== frame at %u ms\n", GetTickCount() - t_create);
	}
}

static void hook(void **vt, int i, void *fn, PFN *orig)
{
	DWORD old;
	if (*orig)
		return; /* vtable already patched (shared between devices) */
	VirtualProtect(&vt[i], sizeof(void *), 0x04 /* PAGE_READWRITE */, &old);
	*orig = (PFN)vt[i];
	vt[i] = fn;
	VirtualProtect(&vt[i], sizeof(void *), old, &old);
}

static HRESULT STDM hk_CreateDevice(void *d3d, UINT ad, UINT type, HWND w, DWORD fl, void *pp, void **dev)
{
	HRESULT hr = ((HRESULT(STDM *)(void *, UINT, UINT, HWND, DWORD, void *, void **))real_CreateDevice)(d3d, ad, type, w, fl, pp,
													      dev);
	LOG("CreateDevice hr=0x%x flags=%x\n", (UINT)hr, fl);
	if (hr)
		return hr;
	void **vt = *(void ***)*dev;
	hook(vt, 17, hk_Present, &real_Present);
	hook(vt, 37, hk_SetRT, &real_SetRT);
	hook(vt, 43, hk_Clear, &real_Clear);
	hook(vt, 81, hk_DP, &real_DP);
	hook(vt, 82, hk_DIP, &real_DIP);
	hook(vt, 83, hk_DPUP, &real_DPUP);
	hook(vt, 84, hk_DIPUP, &real_DIPUP);
	hook(vt, 91, hk_CreateVS, &real_CreateVS);
	hook(vt, 92, hk_SetVS, &real_SetVS);
	hook(vt, 106, hk_CreatePS, &real_CreatePS);
	hook(vt, 107, hk_SetPS, &real_SetPS);
	void *sc = 0;
	if (!VT(*dev, 14, HRESULT(STDM *)(void *, UINT, void **))(*dev, 0, &sc) && sc) {
		hook(*(void ***)sc, 3, hk_SCPresent, &real_SCPresent);
		VT(sc, 2, ULONG(STDM *)(void *))(sc);
	}
	the_dev = *dev;
	t_create = GetTickCount();
	return hr;
}

void *WINAPI Direct3DCreate9(UINT sdk)
{
	static void *(WINAPI * real)(UINT);
	if (!real) {
		char v[32];
		logf = CreateFileW(L"d3d9trace.txt", 0x40000000, 1, 0, 2 /* CREATE_ALWAYS */, 0x80, 0);
		if (GetEnvironmentVariableA("D3D9TRACE_MS", v, sizeof(v)))
			capture_ms = atoi(v);
		HMODULE m = LoadLibraryW(L"C:\\Windows\\System32\\d3d9.dll");
		real = m ? (void *(WINAPI *)(UINT))GetProcAddress(m, "Direct3DCreate9") : 0;
		LOG("d3d9trace: system d3d9 %p, capture after %u ms\n", m, capture_ms);
		load_patch(0);
		load_patch(1);
	}
	void *d3d = real ? real(sdk) : 0;
	if (d3d)
		hook(*(void ***)d3d, 16, hk_CreateDevice, &real_CreateDevice);
	return d3d;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, void *p) { return 1; }
