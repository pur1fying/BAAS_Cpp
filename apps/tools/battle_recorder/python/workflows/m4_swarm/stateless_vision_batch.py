#!/usr/bin/env python3
"""Stateless low-bandwidth Gemini Interactions API batch vision runner (OPT-21).

Sends ONE Q82-85 JPEG Delta Grid page per stateless `client.interactions.create(..., store=False)`
request with ZERO historical image context re-transmission (30x-100x lower upload bandwidth than
long-lived stateful multimodal subagents).

Usage:
  # 1) Dry-run bandwidth & page audit (0 API calls, works without GEMINI_API_KEY):
  python stateless_vision_batch.py --mode legacy-body \
      --input-dir <work-root>/legacy_fix/l2_video/<sample_id> \
      --out <work-root>/legacy_fix/l2_video/<sample_id>/edits_stateless.json \
      --dry-run

  # 2) Live concurrent stateless execution (requires `google-genai >= 3.8.0` and GEMINI_API_KEY):
  python stateless_vision_batch.py --mode legacy-body \
      --input-dir <dir> --out <edits.json> --model gemini-helium --workers 4 --jpeg-quality 82
"""

from __future__ import annotations

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor, as_completed
import io
import json
from pathlib import Path
import time
from typing import Any


BODY_EDIT_SCHEMA: dict[str, Any] = {
    "type": "object",
    "properties": {
        "edits": {
            "type": "array",
            "description": "Only non-zero delta edits or zero-contour drops for cells on this page.",
            "items": {
                "type": "object",
                "properties": {
                    "n": {"type": "integer", "description": "Cell index shown at top-left of the tile."},
                    "action": {"type": "string", "enum": ["delta", "drop"]},
                    "dl": {"type": "integer", "description": "Left edge delta px (expand left < 0, shrink > 0)."},
                    "dt": {"type": "integer", "description": "Top edge delta px (expand up < 0, shrink > 0)."},
                    "dr": {"type": "integer", "description": "Right edge delta px (expand right > 0, shrink < 0)."},
                    "db": {"type": "integer", "description": "Bottom edge delta px (expand down > 0, shrink < 0)."},
                    "why": {"type": "string", "description": "Concise visual reason (weapon barrel, halo, zero-contour)."},
                },
                "required": ["n", "action", "why"],
            },
        },
        "page_note": {"type": "string"},
    },
    "required": ["edits"],
}

VERIFY_SCHEMA: dict[str, Any] = {
    "type": "object",
    "properties": {
        "reject": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "v": {"type": "integer"},
                    "why": {"type": "string"},
                },
                "required": ["v", "why"],
            },
        },
        "partial": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "v": {"type": "integer"},
                    "mask": {"type": "string", "description": "4-bit LTRB mask: 1=keep cyan new, 0=revert red old."},
                    "why": {"type": "string"},
                },
                "required": ["v", "mask", "why"],
            },
        },
        "override": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "v": {"type": "integer"},
                    "dl": {"type": "integer"},
                    "dt": {"type": "integer"},
                    "dr": {"type": "integer"},
                    "db": {"type": "integer"},
                    "why": {"type": "string"},
                },
                "required": ["v", "dl", "dt", "dr", "db", "why"],
            },
        },
    },
    "required": ["reject", "partial", "override"],
}

