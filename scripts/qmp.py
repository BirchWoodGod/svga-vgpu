#!/usr/bin/env python3
"""Tiny QMP client for the Windows 11 test VM (scripts/win11-vm.sh).
Socket: $QMP_SOCK, default <VM_DIR>/qmp.sock (VM_DIR default ./vm/win11).
  qmp.py shot out.png          screendump (PPM) -> PNG via ImageMagick
  qmp.py key ret [ret ...]     press keys (QEMU qcode names; a-b for combos: ctrl-alt-delete)
  qmp.py type 'text'           type ASCII text
  qmp.py cd PATH               swap the setup CD (device cdsetup)
  qmp.py raw '{json}'          any QMP command
"""
import json, os, socket, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOCK = os.environ.get("QMP_SOCK") or os.path.join(os.environ.get("VM_DIR") or os.path.join(ROOT, "vm", "win11"), "qmp.sock")


def conn():
    s = socket.socket(socket.AF_UNIX)
    s.connect(SOCK)
    f = s.makefile("rw")
    f.readline()
    cmd(f, "qmp_capabilities")
    return f


def cmd(f, name, **args):
    f.write(json.dumps({"execute": name, "arguments": args} if args else {"execute": name}) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "event" not in r:
            return r


def keys(f, combo):
    ks = [{"type": "qcode", "data": k} for k in combo.split("-")] if combo != "-" else [{"type": "qcode", "data": "minus"}]
    return cmd(f, "send-key", keys=ks)


SHIFTED = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8', '(': '9', ')': '0',
           '_': 'minus', '+': 'equal', '{': 'bracket_left', '}': 'bracket_right', '|': 'backslash', ':': 'semicolon',
           '"': 'apostrophe', '<': 'comma', '>': 'dot', '?': 'slash', '~': 'grave_accent'}
PLAIN = {' ': 'spc', '-': 'minus', '=': 'equal', '[': 'bracket_left', ']': 'bracket_right', '\\': 'backslash',
         ';': 'semicolon', "'": 'apostrophe', ',': 'comma', '.': 'dot', '/': 'slash', '`': 'grave_accent', '\n': 'ret'}


def typ(f, text):
    for c in text:
        if c.isalpha():
            ks = (["shift"] if c.isupper() else []) + [c.lower()]
        elif c.isdigit():
            ks = [c]
        elif c in PLAIN:
            ks = [PLAIN[c]]
        elif c in SHIFTED:
            ks = ["shift", SHIFTED[c]]
        else:
            raise SystemExit("can't type %r" % c)
        cmd(f, "send-key", keys=[{"type": "qcode", "data": k} for k in ks])
        time.sleep(0.03)


def main():
    f = conn()
    op = sys.argv[1]
    if op == "shot":
        out = os.path.abspath(sys.argv[2])
        ppm = out + ".ppm"
        print(cmd(f, "screendump", filename=ppm))
        time.sleep(0.5)
        subprocess.run(["magick", ppm, out], check=True)
        os.unlink(ppm)
    elif op == "key":
        for k in sys.argv[2:]:
            print(keys(f, k))
            time.sleep(0.15)
    elif op == "type":
        typ(f, sys.argv[2])
    elif op == "cd":
        print(cmd(f, "blockdev-change-medium", id=sys.argv[3] if len(sys.argv) > 3 else "cdsetup",
                  filename=os.path.abspath(sys.argv[2]), format="raw"))
    elif op == "raw":
        r = json.loads(sys.argv[2])
        print(cmd(f, r["execute"], **r.get("arguments", {})))


main()
