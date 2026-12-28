import copy
import json

import pytest

import libmambapy
import libmambapy.solver.libsolv as libsolv


def test_import_submodule():
    import libmambapy.solver.libsolv as solv

    # Dummy execution
    _p = solv.Priorities


def test_import_recursive():
    import libmambapy as mamba

    # Dummy execution
    _p = mamba.solver.libsolv.Priorities


def test_RepodataParser():
    assert libsolv.RepodataParser.Mamba.name == "Mamba"
    assert libsolv.RepodataParser.Libsolv.name == "Libsolv"

    assert libsolv.RepodataParser("Libsolv") == libsolv.RepodataParser.Libsolv

    with pytest.raises(KeyError):
        libsolv.RepodataParser("NoParser")


def test_MatchSpecParser():
    assert libsolv.MatchSpecParser.Mamba.name == "Mamba"
    assert libsolv.MatchSpecParser.Libsolv.name == "Libsolv"
    assert libsolv.MatchSpecParser.Mixed.name == "Mixed"

    assert libsolv.MatchSpecParser("Libsolv") == libsolv.MatchSpecParser.Libsolv

    with pytest.raises(KeyError):
        libsolv.MatchSpecParser("NoParser")


def test_PipASPythonDependency():
    assert libsolv.PipAsPythonDependency.No.name == "No"
    assert libsolv.PipAsPythonDependency.Yes.name == "Yes"

    assert libsolv.PipAsPythonDependency(True) == libsolv.PipAsPythonDependency.Yes


def test_PackageTypes():
    assert libsolv.PackageTypes.CondaOnly.name == "CondaOnly"
    assert libsolv.PackageTypes.TarBz2Only.name == "TarBz2Only"
    assert libsolv.PackageTypes.CondaAndTarBz2.name == "CondaAndTarBz2"
    assert libsolv.PackageTypes.CondaOrElseTarBz2.name == "CondaOrElseTarBz2"

    assert libsolv.PackageTypes("TarBz2Only") == libsolv.PackageTypes.TarBz2Only

    with pytest.raises(KeyError):
        libsolv.RepodataParser("tarbz2-only")


def test_Platform():
    assert libsolv.LogLevel.Debug.name == "Debug"
    assert libsolv.LogLevel.Warning.name == "Warning"
    assert libsolv.LogLevel.Error.name == "Error"
    assert libsolv.LogLevel.Fatal.name == "Fatal"

    assert libsolv.LogLevel("Error") == libsolv.LogLevel.Error

    with pytest.raises(KeyError):
        # No parsing, explicit name
        libsolv.LogLevel("Unicorn")


def test_Priorities():
    p = libsolv.Priorities(priority=-1, subpriority=-2)

    assert p.priority == -1
    assert p.subpriority == -2

    # Setters
    p.priority = 33
    p.subpriority = 0
    assert p.priority == 33
    assert p.subpriority == 0

    # Operators
    assert p == p
    assert p != libsolv.Priorities()

    # Copy
    other = copy.deepcopy(p)
    assert other is not p
    assert other == p


def test_RepodataOrigin():
    orig = libsolv.RepodataOrigin(
        url="https://conda.anaconda.org/conda-forge", mod="the-mod", etag="the-etag"
    )

    assert orig.url == "https://conda.anaconda.org/conda-forge"
    assert orig.etag == "the-etag"
    assert orig.mod == "the-mod"

    # Setters
    orig.url = "https://repo.mamba.pm"
    orig.etag = "other-etag"
    orig.mod = "other-mod"
    assert orig.url == "https://repo.mamba.pm"
    assert orig.etag == "other-etag"
    assert orig.mod == "other-mod"

    # Operators
    assert orig == orig
    assert orig != libsolv.RepodataOrigin()

    # Copy
    other = copy.deepcopy(orig)
    assert other is not orig
    assert other == orig


def test_Database_logger():
    db = libsolv.Database(libmambapy.specs.ChannelResolveParams())

    def logger(level, msg): ...

    db.set_logger(logger)


