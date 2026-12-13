"""Hybrid dual-domain calibration & evaluation dataset builder for BAAS_Cpp ONNX quantization.

Materializes deterministic, zero-overlap calibration and evaluation datasets plus
``dataset_manifest.json`` for all 9 active FP32 models declared in
``BAAS_Cpp/resource/static.json``:
  1. yolo-best       (best.onnx)
  2. ocr-det-v4      (ch_PP-OCRv4_det_infer.onnx)
  3. ocr-det-v3      (ch_PP-OCRv3_det_infer.onnx)
  4. ocr-cls         (ch_ppocr_mobile_v2.0_cls_infer.onnx)
  5. ocr-rec-zh-cn   (rec_ch_PP-OCRv4_infer.onnx)
  6. ocr-rec-zh-tw   (rec_chinese_cht_PP-OCRv3_infer.onnx)
  7. ocr-rec-en-us   (rec_en_PP-OCRv3_infer.onnx)
  8. ocr-rec-ja-jp   (rec_japan_PP-OCRv3_infer.onnx)
  9. ocr-rec-ko-kr   (rec_korean_PP-OCRv3_infer.onnx)
"""

from __future__ import annotations

import argparse
from collections import defaultdict
from datetime import datetime, timezone
import hashlib
import io
import json
from pathlib import Path
import random
import shutil
import subprocess
import sys
import time
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Set, Tuple

import cv2
import numpy as np
import onnxruntime as ort
import pyarrow.parquet as pq
import pyclipper
import requests
from shapely.geometry import Polygon


DEFAULT_OUTPUT_ROOT = Path(r"D:\github\datasets\baas_quant_bench")
DEFAULT_BAAS_CPP_ROOT = Path(r"D:\github\BAAS_Cpp")
DEFAULT_BAAS_PY_ROOT = Path(r"D:\github\blue_archive_auto_script")
DEFAULT_RESOURCES_ROOT = Path(
    r"D:\github\BAAS_Cpp\build\conan-windows-msvc-release-baas\baas-resources\resource"
)
DEFAULT_AUTOFIGHT_ROOT = Path(r"D:\github\datasets\baas_autofight")
DEFAULT_SEED = 20261211

HF_MIRROR_HOSTS: Tuple[str, ...] = (
    "https://hf-mirror.com",
    "https://huggingface.co",
)

MODEL_IDS: Tuple[str, ...] = (
    "yolo-best",
    "ocr-det-v4",
    "ocr-det-v3",
    "ocr-cls",
    "ocr-rec-zh-cn",
    "ocr-rec-zh-tw",
    "ocr-rec-en-us",
    "ocr-rec-ja-jp",
    "ocr-rec-ko-kr",
)

LANG_TO_SERVER_DIR: Dict[str, str] = {
    "zh-cn": "CN",
    "zh-tw": "Global_zh-tw",
    "en-us": "Global_en-us",
    "ja-jp": "JP",
    "ko-kr": "Global_ko-kr",
}

LANG_TO_DICT_NAME: Dict[str, str] = {
    "zh-cn": "dict_chinese.txt",
    "zh-tw": "dict_chinese_cht.txt",
    "en-us": "dict_en.txt",
    "ja-jp": "dict_japan.txt",
    "ko-kr": "dict_korean.txt",
}

LANG_TO_REC_MODEL: Dict[str, str] = {
    "zh-cn": "rec_ch_PP-OCRv4_infer.onnx",
    "zh-tw": "rec_chinese_cht_PP-OCRv3_infer.onnx",
    "en-us": "rec_en_PP-OCRv3_infer.onnx",
    "ja-jp": "rec_japan_PP-OCRv3_infer.onnx",
    "ko-kr": "rec_korean_PP-OCRv3_infer.onnx",
}


def log(msg: str) -> None:
    """Print a flushed progress message."""
    print(f"[dataset_builder] {msg}", flush=True)


def posix_path(path: Path) -> str:
    """Normalize an absolute path to forward-slash POSIX string form."""
    return path.resolve().as_posix()


def image_pixel_sha256(img_bgr: np.ndarray) -> str:
    """Compute a deterministic SHA-256 digest of decoded image shape + pixels."""
    h, w = img_bgr.shape[:2]
    c = img_bgr.shape[2] if img_bgr.ndim == 3 else 1
    digest = hashlib.sha256()
    digest.update(f"{h}x{w}x{c}:".encode("ascii"))
    digest.update(np.ascontiguousarray(img_bgr).tobytes())
    return digest.hexdigest()


def orientation_invariant_sha256(img_bgr: np.ndarray) -> str:
    """Return a canonical pixel hash invariant to 180-degree rotation."""
    h0 = image_pixel_sha256(img_bgr)
    h180 = image_pixel_sha256(cv2.rotate(img_bgr, cv2.ROTATE_180))
    return min(h0, h180)


def read_image_bgr(path: Path) -> Optional[np.ndarray]:
    """Read an image file in 3-channel BGR format, supporting Unicode paths."""
    try:
        raw = np.fromfile(str(path), dtype=np.uint8)
        if raw.size == 0:
            return None
        img = cv2.imdecode(raw, cv2.IMREAD_COLOR)
        if img is None or img.ndim != 3 or img.shape[0] <= 0 or img.shape[1] <= 0:
            return None
        return img
    except Exception:
        return None


def decode_image_bytes(data: bytes) -> Optional[np.ndarray]:
    """Decode raw PNG/JPEG image bytes into a 3-channel BGR ndarray."""
    if not data:
        return None
    arr = np.frombuffer(data, dtype=np.uint8)
    img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
    if img is None or img.ndim != 3 or img.shape[0] <= 0 or img.shape[1] <= 0:
        return None
    return img


def write_png(path: Path, img_bgr: np.ndarray) -> Path:
    """Write a 3-channel BGR image to a PNG file safely."""
    path.parent.mkdir(parents=True, exist_ok=True)
    ok, buf = cv2.imencode(".png", img_bgr)
    if not ok:
        raise RuntimeError(f"Failed to encode PNG: {path}")
    path.write_bytes(buf.tobytes())
    return path


def load_ocr_dict_charset(dict_path: Path) -> Tuple[List[str], Set[str]]:
    """Load BAAS_Cpp CrnnNet keys list and valid UTF-8 character set.

    Matches ``CrnnNet::initModel`` in ``BAAS_Cpp/src/ocr/CrnnNet.cpp``:
    ``keys = ["#"] + lines(dict_path) + [" "]``.
    """
    lines = dict_path.read_text(encoding="utf-8").splitlines()
    keys = ["#"] + lines + [" "]
    valid_chars = set(lines) | {" "}
    return keys, valid_chars


def has_cjk(text: str) -> bool:
    """Return True if text contains at least one CJK Unified Ideograph."""
    return any("\u4e00" <= ch <= "\u9fff" for ch in text)


def has_kana(text: str) -> bool:
    """Return True if text contains Japanese Hiragana or Katakana."""
    return any(("\u3040" <= ch <= "\u309f") or ("\u30a0" <= ch <= "\u30ff") for ch in text)


def has_hangul(text: str) -> bool:
    """Return True if text contains Korean Hangul syllables."""
    return any("\uac00" <= ch <= "\ud7a3" for ch in text)


def is_clean_latin_ascii(text: str) -> bool:
    """Return True if text is non-empty ASCII containing at least one alphanumeric char."""
    return bool(text) and all(32 <= ord(ch) < 127 for ch in text) and any(ch.isalnum() for ch in text)


def uniform_sample_indices(total: int, count: int) -> List[int]:
    """Uniformly sample ``count`` distinct indices in ``[0, total)``."""
    if count >= total:
        return list(range(total))
    if count <= 0:
        return []
    if count == 1:
        return [0]
    step = float(total - 1) / float(count - 1)
    indices: List[int] = []
    used: Set[int] = set()
    for i in range(count):
        idx = int(round(i * step))
        idx = max(0, min(total - 1, idx))
        while idx in used and idx + 1 < total:
            idx += 1
        while idx in used and idx - 1 >= 0:
            idx -= 1
        used.add(idx)
        indices.append(idx)
    return sorted(indices)


class HttpRangeFile(io.RawIOBase):
    """Seekable HTTP Range file for streaming Parquet metadata and row groups.

    Splits large range reads into 8 MiB chunks with per-chunk retry and session
    reset so transient proxy drops do not fail row-group downloads.
    """

    CHUNK_BYTES = 8 * 1024 * 1024

    def __init__(self, urls: Sequence[str], timeout: int = 45) -> None:
        self.urls = list(urls)
        self.timeout = timeout
        self.sess = requests.Session()
        self.pos = 0
        self.bytes_fetched = 0
        self.final_url = ""
        self.size = 0
        self._resolve()

    def _resolve(self) -> None:
        last_err: Optional[Exception] = None
        for url in self.urls:
            for attempt in range(4):
                try:
                    resp = self.sess.get(
                        url,
                        headers={"Range": "bytes=0-0"},
                        allow_redirects=True,
                        timeout=self.timeout,
                    )
                    if resp.status_code in (200, 206):
                        content_range = resp.headers.get("Content-Range", "")
                        if "/" in content_range:
                            self.size = int(content_range.split("/")[-1])
                        elif "Content-Length" in resp.headers:
                            self.size = int(resp.headers["Content-Length"])
                        else:
                            raise RuntimeError(f"Missing Content-Range/Length from {url}")
                        self.final_url = resp.url
                        return
                    last_err = RuntimeError(f"HTTP {resp.status_code} for {url}")
                except Exception as exc:
                    last_err = exc
                    self.sess = requests.Session()
                time.sleep(1.0 * (attempt + 1))
        raise RuntimeError(f"Failed to probe remote Parquet URLs {self.urls}: {last_err}")

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            self.pos = offset
        elif whence == io.SEEK_CUR:
            self.pos += offset
        elif whence == io.SEEK_END:
            self.pos = self.size + offset
        else:
            raise ValueError(f"Unsupported whence: {whence}")
        self.pos = max(0, min(self.pos, self.size))
        return self.pos

    def _read_chunk(self, start: int, end: int) -> bytes:
        last_err: Optional[Exception] = None
        for attempt in range(6):
            try:
                resp = self.sess.get(
                    self.final_url,
                    headers={"Range": f"bytes={start}-{end}"},
                    timeout=self.timeout,
                )
                if resp.status_code in (200, 206):
                    data = resp.content
                    expected = end - start + 1
                    if len(data) == expected:
                        self.bytes_fetched += len(data)
                        return data
                    last_err = RuntimeError(
                        f"Short range read {start}-{end}: got {len(data)}, expected {expected}"
                    )
                else:
                    last_err = RuntimeError(f"HTTP {resp.status_code} for range {start}-{end}")
            except Exception as exc:
                last_err = exc
                self.sess = requests.Session()
            time.sleep(min(8.0, 1.5 * (attempt + 1)))
        raise RuntimeError(f"Failed chunk range read {start}-{end} from {self.final_url}: {last_err}")

    def read(self, n: int = -1) -> bytes:
        if self.pos >= self.size:
            return b""
        if n is None or n < 0:
            target_end = self.size - 1
        else:
            if n == 0:
                return b""
            target_end = min(self.size - 1, self.pos + n - 1)

        parts: List[bytes] = []
        cursor = self.pos
        while cursor <= target_end:
            chunk_end = min(target_end, cursor + self.CHUNK_BYTES - 1)
            parts.append(self._read_chunk(cursor, chunk_end))
            cursor = chunk_end + 1
        self.pos = target_end + 1
        return b"".join(parts)

    def readinto(self, b: bytearray) -> int:
        data = self.read(len(b))
        n = len(data)
        b[:n] = data
        return n


def build_hf_urls(dataset_id: str, rel_path: str) -> List[str]:
    """Return mirror-ordered HuggingFace resolve URLs for a dataset file."""
    rel = rel_path.lstrip("/")
    return [f"{host}/datasets/{dataset_id}/resolve/main/{rel}" for host in HF_MIRROR_HOSTS]


def download_small_parquet(
    dataset_id: str,
    rel_path: str,
    cache_path: Path,
) -> Path:
    """Download a small Parquet file with curl.exe resume and requests fallback."""
    if cache_path.is_file() and cache_path.stat().st_size > 1024:
        try:
            pq.ParquetFile(cache_path)
            return cache_path
        except Exception:
            cache_path.unlink(missing_ok=True)

    cache_path.parent.mkdir(parents=True, exist_ok=True)
    part_path = cache_path.with_suffix(cache_path.suffix + ".part")
    urls = build_hf_urls(dataset_id, rel_path)
    curl_exe = shutil.which("curl.exe") or shutil.which("curl")

    last_err: Optional[Exception] = None
    for url in urls:
        log(f"Downloading {dataset_id}/{rel_path} from {url}")
        if curl_exe:
            try:
                cmd = [
                    curl_exe,
                    "-fL",
                    "-C",
                    "-",
                    "--retry",
                    "5",
                    "--retry-delay",
                    "2",
                    "--connect-timeout",
                    "20",
                    "-o",
                    str(part_path),
                    url,
                ]
                proc = subprocess.run(cmd, check=False, capture_output=True, text=True)
                if proc.returncode == 0 and part_path.is_file():
                    pq.ParquetFile(part_path)
                    part_path.replace(cache_path)
                    return cache_path
                last_err = RuntimeError(f"curl failed ({proc.returncode}): {proc.stderr[-300:]}")
            except Exception as exc:
                last_err = exc
                part_path.unlink(missing_ok=True)

        # Fallback to requests streaming download
        for attempt in range(4):
            try:
                with requests.get(url, stream=True, timeout=60) as resp:
                    resp.raise_for_status()
                    with part_path.open("wb") as fh:
                        for chunk in resp.iter_content(chunk_size=1024 * 1024):
                            if chunk:
                                fh.write(chunk)
                pq.ParquetFile(part_path)
                part_path.replace(cache_path)
                return cache_path
            except Exception as exc:
                last_err = exc
                part_path.unlink(missing_ok=True)
                time.sleep(2.0 * (attempt + 1))

    raise RuntimeError(f"Failed to download {dataset_id}/{rel_path}: {last_err}")


