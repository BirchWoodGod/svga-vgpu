"""QEMU and swtpm command lines. Port of scripts/win11-vm.sh run(); keep the two in step.

Pure functions: they only build argv/env lists, so they are tested without running anything.
"""
import os
from pathlib import Path

from .config import VMConfig
from .paths import HostPaths

# WIN11_D3D11=1 in scripts/win11-vm.sh: experimental, claims host support vmvga/DXVK
# may lack (docs/windows11.md, "D3D11: root cause and fix").
D3D11_ENV = {
    "VMVGA_CAP2_EXTRA": "0x10000",
    "VMVGA_DEVCAP_OVERRIDE": "148=0xe1,149=0x1e3,150=0x1e3,151=0x1e3,198=0xe3,199=0xe3",
    "VMVGA_GUESTINFO": "svga.wddm.enableWDDMv2_0=FALSE;svga.wddm.enableWDDMv1_3=TRUE",
}


def files(d: Path):
    """Everything the VM keeps in its folder."""
    return {
        "disk": d / "disk.qcow2",
        "vars": d / "vars.fd",
        "tpm": d / "tpm",
        "tpm_sock": d / "tpm.sock",
        "swtpm_pid": d / "swtpm.pid",
        "qmp": d / "qmp.sock",
        "pid": d / "qemu.pid",
        "setup": d / "setup",
        "setup_iso": d / "setup.iso",
        "xfer": d / "xfer.img",
        "logs": d / "logs",
        "cache": d / "cache",
    }


def swtpm_argv(host: HostPaths, d: Path):
    f = files(d)
    return [host.swtpm or "swtpm", "socket", "--tpm2", "--tpmstate", f"dir={f['tpm']}",
            "--ctrl", f"type=unixio,path={f['tpm_sock']}", "--terminate", "--daemon",
            "--pid", f"file={f['swtpm_pid']}", "--log", f"file={f['logs'] / 'swtpm.log'}"]


def qemu_env(cfg: VMConfig, host: HostPaths, d: Path, base_env: dict):
    """Environment for QEMU. Shader caches stay in the VM folder, never in ~/.cache."""
    f = files(d)
    env = dict(base_env)
    env.update({
        "LD_LIBRARY_PATH": host.lib_dir + (":" + base_env["LD_LIBRARY_PATH"] if base_env.get("LD_LIBRARY_PATH") else ""),
        "XDG_CACHE_HOME": str(f["cache"]),
        "MESA_SHADER_CACHE_DIR": str(f["cache"] / "mesa"),
        "DXVK_STATE_CACHE_PATH": str(f["cache"]),
        "DXVK_LOG_PATH": str(f["logs"]),
        "VMVGA_DUMP_DIR": str(d / "framedump"),
    })
    if cfg.d3d11:
        # Same as win11-vm.sh: the caller's CAP2/DEVCAP values win, extra GUESTINFO is appended.
        env["VMVGA_CAP2_EXTRA"] = base_env.get("VMVGA_CAP2_EXTRA") or D3D11_ENV["VMVGA_CAP2_EXTRA"]
        env["VMVGA_DEVCAP_OVERRIDE"] = base_env.get("VMVGA_DEVCAP_OVERRIDE") or D3D11_ENV["VMVGA_DEVCAP_OVERRIDE"]
        extra = base_env.get("VMVGA_GUESTINFO")
        env["VMVGA_GUESTINFO"] = D3D11_ENV["VMVGA_GUESTINFO"] + (";" + extra if extra else "")
    return env


def pick_audio(want, env):
    """QEMU exits if its audio backend can't connect: fall back to what this session has."""
    rt = env.get("XDG_RUNTIME_DIR", "")
    have = {"pipewire": bool(rt) and os.path.exists(os.path.join(rt, env.get("PIPEWIRE_REMOTE", "pipewire-0"))),
            "pa": bool(rt) and os.path.exists(os.path.join(rt, "pulse", "native")),
            "alsa": os.path.isdir("/dev/snd"), "none": True}
    for a in (want, "pipewire", "pa", "none"):
        if have.get(a):
            return a
    return "none"


def qemu_argv(cfg: VMConfig, host: HostPaths, d: Path, install_iso=None, display=None, audio=None):
    """install_iso: attach the Windows ISO as a second boot device (first boot only).
    display: override cfg.display (e.g. "none" for tests); audio: override cfg.audio."""
    f = files(d)
    net = "none" if install_iso else cfg.net  # no network during Setup: no forced online account, no updates
    a = [host.qemu or "qemu-system-x86_64",
         "-name", f"svga-{cfg.name},process=svga-{cfg.name}",
         "-machine", "q35,smm=on,vmport=on,accel=kvm",
         "-cpu", "host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_time",
         "-smp", f"{cfg.cpus},cores={cfg.cpus}", "-m", f"{cfg.ram_gib}G",
         "-global", "driver=cfi.pflash01,property=secure,value=on",
         "-drive", f"if=pflash,format=raw,readonly=on,file={host.ovmf_code}",
         "-drive", f"if=pflash,format=raw,file={f['vars']}",
         "-chardev", f"socket,id=chrtpm,path={f['tpm_sock']}",
         "-tpmdev", "emulator,id=tpm0,chardev=chrtpm", "-device", "tpm-crb,tpmdev=tpm0",
         "-drive", f"if=none,id=hd0,format=qcow2,discard=unmap,file={f['disk']}",
         "-device", "ide-hd,drive=hd0,bus=ide.0,bootindex=1"]
    if install_iso:
        a += ["-drive", f"if=none,id=cd0,media=cdrom,readonly=on,file={install_iso}",
              "-device", "ide-cd,drive=cd0,bus=ide.1,id=cdwin,bootindex=2"]
    if f["setup_iso"].exists() or install_iso:
        a += ["-drive", f"if=none,id=cd1,media=cdrom,readonly=on,file={f['setup_iso']}",
              "-device", "ide-cd,drive=cd1,bus=ide.2,id=cdsetup"]
    a += ["-drive", f"if=none,id=xfer,format=raw,file={f['xfer']}",
          "-device", "qemu-xhci,id=xhci", "-device", "usb-storage,drive=xfer,bus=xhci.0",
          "-device", "usb-tablet,bus=xhci.0",
          "-vga", "none",
          "-device", f"vmvga,3d=on,vgpu={cfg.vgpu},vgamem_mb=128,surface_mb=2048,debug=off,bus=pcie.0,addr=0x10",
          "-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=snd0",
          "-audiodev", f"{audio or cfg.audio},id=snd0"]
    a += ["-nic", "user,model=e1000e"] if net == "user" else ["-nic", "none"]
    a += ["-display", display or cfg.display,
          "-qmp", f"unix:{f['qmp']},server=on,wait=off",
          "-pidfile", str(f["pid"])]
    return a
