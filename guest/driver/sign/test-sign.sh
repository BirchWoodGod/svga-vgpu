#!/usr/bin/env bash
# Test-sign the driver package in DIR (svgavgpu.sys + svgavgpu.inf):
#  - make a self-signed code-signing certificate once, SHA-1 for Windows 7
#    without KB4474419 (SVGA_TESTSIGN_DIR,
#    default <repo>/cache/testsign, git-ignored; never commit the key),
#  - embed an Authenticode signature in the .sys (osslsigncode, SHA-1 so
#    Windows 7 without SHA-2 updates accepts it),
#  - build and sign svgavgpu.cat (mkcat.py),
#  - copy the certificate as svgavgpu-test.cer for the guest's cert stores.
# The guest must run in test-signing mode (bcdedit /set testsigning on).
#
#   OSSLSIGNCODE  path to osslsigncode (default: from PATH)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
dir=${1:?usage: test-sign.sh PACKAGE_DIR}
keys=${SVGA_TESTSIGN_DIR:-$repo/cache/testsign}
osc=${OSSLSIGNCODE:-osslsigncode}
mkdir -p "$keys"
if [ ! -f "$keys/cert.pem" ]; then
    echo "creating test certificate in $keys"
    openssl req -x509 -newkey rsa:2048 -nodes -sha1 -days 3650 \
        -subj "/CN=svga-vgpu test signing (NOT TRUSTED)" \
        -addext "keyUsage=critical,digitalSignature" \
        -addext "extendedKeyUsage=codeSigning" \
        -addext "basicConstraints=critical,CA:FALSE" \
        -keyout "$keys/key.pem" -out "$keys/cert.pem" 2>/dev/null
    chmod 600 "$keys/key.pem"
fi
openssl x509 -in "$keys/cert.pem" -outform DER -out "$dir/svgavgpu-test.cer"

sys=$dir/svgavgpu.sys
"$osc" sign -h sha1 -certs "$keys/cert.pem" -key "$keys/key.pem" \
    -n "svga-vgpu display driver" -in "$sys" -out "$sys.signed" >/dev/null
mv "$sys.signed" "$sys"
"$osc" sign -h sha1 -certs "$keys/cert.pem" -key "$keys/key.pem" \
    -n "svga-vgpu D3D driver" -in "$dir/svgaum.dll" -out "$dir/svgaum.dll.signed" >/dev/null
mv "$dir/svgaum.dll.signed" "$dir/svgaum.dll"
python3 -I "$here/mkcat.py" --cert "$keys/cert.pem" --key "$keys/key.pem" \
    --out "$dir/svgavgpu.cat" "$sys" "$dir/svgaum.dll" "$dir/svgavgpu.inf"
"$osc" verify -in "$sys" -CAfile "$keys/cert.pem" 2>&1 | grep -E 'Signature verification|Message digest|Number of' || true
echo "test-signed package in $dir"
