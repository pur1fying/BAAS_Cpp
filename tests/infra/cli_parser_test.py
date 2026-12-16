"""Black-box checks for dispatch, stdout, UTF-8 paths, and exclusive protocols."""

from contextlib import contextmanager
import errno
import hashlib
import http.client
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading


PING = {"jsonrpc": "2.0", "id": 1, "method": "ping"}
PONG = {"jsonrpc": "2.0", "id": 1, "result": {}}


def create_workflow(path, request_id=2, **options):
    return {"jsonrpc": "2.0", "id": request_id, "method": "tools/call",
            "params": {"name": "create_workflow", "arguments": {"relative_path": path, **options}}}


def frames(*messages):
    return b"".join(json.dumps(message).encode() + b"\n" for message in messages)


def json_lines(data):
    assert data.endswith(b"\n"), "Unterminated protocol frame"
    return [json.loads(line) for line in data[:-1].split(b"\n")]


@contextmanager
def pipe_pair():
    read_fd, write_fd = os.pipe()
    with os.fdopen(read_fd, "rb", buffering=0) as reader, os.fdopen(write_fd, "wb", buffering=0) as writer:
        yield reader, writer


def fill_pipe(writer):
    fd = writer.fileno()
    blocking = os.get_blocking(fd)
    os.set_blocking(fd, False)
    try:
        total = 0
        # A failed atomic write can leave a small amount of space for the handshake.
        for chunk in (b"x" * 4096, b"x"):
            while True:
                try:
                    count = os.write(fd, chunk)
                except BlockingIOError:
                    break
                except OSError as error:
                    # The Windows CRT can report a zero-byte write as ENOSPC.
                    if os.name == "nt" and error.errno == errno.ENOSPC:
                        break
                    raise
                if not count:
                    break
                total += count
                assert total <= 16 * 1024 * 1024, "Unexpected pipe capacity"
        assert total > 0
    finally:
        os.set_blocking(fd, blocking)


def check_stdio_pipes(app, cwd, env):
    command = [app, "mcp", "--transport", "stdio", "--workspace", cwd]
    with pipe_pair() as (reader, writer):
        os.set_blocking(writer.fileno(), False)
        duplicate = frames(create_workflow("event.json"), create_workflow("event.json", 3))
        stdio = subprocess.run(command, input=duplicate, stdout=subprocess.PIPE, stderr=writer,
                               cwd=cwd, env=env, timeout=8, check=True)
        assert not os.get_blocking(writer.fileno())
        writer.close()
        startup, change = json_lines(reader.read())
    created, rejected = json_lines(stdio.stdout)
    assert created["result"]["isError"] is False and rejected["result"]["isError"] is True
    assert startup["type"] == "mcp_status" and startup["status"]["transport"] == "stdio"
    assert change["type"] == "workspace_changed" and change["op"] == "create_workflow"
    assert change["relative_path"] == "event.json"
    assert change["sha256"] == created["result"]["structuredContent"]["sha256"]
    assert change["sha256"] == hashlib.sha256((cwd / "event.json").read_bytes()).hexdigest()

    target = cwd / "pipe.json"
    requests = frames(PING, create_workflow(target.name))
    with pipe_pair() as (reader, writer):
        reader.close()
        failed = subprocess.run(command, input=requests, stdout=writer, stderr=subprocess.PIPE,
                                cwd=cwd, env=env, timeout=8)
        assert failed.returncode != 0 and not target.exists(), "Processed a mutation after losing stdout"
    with pipe_pair() as (reader, writer):
        reader.close()
        result = subprocess.run(command, input=requests, stdout=subprocess.PIPE, stderr=writer,
                                cwd=cwd, env=env, timeout=8, check=True)
        ping, created = json_lines(result.stdout)
        assert ping == PONG and created["jsonrpc"] == "2.0" and created["id"] == 2
        assert created["result"]["isError"] is False and target.is_file()

    # Keep stderr unread until all requests complete. Diagnostics may be dropped under pressure.
    with pipe_pair() as (reader, writer), tempfile.TemporaryFile() as batch:
        for index in range(512):
            batch.write(frames(create_workflow("batch.json", index, overwrite=True)))
        batch.seek(0)
        busy = subprocess.run(command, stdin=batch, stdout=subprocess.PIPE, stderr=writer,
                              cwd=cwd, env=env, timeout=25, check=True)
        assert os.get_blocking(writer.fileno())
        writer.close()
        diagnostics = reader.read()
    replies = json_lines(busy.stdout)
    assert [reply["id"] for reply in replies] == list(range(512))
    assert all(reply["result"]["isError"] is False for reply in replies)
    if os.name == "nt" and not diagnostics.endswith(b"\n"):
        # A saturated Windows byte pipe may accept only a prefix of the final event.
        complete, separator, tail = diagnostics.rpartition(b"\n")
        assert complete.rsplit(b"\n", 1)[-1].startswith(tail)
        diagnostics = complete + separator
    startup, *changes = json_lines(diagnostics)
    assert startup["type"] == "mcp_status" and startup["status"]["transport"] == "stdio"
    assert changes and len(changes) <= len(replies)
    for event in changes:
        assert event["type"] == "workspace_changed" and event["op"] == "create_workflow"
        assert event["relative_path"] == "batch.json"
        assert event["sha256"] == replies[0]["result"]["structuredContent"]["sha256"]