def fetch_parquet_row_group(
    dataset_id: str,
    rel_path: str,
    row_group_idx: int,
    cache_dir: Path,
    cache_prefix: str,
    columns: Optional[List[str]] = None,
) -> Path:
    """Fetch and locally cache a single Parquet row group via HTTP Range requests."""
    cache_path = cache_dir / f"{cache_prefix}_rg{row_group_idx:03d}.parquet"
    if cache_path.is_file() and cache_path.stat().st_size > 1024:
        try:
            pq.ParquetFile(cache_path)
            return cache_path
        except Exception:
            cache_path.unlink(missing_ok=True)

    cache_dir.mkdir(parents=True, exist_ok=True)
    urls = build_hf_urls(dataset_id, rel_path)
    last_err: Optional[Exception] = None
    for host_idx in range(len(urls)):
        ordered = urls[host_idx:] + urls[:host_idx]
        try:
            t0 = time.time()
            log(f"Streaming {dataset_id}/{rel_path} row_group={row_group_idx} via {ordered[0]}")
            rf = HttpRangeFile([ordered[0]])
            pf = pq.ParquetFile(rf)
            table = pf.read_row_group(row_group_idx, columns=columns)
            tmp_path = cache_path.with_suffix(".parquet.tmp")
            pq.write_table(table, tmp_path)
            tmp_path.replace(cache_path)
            log(
                f"Cached {cache_path.name} ({len(table)} rows, "
                f"{rf.bytes_fetched / 1e6:.1f} MB in {time.time() - t0:.1f}s)"
            )
            return cache_path
        except Exception as exc:
            last_err = exc
            log(f"Row-group fetch retry on next mirror after error: {exc}")
    raise RuntimeError(
        f"Failed to fetch row_group={row_group_idx} of {dataset_id}/{rel_path}: {last_err}"
    )


def ensure_ocr_test_images(baas_cpp_root: Path, output_root: Path) -> Path:
    """Ensure BAAS locked ocr_test_images archive is fetched and extracted."""
    target_root = output_root / "baas_ocr_test_images"
    test_images_dir = target_root / "test_images"
    sentinel = test_images_dir / "ocr" / "en-us" / "0.png"
    if sentinel.is_file():
        return test_images_dir

    fetch_script = baas_cpp_root / "scripts" / "fetch_resources.py"
    lock_file = baas_cpp_root / "resources.lock.json"
    download_root = output_root / "downloads"
    cmd = [
        sys.executable,
        str(fetch_script),
        "--lock",
        str(lock_file),
        "--resource",
        "ocr_test_images",
        "--output-root",
        str(target_root),
        "--download-root",
        str(download_root),
    ]
    log(f"Fetching ocr_test_images via {fetch_script}")
    subprocess.run(cmd, check=True)
    if not sentinel.is_file():
        raise RuntimeError(f"ocr_test_images extraction incomplete: missing {sentinel}")
    return test_images_dir


# ---------------------------------------------------------------------------
# BAAS_Cpp-parity lightweight FP32 OCR helpers for BAAS domain filtering/crops
# ---------------------------------------------------------------------------

def _get_min_boxes(rect: Tuple[Any, Any, Any]) -> Tuple[np.ndarray, float]:
    """Match BAAS_Cpp ``getMinBoxes`` vertex ordering (TL, TR, BR, BL)."""
    max_side = float(max(rect[1][0], rect[1][1]))
    pts = cv2.boxPoints(rect)
    order = np.argsort(pts[:, 0], kind="mergesort")
    pts_sorted = pts[order]
    if pts_sorted[1, 1] > pts_sorted[0, 1]:
        idx1, idx4 = 0, 1
    else:
        idx1, idx4 = 1, 0
    if pts_sorted[3, 1] > pts_sorted[2, 1]:
        idx2, idx3 = 2, 3
    else:
        idx2, idx3 = 3, 2
    box = np.array(
        [pts_sorted[idx1], pts_sorted[idx2], pts_sorted[idx3], pts_sorted[idx4]],
        dtype=np.float32,
    )
    return box, max_side


def _box_score_fast(box: np.ndarray, pred: np.ndarray) -> float:
    """Match BAAS_Cpp ``boxScoreFast`` mean probability inside polygon."""
    h, w = pred.shape[:2]
    xmin = max(0, min(int(np.floor(box[:, 0].min())), w - 1))
    xmax = max(0, min(int(np.ceil(box[:, 0].max())), w - 1))
    ymin = max(0, min(int(np.floor(box[:, 1].min())), h - 1))
    ymax = max(0, min(int(np.ceil(box[:, 1].max())), h - 1))
    mask = np.zeros((ymax - ymin + 1, xmax - xmin + 1), dtype=np.uint8)
    shifted = box.copy()
    shifted[:, 0] -= xmin
    shifted[:, 1] -= ymin
    cv2.fillPoly(mask, [np.round(shifted).astype(np.int32)], 1)
    return float(cv2.mean(pred[ymin : ymax + 1, xmin : xmax + 1], mask)[0])


def _unclip_box(box: np.ndarray, unclip_ratio: float = 1.6) -> Optional[Tuple[Any, Any, Any]]:
    """Match BAAS_Cpp ``unClip`` using pyclipper round-join offset."""
    poly = Polygon(box)
    if poly.area <= 0.0 or poly.length <= 0.0:
        return None
    distance = poly.area * unclip_ratio / poly.length
    offset = pyclipper.PyclipperOffset()
    offset.AddPath(box.tolist(), pyclipper.JT_ROUND, pyclipper.ET_CLOSEDPOLYGON)
    expanded = offset.Execute(distance)
    if not expanded:
        return None
    pts = np.array(expanded[0], dtype=np.float32).reshape(-1, 1, 2)
    return cv2.minAreaRect(pts)


def order_quad_tl_tr_br_bl(pts: np.ndarray) -> np.ndarray:
    """Order 4 points canonically as [top-left, top-right, bottom-right, bottom-left]."""
    pts = np.asarray(pts, dtype=np.float32).reshape(-1, 2)
    if len(pts) != 4:
        rect = cv2.minAreaRect(pts)
        pts = cv2.boxPoints(rect)
    order = np.argsort(pts[:, 0], kind="mergesort")
    left = pts[order[:2]]
    right = pts[order[2:]]
    tl, bl = left[np.argsort(left[:, 1], kind="mergesort")]
    tr, br = right[np.argsort(right[:, 1], kind="mergesort")]
    return np.array([tl, tr, br, bl], dtype=np.float32)


def get_rotate_crop_image(
    img_bgr: np.ndarray,
    quad_pts: Sequence[Sequence[float]],
    auto_rotate_vertical: bool = True,
) -> Optional[np.ndarray]:
    """Warp a 4-point text box into an axis-aligned crop matching ``OcrUtils.cpp``."""
    h_img, w_img = img_bgr.shape[:2]
    pts = np.asarray(quad_pts, dtype=np.float32).reshape(-1, 2)
    if len(pts) < 4:
        return None
    quad = order_quad_tl_tr_br_bl(pts)
    quad[:, 0] = np.clip(quad[:, 0], 0.0, float(w_img - 1))
    quad[:, 1] = np.clip(quad[:, 1], 0.0, float(h_img - 1))

    crop_w = int(
        round(
            max(
                float(np.linalg.norm(quad[0] - quad[1])),
                float(np.linalg.norm(quad[3] - quad[2])),
            )
        )
    )
    crop_h = int(
        round(
            max(
                float(np.linalg.norm(quad[0] - quad[3])),
                float(np.linalg.norm(quad[1] - quad[2])),
            )
        )
    )
    if crop_w < 8 or crop_h < 8:
        return None
    dst = np.array([[0, 0], [crop_w, 0], [crop_w, crop_h], [0, crop_h]], dtype=np.float32)
    mat = cv2.getPerspectiveTransform(quad, dst)
    part = cv2.warpPerspective(
        img_bgr,
        mat,
        (crop_w, crop_h),
        borderMode=cv2.BORDER_REPLICATE,
    )
    if auto_rotate_vertical and float(part.shape[0]) >= float(part.shape[1]) * 1.5:
        part = cv2.flip(cv2.transpose(part), 0)
    return part


