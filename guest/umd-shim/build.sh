#!/usr/bin/env bash
# Build the D3D9 UMD shim with the host's clang + lld; no Windows SDK or
# MinGW needed. Import libraries are generated from export lists below.
#   $OUT/w7xum9.dll      32-bit (SysWOW64, UserModeDriverNameWow)
#   $OUT/w7xum9x64.dll   64-bit (System32, UserModeDriverName)
set -euo pipefail

cd "$(dirname "$0")"
OUT=${OUT:-out}
mkdir -p "$OUT"

# NAME@N = stdcall with N argument bytes (decorated on 32-bit only).
KERNEL32=(LoadLibraryW@4 GetProcAddress@8 GetSystemDirectoryW@8 CreateFileW@28 WriteFile@20 CloseHandle@4
	CreateDirectoryW@8 GetCurrentProcessId@0 GetModuleFileNameW@12 GlobalMemoryStatusEx@4)
ADVAPI32=(RegOpenKeyExW@20 RegQueryValueExW@24 RegCloseKey@4)

implib() { # bits lib exports...
	local bits=$1 lib=$2 m=i386
	shift 2
	[[ $bits == 64 ]] && m=i386:x86-64
	{
		echo "LIBRARY $lib.dll"
		echo EXPORTS
		for e in "$@"; do
			if [[ $bits == 32 ]]; then echo "$e"; else echo "${e%@*}"; fi
		done
	} >"$OUT/$lib$bits.def"
	# -k: import decorated stdcall names by their plain names
	llvm-dlltool -m "$m" -k -d "$OUT/$lib$bits.def" -l "$OUT/$lib$bits.lib"
}

build() { # bits dll
	local bits=$1 dll=$2 target entry export
	if [[ $bits == 32 ]]; then
		target=i686-pc-windows-msvc entry=DllMain@12 export=OpenAdapter=_OpenAdapter@4
	else
		target=x86_64-pc-windows-msvc entry=DllMain export=OpenAdapter
	fi
	implib "$bits" kernel32 "${KERNEL32[@]}"
	implib "$bits" advapi32 "${ADVAPI32[@]}"
	clang --target=$target ${CFLAGS_EXTRA:-} -O2 -std=c11 -Wall -Wextra -Wno-unused-parameter \
		-ffreestanding -fno-builtin -nostdlib -mno-stack-arg-probe \
		-fuse-ld=lld -shared \
		-Wl,/entry:$entry -Wl,/export:$export \
		-Xlinker /subsystem:windows,6.0 -Wl,/nodefaultlib \
		-o "$OUT/$dll" umdshim.c "$OUT/kernel32$bits.lib" "$OUT/advapi32$bits.lib"
	llvm-readobj --coff-exports "$OUT/$dll" | grep -E 'Name:'
	llvm-readobj --coff-imports "$OUT/$dll" | grep -E 'Name:|Symbol:' | tr -s ' ' | paste -sd' '
	ls -la "$OUT/$dll"
}

build 32 w7xum9.dll
build 64 w7xum9x64.dll