@pytest.mark.parametrize("add_pip_as_python_dependency", [True, False])
@pytest.mark.parametrize("matchspec_parser", ["Mixed", "Mamba", "Libsolv"])
def test_Database_RepoInfo_from_packages(add_pip_as_python_dependency, matchspec_parser):
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        matchspec_parser=matchspec_parser,
    )
    assert db.repo_count() == 0
    assert db.installed_repo() is None
    assert db.package_count() == 0

    repo = db.add_repo_from_packages(
        [
            libmambapy.specs.PackageInfo(name="python", version="3.0"),
            libmambapy.specs.PackageInfo(name="pip", version="24.0"),
        ],
        name="duck",
        add_pip_as_python_dependency=add_pip_as_python_dependency,
    )
    db.set_installed_repo(repo)

    assert repo.id > 0
    assert repo.name == "duck"
    assert repo.priority == libsolv.Priorities()
    assert repo.package_count() == 2
    assert db.repo_count() == 1
    assert db.package_count() == 2
    assert db.installed_repo() == repo

    new_priority = libsolv.Priorities(2, 3)
    db.set_repo_priority(repo, new_priority)
    assert repo.priority == new_priority

    pkgs = db.packages_in_repo(repo)
    assert len(pkgs) == 2
    python_pkg = next(p for p in pkgs if p.name == "python")
    assert python_pkg.dependencies == (["pip"] if add_pip_as_python_dependency else [])

    db.remove_repo(repo)
    assert db.repo_count() == 0
    assert db.package_count() == 0
    assert db.installed_repo() is None


def test_Database_exclude_newer_timestamp_filters_packages():
    cutoff = 2000
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=cutoff,
    )

    old_pkg = libmambapy.specs.PackageInfo(name="old-pkg")
    old_pkg.version = "1.0"
    old_pkg.timestamp = 1000

    new_pkg = libmambapy.specs.PackageInfo(name="new-pkg")
    new_pkg.version = "1.0"
    new_pkg.timestamp = 3000

    repo = db.add_repo_from_packages([old_pkg, new_pkg], name="test")
    assert repo.package_count() == 1

    pkgs = db.packages_in_repo(repo)
    assert len(pkgs) == 1
    assert pkgs[0].name == "old-pkg"


def test_Database_exclude_newer_timestamp_none_keeps_all():
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=None,
    )

    pkg = libmambapy.specs.PackageInfo(name="pkg")
    pkg.version = "1.0"
    pkg.timestamp = 9999

    repo = db.add_repo_from_packages([pkg], name="test")
    assert repo.package_count() == 1


def test_Database_exclude_newer_timestamp_repodata(tmp_path):
    repodata_file = tmp_path / "repodata.json"
    # `timestamp > indexed_timestamp` for `included-pkg` is deliberate for testing purposes:
    # the two packages timestamps point in opposite directions relative to the cutoff,
    # so the result can only be correct if `indexed_timestamp` is preferred.
    # CEP-47 recommends channel servers validate `timestamp <= indexed_timestamp`.
    with open(repodata_file, "w+") as f:
        json.dump(
            {
                "packages": {
                    "excluded-pkg-1.0-bld.tar.bz2": {
                        "name": "excluded-pkg",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                        "subdir": "linux-64",
                        "depends": [],
                        "timestamp": 1000,
                        "indexed_timestamp": 3000,
                    },
                    "included-pkg-1.0-bld.tar.bz2": {
                        "name": "included-pkg",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                        "subdir": "linux-64",
                        "depends": [],
                        "timestamp": 3000,
                        "indexed_timestamp": 1000,
                    },
                },
                "packages.conda": {},
            },
            f,
        )

    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=2000,
    )
    repo = db.add_repo_from_repodata_json(
        repodata_file,
        "https://example.com/linux-64",
        "test-channel",
    )
    assert repo is not None
    assert repo.package_count() == 1
    pkgs = db.packages_in_repo(repo)
    assert pkgs[0].name == "included-pkg"


def test_Database_exclude_newer_timestamp_repodata_timestamp_only(tmp_path):
    repodata_file = tmp_path / "repodata_timestamp_only.json"
    with open(repodata_file, "w+") as f:
        json.dump(
            {
                "packages": {
                    "excluded-by-timestamp-1.0-bld.tar.bz2": {
                        "name": "excluded-by-timestamp",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                        "subdir": "linux-64",
                        "depends": [],
                        "timestamp": 3000,
                    },
                    "included-by-timestamp-1.0-bld.tar.bz2": {
                        "name": "included-by-timestamp",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                        "subdir": "linux-64",
                        "depends": [],
                        "timestamp": 1000,
                    },
                },
                "packages.conda": {},
            },
            f,
        )

    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=2000,
    )
    repo = db.add_repo_from_repodata_json(
        repodata_file,
        "https://example.com/linux-64",
        "test-channel",
    )
    assert repo is not None
    assert repo.package_count() == 1
    pkgs = db.packages_in_repo(repo)
    assert pkgs[0].name == "included-by-timestamp"