class FP32OcrHelper:
    """Lazy FP32 ONNX Runtime runner for DBNet detection and CrnnNet recognition."""

    def __init__(self, ocr_models_dir: Path) -> None:
        self.ocr_models_dir = ocr_models_dir
        self._det_sessions: Dict[str, ort.InferenceSession] = {}
        self._rec_sessions: Dict[str, Tuple[ort.InferenceSession, List[str]]] = {}

    def _get_det(self, model_name: str) -> ort.InferenceSession:
        if model_name not in self._det_sessions:
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 4
            opts.inter_op_num_threads = 1
            self._det_sessions[model_name] = ort.InferenceSession(
                str(self.ocr_models_dir / model_name),
                sess_options=opts,
                providers=["CPUExecutionProvider"],
            )
        return self._det_sessions[model_name]

    def _get_rec(self, lang: str) -> Tuple[ort.InferenceSession, List[str]]:
        if lang not in self._rec_sessions:
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 4
            opts.inter_op_num_threads = 1
            sess = ort.InferenceSession(
                str(self.ocr_models_dir / LANG_TO_REC_MODEL[lang]),
                sess_options=opts,
                providers=["CPUExecutionProvider"],
            )
            keys, _ = load_ocr_dict_charset(self.ocr_models_dir / LANG_TO_DICT_NAME[lang])
            self._rec_sessions[lang] = (sess, keys)
        return self._rec_sessions[lang]

    def detect_boxes(
        self,
        model_name: str,
        img_bgr: np.ndarray,
        padding: int = 50,
        max_side_len: int = 1024,
        box_thresh: float = 0.3,
        box_score_thresh: float = 0.5,
        unclip_ratio: float = 1.6,
    ) -> List[List[List[int]]]:
        """Run FP32 DBNet and return detected 4-point polygons in original image coords."""
        sess = self._get_det(model_name)
        h0, w0 = img_bgr.shape[:2]
        origin_max = max(h0, w0)
        resize = origin_max if (max_side_len <= 0 or max_side_len > origin_max) else max_side_len
        resize += 2 * padding
        padded = cv2.copyMakeBorder(
            img_bgr,
            padding,
            padding,
            padding,
            padding,
            cv2.BORDER_ISOLATED,
            value=(255, 255, 255),
        )
        sh, sw = padded.shape[:2]
        ratio = float(resize) / float(max(sw, sh))
        dw = max(32, (int(float(sw) * ratio) // 32) * 32)
        dh = max(32, (int(float(sh) * ratio) // 32) * 32)
        ratio_w = float(dw) / float(sw)
        ratio_h = float(dh) / float(sh)

        resized = cv2.resize(padded, (dw, dh))
        mean = np.array([0.485 * 255.0, 0.456 * 255.0, 0.406 * 255.0], dtype=np.float32)
        norm = np.array(
            [1.0 / (0.229 * 255.0), 1.0 / (0.224 * 255.0), 1.0 / (0.225 * 255.0)],
            dtype=np.float32,
        )
        tensor = ((resized.astype(np.float32) - mean) * norm).transpose(2, 0, 1)[None, ...]
        inp_name = sess.get_inputs()[0].name
        pred = sess.run(None, {inp_name: tensor})[0][0, 0]

        cbuf = np.clip(pred * 255.0, 0.0, 255.0).astype(np.uint8)
        _, thresh = cv2.threshold(cbuf, box_thresh * 255.0, 255.0, cv2.THRESH_BINARY)
        dil = cv2.dilate(thresh, cv2.getStructuringElement(cv2.MORPH_RECT, (2, 2)))
        contours, _ = cv2.findContours(dil, cv2.RETR_LIST, cv2.CHAIN_APPROX_SIMPLE)

        boxes: List[List[List[int]]] = []
        for cnt in contours[:1000]:
            if len(cnt) <= 2:
                continue
            rect = cv2.minAreaRect(cnt)
            min_box, long_side = _get_min_boxes(rect)
            if long_side < 3.0:
                continue
            if _box_score_fast(min_box, pred) < box_score_thresh:
                continue
            clip_rect = _unclip_box(min_box, unclip_ratio)
            if clip_rect is None:
                continue
            if clip_rect[1][0] < 1.001 and clip_rect[1][1] < 1.001:
                continue
            clip_box, clip_long_side = _get_min_boxes(clip_rect)
            if clip_long_side < 5.0:
                continue
            pts: List[List[int]] = []
            for pt in clip_box:
                x = int(pt[0] / ratio_w) - padding
                y = int(pt[1] / ratio_h) - padding
                x = max(0, min(w0 - 1, x))
                y = max(0, min(h0 - 1, y))
                pts.append([x, y])
            boxes.append(pts)
        boxes.reverse()
        return boxes

    def recognize_line(self, lang: str, img_bgr: np.ndarray) -> str:
        """Run FP32 CrnnNet on a single text-line crop and return CTC-decoded text."""
        sess, keys = self._get_rec(lang)
        h, w = img_bgr.shape[:2]
        dst_w = max(1, int(float(w) * 48.0 / float(h)))
        resized = cv2.resize(img_bgr, (dst_w, 48))
        tensor = ((resized.astype(np.float32) - 127.5) / 127.5).transpose(2, 0, 1)[None, ...]
        out = sess.run(None, {sess.get_inputs()[0].name: tensor})[0][0]
        idxs = out.argmax(axis=1)
        chars: List[str] = []
        last = 0
        key_size = len(keys)
        for step_idx, cls_idx in enumerate(idxs):
            val = int(cls_idx)
            if val > 0 and val < key_size and not (step_idx > 0 and val == last):
                chars.append(keys[val])
            last = val
        return "".join(chars)


# ---------------------------------------------------------------------------
# Polygon normalization helpers for public OCR datasets (Yesianrohn/OCR-Data)
# ---------------------------------------------------------------------------

def parse_flat_polygon(
    flat_poly: Sequence[float],
    img_w: int,
    img_h: int,
) -> Optional[List[List[float]]]:
    """Convert flat ``[x1, y1, x2, y2, ...]`` polygon into nested ``[[x, y], ...]``."""
    if not flat_poly or len(flat_poly) < 6 or (len(flat_poly) % 2) != 0:
        return None
    pts: List[List[float]] = []
    for idx in range(0, len(flat_poly), 2):
        x = max(0.0, min(float(img_w - 1), float(flat_poly[idx])))
        y = max(0.0, min(float(img_h - 1), float(flat_poly[idx + 1])))
        pts.append([round(x, 2), round(y, 2)])
    if len(pts) < 3:
        return None
    poly = Polygon(pts)
    if not poly.is_valid:
        poly = poly.buffer(0)
    if poly.is_empty or poly.area < 4.0:
        return None
    return pts


def crop_horizontal_public_poly(
    img_bgr: np.ndarray,
    flat_poly: Sequence[float],
) -> Optional[np.ndarray]:
    """Extract an upright horizontal text-line crop from a scene-text polygon."""
    if not flat_poly or len(flat_poly) < 8 or (len(flat_poly) % 2) != 0:
        return None
    pts = np.asarray(flat_poly, dtype=np.float32).reshape(-1, 2)
    quad = order_quad_tl_tr_br_bl(pts)
    w = float(max(np.linalg.norm(quad[0] - quad[1]), np.linalg.norm(quad[3] - quad[2])))
    h = float(max(np.linalg.norm(quad[0] - quad[3]), np.linalg.norm(quad[1] - quad[2])))
    # Reject vertical or tiny crops so horizontal recognizers evaluate valid lines
    if w < 16.0 or h < 12.0 or w < h * 1.1:
        return None
    # Reject strongly tilted polygons (> ~25 deg slope) to keep upright orientation clean
    dx = float(quad[1][0] - quad[0][0])
    dy = float(quad[1][1] - quad[0][1])
    if dx <= 1.0 or abs(dy) / max(1.0, dx) > 0.45:
        return None
    return get_rotate_crop_image(img_bgr, quad.tolist(), auto_rotate_vertical=False)


# ---------------------------------------------------------------------------
# Per-task dataset builders
# ---------------------------------------------------------------------------

def build_yolo_dataset(
    autofight_root: Path,
    stats_out: Dict[str, Any],
    sources_out: Dict[str, Any],
) -> Dict[str, Any]:
    """Build ``yolo-best`` calibration (240 disjoint raw frames) and val (296 labeled)."""
    raw_dir = autofight_root / "raw"
    val_img_dir = autofight_root / "labeled" / "images" / "val"
    val_lbl_dir = autofight_root / "labeled" / "labels" / "val"

    val_imgs = sorted(
        [p for p in val_img_dir.iterdir() if p.is_file() and p.suffix.lower() in (".png", ".jpg", ".jpeg")]
    )
    if not val_imgs:
        raise RuntimeError(f"No YOLO val images found in {val_img_dir}")

    eval_public: List[Dict[str, Any]] = []
    val_pixel_hashes: Set[str] = set()
    total_gt_boxes = 0

    for img_path in val_imgs:
        img = read_image_bgr(img_path)
        if img is None:
            raise RuntimeError(f"Corrupt YOLO val image: {img_path}")
        val_pixel_hashes.add(image_pixel_sha256(img))

        lbl_path = val_lbl_dir / f"{img_path.stem}.txt"
        boxes: List[List[Any]] = []
        if lbl_path.is_file():
            for raw_line in lbl_path.read_text(encoding="utf-8").splitlines():
                parts = raw_line.strip().split()
                if len(parts) != 5:
                    continue
                cls_id = int(float(parts[0]))
                cx, cy, bw, bh = (float(parts[1]), float(parts[2]), float(parts[3]), float(parts[4]))
                boxes.append([cls_id, cx, cy, bw, bh])
        total_gt_boxes += len(boxes)
        eval_public.append(
            {
                "id": f"yolo_val_{img_path.stem}",
                "image_path": posix_path(img_path),
                "boxes": boxes,
            }
        )

    def _raw_sort_key(path: Path) -> Tuple[int, str]:
        return (int(path.stem), path.name) if path.stem.isdigit() else (10**9, path.name)

    raw_imgs = sorted(
        [p for p in raw_dir.iterdir() if p.is_file() and p.suffix.lower() in (".png", ".jpg", ".jpeg")],
        key=_raw_sort_key,
    )

    disjoint_raw: List[Path] = []
    seen_raw_hashes: Set[str] = set()
    excluded_val_overlap = 0
    excluded_raw_dups = 0
    for img_path in raw_imgs:
        img = read_image_bgr(img_path)
        if img is None:
            continue
        sig = image_pixel_sha256(img)
        if sig in val_pixel_hashes:
            excluded_val_overlap += 1
            continue
        if sig in seen_raw_hashes:
            excluded_raw_dups += 1
            continue
        seen_raw_hashes.add(sig)
        disjoint_raw.append(img_path)

    target_calib = 240
    if len(disjoint_raw) < target_calib:
        raise RuntimeError(
            f"Only {len(disjoint_raw)} disjoint raw YOLO frames available (need {target_calib})"
        )
    chosen_indices = uniform_sample_indices(len(disjoint_raw), target_calib)
    calib: List[Dict[str, Any]] = []
    for idx_pos, raw_idx in enumerate(chosen_indices):
        img_path = disjoint_raw[raw_idx]
        calib.append(
            {
                "id": f"yolo_calib_{idx_pos:04d}_{img_path.stem}",
                "image_path": posix_path(img_path),
                "source": "baas",
            }
        )

    sources_out["yolo-best"] = {
        "calib": posix_path(raw_dir),
        "eval_public_images": posix_path(val_img_dir),
        "eval_public_labels": posix_path(val_lbl_dir),
    }
    stats_out["yolo-best"] = {
        "calib": len(calib),
        "calib_public": 0,
        "calib_baas": len(calib),
        "eval_public": len(eval_public),
        "eval_baas": 0,
        "total_eval_gt_boxes": total_gt_boxes,
        "raw_total_scanned": len(raw_imgs),
        "raw_excluded_val_pixel_overlap": excluded_val_overlap,
        "raw_excluded_internal_duplicates": excluded_raw_dups,
        "raw_disjoint_pool": len(disjoint_raw),
    }
    log(
        f"yolo-best ready: calib={len(calib)} (excluded {excluded_val_overlap} val-overlapping raw frames), "
        f"eval_public={len(eval_public)} ({total_gt_boxes} boxes)"
    )
    return {
        "task": "yolo",
        "calib": calib,
        "eval_public": eval_public,
        "eval_baas": [],
    }


def collect_baas_det_pool(
    server_langs: Sequence[Tuple[str, str]],
    det_model_name: str,
    baas_py_root: Path,
    ocr_test_images_dir: Path,
    ocr_models_dir: Path,
    helper: FP32OcrHelper,
    rng: random.Random,
) -> Tuple[List[Tuple[str, str, np.ndarray, str]], List[Tuple[str, str, np.ndarray, str]]]:
    """Collect deduplicated BAAS full screenshots and text-bearing UI images.

    Returns ``(priority_full_images, ui_template_images)`` where each entry is
    ``(lang, source_tag, img_bgr, pixel_sha256)``.
    """
    seen_hashes: Set[str] = set()
    full_items: List[Tuple[str, str, np.ndarray, str]] = []
    ui_items: List[Tuple[str, str, np.ndarray, str]] = []

    # 1. Full/multi-line OCR test screenshots + official model test images
    for lang, _ in server_langs:
        candidate_dirs = [ocr_test_images_dir / "ocr" / lang]
        if lang == "zh-cn":
            candidate_dirs.append(ocr_test_images_dir / "ocr" / "zh-cn_v3")
        for cdir in candidate_dirs:
            if not cdir.is_dir():
                continue
            for img_path in sorted(cdir.glob("*.png")):
                img = read_image_bgr(img_path)
                if img is None:
                    continue
                sig = image_pixel_sha256(img)
                if sig in seen_hashes:
                    continue
                boxes = helper.detect_boxes(det_model_name, img)
                if not boxes:
                    continue
                seen_hashes.add(sig)
                full_items.append((lang, f"ocr_test_{lang}_{img_path.stem}", img, sig))

        om_img_path = ocr_models_dir / "test_images" / f"{lang}.png"
        if om_img_path.is_file():
            img = read_image_bgr(om_img_path)
            if img is not None:
                sig = image_pixel_sha256(img)
                if sig not in seen_hashes and helper.detect_boxes(det_model_name, img):
                    seen_hashes.add(sig)
                    full_items.append((lang, f"ocr_models_test_{lang}", img, sig))

    # 2. Text-bearing BAAS UI templates from blue_archive_auto_script/src/images/<server>
    for lang, server_dir in server_langs:
        root = baas_py_root / "src" / "images" / server_dir
        if not root.is_dir():
            continue
        candidates: List[Tuple[int, str, np.ndarray, str]] = []
        for img_path in sorted(root.rglob("*.png")):
            img = read_image_bgr(img_path)
            if img is None:
                continue
            h, w = img.shape[:2]
            if max(h, w) < 40 or min(h, w) < 16:
                continue
            sig = image_pixel_sha256(img)
            if sig in seen_hashes:
                continue
            boxes = helper.detect_boxes(det_model_name, img)
            if not boxes:
                continue
            seen_hashes.add(sig)
            rel_tag = img_path.relative_to(root).with_suffix("").as_posix().replace("/", "_")
            area_score = h * w + len(boxes) * 5000
            candidates.append((area_score, f"ui_{lang}_{rel_tag}", img, sig))
        # Sort by richer/larger panels first with deterministic tie-breaking, then keep diverse mix
        candidates.sort(key=lambda item: (-item[0], item[1]))
        # Split into top rich panels and remainder, shuffle within each band for diversity
        top_band = candidates[: min(240, len(candidates))]
        rng.shuffle(top_band)
        for _, tag, img, sig in top_band:
            ui_items.append((lang, tag, img, sig))

    return full_items, ui_items


def build_ocr_det_v4_dataset(
    output_root: Path,
    parquet_cache_dir: Path,
    baas_py_root: Path,
    ocr_test_images_dir: Path,
    ocr_models_dir: Path,
    helper: FP32OcrHelper,
    seed: int,
    stats_out: Dict[str, Any],
    sources_out: Dict[str, Any],
) -> Tuple[Dict[str, Any], List[Path]]:
    """Build ``ocr-det-v4`` dataset from ReCTS (public) + BAAS CN screenshots.

    Also returns cached ReCTS row-group Parquet paths for reuse by ``ocr-rec-zh-cn``
    and ``ocr-cls``.
    """
    rng = random.Random(seed + 4)
    dataset_id = "Yesianrohn/OCR-Data"
    rel_path = "data/ReCTS-00000-of-00001.parquet"
    rects_rgs = [0, 1, 2, 3, 4, 5, 6]
    rg_paths = [
        fetch_parquet_row_group(dataset_id, rel_path, rg, parquet_cache_dir, "rects")
        for rg in rects_rgs
    ]

    # Collect clean public Chinese scene-text images (prefer zero-### images first)
    zero_hash_candidates: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []
    low_hash_candidates: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []
    seen_pub_hashes: Set[str] = set()

    for rg_idx, rg_path in zip(rects_rgs, rg_paths):
        table = pq.read_table(rg_path)
        n_rows = len(table)
        for i in range(n_rows):
            texts = table["texts"][i].as_py() or []
            raw_polys = table["polygons"][i].as_py() or []
            if not raw_polys or len(raw_polys) > 35:
                continue
            img_obj = table["image"][i].as_py()
            img_bytes = img_obj["bytes"] if isinstance(img_obj, dict) else img_obj
            img = decode_image_bytes(img_bytes)
            if img is None:
                continue
            h, w = img.shape[:2]
            polys: List[List[List[float]]] = []
            for fp in raw_polys:
                parsed = parse_flat_polygon(fp, w, h)
                if parsed is not None:
                    polys.append(parsed)
            if not polys:
                continue
            sig = image_pixel_sha256(img)
            if sig in seen_pub_hashes:
                continue
            seen_pub_hashes.add(sig)
            hash_cnt = sum(1 for t in texts if t == "###")
            item = (f"rects_rg{rg_idx:02d}_{i:04d}", img, polys, sig)
            if hash_cnt == 0:
                zero_hash_candidates.append(item)
            elif hash_cnt <= max(1, len(polys) // 5):
                low_hash_candidates.append(item)

    rng.shuffle(zero_hash_candidates)
    rng.shuffle(low_hash_candidates)
    pub_pool = zero_hash_candidates + low_hash_candidates
    need_pub_calib = 120
    need_pub_eval = 350
    if len(pub_pool) < need_pub_calib + need_pub_eval:
        raise RuntimeError(
            f"Insufficient ReCTS images for ocr-det-v4: got {len(pub_pool)}, "
            f"need {need_pub_calib + need_pub_eval}"
        )

    out_dir = output_root / "images" / "ocr-det-v4"
    shutil.rmtree(out_dir, ignore_errors=True)
    calib: List[Dict[str, Any]] = []
    eval_public: List[Dict[str, Any]] = []
    eval_baas: List[Dict[str, Any]] = []

    for idx, (tag, img, _polys, _sig) in enumerate(pub_pool[:need_pub_calib]):
        dst = write_png(out_dir / "calib" / f"pub_{idx:04d}_{tag}.png", img)
        calib.append(
            {
                "id": f"detv4_calib_pub_{idx:04d}",
                "image_path": posix_path(dst),
                "source": "public",
            }
        )

    for idx, (tag, img, polys, _sig) in enumerate(
        pub_pool[need_pub_calib : need_pub_calib + need_pub_eval]
    ):
        dst = write_png(out_dir / "eval_public" / f"pub_{idx:04d}_{tag}.png", img)
        eval_public.append(
            {
                "id": f"detv4_eval_pub_{idx:04d}",
                "image_path": posix_path(dst),
                "polygons": polys,
            }
        )

    # BAAS CN screenshots and text-bearing UI panels
    full_cn, ui_cn = collect_baas_det_pool(
        server_langs=[("zh-cn", "CN")],
        det_model_name="ch_PP-OCRv4_det_infer.onnx",
        baas_py_root=baas_py_root,
        ocr_test_images_dir=ocr_test_images_dir,
        ocr_models_dir=ocr_models_dir,
        helper=helper,
        rng=rng,
    )
    rng.shuffle(full_cn)
    half_full = len(full_cn) // 2
    baas_calib_pool = full_cn[:half_full]
    baas_eval_pool = full_cn[half_full:]

    need_baas_calib = 80
    need_baas_eval = 50
    rem_calib = max(0, need_baas_calib - len(baas_calib_pool))
    rem_eval = max(0, need_baas_eval - len(baas_eval_pool))
    if len(ui_cn) < rem_calib + rem_eval:
        raise RuntimeError(
            f"Insufficient BAAS CN UI images for ocr-det-v4: {len(ui_cn)} < {rem_calib + rem_eval}"
        )
    baas_calib_pool = (baas_calib_pool + ui_cn[:rem_calib])[:need_baas_calib]
    baas_eval_pool = (baas_eval_pool + ui_cn[rem_calib : rem_calib + rem_eval])[:need_baas_eval]

    for idx, (_lang, tag, img, _sig) in enumerate(baas_calib_pool):
        safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:60]
        dst = write_png(out_dir / "calib" / f"baas_{idx:04d}_{safe_tag}.png", img)
        calib.append(
            {
                "id": f"detv4_calib_baas_{idx:04d}",
                "image_path": posix_path(dst),
                "source": "baas",
            }
        )

    for idx, (_lang, tag, img, _sig) in enumerate(baas_eval_pool):
        safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:60]
        dst = write_png(out_dir / "eval_baas" / f"baas_{idx:04d}_{safe_tag}.png", img)
        eval_baas.append(
            {
                "id": f"detv4_eval_baas_{idx:04d}",
                "image_path": posix_path(dst),
                "source": "baas_ui",
                "subset": "ui",
                "gt_mode": "fp32_teacher",
            }
        )

    sources_out["ocr-det-v4"] = {
        "public_dataset": dataset_id,
        "public_split": "ReCTS",
        "public_parquet": rel_path,
        "public_row_groups": rects_rgs,
        "public_urls": build_hf_urls(dataset_id, rel_path),
        "baas_sources": [
            posix_path(baas_py_root / "src" / "images" / "CN"),
            posix_path(ocr_models_dir / "test_images" / "zh-cn.png"),
            posix_path(ocr_test_images_dir / "ocr" / "zh-cn"),
        ],
    }
    stats_out["ocr-det-v4"] = {
        "calib": len(calib),
        "calib_public": need_pub_calib,
        "calib_baas": len(baas_calib_pool),
        "eval_public": len(eval_public),
        "eval_baas": len(eval_baas),
        "public_zero_hash_available": len(zero_hash_candidates),
        "total_eval_public_polygons": sum(len(x["polygons"]) for x in eval_public),
    }
    log(
        f"ocr-det-v4 ready: calib={len(calib)} ({need_pub_calib} pub + {len(baas_calib_pool)} baas), "
        f"eval_public={len(eval_public)}, eval_baas={len(eval_baas)}"
    )
    return (
        {
            "task": "ocr_det",
            "calib": calib,
            "eval_public": eval_public,
            "eval_baas": eval_baas,
        },
        rg_paths,
    )


def build_ocr_det_v3_dataset(
    output_root: Path,
    parquet_cache_dir: Path,
    baas_py_root: Path,
    ocr_test_images_dir: Path,
    ocr_models_dir: Path,
    helper: FP32OcrHelper,
    seed: int,
    stats_out: Dict[str, Any],
    sources_out: Dict[str, Any],
) -> Tuple[Dict[str, Any], Dict[str, List[Path]]]:
    """Build ``ocr-det-v3`` dataset from MLT2019 (Latin/ZH/KO/JA) + BAAS JP/Global.

    Also returns cached MLT2019 row-group Parquet paths grouped by script for reuse
    by ``ocr-rec-ko-kr``, ``ocr-rec-ja-jp``, and ``ocr-cls``.
    """
    rng = random.Random(seed + 3)
    dataset_id = "Yesianrohn/OCR-Data"
    rel_path = "data/MLT2019-00000-of-00001.parquet"

    script_rgs: Dict[str, List[int]] = {
        "latin": [7],
        "zh": [16],
        "ko": [27],
        "ja": [30, 33],
    }
    cached_by_script: Dict[str, List[Path]] = {}
    for script, rgs in script_rgs.items():
        cached_by_script[script] = [
            fetch_parquet_row_group(dataset_id, rel_path, rg, parquet_cache_dir, "mlt2019")
            for rg in rgs
        ]

    seen_pub_hashes: Set[str] = set()
    per_script_pools: Dict[str, List[Tuple[str, np.ndarray, List[List[List[float]]], str]]] = {}
    for script, paths in cached_by_script.items():
        clean: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []
        fallback: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []
        for rg_idx, rg_path in zip(script_rgs[script], paths):
            table = pq.read_table(rg_path)
            for i in range(len(table)):
                texts = table["texts"][i].as_py() or []
                raw_polys = table["polygons"][i].as_py() or []
                if not raw_polys or len(raw_polys) > 40:
                    continue
                img_obj = table["image"][i].as_py()
                img_bytes = img_obj["bytes"] if isinstance(img_obj, dict) else img_obj
                img = decode_image_bytes(img_bytes)
                if img is None:
                    continue
                h, w = img.shape[:2]
                polys: List[List[List[float]]] = []
                for fp in raw_polys:
                    parsed = parse_flat_polygon(fp, w, h)
                    if parsed is not None:
                        polys.append(parsed)
                if not polys:
                    continue
                sig = image_pixel_sha256(img)
                if sig in seen_pub_hashes:
                    continue
                seen_pub_hashes.add(sig)
                hash_cnt = sum(1 for t in texts if t == "###")
                entry = (f"mlt_{script}_rg{rg_idx:02d}_{i:04d}", img, polys, sig)
                if hash_cnt <= max(1, len(polys) // 4):
                    clean.append(entry)
                else:
                    fallback.append(entry)
        rng.shuffle(clean)
        rng.shuffle(fallback)
        per_script_pools[script] = clean + fallback

    # Balanced script sampling: 30 calib + 88/88/87/87 eval_public = 120 + 350
    calib_quotas = {"latin": 30, "zh": 30, "ko": 30, "ja": 30}
    eval_quotas = {"latin": 88, "zh": 88, "ko": 87, "ja": 87}

    out_dir = output_root / "images" / "ocr-det-v3"
    shutil.rmtree(out_dir, ignore_errors=True)
    calib: List[Dict[str, Any]] = []
    eval_public: List[Dict[str, Any]] = []
    eval_baas: List[Dict[str, Any]] = []

    pub_calib_selected: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []
    pub_eval_selected: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []
    leftover: List[Tuple[str, np.ndarray, List[List[List[float]]], str]] = []

    for script in ("latin", "zh", "ko", "ja"):
        pool = per_script_pools[script]
        nc = min(calib_quotas[script], len(pool))
        ne = min(eval_quotas[script], max(0, len(pool) - nc))
        pub_calib_selected.extend(pool[:nc])
        pub_eval_selected.extend(pool[nc : nc + ne])
        leftover.extend(pool[nc + ne :])

    rng.shuffle(leftover)
    while len(pub_calib_selected) < 120 and leftover:
        pub_calib_selected.append(leftover.pop())
    while len(pub_eval_selected) < 350 and leftover:
        pub_eval_selected.append(leftover.pop())

    if len(pub_calib_selected) < 120 or len(pub_eval_selected) < 350:
        raise RuntimeError(
            f"Insufficient MLT2019 images for ocr-det-v3: "
            f"calib={len(pub_calib_selected)}, eval={len(pub_eval_selected)}"
        )

    for idx, (tag, img, _polys, _sig) in enumerate(pub_calib_selected[:120]):
        dst = write_png(out_dir / "calib" / f"pub_{idx:04d}_{tag}.png", img)
        calib.append(
            {
                "id": f"detv3_calib_pub_{idx:04d}",
                "image_path": posix_path(dst),
                "source": "public",
            }
        )

    for idx, (tag, img, polys, _sig) in enumerate(pub_eval_selected[:350]):
        dst = write_png(out_dir / "eval_public" / f"pub_{idx:04d}_{tag}.png", img)
        eval_public.append(
            {
                "id": f"detv3_eval_pub_{idx:04d}",
                "image_path": posix_path(dst),
                "polygons": polys,
            }
        )

    # BAAS JP + Global (en-us, zh-tw, ko-kr) screenshots and UI panels
    v3_servers = [
        ("ja-jp", "JP"),
        ("en-us", "Global_en-us"),
        ("zh-tw", "Global_zh-tw"),
        ("ko-kr", "Global_ko-kr"),
    ]
    full_v3, ui_v3 = collect_baas_det_pool(
        server_langs=v3_servers,
        det_model_name="ch_PP-OCRv3_det_infer.onnx",
        baas_py_root=baas_py_root,
        ocr_test_images_dir=ocr_test_images_dir,
        ocr_models_dir=ocr_models_dir,
        helper=helper,
        rng=rng,
    )

    by_lang_full: Dict[str, List[Tuple[str, str, np.ndarray, str]]] = defaultdict(list)
    by_lang_ui: Dict[str, List[Tuple[str, str, np.ndarray, str]]] = defaultdict(list)
    for item in full_v3:
        by_lang_full[item[0]].append(item)
    for item in ui_v3:
        by_lang_ui[item[0]].append(item)

    baas_calib_selected: List[Tuple[str, str, np.ndarray, str]] = []
    baas_eval_selected: List[Tuple[str, str, np.ndarray, str]] = []
    baas_calib_targets = {"ja-jp": 20, "en-us": 20, "zh-tw": 20, "ko-kr": 20}
    baas_eval_targets = {"ja-jp": 13, "en-us": 13, "zh-tw": 12, "ko-kr": 12}

    for lang in ("ja-jp", "en-us", "zh-tw", "ko-kr"):
        fl = by_lang_full[lang]
        ul = by_lang_ui[lang]
        rng.shuffle(fl)
        half = len(fl) // 2
        c_part = fl[:half]
        e_part = fl[half:]
        need_c = max(0, baas_calib_targets[lang] - len(c_part))
        need_e = max(0, baas_eval_targets[lang] - len(e_part))
        c_part = (c_part + ul[:need_c])[: baas_calib_targets[lang]]
        e_part = (e_part + ul[need_c : need_c + need_e])[: baas_eval_targets[lang]]
        baas_calib_selected.extend(c_part)
        baas_eval_selected.extend(e_part)

    for idx, (_lang, tag, img, _sig) in enumerate(baas_calib_selected):
        safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:60]
        dst = write_png(out_dir / "calib" / f"baas_{idx:04d}_{safe_tag}.png", img)
        calib.append(
            {
                "id": f"detv3_calib_baas_{idx:04d}",
                "image_path": posix_path(dst),
                "source": "baas",
            }
        )

    for idx, (_lang, tag, img, _sig) in enumerate(baas_eval_selected):
        safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:60]
        dst = write_png(out_dir / "eval_baas" / f"baas_{idx:04d}_{safe_tag}.png", img)
        eval_baas.append(
            {
                "id": f"detv3_eval_baas_{idx:04d}",
                "image_path": posix_path(dst),
                "source": "baas_ui",
                "subset": "ui",
                "gt_mode": "fp32_teacher",
            }
        )

    all_rgs = [rg for rgs in script_rgs.values() for rg in rgs]
    sources_out["ocr-det-v3"] = {
        "public_dataset": dataset_id,
        "public_split": "MLT2019",
        "public_parquet": rel_path,
        "public_row_groups": all_rgs,
        "public_script_row_groups": script_rgs,
        "public_urls": build_hf_urls(dataset_id, rel_path),
        "baas_sources": [
            posix_path(baas_py_root / "src" / "images" / sdir) for _, sdir in v3_servers
        ]
        + [posix_path(ocr_test_images_dir / "ocr" / lang) for lang, _ in v3_servers],
    }
    stats_out["ocr-det-v3"] = {
        "calib": len(calib),
        "calib_public": 120,
        "calib_baas": len(baas_calib_selected),
        "eval_public": len(eval_public),
        "eval_baas": len(eval_baas),
        "per_script_available": {k: len(v) for k, v in per_script_pools.items()},
        "total_eval_public_polygons": sum(len(x["polygons"]) for x in eval_public),
    }
    log(
        f"ocr-det-v3 ready: calib={len(calib)} (120 pub + {len(baas_calib_selected)} baas), "
        f"eval_public={len(eval_public)}, eval_baas={len(eval_baas)}"
    )
    return (
        {
            "task": "ocr_det",
            "calib": calib,
            "eval_public": eval_public,
            "eval_baas": eval_baas,
        },
        cached_by_script,
    )


def extract_baas_ui_crops_for_lang(
    lang: str,
    baas_py_root: Path,
    ocr_test_images_dir: Path,
    ocr_models_dir: Path,
    helper: FP32OcrHelper,
    rng: random.Random,
    need_calib: int,
    need_eval: int,
) -> Tuple[List[Tuple[str, np.ndarray, str]], List[Tuple[str, np.ndarray, str]], List[Tuple[str, np.ndarray, str]]]:
    """Extract BAAS UI text-line crops partitioned strictly by source screenshot.

    Returns ``(calib_crops, eval_crops, extra_crops_for_cls)`` where every crop is
    ``(tag, crop_bgr, source_image_sha256)`` and FP32 ``recognize_line`` is non-empty.
    """
    server_dir = LANG_TO_SERVER_DIR[lang]
    det_model = "ch_PP-OCRv4_det_infer.onnx" if lang == "zh-cn" else "ch_PP-OCRv3_det_infer.onnx"

    # Gather unique source images keyed by pixel SHA-256:
    # (source_sig, is_single_line, tag, img_bgr)
    sources: List[Tuple[str, bool, str, np.ndarray]] = []
    seen_src: Set[str] = set()

    # 1. Single-line test images from ocr_models/test_images and baas_ocr_test_images
    om_path = ocr_models_dir / "test_images" / f"{lang}.png"
    if om_path.is_file():
        img = read_image_bgr(om_path)
        if img is not None:
            sig = image_pixel_sha256(img)
            if sig not in seen_src:
                seen_src.add(sig)
                sources.append((sig, True, f"om_single_{lang}", img))

    sl_dir = ocr_test_images_dir / "ocr_for_single_line" / lang
    if sl_dir.is_dir():
        for p in sorted(sl_dir.glob("*.png")):
            img = read_image_bgr(p)
            if img is None:
                continue
            sig = image_pixel_sha256(img)
            if sig not in seen_src:
                seen_src.add(sig)
                sources.append((sig, True, f"sl_{lang}_{p.stem}", img))

    # 2. Full OCR screenshots
    ocr_dir = ocr_test_images_dir / "ocr" / lang
    if ocr_dir.is_dir():
        for p in sorted(ocr_dir.glob("*.png")):
            img = read_image_bgr(p)
            if img is None:
                continue
            sig = image_pixel_sha256(img)
            if sig not in seen_src:
                seen_src.add(sig)
                sources.append((sig, False, f"full_{lang}_{p.stem}", img))

    # 3. BAAS UI templates under src/images/<server_dir>
    ui_root = baas_py_root / "src" / "images" / server_dir
    if ui_root.is_dir():
        ui_paths = sorted(ui_root.rglob("*.png"))
        rng.shuffle(ui_paths)
        for p in ui_paths:
            img = read_image_bgr(p)
            if img is None:
                continue
            h, w = img.shape[:2]
            if max(h, w) < 32 or min(h, w) < 14:
                continue
            sig = image_pixel_sha256(img)
            if sig not in seen_src:
                seen_src.add(sig)
                rel = p.relative_to(ui_root).with_suffix("").as_posix().replace("/", "_")
                sources.append((sig, False, f"ui_{lang}_{rel[:40]}", img))

    # Partition source images strictly so calib and eval never share any source screenshot
    single_and_full = [s for s in sources if s[1] or s[2].startswith("full_")]
    ui_only = [s for s in sources if not (s[1] or s[2].startswith("full_"))]
    rng.shuffle(single_and_full)
    rng.shuffle(ui_only)

    # Reserve ~38% of sources for calib, ~62% for eval (matching 50 vs 80 ratio)
    sf_split = max(1, int(round(len(single_and_full) * 0.38)))
    ui_split = max(1, int(round(len(ui_only) * 0.38)))
    calib_sources = single_and_full[:sf_split] + ui_only[:ui_split]
    eval_sources = single_and_full[sf_split:] + ui_only[ui_split:]

    def _mine_crops(
        src_list: List[Tuple[str, bool, str, np.ndarray]],
        target_count: int,
        global_crop_hashes: Set[str],
    ) -> List[Tuple[str, np.ndarray, str]]:
        mined: List[Tuple[str, np.ndarray, str]] = []
        for src_sig, is_single, tag, img in src_list:
            if len(mined) >= target_count:
                break
            candidate_crops: List[Tuple[str, np.ndarray]] = []
            if is_single:
                candidate_crops.append((tag, img))
            else:
                boxes = helper.detect_boxes(det_model, img)
                for b_idx, box in enumerate(boxes):
                    crop = get_rotate_crop_image(img, box, auto_rotate_vertical=True)
                    if crop is None:
                        continue
                    ch, cw = crop.shape[:2]
                    if ch < 12 or cw < 16 or cw < ch:
                        continue
                    candidate_crops.append((f"{tag}_b{b_idx:02d}", crop))
            for c_tag, crop in candidate_crops:
                if len(mined) >= target_count:
                    break
                c_hash = orientation_invariant_sha256(crop)
                if c_hash in global_crop_hashes:
                    continue
                pred = helper.recognize_line(lang, crop).strip()
                if not pred:
                    continue
                global_crop_hashes.add(c_hash)
                mined.append((c_tag, crop, src_sig))
        return mined

    global_crop_hashes: Set[str] = set()
    # Mine extra crops for ocr-cls too (up to +45 per server from unused eval/calib tail)
    calib_all = _mine_crops(calib_sources, need_calib + 25, global_crop_hashes)
    eval_all = _mine_crops(eval_sources, need_eval + 30, global_crop_hashes)

    if len(calib_all) < need_calib or len(eval_all) < need_eval:
        raise RuntimeError(
            f"Insufficient BAAS UI crops for {lang}: calib={len(calib_all)} (need {need_calib}), "
            f"eval={len(eval_all)} (need {need_eval})"
        )

    calib_crops = calib_all[:need_calib]
    eval_crops = eval_all[:need_eval]
    cls_pool = calib_all[need_calib:] + eval_all[need_eval:]
    return calib_crops, eval_crops, cls_pool


def extract_battle_digit_crops(
    autofight_root: Path,
    static_cfg: Dict[str, Any],
    helper: FP32OcrHelper,
    rng: random.Random,
    need_calib: int = 80,
    need_eval: int = 200,
) -> Tuple[List[Tuple[str, np.ndarray]], List[Tuple[str, np.ndarray]]]:
    """Extract disjoint BAAS AutoFight battle digit crops from ``cost_recognition``.

    Uses exact OCR ROIs from ``BAAS_Cpp/resource/static.json`` (BossHealth,
    BattleTime, Skill slot cost) and enforces strict source-frame separation.
    """
    cr_root = autofight_root / "cost_recognition"
    all_frames = sorted(cr_root.rglob("*.png"))
    if not all_frames:
        raise RuntimeError(f"No battle frames found under {cr_root}")

    af_cfg = static_cfg["BAAS"]["auto_fight"]
    bh = af_cfg["BossHealth"]
    bt = af_cfg["BattleTime"]
    slot_costs = af_cfg["Skill"]["slot"]["cost_ocr"]["regions"]
    named_regions: List[Tuple[str, Tuple[int, int, int, int], bool]] = [
        ("boss_cur", tuple(bh["current_ocr_region"]), False),
        ("boss_max", tuple(bh["max_ocr_region"]), False),
        ("boss_all", tuple(bh["ocr_region"]), False),
        ("time_0", tuple(bt["ocr_region"][0]), False),
        ("time_1", tuple(bt["ocr_region"][1]), False),
        ("slot0_cost", tuple(slot_costs[0]), True),
        ("slot1_cost", tuple(slot_costs[1]), True),
        ("slot2_cost", tuple(slot_costs[2]), True),
    ]

    # Group frames by subfolder (e.g. JP/10, JP/20, ...) for uniform coverage
    by_sub: Dict[str, List[Path]] = defaultdict(list)
    for p in all_frames:
        by_sub[p.parent.relative_to(cr_root).as_posix()].append(p)

    calib_frames: List[Path] = []
    eval_frames: List[Path] = []
    for sub in sorted(by_sub):
        frames = list(by_sub[sub])
        rng.shuffle(frames)
        cut = max(1, int(round(len(frames) * 0.30)))
        calib_frames.extend(frames[:cut])
        eval_frames.extend(frames[cut:])
    rng.shuffle(calib_frames)
    rng.shuffle(eval_frames)

    seen_frame_hashes: Set[str] = set()
    seen_crop_hashes: Set[str] = set()
    allowed_digit_chars = set("0123456789,.:/ ")

    def _is_valid_battle_pred(pred: str, is_slot_cost: bool) -> bool:
        s = pred.strip()
        if not s:
            return False
        if is_slot_cost:
            return s.isdigit() and 1 <= len(s) <= 2
        digits = sum(1 for ch in s if ch.isdigit())
        return digits >= 3 and all(ch in allowed_digit_chars for ch in s)

    def _mine(frames: List[Path], target: int) -> List[Tuple[str, np.ndarray]]:
        out: List[Tuple[str, np.ndarray]] = []
        region_cursor = 0
        for frame_path in frames:
            if len(out) >= target:
                break
            img = read_image_bgr(frame_path)
            if img is None or img.shape[0] < 720 or img.shape[1] < 1280:
                continue
            f_sig = image_pixel_sha256(img)
            if f_sig in seen_frame_hashes:
                continue
            seen_frame_hashes.add(f_sig)

            # Rotate starting region across frames so all battle digit types are covered
            n_reg = len(named_regions)
            for offset in range(n_reg):
                r_name, (x1, y1, x2, y2), is_slot = named_regions[(region_cursor + offset) % n_reg]
                crop = img[y1:y2, x1:x2].copy()
                if crop.size == 0:
                    continue
                c_sig = image_pixel_sha256(crop)
                if c_sig in seen_crop_hashes:
                    continue
                pred = helper.recognize_line("en-us", crop)
                if not _is_valid_battle_pred(pred, is_slot):
                    continue
                seen_crop_hashes.add(c_sig)
                sub_tag = frame_path.parent.name.replace(".", "p")
                out.append((f"{sub_tag}_{frame_path.stem}_{r_name}", crop))
                region_cursor = (region_cursor + offset + 1) % n_reg
                break
        return out

    calib_crops = _mine(calib_frames, need_calib)
    eval_crops = _mine(eval_frames, need_eval)
    if len(calib_crops) < need_calib or len(eval_crops) < need_eval:
        raise RuntimeError(
            f"Insufficient battle_digits crops: calib={len(calib_crops)}/{need_calib}, "
            f"eval={len(eval_crops)}/{need_eval}"
        )
    return calib_crops, eval_crops


def mine_scene_rec_crops_from_parquets(
    rg_paths: Sequence[Path],
    valid_charset: Set[str],
    lang_predicate: Callable[[str], bool],
    rng: random.Random,
    need_calib: int,
    need_eval: int,
    prefix: str,
) -> Tuple[
    List[Tuple[str, np.ndarray, str]],
    List[Tuple[str, np.ndarray, str]],
    List[Tuple[str, np.ndarray, str, str]],
    Dict[str, int],
]:
    """Mine horizontal scene-text crops from ``Yesianrohn/OCR-Data`` Parquet row groups.

    Partitions strictly by source scene image so ``calib`` and ``eval_public`` share
    zero source photos and zero crop hashes. Also tracks exact OOV filtering statistics.
    Returns ``(calib_items, eval_items, extra_cls_items, oov_stats)`` where each item is
    ``(tag, crop_bgr, gt_text)``.
    """
    # Collect per-source-image valid crops: list of (src_key, [(tag, crop_bgr, text, hash)])
    oov_stats = {
        "total_lang_candidates": 0,
        "filtered_oov": 0,
        "filtered_geometry_or_non_horiz": 0,
        "kept_in_vocab": 0,
    }
    seen_src_hashes: Set[str] = set()
    by_source: List[Tuple[str, List[Tuple[str, np.ndarray, str, str]]]] = []

    for rg_idx, rg_path in enumerate(rg_paths):
        table = pq.read_table(rg_path)
        for row_idx in range(len(table)):
            texts = table["texts"][row_idx].as_py() or []
            polys = table["polygons"][row_idx].as_py() or []
            if not texts or not polys:
                continue
            # Quick check before decoding image
            lang_indices = [
                idx
                for idx, t in enumerate(texts)
                if t and t != "###" and lang_predicate(t)
            ]
            if not lang_indices:
                continue
            img_obj = table["image"][row_idx].as_py()
            img_bytes = img_obj["bytes"] if isinstance(img_obj, dict) else img_obj
            img = decode_image_bytes(img_bytes)
            if img is None:
                continue
            src_sig = image_pixel_sha256(img)
            if src_sig in seen_src_hashes:
                continue
            seen_src_hashes.add(src_sig)

            crops_here: List[Tuple[str, np.ndarray, str, str]] = []
            for box_idx in lang_indices:
                if box_idx >= len(polys):
                    continue
                txt = str(texts[box_idx]).strip()
                if not txt:
                    continue
                oov_stats["total_lang_candidates"] += 1
                if not all(ch in valid_charset for ch in txt):
                    oov_stats["filtered_oov"] += 1
                    continue
                crop = crop_horizontal_public_poly(img, polys[box_idx])
                if crop is None:
                    oov_stats["filtered_geometry_or_non_horiz"] += 1
                    continue
                c_hash = orientation_invariant_sha256(crop)
                crops_here.append((f"{prefix}_rg{rg_idx:02d}_r{row_idx:04d}_b{box_idx:02d}", crop, txt, c_hash))
                oov_stats["kept_in_vocab"] += 1
            if crops_here:
                by_source.append((src_sig, crops_here))

    rng.shuffle(by_source)
    seen_crop_hashes: Set[str] = set()
    calib_items: List[Tuple[str, np.ndarray, str]] = []
    eval_items: List[Tuple[str, np.ndarray, str]] = []
    cls_extra: List[Tuple[str, np.ndarray, str, str]] = []

    # Assign entire source images to calib until quota is met, then to eval, then cls extra
    for src_sig, crops_here in by_source:
        rng.shuffle(crops_here)
        # Cap crops per source image to 4 for broad scene diversity
        unique_here: List[Tuple[str, np.ndarray, str]] = []
        for tag, crop, txt, c_hash in crops_here:
            if c_hash in seen_crop_hashes:
                continue
            seen_crop_hashes.add(c_hash)
            unique_here.append((tag, crop, txt))
            if len(unique_here) >= 4:
                break
        if not unique_here:
            continue
        if len(calib_items) < need_calib:
            take = min(len(unique_here), need_calib - len(calib_items))
            calib_items.extend(unique_here[:take])
        elif len(eval_items) < need_eval:
            take = min(len(unique_here), need_eval - len(eval_items))
            eval_items.extend(unique_here[:take])
        elif len(cls_extra) < 180:
            for t_c, im_c, tx_c in unique_here[: max(0, 180 - len(cls_extra))]:
                cls_extra.append((t_c, im_c, tx_c, src_sig))

    if len(calib_items) < need_calib or len(eval_items) < need_eval:
        raise RuntimeError(
            f"Insufficient public scene rec crops for {prefix}: "
            f"calib={len(calib_items)}/{need_calib}, eval={len(eval_items)}/{need_eval}"
        )
    return calib_items, eval_items, cls_extra, oov_stats


def build_ocr_rec_datasets(
    output_root: Path,
    parquet_cache_dir: Path,
    baas_py_root: Path,
    autofight_root: Path,
    ocr_test_images_dir: Path,
    ocr_models_dir: Path,
    static_cfg: Dict[str, Any],
    rects_rg_paths: Sequence[Path],
    mlt_by_script: Dict[str, List[Path]],
    helper: FP32OcrHelper,
    seed: int,
    stats_out: Dict[str, Any],
    sources_out: Dict[str, Any],
) -> Tuple[
    Dict[str, Dict[str, Any]],
    List[Tuple[str, np.ndarray, str]],
    List[Tuple[str, np.ndarray, str]],
]:
    """Build all 5 ``ocr-rec-*`` datasets and return leftover pools for ``ocr-cls``.

    Returns ``(rec_models_dict, cls_public_pool, cls_baas_pool)`` where each pool
    item is ``(tag, crop_bgr, source_group_key)``.
    """
    rng = random.Random(seed + 100)
    rec_models: Dict[str, Dict[str, Any]] = {}
    cls_public_pool: List[Tuple[str, np.ndarray, str]] = []
    cls_baas_pool: List[Tuple[str, np.ndarray, str]] = []

    def _save_rec_model(
        model_id: str,
        pub_calib: Sequence[Tuple[str, np.ndarray, str]],
        pub_eval: Sequence[Tuple[str, np.ndarray, str]],
        baas_calib: Sequence[Tuple[str, np.ndarray]],
        baas_eval_ui: Sequence[Tuple[str, np.ndarray]],
        baas_calib_extra: Sequence[Tuple[str, np.ndarray]] = (),
        baas_eval_digits: Sequence[Tuple[str, np.ndarray]] = (),
        oov_stats: Optional[Dict[str, int]] = None,
        source_info: Optional[Dict[str, Any]] = None,
    ) -> None:
        out_dir = output_root / "images" / model_id
        shutil.rmtree(out_dir, ignore_errors=True)
        calib_list: List[Dict[str, Any]] = []
        eval_pub_list: List[Dict[str, Any]] = []
        eval_baas_list: List[Dict[str, Any]] = []

        for idx, (tag, img, _txt) in enumerate(pub_calib):
            dst = write_png(out_dir / "calib" / f"pub_{idx:04d}_{tag[:45]}.png", img)
            calib_list.append(
                {
                    "id": f"{model_id}_calib_pub_{idx:04d}",
                    "image_path": posix_path(dst),
                    "source": "public",
                }
            )
        for idx, (tag, img) in enumerate(baas_calib):
            safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:45]
            dst = write_png(out_dir / "calib" / f"baas_ui_{idx:04d}_{safe_tag}.png", img)
            calib_list.append(
                {
                    "id": f"{model_id}_calib_baas_ui_{idx:04d}",
                    "image_path": posix_path(dst),
                    "source": "baas",
                }
            )
        for idx, (tag, img) in enumerate(baas_calib_extra):
            safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:45]
            dst = write_png(out_dir / "calib" / f"baas_cost_{idx:04d}_{safe_tag}.png", img)
            calib_list.append(
                {
                    "id": f"{model_id}_calib_baas_cost_{idx:04d}",
                    "image_path": posix_path(dst),
                    "source": "baas",
                }
            )

        for idx, (tag, img, txt) in enumerate(pub_eval):
            dst = write_png(out_dir / "eval_public" / f"pub_{idx:04d}_{tag[:45]}.png", img)
            eval_pub_list.append(
                {
                    "id": f"{model_id}_eval_pub_{idx:04d}",
                    "image_path": posix_path(dst),
                    "text": txt,
                }
            )

        for idx, (tag, img) in enumerate(baas_eval_ui):
            safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:45]
            dst = write_png(out_dir / "eval_baas" / f"baas_ui_{idx:04d}_{safe_tag}.png", img)
            eval_baas_list.append(
                {
                    "id": f"{model_id}_eval_baas_ui_{idx:04d}",
                    "image_path": posix_path(dst),
                    "source": "baas_ui",
                    "subset": "ui",
                    "gt_mode": "fp32_teacher",
                }
            )

        for idx, (tag, img) in enumerate(baas_eval_digits):
            safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:45]
            dst = write_png(out_dir / "eval_baas" / f"baas_cost_{idx:04d}_{safe_tag}.png", img)
            eval_baas_list.append(
                {
                    "id": f"{model_id}_eval_baas_cost_{idx:04d}",
                    "image_path": posix_path(dst),
                    "source": "baas_cost",
                    "subset": "battle_digits",
                    "gt_mode": "fp32_teacher",
                }
            )

        rec_models[model_id] = {
            "task": "ocr_rec",
            "calib": calib_list,
            "eval_public": eval_pub_list,
            "eval_baas": eval_baas_list,
        }
        sources_out[model_id] = source_info or {}
        stats_out[model_id] = {
            "calib": len(calib_list),
            "calib_public": len(pub_calib),
            "calib_baas": len(baas_calib) + len(baas_calib_extra),
            "calib_baas_ui": len(baas_calib),
            "calib_baas_cost": len(baas_calib_extra),
            "eval_public": len(eval_pub_list),
            "eval_baas": len(eval_baas_list),
            "eval_baas_subsets": {
                "ui": len(baas_eval_ui),
                **({"battle_digits": len(baas_eval_digits)} if baas_eval_digits else {}),
            },
            "oov_filter": oov_stats or {},
        }
        log(
            f"{model_id} ready: calib={len(calib_list)} "
            f"({len(pub_calib)} pub + {len(baas_calib) + len(baas_calib_extra)} baas), "
            f"eval_public={len(eval_pub_list)}, eval_baas={len(eval_baas_list)}, "
            f"oov_filtered={(oov_stats or {}).get('filtered_oov', 0)}"
        )

    # ------------------------------------------------------------------
    # 1. ocr-rec-zh-cn: ReCTS public horizontal Chinese crops + BAAS CN
    # ------------------------------------------------------------------
    _, valid_zh_cn = load_ocr_dict_charset(ocr_models_dir / LANG_TO_DICT_NAME["zh-cn"])
    zh_pub_c, zh_pub_e, zh_cls_extra, zh_oov = mine_scene_rec_crops_from_parquets(
        rg_paths=rects_rg_paths,
        valid_charset=valid_zh_cn,
        lang_predicate=has_cjk,
        rng=rng,
        need_calib=150,
        need_eval=400,
        prefix="rects_zh",
    )
    zh_baas_c, zh_baas_e, zh_baas_cls = extract_baas_ui_crops_for_lang(
        "zh-cn", baas_py_root, ocr_test_images_dir, ocr_models_dir, helper, rng, 50, 80
    )
    cls_public_pool.extend([(f"zh_{t}", im, f"rects:{src}") for t, im, _, src in zh_cls_extra])
    cls_baas_pool.extend([(f"zh_{t}", im, src) for t, im, src in zh_baas_cls])
    _save_rec_model(
        "ocr-rec-zh-cn",
        zh_pub_c,
        zh_pub_e,
        [(t, im) for t, im, _ in zh_baas_c],
        [(t, im) for t, im, _ in zh_baas_e],
        oov_stats=zh_oov,
        source_info={
            "public_dataset": "Yesianrohn/OCR-Data",
            "public_split": "ReCTS",
            "public_urls": build_hf_urls("Yesianrohn/OCR-Data", "data/ReCTS-00000-of-00001.parquet"),
            "baas_server": "CN",
            "dict": LANG_TO_DICT_NAME["zh-cn"],
        },
    )

    # ------------------------------------------------------------------
    # 2. ocr-rec-zh-tw: ZihCiLin/traditional-chinese-ocr-synthetic + BAAS Global_zh-tw
    # ------------------------------------------------------------------
    _, valid_zh_tw = load_ocr_dict_charset(ocr_models_dir / LANG_TO_DICT_NAME["zh-tw"])
    zih_ds = "ZihCiLin/traditional-chinese-ocr-synthetic"
    zih_sem_path = download_small_parquet(
        zih_ds,
        "data/test_semantic-00000-of-00001.parquet",
        parquet_cache_dir / "zihcilin_test_semantic.parquet",
    )
    zih_tr_rgs = [0, 1, 2]
    zih_tr_paths = [
        fetch_parquet_row_group(
            zih_ds,
            "data/train-00000-of-00145.parquet",
            rg,
            parquet_cache_dir,
            "zihcilin_tr0",
        )
        for rg in zih_tr_rgs
    ]

    tw_oov = {
        "total_lang_candidates": 0,
        "filtered_oov": 0,
        "filtered_vertical_or_dup_text": 0,
        "kept_in_vocab": 0,
    }
    seen_tw_texts: Set[str] = set()
    seen_tw_hashes: Set[str] = set()
    tw_eval_sem: List[Tuple[str, np.ndarray, str]] = []
    tw_train_unique: List[Tuple[str, np.ndarray, str]] = []

    def _collect_zih(pq_path: Path, tag_prefix: str, target_list: List[Tuple[str, np.ndarray, str]]) -> None:
        table = pq.read_table(pq_path)
        for i in range(len(table)):
            layout = table["layout"][i].as_py()
            txt = (table["text"][i].as_py() or "").strip()
            if layout != 0 or not txt:
                tw_oov["filtered_vertical_or_dup_text"] += 1
                continue
            tw_oov["total_lang_candidates"] += 1
            if not all(ch in valid_zh_tw for ch in txt):
                tw_oov["filtered_oov"] += 1
                continue
            if txt in seen_tw_texts:
                tw_oov["filtered_vertical_or_dup_text"] += 1
                continue
            img_obj = table["image"][i].as_py()
            img_bytes = img_obj["bytes"] if isinstance(img_obj, dict) else img_obj
            img = decode_image_bytes(img_bytes)
            if img is None:
                continue
            h, w = img.shape[:2]
            if h < 14 or w < 24 or w < h:
                tw_oov["filtered_vertical_or_dup_text"] += 1
                continue
            sig = orientation_invariant_sha256(img)
            if sig in seen_tw_hashes:
                continue
            seen_tw_texts.add(txt)
            seen_tw_hashes.add(sig)
            tw_oov["kept_in_vocab"] += 1
            target_list.append((f"{tag_prefix}_{i:05d}", img, txt))

    _collect_zih(zih_sem_path, "zih_sem", tw_eval_sem)
    for rg_idx, tr_path in zip(zih_tr_rgs, zih_tr_paths):
        _collect_zih(tr_path, f"zih_tr_rg{rg_idx}", tw_train_unique)

    rng.shuffle(tw_eval_sem)
    rng.shuffle(tw_train_unique)
    need_tw_eval_extra = max(0, 400 - len(tw_eval_sem))
    if len(tw_train_unique) < 150 + need_tw_eval_extra:
        raise RuntimeError(
            f"Insufficient ZihCiLin zh-tw unique lines: sem={len(tw_eval_sem)}, train={len(tw_train_unique)}"
        )
    tw_pub_c = tw_train_unique[:150]
    tw_pub_e = (tw_eval_sem + tw_train_unique[150 : 150 + need_tw_eval_extra])[:400]
    tw_cls_extra = tw_train_unique[150 + need_tw_eval_extra : 150 + need_tw_eval_extra + 140]

    tw_baas_c, tw_baas_e, tw_baas_cls = extract_baas_ui_crops_for_lang(
        "zh-tw", baas_py_root, ocr_test_images_dir, ocr_models_dir, helper, rng, 50, 80
    )
    cls_public_pool.extend([(f"tw_{t}", im, f"zih:{t}") for t, im, _ in tw_cls_extra])
    cls_baas_pool.extend([(f"tw_{t}", im, src) for t, im, src in tw_baas_cls])
    _save_rec_model(
        "ocr-rec-zh-tw",
        tw_pub_c,
        tw_pub_e,
        [(t, im) for t, im, _ in tw_baas_c],
        [(t, im) for t, im, _ in tw_baas_e],
        oov_stats=tw_oov,
        source_info={
            "public_dataset": zih_ds,
            "public_splits": ["test_semantic", "train (shard 00000 rg 0..2)"],
            "public_urls": build_hf_urls(zih_ds, "data/test_semantic-00000-of-00001.parquet"),
            "baas_server": "Global_zh-tw",
            "dict": LANG_TO_DICT_NAME["zh-tw"],
        },
    )

    # ------------------------------------------------------------------
    # 3. ocr-rec-en-us: ICDAR2015_OCR + BAAS Global_en-us UI + BAAS cost_recognition
    # ------------------------------------------------------------------
    _, valid_en = load_ocr_dict_charset(ocr_models_dir / LANG_TO_DICT_NAME["en-us"])
    icdar_ds = "MiXaiLL76/ICDAR2015_OCR"
    icdar_train_pq = download_small_parquet(
        icdar_ds,
        "data/train-00000-of-00001.parquet",
        parquet_cache_dir / "icdar2015_ocr_train.parquet",
    )
    icdar_test_pq = download_small_parquet(
        icdar_ds,
        "data/test-00000-of-00001.parquet",
        parquet_cache_dir / "icdar2015_ocr_test.parquet",
    )

    en_oov = {
        "total_lang_candidates": 0,
        "filtered_oov": 0,
        "filtered_geometry": 0,
        "kept_in_vocab": 0,
    }
    seen_en_hashes: Set[str] = set()

    def _collect_icdar(pq_path: Path, prefix: str) -> List[Tuple[str, np.ndarray, str]]:
        table = pq.read_table(pq_path)
        items: List[Tuple[str, np.ndarray, str]] = []
        for i in range(len(table)):
            txt = (table["text"][i].as_py() or "").strip()
            if not txt:
                continue
            en_oov["total_lang_candidates"] += 1
            if not all(ch in valid_en for ch in txt):
                en_oov["filtered_oov"] += 1
                continue
            img_obj = table["image"][i].as_py()
            img_bytes = img_obj["bytes"] if isinstance(img_obj, dict) else img_obj
            img = decode_image_bytes(img_bytes)
            if img is None:
                continue
            h, w = img.shape[:2]
            if h < 12 or w < 16 or w < h:
                en_oov["filtered_geometry"] += 1
                continue
            sig = orientation_invariant_sha256(img)
            if sig in seen_en_hashes:
                continue
            seen_en_hashes.add(sig)
            en_oov["kept_in_vocab"] += 1
            items.append((f"{prefix}_{i:05d}", img, txt))
        return items

    en_test_all = _collect_icdar(icdar_test_pq, "ic15_test")
    en_train_all = _collect_icdar(icdar_train_pq, "ic15_train")
    rng.shuffle(en_test_all)
    rng.shuffle(en_train_all)
    en_pub_c = en_train_all[:150]
    en_pub_e = en_test_all[:400]
    en_cls_extra = en_train_all[150:310]

    en_baas_ui_c, en_baas_ui_e, en_baas_cls = extract_baas_ui_crops_for_lang(
        "en-us", baas_py_root, ocr_test_images_dir, ocr_models_dir, helper, rng, 50, 80
    )
    en_cost_c, en_cost_e = extract_battle_digit_crops(
        autofight_root, static_cfg, helper, rng, need_calib=80, need_eval=200
    )
    cls_public_pool.extend([(f"en_{t}", im, f"ic15:{t}") for t, im, _ in en_cls_extra])
    cls_baas_pool.extend([(f"en_{t}", im, src) for t, im, src in en_baas_cls])
    _save_rec_model(
        "ocr-rec-en-us",
        en_pub_c,
        en_pub_e,
        [(t, im) for t, im, _ in en_baas_ui_c],
        [(t, im) for t, im, _ in en_baas_ui_e],
        baas_calib_extra=en_cost_c,
        baas_eval_digits=en_cost_e,
        oov_stats=en_oov,
        source_info={
            "public_dataset": icdar_ds,
            "public_splits": ["train", "test"],
            "public_urls": build_hf_urls(icdar_ds, "data/test-00000-of-00001.parquet"),
            "baas_server": "Global_en-us",
            "baas_battle_digits": posix_path(autofight_root / "cost_recognition"),
            "dict": LANG_TO_DICT_NAME["en-us"],
        },
    )

    # ------------------------------------------------------------------
    # 4. ocr-rec-ja-jp: MLT2019 Japanese row groups + BAAS JP
    # ------------------------------------------------------------------
    _, valid_ja = load_ocr_dict_charset(ocr_models_dir / LANG_TO_DICT_NAME["ja-jp"])
    ja_rgs = list(mlt_by_script["ja"])
    # Fetch one additional Japanese row group (rg 31) to guarantee ample kana crops + cls pool
    ja_rgs.append(
        fetch_parquet_row_group(
            "Yesianrohn/OCR-Data",
            "data/MLT2019-00000-of-00001.parquet",
            31,
            parquet_cache_dir,
            "mlt2019",
        )
    )
    ja_pub_c, ja_pub_e, ja_cls_extra, ja_oov = mine_scene_rec_crops_from_parquets(
        rg_paths=ja_rgs,
        valid_charset=valid_ja,
        lang_predicate=has_kana,
        rng=rng,
        need_calib=150,
        need_eval=400,
        prefix="mlt_ja",
    )
    ja_baas_c, ja_baas_e, ja_baas_cls = extract_baas_ui_crops_for_lang(
        "ja-jp", baas_py_root, ocr_test_images_dir, ocr_models_dir, helper, rng, 50, 80
    )
    cls_public_pool.extend([(f"ja_{t}", im, f"mlt_ja:{src}") for t, im, _, src in ja_cls_extra])
    cls_baas_pool.extend([(f"ja_{t}", im, src) for t, im, src in ja_baas_cls])
    _save_rec_model(
        "ocr-rec-ja-jp",
        ja_pub_c,
        ja_pub_e,
        [(t, im) for t, im, _ in ja_baas_c],
        [(t, im) for t, im, _ in ja_baas_e],
        oov_stats=ja_oov,
        source_info={
            "public_dataset": "Yesianrohn/OCR-Data",
            "public_split": "MLT2019 (Japanese rg 30, 31, 33)",
            "public_urls": build_hf_urls("Yesianrohn/OCR-Data", "data/MLT2019-00000-of-00001.parquet"),
            "baas_server": "JP",
            "dict": LANG_TO_DICT_NAME["ja-jp"],
        },
    )

    # ------------------------------------------------------------------
    # 5. ocr-rec-ko-kr: MLT2019 Korean row groups + BAAS Global_ko-kr
    # ------------------------------------------------------------------
    _, valid_ko = load_ocr_dict_charset(ocr_models_dir / LANG_TO_DICT_NAME["ko-kr"])
    ko_rgs = list(mlt_by_script["ko"])
    ko_rgs.append(
        fetch_parquet_row_group(
            "Yesianrohn/OCR-Data",
            "data/MLT2019-00000-of-00001.parquet",
            26,
            parquet_cache_dir,
            "mlt2019",
        )
    )
    ko_pub_c, ko_pub_e, ko_cls_extra, ko_oov = mine_scene_rec_crops_from_parquets(
        rg_paths=ko_rgs,
        valid_charset=valid_ko,
        lang_predicate=has_hangul,
        rng=rng,
        need_calib=150,
        need_eval=400,
        prefix="mlt_ko",
    )
    ko_baas_c, ko_baas_e, ko_baas_cls = extract_baas_ui_crops_for_lang(
        "ko-kr", baas_py_root, ocr_test_images_dir, ocr_models_dir, helper, rng, 50, 80
    )
    cls_public_pool.extend([(f"ko_{t}", im, f"mlt_ko:{src}") for t, im, _, src in ko_cls_extra])
    cls_baas_pool.extend([(f"ko_{t}", im, src) for t, im, src in ko_baas_cls])
    _save_rec_model(
        "ocr-rec-ko-kr",
        ko_pub_c,
        ko_pub_e,
        [(t, im) for t, im, _ in ko_baas_c],
        [(t, im) for t, im, _ in ko_baas_e],
        oov_stats=ko_oov,
        source_info={
            "public_dataset": "Yesianrohn/OCR-Data",
            "public_split": "MLT2019 (Korean rg 26, 27)",
            "public_urls": build_hf_urls("Yesianrohn/OCR-Data", "data/MLT2019-00000-of-00001.parquet"),
            "baas_server": "Global_ko-kr",
            "dict": LANG_TO_DICT_NAME["ko-kr"],
        },
    )

    return rec_models, cls_public_pool, cls_baas_pool


