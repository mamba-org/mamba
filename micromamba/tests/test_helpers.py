import os
import subprocess
import sys

import pytest

from . import helpers


def test_target_platform_args(monkeypatch):
    monkeypatch.setattr(helpers, "test_target_platform", "win-64")

    assert helpers.package_target_args(("xtensor",)) == ["--platform", "win-64"]
    assert helpers.package_target_args(("xtensor",), enabled=False) == []
    assert helpers.package_target_args(("--platform", "win-arm64")) == []
    assert helpers.package_target_args(("--platform=win-arm64",)) == []
    assert helpers.package_target_args(("--clone", "source")) == [
        "--platform",
        "win-64",
    ]
    assert helpers.package_target_args(("--clone=source",)) == ["--platform", "win-64"]


def test_package_commands_apply_target_platform(monkeypatch):
    commands = []

    monkeypatch.setattr(helpers, "test_target_platform", "win-64")
    monkeypatch.setattr(helpers, "get_umamba", lambda *args, **kwargs: "mamba")
    monkeypatch.setattr(
        helpers,
        "subprocess_run",
        lambda *args, **kwargs: commands.append(args) or b"",
    )

    helpers.create("xtensor", always_yes=False, default_channel=False, no_rc=False)
    helpers.install("xtensor", default_channel=False, no_rc=False)
    helpers.update("xtensor", default_channel=False, no_rc=False)
    helpers.umamba_repoquery("search", "xtensor", no_rc=False)
    helpers.run_env("create", "--file", "environment.yml")
    helpers.run_env("update", "--file", "environment.yml")
    helpers.run_env("export")

    for command in commands[:-1]:
        platform_index = command.index("--platform")
        assert command[platform_index + 1] == "win-64"
    assert "--platform" not in commands[-1]


# Fails with the given message until it has run the given number of times
failing_script = """
import pathlib, sys
runs = pathlib.Path(sys.argv[1])
runs.write_text(runs.read_text() + "x" if runs.exists() else "x")
if len(runs.read_text()) <= int(sys.argv[2]):
    sys.exit(sys.argv[3])
print("done")
"""
dns_failure = "Could not resolve host: conda.anaconda.org"


@pytest.mark.parametrize("text", [False, True])
def test_subprocess_run_retries_dns_failure(monkeypatch, tmp_path, text):
    monkeypatch.setattr(helpers, "dns_retry_delays", (0, 0))
    runs = tmp_path / "runs"

    with pytest.warns(UserWarning, match="DNS failure at") as record:
        res = helpers.subprocess_run(
            sys.executable, "-c", failing_script, str(runs), "2", dns_failure, text=text
        )

    assert res.strip() == ("done" if text else b"done")
    assert len(record) == 2
    assert runs.read_text() == "xxx"


@pytest.mark.filterwarnings("ignore:DNS failure at")
@pytest.mark.parametrize("message,expected_runs", [(dns_failure, "xxx"), ("Other failure", "x")])
def test_subprocess_run_raises_failure(monkeypatch, tmp_path, message, expected_runs):
    monkeypatch.setattr(helpers, "dns_retry_delays", (0, 0))
    runs = tmp_path / "runs"

    with pytest.raises(subprocess.CalledProcessError):
        helpers.subprocess_run(sys.executable, "-c", failing_script, str(runs), "9", message)

    assert runs.read_text() == expected_runs


@pytest.fixture
def installed_specs(monkeypatch):
    """Record the specs of the installed environments, without creating them."""
    installed = []

    def install(*args, **kwargs):
        # The arguments are ``-n``, the name, ``--json`` and the specs
        installed.append(args[3:])

    monkeypatch.setattr(helpers, "create", lambda *args, **kwargs: None)
    monkeypatch.setattr(helpers, "install", install)
    return installed


def test_module_env_reuses_environment(module_env, installed_specs):
    first = module_env("xtl", "yaml")
    other = module_env("xtl")
    assert first != other
    assert os.environ["CONDA_PREFIX"] == str(other)

    assert module_env("xtl", "yaml") == first
    assert os.environ["CONDA_PREFIX"] == str(first)
    assert installed_specs == [("xtl", "yaml"), ("xtl",)]


def test_module_env_does_not_reuse_failed_environment(module_env, installed_specs, monkeypatch):
    def failing_install(*args, **kwargs):
        raise subprocess.CalledProcessError(1, args)

    with monkeypatch.context() as m:
        m.setattr(helpers, "install", failing_install)
        with pytest.raises(subprocess.CalledProcessError):
            module_env("xsimd")

    module_env("xsimd")
    assert installed_specs == [("xsimd",)]
