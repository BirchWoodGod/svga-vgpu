"""VM lifecycle: create, import, start, stop, status. Used by the CLI and the GUI.

Every side effect goes through an Actions object. DryRun records the steps
instead of doing them, which is what `--dry-run` prints and what the tests check.
"""
import os
import shlex
import shutil
import signal
import subprocess
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

from . import config, unattend
from .config import VMConfig
from .paths import HostPaths, find_host
from .qemu import files, pick_audio, qemu_argv, qemu_env, swtpm_argv
from .qmp import QMP, QMPError

VMWARE_NOTICE = (
    "The VMware SVGA graphics driver is VMware (Broadcom) software. svga-vgpu does not ship it. "
    "Broadcom's current product terms say VMware Tools may not be used with any hypervisor other "
    "than VMware's, which includes this app (QEMU). Only add it if you have checked that you may "
    "use it this way. Without it Windows runs with basic graphics (no 3D)."
)


class VMError(RuntimeError):
    pass


class Actions:
    """Does things for real."""
    dry = False

    def __init__(self, log=print):
        self.log = log

    def mkdir(self, p):
        Path(p).mkdir(parents=True, exist_ok=True)

    def write(self, p, text, mode=None):
        Path(p).write_text(text)
        if mode is not None:
            os.chmod(p, mode)

    def copy(self, src, dst):
        if Path(src).is_dir():
            shutil.copytree(src, dst, dirs_exist_ok=True)
        else:
            shutil.copyfile(src, dst)

    def run(self, argv, env=None, input=None):
        r = subprocess.run(argv, env=env, input=input, text=True, capture_output=True)
        if r.returncode:
            raise VMError(f"{shlex.join(map(str, argv))} failed ({r.returncode}): {r.stderr.strip() or r.stdout.strip()}")
        return r.stdout

    def spawn(self, argv, env, log_path, pid_path):
        """Start a process that outlives us: `setsid -f` detaches it (no zombies in the GUI),
        and the shell writes its PID (= the program's, after exec) to pid_path."""
        with open(log_path, "ab") as lf:
            r = subprocess.run([argv[0], "-f", "sh", "-c", 'echo $$ >"$0"; exec "$@"', str(pid_path)] + argv[2:],
                               env=env, stdin=subprocess.DEVNULL, stdout=lf, stderr=subprocess.STDOUT)
        if r.returncode:
            raise VMError(f"could not start {argv[2]} (exit {r.returncode}); see {log_path}")

    def save(self, cfg):
        config.save(cfg)


class DryRun(Actions):
    """Records what would happen; changes nothing."""
    dry = True

    def __init__(self, log=print):
        super().__init__(log)
        self.steps = []

    def _rec(self, *step):
        self.steps.append(step)
        self.log("would " + " ".join(str(s) for s in step))

    def mkdir(self, p):
        self._rec("mkdir", p)

    def write(self, p, text, mode=None):
        self._rec("write", p, f"({len(text)} bytes)")

    def copy(self, src, dst):
        self._rec("copy", src, dst)

    def run(self, argv, env=None, input=None):
        self._rec("run", shlex.join(map(str, argv)))
        return ""

    def spawn(self, argv, env, log_path, pid_path):
        extra = {k: v for k, v in env.items() if os.environ.get(k) != v}
        self._rec("spawn", " ".join(f"{k}={shlex.quote(v)}" for k, v in sorted(extra.items())),
                  shlex.join(map(str, argv)))

    def save(self, cfg):
        self._rec("save", config.vm_dir(cfg.name) / "vm.json")


def _need(host: HostPaths, *keys):
    miss = [k for k in keys if not getattr(host, k)]
    if miss:
        raise VMError("missing on this system: " + ", ".join(miss) + " (run: svga-vm doctor)")


# ---------- driver (user-supplied VMware Tools ISO) ----------

def driver_name(cab_member):
    """VmVideo.cab member -> name the INF expects: '_vm3dmp_release.sys_Win10.sys' -> 'vm3dmp-release.sys'.
    Same rules as scripts/win11-vm.sh driver()."""
    n = cab_member.lstrip("_")
    i = n.find("_Win10.")
    if i < 0:
        return None
    n = n[:i]
    for v in ("debug", "stats", "release"):
        n = n.replace(f"_{v}.", f"-{v}.")
    return n


