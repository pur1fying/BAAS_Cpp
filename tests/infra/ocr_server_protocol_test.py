"""Exercise the installed OCR server through its public loopback protocol."""

import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile


def main():
    app = Path(sys.argv[1]).resolve()
    token = secrets.token_hex(32)
    env = dict(os.environ, BAAS_IPC_TOKEN=token)
    with tempfile.TemporaryDirectory() as tmp:
        runtime = Path(tmp) / "runtime.json"
        command = [app, "ocr", "serve", "--port", "0", "--runtime-file", runtime]
        with subprocess.Popen([*command, "--log-mode", "null"], cwd=tmp, env=env,
                              stdin=-1, stdout=-1, stderr=-1) as proc:
            try:
                line = proc.stdout.readline()
                assert line and token.encode() not in line, (line, proc.poll())
                ready = json.loads(line)
                assert ready["event"] == "ready" and ready["pid"] == proc.pid
                assert ready["auth_required"] and ready["protocol_version"] == 1
                assert token not in runtime.read_text(encoding="utf-8")
                assert subprocess.run(command, env=env, capture_output=True, timeout=5).returncode == 1

                other = [*command[:-1], Path(tmp) / "other.json"]
                assert subprocess.run(other, env=env, input=b"", capture_output=True, timeout=5).returncode == 1

                def send(route, data=None, expected=200, headers=None, raw=None):
                    conn = http.client.HTTPConnection("127.0.0.1", ready["port"], timeout=10)
                    fields = {"Authorization": "Bearer " + token} if headers is None else headers
                    payload = raw if raw is not None else json.dumps(data).encode()
                    method = "GET" if route in ("/health", "/release_all") else "POST"
                    conn.request(method, route, None if method == "GET" else payload, fields)
                    res = conn.getresponse()
                    content = res.read()
                    conn.close()
                    assert res.status == expected, (route, res.status, content)
                    return json.loads(content) if content.startswith(b"{") else content

                assert send("/health", headers={}) == {"status": "ok"}
                details = send("/health")
                for key in ("commit", "instance_id", "pid", "protocol_version"):
                    assert details[key] == ready[key]
                send("/test", expected=401, headers={})
                send("/test", expected=403, headers={"Host": "invalid"})
                send("/test", expected=403, headers={"Origin": "https://invalid"})
                send("/test", headers={"X-BAAS-Token": token})
                send("/init_model", expected=400, raw=b"{")
                send("/enable_thread_pool", {"thread_count": 2})
                send("/disable_thread_pool")
                language = {"language": ["en-us"]}
                assert send("/init_model", language)["ret"] == [1]
                assert "en-us" in send("/health")["loaded_languages"]
                send("/release_model", {"language": ["ja-jp"], "gpu_id": 0})
                assert send("/health")["provider"] == "cpu"
                assert send("/init_model", language)["ret"] == [2]
                send("/init_model", {"language": ["zh-cn"], "gpu_id": 0}, expected=409)
                image = app.parent / "resource/ocr_models/test_images/en-us.png"
                single = {"language": "en-us", "image": {"pass_method": 2, "local_path": str(image)}}
                assert send("/ocr_for_single_line", single)["text"] == "I love Aris"
                for pri in (-5, 0, 5, 8, 10, 99):
                    assert send("/ocr_for_single_line", dict(single, pri=pri))["text"] == "I love Aris"
                for bad_pri in ("high", 3.5, True, None):
                    send("/ocr_for_single_line", dict(single, pri=bad_pri), expected=400)
                def remote_once():
                    remote = subprocess.run([app, "ocr", "run", "--server-url", ready["url"],
                                             "--lang", "en-us", "--single-line", "--image", image, "--json"],
                                            capture_output=True, env=env, cwd=tmp, timeout=15)
                    assert remote.returncode == 0 and json.loads(remote.stdout)["text"] == "I love Aris", remote

                send("/release_all")
                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as clients:
                    futures = [clients.submit(remote_once) for _ in range(4)]
                    for future in futures:
                        future.result()
                stale = Path(tmp) / "stale.json"
                stale.write_text(json.dumps(dict(ready, generation="stale")), encoding="utf-8")
                wrong = subprocess.run([app, "ocr", "run", "--runtime-file", stale, "--lang", "en-us",
                                        "--image", image, "--json"], env=env, capture_output=True, timeout=5)
                assert wrong.returncode == 1 and not wrong.stdout
                assert "text_list" in send("/ocr", single)
                assert "text_boxes" in send("/get_text_boxes", single)
                for method in (-1, 3, 2**32, 1.5, True):
                    send("/ocr", {"language": "en-us", "image": {"pass_method": method}}, 400)
                name = ("" if os.name == "nt" else "/") + "b_" + secrets.token_hex(8)
                for key in ("name", "shared_memory_name"):
                    send("/create_shared_memory", {"shared_memory_name": name, "size": 768})
                    for shape in ([-1, 2], [1, 0], [1, 2**32 + 1], [16, 17], [65536, 65536]):
                        send("/ocr_for_single_line", {"language": "en-us", "image": {
                            "pass_method": 0, "resolution": shape, "shared_memory_name": name}}, 400)
                    send("/release_shared_memory", {"name": name, "shared_memory_name": "mismatch"}, 400)
                    send("/release_shared_memory", {key: name})
                legacy = ("" if os.name == "nt" else "/") + "\u56fd\u670d 1" + secrets.token_hex(4)
                send("/create_shared_memory", {"shared_memory_name": legacy, "size": 768})
                send("/release_shared_memory", {"name": legacy})
                owner = {"Authorization": "Bearer " + token, "X-BAAS-Client": "fixture"}
                other_owner = {"Authorization": "Bearer " + token, "X-BAAS-Client": "other-client"}
                with subprocess.Popen([sys.executable, "-c", "input()"], stdin=-1) as child:
                    try:
                        send("/create_shared_memory", {"shared_memory_name": name, "size": 768,
                                                       "client_pid": child.pid}, headers=owner)
                        # Idempotent reuse by the same (X-BAAS-Client, client_pid) must succeed.
                        send("/create_shared_memory", {"shared_memory_name": name, "size": 768,
                                                       "client_pid": child.pid}, headers=owner)
                        # Different owner requesting the same slot must be rejected.
                        send("/create_shared_memory", {"shared_memory_name": name, "size": 768,
                                                       "client_pid": child.pid}, expected=400, headers=other_owner)
                        send("/release_model", language, expected=409)
                        send("/release_all", expected=409)
                    finally:
                        child.kill()
                send("/create_shared_memory", {"shared_memory_name": name, "size": 768})
                send("/release_shared_memory", {"name": name})
                send("/release_model", language)
                send("/release_all")
                assert not send("/health")["loaded_languages"]
                output, err = proc.communicate(b"exit\n", timeout=5)
                assert not output and token.encode() not in err and proc.returncode == 0
                assert not runtime.exists()
            finally:
                if proc.poll() is None:
                    proc.kill()
        invalid = subprocess.run([*command, "--parent-pid", "2147483647"],
                                 input=b"", env=env, capture_output=True, timeout=5)
        assert invalid.returncode != 0 and not invalid.stdout
        env.pop("BAAS_IPC_TOKEN")
        restart = subprocess.run([*command, "--log-format", "json"], input=b"", cwd=tmp, env=env, capture_output=True, timeout=5)
        assert restart.returncode == 0 and not runtime.exists()
        assert "auth_token" not in json.loads(restart.stdout)
        file_mode = subprocess.run([*command, "--project-dir", app.parent, "--log-mode", "file",
                                    "--log-format", "json"], input=b"stop\n", cwd=tmp,
                                   env=env, capture_output=True, timeout=5)
        assert file_mode.returncode == 0 and not file_mode.stderr, file_mode
        assert json.loads(file_mode.stdout)["event"] == "ready"
        messages = [json.loads(line) for line in restart.stderr.splitlines()]
        assert messages and all(row["source"] == "baas_cpp" for row in messages)


if __name__ == "__main__":
    main()
