"""svga-vm: command-line backend for the gaming VM app. The GUI uses the same library (vm.py).

  svga-vm doctor                      what this computer needs, and how to fix it
  svga-vm list                        VMs and their state
  svga-vm create NAME --iso WIN11.ISO [--disk 120] [--ram 8] [--cpus 4] [--user Player] ...
  svga-vm start NAME [--display gtk|spice-app|none]
  svga-vm stop NAME [--force] [--timeout S]
  svga-vm kill NAME                   pull the plug
  svga-vm status NAME
  svga-vm show NAME                   QEMU command line (what start would run)
  svga-vm import NAME --from DIR      adopt a scripts/win11-vm.sh VM (as a qcow2 overlay)

--dry-run (create, import, start, stop) prints every step instead of doing it.
"""
import argparse
import getpass
import json
import shlex
import sys

from . import __version__, config, host, vm
from .config import ConfigError, VMConfig
from .paths import find_host
from .qemu import qemu_argv, qemu_env

ANTICHEAT = """\
Before you start: which games can work
  * Games with kernel-level anti-cheat often refuse to run in any virtual machine:
    Valorant/League (Vanguard), Fortnite and many Easy Anti-Cheat games, Battlefield 6
    and other EA Javelin games, Call of Duty, FACEIT/ESEA, Rainbow Six, Destiny 2, and
    possibly GTA Online (BattlEye). It is set per game and changes over time.
  * This app never hides that Windows runs in a VM. Hiding it would be anti-cheat
    evasion and can get your game account banned. If a game refuses the VM, that's the answer.
  * Good fits: single-player and offline games, and online games without kernel anti-cheat
    (e.g. CS2 on Valve servers, Minecraft), using Direct3D 9 to 11. Not supported: Direct3D 12,
    Vulkan or OpenGL inside Windows.
  * You need your own Windows 11 ISO and licence. Windows works unactivated, with a watermark.
"""


def _host():
    return find_host()


def cmd_doctor(a):
    checks = host.check_all(_host())
    if a.json:
        print(json.dumps([c.__dict__ for c in checks], indent=2))
        return 0 if host.ready(checks) else 1
    for c in checks:
        mark = "ok  " if c.ok else ("FAIL" if c.required else "warn")
        print(f"[{mark}] {c.title}: {c.detail}")
        if not c.ok and c.fix:
            print(f"       fix{' (needs root)' if c.root else ''}: {c.fix}")
    ok = host.ready(checks)
    print("\nReady to run VMs." if ok else "\nNot ready yet: fix the FAIL lines above.")
    return 0 if ok else 1


def cmd_list(a):
    h = _host()
    rows = []
    for n in config.list_names():
        try:
            c = config.load(n)
            s = vm.status(n, h)
            rows.append({"name": n, "status": s.label, "running": s.running, "state": s.state,
                         "ram_gib": c.ram_gib, "cpus": c.cpus, "disk_gib": c.disk_gib})
        except (ConfigError, ValueError) as e:
            rows.append({"name": n, "status": f"broken: {e}"})
    if a.json:
        print(json.dumps(rows, indent=2))
    elif not rows:
        print("No VMs yet. Create one: svga-vm create NAME --iso Win11.iso")
    else:
        for r in rows:
            extra = f"  {r['ram_gib']} GiB RAM, {r['cpus']} CPUs, {r['disk_gib']} GiB disk" if "cpus" in r else ""
            print(f"{r['name']:<20} {r['status']:<22}{extra}")
    return 0


def _cfg_from_args(a):
    c = VMConfig(name=a.name)
    for k_arg, k_cfg in (("iso", "windows_iso"), ("disk", "disk_gib"), ("ram", "ram_gib"), ("cpus", "cpus"),
                         ("edition", "edition"), ("key", "product_key"), ("user", "username"),
                         ("language", "language"), ("locale", "locale"), ("net", "net"),
                         ("display", "display"), ("audio", "audio")):
        v = getattr(a, k_arg, None)
        if v is not None:
            setattr(c, k_cfg, v)
    if getattr(a, "no_autologon", False):
        c.autologon = False
    if getattr(a, "d3d11", False):
        c.d3d11 = True
    if getattr(a, "password_stdin", False):
        c.password = sys.stdin.readline().rstrip("\n")
    elif getattr(a, "ask_password", False):
        c.password = getpass.getpass("Windows password (empty for none): ")
    return c


def _act(a):
    return vm.DryRun() if getattr(a, "dry_run", False) else vm.Actions()


def cmd_create(a):
    if not a.dry_run and not config.load_settings().get("anticheat_seen"):
        print(ANTICHEAT)
        s = config.load_settings()
        s["anticheat_seen"] = True
        config.save_settings(s)
    c = vm.create(_cfg_from_args(a), _act(a), tools_iso=a.tools_iso, accept_vmware_terms=a.accept_vmware_terms)
    if not a.dry_run:
        print(f"Created {c.name} in {config.vm_dir(c.name)}. Install Windows: svga-vm start {c.name}")
        if not c.driver:
            print("No graphics driver added: Windows will use basic graphics (no 3D). See docs/app.md.")
    return 0


def cmd_import(a):
    c = _cfg_from_args(a)
    vm.import_existing(c, a.src, _act(a), overlay=not a.copy)
    if not a.dry_run:
        print(f"Imported {c.name} into {config.vm_dir(c.name)}")
    return 0