def build_ocr_cls_dataset(
    output_root: Path,
    cls_public_pool: Sequence[Tuple[str, np.ndarray, str]],
    cls_baas_pool: Sequence[Tuple[str, np.ndarray, str]],
    baas_py_root: Path,
    helper: FP32OcrHelper,
    seed: int,
    stats_out: Dict[str, Any],
    sources_out: Dict[str, Any],
) -> Dict[str, Any]:
    """Build ``ocr-cls`` upright (0) vs 180-deg rotated (1) orientation dataset.

    Each source text-line crop is used AT MOST ONCE (either upright or rotated 180),
    and source-image groups are strictly partitioned across calib, eval_public, and
    eval_baas to prevent both crop-level and source-scene leakage.
    """
    rng = random.Random(seed + 77)
    seen_inv: Set[str] = set()

    def _group_dedup(
        pool: Sequence[Tuple[str, np.ndarray, str]],
        min_h: int = 14,
        min_w: int = 28,
        min_ratio: float = 1.15,
    ) -> List[Tuple[str, List[Tuple[str, np.ndarray]]]]:
        grouped: Dict[str, List[Tuple[str, np.ndarray]]] = defaultdict(list)
        for tag, img, src_key in pool:
            h, w = img.shape[:2]
            if h < min_h or w < min_w or (float(w) / float(h)) < min_ratio:
                continue
            sig = orientation_invariant_sha256(img)
            if sig in seen_inv:
                continue
            seen_inv.add(sig)
            grouped[src_key].append((tag, img))
        groups = list(grouped.items())
        rng.shuffle(groups)
        return groups

    pub_groups = _group_dedup(cls_public_pool)
    baas_groups = _group_dedup(cls_baas_pool)

    def _partition_groups(
        groups: List[Tuple[str, List[Tuple[str, np.ndarray]]]],
        n_first: int,
        n_second: int,
    ) -> Tuple[List[Tuple[str, np.ndarray]], List[Tuple[str, np.ndarray]]]:
        first: List[Tuple[str, np.ndarray]] = []
        second: List[Tuple[str, np.ndarray]] = []
        for _src_key, crops in groups:
            rng.shuffle(crops)
            if len(first) < n_first:
                take = min(len(crops), n_first - len(first))
                first.extend(crops[:take])
            elif len(second) < n_second:
                take = min(len(crops), n_second - len(second))
                second.extend(crops[:take])
        return first, second

    # Top up BAAS groups from unused BAAS UI templates across all 5 servers if needed
    baas_avail = sum(len(v) for _, v in baas_groups)
    used_baas_src = {k for k, _ in baas_groups}
    need_baas_total = 80 + 100  # 80 calib + 100 eval_baas
    if baas_avail < need_baas_total + 40:
        for lang, server_dir in LANG_TO_SERVER_DIR.items():
            if baas_avail >= need_baas_total + 40:
                break
            det_model = "ch_PP-OCRv4_det_infer.onnx" if lang == "zh-cn" else "ch_PP-OCRv3_det_infer.onnx"
            root = baas_py_root / "src" / "images" / server_dir
            if not root.is_dir():
                continue
            paths = sorted(root.rglob("*.png"))
            rng.shuffle(paths)
            for p in paths:
                if baas_avail >= need_baas_total + 40:
                    break
                img = read_image_bgr(p)
                if img is None:
                    continue
                src_sig = image_pixel_sha256(img)
                if src_sig in used_baas_src:
                    continue
                boxes = helper.detect_boxes(det_model, img)
                crops_here: List[Tuple[str, np.ndarray]] = []
                for b_idx, box in enumerate(boxes):
                    crop = get_rotate_crop_image(img, box, auto_rotate_vertical=True)
                    if crop is None:
                        continue
                    ch, cw = crop.shape[:2]
                    if ch < 14 or cw < 28 or float(cw) / float(ch) < 1.15:
                        continue
                    sig = orientation_invariant_sha256(crop)
                    if sig in seen_inv:
                        continue
                    seen_inv.add(sig)
                    crops_here.append((f"extra_{lang}_{p.stem}_{b_idx}", crop))
                if crops_here:
                    used_baas_src.add(src_sig)
                    baas_groups.append((src_sig, crops_here))
                    baas_avail += len(crops_here)
        rng.shuffle(baas_groups)

    pub_calib, pub_eval = _partition_groups(pub_groups, 120, 400)
    baas_calib, baas_eval = _partition_groups(baas_groups, 80, 100)

    if len(pub_calib) < 120 or len(pub_eval) < 400:
        raise RuntimeError(
            f"Insufficient public crops for ocr-cls: calib={len(pub_calib)}/120, eval={len(pub_eval)}/400"
        )
    if len(baas_calib) < 80 or len(baas_eval) < 100:
        raise RuntimeError(
            f"Insufficient BAAS crops for ocr-cls: calib={len(baas_calib)}/80, eval={len(baas_eval)}/100"
        )

    out_dir = output_root / "images" / "ocr-cls"
    shutil.rmtree(out_dir, ignore_errors=True)
    calib: List[Dict[str, Any]] = []
    eval_public: List[Dict[str, Any]] = []
    eval_baas: List[Dict[str, Any]] = []

    def _emit_balanced(
        items: Sequence[Tuple[str, np.ndarray]],
        subdir: str,
        id_prefix: str,
        extra_fields_fn: Callable[[int], Dict[str, Any]],
        dest_list: List[Dict[str, Any]],
    ) -> None:
        # Interleave upright (0) and 180-deg rotated (1) labels so any prefix slice stays balanced
        for idx, (tag, img) in enumerate(items):
            label = idx % 2
            out_img = img if label == 0 else cv2.rotate(img, cv2.ROTATE_180)
            safe_tag = "".join(c if c.isalnum() or c in "-_" else "_" for c in tag)[:40]
            dst = write_png(out_dir / subdir / f"{id_prefix}_{idx:04d}_lbl{label}_{safe_tag}.png", out_img)
            entry: Dict[str, Any] = {
                "id": f"{id_prefix}_{idx:04d}",
                "image_path": posix_path(dst),
            }
            entry.update(extra_fields_fn(label))
            dest_list.append(entry)

    # Calib: 120 public (60 upright + 60 rotated) + 80 BAAS (40 upright + 40 rotated) = 200 (100/100)
    _emit_balanced(
        pub_calib[:120],
        "calib",
        "cls_calib_pub",
        lambda lbl: {"source": "public", "label": lbl},
        calib,
    )
    _emit_balanced(
        baas_calib[:80],
        "calib",
        "cls_calib_baas",
        lambda lbl: {"source": "baas", "label": lbl},
        calib,
    )
    # Eval_public: 400 disjoint public crops (200 upright + 200 rotated)
    _emit_balanced(
        pub_eval[:400],
        "eval_public",
        "cls_eval_pub",
        lambda lbl: {"label": lbl},
        eval_public,
    )
    # Eval_baas: 100 disjoint BAAS crops (50 upright + 50 rotated), exact GT
    _emit_balanced(
        baas_eval[:100],
        "eval_baas",
        "cls_eval_baas",
        lambda lbl: {"source": "baas_ui", "subset": "ui", "gt_mode": "exact", "label": lbl},
        eval_baas,
    )

    sources_out["ocr-cls"] = {
        "public_sources": [
            "Yesianrohn/OCR-Data (ReCTS, MLT2019 JA/KO)",
            "ZihCiLin/traditional-chinese-ocr-synthetic",
            "MiXaiLL76/ICDAR2015_OCR",
        ],
        "baas_sources": "Disjoint BAAS DBNet UI text-line crops across CN/JP/Global_en-us/Global_zh-tw/Global_ko-kr",
        "rotation_policy": "Each source crop used once (label=0 upright, label=1 cv2.ROTATE_180)",
    }
    stats_out["ocr-cls"] = {
        "calib": len(calib),
        "calib_public": 120,
        "calib_baas": 80,
        "calib_label_0": sum(1 for x in calib if x["label"] == 0),
        "calib_label_1": sum(1 for x in calib if x["label"] == 1),
        "eval_public": len(eval_public),
        "eval_public_label_0": sum(1 for x in eval_public if x["label"] == 0),
        "eval_public_label_1": sum(1 for x in eval_public if x["label"] == 1),
        "eval_baas": len(eval_baas),
        "eval_baas_label_0": sum(1 for x in eval_baas if x["label"] == 0),
        "eval_baas_label_1": sum(1 for x in eval_baas if x["label"] == 1),
    }
    log(
        f"ocr-cls ready: calib={len(calib)} (100/100), eval_public={len(eval_public)} (200/200), "
        f"eval_baas={len(eval_baas)} (50/50)"
    )
    return {
        "task": "ocr_cls",
        "calib": calib,
        "eval_public": eval_public,
        "eval_baas": eval_baas,
    }


