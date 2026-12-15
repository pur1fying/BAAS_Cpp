"""Black-box checks for dispatch, stdout, UTF-8 paths, and exclusive protocols."""

import http.client
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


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
        env["BAAS_IPC_TOKEN"] = "ab" * 32
        with subprocess.Popen([app, "mcp", "--workspace", tmp, "--transport", "http", "--port", "0"],
                              cwd=cwd, stdin=-1, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env) as proc:
            try:
                line = proc.stderr.readline().decode()
                assert "MCP_HTTP_LISTENING" in line and env["BAAS_IPC_TOKEN"] not in line
                port = int(line.rsplit(":", 1)[1].split("/")[0])
                auth = {"Authorization": "Bearer " + env["BAAS_IPC_TOKEN"]}
                for headers, status in [({}, 401), ({"Host": "invalid"}, 403),
                                        (dict(auth, Origin="http://localhost:80@invalid"), 403),
                                        (auth, 200)]:
                    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                    connection.request("POST", "/mcp", b'{"jsonrpc":"2.0","id":1,"method":"ping"}', headers)
                    response = connection.getresponse()
                    assert response.status == status, (status, response.status)
                    connection.close()
                out, err = proc.communicate(b"stop\n", timeout=5)
                assert proc.returncode == 0 and not out and env["BAAS_IPC_TOKEN"].encode() not in err
            finally:
                if proc.poll() is None:
                    proc.terminate()


if __name__ == "__main__":
    main()