MODE_CONFIG: dict[str, dict[str, Any]] = {
    "legacy-body": {
        "glob": "body_p*.jpg",
        "schema": BODY_EDIT_SCHEMA,
        "out_key": "body_edits",
        "prompt": (
            "You are inspecting ONE page of a 2x OPT-20 vernier Delta Grid for Blue Archive student body boxes. "
            "Include floating halos (even faint pale dots), hair/ears, full outfit/shoes, AND all visible held "
            "weapons and protruding gun barrels. Strictly exclude stu_h_bar HP bars, UI speech/reload bubbles, "
            "damage numbers, buff icons, cast ground shadows, muzzle flash VFX, and neighboring teammates. "
            "Sign rule: expand left dl<0, expand top dt<0, expand right dr>0, expand bottom db>0. "
            "Emit action='drop' ONLY when 100% overexposed/opaque-occluded with ZERO discernible contour. "
            "Return ONLY cells requiring >=2px correction or drop; omit accurate cells."
        ),
    },
    "legacy-hp": {
        "glob": "hp_p*.jpg",
        "schema": BODY_EDIT_SCHEMA,
        "out_key": "hp_edits",
        "prompt": (
            "You are inspecting ONE page of a 40-cell HP Delta Grid for allied Blue Archive #12 stu_h_bar anchors. "
            "Enclose the full outer white border [left_white_border .. right_white_border] including depleted gray "
            "trough, white shield strip, and dimmed bars. Drop ONLY enemy armor-colored bars (red/yellow/cyan/purple "
            "+ left dark-blue demon-eye emblem) or non-student boss/pillar/vehicle bars. "
            "Sign rule: expand left dl<0, expand top dt<0, expand right dr>0, expand bottom db>0. "
            "Return ONLY cells requiring correction or drop; omit accurate cells."
        ),
    },
    "verify-body": {
        "glob": "verify_body_p*.jpg",
        "schema": VERIFY_SCHEMA,
        "out_key": "verify_body",
        "prompt": (
            "Independent blind verifier for ONE red(BEFORE)/cyan(AFTER) body verification grid page. "
            "Reject false DELs if ANY silhouette/hair/halo contour remains visible. Reject or partial (LTRB mask, "
            "1=keep cyan, 0=revert red) any box clipping visible halos/gun barrels/shoes or actively expanding onto "
            "UI bubbles, VFX stars, shadows, or neighbors. Use override [dl,dt,dr,db] only for crisp residual fixes. "
            "Omit accurate edits."
        ),
    },
    "verify-hp": {
        "glob": "verify_hp_p*.jpg",
        "schema": VERIFY_SCHEMA,
        "out_key": "verify_hp",
        "prompt": (
            "Independent blind verifier for ONE red(BEFORE)/cyan(AFTER) HP bar verification grid page. "
            "Ensure cyan outer borders tightly enclose [left_white_border .. right_white_border] without clipping "
            "endcaps or including enemy/boss bars. Omit accurate edits."
        ),
    },
}


def encode_jpeg_bytes(path: Path, quality: int, max_width: int) -> bytes:
    """Re-encode image as optimized JPEG if needed to cap per-request upload bytes."""
    raw = path.read_bytes()
    if path.suffix.lower() in {".jpg", ".jpeg"} and max_width <= 0 and quality <= 0:
        return raw
    try:
        from PIL import Image
    except ImportError:
        return raw

    with Image.open(path) as im:
        rgb = im.convert("RGB")
        if max_width > 0 and rgb.width > max_width:
            new_h = max(1, int(round(rgb.height * (max_width / rgb.width))))
            rgb = rgb.resize((max_width, new_h), Image.Resampling.LANCZOS)
        buf = io.BytesIO()
        rgb.save(buf, format="JPEG", quality=quality, optimize=True)
        out = buf.getvalue()
        return out if len(out) < len(raw) or path.suffix.lower() not in {".jpg", ".jpeg"} else raw


def call_stateless_page(
    page_path: Path,
    mode: str,
    model: str,
    jpeg_quality: int,
    max_width: int,
    extra_context: str,
) -> tuple[str, dict[str, Any], int, float]:
    """Run one completely stateless Gemini Interactions API request (`store=False`)."""
    from google import genai  # Lazy import so --dry-run works without SDK installed.

    cfg = MODE_CONFIG[mode]
    t0 = time.perf_counter()
    jpg_bytes = encode_jpeg_bytes(page_path, quality=jpeg_quality, max_width=max_width)
    b64 = base64.b64encode(jpg_bytes).decode("utf-8")

    prompt = cfg["prompt"]
    if extra_context:
        prompt = f"{prompt}\nAdditional battle context: {extra_context}"

    client = genai.Client()
    interaction = client.interactions.create(
        model=model,
        store=False,
        input=[
            {"type": "text", "text": prompt},
            {"type": "image", "data": b64, "mime_type": "image/jpeg"},
        ],
        response_format={
            "type": "text",
            "mime_type": "application/json",
            "schema": cfg["schema"],
        },
    )
    elapsed = time.perf_counter() - t0
    parsed = json.loads(interaction.output_text or "{}")
    return page_path.name, parsed, len(jpg_bytes), elapsed