def http_command(app, cwd, mode):
    return [app, mode, "--workspace", cwd, "--transport", "http", "--port", "0"]


def check_full_stderr(command, cwd, env):
    with pipe_pair() as (_, writer):
        fill_pipe(writer)
        result = subprocess.run(command, input=b"stop\n", stdout=subprocess.PIPE,
                                stderr=writer, cwd=cwd, env=env, timeout=6)
        assert result.returncode == 1 and not result.stdout
        assert os.get_blocking(writer.fileno())


def check_full_http_pipe(app, cwd, env, mode):
    command = http_command(app, cwd, mode)
    # A missing ephemeral-port handshake cannot start a supervised session.
    check_full_stderr(command, cwd, env)
    check_full_stderr(command, cwd, dict(env, BAAS_IPC_TOKEN="invalid"))
    check_full_stderr([*command, "--parent-pid", "2147483647"], cwd, dict(env, BAAS_IPC_TOKEN="a" * 64))
    check_full_stderr([*command, "--port", "1"], cwd, env)
    check_full_stderr([*command, "--host"], cwd, env)
    with pipe_pair() as (reader, writer):
        reader.close()
        rejected = subprocess.run([*command, "--host"], cwd=cwd, env=env, input=b"",
                                  stdout=subprocess.PIPE, stderr=writer, timeout=6)
        assert rejected.returncode == 1 and not rejected.stdout
    restarted = subprocess.run([app, "mcp", "--workspace", cwd], input=frames(PING),
                               cwd=cwd, env=env, capture_output=True, timeout=8, check=True)
    assert json_lines(restarted.stdout) == [PONG]


def request(port, path, headers, expected=200, payload=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        if payload is None:
            connection.request("GET", path, headers=headers)
        else:
            connection.request("POST", path, json.dumps(payload), headers)
        response = connection.getresponse()
        body = response.read()
        assert response.status == expected, (path, expected, response.status)
        if expected == 200:
            return json.loads(body)
        assert b"workspace" not in body and b"lease_owner_pid" not in body
    finally:
        connection.close()


@contextmanager
def http_session(app, cwd, env, mode, *options):
    command = [*http_command(app, cwd, mode), *options]
    with subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as proc:
        try:
            count = 1 if mode == "--mcp" else 2
            lines = []

            def read_startup():
                for _ in range(count):
                    lines.append(proc.stderr.readline())

            reader = threading.Thread(target=read_startup, daemon=True)
            reader.start()
            reader.join(timeout=8)
            assert len(lines) == count and all(line.endswith(b"\n") for line in lines), "Missing MCP handshake"
            token = env.get("BAAS_IPC_TOKEN")
            assert not token or token.encode() not in b"".join(lines)
            port = int(lines[0].rsplit(b":", 1)[1].split(b"/")[0])
            endpoint = f"http://127.0.0.1:{port}/mcp"
            assert lines[0].decode().rstrip("\r\n") == "MCP_HTTP_LISTENING " + endpoint
            event = None
            if mode == "mcp":
                event = json.loads(lines[1])
                assert event["type"] == "mcp_status" and event["status"]["transport"] == "http"
                assert event["status"]["url"] == endpoint and event["status"]["lease_owner_pid"] == proc.pid
            yield proc, port, event
            proc.stdin.write(b"stop\n")
            proc.stdin.close()
            returncode = proc.wait(timeout=5)
            assert returncode == 0 and not proc.stdout.read()
            if not proc.stderr.closed:
                diagnostics = proc.stderr.read()
                assert not token or token.encode() not in diagnostics
                if diagnostics:
                    assert all(item["type"] == "workspace_changed" for item in json_lines(diagnostics))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)


