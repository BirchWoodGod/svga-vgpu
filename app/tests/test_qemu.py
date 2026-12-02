import re

from svgavm import paths
from svgavm.config import VMConfig
from svgavm.qemu import D3D11_ENV, qemu_argv, qemu_env, swtpm_argv

SCRIPT = (paths.REPO_ROOT / "scripts" / "win11-vm.sh").read_text()


def opt(argv, flag):
    return [argv[i + 1] for i, a in enumerate(argv) if a == flag]


def test_install_boot(host, tmp_path):
    a = qemu_argv(VMConfig(name="g", net="user"), host, tmp_path, install_iso="/isos/win.iso")
    drives = " ".join(opt(a, "-drive"))
    assert "file=/isos/win.iso" in drives and "ide-cd,drive=cd0,bus=ide.1,id=cdwin,bootindex=2" in opt(a, "-device")
    assert opt(a, "-nic") == ["none"]  # no network during Setup
    assert f"file={tmp_path / 'setup.iso'}" in drives


def test_installed_boot(host, tmp_path):
    c = VMConfig(name="g", ram_gib=16, cpus=6, audio="pa", display="gtk")
    a = qemu_argv(c, host, tmp_path)
    assert "cdwin" not in " ".join(a)
    assert opt(a, "-nic") == ["user,model=e1000e"]
    assert opt(a, "-m") == ["16G"] and opt(a, "-smp") == ["6,cores=6"]
    assert opt(a, "-audiodev") == ["pa,id=snd0"] and opt(a, "-display") == ["gtk"]
    assert opt(a, "-pidfile") == [str(tmp_path / "qemu.pid")]
    assert qemu_argv(c, host, tmp_path, display="none")[qemu_argv(c, host, tmp_path, display="none").index("-display") + 1] == "none"


def test_same_machine_as_win11_vm_sh(host, tmp_path):
    """The app is a port of scripts/win11-vm.sh run(): keep the hardware identical."""
    a = qemu_argv(VMConfig(name="g"), host, tmp_path)
    for flag in ("-machine", "-cpu", "-global"):
        v = opt(a, flag)[0]
        assert f"{flag} {v}" in SCRIPT, f"{flag} {v} differs from win11-vm.sh"
    vmvga = [d for d in opt(a, "-device") if d.startswith("vmvga,")][0]
    assert vmvga.startswith("vmvga,3d=on,vgpu=11,vgamem_mb=128,surface_mb=2048") and "bus=pcie.0,addr=0x10" in vmvga
    for d in ("tpm-crb,tpmdev=tpm0", "usb-tablet,bus=xhci.0", "ide-hd,drive=hd0,bus=ide.0,bootindex=1"):
        assert d in SCRIPT and d in opt(a, "-device")


def test_d3d11_preset_matches_script(host, tmp_path):
    for k, v in D3D11_ENV.items():
        if k == "VMVGA_GUESTINFO":
            assert v in SCRIPT
        else:
            assert re.search(rf"{k}=\$\{{{k}:-{re.escape(v)}\}}", SCRIPT), k
    env = qemu_env(VMConfig(name="g", d3d11=True), host, tmp_path, {"VMVGA_GUESTINFO": "x=1"})
    assert env["VMVGA_GUESTINFO"].endswith(";x=1") and env["VMVGA_CAP2_EXTRA"] == "0x10000"
    assert "VMVGA_CAP2_EXTRA" not in qemu_env(VMConfig(name="g"), host, tmp_path, {})


def test_caches_stay_in_vm_dir(host, tmp_path):
    env = qemu_env(VMConfig(name="g"), host, tmp_path, {"HOME": "/home/x", "LD_LIBRARY_PATH": "/opt"})
    for k in ("XDG_CACHE_HOME", "MESA_SHADER_CACHE_DIR", "DXVK_STATE_CACHE_PATH"):
        assert env[k].startswith(str(tmp_path)), k
    assert env["LD_LIBRARY_PATH"] == f"{host.prefix / 'lib'}:/opt"


def test_swtpm(host, tmp_path):
    a = swtpm_argv(host, tmp_path)
    assert "--tpm2" in a and "--terminate" in a and f"dir={tmp_path / 'tpm'}" in a


def test_pick_audio(tmp_path):
    from svgavm.qemu import pick_audio
    env = {"XDG_RUNTIME_DIR": str(tmp_path)}
    assert pick_audio("pipewire", env) == "none"
    (tmp_path / "pulse").mkdir()
    (tmp_path / "pulse" / "native").write_text("")
    assert pick_audio("pipewire", env) == "pa"
    (tmp_path / "pipewire-0").write_text("")
    assert pick_audio("pipewire", env) == "pipewire" and pick_audio("pa", env) == "pa"
    assert pick_audio("none", env) == "none"
