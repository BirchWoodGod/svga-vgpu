#!/usr/bin/env python3
"""Make Microsoft's WDK/SDK headers usable on a case-sensitive file system.

The headers include each other with inconsistent case (<DriverSpecs.h> vs
driverspecs.h). For every include directory given, build a mirror directory of
symlinks to the original files, plus extra symlinks for every case variant
that any header (or our own source) asks for. Nothing is copied or changed.

usage: ci-headers.py OUTDIR NAME=SRCDIR [NAME=SRCDIR ...] [--scan EXTRA_DIR ...]
"""
import os, re, sys

def main(argv):
    out = argv[1]
    pairs, scan = [], []
    rest = argv[2:]
    if "--scan" in rest:
        i = rest.index("--scan")
        pairs, scan = rest[:i], rest[i + 1:]
    else:
        pairs = rest
    dirs = [p.split("=", 1) for p in pairs]
    inc_re = re.compile(rb'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)
    wanted = set()
    for _, src in dirs:
        for root, _, files in os.walk(src):
            for f in files:
                with open(os.path.join(root, f), "rb") as fh:
                    for m in inc_re.finditer(fh.read()):
                        wanted.add(m.group(1).decode("latin-1").replace("\\", "/"))
    for d in scan:
        for root, _, files in os.walk(d):
            for f in files:
                if f.endswith((".c", ".h")):
                    with open(os.path.join(root, f), "rb") as fh:
                        for m in inc_re.finditer(fh.read()):
                            wanted.add(m.group(1).decode("latin-1"))
    for name, src in dirs:
        dst = os.path.join(out, name)
        # map lower-case relative path -> real relative path
        real = {}
        for root, _, files in os.walk(src):
            for f in files:
                rel = os.path.relpath(os.path.join(root, f), src)
                real[rel.lower()] = rel
        def link(alias, target):
            p = os.path.join(dst, alias)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            if not os.path.lexists(p):
                os.symlink(os.path.join(src, target), p)
        for lo, rel in real.items():
            link(rel, rel)
        n = 0
        for w in wanted:
            rel = real.get(w.lower())
            if rel and rel != w:
                link(w, rel); n += 1
        print(f"{name}: {len(real)} files, {n} case aliases")

if __name__ == "__main__":
    main(sys.argv)
