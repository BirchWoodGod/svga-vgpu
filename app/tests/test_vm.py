import json
import subprocess

import pytest

from conftest import need
from svgavm import config, paths, vm
from svgavm.config import VMConfig

TOOLS = need("xorriso", "sfdisk", "mformat", "mtype", "mcopy", "setsid")


def log_lines(env):
    p = env / "fake.log"
    return [json.loads(x) for x in p.read_text().splitlines()] if p.exists() else []


def test_create_dry_run_changes_nothing(env, host, iso):
    act = vm.DryRun(log=lambda s: None)
    vm.create(VMConfig(name="games", windows_iso=str(iso)), act, host)
    kinds = [s[0] for s in act.steps]
    assert "save" in kinds and kinds.count("run") >= 4
    runs = " ".join(s[1] for s in act.steps if s[0] == "run")
    assert "qemu-img create -q -f qcow2" in runs and "120G" in runs and "xorriso" in runs and "mformat" in runs
    assert not (env / "vms").exists()


def test_create_validates(env, host, iso):
    with pytest.raises(vm.VMError, match="ISO not found"):
        vm.create(VMConfig(name="g", windows_iso=str(env / "missing.iso")), vm.DryRun(lambda s: None), host)
    with pytest.raises(vm.VMError, match="Pick a Windows 11 ISO"):
        vm.create(VMConfig(name="g"), vm.DryRun(lambda s: None), host)
    with pytest.raises(vm.VMError, match="accept-vmware-terms"):
        vm.create(VMConfig(name="g", windows_iso=str(iso)), vm.DryRun(lambda s: None), host, tools_iso=str(iso))
    host.xorriso = None
    with pytest.raises(vm.VMError, match="xorriso"):
        vm.create(VMConfig(name="g", windows_iso=str(iso)), vm.DryRun(lambda s: None), host)


def test_create_dry_run_with_driver(env, host, iso):
    if not (host.sevenzip and host.cabextract):
        pytest.skip("needs 7z, cabextract")
    act = vm.DryRun(log=lambda s: None)
    c = vm.create(VMConfig(name="g", windows_iso=str(iso)), act, host, tools_iso=str(iso), accept_vmware_terms=True)
    assert c.driver and any("VmVideo.cab" in s[1] for s in act.steps if s[0] == "run")


@TOOLS
def test_create_for_real(env, host, iso):
    c = vm.create(VMConfig(name="games", windows_iso=str(iso), password="pw"), vm.Actions(lambda s: None), host)
    d = config.vm_dir("games")
    for n in ("disk.qcow2", "vars.fd", "setup.iso", "xfer.img", "setup/autounattend.xml",
              "setup/svgaapp/firstlogon.cmd", "setup/svgaapp/enable-d3d11.ps1"):
        assert (d / n).exists(), n
    assert oct(d.stat().st_mode & 0o777) == "0o700"
    assert config.load("games").state == "new" and c.windows_iso == str(iso)
    with pytest.raises(vm.VMError, match="already exists"):
        vm.create(VMConfig(name="games", windows_iso=str(iso)), vm.Actions(lambda s: None), host)


def test_driver_names():
    assert vm.driver_name("_vm3dmp_release.sys_Win10.4C60EBF3") == "vm3dmp-release.sys"
    assert vm.driver_name("_vm3d.inf_Win10.4C60EBF3") == "vm3d.inf"
    assert vm.driver_name("_vm3dum64_10_debug.dll_Win10.X") == "vm3dum64_10-debug.dll"
    assert vm.driver_name("_vm3d.cat_Win8.5915DE75") is None


def test_driver_names_match_win11_vm_sh_output():
    """Same names as the shell script produced for the test VM (only if both folders are around)."""
    ws = paths.REPO_ROOT
    while ws.name and not (ws / "DUMP").is_dir():
        ws = ws.parent
    cab, done = ws / "DUMP/vmware-tools/video", ws / "vms/w11/setup/svga/vm3d"
    if not (cab.is_dir() and done.is_dir()):
        pytest.skip("no extracted driver on this machine")
    mine = {vm.driver_name(f.name) for f in cab.iterdir()} - {None}
    assert mine == {f.name for f in done.iterdir()}


