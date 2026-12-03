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
    -DDXGKDDI_INTERFACE_VERSION=0x2005 -DPOOL_NX_OPTOUT=1 -DNT_INLINE_GET_CURRENT_IRQL ${KMD_DEFS:-}
    /I"$here/include" /I"$here/include/svga" -imsvc "$ci/km/crt" -imsvc "$ci/km" -imsvc "$ci/wshared" -imsvc "$ci/sshared"
)
objs=()
for src in "$here"/kmd/*.c; do
    o=$OUT/obj/$(basename "${src%.c}").obj
    clang-cl "${cflags[@]}" /Fo"$o" "$src"
    objs+=("$o")
done

lld-link /nologo /driver /subsystem:native,6.01 /entry:GsDriverEntry /nodefaultlib /tsaware:no \
    /machine:x64 /release /opt:ref /opt:icf /debug /pdb:"$OUT/svgavgpu.pdb" \
    /out:"$OUT/svgavgpu.sys" "${objs[@]}" \
    "$lib/BufferOverflowK.lib" "$lib/ntoskrnl.lib" "$lib/hal.lib" "$lib/displib.lib" \
    "$lib/ntstrsafe.lib" "$lib/aux_klib.lib"

# ---- user-mode driver (svgaum.dll, x64) ----
sdkx64=$base/microsoft.windows.sdk.cpp.x64/c
uci=$base/ci-um
if [ ! -d "$uci" ] || [ "$here/ci-headers.py" -nt "$uci" ]; then
    python3 -I "$here/ci-headers.py" "$uci" wum="$inc/um" wshared="$inc/shared" \
        sum="$sinc/um" sshared="$sinc/shared" ucrt="$sinc/ucrt" --scan "$here/umd"
    touch "$uci"
fi
ucflags=(
    /nologo /c /GS- /Gy /Zl /O2 /W4 /WX /Z7 /MT
    -Wno-microsoft-anon-tag -Wno-unused-command-line-argument -Wno-pragma-pack
    -Wno-ignored-pragma-intrinsic -Wno-unknown-pragmas -Wno-nonportable-include-path
    -Wno-ignored-attributes -Wno-microsoft-enum-forward-reference -Wno-deprecated-declarations
    -Wno-cast-function-type-mismatch -Wno-cast-function-type
    -D_AMD64_ -DAMD64 -D_WIN64 -DWIN32_LEAN_AND_MEAN -DNOMINMAX
    -DNTDDI_VERSION=0x06010000 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601
    -DD3D10DDI_MINOR_HEADER_VERSION=2 -DD3D11DDI_MINOR_HEADER_VERSION=2 -DD3D_UMD_INTERFACE_VERSION=0x2003
    /I"$here/include" /I"$here/include/svga"
    -imsvc "$uci/wum" -imsvc "$uci/wshared" -imsvc "$uci/sum" -imsvc "$uci/sshared" -imsvc "$ci/km/crt"
)
uobjs=()
for src in "$here"/umd/svgaum_all.c; do
    o=$OUT/obj/um-$(basename "${src%.c}").obj
    clang-cl "${ucflags[@]}" /Fo"$o" "$src"
    uobjs+=("$o")
done
llvm-rc /nologo /fo "$OUT/obj/svgaum.res" "$here/umd/svgaum.rc"
uobjs+=("$OUT/obj/svgaum.res")
umlib=$sdkx64/um/x64
lld-link /nologo /dll /entry:DllMain /nodefaultlib /machine:x64 /subsystem:windows,6.01 \
    /release /opt:ref /opt:icf /debug /pdb:"$OUT/svgaum.pdb" /out:"$OUT/svgaum.dll" \
    "${uobjs[@]}" "$umlib/kernel32.Lib" "$umlib/User32.Lib"
echo "built $OUT/svgaum.dll"

cp "$here/inf/svgavgpu.inf" "$OUT/"
echo "built $OUT/svgavgpu.sys"
if [ "${SIGN:-0}" = 1 ]; then
    "$here/sign/test-sign.sh" "$OUT"
fi