# ---------------------------------------------------------------------------
# Strict manifest verifier
# ---------------------------------------------------------------------------

def compute_manifest_sha256(manifest: Dict[str, Any]) -> str:
    """Compute canonical SHA-256 over the immutable model dataset payload."""
    payload = {
        "version": manifest["version"],
        "root": manifest["root"],
        "models": manifest["models"],
    }
    encoded = json.dumps(payload, sort_keys=True, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(encoded).hexdigest()


def verify_manifest(manifest_path: Path, ocr_models_dir: Path) -> Dict[str, Any]:
    """Verify schema, image integrity, GT validity, OOV=0, and ZERO cross-split overlap."""
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    assert manifest.get("version") == 1, "Manifest version must be 1"
    models = manifest.get("models", {})
    missing = [mid for mid in MODEL_IDS if mid not in models]
    if missing:
        raise AssertionError(f"Manifest missing required models: {missing}")

    expected_sha = compute_manifest_sha256(manifest)
    if manifest.get("manifest_sha256") != expected_sha:
        raise AssertionError(
            f"Manifest SHA-256 mismatch: stored={manifest.get('manifest_sha256')} computed={expected_sha}"
        )

    report: Dict[str, Any] = {}
    for model_id in MODEL_IDS:
        m = models[model_id]
        task = m["task"]
        split_paths: Dict[str, Set[str]] = {}
        split_hashes: Dict[str, Set[str]] = {}
        seen_ids: Set[str] = set()

        valid_charset: Optional[Set[str]] = None
        if task == "ocr_rec":
            lang = model_id.replace("ocr-rec-", "")
            _, valid_charset = load_ocr_dict_charset(ocr_models_dir / LANG_TO_DICT_NAME[lang])

        oov_violations = 0
        for split_name in ("calib", "eval_public", "eval_baas"):
            items = m.get(split_name, [])
            paths_set: Set[str] = set()
            hashes_set: Set[str] = set()
            for item in items:
                item_id = str(item["id"])
                if item_id in seen_ids:
                    raise AssertionError(f"Duplicate id {item_id} in {model_id}")
                seen_ids.add(item_id)

                img_path = Path(item["image_path"])
                if not img_path.is_file():
                    raise AssertionError(f"Missing image in {model_id}/{split_name}: {img_path}")
                img = read_image_bgr(img_path)
                if img is None:
                    raise AssertionError(f"Unreadable image in {model_id}/{split_name}: {img_path}")

                norm_p = posix_path(img_path).lower()
                if norm_p in paths_set:
                    raise AssertionError(f"Duplicate path within {model_id}/{split_name}: {img_path}")
                paths_set.add(norm_p)

                sig = (
                    orientation_invariant_sha256(img)
                    if task == "ocr_cls"
                    else image_pixel_sha256(img)
                )
                hashes_set.add(sig)

                # Validate task-specific GT contracts
                if split_name == "eval_public":
                    if task == "yolo":
                        boxes = item.get("boxes")
                        if not isinstance(boxes, list):
                            raise AssertionError(f"Invalid YOLO boxes in {item_id}")
                        for b in boxes:
                            if len(b) != 5:
                                raise AssertionError(f"Invalid YOLO box {b} in {item_id}")
                    elif task == "ocr_det":
                        polys = item.get("polygons")
                        if not polys:
                            raise AssertionError(f"Empty polygons in {item_id}")
                        for poly in polys:
                            if len(poly) < 3:
                                raise AssertionError(f"Degenerate polygon in {item_id}")
                    elif task == "ocr_cls":
                        if item.get("label") not in (0, 1):
                            raise AssertionError(f"Invalid label in {item_id}")
                    elif task == "ocr_rec":
                        txt = item.get("text", "")
                        if not txt:
                            raise AssertionError(f"Empty GT text in {item_id}")
                        assert valid_charset is not None
                        if not all(ch in valid_charset for ch in txt):
                            oov_violations += 1
                elif split_name == "eval_baas":
                    if task == "ocr_cls":
                        if item.get("label") not in (0, 1) or item.get("gt_mode") != "exact":
                            raise AssertionError(f"Invalid ocr-cls eval_baas item {item_id}")
                    else:
                        if item.get("gt_mode") != "fp32_teacher":
                            raise AssertionError(f"Expected fp32_teacher in {item_id}")

            split_paths[split_name] = paths_set
            split_hashes[split_name] = hashes_set

        if oov_violations > 0:
            raise AssertionError(f"{model_id} has {oov_violations} OOV eval_public items!")

        # Enforce ZERO path AND pixel-hash overlap between every pair of splits
        for s1, s2 in (("calib", "eval_public"), ("calib", "eval_baas"), ("eval_public", "eval_baas")):
            path_ov = split_paths[s1] & split_paths[s2]
            hash_ov = split_hashes[s1] & split_hashes[s2]
            if path_ov:
                raise AssertionError(f"{model_id} path overlap between {s1} and {s2}: {len(path_ov)}")
            if hash_ov:
                raise AssertionError(f"{model_id} pixel-hash overlap between {s1} and {s2}: {len(hash_ov)}")

        report[model_id] = {
            "calib": len(m["calib"]),
            "eval_public": len(m["eval_public"]),
            "eval_baas": len(m["eval_baas"]),
            "path_overlaps": 0,
            "pixel_hash_overlaps": 0,
            "oov_violations": oov_violations,
        }
    return report


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Materialize hybrid dual-domain calibration & eval datasets for BAAS_Cpp ONNX quantization."
    )
    parser.add_argument("--output-root", type=Path, default=DEFAULT_OUTPUT_ROOT)
    parser.add_argument("--baas-cpp-root", type=Path, default=DEFAULT_BAAS_CPP_ROOT)
    parser.add_argument("--baas-py-root", type=Path, default=DEFAULT_BAAS_PY_ROOT)
    parser.add_argument("--resources-root", type=Path, default=DEFAULT_RESOURCES_ROOT)
    parser.add_argument("--autofight-root", type=Path, default=DEFAULT_AUTOFIGHT_ROOT)
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED)
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="Skip building and only verify an existing dataset_manifest.json.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    output_root: Path = args.output_root.resolve()
    manifest_path = output_root / "dataset_manifest.json"
    ocr_models_dir = args.resources_root / "ocr_models"

    if args.verify_only:
        report = verify_manifest(manifest_path, ocr_models_dir)
        log("Verification passed:\n" + json.dumps(report, indent=2, ensure_ascii=False))
        return 0

    t_start = time.time()
    output_root.mkdir(parents=True, exist_ok=True)
    parquet_cache_dir = output_root / "downloads" / "parquet_cache"
    parquet_cache_dir.mkdir(parents=True, exist_ok=True)

    static_cfg = json.loads((args.baas_cpp_root / "resource" / "static.json").read_text(encoding="utf-8"))
    ocr_test_images_dir = ensure_ocr_test_images(args.baas_cpp_root, output_root)
    helper = FP32OcrHelper(ocr_models_dir)

    models_payload: Dict[str, Any] = {}
    stats_out: Dict[str, Any] = {}
    sources_out: Dict[str, Any] = {
        "baas_ocr_test_images": posix_path(ocr_test_images_dir),
        "resources_lock": posix_path(args.baas_cpp_root / "resources.lock.json"),
    }

    # 1. yolo-best
    models_payload["yolo-best"] = build_yolo_dataset(args.autofight_root, stats_out, sources_out)

    # 2. ocr-det-v4 (Chinese scene text + BAAS CN)
    models_payload["ocr-det-v4"], rects_rg_paths = build_ocr_det_v4_dataset(
        output_root=output_root,
        parquet_cache_dir=parquet_cache_dir,
        baas_py_root=args.baas_py_root,
        ocr_test_images_dir=ocr_test_images_dir,
        ocr_models_dir=ocr_models_dir,
        helper=helper,
        seed=args.seed,
        stats_out=stats_out,
        sources_out=sources_out,
    )

    # 3. ocr-det-v3 (Multilingual MLT2019 + BAAS JP/Global)
    models_payload["ocr-det-v3"], mlt_by_script = build_ocr_det_v3_dataset(
        output_root=output_root,
        parquet_cache_dir=parquet_cache_dir,
        baas_py_root=args.baas_py_root,
        ocr_test_images_dir=ocr_test_images_dir,
        ocr_models_dir=ocr_models_dir,
        helper=helper,
        seed=args.seed,
        stats_out=stats_out,
        sources_out=sources_out,
    )

    # 4. All 5 ocr-rec-* models (+ collect disjoint leftover crops for ocr-cls)
    rec_models, cls_public_pool, cls_baas_pool = build_ocr_rec_datasets(
        output_root=output_root,
        parquet_cache_dir=parquet_cache_dir,
        baas_py_root=args.baas_py_root,
        autofight_root=args.autofight_root,
        ocr_test_images_dir=ocr_test_images_dir,
        ocr_models_dir=ocr_models_dir,
        static_cfg=static_cfg,
        rects_rg_paths=rects_rg_paths,
        mlt_by_script=mlt_by_script,
        helper=helper,
        seed=args.seed,
        stats_out=stats_out,
        sources_out=sources_out,
    )

    # 5. ocr-cls (upright vs 180-deg rotated real crops)
    models_payload["ocr-cls"] = build_ocr_cls_dataset(
        output_root=output_root,
        cls_public_pool=cls_public_pool,
        cls_baas_pool=cls_baas_pool,
        baas_py_root=args.baas_py_root,
        helper=helper,
        seed=args.seed,
        stats_out=stats_out,
        sources_out=sources_out,
    )

    for rec_id in (
        "ocr-rec-zh-cn",
        "ocr-rec-zh-tw",
        "ocr-rec-en-us",
        "ocr-rec-ja-jp",
        "ocr-rec-ko-kr",
    ):
        models_payload[rec_id] = rec_models[rec_id]

    ordered_models = {mid: models_payload[mid] for mid in MODEL_IDS}
    manifest: Dict[str, Any] = {
        "version": 1,
        "root": posix_path(output_root),
        "created_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "seed": args.seed,
        "sources": sources_out,
        "stats": stats_out,
        "models": ordered_models,
    }
    manifest["manifest_sha256"] = compute_manifest_sha256(manifest)

    manifest_path.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    log(f"Wrote {manifest_path} (sha256={manifest['manifest_sha256']})")

    # Run full end-to-end verification before returning
    verification = verify_manifest(manifest_path, ocr_models_dir)
    manifest["verification"] = verification
    manifest_path.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    log(
        f"All 9 models materialized and verified in {time.time() - t_start:.1f}s!\n"
        + json.dumps(verification, indent=2, ensure_ascii=False)
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
