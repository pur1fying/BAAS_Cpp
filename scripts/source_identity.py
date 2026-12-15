"""Compute the contract identity from HEAD and any local source changes."""

import hashlib
import os
from pathlib import Path
import subprocess
import sys


def git(*args: str) -> bytes:
    return subprocess.check_output(["git", *args], stderr=subprocess.DEVNULL)


def source_identity() -> str:
    try:
        commit = git("rev-parse", "HEAD").decode("ascii").strip()
    except (FileNotFoundError, subprocess.CalledProcessError):
        return "unknown"
    inputs = ("apps", "cmake", "include", "src", "resource", "scripts", "tools",
              "tests", "deploy", "CMakeLists.txt", "CMakePresets.json", "resources.lock.json")
    changed = git("diff", "--name-only", "--no-renames", "-z", "HEAD", "--", *inputs)
    extra = git("ls-files", "--others", "--exclude-standard", "-z", "--", *inputs)
    names = sorted(name for name in set((changed + extra).split(b"\0"))
                   if name and b"__pycache__/" not in name and not name.endswith(b".pyc"))
    if not names:
        return commit
    digest = hashlib.sha256()
    for name in names:
        path = Path(name.decode("utf-8"))
        digest.update(name + b"\0")
        if path.is_symlink():
            digest.update(b"link:" + os.readlink(path).encode("utf-8"))
        elif path.is_file():
            digest.update(b"file:" + hashlib.sha256(path.read_bytes()).digest())
        elif path.is_dir():
            raise ValueError(f"Cannot identify modified nested repository: {path}")
        else:
            digest.update(b"deleted")
        digest.update(b"\0")
    return f"{commit}-dirty-{digest.hexdigest()}"


if __name__ == "__main__":
    identity = source_identity()
    if len(sys.argv) > 1 and sys.argv[1]:
        expected = sys.argv[1]
        if identity == "unknown":
            if len(expected) != 40 or any(c not in "0123456789abcdef" for c in expected):
                raise SystemExit("Expected a complete source SHA")
            identity = expected
        elif identity.split("-")[0] != expected:
            raise SystemExit("Supplied revision differs from HEAD")
    print(identity)
