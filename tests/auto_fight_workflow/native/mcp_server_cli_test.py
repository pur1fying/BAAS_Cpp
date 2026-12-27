#!/usr/bin/env python3
"""End-to-end verification of exclusive BAAS_APP --mcp mode (stdio and loopback Streamable HTTP)."""

import http.client
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path


FORBIDDEN_SMART_KEYS = {"fix_id", "suggested_patch", "auto_fix", "migration_command", "recommended_strategy"}


def check_no_smart_keys(obj):
    if isinstance(obj, dict):
        for k, v in obj.items():
            assert k not in FORBIDDEN_SMART_KEYS, f"Forbidden smart key '{k}' in MCP payload"
            check_no_smart_keys(v)
    elif isinstance(obj, list):
        for item in obj:
            check_no_smart_keys(item)


def send_stdio_rpc(proc, msg_obj, expect_reply=True):
    proc.stdin.write((json.dumps(msg_obj) + "\n").encode("utf-8"))
    proc.stdin.flush()
    if not expect_reply:
        return None
    line = proc.stdout.readline().decode("utf-8")
    assert line.strip(), f"Unexpected EOF from BAAS_APP --mcp stdio; stderr={proc.stderr.read().decode('utf-8', 'replace')}"
    parsed = json.loads(line)
    check_no_smart_keys(parsed)
    return parsed


def http_post_json(url, payload, headers=None):
    req_headers = {"Content-Type": "application/json"}
    if headers:
        req_headers.update(headers)
    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers=req_headers,
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=5.0) as resp:
        raw = resp.read().decode("utf-8")
        return resp.status, (json.loads(raw) if raw else None)


