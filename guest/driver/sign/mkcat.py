#!/usr/bin/env python3
"""Create and sign a Windows driver catalog (.cat) on Linux, for test signing.

A catalog is a PKCS#7 SignedData whose content is a certificate trust list
(CTL, OID 1.3.6.1.4.1.311.10.1) listing the SHA-1 hash of every file in the
driver package. Windows checks each file against it when the package is
installed; the kernel loads the .sys by its own embedded signature.

Written for this project from the public PKCS#7 (RFC 2315), X.509 and
Authenticode descriptions; no Microsoft tools or code involved.

usage: mkcat.py --cert cert.pem --key key.pem --out pkg.cat FILE [FILE ...]
"""
import argparse, datetime, hashlib, os, struct, sys

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding

# ---------------------------------------------------------------- DER
def _len(n):
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b

def tlv(tag, body):
    return bytes([tag]) + _len(len(body)) + body

def seq(*items):
    return tlv(0x30, b"".join(items))

def set_(*items, sort=True):
    items = sorted(items) if sort else list(items)
    return tlv(0x31, b"".join(items))

def octets(b):
    return tlv(0x04, b)

def null():
    return b"\x05\x00"

def integer(n):
    b = n.to_bytes((n.bit_length() + 8) // 8 or 1, "big", signed=True)
    return tlv(0x02, b)

def bmp(s):
    return tlv(0x1E, s.encode("utf-16-be"))

def utctime(t):
    return tlv(0x17, t.strftime("%y%m%d%H%M%SZ").encode())

def bitstring(b=b"", unused=0):
    return tlv(0x03, bytes([unused]) + b)

def ctx(n, body, constructed=True):
    return tlv((0xA0 if constructed else 0x80) | n, body)

def oid(dotted):
    parts = [int(x) for x in dotted.split(".")]
    out = bytes([40 * parts[0] + parts[1]])
    for p in parts[2:]:
        enc = [p & 0x7F]
        p >>= 7
        while p:
            enc.insert(0, 0x80 | (p & 0x7F))
            p >>= 7
        out += bytes(enc)
    return tlv(0x06, out)

OID_SHA1 = "1.3.14.3.2.26"
OID_RSA = "1.2.840.113549.1.1.1"
OID_SIGNED_DATA = "1.2.840.113549.1.7.2"
OID_CONTENT_TYPE = "1.2.840.113549.1.9.3"
OID_MESSAGE_DIGEST = "1.2.840.113549.1.9.4"
OID_SIGNING_TIME = "1.2.840.113549.1.9.5"
OID_CTL = "1.3.6.1.4.1.311.10.1"
OID_CATALOG_LIST = "1.3.6.1.4.1.311.12.1.1"
OID_CATALOG_LIST_MEMBER = "1.3.6.1.4.1.311.12.1.2"
OID_CAT_NAMEVALUE = "1.3.6.1.4.1.311.12.2.1"
OID_CAT_MEMBERINFO = "1.3.6.1.4.1.311.12.2.2"
OID_SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
OID_SPC_PE_IMAGE_DATA = "1.3.6.1.4.1.311.2.1.15"
OID_SPC_CAB_DATA = "1.3.6.1.4.1.311.2.1.25"

# ---------------------------------------------------------------- hashes
def pe_authenticode_sha1(data):
    """SHA-1 Authenticode hash of a PE image: the whole file except the
    checksum, the certificate-table directory entry and the certificate
    table itself (sections are assumed to be laid out in file order, which
    holds for what lld-link produces)."""
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("not a PE file")
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    dd = opt + (96 if magic == 0x10B else 112)
    cksum = opt + 64
    certdir = dd + 4 * 8
    cert_off, cert_len = struct.unpack_from("<II", data, certdir)
    end = cert_off if cert_off else len(data)
    h = hashlib.sha1()
    h.update(data[:cksum])
    h.update(data[cksum + 4:certdir])
    h.update(data[certdir + 8:end])
    return h.digest()

def is_pe(data):
    return data[:2] == b"MZ" and len(data) > 0x40

# ---------------------------------------------------------------- CTL
# SpcLink file [2] -> SpcString unicode [0] "<<<Obsolete>>>": the conventional
# placeholder, as in Windows' own catalogs.
OBSOLETE_LINK = ctx(2, ctx(0, "<<<Obsolete>>>".encode("utf-16-be"), constructed=False))

def member(path):
    data = open(path, "rb").read()
    name = os.path.basename(path)
    if is_pe(data):
        digest = pe_authenticode_sha1(data)
        # SpcPeImageData { flags BIT STRING (includeResources), file [0] SpcLink }
        spc_value = seq(bitstring(b"\x80", unused=7), ctx(0, OBSOLETE_LINK))
        spc_type = OID_SPC_PE_IMAGE_DATA
        sip = "{C689AAB8-8E78-11D0-8C47-00C04FC295EE}"   # PE image subject (mssip.h)
    else:
        digest = hashlib.sha1(data).digest()
        # flat file: the value is just the SpcLink
        spc_value = OBSOLETE_LINK
        spc_type = OID_SPC_CAB_DATA
        sip = "{DE351A42-8E59-11D0-8C47-00C04FC295EE}"   # flat file subject (mssip.h)
    tag = (digest.hex().upper() + "\0").encode("utf-16-le")
    name_value = seq(bmp("File"), integer(0x10010001), octets((name + "\0").encode("utf-16-le")))
    indirect = seq(seq(oid(spc_type), spc_value),
                   seq(seq(oid(OID_SHA1), null()), octets(digest)))
    member_info = seq(bmp(sip), integer(512))
    attrs = set_(
        seq(oid(OID_CAT_NAMEVALUE), set_(name_value)),
        seq(oid(OID_CAT_MEMBERINFO), set_(member_info)),
        seq(oid(OID_SPC_INDIRECT_DATA), set_(indirect)),
    )
    return seq(octets(tag), attrs), name, digest

def build_ctl(files, now):
    members = [member(f) for f in files]
    for _, name, digest in members:
        print(f"  {name}: sha1 {digest.hex()}")
    # Members sorted by their tag (the hash as hex): Windows looks them up by
    # binary search, so a member out of tag order is "not in the catalog".
    members.sort(key=lambda m: m[2].hex().upper())
    subjects = seq(*(m[0] for m in members))
    # catalog-wide attribute: OSAttr (Windows 7 x64 = 2:6.1)
    osattr = seq(bmp("OSAttr"), integer(0x10010001), octets("2:6.1,2:6.2,2:6.3,2:10.0\0".encode("utf-16-le")))
    ext = seq(oid(OID_CAT_NAMEVALUE), octets(osattr))
    return seq(
        seq(oid(OID_CATALOG_LIST)),
        octets(os.urandom(16)),
        utctime(now),
        seq(oid(OID_CATALOG_LIST_MEMBER), null()),
        subjects,
        ctx(0, seq(ext)),
    )

def content_octets(der):
    """Contents octets of a DER TLV (what PKCS#7 digests)."""
    n = der[1]
    if n < 0x80:
        return der[2:]
    k = n & 0x7F
    return der[2 + k:]

# ---------------------------------------------------------------- PKCS#7
def sign(ctl, cert_pem, key_pem, now):
    cert = x509.load_pem_x509_certificate(open(cert_pem, "rb").read())
    key = serialization.load_pem_private_key(open(key_pem, "rb").read(), password=None)
    cert_der = cert.public_bytes(serialization.Encoding.DER)
    digest = hashlib.sha1(content_octets(ctl)).digest()
    auth = [
        seq(oid(OID_CONTENT_TYPE), set_(oid(OID_CTL))),
        seq(oid(OID_SIGNING_TIME), set_(utctime(now))),
        seq(oid(OID_MESSAGE_DIGEST), set_(octets(digest))),
    ]
    auth_set = set_(*auth)                  # signed as SET OF
    signature = key.sign(auth_set, padding.PKCS1v15(), hashes.SHA1())
    issuer = cert.issuer.public_bytes()
    signer = seq(
        integer(1),
        seq(issuer, integer(cert.serial_number)),
        seq(oid(OID_SHA1), null()),
        tlv(0xA0, content_octets(auth_set)),  # stored as [0] IMPLICIT
        seq(oid(OID_RSA), null()),
        octets(signature),
    )
    signed_data = seq(
        integer(1),
        set_(seq(oid(OID_SHA1), null())),
        seq(oid(OID_CTL), ctx(0, ctl)),
        ctx(0, cert_der),
        set_(signer),
    )
    return seq(oid(OID_SIGNED_DATA), ctx(0, signed_data))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cert", required=True)
    ap.add_argument("--key", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()
    now = datetime.datetime.now(datetime.timezone.utc)
    ctl = build_ctl(a.files, now)
    with open(a.out, "wb") as f:
        f.write(sign(ctl, a.cert, a.key, now))
    print(f"wrote {a.out}")

if __name__ == "__main__":
    main()
