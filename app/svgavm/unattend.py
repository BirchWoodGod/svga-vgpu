"""autounattend.xml for a fully unattended Windows 11 install (guest/app/autounattend.xml.in)."""
import re
from string import Template
from xml.sax.saxutils import escape

from . import paths
from .config import EDITIONS, VMConfig

TEMPLATE = paths.REPO_ROOT / "guest" / "app" / "autounattend.xml.in"
FIRSTLOGON = paths.REPO_ROOT / "guest" / "app" / "firstlogon.cmd"
ENABLE_D3D11 = paths.REPO_ROOT / "guest" / "win11" / "enable-d3d11.ps1"

AUTOLOGON = """      <AutoLogon>
        <Enabled>true</Enabled>
        <Username>{user}</Username>
        <Password><Value>{pw}</Value><PlainText>true</PlainText></Password>
        <LogonCount>9999999</LogonCount>
      </AutoLogon>
"""


def computer_name(vm_name):
    """NetBIOS name: max 15 chars, letters/digits/hyphen, not all digits."""
    n = re.sub(r"[^A-Za-z0-9-]", "-", vm_name).strip("-")[:15].upper() or "GAMING-VM"
    return "W-" + n[:13] if n.isdigit() else n


def render(cfg: VMConfig) -> str:
    cfg.validate()
    user, pw = escape(cfg.username), escape(cfg.password)
    return Template(TEMPLATE.read_text()).substitute(
        language=escape(cfg.language),
        locale=escape(cfg.locale),
        edition=cfg.edition,
        product_key=escape(cfg.product_key or EDITIONS[cfg.edition]),
        computer_name=computer_name(cfg.name),
        username=user,
        password=pw,
        autologon=AUTOLOGON.format(user=user, pw=pw) if cfg.autologon else "",
    )