def extract_driver(tools_iso, dest: Path, host: HostPaths, act: Actions):
    """VMware Tools ISO -> dest/vm3d (Windows 10+ variant of VmVideo.cab)."""
    if not (host.sevenzip and host.cabextract):
        raise VMError("7z and cabextract are needed to extract the driver (run: svga-vm doctor)")
    if act.dry:
        act.run([host.sevenzip, "x", tools_iso, "setup.exe"])
        act.run([host.sevenzip, "x", "setup.exe", "VmVideo.cab"])
        act.run([host.cabextract, "VmVideo.cab"])
        act.mkdir(dest / "vm3d")
        return
    with tempfile.TemporaryDirectory(dir=dest.parent) as t:
        t = Path(t)
        act.run([host.sevenzip, "x", "-y", f"-o{t / 'iso'}", str(tools_iso), "setup.exe"])
        act.run([host.sevenzip, "x", "-y", f"-o{t / 'msi'}", str(t / "iso" / "setup.exe"), "VmVideo.cab"])
        act.run([host.cabextract, "-q", "-d", str(t / "cab"), str(t / "msi" / "VmVideo.cab")])
        out = dest / "vm3d"
        out.mkdir(parents=True, exist_ok=True)
        n = 0
        for f in sorted((t / "cab").iterdir()):
            name = driver_name(f.name)
            if name:
                shutil.copyfile(f, out / name)
                n += 1
        if not (out / "vm3d.inf").is_file():
            raise VMError(f"{tools_iso}: no Windows 10+ SVGA driver (vm3d.inf) found in VmVideo.cab")
    return n


# ---------- create / import ----------

def setup_media(cfg: VMConfig, d: Path, host: HostPaths, act: Actions, tools_iso=None):
    """setup/ folder -> setup.iso: autounattend.xml, firstlogon.cmd, optional driver."""
    f = files(d)
    s = f["setup"]
    act.mkdir(s / "svgaapp")
    act.write(s / "autounattend.xml", unattend.render(cfg), mode=0o600)
    act.copy(unattend.FIRSTLOGON, s / "svgaapp" / "firstlogon.cmd")
    act.copy(unattend.ENABLE_D3D11, s / "svgaapp" / "enable-d3d11.ps1")
    if tools_iso:
        extract_driver(tools_iso, s / "svgaapp", host, act)
        cfg.driver = True
    act.run([host.xorriso, "-as", "mkisofs", "-quiet", "-J", "-R", "-V", "SVGASETUP",
             "-o", str(f["setup_iso"]), str(s)])


def xfer_disk(d: Path, host: HostPaths, act: Actions):
    """1 GiB FAT32 USB disk labelled XFER: the guest leaves its 'installed' marker here."""
    x = files(d)["xfer"]
    act.run(["truncate", "-s", "1G", str(x)])
    act.run([host.sfdisk, "-q", str(x)], input="start=2048, type=c\n")
    act.run([host.mformat, "-i", f"{x}@@1M", "-F", "-v", "XFER", "::"])


def create(cfg: VMConfig, act: Actions = None, host: HostPaths = None, tools_iso=None, accept_vmware_terms=False):
    act = act or Actions()
    host = host or find_host()
    cfg.validate()
    d = config.vm_dir(cfg.name)
    config.check_socket_paths(d)
    if (d / "vm.json").exists():
        raise VMError(f"a VM named {cfg.name!r} already exists ({d})")
    if not cfg.windows_iso:
        raise VMError("Pick a Windows 11 ISO (download it from microsoft.com/software-download/windows11)")
    iso = Path(cfg.windows_iso).expanduser()
    if not iso.is_file():
        raise VMError(f"Windows ISO not found: {iso}")
    cfg.windows_iso = str(iso.resolve())
    if tools_iso and not accept_vmware_terms:
        raise VMError(VMWARE_NOTICE + " Pass --accept-vmware-terms to add it anyway.")
    if tools_iso and not Path(tools_iso).is_file():
        raise VMError(f"VMware Tools ISO not found: {tools_iso}")
    _need(host, "qemu_img", "ovmf_code", "ovmf_vars", "xorriso", "sfdisk", "mformat")
    f = files(d)
    act.mkdir(d)
    if not act.dry:
        os.chmod(d, 0o700)
    for k in ("logs", "tpm", "cache"):
        act.mkdir(f[k])
    act.run([host.qemu_img, "create", "-q", "-f", "qcow2", str(f["disk"]), f"{cfg.disk_gib}G"])
    act.copy(host.ovmf_vars, f["vars"])
    xfer_disk(d, host, act)
    setup_media(cfg, d, host, act, tools_iso)
    cfg.state = "new"
    act.save(cfg)
    return cfg


