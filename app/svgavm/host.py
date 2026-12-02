"""Host checks ("doctor"): what works, what's missing, and the exact fix for each.

The app never runs anything as root itself. Fixes that need root are shown as one
command (app/host-setup.sh run with pkexec or sudo) for the user to run.
"""
import os
from dataclasses import dataclass
from pathlib import Path

from .paths import REPO_ROOT, HostPaths

HOST_SETUP = REPO_ROOT / "app" / "host-setup.sh"


@dataclass
class Check:
    key: str
    title: str
    ok: bool
    detail: str = ""
    fix: str = ""  # what to do; a shell command when there is one
    root: bool = False  # the fix needs root
    required: bool = True  # VMs can't start without it


def _read(p):
    try:
        return Path(p).read_text().strip()
    except OSError:
        return None


def meminfo_gib(root="/"):
    t = _read(os.path.join(root, "proc/meminfo")) or ""
    for line in t.splitlines():
        if line.startswith("MemTotal:"):
            return int(line.split()[1]) / (1024 * 1024)
    return 0.0


def check_all(host: HostPaths, root="/"):
    """root: filesystem root to inspect (tests pass a fake tree)."""
    r = lambda p: os.path.join(root, p.lstrip("/"))  # noqa: E731
    out = []
    setup_cmd = f"pkexec {HOST_SETUP}"

    kvm = r("/dev/kvm")
    if not os.path.exists(kvm):
        out.append(Check("kvm", "KVM (hardware virtualisation)", False,
                         "/dev/kvm is missing: virtualisation is off in the firmware (BIOS/UEFI: "
                         "'SVM'/'AMD-V' or 'VT-x') or the kvm module isn't loaded.",
                         "Turn on virtualisation in the firmware settings, then reboot."))
    elif not os.access(kvm, os.R_OK | os.W_OK):
        out.append(Check("kvm", "KVM (hardware virtualisation)", False,
                         "/dev/kvm exists but this user can't open it (Debian/Ubuntu ship it 0660 root:kvm).",
                         setup_cmd + "   # adds you to the 'kvm' group; log out and in afterwards", root=True))
    else:
        out.append(Check("kvm", "KVM (hardware virtualisation)", True, "/dev/kvm is usable"))

    bd = _read(r("/sys/module/kvm/parameters/enable_vmware_backdoor"))
    if bd == "Y":
        out.append(Check("backdoor", "KVM VMware backdoor", True, "kvm.enable_vmware_backdoor=Y"))
    else:
        # Built-in modules have no 'initstate' in sysfs; their parameters only come from the cmdline.
        builtin = os.path.isdir(r("/sys/module/kvm")) and not os.path.exists(r("/sys/module/kvm/initstate"))
        detail = ("The VMware graphics driver talks to the host over VMware's I/O port "
                  "('backdoor'), which KVM only allows with kvm.enable_vmware_backdoor=1. "
                  "It can't be changed while the kvm module is loaded.")
        fix = (setup_cmd + "   # writes /etc/modprobe.d/svga-vgpu-kvm.conf, then reload kvm or reboot"
               if not builtin else
               "Add kvm.enable_vmware_backdoor=1 to the kernel command line (see your distro's boot loader docs) "
               "or run " + setup_cmd + " if kvm is a module, then reboot.")
        out.append(Check("backdoor", "KVM VMware backdoor", False, detail, fix, root=True))

    out.append(Check("qemu", "QEMU with the vmvga 3D device", bool(host.qemu),
                     host.qemu or f"not found under {host.prefix}",
                     "" if host.qemu else
                     f"Build it once, as your user: {REPO_ROOT / 'scripts' / 'build.sh'} "
                     "(or set SVGA_QEMU_PREFIX). Release builds bundle it."))
    out.append(Check("ovmf", "UEFI firmware (OVMF, Secure Boot build)", bool(host.ovmf_code),
                     f"{host.ovmf_code} + {host.ovmf_vars}" if host.ovmf_code else "no OVMF_CODE*secboot* found",
                     "" if host.ovmf_code else
                     "Install your distro's OVMF/edk2-ovmf package, or set OVMF_CODE and OVMF_VARS.",
                     root=not host.ovmf_code))
    out.append(Check("swtpm", "TPM 2.0 emulator (swtpm)", bool(host.swtpm), host.swtpm or "not found",
                     "" if host.swtpm else "Install your distro's swtpm package.", root=not host.swtpm))
    tools = {"qemu_img": "qemu-img", "xorriso": "xorriso", "mformat": "mtools", "mtype": "mtools",
             "sfdisk": "util-linux (sfdisk)", "setsid": "util-linux (setsid)"}
    miss = sorted({pkg for k, pkg in tools.items() if not getattr(host, k)})
    out.append(Check("tools", "Disk and ISO tools", not miss,
                     "all found" if not miss else "missing: " + ", ".join(miss),
                     "" if not miss else "Install: " + ", ".join(miss), root=bool(miss)))
    drv_miss = [n for n, v in (("7z", host.sevenzip), ("cabextract", host.cabextract)) if not v]
    out.append(Check("drivertools", "Driver extraction tools (7z, cabextract)", not drv_miss,
                     "all found" if not drv_miss else "missing: " + ", ".join(drv_miss),
                     "" if not drv_miss else "Install: " + ", ".join(drv_miss) +
                     " (only needed to add the VMware graphics driver)", root=bool(drv_miss), required=False))

    icds = [p for d in ("/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d")
            if os.path.isdir(r(d)) for p in os.listdir(r(d)) if p.endswith(".json")]
    out.append(Check("vulkan", "Vulkan driver on the host", bool(icds),
                     ", ".join(sorted(icds)) if icds else "no Vulkan ICD found",
                     "" if icds else "Install your GPU's Vulkan driver (Mesa: vulkan-radeon / vulkan-intel).",
                     root=not icds))
    gib = meminfo_gib(root)
    out.append(Check("ram", "Memory", gib >= 12, f"{gib:.0f} GiB",
                     "" if gib >= 12 else "Windows 11 plus a game wants 8 GiB for the VM; 12 GiB+ on the host.",
                     required=False))
    return out


def ready(checks):
    return all(c.ok for c in checks if c.required)
