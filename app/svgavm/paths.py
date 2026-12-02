"""Where things live: the app's data and config dirs, the patched QEMU, OVMF, swtpm.

Everything is per user. VMs go to $XDG_DATA_HOME/svga-vgpu/vms/<name>/ unless
SVGA_VM_HOME says otherwise. Nothing here needs root or writes outside those dirs.
"""
import os
import shutil
from dataclasses import dataclass, field
from pathlib import Path

APP_ID = "io.github.birchwoodgod.SvgaVgpu"
REPO_ROOT = Path(__file__).resolve().parents[2]  # app/svgavm/paths.py -> repo

# OVMF builds with Secure Boot support (SMM) per distro family, as (code, vars).
# 4 MiB variants first: Windows 11 doesn't care, but the 2 MiB vars store can fill up.
OVMF_CANDIDATES = [
    ("/usr/share/edk2/x64/OVMF_CODE.secboot.4m.fd", "/usr/share/edk2/x64/OVMF_VARS.4m.fd"),  # Arch, Manjaro
    ("/usr/share/OVMF/OVMF_CODE_4M.secboot.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"),  # Debian, Ubuntu
    ("/usr/share/edk2/ovmf/OVMF_CODE.secboot.fd", "/usr/share/edk2/ovmf/OVMF_VARS.fd"),  # Fedora, RHEL
    ("/usr/share/qemu/ovmf-x86_64-smm-ms-code.bin", "/usr/share/qemu/ovmf-x86_64-smm-ms-vars.bin"),  # openSUSE
    ("/usr/share/OVMF/OVMF_CODE.secboot.fd", "/usr/share/OVMF/OVMF_VARS.fd"),  # older Debian/Ubuntu
]


def _xdg(var, default):
    v = os.environ.get(var)
    return Path(v) if v and os.path.isabs(v) else Path.home() / default


def data_dir() -> Path:
    return _xdg("XDG_DATA_HOME", ".local/share") / "svga-vgpu"


def config_dir() -> Path:
    return _xdg("XDG_CONFIG_HOME", ".config") / "svga-vgpu"


def vm_home() -> Path:
    v = os.environ.get("SVGA_VM_HOME")
    return Path(v) if v else data_dir() / "vms"


def _which(name, extra=()):
    for d in extra:
        p = Path(d) / name
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
    return shutil.which(name) or next(
        (str(Path(d) / name) for d in ("/usr/sbin", "/usr/bin", "/sbin") if os.access(Path(d) / name, os.X_OK)), None)


def qemu_prefix() -> Path:
    """The patched QEMU (vmvga + DXVK-native). Distro QEMU can't be used: vmvga is out of tree.

    Search order: $SVGA_QEMU_PREFIX, the bundle ($APPDIR/usr or /app in Flatpak), the
    repo's build/prefix (scripts/build.sh)."""
    cands = []
    if os.environ.get("SVGA_QEMU_PREFIX"):
        cands.append(Path(os.environ["SVGA_QEMU_PREFIX"]))
    if os.environ.get("APPDIR"):
        cands.append(Path(os.environ["APPDIR"]) / "usr")
    cands += [Path("/app"), REPO_ROOT / "build" / "prefix"]
    for c in cands:
        if (c / "bin" / "qemu-system-x86_64").is_file():
            return c
    return cands[0] if os.environ.get("SVGA_QEMU_PREFIX") else REPO_ROOT / "build" / "prefix"


@dataclass
class HostPaths:
    """Resolved host binaries and firmware. Fields are None when not found."""
    prefix: Path
    qemu: str = None
    qemu_img: str = None
    swtpm: str = None
    ovmf_code: str = None
    ovmf_vars: str = None
    xorriso: str = None
    sevenzip: str = None
    cabextract: str = None
    mformat: str = None
    mtype: str = None
    sfdisk: str = None
    setsid: str = None
    missing: list = field(default_factory=list)

    @property
    def lib_dir(self):
        return str(self.prefix / "lib")


def find_ovmf():
    code = os.environ.get("OVMF_CODE")
    vars_ = os.environ.get("OVMF_VARS")
    if code and vars_:
        return code, vars_
    for c, v in OVMF_CANDIDATES:
        if v and os.path.isfile(c) and os.path.isfile(v):
            return c, v
    return None, None


def find_host() -> HostPaths:
    pre = qemu_prefix()
    h = HostPaths(prefix=pre)
    q = pre / "bin" / "qemu-system-x86_64"
    h.qemu = str(q) if q.is_file() else None
    qi = pre / "bin" / "qemu-img"
    h.qemu_img = str(qi) if qi.is_file() else _which("qemu-img")
    h.swtpm = _which("swtpm")
    h.ovmf_code, h.ovmf_vars = find_ovmf()
    h.xorriso = _which("xorriso")
    h.sevenzip = _which("7z") or _which("7zz")
    h.cabextract = _which("cabextract")
    h.mformat = _which("mformat")
    h.mtype = _which("mtype")
    h.sfdisk = _which("sfdisk")
    h.setsid = _which("setsid")
    for k in ("qemu", "qemu_img", "swtpm", "ovmf_code", "xorriso", "mformat", "mtype", "sfdisk", "setsid"):
        if not getattr(h, k):
            h.missing.append(k)
    return h