def cmd_start(a):
    c = vm.start(a.name, _act(a), display=a.display)
    if not a.dry_run:
        if c.state == "installing":
            print(f"{a.name}: installing Windows (about 20-30 minutes, no clicks needed).")
        else:
            print(f"{a.name}: running.")
    return 0


def cmd_stop(a):
    vm.stop(a.name, _act(a), timeout=a.timeout, force=a.force)
    if not a.dry_run:
        print(f"{a.name}: stopped.")
    return 0


def cmd_kill(a):
    vm.kill(a.name)
    print(f"{a.name}: stopped (forced).")
    return 0


def cmd_status(a):
    s = vm.status(a.name)
    if a.json:
        print(json.dumps(s.__dict__ | {"label": s.label}))
    else:
        print(f"{a.name}: {s.label}" + (f" (pid {s.pid}, {s.run_state})" if s.running else ""))
    return 0


def cmd_show(a):
    h = _host()
    c = config.load(a.name)
    d = config.vm_dir(a.name)
    inst = c.windows_iso if c.state != "installed" else None
    env = qemu_env(c, h, d, {})
    print(" ".join(f"{k}={shlex.quote(v)}" for k, v in sorted(env.items())) + " \\")
    print("  " + shlex.join(qemu_argv(c, h, d, install_iso=inst)))
    return 0


def parser():
    p = argparse.ArgumentParser(prog="svga-vm", description="Windows 11 gaming VMs with 3D (svga-vgpu).")
    p.add_argument("--version", action="version", version=__version__)
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("doctor", help="check this computer")
    s.add_argument("--json", action="store_true")
    s.set_defaults(fn=cmd_doctor)
    s = sub.add_parser("list", help="list VMs")
    s.add_argument("--json", action="store_true")
    s.set_defaults(fn=cmd_list)

    def vm_opts(s, iso_required):
        s.add_argument("name")
        s.add_argument("--dry-run", action="store_true")
        if iso_required:
            s.add_argument("--iso", required=True, help="Windows 11 ISO (from microsoft.com)")
            s.add_argument("--disk", type=int, help="disk size in GiB (default 120; grows on use)")
            s.add_argument("--edition", choices=sorted(config.EDITIONS))
            s.add_argument("--key", help="your Windows product key (default: install unactivated)")
            s.add_argument("--user", help="Windows account name (default Player)")
            pw = s.add_mutually_exclusive_group()
            pw.add_argument("--ask-password", action="store_true")
            pw.add_argument("--password-stdin", action="store_true")
            s.add_argument("--no-autologon", action="store_true")
            s.add_argument("--language", help="Windows language in the ISO (default en-US)")
            s.add_argument("--locale", help="formats and keyboard (default en-US)")
            s.add_argument("--tools-iso", help="a VMware Tools for Windows ISO you obtained yourself (3D driver)")
            s.add_argument("--accept-vmware-terms", action="store_true",
                           help="confirm you checked VMware's licence terms for --tools-iso")
        s.add_argument("--ram", type=int, help="RAM in GiB (default 8)")
        s.add_argument("--cpus", type=int, help="CPU cores (default 4)")
        s.add_argument("--net", choices=["user", "none"], help="user: internet via NAT (default); none")
        s.add_argument("--display", choices=["gtk", "spice-app", "none"])
        s.add_argument("--audio", choices=["pipewire", "pa", "alsa", "none"])
        s.add_argument("--d3d11", action="store_true", help="experimental Direct3D 11 (docs/windows11.md)")

    s = sub.add_parser("create", help="create a VM from a Windows 11 ISO")
    vm_opts(s, True)
    s.set_defaults(fn=cmd_create)
    s = sub.add_parser("import", help="adopt a VM folder made by scripts/win11-vm.sh")
    vm_opts(s, False)
    s.add_argument("--from", dest="src", required=True)
    s.add_argument("--copy", action="store_true", help="copy the disk instead of a qcow2 overlay")
    s.set_defaults(fn=cmd_import)
    s = sub.add_parser("start", help="start (or install) a VM")
    s.add_argument("name")
    s.add_argument("--dry-run", action="store_true")
    s.add_argument("--display", choices=["gtk", "spice-app", "none"], help="override for this start")
    s.set_defaults(fn=cmd_start)
    s = sub.add_parser("stop", help="shut Windows down")
    s.add_argument("name")
    s.add_argument("--dry-run", action="store_true")
    s.add_argument("--timeout", type=float, default=180)
    s.add_argument("--force", action="store_true", help="pull the plug after the timeout")
    s.set_defaults(fn=cmd_stop)
    s = sub.add_parser("kill", help="pull the plug")
    s.add_argument("name")
    s.set_defaults(fn=cmd_kill)
    s = sub.add_parser("status")
    s.add_argument("name")
    s.add_argument("--json", action="store_true")
    s.set_defaults(fn=cmd_status)
    s = sub.add_parser("show", help="print the QEMU command line")
    s.add_argument("name")
    s.set_defaults(fn=cmd_show)
    return p


def main(argv=None):
    a = parser().parse_args(argv)
    try:
        return a.fn(a)
    except (vm.VMError, ConfigError) as e:
        print(f"svga-vm: {e}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
