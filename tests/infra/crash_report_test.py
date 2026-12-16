"""Crash only the stand-alone probe, with no inherited application credentials."""

import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def check_private_acl(path):
    import ctypes

    advapi = ctypes.WinDLL("advapi32", use_last_error=True)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    descriptor = ctypes.c_void_p()
    text = ctypes.c_wchar_p()
    owner_and_dacl = 0x1 | 0x4
    try:
        error = advapi.GetNamedSecurityInfoW(str(path), 1, owner_and_dacl, None, None, None, None,
                                              ctypes.byref(descriptor))
        if error:
            raise ctypes.WinError(error)
        if not advapi.ConvertSecurityDescriptorToStringSecurityDescriptorW(
                descriptor, 1, owner_and_dacl, ctypes.byref(text), None):
            raise ctypes.WinError(ctypes.get_last_error())
        owner, marker, acl = text.value.removeprefix("O:").partition("D:")
        assert marker and owner and acl == f"P(A;;FA;;;{owner})"
    finally:
        if text:
            kernel.LocalFree(text)
        if descriptor:
            kernel.LocalFree(descriptor)


def check_windows(run, root):
    def crash():
        result = run("exception")
        assert result.returncode & 0xFFFFFFFF == 0xE0424141
        assert not result.stderr

    crash()
    directory = root / ".baas/runtime/crash"
    check_private_acl(directory)
    dumps = list(directory.glob("*.dmp"))
    assert len(dumps) == 1
    check_private_acl(dumps[0])
    with dumps[0].open("rb") as dump:
        assert dump.read(4) == b"MDMP"
    dumps[0].unlink()

    # An inherited ACL must not be trusted or silently replaced.
    directory.rmdir()
    directory.mkdir()
    crash()
    assert not list(directory.iterdir())

    directory.rmdir()
    target = root / "elsewhere"
    target.mkdir()
    command = Path(os.environ["SystemRoot"]) / "System32/cmd.exe"
    subprocess.run([command, "/d", "/c", "mklink", "/J", "crash", r"..\..\elsewhere"],
                   cwd=directory.parent, check=True, capture_output=True, timeout=5)
    try:
        crash()
        assert not list(target.iterdir())
    finally:
        directory.rmdir()


def check_posix(run):
    for mode, number in (("abort", signal.SIGABRT), ("segv", signal.SIGSEGV)):
        result = run(mode)
        assert result.returncode == 128 + number
        assert result.stderr == f"BAAS_APP fatal signal {number:02d}\n".encode()

        reader, writer = os.pipe()
        try:
            with os.fdopen(reader, "rb", buffering=0):
                os.set_blocking(writer, False)
                try:
                    while True:
                        os.write(writer, b"x" * 4096)
                except BlockingIOError:
                    pass
                os.set_blocking(writer, True)
                assert run(mode, writer).returncode == 128 + number
                assert os.get_blocking(writer)
            # The signal handler must not die of a second signal on a broken pipe.
            assert run(mode, writer).returncode == 128 + number
            assert os.get_blocking(writer)
        finally:
            os.close(writer)


def main():
    probe = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="baas-crash-probe-") as tmp:
        root = Path(tmp).resolve()
        env = {key: str(root) for key in ("LOCALAPPDATA", "HOME", "TEMP", "TMP", "TMPDIR")}
        if os.name == "nt":
            env["SystemRoot"] = os.environ["SystemRoot"]

        def run(mode, stderr=subprocess.PIPE):
            result = subprocess.run([probe, mode], cwd=root, env=env, stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=stderr, timeout=6)
            assert not result.stdout
            return result

        idle = run("idle")
        assert idle.returncode == 0 and not idle.stderr and not list(root.iterdir())
        if os.name == "nt":
            check_windows(run, root)
        else:
            check_posix(run)
            assert not list(root.iterdir())


if __name__ == "__main__":
    main()
