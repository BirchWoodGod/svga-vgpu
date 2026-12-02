import os

import pytest

from svgavm import config
from svgavm.config import ConfigError, VMConfig


def test_defaults_are_valid():
    VMConfig(name="games").validate()


@pytest.mark.parametrize("field,value", [
    ("name", ""), ("name", "-x"), ("name", "a/b"), ("name", "x" * 33),
    ("disk_gib", 32), ("ram_gib", 2), ("cpus", 1), ("edition", "Enterprise"),
    ("product_key", "nope"), ("username", "Administrator"), ("username", "a<b"), ("username", " lead"),
    ("language", "english"), ("net", "bridge"), ("display", "sdl"), ("audio", "jack"), ("vgpu", 12), ("state", "x"),
])
def test_rejects(field, value):
    c = VMConfig(name="games")
    setattr(c, field, value)
    with pytest.raises(ConfigError):
        c.validate()


def test_roundtrip_and_list(env):
    c = VMConfig(name="games", ram_gib=16, password="hunter2")
    config.save(c)
    assert config.load("games") == c
    assert config.list_names() == ["games"]
    assert oct(os.stat(config.vm_dir("games") / "vm.json").st_mode & 0o777) == "0o600"


def test_unknown_keys_ignored(env):
    d = config.vm_dir("old")
    d.mkdir(parents=True)
    (d / "vm.json").write_text('{"name": "old", "future_field": 1}')
    assert config.load("old").name == "old"


def test_missing_vm(env):
    with pytest.raises(ConfigError, match="no VM named"):
        config.load("nope")


def test_socket_path_limit(tmp_path):
    with pytest.raises(ConfigError, match="too long"):
        config.check_socket_paths(tmp_path / ("x" * 100))
    config.check_socket_paths(tmp_path / "short")


def test_settings(env):
    assert config.load_settings() == {}
    config.save_settings({"anticheat_seen": True})
    assert config.load_settings()["anticheat_seen"] is True
