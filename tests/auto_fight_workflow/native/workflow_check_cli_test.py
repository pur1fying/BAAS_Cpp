#!/usr/bin/env python3
"""Verify Contract B headless baas_workflow_check CLI across all 5 server profiles."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path


FIVE_PROFILES = [
    ("CN", "zh-cn"),
    ("JP", "ja-jp"),
    ("Global", "en-us"),
    ("Global", "zh-tw"),
    ("Global", "ko-kr"),
]


def run_cli(binary: Path, args, stdin_bytes=None):
    return subprocess.run(
        [str(binary), *args],
        input=stdin_bytes,
        capture_output=True,
        check=False,
    )


def main():
    binary = Path(sys.argv[1]).resolve()
    repo_root = Path(sys.argv[2]).resolve()
    prefix_args = list(sys.argv[3:])
    sample_axis = repo_root / "apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json"
    assert binary.is_file(), f"Missing workflow check binary: {binary}"
    assert sample_axis.is_file(), f"Missing sample workflow: {sample_axis}"

    help_proc = run_cli(binary, [*prefix_args, "--help"])
    assert help_proc.returncode == 0, f"--help exited with {help_proc.returncode}"

    identities = set()
    for server, language in FIVE_PROFILES:
        proc = run_cli(binary, [*prefix_args, "--server", server, "--language", language, str(sample_axis)])
        assert proc.returncode == 0, (
            f"{server}/{language} exited with {proc.returncode}: "
            f"stdout={proc.stdout.decode('utf-8', 'replace')} stderr={proc.stderr.decode('utf-8', 'replace')}"
        )
        report = json.loads(proc.stdout.decode("utf-8"))
        assert report["baas_cpp_commit"] and report["baas_cpp_commit"] != "unknown"
        assert len(report["resource_identity"]) == 64
        identities.add(report["resource_identity"])
        assert report["has_errors"] is False
        summary = report["extracted_summary"]
        assert summary["battle_type"] == "normal"
        assert summary["yolo_model"] == "best.onnx"
        assert summary["state_count"] >= 3
        for student in ("Himari", "Kayoko", "Fuuka (New Year)", "Mika", "Koharu", "Eimi"):
            assert student in summary["students"], f"Missing {student} in {summary['students']}"

    assert len(identities) == 1, "All profiles in one build share one resource_identity"

    # --stdin mode matches file mode and handles warning-only workflows with exit code 0.
    raw_bytes = sample_axis.read_bytes()
    stdin_proc = run_cli(
        binary,
        [*prefix_args, "--server", "Global", "--language", "ko-kr", "--error-mode", "all", "--stdin"],
        stdin_bytes=raw_bytes,
    )
    assert stdin_proc.returncode == 0
    stdin_report = json.loads(stdin_proc.stdout.decode("utf-8"))
    assert stdin_report["has_errors"] is False
    assert stdin_report["resource_identity"] in identities

    # Invalid workflow returns exit code 2 with structured diagnostics.
    invalid_axis = {
        "formation": {"front": [], "all_appeared_skills": ["NonExistentStudent"]},
        "start_state": "missing_start",
        "actions": {},
        "conditions": {},
        "states": {"idle": {}},
    }
    bad_proc = run_cli(
        binary,
        [*prefix_args, "--server", "JP", "--language", "ja-jp", "--error-mode", "all", "--stdin"],
        stdin_bytes=json.dumps(invalid_axis).encode("utf-8"),
    )
    assert bad_proc.returncode == 2, f"Expected exit code 2, got {bad_proc.returncode}"
    bad_report = json.loads(bad_proc.stdout.decode("utf-8"))
    assert bad_report["has_errors"] is True
    assert len(bad_report["errors"]) >= 2
    assert any(err["severity"] == "error" for err in bad_report["errors"])

    # Unicode filename on disk works cleanly.
    with tempfile.TemporaryDirectory(prefix="baas-wf-check-") as tmp:
        unicode_file = Path(tmp) / "轴校验_国際服_테스트.json"
        unicode_file.write_bytes(raw_bytes)
        uni_proc = run_cli(binary, [*prefix_args, "--server", "Global", "--language", "zh-tw", str(unicode_file)])
        assert uni_proc.returncode == 0

    # S15-CLI-P2-2: FormationBackSax must discard partial students on JSON_PARSE_ERROR,
    # decode RFC 8259 escaped keys ("\u0062ack"), and keep only the last duplicate key.
    malformed_proc = run_cli(
        binary,
        [*prefix_args, "--server", "CN", "--language", "zh-cn", "--stdin"],
        stdin_bytes=b'{"formation":{"back":["Ako","Himari"]}, broken',
    )
    assert malformed_proc.returncode == 2
    malformed_report = json.loads(malformed_proc.stdout.decode("utf-8"))
    assert malformed_report["has_errors"] is True
    assert malformed_report["extracted_summary"]["students"] == [], malformed_report["extracted_summary"]

    escaped_back_proc = run_cli(
        binary,
        [*prefix_args, "--server", "CN", "--language", "zh-cn", "--stdin"],
        stdin_bytes=b'{"formation":{"\\u0062ack":["Ako"],"front":[],"all_appeared_skills":[]},"start_state":"s","actions":{},"conditions":{},"states":{"s":{}}}',
    )
    escaped_report = json.loads(escaped_back_proc.stdout.decode("utf-8"))
    assert "Ako" in escaped_report["extracted_summary"]["students"], escaped_report["extracted_summary"]

    dup_back_proc = run_cli(
        binary,
        [*prefix_args, "--server", "CN", "--language", "zh-cn", "--stdin"],
        stdin_bytes=b'{"formation":{"back":["OldStudent"],"back":["NewStudent"],"front":[],"all_appeared_skills":[]},"start_state":"s","actions":{},"conditions":{},"states":{"s":{}}}',
    )
    dup_report = json.loads(dup_back_proc.stdout.decode("utf-8"))
    assert "NewStudent" in dup_report["extracted_summary"]["students"], dup_report["extracted_summary"]
    assert "OldStudent" not in dup_report["extracted_summary"]["students"], dup_report["extracted_summary"]

    # CLI/IO errors return exit code 1.
    missing_proc = run_cli(binary, [*prefix_args, "--server", "CN", "--language", "zh-cn", "nonexistent_workflow_file.json"])
    assert missing_proc.returncode == 1
    bad_arg_proc = run_cli(binary, [*prefix_args, "--unknown-flag"])
    assert bad_arg_proc.returncode == 1

    label = " ".join([binary.name, *prefix_args])
    print(f"{label} passed all 5 server profiles, --stdin, exit codes 0/2/1, and UTF-8 paths.")


if __name__ == "__main__":
    main()
