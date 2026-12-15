"""Release metadata and side-effect-free command regression tests."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


def run(args, cwd, exit_code=0):
    result = subprocess.run(args, cwd=cwd, capture_output=True, timeout=15)
    assert result.returncode == exit_code, (args, result)
    return result


def check_source_identity(root, cmake, module, cwd):
    def git(*args):
        return run(["git", *args], cwd).stdout.strip()

    def identity():
        return run([sys.executable, root / "scripts/source_identity.py"], cwd).stdout.strip()

    git("init", "--quiet")
    git("config", "user.name", "Fixture")
    git("config", "user.email", "fixture@example.invalid")
    source = cwd / "src"
    source.mkdir()
    unit = source / "foo.cpp"
    unit.write_text("int foo;\n")
    git("add", "src/foo.cpp")
    git("-c", "commit.gpgsign=false", "commit", "-qm", "fixture")
    head = git("rev-parse", "HEAD")
    (cwd / "build").mkdir()
    (cwd / "build/cache.cpp").write_text("generated")
    assert identity() == head
    assert run([cmake, "-P", module], cwd).stdout.strip() == b"v0.0.0-dev"
    git("update-ref", "refs/tags/v1.3.2", "HEAD")
    assert run([cmake, "-P", module], cwd).stdout.strip() == b"v1.3.2"
    assert run([cmake, "-DBAAS_RELEASE_VERSION=2.3.4", "-P", module], cwd).stdout.strip() == b"v2.3.4"
    unit.write_text("int bar;\n")
    dirty = identity()
    assert dirty.startswith(head + b"-dirty-")
    unit.write_text("int baz;\n")
    assert identity() != dirty
    git("-c", "commit.gpgsign=false", "commit", "-qam", "changed")
    assert identity() == git("rev-parse", "HEAD")
    assert run([cmake, "-P", module], cwd).stdout.strip() == b"v0.0.0-dev"


def main():
    app, cmake, expected, commit = sys.argv[1:]
    root = Path(__file__).resolve().parents[2]
    module = root / "cmake/BAASVersion.cmake"
    if (root / ".git").exists():
        assert run([sys.executable, root / "scripts/source_identity.py"], root).stdout.decode().strip() == commit
    with tempfile.TemporaryDirectory() as temp:
        cwd = Path(temp)
        for version in ("1.2.3", "v2.0.0-rc.1", "1.0.2-0+abc.007", "0.0.0-dev"):
            result = run([cmake, f"-DBAAS_RELEASE_VERSION={version}", "-P", module], cwd)
            assert result.stdout.decode().strip() == "v" + version.removeprefix("v")
        for version in ("v", "vv1.2.3", "01.2.3", "1.2", "1.2.3-01", "1.2.3-a..b", "1.2.3+"):
            run([cmake, f"-DBAAS_RELEASE_VERSION={version}", "-P", module], cwd, 1)
        assert run([cmake, "-P", module], cwd).stdout.strip() == b"v0.0.0-dev"
        assert b"Usage:" in run([app], cwd).stdout
        for command in ("version", "--version", "-V"):
            assert run([app, command], cwd).stdout.decode().strip() == expected
            result = run([app, command, "--json"], cwd)
            assert not result.stderr and len(result.stdout.splitlines()) == 1
            report = json.loads(result.stdout)
            assert report["version"] == expected and report["release_version"] == "v" + expected
            assert report["commit"] == commit and report["schema_version"] == 1
            assert report["ort_package_version"] and report["platform"]
            assert not run([app, command, "--bad"], cwd, 2).stdout
        assert not list(cwd.iterdir())
        check_source_identity(root, cmake, module, cwd)


if __name__ == "__main__":
    main()
