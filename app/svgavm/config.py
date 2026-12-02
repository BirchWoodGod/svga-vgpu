"""The VM model: one directory per VM with a vm.json next to the disk."""
import json
import os
import re
from dataclasses import asdict, dataclass, fields
from pathlib import Path

from . import paths

NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,31}$")
EDITIONS = {
    # Microsoft's public generic installation keys: they select the edition and
    # install, but never activate. The user activates with their own licence.
    "Pro": "VK7JG-NPHTM-C97JM-9MPGT-3V66T",
    "Home": "YTMG3-N6DKC-DKB77-7M9GH-8HVX7",
}
STATES = ("new", "installing", "installed")
# AF_UNIX socket paths must be shorter than 108 bytes (sun_path).
MAX_SOCK = 107


class ConfigError(ValueError):
    pass


@dataclass
class VMConfig:
    name: str
    windows_iso: str = ""
    disk_gib: int = 120
    ram_gib: int = 8
    cpus: int = 4
    edition: str = "Pro"
    product_key: str = ""  # empty: generic key for the edition (unactivated)
    username: str = "Player"
    password: str = ""  # empty: no password
    autologon: bool = True
    language: str = "en-US"  # must exist in the ISO
    locale: str = "en-US"  # formats + keyboard
    net: str = "user"  # user (NAT via slirp) or none; always none while installing
    display: str = "gtk"  # gtk (window), spice-app, none (headless)
    audio: str = "pipewire"  # pipewire, pa, alsa, none
    d3d11: bool = False  # experimental WIN11_D3D11 preset (docs/windows11.md)
    vgpu: int = 11
    driver: bool = False  # VMware SVGA driver extracted into setup/ (user-supplied Tools ISO)
    state: str = "new"
    version: int = 1

    def validate(self):
        if not NAME_RE.match(self.name):
            raise ConfigError("name: 1-32 letters, digits, '.', '_' or '-', starting with a letter or digit")
        if not 64 <= self.disk_gib <= 4096:
            raise ConfigError("disk_gib: 64..4096 (Windows 11 needs at least 64 GB)")
        if not 4 <= self.ram_gib <= 1024:
            raise ConfigError("ram_gib: 4..1024 (Windows 11 needs at least 4 GB)")
        if not 2 <= self.cpus <= 256:
            raise ConfigError("cpus: 2..256 (Windows 11 needs at least 2)")
        if self.edition not in EDITIONS:
            raise ConfigError("edition: one of " + ", ".join(EDITIONS))
        if self.product_key and not re.match(r"^([A-Z0-9]{5}-){4}[A-Z0-9]{5}$", self.product_key):
            raise ConfigError("product_key: XXXXX-XXXXX-XXXXX-XXXXX-XXXXX")
        if not re.match(r"^[A-Za-z0-9 ._-]{1,20}$", self.username) or self.username.strip() != self.username:
            raise ConfigError("username: 1-20 letters, digits, spaces, '.', '_' or '-'")
        if self.username.lower() in ("administrator", "guest", "defaultaccount", "system"):
            raise ConfigError("username: that name is reserved by Windows")
        for k in ("language", "locale"):
            if not re.match(r"^[a-z]{2,3}-[A-Za-z]{2,4}(-[A-Za-z]{2})?$", getattr(self, k)):
                raise ConfigError(k + ": a language tag like en-US")
        if self.net not in ("user", "none"):
            raise ConfigError("net: user or none")
        if self.display not in ("gtk", "spice-app", "none"):
            raise ConfigError("display: gtk, spice-app or none")
        if self.audio not in ("pipewire", "pa", "alsa", "none"):
            raise ConfigError("audio: pipewire, pa, alsa or none")
        if self.vgpu not in (9, 10, 11):
            raise ConfigError("vgpu: 9, 10 or 11")
        if self.state not in STATES:
            raise ConfigError("state: " + ", ".join(STATES))
        return self

    def to_json(self):
        return json.dumps(asdict(self), indent=2) + "\n"

    @classmethod
    def from_dict(cls, d):
        known = {f.name for f in fields(cls)}
        return cls(**{k: v for k, v in d.items() if k in known})


def vm_dir(name) -> Path:
    return paths.vm_home() / name


def check_socket_paths(d: Path):
    longest = max(len(str(d / s)) for s in ("qmp.sock", "tpm.sock"))
    if longest > MAX_SOCK:
        raise ConfigError(f"VM folder path too long for UNIX sockets ({longest} > {MAX_SOCK} bytes): {d}")


def load(name) -> VMConfig:
    p = vm_dir(name) / "vm.json"
    try:
        return VMConfig.from_dict(json.loads(p.read_text()))
    except FileNotFoundError:
        raise ConfigError(f"no VM named {name!r} (looked for {p})") from None


def save(cfg: VMConfig):
    d = vm_dir(cfg.name)
    d.mkdir(parents=True, exist_ok=True)
    tmp = d / "vm.json.tmp"
    tmp.write_text(cfg.to_json())
    os.chmod(tmp, 0o600)  # holds the Windows password
    tmp.replace(d / "vm.json")


def list_names():
    h = paths.vm_home()
    if not h.is_dir():
        return []
    return sorted(p.name for p in h.iterdir() if (p / "vm.json").is_file())


# App-wide settings (first-run notice seen, ...)
def settings_path():
    return paths.config_dir() / "settings.json"


def load_settings():
    try:
        return json.loads(settings_path().read_text())
    except (FileNotFoundError, ValueError):
        return {}


def save_settings(s):
    p = settings_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(s, indent=2) + "\n")
