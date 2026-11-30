/* Minimal Win32 declarations for the guest D3D tests (no Windows SDK needed). */
#pragma once
typedef unsigned int UINT, DWORD, BOOL, ULONG;
typedef int INT, HRESULT;
typedef unsigned short WCHAR;
typedef unsigned char BYTE;
typedef void *HANDLE, *HWND, *HINSTANCE, *HMODULE, *HMENU, *HICON, *HCURSOR, *HBRUSH, *HMONITOR;
typedef __SIZE_TYPE__ SIZE_T;
typedef __INTPTR_TYPE__ LPARAM, LRESULT;
typedef __UINTPTR_TYPE__ WPARAM;
typedef struct { DWORD a; unsigned short b, c; BYTE d[8]; } GUID;
#define WINAPI __stdcall
#define STDM __stdcall
int _fltused = 0x9875; /* MSVC float marker, normally from the CRT */

/* call vtable slot i of COM object o with function type T */
#define VT(o, i, T) ((T)((*(void ***)(o))[i]))

typedef LRESULT(WINAPI *WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef struct { UINT style; WNDPROC proc; int cls, wnd; HINSTANCE inst; HICON icon; HCURSOR cur; HBRUSH bg; const WCHAR *menu, *name; } WNDCLASSW;
typedef struct { HWND hwnd; UINT msg; WPARAM w; LPARAM l; DWORD time; INT x, y; DWORD priv; } MSG;

__declspec(dllimport) HMODULE WINAPI GetModuleHandleW(const WCHAR *);
__declspec(dllimport) void WINAPI Sleep(DWORD);
__declspec(dllimport) DWORD WINAPI GetTickCount(void);
__declspec(dllimport) HMODULE WINAPI LoadLibraryW(const WCHAR *);
__declspec(dllimport) void *WINAPI GetProcAddress(HMODULE, const char *);
__declspec(dllimport) unsigned short WINAPI RegisterClassW(const WNDCLASSW *);
__declspec(dllimport) HWND WINAPI CreateWindowExW(DWORD, const WCHAR *, const WCHAR *, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, void *);
__declspec(dllimport) BOOL WINAPI ShowWindow(HWND, int);
__declspec(dllimport) BOOL WINAPI PeekMessageW(MSG *, HWND, UINT, UINT, UINT);
__declspec(dllimport) BOOL WINAPI TranslateMessage(const MSG *);
__declspec(dllimport) LRESULT WINAPI DispatchMessageW(const MSG *);
__declspec(dllimport) LRESULT WINAPI DefWindowProcW(HWND, UINT, WPARAM, LPARAM);
__declspec(dllimport) int printf(const char *, ...);
__declspec(dllimport) void exit(int);

static inline HWND make_window(const WCHAR *title, int cw, int ch)
{
	WNDCLASSW wc = {0};
	wc.proc = DefWindowProcW;
	wc.inst = GetModuleHandleW(0);
	wc.name = L"d3dtest";
	RegisterClassW(&wc);
	/* WS_OVERLAPPEDWINDOW | WS_VISIBLE */
	HWND h = CreateWindowExW(0, L"d3dtest", title, 0x00CF0000 | 0x10000000, 40, 40, cw + 16, ch + 39, 0, 0, wc.inst, 0);
	ShowWindow(h, 5);
	return h;
}

static inline void pump(void)
{
	MSG m;
	while (PeekMessageW(&m, 0, 0, 0, 1)) {
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
}