def test_Database_exclude_newer_timestamp_repodata_without_timestamps(tmp_path):
    repodata_file = tmp_path / "repodata_no_timestamps.json"
    with open(repodata_file, "w+") as f:
        json.dump(
            {
                "packages": {
                    "pkg-no-ts-a-1.0-bld.tar.bz2": {
                        "name": "pkg-no-ts-a",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                        "subdir": "linux-64",
                        "depends": [],
                    },
                    "pkg-no-ts-b-1.0-bld.tar.bz2": {
                        "name": "pkg-no-ts-b",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                        "subdir": "linux-64",
                        "depends": [],
                    },
                },
                "packages.conda": {},
            },
            f,
        )

    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=2000,
    )
    repo = db.add_repo_from_repodata_json(
        repodata_file,
        "https://example.com/linux-64",
        "test-channel",
    )
    assert repo is not None
    assert repo.package_count() == 2
    pkgs = db.packages_in_repo(repo)
    assert {pkg.name for pkg in pkgs} == {"pkg-no-ts-a", "pkg-no-ts-b"}


def _pkg(name, timestamp, version="1.0"):
    pkg = libmambapy.specs.PackageInfo(name=name)
    pkg.version = version
    pkg.timestamp = timestamp
    return pkg


def _names(db, repo):
    return sorted(p.name for p in db.packages_in_repo(repo))


def test_Database_exclude_newer_package_exempts_and_tightens():
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=2000,
        exclude_newer_package={"exempt-pkg": None, "strict-pkg": 500, "absent-pkg": 1},
    )
    repo = db.add_repo_from_packages(
        [
            _pkg("exempt-pkg", 3000),
            _pkg("strict-pkg", 1000),
            _pkg("other-pkg", 1000),
            _pkg("new-pkg", 3000),
        ],
        name="test",
    )
    assert _names(db, repo) == ["exempt-pkg", "other-pkg"]


def test_Database_exclude_newer_package_without_global_cutoff():
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_package={"strict-pkg": 500},
    )
    repo = db.add_repo_from_packages(
        [_pkg("strict-pkg", 1000), _pkg("other-pkg", 9999)], name="test"
    )
    assert _names(db, repo) == ["other-pkg"]


def test_Database_exclude_newer_package_boundary_and_zero_timestamp():
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_package={"at-cutoff": 1000, "no-timestamp": 1000},
    )
    repo = db.add_repo_from_packages(
        [_pkg("at-cutoff", 1000), _pkg("no-timestamp", 0)], name="test"
    )
    assert _names(db, repo) == ["at-cutoff", "no-timestamp"]


def test_Database_exclude_newer_package_none_means_no_overrides():
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=2000,
        exclude_newer_package=None,
    )
    repo = db.add_repo_from_packages([_pkg("old-pkg", 1000), _pkg("new-pkg", 3000)], name="test")
    assert _names(db, repo) == ["old-pkg"]


def test_Database_exclude_newer_package_repodata(tmp_path):
    def record(name, version, timestamp, indexed_timestamp):
        return {
            "name": name,
            "version": version,
            "build": "bld",
            "build_number": 0,
            "subdir": "linux-64",
            "depends": [],
            "timestamp": timestamp,
            "indexed_timestamp": indexed_timestamp,
        }

    repodata_file = tmp_path / "repodata.json"
    with open(repodata_file, "w+") as f:
        json.dump(
            {
                "packages": {
                    # Exempt: kept although its indexed_timestamp is past the global cutoff.
                    "exempt-pkg-1.0-bld.tar.bz2": record("exempt-pkg", "1.0", 1000, 3000),
                    # timestamp and indexed_timestamp disagree; indexed_timestamp must decide.
                    "strict-pkg-1.0-bld.tar.bz2": record("strict-pkg", "1.0", 3000, 1000),
                    # Under the global cutoff, but past this package's stricter one.
                    "strict-pkg-2.0-bld.tar.bz2": record("strict-pkg", "2.0", 1000, 1800),
                },
                "packages.conda": {},
            },
            f,
        )

    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        exclude_newer_timestamp=2000,
        exclude_newer_package={"exempt-pkg": None, "strict-pkg": 1500},
    )
    repo = db.add_repo_from_repodata_json(
        repodata_file,
        "https://example.com/linux-64",
        "test-channel",
    )
    assert sorted((p.name, p.version) for p in db.packages_in_repo(repo)) == [
        ("exempt-pkg", "1.0"),
        ("strict-pkg", "1.0"),
    ]


@pytest.fixture
def tmp_repodata_json(tmp_path):
    file = tmp_path / "repodata.json"
    with open(file, "w+") as f:
        json.dump(
            {
                "packages": {
                    "python-3.0-bld": {
                        "name": "python",
                        "version": "3.0",
                        "build": "bld",
                        "build_number": 0,
                    },
                    "pip-24.0-py_0": {
                        "name": "pip",
                        "version": "24.0",
                        "build": "py_0",
                        "build_number": 0,
                    },
                },
                "packages.conda": {
                    "foo-1.0-bld": {
                        "name": "foo",
                        "version": "1.0",
                        "build": "bld",
                        "build_number": 0,
                    }
                },
            },
            f,
        )
    return file


