import hashlib
import io
import json
import shutil
import tarfile

import pytest

from . import helpers


pytestmark = pytest.mark.skipif(
    helpers.dry_run_tests == helpers.DryRun.ULTRA_DRY, reason="Requires linking local packages"
)


def add_package(subdir, name, version, dependencies=()):
    index = {
        "name": name,
        "version": version,
        "build": "0",
        "build_number": 0,
        "subdir": subdir.name,
        "depends": list(dependencies),
    }
    archive_path = subdir / f"{name}-{version}-0.tar.bz2"
    with tarfile.open(archive_path, "w:bz2") as archive:
        for path, data in (
            ("info/index.json", json.dumps(index).encode()),
            ("info/files", b""),
            ("info/paths.json", b'{"paths": [], "paths_version": 1}'),
        ):
            entry = tarfile.TarInfo(path)
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))
    contents = archive_path.read_bytes()
    return archive_path.name, {
        **index,
        "sha256": hashlib.sha256(contents).hexdigest(),
        "size": len(contents),
    }


@pytest.mark.parametrize("patched_field", ("depends", "constrains"))
@pytest.mark.parametrize("operation", ("create", "update"))
def test_repodata_patch_for_existing_package(
    tmp_home, tmp_root_prefix, tmp_path, monkeypatch, patched_field, operation
):
    platform = helpers.info("--json", "--no-rc")["platform"]
    channel = tmp_path / "channel"
    subdir = channel / platform
    subdir.mkdir(parents=True)
    noarch = channel / "noarch"
    noarch.mkdir()
    (noarch / "repodata.json").write_text('{"info": {"subdir": "noarch"}, "packages": {}}')

    def write_index(records):
        repodata = {"info": {"subdir": platform}, "packages": dict(records)}
        (subdir / "repodata.json").write_text(json.dumps(repodata))

    old_runtime = add_package(subdir, "demo-runtime", "1.0")
    addon_filename, addon = add_package(subdir, "demo-addon", "1.0", ("demo-runtime >=1",))
    write_index((old_runtime, (addon_filename, addon)))

    prefix = tmp_path / "existing"
    initial_cache = tmp_path / "initial-cache"
    initial_cache.mkdir()
    monkeypatch.setenv("CONDA_PKGS_DIRS", str(initial_cache))
    options = {"default_channel": False, "use_target_platform": False}
    args = ("--offline", "--override-channels", "-c", channel.as_uri(), "--json")
    assert helpers.create(*args, "-p", prefix, "demo-addon", no_dry_run=True, **options)["success"]
    original_metadata = prefix / "conda-meta" / "demo-addon-1.0-0.json"
    assert json.loads(original_metadata.read_text())["depends"] == ["demo-runtime >=1"]

    new_runtime = add_package(subdir, "demo-runtime", "2.0")
    patched = {**addon, patched_field: ["demo-runtime <2"]}
    write_index((old_runtime, new_runtime, (addon_filename, patched)))

    fresh_cache = tmp_path / "fresh-cache"
    fresh_cache.mkdir()
    monkeypatch.setenv("CONDA_PKGS_DIRS", str(fresh_cache))

    if operation == "create":
        # The new installation reuses the extraction, while recording current repodata.
        (cached_addon,) = initial_cache.rglob("demo-addon-1.0-0")
        shutil.copytree(cached_addon, fresh_cache / cached_addon.relative_to(initial_cache))
        new_prefix = tmp_path / "new"
        created = helpers.create(*args, "-p", new_prefix, "demo-addon", no_dry_run=True, **options)
        assert not any(pkg["name"] == "demo-addon" for pkg in created["actions"].get("FETCH", []))
        record = new_prefix / "conda-meta" / "demo-addon-1.0-0.json"
        assert json.loads(record.read_text())[patched_field] == ["demo-runtime <2"]
    else:
        # Load the patched index without the prior index or extraction in the cache.
        update = helpers.update(*args, "-p", str(prefix), "--all", "--dry-run", **options)
        assert update["success"]
        assert not update.get("actions", {}).get("LINK")
        assert json.loads(original_metadata.read_text())["depends"] == ["demo-runtime >=1"]
