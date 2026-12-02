import os
from pathlib import Path

from svgavm import host as hostmod


def fake_root(tmp_path, kvm=True, kvm_mode=0o666, backdoor="Y", module=True, icd=True, mem_kib=32 * 1024 * 1024):
    r = tmp_path / "root"
    (r / "dev").mkdir(parents=True)
    if kvm:
        (r / "dev/kvm").write_text("")
        os.chmod(r / "dev/kvm", kvm_mode)
    p = r / "sys/module/kvm/parameters"
    p.mkdir(parents=True)
    if backdoor is not None:
        (p / "enable_vmware_backdoor").write_text(backdoor + "\n")
    if module:
        (r / "sys/module/kvm/initstate").write_text("live\n")
    if icd:
        (r / "usr/share/vulkan/icd.d").mkdir(parents=True)
        (r / "usr/share/vulkan/icd.d/radeon_icd.json").write_text("{}")
    (r / "proc").mkdir()
    (r / "proc/meminfo").write_text(f"MemTotal: {mem_kib} kB\n")
    return str(r)


def by_key(checks):
    return {c.key: c for c in checks}


def test_all_good(tmp_path, host):
    c = hostmod.check_all(host, fake_root(tmp_path))
    assert hostmod.ready(c), [x for x in c if not x.ok]


def test_no_kvm(tmp_path, host):
    c = by_key(hostmod.check_all(host, fake_root(tmp_path, kvm=False)))
    assert not c["kvm"].ok and "firmware" in c["kvm"].fix and not c["kvm"].root


def test_kvm_not_accessible(tmp_path, host):
    if os.getuid() == 0:
        return
    c = by_key(hostmod.check_all(host, fake_root(tmp_path, kvm_mode=0o000)))
    assert not c["kvm"].ok and c["kvm"].root and "host-setup.sh" in c["kvm"].fix


def test_backdoor_off_module(tmp_path, host):
    cs = hostmod.check_all(host, fake_root(tmp_path, backdoor="N"))
    c = by_key(cs)["backdoor"]
    assert not c.ok and c.root and c.fix.startswith("pkexec ") and "host-setup.sh" in c.fix
    assert not hostmod.ready(cs)


def test_backdoor_off_builtin(tmp_path, host):
    c = by_key(hostmod.check_all(host, fake_root(tmp_path, backdoor="N", module=False)))["backdoor"]
    assert "kernel command line" in c.fix


def test_missing_bits(tmp_path, host):
    host.qemu = None
    host.swtpm = None
    host.sevenzip = None
    c = by_key(hostmod.check_all(host, fake_root(tmp_path, icd=False, mem_kib=8 * 1024 * 1024)))
    assert not c["qemu"].ok and "build.sh" in c["qemu"].fix and not c["qemu"].root
    assert not c["swtpm"].ok and c["swtpm"].root
    assert not c["drivertools"].ok and not c["drivertools"].required
    assert not c["vulkan"].ok and not c["ram"].ok


def test_host_setup_script_is_posix_sh():
    p = Path(hostmod.HOST_SETUP)
    assert p.read_text().startswith("#!/bin/sh") and os.access(p, os.X_OK)
