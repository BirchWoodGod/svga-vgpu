#!/usr/bin/env bash
# Build the svga-vgpu guest display driver (kernel-mode miniport) on Linux:
# clang-cl + lld-link against Microsoft's WDK/SDK headers and import libs,
# fetched by fetch-wdk.sh into a git-ignored cache. No Windows needed.
#
#   WDK_CACHE   (default <repo>/cache/wdk)   WDK_VERSION (default in fetch-wdk.sh)
#   OUT         output directory (default guest/driver/out)
#   SIGN=1      test-sign the .sys (sign/test-sign.sh)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
WDK_VERSION=${WDK_VERSION:-10.0.26100.6584}
WDK_CACHE=${WDK_CACHE:-$repo/cache/wdk}
OUT=${OUT:-$here/out}
base=$WDK_CACHE/$WDK_VERSION
wdk=$base/microsoft.windows.wdk.x64/c
sdk=$base/microsoft.windows.sdk.cpp/c

if [ ! -d "$wdk" ]; then
    echo "WDK not found in $base: run $here/fetch-wdk.sh first" >&2
    exit 1
fi
inc=$(ls -d "$wdk"/Include/10.* | tail -1)
sinc=$(ls -d "$sdk"/Include/10.* | tail -1)
lib=$(ls -d "$wdk"/Lib/10.* | tail -1)/km/x64

# Case-insensitive view of Microsoft's headers (symlinks only).
ci=$base/ci
if [ ! -d "$ci" ] || [ "$here/ci-headers.py" -nt "$ci" ]; then
    python3 -I "$here/ci-headers.py" "$ci" km="$inc/km" wshared="$inc/shared" sshared="$sinc/shared" \
        --scan "$here/kmd"
    touch "$ci"
fi

mkdir -p "$OUT/obj"
cflags=(
    /nologo /c /kernel /GS- /Gy /Zl /O2 /Oi /W4 /WX /Z7
    -fms-compatibility -Wno-microsoft-anon-tag -Wno-unused-command-line-argument
    -Wno-pragma-pack -Wno-ignored-pragma-intrinsic -Wno-unknown-pragmas
    -Wno-deprecated-declarations -Wno-nonportable-include-path
    -Wno-ignored-attributes -Wno-microsoft-enum-forward-reference
    -D_AMD64_ -DAMD64 -D_WIN64 -D_KERNEL_MODE
    -DNTDDI_VERSION=0x06010000 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601
    -DDXGKDDI_INTERFACE_VERSION=0x2005 -DPOOL_NX_OPTOUT=1
    /I"$here/include/svga" -imsvc "$ci/km/crt" -imsvc "$ci/km" -imsvc "$ci/wshared" -imsvc "$ci/sshared"
)
objs=()
for src in "$here"/kmd/*.c; do
    o=$OUT/obj/$(basename "${src%.c}").obj
    clang-cl "${cflags[@]}" /Fo"$o" "$src"
    objs+=("$o")
done

lld-link /nologo /driver /subsystem:native,6.01 /entry:GsDriverEntry /nodefaultlib \
    /machine:x64 /release /opt:ref /opt:icf /debug /pdb:"$OUT/svgavgpu.pdb" \
    /out:"$OUT/svgavgpu.sys" "${objs[@]}" \
    "$lib/BufferOverflowK.lib" "$lib/ntoskrnl.lib" "$lib/hal.lib" "$lib/displib.lib" \
    "$lib/ntstrsafe.lib" "$lib/aux_klib.lib"

cp "$here/inf/svgavgpu.inf" "$OUT/"
echo "built $OUT/svgavgpu.sys"
if [ "${SIGN:-0}" = 1 ]; then
    "$here/sign/test-sign.sh" "$OUT"
fi
