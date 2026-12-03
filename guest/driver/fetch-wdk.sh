#!/usr/bin/env bash
# Download Microsoft's Windows Driver Kit + Windows SDK headers/libs as the
# official NuGet packages Microsoft publishes on nuget.org, check them against
# the SHA-512 nuget.org lists, and unpack them into a git-ignored cache.
#
# Nothing from here is ever committed: the WDK/SDK are Microsoft's, under
# Microsoft's licence (see the LICENSE file inside each package).
#
#   WDK_CACHE   where to put it (default: <repo>/cache/wdk, git-ignored)
#   WDK_VERSION package version (default below)
set -euo pipefail

WDK_VERSION=${WDK_VERSION:-10.0.26100.6584}
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
WDK_CACHE=${WDK_CACHE:-$repo/cache/wdk}
dest=$WDK_CACHE/$WDK_VERSION
mkdir -p "$WDK_CACHE/dl"

pkgs=(microsoft.windows.wdk.x64 microsoft.windows.sdk.cpp microsoft.windows.sdk.cpp.x64)

for p in "${pkgs[@]}"; do
    f=$WDK_CACHE/dl/$p.$WDK_VERSION.nupkg
    if [ ! -s "$f" ]; then
        echo "download $p $WDK_VERSION"
        curl -fsSL --proto =https -o "$f.part" \
            "https://api.nuget.org/v3-flatcontainer/$p/$WDK_VERSION/$p.$WDK_VERSION.nupkg"
        mv "$f.part" "$f"
    fi
    # nuget.org's catalog entry carries the package hash (base64 SHA-512).
    cat_url=$(curl -fsS --proto =https \
        "https://api.nuget.org/v3/registration5-semver1/$p/$WDK_VERSION.json" |
        grep -o '"catalogEntry":"[^"]*"' | cut -d'"' -f4)
    want=$(curl -fsS --proto =https "$cat_url" | tr -d ' ' | grep -o '"packageHash":"[^"]*"' | cut -d'"' -f4)
    have=$(openssl dgst -sha512 -binary "$f" | base64 -w0)
    [ -n "$want" ] && [ "$want" = "$have" ] || { echo "hash mismatch for $f" >&2; exit 1; }
    echo "ok   $p (sha512 matches nuget.org)"
    out=$dest/$p
    if [ ! -d "$out" ]; then
        mkdir -p "$out.part"
        unzip -q "$f" -d "$out.part"
        mv "$out.part" "$out"
    fi
done

# Stable paths for the build: inc/{km,shared,um,ucrt}, lib/{km,um}
inc=$(ls -d "$dest"/microsoft.windows.wdk.x64/c/Include/10.* | tail -1)
echo "WDK unpacked in $dest"
echo "include dir: $inc"