def import_existing(cfg: VMConfig, src: Path, act: Actions = None, host: HostPaths = None, overlay=True):
    """Adopt an installed VM folder from scripts/win11-vm.sh (disk.qcow2, vars.fd, tpm/).

    overlay=True leaves the source untouched: the new disk is a qcow2 overlay on top of it
    (don't boot the source VM afterwards, or the overlay breaks), vars and TPM state are copied."""
    act = act or Actions()
    host = host or find_host()
    cfg.validate()
    src = Path(src).expanduser().resolve()
    d = config.vm_dir(cfg.name)
    config.check_socket_paths(d)
    if (d / "vm.json").exists():
        raise VMError(f"a VM named {cfg.name!r} already exists ({d})")
    for n in ("disk.qcow2", "vars.fd"):
        if not (src / n).is_file():
            raise VMError(f"{src / n} not found")
    _need(host, "qemu_img", "sfdisk", "mformat")
    f = files(d)
    act.mkdir(d)
    for k in ("logs", "cache"):
        act.mkdir(f[k])
    if overlay:
        act.run([host.qemu_img, "create", "-q", "-f", "qcow2", "-F", "qcow2", "-b", str(src / "disk.qcow2"), str(f["disk"])])
    else:
        act.run([host.qemu_img, "convert", "-O", "qcow2", str(src / "disk.qcow2"), str(f["disk"])])
    act.copy(src / "vars.fd", f["vars"])
    if (src / "tpm").is_dir():
        act.copy(src / "tpm", f["tpm"])
    else:
        act.mkdir(f["tpm"])
    xfer_disk(d, host, act)
    cfg.windows_iso = ""
    cfg.state = "installed"
    act.save(cfg)
    return cfg


# ---------- status ----------

@dataclass
class Status:
    name: str
    running: bool
    state: str  # new / installing / installed
    pid: int = None
    run_state: str = ""  # QMP: running, paused, shutdown, ...

    @property
    def label(self):
        if self.running:
            return "Installing Windows" if self.state == "installing" else "Running"
        return {"new": "Ready to install", "installing": "Install not finished", "installed": "Stopped"}[self.state]


def _pid_alive(pidfile: Path, d: Path):
    """PID from QEMU's -pidfile, only if that process is QEMU for this VM folder."""
    try:
        pid = int(pidfile.read_text().strip())
        cmd = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
    except (OSError, ValueError):
        return None
    return pid if any(str(d).encode() in a for a in cmd) else None


def install_marker(d: Path, host: HostPaths):
    """True once the guest's first logon wrote \\svgaapp\\installed.txt to the XFER disk."""
    x = files(d)["xfer"]
    if not x.exists() or not host.mtype:
        return False
    r = subprocess.run([host.mtype, "-i", f"{x}@@1M", "::/svgaapp/installed.txt"], capture_output=True)
    return r.returncode == 0


def status(name, host: HostPaths = None) -> Status:
    host = host or find_host()
    cfg = config.load(name)
    d = config.vm_dir(name)
    pid = _pid_alive(files(d)["pid"], d)
    st = Status(name, pid is not None, cfg.state, pid)
    if pid:
        try:
            with QMP(files(d)["qmp"], timeout=2) as q:
                st.run_state = q.cmd("query-status").get("status", "")
        except (OSError, QMPError):
            pass
    elif cfg.state == "installing" and install_marker(d, host):
        cfg.state = st.state = "installed"
        config.save(cfg)
    return st


# ---------- start / stop ----------

def running_vms(host=None):
    return [n for n in config.list_names() if _pid_alive(files(config.vm_dir(n))["pid"], config.vm_dir(n))]


