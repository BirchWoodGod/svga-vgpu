#!/usr/bin/env bash
# Build the guest D3D smoke tests with the host's clang + lld (no Windows SDK):
#   out/d3d9test32.exe  out/d3d9test64.exe  out/d3d11test64.exe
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
	implib $b kernel32 GetModuleHandleW@4 Sleep@4 GetTickCount@0 LoadLibraryW@4 GetProcAddress@8
	implib $b user32 RegisterClassW@4 CreateWindowExW@48 ShowWindow@8 PeekMessageW@20 TranslateMessage@4 \
		DispatchMessageW@4 DefWindowProcW@16
	implib $b msvcrt printf exit
	implib $b d3d9 Direct3DCreate9@4
	implib $b d3d11 D3D11CreateDeviceAndSwapChain@48
done

build() { # bits exe src api
	local t=i686-pc-windows-msvc
	[[ $1 == 64 ]] && t=x86_64-pc-windows-msvc
	clang --target=$t -O2 -std=c11 -Wall -Wno-unused-parameter -ffreestanding -fno-builtin -nostdlib \
		-mno-stack-arg-probe -fuse-ld=lld -Xlinker /subsystem:console,6.0 -Wl,/entry:mainCRTStartup \
		-Wl,/nodefaultlib -o "$OUT/$2" "$3" "$OUT"/{kernel32,user32,msvcrt,$4}$1.lib
}
build 32 d3d9test32.exe d3d9test.c d3d9
build 64 d3d9test64.exe d3d9test.c d3d9
build 64 d3d11test64.exe d3d11test.c d3d11
ls -la "$OUT"/*.exe
