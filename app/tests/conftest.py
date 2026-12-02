"""Tests never touch $HOME: every VM, config and cache dir lives under pytest's tmp dir.
Run from the repo: python -m pytest app/tests --basetemp=<somewhere short in your workspace>
(UNIX socket paths must stay under 108 bytes)."""
import os
import shutil
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from svgavm.paths import HostPaths  # noqa: E402

FAKES = Path(__file__).parent / "fakes"


@pytest.fixture
def env(tmp_path, monkeypatch):
    for k, sub in (("HOME", "home"), ("XDG_DATA_HOME", "data"), ("XDG_CONFIG_HOME", "config"),
                   ("XDG_CACHE_HOME", "cache"), ("MESA_SHADER_CACHE_DIR", "mesa")):
        (tmp_path / sub).mkdir()
        monkeypatch.setenv(k, str(tmp_path / sub))
    monkeypatch.setenv("SVGA_VM_HOME", str(tmp_path / "vms"))
    log = tmp_path / "fake.log"
    monkeypatch.setenv("FAKE_QEMU_LOG", str(log))
    for k in ("VMVGA_GUESTINFO", "VMVGA_CAP2_EXTRA", "VMVGA_DEVCAP_OVERRIDE"):
        monkeypatch.delenv(k, raising=False)
    return tmp_path


@pytest.fixture
def host(tmp_path):
    vars_ = tmp_path / "OVMF_VARS.fd"
    vars_.write_bytes(b"\0" * 4096)
    which = lambda n: shutil.which(n) or next((f"{d}/{n}" for d in ("/usr/sbin", "/usr/bin") if os.access(f"{d}/{n}", os.X_OK)), None)  # noqa: E731
    h = HostPaths(prefix=tmp_path / "prefix", qemu=str(FAKES / "qemu-system-x86_64"),
                  qemu_img=str(FAKES / "qemu-img"), swtpm=str(FAKES / "swtpm"),
                  ovmf_code="/fake/OVMF_CODE.secboot.fd", ovmf_vars=str(vars_),
                  xorriso=which("xorriso"), sevenzip=which("7z"), cabextract=which("cabextract"),
                  mformat=which("mformat"), mtype=which("mtype"), sfdisk=which("sfdisk"), setsid=which("setsid"))
    return h


@pytest.fixture
def iso(tmp_path):
    p = tmp_path / "Win11_test.iso"
    p.write_bytes(b"not really an ISO")
    return p


def need(*tools):
    miss = [t for t in tools if not (shutil.which(t) or os.access(f"/usr/sbin/{t}", os.X_OK))]
    return pytest.mark.skipif(bool(miss), reason="needs " + ", ".join(miss))
