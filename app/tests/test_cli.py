import json

from svgavm import cli, config


def test_create_dry_run(env, iso, capsys, monkeypatch, host):
    monkeypatch.setattr(cli, "_host", lambda: host)
    monkeypatch.setattr("svgavm.vm.find_host", lambda: host)
    assert cli.main(["create", "games", "--iso", str(iso), "--ram", "12", "--dry-run"]) == 0
    out = capsys.readouterr().out
    assert "would run" in out and "would save" in out
    assert config.list_names() == []


def test_errors_are_one_line(env, capsys):
    assert cli.main(["start", "nope"]) == 1
    assert "no VM named" in capsys.readouterr().err


def test_list_empty_and_json(env, capsys):
    assert cli.main(["list"]) == 0
    assert "No VMs yet" in capsys.readouterr().out
    config.save(config.VMConfig(name="a"))
    assert cli.main(["list", "--json"]) == 0
    rows = json.loads(capsys.readouterr().out)
    assert rows[0]["name"] == "a" and rows[0]["status"] == "Ready to install"


def test_doctor_json(env, capsys):
    cli.main(["doctor", "--json"])
    keys = {c["key"] for c in json.loads(capsys.readouterr().out)}
    assert {"kvm", "backdoor", "qemu", "ovmf", "swtpm"} <= keys


def test_show(env, capsys, monkeypatch, host, iso):
    monkeypatch.setattr(cli, "_host", lambda: host)
    config.save(config.VMConfig(name="a", windows_iso=str(iso)))
    assert cli.main(["show", "a"]) == 0
    out = capsys.readouterr().out
    assert "cdwin" in out and "MESA_SHADER_CACHE_DIR=" in out


def test_anticheat_text_never_offers_hiding():
    t = cli.ANTICHEAT.lower()
    assert "never hides" in t and "banned" in t