@pytest.mark.parametrize("add_pip_as_python_dependency", [True, False])
@pytest.mark.parametrize("package_types", ["TarBz2Only", "CondaOrElseTarBz2"])
@pytest.mark.parametrize("repodata_parser", ["Mamba", "Libsolv"])
@pytest.mark.parametrize("matchspec_parser", ["Mixed", "Mamba", "Libsolv"])
def test_Database_RepoInfo_from_repodata(
    tmp_path,
    tmp_repodata_json,
    add_pip_as_python_dependency,
    package_types,
    repodata_parser,
    matchspec_parser,
):
    db = libsolv.Database(
        libmambapy.specs.ChannelResolveParams(),
        matchspec_parser=matchspec_parser,
    )

    url = "https://repo.mamba.pm"
    channel_id = "conda-forge"

    def add_repo_json():
        return db.add_repo_from_repodata_json(
            path=tmp_repodata_json,
            url=url,
            channel_id=channel_id,
            add_pip_as_python_dependency=add_pip_as_python_dependency,
            package_types=package_types,
            repodata_parser=repodata_parser,
        )

    if (repodata_parser == "Libsolv") and (matchspec_parser != "Libsolv"):
        with pytest.raises(libmambapy.MambaNativeException) as e:
            add_repo_json()
            assert "Libsolv repodata parser can only be used with Libsolv MatchSpec parser" in e
        return

    repo = add_repo_json()
    db.set_installed_repo(repo)

    assert repo.package_count() == (2 if package_types in ["TarBz2Only", "CondaOnly"] else 3)
    assert db.package_count() == repo.package_count()

    pkgs = db.packages_in_repo(repo)
    assert len(pkgs) == repo.package_count()
    python_pkg = next(p for p in pkgs if p.name == "python")
    assert python_pkg.dependencies == (["pip"] if add_pip_as_python_dependency else [])

    # Native serialize repo
    solv_file = tmp_path / "repodata.solv"

    origin = libsolv.RepodataOrigin(url=url)
    repo_saved = db.native_serialize_repo(repo, path=solv_file, metadata=origin)
    assert repo_saved == repo

    # Native deserialize repo
    db.remove_repo(repo)
    assert db.package_count() == 0

    repo_loaded = db.add_repo_from_native_serialization(
        path=solv_file,
        expected=origin,
        channel_id=channel_id,
        add_pip_as_python_dependency=add_pip_as_python_dependency,
    )
    assert repo_loaded.package_count() == (2 if package_types in ["TarBz2Only", "CondaOnly"] else 3)


def test_Database_RepoInfo_from_repodata_missing():
    db = libsolv.Database(libmambapy.specs.ChannelResolveParams())
    channel_id = "conda-forge"

    with pytest.raises(libmambapy.MambaNativeException, match=r"[/\\]does[/\\]not[/\\]exists"):
        db.add_repo_from_repodata_json(
            path="/does/not/exists", url="https://repo..mamba.pm", channel_id=channel_id
        )

    with pytest.raises(libmambapy.MambaNativeException, match=r"[/\\]does[/\\]not[/\\]exists"):
        db.add_repo_from_native_serialization(
            path="/does/not/exists", expected=libsolv.RepodataOrigin(), channel_id=channel_id
        )


def test_Solver_UnSolvable():
    Request = libmambapy.solver.Request

    db = libsolv.Database(libmambapy.specs.ChannelResolveParams())

    request = Request([Request.Install(libmambapy.specs.MatchSpec.parse("a>1.0"))])

    solver = libsolv.Solver()
    outcome = solver.solve(db, request)

    assert isinstance(outcome, libsolv.UnSolvable)
    assert len(outcome.problems(db)) > 0
    assert isinstance(outcome.problems_to_str(db), str)
    assert isinstance(outcome.all_problems_to_str(db), str)
    assert "The following package could not be installed" in outcome.explain_problems(
        db, libmambapy.solver.ProblemsMessageFormat()
    )
    assert outcome.problems_graph(db).graph() is not None


def test_Solver_Solution():
    Request = libmambapy.solver.Request

    db = libsolv.Database(libmambapy.specs.ChannelResolveParams())
    db.add_repo_from_packages(
        [libmambapy.specs.PackageInfo(name="foo")],
    )

    request = Request([Request.Install(libmambapy.specs.MatchSpec.parse("foo"))])

    solver = libsolv.Solver()
    outcome = solver.solve(db, request)

    assert isinstance(outcome, libmambapy.solver.Solution)
    assert len(outcome.actions) == 1