def started(env, host, iso, monkeypatch, name="games"):
    keys = []
    monkeypatch.setattr(vm, "press_boot_keys", lambda p: keys.append(p))
    vm.create(VMConfig(name=name, windows_iso=str(iso)), vm.Actions(lambda s: None), host)
    c = vm.start(name, vm.Actions(lambda s: None), host, display="none")
    return c, keys


@TOOLS
def test_lifecycle(env, host, iso, monkeypatch):
    c, keys = started(env, host, iso, monkeypatch)
    assert c.state == "installing" and len(keys) == 1
    s = vm.status("games", host)
    assert s.running and s.run_state == "running" and s.label == "Installing Windows"
    assert vm.running_vms(host) == ["games"]
    with pytest.raises(vm.VMError, match="already running"):
        vm.start("games", vm.Actions(lambda s: None), host)
    argv = [x for x in log_lines(env) if "argv" in x][-1]
    assert "cdwin" in " ".join(argv["argv"]) and argv["env"]["XDG_CACHE_HOME"].startswith(str(env))
    assert any("swtpm" in x for x in log_lines(env))

    vm.stop("games", timeout=10)
    assert not vm.status("games", host).running
    assert config.load("games").state == "installing"  # no marker yet

    # the guest's first logon writes the marker to the XFER disk
    d = config.vm_dir("games")
    x = d / "xfer.img"
    m = env / "installed.txt"
    m.write_text("2026-12-02\n")
    subprocess.run(["mmd", "-i", f"{x}@@1M", "::/svgaapp"], check=True)
    subprocess.run(["mcopy", "-i", f"{x}@@1M", str(m), "::/svgaapp/installed.txt"], check=True)
    assert vm.status("games", host).state == "installed"

    vm.start("games", vm.Actions(lambda s: None), host, display="none")
    argv = [x for x in log_lines(env) if "argv" in x][-1]["argv"]
    assert "cdwin" not in " ".join(argv) and "user,model=e1000e" in argv
    vm.kill("games")
    assert not vm.status("games", host).running
    assert any(x.get("qmp") == "quit" for x in log_lines(env))


@TOOLS
def test_stop_timeout_and_force(env, host, iso, monkeypatch):
    monkeypatch.setenv("FAKE_QEMU_SHUTDOWN_S", "30")
    started(env, host, iso, monkeypatch)
    with pytest.raises(vm.VMError, match="still running"):
        vm.stop("games", timeout=1)
    vm.stop("games", timeout=1, force=True)
    assert not vm.status("games", host).running


@TOOLS
def test_start_failure_reports_log(env, host, iso, monkeypatch):
    monkeypatch.setenv("FAKE_QEMU_FAIL", "1")
    with pytest.raises(vm.VMError, match="fake failure"):
        started(env, host, iso, monkeypatch)
    assert not vm.status("games", host).running


def test_start_dry_run(env, host, iso):
    config.save(VMConfig(name="g", windows_iso=str(iso)))
    act = vm.DryRun(lambda s: None)
    vm.start("g", act, host)
    spawn = [s for s in act.steps if s[0] == "spawn"][0]
    assert "setsid -f" in spawn[2] and "MESA_SHADER_CACHE_DIR=" in spawn[1]
    assert not (config.vm_dir("g") / "qemu.pid").exists()


@TOOLS
def test_import_overlay(env, host, tmp_path):
    src = tmp_path / "old"
    (src / "tpm").mkdir(parents=True)
    (src / "disk.qcow2").write_bytes(b"base")
    (src / "vars.fd").write_bytes(b"vars")
    (src / "tpm" / "tpm2-00.permall").write_bytes(b"t")
    c = vm.import_existing(VMConfig(name="w11"), src, vm.Actions(lambda s: None), host)
    d = config.vm_dir("w11")
    assert c.state == "installed" and (d / "tpm/tpm2-00.permall").exists() and (d / "vars.fd").read_bytes() == b"vars"
    assert (src / "disk.qcow2").read_bytes() == b"base"
    assert any("-b " + str(src / "disk.qcow2") in x.get("qemu_img", "") for x in log_lines(env))