def merge_outputs(mode: str, page_results: list[tuple[str, dict[str, Any]]]) -> dict[str, Any]:
    """Convert per-page structured API results into driver-compatible edits.json / verdicts.json."""
    if mode in {"legacy-body", "legacy-hp"}:
        rows: list[list[Any]] = []
        seen_n: set[int] = set()
        for _, data in sorted(page_results, key=lambda item: item[0]):
            for item in data.get("edits", []):
                n = int(item["n"])
                if n in seen_n:
                    continue
                seen_n.add(n)
                why = str(item.get("why", "")).strip()
                if item.get("action") == "drop":
                    rows.append([n, "drop", why])
                else:
                    dl = int(item.get("dl", 0))
                    dt = int(item.get("dt", 0))
                    dr = int(item.get("dr", 0))
                    db = int(item.get("db", 0))
                    if (dl, dt, dr, db) != (0, 0, 0, 0):
                        rows.append([n, dl, dt, dr, db, why])
        rows.sort(key=lambda r: r[0])
        out = {"body_edits": [], "hp_edits": [], "relabel": [], "add_boxes": []}
        out[MODE_CONFIG[mode]["out_key"]] = rows
        return out

    suffix = "body" if mode == "verify-body" else "hp"
    out = {
        "reject_body": [],
        "partial_body": [],
        "override_body": [],
        "reject_hp": [],
        "partial_hp": [],
        "override_hp": [],
    }
    for _, data in sorted(page_results, key=lambda item: item[0]):
        for r in data.get("reject", []):
            out[f"reject_{suffix}"].append([int(r["v"]), str(r.get("why", ""))])
        for p in data.get("partial", []):
            out[f"partial_{suffix}"].append([int(p["v"]), str(p["mask"]), str(p.get("why", ""))])
        for o in data.get("override", []):
            out[f"override_{suffix}"].append(
                [int(o["v"]), int(o["dl"]), int(o["dt"]), int(o["dr"]), int(o["db"]), str(o.get("why", ""))]
            )
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description="OPT-21 Stateless Gemini Interactions API Batch Vision Runner")
    parser.add_argument("--mode", required=True, choices=sorted(MODE_CONFIG.keys()))
    parser.add_argument("--input-dir", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--glob", default="", help="Override default page glob.")
    parser.add_argument("--model", default="gemini-helium", help="Current Gemini model (default: gemini-helium).")
    parser.add_argument("--workers", type=int, default=4, help="Concurrent stateless API threads.")
    parser.add_argument("--jpeg-quality", type=int, default=82, help="JPEG quality (default: 82).")
    parser.add_argument("--max-width", type=int, default=0, help="Optional max width downscale (0 = keep native).")
    parser.add_argument("--context", default="", help="Optional short battle context note.")
    parser.add_argument("--dry-run", action="store_true", help="Estimate upload bytes without calling API.")
    args = parser.parse_args()

    pattern = args.glob or MODE_CONFIG[args.mode]["glob"]
    pages = sorted(args.input_dir.glob(pattern))
    if not pages:
        raise SystemExit(f"No pages matched {pattern!r} in {args.input_dir}")

    if args.dry_run:
        orig_bytes = sum(p.stat().st_size for p in pages)
        opt_bytes = sum(len(encode_jpeg_bytes(p, args.jpeg_quality, args.max_width)) for p in pages)
        # Stateful quadratic estimate: N pages read in sequence resends ~(N*(N+1)/2) copies of images.
        n_pages = len(pages)
        stateful_est = opt_bytes * (n_pages + 1) / 2.0
        report = {
            "dry_run": True,
            "mode": args.mode,
            "model": args.model,
            "pages": n_pages,
            "raw_total_mb": round(orig_bytes / 1e6, 3),
            "stateless_upload_mb": round(opt_bytes / 1e6, 3),
            "single_session_stateful_est_mb": round(stateful_est / 1e6, 3),
            "bandwidth_reduction_vs_stateful": f"{(stateful_est / max(1, opt_bytes)):.1f}x",
        }
        print(json.dumps(report, ensure_ascii=False, indent=2))
        return 0

    t0 = time.perf_counter()
    results: list[tuple[str, dict[str, Any]]] = []
    total_upload_bytes = 0
    with ThreadPoolExecutor(max_workers=max(1, args.workers)) as pool:
        futs = {
            pool.submit(
                call_stateless_page, p, args.mode, args.model, args.jpeg_quality, args.max_width, args.context
            ): p
            for p in pages
        }
        for fut in as_completed(futs):
            name, parsed, nbytes, elapsed = fut.result()
            total_upload_bytes += nbytes
            results.append((name, parsed))
            print(f"[ok] {name}: upload={nbytes/1024:.1f}KB elapsed={elapsed:.2f}s", flush=True)

    merged = merge_outputs(args.mode, results)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(merged, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n")
    wall = time.perf_counter() - t0
    print(
        json.dumps(
            {
                "mode": args.mode,
                "model": args.model,
                "pages": len(pages),
                "total_upload_mb": round(total_upload_bytes / 1e6, 3),
                "wall_sec": round(wall, 2),
                "avg_upload_kbps": round((total_upload_bytes / 1024.0) / max(0.01, wall), 1),
                "out": str(args.out),
            },
            ensure_ascii=False,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
