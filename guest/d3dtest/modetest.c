/* Display mode change for the screen tests: "modetest W H" switches the primary display
 * to W x H (32 bpp) with ChangeDisplaySettingsW and prints the result. */
#include "common.h"

typedef struct {
	WCHAR DeviceName[32];
	unsigned short SpecVersion, DriverVersion, Size, DriverExtra;
	DWORD Fields;
	INT PosX, PosY;
	DWORD Orientation, FixedOutput;
	short Color, Duplex, YRes, TTOption, Collate;
	WCHAR FormName[32];
	unsigned short LogPixels;
	DWORD BitsPerPel, PelsWidth, PelsHeight, Flags, Frequency, IcmMethod, IcmIntent, MediaType, DitherType,
		Reserved1, Reserved2, PanningWidth, PanningHeight;
} DEVMODEW;

__declspec(dllimport) const WCHAR *WINAPI GetCommandLineW(void);

static UINT num(const WCHAR **p)
{
	UINT v = 0;
	while (**p == ' ')
		(*p)++;
	while (**p >= '0' && **p <= '9')
		v = v * 10 + (UINT)(*(*p)++ - '0');
	return v;
}

int main(void)
{
	typedef int(WINAPI * CDS)(DEVMODEW *, DWORD);
	CDS cds = (CDS)GetProcAddress(LoadLibraryW(L"user32.dll"), "ChangeDisplaySettingsW");
	const WCHAR *cl = GetCommandLineW();
	DEVMODEW dm = {0};
	/* skip the program name (quoted or not) */
	if (*cl == '"') {
		for (cl++; *cl && *cl != '"'; cl++)
			;
		if (*cl)
			cl++;
	} else
		while (*cl && *cl != ' ')
			cl++;
	dm.Size = sizeof(dm);
	dm.PelsWidth = num(&cl);
	dm.PelsHeight = num(&cl);
	dm.BitsPerPel = 32;
	dm.Fields = 0x80000 | 0x100000 | 0x40000; /* PELSWIDTH | PELSHEIGHT | BITSPERPEL */
	int r = cds ? cds(&dm, 0) : -99;
	printf("ChangeDisplaySettings %ux%u -> %d at %u ms\n", dm.PelsWidth, dm.PelsHeight, r, GetTickCount());
	return r;
}

void mainCRTStartup(void) { exit(main()); }