def check_http(app, cwd, env):
    token = "ab" * 32
    protected = dict(env, BAAS_IPC_TOKEN=token)
    auth = {"Authorization": "Bearer " + token}
    check_full_http_pipe(app, cwd, protected, "mcp")
    check_full_http_pipe(app, cwd, env, "--mcp")

    # Status is private to the modern authenticated transport.
    for mode, options in (("--mcp", []), ("mcp", ["--no-auth"])):
        with http_session(app, cwd, env, mode, *options) as (proc, port, _):
            request(port, "/status", {}, 404)
            request(port, "/status", auth, 404)
            assert request(port, "/mcp", {}, payload=PING) == PONG
            if mode == "mcp":
                proc.stderr.close()
                created = request(port, "/mcp", {}, payload=create_workflow("disconnected.json"))
                assert created["result"]["isError"] is False and (cwd / "disconnected.json").is_file()
                assert request(port, "/mcp", {}, payload=PING) == PONG
    with http_session(app, cwd, protected, "--mcp") as (_, port, _):
        request(port, "/status", auth, 404)
        request(port, "/mcp", {}, 401, PING)
        assert request(port, "/mcp", auth, payload=PING) == PONG

    if os.name == "posix":
        # A valid relative argument can resolve to a non-UTF-8 canonical root.
        raw_root = os.fsencode(cwd) + b"/invalid-\xff"
        try:
            os.mkdir(raw_root)
        except OSError as error:
            # Some filesystems reject invalid UTF-8 before the application can open it.
            if error.errno not in (errno.EILSEQ, errno.EINVAL):
                raise
        else:
            result = subprocess.run(http_command(app, ".", "mcp"), cwd=raw_root, env=protected,
                                    input=b"stop\n", capture_output=True, timeout=6)
            assert result.returncode == 1 and not result.stdout and b"MCP_HTTP_LISTENING" not in result.stderr

    with http_session(app, cwd, protected, "mcp") as (_, port, status_event):
        check_full_stderr(http_command(app, cwd, "mcp"), cwd, protected)
        wrong = "cd" * 32
        for headers, status in (
            ({}, 401),
            ({"Host": "invalid"}, 403),
            (dict(auth, Host=f"127.0.0.1:{port % 65535 + 1}"), 403),
            (dict(auth, Origin="http://localhost:80@invalid"), 403),
            (dict(auth, Origin="https://invalid"), 403),
            ({"Authorization": "Bearer " + wrong}, 401),
            ({**auth, "X-BAAS-Token": wrong}, 401),
            ({**auth, "X-BAAS-Token": token}, 401),
        ):
            request(port, "/status", headers, status)
            request(port, "/mcp", headers, status, PING)
        for headers in (auth, {"X-BAAS-Token": token}, dict(auth, Origin="tauri://localhost"),
                        dict(auth, Host=f"localhost:{port}", Origin="http://127.0.0.1:8080")):
            assert request(port, "/status", headers) == status_event
            assert request(port, "/mcp", headers, payload=PING) == PONG

        open_message = {"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                        "params": {"name": "open_draft", "arguments": {"relative_path": "event.json"}}}
        opened = request(port, "/mcp", auth, payload=open_message)["result"]
        assert opened["isError"] is False
        state = request(port, "/status", auth)["status"]
        assert state["active_drafts"] == 1 and state["last_tool"] == "open_draft"
        commit = {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                  "params": {"name": "commit_draft", "arguments": {
                      "draft_id": opened["structuredContent"]["draft_id"], "overwrite": True}}}
        committed = request(port, "/mcp", auth, payload=commit)["result"]
        assert committed["isError"] is False
        state = request(port, "/status", auth)["status"]
        assert state["active_drafts"] == 0 and state["last_tool"] == "commit_draft"


def main():
    app = Path(sys.argv[1]).resolve()
    env = os.environ.copy()
    env.pop("BAAS_IPC_TOKEN", None)
    with tempfile.TemporaryDirectory() as tmp:
        cwd = Path(tmp)

        def run(*args, code=0, data=b""):
            result = subprocess.run([app, *args], input=data, capture_output=True,
                                    cwd=cwd, env=env, timeout=30)
            assert result.returncode == code, (args, result)
            return result.stdout

        for args in (["bad"], ["info", "--bad"], ["info", "--json", "--json"],
                     ["fight", "--parent-pid", "-1"], ["--parent-pid", "0"],
                     ["fight", "--workflow-file", "a", "--workflow-name", "b"],
                     ["ocr", "run"], ["ocr", "test", "--lang", "bad"]):
            assert not run(*args, code=2)
        assert not run("ocr", "test", "--lang", "check", "--project-dir", tmp, code=2)
        assert not run("info", "--project-dir", "check", "--bad", code=2)
        failed = json.loads(run("ocr", "test", "--json", "--project-dir", tmp, code=1))
        assert not failed["ok"] and not failed["results"] and failed["error_code"]
        assert not run("--mcp", "--check", code=1)
        assert not run("--transport", "stdio", "--mcp", "--workspace", code=1)
        assert not run("--server", "CN", "--check", "--language", code=1)
        for mode in ("--mcp", "mcp"):
            rejected = subprocess.run([app, mode, "--workspace", tmp, "--token=reject-this-placeholder"],
                                      cwd=cwd, env=env, capture_output=True, timeout=6)
            assert rejected.returncode == 1 and not rejected.stdout
            assert b"reject-this-placeholder" not in rejected.stderr
            assert not run(mode, "--transport", "http", "--workspace", tmp,
                           "--parent-pid", str(os.getpid()), "--no-auth", code=1)
        assert not run("mcp", "--workspace", tmp, "--transport", "http", code=1)
        assert not list(cwd.iterdir())
        info = json.loads(run("info", "--json"))
        assert Path(info["project_dir"]) == app.parent and info["ort_version"]
        assert info["protocol_version"] == 1 and len(info["ocr_languages"]) >= 5
        assert info["resource_identity"] and info["commit"] == json.loads(run("-V", "--json"))["commit"]
        empty = cwd / "\u6d4b\u8bd5\U0001f680"
        empty.mkdir()
        probe = json.loads(run("info", "--json", "--project-dir", empty))
        assert not probe["assets"]["yolo_models_present"] and not probe["ocr_languages"]
        assert Path(probe["project_dir"]) == empty and not list(empty.iterdir())
        flags = ["--server", "CN", "--language", "zh-cn", "--stdin"]
        legacy = run("--check", *flags, code=2, data=b"{}")
        assert run("check", *flags, code=2, data=b"{}") == legacy
        assert run(*flags, "--check", code=2, data=b"{}") == legacy
        suite = json.loads(run("ocr", "test", "--json"))
        assert suite["ok"] and len(suite["results"]) == 5
        image = empty / "\u56fe.png"
        shutil.copyfile(app.parent / "resource/ocr_models/test_images/en-us.png", image)
        assert json.loads(run("ocr", "run", "--image", image, "--lang", "en-us",
                              "--single-line", "--json"))["text"] == "I love Aris"
        resource = empty / "resource"
        resource.mkdir()
        shutil.copyfile(app.parent / "resource/static.json", resource / "static.json")
        failed = json.loads(run("ocr", "test", "--json", "--lang", "en-us",
                                "--project-dir", empty, code=1))
        assert not failed["ok"] and not failed["results"][0]["ok"]
        models = resource / "ocr_models"
        shutil.copytree(app.parent / "resource/ocr_models", models)
        detector = json.loads((resource / "static.json").read_bytes())["ocr_model_name"]["en-us"]["det"]
        (models / detector).unlink()
        failed = json.loads(run("ocr", "test", "--json", "--lang", "en-us",
                                "--project-dir", empty, code=1))
        assert failed["results"][0]["error_code"] == "OCR_FAILURE"
        check_stdio_pipes(app, cwd, env)
        check_http(app, cwd, env)


if __name__ == "__main__":
    main()