def main():
    baas_app = Path(sys.argv[1]).resolve()
    assert baas_app.is_file(), f"Missing BAAS_APP binary: {baas_app}"

    with tempfile.TemporaryDirectory(prefix="baas-mcp-ws-") as tmp_dir:
        ws = Path(tmp_dir).resolve()

        # 1. Missing --workspace and non-loopback --host must be rejected before starting.
        no_ws = subprocess.run([str(baas_app), "--mcp", "--transport", "stdio"], capture_output=True)
        assert no_ws.returncode == 1

        non_loopback_1 = subprocess.run(
            [str(baas_app), "--mcp", "--transport", "http", "--host", "0.0.0.0", "--workspace", str(ws)],
            capture_output=True,
        )
        assert non_loopback_1.returncode == 1

        non_loopback_2 = subprocess.run(
            [str(baas_app), "--mcp", "--transport", "http", "--host", "192.168.1.50", "--workspace", str(ws)],
            capture_output=True,
        )
        assert non_loopback_2.returncode == 1

        # 2. Exclusive --mcp --transport stdio session (runs with CWD=ws, zero config/ADB/OCR initialized!).
        stdio_proc = subprocess.Popen(
            [str(baas_app), "--mcp", "--transport", "stdio", "--workspace", str(ws)],
            cwd=str(ws),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            init_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 1, "method": "initialize",
                "params": {"protocolVersion": "2025-06-18"},
            })
            assert init_res["result"]["serverInfo"]["name"] == "baas-auto-fight-mcp"

            # Notification must NOT emit a stdout frame (verified by next ping id=2 matching).
            send_stdio_rpc(stdio_proc, {"jsonrpc": "2.0", "method": "notifications/initialized"}, expect_reply=False)
            ping_res = send_stdio_rpc(stdio_proc, {"jsonrpc": "2.0", "id": 2, "method": "ping"})
            assert ping_res["id"] == 2 and ping_res["result"] == {}

            tools_res = send_stdio_rpc(stdio_proc, {"jsonrpc": "2.0", "id": 3, "method": "tools/list"})
            tool_names = {t["name"] for t in tools_res["result"]["tools"]}
            assert {"create_workflow", "open_draft", "apply_draft_operations", "commit_draft",
                    "rename_workflow", "delete_workflow", "export_workflow", "get_contextual_schema"}.issubset(tool_names)

            # Create workflow inside workspace
            create_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 4, "method": "tools/call",
                "params": {"name": "create_workflow", "arguments": {"relative_path": "boss/ Chesed.json".replace(" ", ""), "start_state": "entry"}},
            })
            assert create_res["result"]["isError"] is False
            assert (ws / "boss" / "Chesed.json").is_file()

            # Second create without overwrite=true must fail with OVERWRITE_REQUIRED
            dup_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 5, "method": "tools/call",
                "params": {"name": "create_workflow", "arguments": {"relative_path": "boss/Chesed.json"}},
            })
            assert dup_res["result"]["isError"] is True
            assert dup_res["result"]["structuredContent"]["error"]["code"] == "OVERWRITE_REQUIRED"

            # Path traversal outside workspace must fail with PARENT_TRAVERSAL_REJECTED
            trav_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 6, "method": "tools/call",
                "params": {"name": "read_workflow", "arguments": {"relative_path": "../outside.json"}},
            })
            assert trav_res["result"]["isError"] is True
            assert trav_res["result"]["structuredContent"]["error"]["code"] == "PARENT_TRAVERSAL_REJECTED"

            # Open draft -> apply typed operations -> commit -> export -> rename -> delete
            open_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 7, "method": "tools/call",
                "params": {"name": "open_draft", "arguments": {"relative_path": "boss/Chesed.json", "server": "Global", "language": "ko-kr"}},
            })
            draft_id = open_res["result"]["structuredContent"]["draft_id"]

            edit_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 8, "method": "tools/call",
                "params": {
                    "name": "apply_draft_operations",
                    "arguments": {
                        "draft_id": draft_id,
                        "expected_revision": 0,
                        "operations": [
                            {"op": "set_formation", "all_appeared_skills": ["Mika", "Cherino"]},
                            {"op": "create_state", "name": "wave2"},
                            {"op": "set_default_transition", "state_name": "entry", "target_state": "wave2"},
                        ],
                    },
                },
            })
            assert edit_res["result"]["isError"] is False
            assert edit_res["result"]["structuredContent"]["applied"] is True
            assert edit_res["result"]["structuredContent"]["revision"] == 1

            commit_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 9, "method": "tools/call",
                "params": {"name": "commit_draft", "arguments": {"draft_id": draft_id, "overwrite": True}},
            })
            assert commit_res["result"]["isError"] is False

            export_res = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 10, "method": "tools/call",
                "params": {
                    "name": "export_workflow",
                    "arguments": {"source_relative_path": "boss/Chesed.json", "target_relative_path": "exports/Chesed_v1.json"},
                },
            })
            assert export_res["result"]["isError"] is False
            assert (ws / "exports" / "Chesed_v1.json").is_file()

            # Delete without confirm_delete=true must be blocked
            del_blocked = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 11, "method": "tools/call",
                "params": {"name": "delete_workflow", "arguments": {"relative_path": "exports/Chesed_v1.json", "confirm_delete": False}},
            })
            assert del_blocked["result"]["isError"] is True
            assert (ws / "exports" / "Chesed_v1.json").is_file()

            del_ok = send_stdio_rpc(stdio_proc, {
                "jsonrpc": "2.0", "id": 12, "method": "tools/call",
                "params": {"name": "delete_workflow", "arguments": {"relative_path": "exports/Chesed_v1.json", "confirm_delete": True}},
            })
            assert del_ok["result"]["isError"] is False
            assert not (ws / "exports" / "Chesed_v1.json").exists()

            stdio_proc.stdin.close()
            assert stdio_proc.wait(timeout=5.0) == 0
        finally:
            if stdio_proc.poll() is None:
                stdio_proc.kill()
                stdio_proc.wait()

        # Verify exclusive --mcp mode created NO battle output/ directory!
        assert not (ws / "output").exists(), "Exclusive --mcp mode must not create battle output logs"

        # 3. Loopback Streamable HTTP transport (--transport http --host 127.0.0.1 --port 0)
        http_proc = subprocess.Popen(
            [str(baas_app), "--mcp", "--transport", "http", "--host", "127.0.0.1", "--port", "0", "--workspace", str(ws)],
            cwd=str(ws),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            url_holder = []
            ready_event = threading.Event()

            def read_stderr():
                while True:
                    line = http_proc.stderr.readline().decode("utf-8", "replace")
                    if not line:
                        break
                    m = re.search(r"MCP_HTTP_LISTENING\s+(http://127\.0\.0\.1:\d+/mcp)", line)
                    if m:
                        url_holder.append(m.group(1))
                        ready_event.set()
                        break

            t = threading.Thread(target=read_stderr, daemon=True)
            t.start()
            assert ready_event.wait(timeout=5.0) and url_holder, "Timed out waiting for MCP_HTTP_LISTENING"
            mcp_url = url_holder[0]

            status, disc = http_post_json(mcp_url, {"jsonrpc": "2.0", "id": 101, "method": "server/discover"})
            assert status == 200 and disc["id"] == 101
            assert len(disc["result"]["resource_identity"]) == 64

            status, read_wf = http_post_json(mcp_url, {
                "jsonrpc": "2.0", "id": 102, "method": "tools/call",
                "params": {"name": "read_workflow", "arguments": {"relative_path": "boss/Chesed.json", "server": "Global", "language": "ko-kr"}},
            })
            assert status == 200 and read_wf["result"]["isError"] is False
            assert read_wf["result"]["structuredContent"]["has_errors"] is False

            # External Origin header must be rejected with HTTP 403 Forbidden
            got_403 = False
            try:
                http_post_json(
                    mcp_url,
                    {"jsonrpc": "2.0", "id": 103, "method": "ping"},
                    headers={"Origin": "https://attacker.example.com"},
                )
            except urllib.error.HTTPError as http_err:
                got_403 = (http_err.code == 403)
            assert got_403, "Expected HTTP 403 for untrusted external Origin"
        finally:
            http_proc.terminate()
            http_proc.wait(timeout=5.0)

        # 4. Explicit `mcp` subcommand: --log-mode file --log-dir (0B stderr + valid .jsonl) and BAAS_IPC_TOKEN redaction.
        sentinel_token = "deadbeef00112233445566778899aabbccddeeff00112233445566778899cafe"
        env_with_token = dict(os.environ, BAAS_IPC_TOKEN=sentinel_token)
        token_ws = ws / f"ws_{sentinel_token}"
        token_ws.mkdir()

        # 4a. Default stderr diagnostics must scrub BAAS_IPC_TOKEN to [REDACTED].
        stderr_scrub = subprocess.run(
            [str(baas_app), "mcp", "--transport", "stdio", "--workspace", str(token_ws)],
            cwd=str(ws),
            env=env_with_token,
            input=b'{"jsonrpc":"2.0","id":1,"method":"ping"}\n',
            capture_output=True,
            timeout=10.0,
        )
        assert stderr_scrub.returncode == 0, stderr_scrub
        assert json.loads(stderr_scrub.stdout.decode("utf-8").strip()) == {"jsonrpc": "2.0", "id": 1, "result": {}}
        stderr_text = stderr_scrub.stderr.decode("utf-8", "replace")
        assert sentinel_token not in stderr_text, "Raw BAAS_IPC_TOKEN leaked in MCP stderr diagnostics"
        assert "[REDACTED]" in stderr_text, f"Expected [REDACTED] in MCP stderr diagnostics: {stderr_text!r}"

        # 4b. --log-mode file --log-dir must produce 0B stderr, pure JSON-RPC stdout, and valid redacted .jsonl.
        log_dir = ws / "mcp_logs"
        log_dir.mkdir()
        file_log_proc = subprocess.run(
            [
                str(baas_app), "mcp", "--transport", "stdio", "--workspace", str(token_ws),
                "--log-mode", "file", "--log-dir", str(log_dir), "--log-level", "info",
            ],
            cwd=str(ws),
            env=env_with_token,
            input=b'{"jsonrpc":"2.0","id":2,"method":"ping"}\n',
            capture_output=True,
            timeout=10.0,
        )
        assert file_log_proc.returncode == 0, file_log_proc
        assert file_log_proc.stderr == b"", f"Expected 0B stderr under --log-mode file, got {file_log_proc.stderr!r}"
        assert json.loads(file_log_proc.stdout.decode("utf-8").strip()) == {"jsonrpc": "2.0", "id": 2, "result": {}}
        assert not (token_ws / "output").exists(), "MCP workspace must not receive output/ directory"
        jsonl_files = list(log_dir.rglob("*.jsonl"))
        assert jsonl_files, f"Expected .jsonl log file in {log_dir}, found {list(log_dir.rglob('*'))}"
        jsonl_text = jsonl_files[0].read_text(encoding="utf-8")
        jsonl_rows = [json.loads(line) for line in jsonl_text.splitlines() if line.strip()]
        assert jsonl_rows and all(row.get("role") == "mcp" for row in jsonl_rows), jsonl_rows
        assert sentinel_token not in jsonl_text, "Raw BAAS_IPC_TOKEN leaked in MCP .jsonl log"
        assert "[REDACTED]" in jsonl_text, "Expected [REDACTED] in MCP .jsonl log"

        # 4c. Explicit `mcp --transport http` with --log-level debug must keep MCP_HTTP_LISTENING
        # strictly on line 1 (no BAASNonBlockingStderrSink interleaving) and guard /healthz with 403.
        http_auth_proc = subprocess.Popen(
            [
                str(baas_app), "mcp", "--transport", "http", "--host", "127.0.0.1", "--port", "0",
                "--log-level", "debug", "--workspace", str(token_ws),
            ],
            cwd=str(ws),
            env=env_with_token,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            auth_port_holder = []
            auth_lines = []
            auth_ready = threading.Event()

            def read_auth_stderr():
                while True:
                    line = http_auth_proc.stderr.readline().decode("utf-8", "replace")
                    if not line:
                        break
                    assert sentinel_token not in line, "Raw BAAS_IPC_TOKEN leaked on HTTP MCP stderr"
                    auth_lines.append(line)
                    m = re.search(r"MCP_HTTP_LISTENING\s+http://127\.0\.0\.1:(\d+)/mcp", line)
                    if m and not auth_port_holder:
                        auth_port_holder.append(int(m.group(1)))
                        auth_ready.set()

            t_auth = threading.Thread(target=read_auth_stderr, daemon=True)
            t_auth.start()
            assert auth_ready.wait(timeout=5.0) and auth_port_holder, "Timed out waiting for explicit mcp HTTP"
            assert auth_lines[0].startswith("MCP_HTTP_LISTENING http://127.0.0.1:"), (
                f"Expected MCP_HTTP_LISTENING strictly on stderr line 1 under --log-level debug, got {auth_lines!r}"
            )
            auth_port = auth_port_holder[0]

            def get_healthz(headers):
                conn = http.client.HTTPConnection("127.0.0.1", auth_port, timeout=5.0)
                try:
                    conn.request("GET", "/healthz", headers=headers)
                    resp = conn.getresponse()
                    body = resp.read()
                    return resp.status, body
                finally:
                    conn.close()

            st_ok, body_ok = get_healthz({})
            assert st_ok == 200 and json.loads(body_ok) == {"ok": True}, (st_ok, body_ok)
            st_host, _ = get_healthz({"Host": "evil.example"})
            assert st_host == 403, f"Expected 403 on /healthz bad Host, got {st_host}"
            st_origin, _ = get_healthz({"Origin": "https://evil.example"})
            assert st_origin == 403, f"Expected 403 on /healthz bad Origin, got {st_origin}"

            http_auth_proc.stdin.write(b"stop\n")
            http_auth_proc.stdin.close()
            assert http_auth_proc.wait(timeout=5.0) == 0
            t_auth.join(timeout=2.0)
            assert len(auth_lines) >= 2 and json.loads(auth_lines[1])["type"] == "mcp_status", auth_lines
        finally:
            if http_auth_proc.poll() is None:
                http_auth_proc.kill()
                http_auth_proc.wait(timeout=5.0)

        # 4d. S15-CLI-P2-1: BAAS_IPC_TOKEN=":" on mcp stdio must still emit valid JSON on stderr.
        colon_proc = subprocess.run(
            [str(baas_app), "mcp", "--transport", "stdio", "--workspace", str(ws)],
            cwd=str(ws),
            env=dict(os.environ, BAAS_IPC_TOKEN=":"),
            input=b'{"jsonrpc":"2.0","id":3,"method":"ping"}\n',
            capture_output=True,
            timeout=10.0,
        )
        assert colon_proc.returncode == 0, colon_proc
        assert json.loads(colon_proc.stdout.decode("utf-8").strip()) == {"jsonrpc": "2.0", "id": 3, "result": {}}
        colon_status = json.loads(colon_proc.stderr.decode("utf-8").strip())
        assert colon_status["type"] == "mcp_status" and colon_status["status"]["transport"] == "stdio", colon_status

        # 4e. S15-CLI-P1-1: Fixed --port > 0 with --log-mode null must emit 0 bytes to stderr.
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe_sock:
            probe_sock.bind(("127.0.0.1", 0))
            fixed_port = probe_sock.getsockname()[1]
        quiet_http = subprocess.Popen(
            [
                str(baas_app), "mcp", "--transport", "http", "--host", "127.0.0.1",
                "--port", str(fixed_port), "--log-mode", "null", "--workspace", str(token_ws),
            ],
            cwd=str(ws),
            env=env_with_token,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            ready_ok = False
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                try:
                    conn = http.client.HTTPConnection("127.0.0.1", fixed_port, timeout=1.0)
                    conn.request("GET", "/healthz")
                    resp = conn.getresponse()
                    resp.read()
                    conn.close()
                    if resp.status == 200:
                        ready_ok = True
                        break
                except OSError:
                    time.sleep(0.02)
            assert ready_ok, "Fixed-port quiet MCP HTTP server did not become ready"
            out_q, err_q = quiet_http.communicate(b"stop\n", timeout=5.0)
            assert quiet_http.returncode == 0 and out_q == b"" and err_q == b"", (
                quiet_http.returncode, out_q, err_q
            )
        finally:
            if quiet_http.poll() is None:
                quiet_http.kill()
                quiet_http.wait(timeout=5.0)

        # 5. Stage 3 split-transport, HTTP timeout, malformed body, /status, and BLOAT-9 tool helper checks.
        split_ws = ws / f"split_{sentinel_token}"
        split_ws.mkdir()
        split_http = subprocess.Popen(
            [
                str(baas_app), "mcp", "--transport", "http", "--host", "127.0.0.1",
                "--port", "0", "--workspace", str(split_ws),
            ],
            cwd=str(ws),
            env=env_with_token,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            split_port_holder = []
            split_stderr_lines = []
            split_ready = threading.Event()

            def read_split_stderr():
                while True:
                    line = split_http.stderr.readline().decode("utf-8", "replace")
                    if not line:
                        break
                    assert sentinel_token not in line, "Raw BAAS_IPC_TOKEN leaked on split HTTP MCP stderr"
                    split_stderr_lines.append(line)
                    m = re.search(r"MCP_HTTP_LISTENING\s+http://127\.0\.0\.1:(\d+)/mcp", line)
                    if m and not split_port_holder:
                        split_port_holder.append(int(m.group(1)))
                        split_ready.set()

            t_split = threading.Thread(target=read_split_stderr, daemon=True)
            t_split.start()
            assert split_ready.wait(timeout=5.0) and split_port_holder, "Timed out waiting for split HTTP MCP"
            split_port = split_port_holder[0]

            def http_raw_request(method, path, body=b"", headers=None):
                conn = http.client.HTTPConnection("127.0.0.1", split_port, timeout=5.0)
                try:
                    conn.request(method, path, body=body, headers=headers or {})
                    resp = conn.getresponse()
                    raw = resp.read()
                    return resp.status, raw
                finally:
                    conn.close()

            auth_bearer = {"Authorization": f"Bearer {sentinel_token}"}
            auth_x_hdr = {"X-BAAS-Token": sentinel_token, "Content-Type": "application/json"}

            # 5a. /healthz, /status, and /mcp auth & loopback boundary checks.
            st, body = http_raw_request("GET", "/healthz")
            assert st == 200 and json.loads(body) == {"ok": True}, (st, body)
            st, _ = http_raw_request("GET", "/status")
            assert st == 401, f"Expected 401 on unauthenticated /status, got {st}"
            st, _ = http_raw_request("GET", "/status", headers={**auth_bearer, "Host": "evil.example"})
            assert st == 403, f"Expected 403 on bad Host /status, got {st}"
            st, body = http_raw_request("GET", "/status", headers=auth_bearer)
            assert st == 200, (st, body)
            status_doc = json.loads(body)
            assert status_doc["type"] == "mcp_status" and status_doc["status"]["transport"] == "http"
            assert status_doc["status"]["running"] is True
            st, _ = http_raw_request("POST", "/mcp", body=b'{"jsonrpc":"2.0","id":1,"method":"ping"}')
            assert st == 401, f"Expected 401 on unauthenticated POST /mcp, got {st}"

            # 5b. Malformed JSON bodies, empty body, non-object JSON, notification 202, unknown tool, and 413 cap.
            st, body = http_raw_request("POST", "/mcp", body=b"{not valid json", headers=auth_x_hdr)
            assert st == 200, (st, body)
            err_doc = json.loads(body)
            assert err_doc["id"] is None and err_doc["error"]["code"] == -32700, err_doc

            st, body = http_raw_request("POST", "/mcp", body=b"", headers=auth_x_hdr)
            assert st == 200, (st, body)
            err_doc = json.loads(body)
            assert err_doc["id"] is None and err_doc["error"]["code"] == -32700, err_doc

            st, body = http_raw_request("POST", "/mcp", body=b"[1, 2, 3]", headers=auth_x_hdr)
            assert st == 200, (st, body)
            err_doc = json.loads(body)
            assert err_doc["id"] is None and err_doc["error"]["code"] == -32600, err_doc

            st, body = http_raw_request(
                "POST",
                "/mcp",
                body=json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}).encode("utf-8"),
                headers=auth_x_hdr,
            )
            assert st == 202 and body == b"", (st, body)

            st, body = http_raw_request(
                "POST",
                "/mcp",
                body=json.dumps({
                    "jsonrpc": "2.0",
                    "id": 501,
                    "method": "tools/call",
                    "params": {"name": "no_such_tool"},
                }).encode("utf-8"),
                headers=auth_x_hdr,
            )
            assert st == 200, (st, body)
            err_doc = json.loads(body)
            assert err_doc["id"] == 501 and err_doc["error"]["code"] == -32601, err_doc

            oversize_conn = http.client.HTTPConnection("127.0.0.1", split_port, timeout=5.0)
            try:
                oversize_conn.putrequest("POST", "/mcp")
                oversize_conn.putheader("Host", f"127.0.0.1:{split_port}")
                oversize_conn.putheader("X-BAAS-Token", sentinel_token)
                oversize_conn.putheader("Content-Type", "application/json")
                oversize_conn.putheader("Content-Length", str(20 * 1024 * 1024))
                oversize_conn.endheaders()
                oversize_resp = oversize_conn.getresponse()
                oversize_resp.read()
                assert oversize_resp.status == 413, f"Expected 413 for oversized payload, got {oversize_resp.status}"
            finally:
                oversize_conn.close()

            # 5c. HTTP read timeout (stalled partial POST must be closed by server and not wedge subsequent requests).
            t_start = time.monotonic()
            with socket.create_connection(("127.0.0.1", split_port), timeout=5.0) as slow_sock:
                slow_sock.settimeout(8.0)
                partial_req = (
                    f"POST /mcp HTTP/1.1\r\n"
                    f"Host: 127.0.0.1:{split_port}\r\n"
                    f"X-BAAS-Token: {sentinel_token}\r\n"
                    f"Content-Length: 1024\r\n\r\n"
                    f'{{"jsonrpc": '
                ).encode("utf-8")
                slow_sock.sendall(partial_req)
                try:
                    slow_reply = slow_sock.recv(4096)
                except ConnectionResetError:
                    slow_reply = b""
            elapsed = time.monotonic() - t_start
            assert 1.5 <= elapsed < 7.5, (
                f"Expected MCP HTTP read timeout (~3s), got {elapsed:.2f}s (reply={slow_reply!r})"
            )

            # Server must immediately remain responsive after dropping stalled client.
            st, body = http_raw_request(
                "POST",
                "/mcp",
                body=json.dumps({"jsonrpc": "2.0", "id": 502, "method": "ping"}).encode("utf-8"),
                headers=auth_x_hdr,
            )
            assert st == 200 and json.loads(body) == {"jsonrpc": "2.0", "id": 502, "result": {}}, (st, body)

            # 5d. Consolidated tool-helper & workspace-change notification checks over HTTP.
            def http_tool_call(req_id, tool_name, arguments):
                st_c, raw_c = http_raw_request(
                    "POST",
                    "/mcp",
                    body=json.dumps({
                        "jsonrpc": "2.0",
                        "id": req_id,
                        "method": "tools/call",
                        "params": {"name": tool_name, "arguments": arguments},
                    }).encode("utf-8"),
                    headers=auth_x_hdr,
                )
                assert st_c == 200, (st_c, raw_c)
                parsed_c = json.loads(raw_c)
                check_no_smart_keys(parsed_c)
                return parsed_c["result"]

            c_res = http_tool_call(510, "create_workflow", {"relative_path": "split/stage3.json", "start_state": "s0"})
            assert c_res["isError"] is False and c_res["structuredContent"]["ok"] is True

            v_ok = http_tool_call(511, "validate_workflow", {"relative_path": "split/stage3.json"})
            assert v_ok["isError"] is False and v_ok["structuredContent"]["has_errors"] is False

            v_bad = http_tool_call(512, "validate_workflow", {"relative_path": "../escape.json"})
            assert v_bad["isError"] is True
            assert v_bad["structuredContent"]["error"]["code"] == "PARENT_TRAVERSAL_REJECTED"

            sc_ok = http_tool_call(513, "get_contextual_schema", {"relative_path": "split/stage3.json"})
            assert sc_ok["isError"] is False and "schema" in sc_ok["structuredContent"]

            sc_bad = http_tool_call(514, "get_contextual_schema", {"draft_id": "missing_draft"})
            assert sc_bad["isError"] is True and sc_bad["structuredContent"]["error"]["code"] == "DRAFT_NOT_FOUND"

            sha_bad = http_tool_call(
                515,
                "apply_file_operations",
                {
                    "relative_path": "split/stage3.json",
                    "expected_sha256": "0" * 64,
                    "operations": [{"op": "create_state", "name": "s1"}],
                },
            )
            assert sha_bad["isError"] is True and sha_bad["structuredContent"]["applied"] is False
            assert sha_bad["structuredContent"]["error"]["code"] == "REVISION_CONFLICT"

            miss_ops = http_tool_call(516, "apply_file_operations", {"relative_path": "split/stage3.json"})
            assert miss_ops["isError"] is True and miss_ops["structuredContent"]["error"]["code"] == "MISSING_OPERATIONS"

            app_ok = http_tool_call(
                517,
                "apply_file_operations",
                {
                    "relative_path": "split/stage3.json",
                    "operations": [{"op": "create_state", "name": "s1"}],
                },
            )
            assert app_ok["isError"] is False and app_ok["structuredContent"]["applied"] is True

            ren_ok = http_tool_call(
                518,
                "rename_workflow",
                {"source_relative_path": "split/stage3.json", "target_relative_path": "split/stage3_renamed.json"},
            )
            assert ren_ok["isError"] is False

            del_res = http_tool_call(
                519,
                "delete_workflow",
                {"relative_path": "split/stage3_renamed.json", "confirm_delete": True},
            )
            assert del_res["isError"] is False and del_res["structuredContent"]["deleted"] is True

            split_http.stdin.write(b"stop\n")
            split_http.stdin.close()
            assert split_http.wait(timeout=5.0) == 0
            t_split.join(timeout=2.0)

            ws_events = []
            for ln in split_stderr_lines:
                if ln.startswith("{"):
                    doc = json.loads(ln)
                    if doc.get("type") == "workspace_changed":
                        ws_events.append(doc)
            assert [e["op"] for e in ws_events] == [
                "create_workflow",
                "apply_file_operations",
                "rename_workflow",
                "delete_workflow",
            ], ws_events
        finally:
            if split_http.poll() is None:
                split_http.kill()
                split_http.wait(timeout=5.0)

        # 5e. Split stdio transport: CRLF framing, empty line skip, and workspace_changed event emission.
        stdio_split_input = (
            b"\r\n\n"
            + json.dumps({
                "jsonrpc": "2.0",
                "id": 601,
                "method": "tools/call",
                "params": {"name": "create_workflow", "arguments": {"relative_path": "stdio_split.json"}},
            }).encode("utf-8")
            + b"\r\n\r\n"
            + json.dumps({"jsonrpc": "2.0", "id": 602, "method": "ping"}).encode("utf-8")
            + b"\r\n"
        )
        stdio_split = subprocess.run(
            [str(baas_app), "mcp", "--transport", "stdio", "--workspace", str(split_ws)],
            cwd=str(ws),
            env=env_with_token,
            input=stdio_split_input,
            capture_output=True,
            timeout=10.0,
        )
        assert stdio_split.returncode == 0, stdio_split
        stdio_out_lines = [json.loads(ln) for ln in stdio_split.stdout.decode("utf-8").splitlines() if ln.strip()]
        assert len(stdio_out_lines) == 2, stdio_out_lines
        assert stdio_out_lines[0]["id"] == 601 and stdio_out_lines[0]["result"]["isError"] is False
        assert stdio_out_lines[1] == {"jsonrpc": "2.0", "id": 602, "result": {}}
        stdio_err_text = stdio_split.stderr.decode("utf-8", "replace")
        assert sentinel_token not in stdio_err_text
        stdio_err_docs = [json.loads(ln) for ln in stdio_err_text.splitlines() if ln.strip()]
        assert any(d.get("type") == "mcp_status" and d["status"]["transport"] == "stdio" for d in stdio_err_docs)
        assert any(
            d.get("type") == "workspace_changed" and d.get("op") == "create_workflow"
            and d.get("relative_path") == "stdio_split.json"
            for d in stdio_err_docs
        ), stdio_err_docs

    print("BAAS_APP --mcp stdio and loopback HTTP end-to-end verification passed.")


if __name__ == "__main__":
    main()
