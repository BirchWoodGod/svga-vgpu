#!/usr/bin/env bash
# Build the guest D3D smoke tests with the host's clang + lld (no Windows SDK):
#   out/d3d9test32.exe  out/d3d9test64.exe  out/d3d11test64.exe  out/gpuinfo64.exe
#   out/skytest{32,64}.exe  out/fmttest32.exe  out/mathtest32.exe  out/cleartest{32,64}.exe
#   out/d3d9trace32.dll (diagnostic D3D9 proxy, see d3d9trace.c)
set -euo pipefail
cd "$(dirname "$0")"
OUT=${OUT:-out}
mkdir -p "$OUT"

# Import library from a list of exports; NAME@N = stdcall with N argument
# bytes (decorated on 32-bit), plain NAME = cdecl.
implib() { # bits lib exports...
	local bits=$1 lib=$2 m=i386 def
	shift 2
	[[ $bits == 64 ]] && m=i386:x86-64
	def=$OUT/$lib$bits.def
	{
		echo "LIBRARY $lib.dll"
		echo EXPORTS
		for e in "$@"; do
			if [[ $bits == 32 || $e != *@* ]]; then echo "$e"; else echo "${e%@*}"; fi
		done
	} >"$def"
	llvm-dlltool -m "$m" -k -d "$def" -l "$OUT/$lib$bits.lib"
}
for b in 32 64; do
	implib $b kernel32 GetModuleHandleW@4 Sleep@4 GetTickCount@0 LoadLibraryW@4 GetProcAddress@8 \
		CreateToolhelp32Snapshot@8 Module32FirstW@8 Module32NextW@8 GetLastError@0 \
		CreateFileW@28 WriteFile@20 CloseHandle@4 GetCurrentProcessId@0 GetModuleFileNameW@12 GetCommandLineW@0 \
		VirtualProtect@16 GetEnvironmentVariableA@12 CreateFileA@28 ReadFile@20
	implib $b user32 RegisterClassW@4 CreateWindowExW@48 ShowWindow@8 PeekMessageW@20 TranslateMessage@4 \
		DispatchMessageW@4 DefWindowProcW@16
	implib $b msvcrt printf exit _snprintf malloc memcpy atoi strtoul
	implib $b shell32 CommandLineToArgvW@8
	implib $b advapi32 RegOpenKeyExW@20 RegQueryValueExW@24 RegCloseKey@4
	implib $b d3d9 Direct3DCreate9@4
	implib $b d3d11 D3D11CreateDeviceAndSwapChain@48 D3D11CreateDevice@40
	implib $b gdi32 D3DKMTEnumAdapters2@4 D3DKMTQueryAdapterInfo@4
done

build() { # bits exe src api-libs...
	local t=i686-pc-windows-msvc
	[[ $1 == 64 ]] && t=x86_64-pc-windows-msvc
	clang --target=$t -O2 -std=c11 -Wall -Wno-unused-parameter -ffreestanding -fno-builtin -nostdlib \
		-mno-stack-arg-probe -fuse-ld=lld -Xlinker /subsystem:console,6.0 -Wl,/entry:mainCRTStartup \
		-Wl,/nodefaultlib -o "$OUT/$2" "$3" "$OUT"/{kernel32,user32,msvcrt}$1.lib $(for l in "${@:4}"; do echo "$OUT/$l$1.lib"; done)
}
build 32 d3d9test32.exe d3d9test.c d3d9
build 64 d3d9test64.exe d3d9test.c d3d9
build 32 skytest32.exe skytest.c d3d9
build 32 fmttest32.exe fmttest.c d3d9
build 32 mathtest32.exe mathtest.c d3d9 shell32
build 32 cleartest32.exe cleartest.c d3d9
build 64 cleartest64.exe cleartest.c d3d9
build 64 skytest64.exe skytest.c d3d9
build 64 d3d11test64.exe d3d11test.c d3d11
build 64 gpuinfo64.exe gpuinfo.c d3d11 gdi32
build 64 devflags64.exe devflags.c d3d11
build 64 fltest64.exe fltest.c d3d11
build 64 maptest64.exe maptest.c d3d11
build 64 swapprobe64.exe swapprobe.c d3d11
build 64 modetest64.exe modetest.c
# umdprobe64.dll: logging pass-through for the D3D10/11 UMD slots
clang --target=x86_64-pc-windows-msvc -O2 -std=c11 -Wall -Wno-unused-parameter -ffreestanding -fno-builtin -nostdlib \
	-mno-stack-arg-probe -fuse-ld=lld -shared -Wl,/entry:DllMain -Wl,/export:OpenAdapter -Wl,/export:OpenAdapter10 \
	-Wl,/export:OpenAdapter10_2 -Wl,/export:OpenAdapter12 -Xlinker /subsystem:windows,6.0 -Wl,/nodefaultlib \
	-o "$OUT/umdprobe64.dll" umdprobe.c "$OUT"/{kernel32,msvcrt,advapi32}64.lib
# d3d9trace32.dll: diagnostic D3D9 proxy (deploy as d3d9.dll next to a 32-bit program)
clang --target=i686-pc-windows-msvc -O2 -std=c11 -Wall -Wno-unused-parameter -ffreestanding -fno-builtin -nostdlib \
	-mno-stack-arg-probe -fuse-ld=lld -shared -Wl,/entry:DllMain@12 -Wl,/export:Direct3DCreate9=_Direct3DCreate9@4 \
	-Xlinker /subsystem:windows,6.0 -Wl,/nodefaultlib -o "$OUT/d3d9trace32.dll" d3d9trace.c "$OUT"/{kernel32,msvcrt}32.lib
ls -la "$OUT"/*.exe "$OUT"/*.dll
