import xml.etree.ElementTree as ET

from svgavm import unattend
from svgavm.config import EDITIONS, VMConfig

NS = {"u": "urn:schemas-microsoft-com:unattend"}


def parse(cfg):
    return ET.fromstring(unattend.render(cfg).encode())


def test_renders_valid_xml_with_values():
    root = parse(VMConfig(name="my.games", username="Gamer", password="p<&>w", edition="Home", locale="de-DE"))
    t = ET.tostring(root, encoding="unicode")
    assert root.find(".//u:LocalAccount/u:Name", NS).text == "Gamer"
    assert root.find(".//u:LocalAccount/u:Password/u:Value", NS).text == "p<&>w"
    assert root.find(".//u:ProductKey/u:Key", NS).text == EDITIONS["Home"]
    assert root.find(".//u:MetaData/u:Value", NS).text == "Windows 11 Home"
    assert root.find(".//u:ComputerName", NS).text == "MY-GAMES"
    assert root.find(".//u:AutoLogon/u:Username", NS).text == "Gamer"
    assert "de-DE" in t and "svgaapp\\firstlogon.cmd" in t


def test_own_key_and_no_autologon():
    root = parse(VMConfig(name="g", product_key="AAAAA-BBBBB-CCCCC-DDDDD-EEEEE", autologon=False))
    assert root.find(".//u:ProductKey/u:Key", NS).text == "AAAAA-BBBBB-CCCCC-DDDDD-EEEEE"
    assert root.find(".//u:AutoLogon", NS) is None


def test_no_network_or_online_account_screens():
    root = parse(VMConfig(name="g"))
    assert root.find(".//u:HideOnlineAccountScreens", NS).text == "true"


def test_computer_name():
    assert unattend.computer_name("a" * 40) == "A" * 15
    assert unattend.computer_name("12345") == "W-12345"
    assert unattend.computer_name("___") == "GAMING-VM"