def start(name, act: Actions = None, host: HostPaths = None, display=None, boot_keys=True, wait=20.0):
    """Start the VM detached. First start of a new VM boots the Windows ISO (installing)."""
    act = act or Actions()
    host = host or find_host()
    cfg = config.load(name)
    d = config.vm_dir(name)
    f = files(d)
    config.check_socket_paths(d)
    if _pid_alive(f["pid"], d):
        raise VMError(f"{name} is already running")
    _need(host, "qemu", "swtpm", "ovmf_code", "setsid")
    install_iso = None
    if cfg.state in ("new", "installing") and not install_marker(d, host):
        if not cfg.windows_iso or not Path(cfg.windows_iso).is_file():
            raise VMError(f"Windows ISO not found: {cfg.windows_iso!r}")
        install_iso = cfg.windows_iso
    elif cfg.state != "installed":
        cfg.state = "installed"
    env = qemu_env(cfg, host, d, dict(os.environ))
    audio = pick_audio(cfg.audio, env)
    if audio != cfg.audio:
        act.log(f"{cfg.audio} audio isn't available in this session: using {audio}")
    argv = qemu_argv(cfg, host, d, install_iso=install_iso, display=display, audio=audio)
    act.mkdir(f["cache"] / "mesa")
    act.mkdir(f["logs"])
    for p in (f["qmp"], f["tpm_sock"], f["pid"], d / "launch.pid"):  # stale files from a crash
        if p.exists() and not act.dry:
            p.unlink()
    act.run(swtpm_argv(host, d))
    try:
        launch = d / "launch.pid"
        act.spawn([host.setsid, "-f"] + argv, env, f["logs"] / "qemu.log", launch)
        if not act.dry:
            def up():
                if f["qmp"].exists() and _pid_alive(f["pid"], d):
                    return True
                lp = launch.read_text().strip() if launch.exists() else ""
                if lp.isdigit() and not _pid_alive(launch, d):  # QEMU exited early
                    time.sleep(0.2)  # let it finish writing the log
                    raise VMError("QEMU stopped right away:\n" + _tail(f["logs"] / "qemu.log"))
                return False
            _wait_for(up, wait, lambda: f"QEMU didn't come up in {wait:.0f} s:\n" + _tail(f["logs"] / "qemu.log"))
    except VMError:
        _kill_pidfile(f["swtpm_pid"])
        raise
    if install_iso:
        cfg.state = "installing"
        if boot_keys and not act.dry:
            press_boot_keys(f["qmp"])
    act.save(cfg)
    return cfg


def _tail(p, n=15):
    try:
        return "\n".join(Path(p).read_text(errors="replace").splitlines()[-n:])
    except OSError:
        return "(no log)"


def _wait_for(pred, timeout, msg, step=0.25):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if pred():
            return
        time.sleep(step)
    raise VMError(msg() if callable(msg) else msg)


def press_boot_keys(qmp_path, seconds=12.0):
    """OVMF + the Windows ISO wait for 'Press any key to boot from CD or DVD'."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            with QMP(qmp_path) as q:
                while time.monotonic() < end:
                    q.key("ret")
                    time.sleep(0.5)
        except (OSError, QMPError):
            time.sleep(0.5)


def _kill_pidfile(p):
    try:
        pid = int(Path(p).read_text().strip())
        if pid > 1:
            os.kill(pid, signal.SIGTERM)
    except (OSError, ValueError):
        pass


def stop(name, act: Actions = None, timeout=180.0, force=False):
    """ACPI power button (Windows shuts down cleanly); force: quit QEMU after timeout."""
    act = act or Actions()
    d = config.vm_dir(name)
    f = files(d)
    if act.dry:
        act._rec("qmp", f["qmp"], "system_powerdown")
        if force:
            act._rec("qmp", f["qmp"], f"quit (after {timeout:.0f} s)")
        return
    pid = _pid_alive(f["pid"], d)
    if not pid:
        raise VMError(f"{name} is not running")
    with QMP(f["qmp"]) as q:
        q.cmd("system_powerdown")
    try:
        _wait_for(lambda: not _pid_alive(f["pid"], d), timeout, f"{name} still running after {timeout:.0f} s")
    except VMError:
        if not force:
            raise
        act.log("Windows didn't shut down in time: stopping QEMU")
        kill(name)
    status(name)  # picks up the install marker


def kill(name):
    """Pull the plug (QMP quit). Like holding the power button: unsaved work in Windows is lost."""
    d = config.vm_dir(name)
    f = files(d)
    pid = _pid_alive(f["pid"], d)
    if not pid:
        raise VMError(f"{name} is not running")
    try:
        with QMP(f["qmp"]) as q:
            q.cmd("quit")
    except (OSError, QMPError):
        os.kill(pid, signal.SIGTERM)
    _wait_for(lambda: not _pid_alive(f["pid"], d), 15, f"QEMU (pid {pid}) didn't exit")
