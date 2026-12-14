#!/usr/bin/env python3
"""Host companion bridge for HachimoDock on ESP-Mosaico (service 0x4844).

Reuses the Mosaico CLI Gateway (`python mosaico.py iris rpc`) so the USB link is
safely shared with logs and screenshots without opening raw serial ports.
"""

from __future__ import annotations

import argparse
import base64
import ctypes
import json
import os
import platform
import re
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any


def trim_utf8_bytes(text: str, max_bytes: int = 88) -> str:
    raw = " ".join(str(text or "").split())
    enc = raw.encode("utf-8")
    if len(enc) <= max_bytes:
        return raw
    cut = max(0, max_bytes - 3)
    while cut > 0 and (enc[cut] & 0xC0) == 0x80:
        cut -= 1
    return enc[:cut].decode("utf-8", errors="ignore") + "..."


def read_tail_jsonl(path: Path, max_bytes: int = 16384) -> list[dict[str, Any]]:
    try:
        size = path.stat().st_size
        offset = max(0, size - max_bytes)
        with path.open("rb") as fh:
            if offset > 0:
                fh.seek(offset)
            chunk = fh.read().decode("utf-8", errors="ignore")
    except Exception:
        return []

    lines = chunk.splitlines()
    if offset > 0 and lines:
        lines = lines[1:]
    records: list[dict[str, Any]] = []
    for line in lines:
        s = line.strip()
        if not s:
            continue
        try:
            obj = json.loads(s)
            if isinstance(obj, dict):
                records.append(obj)
        except Exception:
            continue
    return records


def parse_agy_state(records: list[dict[str, Any]], file_age_s: float) -> tuple[str, str]:
    if not records or file_age_s >= 20.0:
        return ("idle", "AGY 准备就绪，在桌旁陪你。")
    last = records[-1]
    rtype = str(last.get("type") or "")
    status = str(last.get("status") or "")
    if status == "ERROR":
        return ("error", "AGY 执行出现异常")
    if rtype == "USER_INPUT":
        return ("thinking", "AGY 正在思考你的请求…")
    if rtype == "PLANNER_RESPONSE":
        tc = last.get("tool_calls") or last.get("toolCalls")
        if isinstance(tc, list) and tc and isinstance(tc[-1], dict) and tc[-1].get("name"):
            return ("working", f"AGY 正在执行: {str(tc[-1]['name'])[:24]}")
        if last.get("content"):
            if file_age_s >= 15.0:
                return ("idle", "AGY 已完成任务，待命中。")
            return ("done", "AGY 本轮任务已完成！")
        if last.get("thinking"):
            return ("thinking", "AGY 正在深入思考…")
    if rtype == "GENERIC":
        return ("thinking", "AGY 正在分析执行结果…")
    return ("working", "AGY 正在处理任务…")


def parse_workbuddy_state(records: list[dict[str, Any]], file_age_s: float) -> tuple[str, str]:
    ignored = {"context-usage", "file-history-snapshot"}
    effective = [r for r in records if str(r.get("type") or "") not in ignored]
    if not effective or file_age_s >= 20.0:
        return ("idle", "WorkBuddy 待命中，等待工作指令。")
    last = effective[-1]
    rtype = str(last.get("type") or "")
    role = str(last.get("role") or "")
    status = str(last.get("status") or "").lower()
    if rtype == "message" and role == "user":
        return ("thinking", "WorkBuddy 正在思考回复…")
    if rtype == "function_call":
        tname = str(last.get("name") or "tool")[:24]
        return ("working", f"WorkBuddy 正在调用: {tname}")
    if rtype == "function_call_result":
        tname = str(last.get("name") or "tool")[:24]
        if "err" in status or "fail" in status:
            return ("error", f"WorkBuddy 工具异常: {tname}")
        return ("working", f"WorkBuddy 正在处理: {tname}")
    if rtype == "acp-terminal-state" or (rtype == "message" and role == "assistant" and status == "completed"):
        if file_age_s >= 15.0:
            return ("idle", "WorkBuddy 已完成任务，待命中。")
        return ("done", "WorkBuddy 本轮任务已完成！")
    return ("working", "WorkBuddy 正在执行任务…")

SERVICE_ID = "0x4844"
METHOD_SET_AGENT = "1"
METHOD_SET_PC_STATS = "2"
METHOD_APPROVAL_REQ = "3"
METHOD_POLL_STATE = "4"
METHOD_CONTROL = "5"

WB_CREDITS_CFG = Path.home() / ".workbuddy_credits.json"
DEFAULT_DAYTALK_DIR = Path("/Users/yuan/Desktop/飞牛同步/yuan/daytalk")
DEFAULT_WHISPER_MODEL = Path("/Users/yuan/yuan/esp/.cache/whisper/ggml-large-v3-turbo-q5_0.bin")
DEFAULT_SPEAKER_MODEL = Path(
    "/Users/yuan/yuan/esp/.cache/whisper/3dspeaker_speech_campplus_sv_zh-cn_16k-common.onnx"
)
SPEAKERS_DB_PATH = Path.home() / ".hachimo_speakers.json"
DEFAULT_WHISPER_BIN = shutil.which("whisper-cli") or "/opt/homebrew/bin/whisper-cli"
M1DDC_BIN = "/opt/homebrew/bin/m1ddc" if Path("/opt/homebrew/bin/m1ddc").exists() else (shutil.which("m1ddc") or "")
PC_BRIGHTNESS_CFG_PATH = Path.home() / ".hachimo_pc_brightness.json"
DEFAULT_PC_BRIGHTNESS_CFG: dict[str, Any] = {
    "enabled": True,
    "min_pct": 5,
    "max_pct": 95,
    "poll_interval_s": 1.5,
    "ema_alpha": 0.20,
    "deadband_pct": 8,
    "ramp_step_pct": 3,
    "ramp_interval_s": 0.08,
    "follow_device_switch": True,
    "display_calibration": {
        "PM1402": {
            "ddc_offset": 16.0,
            "ddc_scale": 2.39,
            "ddc_min": 0,
            "ddc_max": 35,
            "gamma_below_offset": True,
            "gamma_min_scale": 0.55,
        }
    },
}


class MacDisplayBrightnessController:
    """Control external macOS displays via DDC/CI (m1ddc) with CoreGraphics Gamma fallback."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._displays: list[dict[str, Any]] = []
        self._gamma_used = False
        self._cg = None
        self._cf = None
        if platform.system() == "Darwin":
            try:
                cg = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
                cf = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
                cg.CGGetActiveDisplayList.argtypes = [
                    ctypes.c_uint32,
                    ctypes.POINTER(ctypes.c_uint32),
                    ctypes.POINTER(ctypes.c_uint32),
                ]
                cg.CGGetActiveDisplayList.restype = ctypes.c_int32
                cg.CGSetDisplayTransferByFormula.argtypes = [
                    ctypes.c_uint32,
                    ctypes.c_float, ctypes.c_float, ctypes.c_float,
                    ctypes.c_float, ctypes.c_float, ctypes.c_float,
                    ctypes.c_float, ctypes.c_float, ctypes.c_float,
                ]
                cg.CGSetDisplayTransferByFormula.restype = ctypes.c_int32
                cg.CGDisplayRestoreColorSyncSettings.argtypes = []
                cg.CGDisplayRestoreColorSyncSettings.restype = None
                self._cg = cg
                self._cf = cf
            except Exception as exc:
                print(f"[pc-bright] CoreGraphics init error: {exc}", file=sys.stderr)
        self.discover_displays()

    def _cg_active_ids(self) -> list[int]:
        if not self._cg:
            return []
        ids = (ctypes.c_uint32 * 16)()
        cnt = ctypes.c_uint32(0)
        if self._cg.CGGetActiveDisplayList(16, ids, ctypes.byref(cnt)) != 0:
            return []
        return [int(ids[i]) for i in range(cnt.value)]

    def discover_displays(self) -> list[dict[str, Any]]:
        active_ids = set(self._cg_active_ids())
        ddc_entries: list[dict[str, Any]] = []
        matched_cg: set[int] = set()
        if M1DDC_BIN:
            try:
                proc = subprocess.run(
                    [M1DDC_BIN, "display", "list", "detailed"],
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                cur: dict[str, Any] | None = None
                parsed: list[dict[str, Any]] = []
                for line in proc.stdout.splitlines():
                    m = re.match(r"^\s*\[(\d+)\]\s+(.+?)\s+\(([0-9A-Fa-f-]+)\)\s*$", line)
                    if m:
                        if cur is not None:
                            parsed.append(cur)
                        cur = {
                            "ddc_id": m.group(1),
                            "name": m.group(2).strip(),
                            "uuid": m.group(3).upper(),
                            "cg_id": None,
                        }
                        continue
                    if cur is not None:
                        dm = re.match(r"^\s*-\s*Display ID:\s*(\d+)\s*$", line)
                        if dm:
                            cur["cg_id"] = int(dm.group(1))
                if cur is not None:
                    parsed.append(cur)

                for item in parsed:
                    ddc_idx = item["ddc_id"]
                    cg_id = item["cg_id"]
                    if cg_id is not None:
                        matched_cg.add(cg_id)
                    probe = subprocess.run(
                        [M1DDC_BIN, "display", ddc_idx, "get", "luminance"],
                        capture_output=True,
                        text=True,
                        timeout=3,
                    )
                    ddc_ok = False
                    cur_lum = None
                    if probe.returncode == 0:
                        val_s = probe.stdout.strip()
                        if val_s.isdigit():
                            ddc_ok = True
                            cur_lum = int(val_s)
                    ddc_entries.append(
                        {
                            "ddc_id": ddc_idx,
                            "cg_id": cg_id,
                            "uuid": item["uuid"],
                            "name": item["name"],
                            "mode": "ddc" if ddc_ok else "ddc-writeonly",
                            "initial_luminance": cur_lum,
                            "applied_pct": None,
                            "ok": True,
                            "err": "",
                        }
                    )
            except Exception as exc:
                print(f"[pc-bright] m1ddc list error: {exc}", file=sys.stderr)

        for cg_id in sorted(active_ids):
            if cg_id in matched_cg:
                continue
            ddc_entries.append(
                {
                    "ddc_id": None,
                    "cg_id": cg_id,
                    "uuid": "",
                    "name": f"Display-{cg_id}",
                    "mode": "gamma",
                    "initial_luminance": None,
                    "applied_pct": None,
                    "ok": True,
                    "err": "",
                }
            )

        with self._lock:
            self._displays = ddc_entries
        if self._cg and all(d.get("mode") != "gamma" for d in ddc_entries):
            try:
                self._cg.CGDisplayRestoreColorSyncSettings()
            except Exception:
                pass
        return self.get_displays()

    def get_displays(self) -> list[dict[str, Any]]:
        with self._lock:
            return [dict(d) for d in self._displays]

    def set_brightness(
        self, pct: int, calibration: dict[str, Any] | None = None
    ) -> list[dict[str, Any]]:
        target = max(1, min(100, int(pct)))
        with self._lock:
            displays = [dict(d) for d in self._displays]
        results: list[dict[str, Any]] = []
        used_gamma = False
        for d in displays:
            mode = d.get("mode")
            ok = False
            err = ""
            ddc_val: int | None = None
            gamma_scale: float | None = d.get("applied_gamma")
            if mode in ("ddc", "ddc-writeonly") and M1DDC_BIN and d.get("ddc_id"):
                cal = (calibration or {}).get(str(d.get("name") or ""))
                if isinstance(cal, dict):
                    off = float(cal.get("ddc_offset", 0.0))
                    scale = float(cal.get("ddc_scale", 1.0)) or 1.0
                    d_min = int(cal.get("ddc_min", 0))
                    d_max = int(cal.get("ddc_max", 100))
                    ddc_val = max(d_min, min(d_max, int(round((target - off) / scale))))
                else:
                    ddc_val = target
                if d.get("ok") and d.get("applied_ddc") == ddc_val:
                    ok = True
                else:
                    try:
                        proc = subprocess.run(
                            [M1DDC_BIN, "display", str(d["ddc_id"]), "set", "luminance", str(ddc_val)],
                            capture_output=True,
                            text=True,
                            timeout=3,
                        )
                        ok = (proc.returncode == 0)
                        if not ok:
                            err = proc.stderr.strip() or proc.stdout.strip() or f"rc={proc.returncode}"
                    except Exception as exc:
                        err = str(exc)

                if (
                    ok
                    and isinstance(cal, dict)
                    and cal.get("gamma_below_offset")
                    and self._cg
                    and d.get("cg_id") is not None
                ):
                    off = float(cal.get("ddc_offset", 16.0))
                    if target < off:
                        g_min = max(0.30, min(0.95, float(cal.get("gamma_min_scale", 0.55))))
                        ratio = max(0.0, min(1.0, (target - 1.0) / max(1.0, off - 1.0)))
                        next_gamma = round(g_min + (1.0 - g_min) * ratio, 3)
                    else:
                        next_gamma = 1.0
                    if d.get("applied_gamma") != next_gamma:
                        rc = self._cg.CGSetDisplayTransferByFormula(
                            int(d["cg_id"]),
                            0.0, float(next_gamma), 1.0,
                            0.0, float(next_gamma), 1.0,
                            0.0, float(next_gamma), 1.0,
                        )
                        if rc == 0:
                            gamma_scale = next_gamma
                            if next_gamma < 1.0:
                                used_gamma = True
                        else:
                            err = f"cg_rc={rc}"
            elif mode == "gamma" and self._cg and d.get("cg_id") is not None:
                scale = float(0.35 + 0.65 * (target / 100.0))
                rc = self._cg.CGSetDisplayTransferByFormula(
                    int(d["cg_id"]),
                    0.0, scale, 1.0,
                    0.0, scale, 1.0,
                    0.0, scale, 1.0,
                )
                ok = (rc == 0)
                if ok:
                    used_gamma = True
                else:
                    err = f"cg_rc={rc}"
            else:
                err = "unsupported"
            d["applied_pct"] = target if ok else d.get("applied_pct")
            d["applied_ddc"] = ddc_val if ok else d.get("applied_ddc")
            d["applied_gamma"] = gamma_scale
            d["ok"] = ok
            d["err"] = err
            results.append(d)

        with self._lock:
            self._displays = [dict(r) for r in results]
            if used_gamma:
                self._gamma_used = True
        return results

    def ramp_to_brightness(
        self,
        start_pct: int | None,
        target_pct: int,
        calibration: dict[str, Any] | None = None,
        step_pct: int = 3,
        interval_s: float = 0.08,
        stop_ev: threading.Event | None = None,
    ) -> list[dict[str, Any]]:
        target = max(1, min(100, int(target_pct)))
        if start_pct is None or step_pct <= 0:
            return self.set_brightness(target, calibration)
        cur = max(1, min(100, int(start_pct)))
        step = max(1, int(step_pct))
        last_res: list[dict[str, Any]] = []
        while cur != target:
            if stop_ev is not None and stop_ev.is_set():
                break
            if cur < target:
                cur = min(target, cur + step)
            else:
                cur = max(target, cur - step)
            last_res = self.set_brightness(cur, calibration)
            if cur != target and interval_s > 0:
                if stop_ev is not None:
                    stop_ev.wait(interval_s)
                else:
                    time.sleep(interval_s)
        return last_res

    def restore_gamma(self) -> None:
        with self._lock:
            was_used = self._gamma_used
            self._gamma_used = False
        if was_used and self._cg:
            try:
                self._cg.CGDisplayRestoreColorSyncSettings()
            except Exception:
                pass


def load_pc_brightness_cfg() -> dict[str, Any]:
    cfg = dict(DEFAULT_PC_BRIGHTNESS_CFG)
    try:
        if PC_BRIGHTNESS_CFG_PATH.exists():
            raw = json.loads(PC_BRIGHTNESS_CFG_PATH.read_text(encoding="utf-8"))
            if isinstance(raw, dict):
                for k in cfg:
                    if k in raw:
                        cfg[k] = raw[k]
    except Exception:
        pass
    cfg["enabled"] = bool(cfg["enabled"])
    cfg["min_pct"] = max(1, min(90, int(cfg["min_pct"])))
    cfg["max_pct"] = max(cfg["min_pct"] + 5, min(100, int(cfg["max_pct"])))
    cfg["poll_interval_s"] = max(0.8, min(30.0, float(cfg["poll_interval_s"])))
    cfg["ema_alpha"] = max(0.05, min(1.0, float(cfg["ema_alpha"])))
    cfg["deadband_pct"] = max(1, min(25, int(cfg["deadband_pct"])))
    cfg["ramp_step_pct"] = max(1, min(20, int(cfg["ramp_step_pct"])))
    cfg["ramp_interval_s"] = max(0.02, min(0.5, float(cfg["ramp_interval_s"])))
    cfg["follow_device_switch"] = bool(cfg["follow_device_switch"])
    if not isinstance(cfg.get("display_calibration"), dict):
        cfg["display_calibration"] = dict(DEFAULT_PC_BRIGHTNESS_CFG["display_calibration"])
    return cfg


def save_pc_brightness_cfg(cfg: dict[str, Any]) -> None:
    try:
        PC_BRIGHTNESS_CFG_PATH.write_text(
            json.dumps(cfg, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
        )
    except Exception as exc:
        print(f"[pc-bright] save cfg failed: {exc}", file=sys.stderr)

IMA_INDEX_TABLE = (-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8)
IMA_STEP_TABLE = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
)

SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_DIR = SCRIPT_DIR.parent
WORKSPACE_ROOT = PROJECT_DIR.parent.parent


def call_rpc_raw(
    method_id: str,
    payload: dict[str, Any] | None = None,
    device_id: str | None = None,
    deadline_ms: int = 4000,
) -> bytes:
    raw_payload = json.dumps(payload or {}, ensure_ascii=False, separators=(",", ":"))
    cmd = [
        sys.executable,
        str(WORKSPACE_ROOT / "mosaico.py"),
        "iris",
        "rpc",
        "--project",
        str(PROJECT_DIR),
        "--deadline-ms",
        str(deadline_ms),
        "--payload",
        raw_payload,
        "--json",
    ]
    if device_id:
        cmd.extend(["--device-id", device_id])
    cmd.extend([SERVICE_ID, method_id])

    proc = subprocess.run(
        cmd,
        cwd=str(WORKSPACE_ROOT),
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"mosaico rpc failed ({proc.returncode}): {proc.stderr.strip() or proc.stdout.strip()}"
        )
    outer = json.loads(proc.stdout)
    resp = outer.get("response", {})
    b64 = resp.get("payload_base64") or ""
    if not b64:
        return b""
    return base64.b64decode(b64)


def call_rpc(
    method_id: str,
    payload: dict[str, Any] | None = None,
    device_id: str | None = None,
    deadline_ms: int = 4000,
) -> dict[str, Any]:
    raw = call_rpc_raw(method_id, payload, device_id=device_id, deadline_ms=deadline_ms)
    if not raw:
        return {"ok": False}
    return json.loads(raw.decode("utf-8", errors="replace"))


def decode_ima_adpcm(data: bytes) -> bytes:
    """Decode 16kHz mono IMA-ADPCM (low nibble first, high nibble second) into 16-bit LE PCM."""
    predictor = 0
    step_index = 0
    samples = bytearray()
    for byte in data:
        for nibble in (byte & 0x0F, (byte >> 4) & 0x0F):
            step = IMA_STEP_TABLE[step_index]
            delta = step >> 3
            if nibble & 4:
                delta += step
            if nibble & 2:
                delta += step >> 1
            if nibble & 1:
                delta += step >> 2
            if nibble & 8:
                predictor -= delta
            else:
                predictor += delta
            if predictor > 32767:
                predictor = 32767
            elif predictor < -32768:
                predictor = -32768
            step_index += IMA_INDEX_TABLE[nibble]
            if step_index < 0:
                step_index = 0
            elif step_index > 88:
                step_index = 88
            samples.extend(struct.pack("<h", predictor))
    return bytes(samples)


_HALLUCINATION_RE = re.compile(
    r"^(?:[\[(（【].*?[\])）】]|谢谢观看.*|感谢观看.*|字幕由.*|请不吝点赞.*|"
    r".*(?:普通话的日常对话|以下是普通话的句子|使用简体中文|并加标点符号).*)$"
)


def clean_asr_text(raw: str) -> str:
    lines = [ln.strip() for ln in raw.splitlines() if ln.strip()]
    text = " ".join(lines).strip()
    if not text or _HALLUCINATION_RE.match(text):
        return ""
    if not any(ch.isalnum() or "\u4e00" <= ch <= "\u9fff" for ch in text):
        return ""
    return text


def transcribe_pcm_wav(pcm_bytes: bytes, model_path: Path, whisper_bin: str) -> str:
    if not pcm_bytes or not model_path.exists() or not Path(whisper_bin).exists():
        return ""
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
        wav_path = Path(tf.name)
    try:
        with wave.open(str(wav_path), "wb") as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(16000)
            wf.writeframes(pcm_bytes)
        proc = subprocess.run(
            [
                whisper_bin,
                "-m",
                str(model_path),
                "-f",
                str(wav_path),
                "-l",
                "zh",
                "--prompt",
                "以下是普通话的句子。",
                "--no-speech-thold",
                "0.6",
                "--no-timestamps",
                "-nt",
                "-np",
            ],
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"whisper-cli failed ({proc.returncode}): {proc.stderr.strip()}")
        return clean_asr_text(proc.stdout)
    finally:
        try:
            wav_path.unlink(missing_ok=True)
        except Exception:
            pass


def append_daytalk(
    daytalk_dir: Path, text: str, ts: datetime | None = None, speaker: str = ""
) -> Path:
    now = ts or datetime.now()
    daytalk_dir.mkdir(parents=True, exist_ok=True)
    out_file = daytalk_dir / f"{now:%Y-%m-%d}.md"
    prefix = f"[{speaker}] " if speaker and speaker != "未知" else ""
    line = f"[{now:%Y-%m-%d %H:%M:%S}] {prefix}{text}\n"
    with out_file.open("a", encoding="utf-8") as fh:
        fh.write(line)
    return out_file


def _l2_normalize(vec: Any) -> list[float]:
    import math

    arr = [float(x) for x in vec]
    norm = math.sqrt(sum(x * x for x in arr))
    if norm <= 1e-9:
        return arr
    return [x / norm for x in arr]


def _cosine_sim(a: list[float], b: list[float]) -> float:
    if not a or not b or len(a) != len(b):
        return -1.0
    return sum(x * y for x, y in zip(a, b))


class SpeakerRecognizer:
    """Offline 3D-Speaker voiceprint recognition & auto-clustering via sherpa-onnx."""

    ENROLL_THRESH = 0.55
    CLUSTER_THRESH = 0.52

    def __init__(self, model_path: Path, db_path: Path = SPEAKERS_DB_PATH) -> None:
        self.model_path = Path(model_path)
        self.db_path = Path(db_path)
        self._lock = threading.Lock()
        self.ready = False
        self.init_error = ""
        self._extractor: Any = None
        self._np: Any = None
        self._db: dict[str, Any] = {
            "next_cluster_id": 1,
            "enrolled": {},
            "clusters": {},
        }
        self._last_emb: list[float] | None = None
        self._last_speaker = ""
        self._last_score = 0.0
        self._load_db()
        self._init_model()

    def _init_model(self) -> None:
        if not self.model_path.exists():
            self.init_error = f"missing model: {self.model_path}"
            return
        try:
            import numpy as np
            import sherpa_onnx

            cfg = sherpa_onnx.SpeakerEmbeddingExtractorConfig(
                model=str(self.model_path),
                num_threads=2,
                debug=False,
                provider="cpu",
            )
            self._extractor = sherpa_onnx.SpeakerEmbeddingExtractor(cfg)
            self._np = np
            self.ready = True
        except Exception as exc:
            self.init_error = str(exc)
            self.ready = False

    def _load_db(self) -> None:
        if not self.db_path.exists():
            return
        try:
            obj = json.loads(self.db_path.read_text(encoding="utf-8"))
            if isinstance(obj, dict):
                self._db["next_cluster_id"] = int(obj.get("next_cluster_id", 1))
                if isinstance(obj.get("enrolled"), dict):
                    self._db["enrolled"] = obj["enrolled"]
                if isinstance(obj.get("clusters"), dict):
                    self._db["clusters"] = obj["clusters"]
        except Exception:
            pass

    def _save_db_locked(self) -> None:
        try:
            self.db_path.parent.mkdir(parents=True, exist_ok=True)
            tmp = self.db_path.with_suffix(".tmp")
            tmp.write_text(json.dumps(self._db, ensure_ascii=False), encoding="utf-8")
            tmp.replace(self.db_path)
        except Exception as exc:
            print(f"[speaker] save db failed: {exc}", file=sys.stderr)

    def extract_embedding(self, pcm_bytes: bytes) -> list[float] | None:
        if not self.ready or not pcm_bytes or len(pcm_bytes) < 16000:
            # Minimum 0.5s @ 16kHz 16-bit mono (16000 bytes)
            return None
        samples = self._np.frombuffer(pcm_bytes, dtype=self._np.int16).astype(self._np.float32) / 32768.0
        stream = self._extractor.create_stream()
        stream.accept_waveform(16000, samples)
        stream.input_finished()
        if not self._extractor.is_ready(stream):
            return None
        emb = self._extractor.compute(stream)
        return _l2_normalize(emb)

    @staticmethod
    def _best_match(emb: list[float], group: dict[str, Any]) -> tuple[str, float]:
        best_name = ""
        best_score = -1.0
        for name, entry in group.items():
            if not isinstance(entry, dict):
                continue
            cands = []
            if isinstance(entry.get("centroid"), list):
                cands.append(entry["centroid"])
            for s in entry.get("samples", []):
                if isinstance(s, list):
                    cands.append(s)
            for c in cands:
                sc = _cosine_sim(emb, c)
                if sc > best_score:
                    best_score = sc
                    best_name = name
        return best_name, best_score

    @staticmethod
    def _update_centroid(old: list[float], new: list[float], alpha: float = 0.15) -> list[float]:
        blended = [(1.0 - alpha) * o + alpha * n for o, n in zip(old, new)]
        return _l2_normalize(blended)

    def identify(self, pcm_bytes: bytes) -> tuple[str, float, list[float] | None]:
        if not self.ready:
            return ("", 0.0, None)
        emb = self.extract_embedding(pcm_bytes)
        if emb is None:
            return ("", 0.0, None)

        dur_s = len(pcm_bytes) / 32000.0
        with self._lock:
            e_name, e_score = self._best_match(emb, self._db["enrolled"])
            if e_name and e_score >= self.ENROLL_THRESH:
                entry = self._db["enrolled"][e_name]
                entry["count"] = int(entry.get("count", 0)) + 1
                entry["centroid"] = self._update_centroid(entry["centroid"], emb, 0.10)
                self._save_db_locked()
                self._last_emb = emb
                self._last_speaker = e_name
                self._last_score = round(e_score, 3)
                return (e_name, round(e_score, 3), emb)

            c_name, c_score = self._best_match(emb, self._db["clusters"])
            if c_name and c_score >= self.CLUSTER_THRESH:
                entry = self._db["clusters"][c_name]
                entry["count"] = int(entry.get("count", 0)) + 1
                entry["centroid"] = self._update_centroid(entry["centroid"], emb, 0.15)
                self._save_db_locked()
                self._last_emb = emb
                self._last_speaker = c_name
                self._last_score = round(c_score, 3)
                return (c_name, round(c_score, 3), emb)

            best_seen = round(max(e_score, c_score, 0.0), 3)
            if dur_s < 1.0:
                self._last_emb = emb
                self._last_speaker = "未知"
                self._last_score = best_seen
                return ("未知", best_seen, emb)

            cid = int(self._db.get("next_cluster_id", 1))
            self._db["next_cluster_id"] = cid + 1
            new_name = f"说话人{cid}"
            self._db["clusters"][new_name] = {
                "centroid": emb,
                "count": 1,
                "created_ts": round(time.time(), 1),
            }
            self._save_db_locked()
            self._last_emb = emb
            self._last_speaker = new_name
            self._last_score = 1.0
            return (new_name, 1.0, emb)

    @staticmethod
    def _replace_speaker_in_today_file(daytalk_dir: Path | None, src: str, dst: str) -> int:
        if not daytalk_dir or not src or not dst or src == dst:
            return 0
        fp = daytalk_dir / f"{datetime.now():%Y-%m-%d}.md"
        if not fp.exists():
            return 0
        try:
            old_text = fp.read_text(encoding="utf-8")
            old_tag = f"] [{src}] "
            new_tag = f"] [{dst}] "
            cnt = old_text.count(old_tag)
            if cnt > 0:
                fp.write_text(old_text.replace(old_tag, new_tag), encoding="utf-8")
            return cnt
        except Exception:
            return 0

    def rename_speaker(self, src: str, dst: str, daytalk_dir: Path | None = None) -> dict[str, Any]:
        src = src.strip()
        dst = dst.strip()
        if not src or not dst:
            raise ValueError("src and dst must be non-empty")
        with self._lock:
            entry = None
            if src in self._db["clusters"]:
                entry = self._db["clusters"].pop(src)
            elif src in self._db["enrolled"]:
                entry = self._db["enrolled"].pop(src)
            if entry is None:
                raise KeyError(f"speaker not found: {src}")

            if dst in self._db["enrolled"]:
                target = self._db["enrolled"][dst]
                target["centroid"] = self._update_centroid(target["centroid"], entry["centroid"], 0.35)
                samples = target.setdefault("samples", [])
                if len(samples) < 8:
                    samples.append(entry["centroid"])
                target["count"] = int(target.get("count", 0)) + int(entry.get("count", 1))
            else:
                self._db["enrolled"][dst] = {
                    "centroid": entry["centroid"],
                    "samples": [entry["centroid"]],
                    "count": int(entry.get("count", 1)),
                    "created_ts": entry.get("created_ts", round(time.time(), 1)),
                }
            self._save_db_locked()
            if self._last_speaker == src:
                self._last_speaker = dst

        replaced = self._replace_speaker_in_today_file(daytalk_dir, src, dst)
        return {"ok": True, "from": src, "to": dst, "replaced_lines": replaced}

    def enroll_last(self, name: str, daytalk_dir: Path | None = None) -> dict[str, Any]:
        name = name.strip()
        if not name:
            raise ValueError("name must be non-empty")
        with self._lock:
            if not self._last_emb:
                raise ValueError("no recent utterance embedding available")
            emb = self._last_emb
            prev = self._last_speaker
            if name in self._db["enrolled"]:
                target = self._db["enrolled"][name]
                target["centroid"] = self._update_centroid(target["centroid"], emb, 0.30)
                samples = target.setdefault("samples", [])
                if len(samples) < 8:
                    samples.append(emb)
                target["count"] = int(target.get("count", 0)) + 1
            else:
                self._db["enrolled"][name] = {
                    "centroid": emb,
                    "samples": [emb],
                    "count": 1,
                    "created_ts": round(time.time(), 1),
                }
            if prev and prev in self._db["clusters"] and prev != name:
                self._db["clusters"].pop(prev, None)
            self._save_db_locked()
            self._last_speaker = name

        replaced = self._replace_speaker_in_today_file(daytalk_dir, prev, name) if prev else 0
        return {"ok": True, "name": name, "replaced_from": prev, "replaced_lines": replaced}

    def enroll_wav(self, name: str, wav_path: Path) -> dict[str, Any]:
        name = name.strip()
        if not name:
            raise ValueError("name must be non-empty")
        with wave.open(str(wav_path), "rb") as wf:
            if wf.getnchannels() != 1 or wf.getsampwidth() != 2 or wf.getframerate() != 16000:
                raise ValueError("wav must be 16kHz 16-bit mono")
            pcm = wf.readframes(wf.getnframes())
        emb = self.extract_embedding(pcm)
        if emb is None:
            raise ValueError("audio too short for voiceprint")
        with self._lock:
            if name in self._db["enrolled"]:
                target = self._db["enrolled"][name]
                target["centroid"] = self._update_centroid(target["centroid"], emb, 0.35)
                samples = target.setdefault("samples", [])
                if len(samples) < 8:
                    samples.append(emb)
                target["count"] = int(target.get("count", 0)) + 1
            else:
                self._db["enrolled"][name] = {
                    "centroid": emb,
                    "samples": [emb],
                    "count": 1,
                    "created_ts": round(time.time(), 1),
                }
            self._save_db_locked()
        return {"ok": True, "name": name}

    def delete_speaker(self, name: str) -> bool:
        with self._lock:
            removed = False
            if name in self._db["enrolled"]:
                self._db["enrolled"].pop(name, None)
                removed = True
            if name in self._db["clusters"]:
                self._db["clusters"].pop(name, None)
                removed = True
            if removed:
                self._save_db_locked()
            return removed

    def list_speakers(self) -> dict[str, Any]:
        with self._lock:
            enrolled = {
                k: {"count": int(v.get("count", 0)), "samples": len(v.get("samples", []))}
                for k, v in self._db["enrolled"].items()
                if isinstance(v, dict)
            }
            clusters = {
                k: {"count": int(v.get("count", 0))}
                for k, v in self._db["clusters"].items()
                if isinstance(v, dict)
            }
            return {
                "ready": self.ready,
                "model": str(self.model_path),
                "init_error": self.init_error,
                "enrolled": enrolled,
                "clusters": clusters,
                "last_speaker": self._last_speaker,
                "last_score": self._last_score,
                "has_last_embedding": self._last_emb is not None,
            }


def read_macos_stats() -> dict[str, Any]:
    cpu_pct = 0
    mem_pct = 0
    bat_pct = 100
    charging = False

    top_out = subprocess.run(
        ["top", "-l", "2", "-n", "0", "-s", "1"], capture_output=True, text=True, check=False
    ).stdout
    cpu_matches = re.findall(r"CPU usage:\s*([\d.]+)%\s*user,\s*([\d.]+)%\s*sys", top_out)
    if cpu_matches:
        u_str, s_str = cpu_matches[-1]
        cpu_pct = min(100, max(0, int(round(float(u_str) + float(s_str)))))

    try:
        total_bytes = int(
            subprocess.run(["sysctl", "-n", "hw.memsize"], capture_output=True, text=True, check=True).stdout.strip()
        )
        vm_out = subprocess.run(["vm_stat"], capture_output=True, text=True, check=True).stdout
        m_ps = re.search(r"page size of (\d+) bytes", vm_out)
        page_sz = int(m_ps.group(1)) if m_ps else 16384

        def vm_pages(label: str) -> int:
            m = re.search(rf"{re.escape(label)}:\s+(\d+)\.", vm_out)
            return int(m.group(1)) if m else 0

        used_bytes = (
            vm_pages("Pages active") + vm_pages("Pages wired down") + vm_pages("Pages occupied by compressor")
        ) * page_sz
        if total_bytes > 0:
            mem_pct = min(100, max(0, int(round(100.0 * used_bytes / total_bytes))))
    except Exception:
        pass

    pm_out = subprocess.run(
        ["pmset", "-g", "batt"], capture_output=True, text=True, check=False
    ).stdout
    m_bat = re.search(r"(\d+)%", pm_out)
    if m_bat:
        bat_pct = min(100, max(0, int(m_bat.group(1))))
        charging = "AC Power" in pm_out

    return {"cpu": cpu_pct, "mem": mem_pct, "bat": bat_pct, "chg": charging}


def read_host_stats() -> dict[str, Any]:
    stats = {"cpu": 20, "mem": 50, "bat": 100, "chg": True}
    if platform.system() == "Darwin":
        try:
            stats = read_macos_stats()
        except Exception:
            pass
    elif Path("/proc/stat").exists():
        try:
            load1 = os.getloadavg()[0]
            cpus = os.cpu_count() or 1
            stats["cpu"] = min(100, max(0, int(round(100.0 * load1 / cpus))))
        except Exception:
            pass

    stats["clock"] = time.strftime("%H:%M")
    stats["host"] = socket.gethostname().split(".")[0][:30]
    return stats


def cmd_agent(args: argparse.Namespace) -> None:
    payload = {
        "slot": args.slot,
        "name": args.name,
        "state": args.state,
        "bubble": args.bubble,
        "active": not args.inactive,
    }
    print(json.dumps(call_rpc(METHOD_SET_AGENT, payload, args.device_id), ensure_ascii=False))


def cmd_stats(args: argparse.Namespace) -> None:
    payload = read_host_stats()
    if args.cpu is not None:
        payload["cpu"] = args.cpu
    if args.mem is not None:
        payload["mem"] = args.mem
    if args.bat is not None:
        payload["bat"] = args.bat
    reply = call_rpc(METHOD_SET_PC_STATS, payload, args.device_id)
    print(json.dumps({"sent": payload, "reply": reply}, ensure_ascii=False))


def cmd_approval(args: argparse.Namespace) -> None:
    payload = {
        "id": args.id,
        "agent": args.agent,
        "tool": args.tool,
        "reason": args.reason,
        "ttl_ms": args.ttl_ms,
    }
    reply = call_rpc(METHOD_APPROVAL_REQ, payload, args.device_id)
    if not args.wait:
        print(json.dumps(reply, ensure_ascii=False))
        return
    deadline = time.monotonic() + (args.ttl_ms / 1000.0) + 2.0
    while time.monotonic() < deadline:
        snap = call_rpc(METHOD_POLL_STATE, {}, args.device_id)
        if snap.get("last_decided_id") == args.id:
            print(json.dumps(snap, ensure_ascii=False))
            return
        time.sleep(0.5)
    print(json.dumps({"ok": False, "err": "timeout"}, ensure_ascii=False))


def cmd_control(args: argparse.Namespace) -> None:
    payload: dict[str, Any] = {}
    if args.page is not None:
        payload["page"] = args.page
    if args.action:
        payload["action"] = args.action
    print(json.dumps(call_rpc(METHOD_CONTROL, payload, args.device_id), ensure_ascii=False))


def cmd_poll(args: argparse.Namespace) -> None:
    print(json.dumps(call_rpc(METHOD_POLL_STATE, {}, args.device_id), ensure_ascii=False, indent=2))


def format_credit_num(val: float) -> str:
    if abs(val - round(val)) < 0.05:
        return str(int(round(val)))
    return f"{val:.1f}"


def read_agy_quota() -> dict[str, Any]:
    agy_bin = shutil.which("agy") or str(Path.home() / ".local" / "bin" / "agy")
    if not agy_bin or not Path(agy_bin).exists():
        return {"agy_valid": False}
    try:
        proc = subprocess.run(
            [agy_bin, "usage", "--json"],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        if proc.returncode != 0 or not proc.stdout.strip():
            return {"agy_valid": False}
        data = json.loads(proc.stdout)
        groups = ((data.get("command") or {}).get("data") or {}).get("groups") or []
        if not groups:
            return {"agy_valid": False}
        chosen = None
        for grp in groups:
            if "gemini" in str(grp.get("name") or "").lower():
                chosen = grp
                break
        if chosen is None:
            chosen = groups[0]
        p5h = None
        pwk = None
        for b in chosen.get("buckets") or []:
            win = str(b.get("window") or "")
            frac = b.get("remaining_fraction")
            if frac is None:
                continue
            pct = min(100, max(0, int(round(float(frac) * 100.0))))
            if win == "5h":
                p5h = pct
            elif win == "weekly":
                pwk = pct
        if p5h is None and pwk is None:
            return {"agy_valid": False}
        return {
            "agy_valid": True,
            "agy_5h": p5h if p5h is not None else 0,
            "agy_wk": pwk if pwk is not None else 0,
        }
    except Exception:
        return {"agy_valid": False}


def _scan_workbuddy_db() -> tuple[float, float, int]:
    db_path = Path.home() / ".workbuddy" / "workbuddy.db"
    if not db_path.exists():
        return (0.0, 0.0, 0)
    now = datetime.now()
    day_start_ms = int(now.replace(hour=0, minute=0, second=0, microsecond=0).timestamp() * 1000)
    total_used = 0.0
    today_used = 0.0
    non_zero_sessions = 0
    con = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True, timeout=2.0)
    try:
        rows = con.execute(
            "SELECT updated_at, credit_json FROM session_usage WHERE credit_json IS NOT NULL"
        ).fetchall()
        for upd_at, cj in rows:
            try:
                obj = json.loads(cj)
                if not isinstance(obj, dict):
                    continue
                s = sum(float(v) for v in obj.values() if isinstance(v, (int, float)))
            except Exception:
                continue
            if s > 0:
                non_zero_sessions += 1
                total_used += s
                if isinstance(upd_at, (int, float)) and int(upd_at) >= day_start_ms:
                    today_used += s
    finally:
        con.close()
    return (total_used, today_used, non_zero_sessions)


def read_workbuddy_credits() -> dict[str, Any]:
    try:
        total_used, today_used, sessions = _scan_workbuddy_db()
    except Exception:
        return {"wb_valid": False}

    cfg: dict[str, Any] = {}
    if WB_CREDITS_CFG.exists():
        try:
            loaded = json.loads(WB_CREDITS_CFG.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                cfg = loaded
        except Exception:
            cfg = {}

    if "balance" in cfg:
        try:
            bal = float(cfg["balance"])
            base = float(cfg.get("base_used", total_used))
            remain = max(0.0, bal - max(0.0, total_used - base))
            sub = f"今日 -{today_used:.1f}" if today_used >= 0.05 else "已校准余额"
            return {
                "wb_valid": True,
                "wb_title": "剩余积分",
                "wb_val": format_credit_num(remain),
                "wb_sub": sub,
                "total_used": round(total_used, 2),
                "today_used": round(today_used, 2),
            }
        except Exception:
            pass

    sub = f"今日 +{today_used:.1f}" if today_used >= 0.05 else f"{sessions} 次会话"
    return {
        "wb_valid": True,
        "wb_title": "已用积分",
        "wb_val": format_credit_num(total_used),
        "wb_sub": sub,
        "total_used": round(total_used, 2),
        "today_used": round(today_used, 2),
    }


def save_workbuddy_balance_calibration(balance: float) -> dict[str, Any]:
    total_used, _, _ = _scan_workbuddy_db()
    payload = {
        "balance": float(balance),
        "base_used": round(total_used, 4),
        "updated_at": int(time.time()),
    }
    WB_CREDITS_CFG.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    return read_workbuddy_credits()


def build_quota_payload(prev: dict[str, Any] | None = None) -> dict[str, Any]:
    prev = prev or {}
    agy = read_agy_quota()
    wb = read_workbuddy_credits()
    agy_valid = bool(agy.get("agy_valid")) or bool(prev.get("agy_valid"))
    agy_5h = agy["agy_5h"] if agy.get("agy_valid") else prev.get("agy_5h", 0)
    agy_wk = agy["agy_wk"] if agy.get("agy_valid") else prev.get("agy_wk", 0)
    wb_valid = bool(wb.get("wb_valid")) or bool(prev.get("wb_valid"))
    wb_title = wb.get("wb_title") if wb.get("wb_valid") else prev.get("wb_title", "WorkBuddy 积分")
    wb_val = wb.get("wb_val") if wb.get("wb_valid") else prev.get("wb_val", "--")
    wb_sub = wb.get("wb_sub") if wb.get("wb_valid") else prev.get("wb_sub", "等待同步")
    return {
        "action": "set_quota",
        "agy_valid": agy_valid,
        "agy_5h": int(agy_5h),
        "agy_wk": int(agy_wk),
        "wb_valid": wb_valid,
        "wb_title": str(wb_title)[:31],
        "wb_val": str(wb_val)[:31],
        "wb_sub": str(wb_sub)[:31],
    }


def cmd_quota(args: argparse.Namespace) -> None:
    if args.wb_balance is not None:
        save_workbuddy_balance_calibration(args.wb_balance)
    payload = build_quota_payload()
    reply = call_rpc(METHOD_CONTROL, payload, args.device_id)
    print(json.dumps({"sent": payload, "reply": reply}, ensure_ascii=False))


def cmd_demo(args: argparse.Namespace) -> None:
    stats = read_host_stats()
    print("[1/5] Pushing host stats:", stats)
    print(call_rpc(METHOD_SET_PC_STATS, stats, args.device_id))

    steps = [
        (0, "AGY", "thinking", "Inspecting codebase and dependencies..."),
        (0, "AGY", "working", "Implementing HachimoDock on ESP-Mosaico..."),
        (1, "WorkBuddy", "done", "Simulator & build checks passed!"),
    ]
    for slot, name, state, bubble in steps:
        print(f"Push agent [{slot}] {name} -> {state}")
        print(
            call_rpc(
                METHOD_SET_AGENT,
                {"slot": slot, "name": name, "state": state, "bubble": bubble, "active": True},
                args.device_id,
            )
        )
        time.sleep(1.0)

    print("Demo sequence complete.")


def cmd_serve(args: argparse.Namespace) -> None:
    rpc_lock = threading.Lock()
    state_lock = threading.Lock()
    wake_ev = threading.Event()
    stop_ev = threading.Event()
    started_mono = time.monotonic()

    pending_agents: dict[int, dict[str, Any]] = {}
    pending_stats: list[dict[str, Any] | None] = [None]
    pending_quota: list[dict[str, Any] | None] = [None]
    last_quota_sent: list[dict[str, Any] | None] = [None]
    quota_state: dict[str, Any] = {
        "agy_valid": False,
        "agy_5h": 0,
        "agy_wk": 0,
        "wb_valid": False,
        "wb_title": "WorkBuddy 积分",
        "wb_val": "--",
        "wb_sub": "等待同步",
        "checked_ts": 0.0,
    }
    slot_meta: dict[int, dict[str, Any]] = {
        0: {"name": "AGY", "state": "idle", "bubble": "准备就绪，在桌旁陪你。", "ts": 0.0, "active": True},
        1: {"name": "WorkBuddy", "state": "idle", "bubble": "等待工作指令或桥接推送…", "ts": 0.0, "active": False},
        2: {"name": "AGENT 3", "state": "sleep", "bubble": "休息小憩中…", "ts": 0.0, "active": False},
    }
    last_sent: dict[int, tuple[str, str, str, bool] | None] = {0: None, 1: None, 2: None}
    watcher_info: dict[str, dict[str, Any]] = {
        "agy": {"file": "", "state": "", "checked_ts": 0.0},
        "workbuddy": {"file": "", "state": "", "checked_ts": 0.0},
    }
    health: dict[str, Any] = {
        "rpc_ok_count": 0,
        "rpc_err_count": 0,
        "last_rpc_ok_ts": 0.0,
        "last_rpc_err": "",
    }
    daytalk_dir = Path(args.daytalk_dir)
    whisper_model = Path(args.whisper_model)
    speaker_model = Path(args.speaker_model)
    whisper_bin = DEFAULT_WHISPER_BIN
    speaker_rec = SpeakerRecognizer(speaker_model)
    daytalk_recent: deque[dict[str, Any]] = deque(maxlen=20)
    daytalk_state: dict[str, Any] = {
        "model_ready": whisper_model.exists() and Path(whisper_bin).exists(),
        "whisper_bin": whisper_bin,
        "whisper_model": str(whisper_model),
        "speaker_ready": speaker_rec.ready,
        "speaker_model": str(speaker_model),
        "daytalk_dir": str(daytalk_dir),
        "mic_ready": False,
        "mic_enabled": False,
        "mic_speaking": False,
        "mic_pending": 0,
        "total_transcribed": 0,
        "last_error": "",
    }
    seq_counter = [0]
    device_offline = [False]
    pc_brightness_cfg = load_pc_brightness_cfg()
    brightness_ctrl = MacDisplayBrightnessController()
    pc_brightness_state: dict[str, Any] = {
        "light_ready": False,
        "light_lvl": None,
        "ema_lvl": None,
        "device_auto_bright": None,
        "target_pct": None,
        "last_applied_pct": None,
        "last_update_ts": 0.0,
        "last_error": "",
    }

    def send_rpc_raw_locked(method: str, payload: dict[str, Any]) -> bytes:
        try:
            with rpc_lock:
                raw = call_rpc_raw(method, payload, args.device_id)
            need_wake = False
            with state_lock:
                health["rpc_ok_count"] += 1
                health["last_rpc_ok_ts"] = time.time()
                health["last_rpc_err"] = ""
                if device_offline[0]:
                    device_offline[0] = False
                    for sk in last_sent:
                        last_sent[sk] = None
                    last_quota_sent[0] = None
                    if pending_quota[0] is None and (
                        quota_state.get("agy_valid") or quota_state.get("wb_valid")
                    ):
                        pending_quota[0] = dict(quota_state)
                        need_wake = True
            if need_wake:
                wake_ev.set()
            return raw
        except Exception as exc:
            with state_lock:
                health["rpc_err_count"] += 1
                health["last_rpc_err"] = str(exc)
                device_offline[0] = True
            raise

    def send_rpc_locked(method: str, payload: dict[str, Any]) -> dict[str, Any]:
        raw = send_rpc_raw_locked(method, payload)
        if not raw:
            return {"ok": False}
        return json.loads(raw.decode("utf-8", errors="replace"))

    def enqueue_agent(data: dict[str, Any]) -> dict[str, Any]:
        slot = int(data.get("slot", 0))
        if slot < 0 or slot > 2:
            raise ValueError("slot must be 0..2")
        name = str(data.get("name") or slot_meta[slot]["name"])[:15]
        state = str(data.get("state") or "idle").lower()
        bubble = trim_utf8_bytes(str(data.get("bubble") or ""), 88)
        active = bool(data.get("active", True))
        with state_lock:
            seq_counter[0] += 1
            item = {
                "slot": slot,
                "name": name,
                "state": state,
                "bubble": bubble,
                "active": active,
                "_seq": seq_counter[0],
                "_mono": time.monotonic(),
            }
            pending_agents[slot] = item
        wake_ev.set()
        return {"ok": True, "queued": True, "slot": slot, "state": state}

    def stats_loop() -> None:
        while not stop_ev.is_set():
            try:
                stats = read_host_stats()
                with state_lock:
                    pending_stats[0] = stats
                wake_ev.set()
            except Exception as exc:
                print(f"[stats] {exc}", file=sys.stderr)
            stop_ev.wait(args.stats_interval)

    def quota_loop() -> None:
        while not stop_ev.is_set():
            try:
                with state_lock:
                    prev_q = dict(quota_state)
                q = build_quota_payload(prev_q)
                with state_lock:
                    quota_state.update(q)
                    quota_state["checked_ts"] = round(time.time(), 3)
                    pending_quota[0] = q
                wake_ev.set()
            except Exception as exc:
                print(f"[quota] {exc}", file=sys.stderr)
            stop_ev.wait(60.0)

    def parse_adpc_packet(raw: bytes) -> tuple[int, int, int, int, int, bytes] | None:
        if len(raw) < 20 or raw[:4] != b"ADPC":
            return None
        utt_id, total_bytes, offset, chunk_len, flags = struct.unpack("<IIIHH", raw[4:20])
        payload = raw[20 : 20 + chunk_len]
        if len(payload) != chunk_len:
            return None
        return utt_id, total_bytes, offset, flags, chunk_len, payload

    def daytalk_loop() -> None:
        while not stop_ev.is_set():
            try:
                while not stop_ev.is_set():
                    raw = send_rpc_raw_locked(
                        METHOD_CONTROL, {"action": "audio_pull", "id": 0, "offset": 0}
                    )
                    pkt = parse_adpc_packet(raw)
                    if pkt is None:
                        break
                    utt_id, total_bytes, offset, flags, _, chunk = pkt
                    with state_lock:
                        daytalk_state["mic_enabled"] = bool(flags & (1 << 1))
                        daytalk_state["mic_speaking"] = bool(flags & (1 << 2))
                        daytalk_state["mic_ready"] = bool(flags & (1 << 3))
                        daytalk_state["mic_pending"] = (flags >> 8) & 0xFF
                    if utt_id == 0 or total_bytes == 0:
                        break

                    buf = bytearray(chunk)
                    cur_off = offset + len(chunk)
                    retries = 0
                    while cur_off < total_bytes and not stop_ev.is_set():
                        try:
                            raw_next = send_rpc_raw_locked(
                                METHOD_CONTROL,
                                {"action": "audio_pull", "id": utt_id, "offset": cur_off},
                            )
                            pkt_next = parse_adpc_packet(raw_next)
                            if pkt_next is None:
                                raise RuntimeError("invalid audio chunk")
                            if pkt_next[0] == 0:
                                buf.clear()
                                break
                            if pkt_next[0] != utt_id or pkt_next[2] != cur_off or not pkt_next[5]:
                                raise RuntimeError("invalid audio chunk")
                            buf.extend(pkt_next[5])
                            cur_off += len(pkt_next[5])
                            retries = 0
                        except Exception:
                            retries += 1
                            if retries >= 3:
                                raise
                            stop_ev.wait(0.2)

                    if len(buf) >= total_bytes:
                        send_rpc_locked(METHOD_CONTROL, {"action": "audio_ack", "id": utt_id})
                        pcm = decode_ima_adpcm(bytes(buf[:total_bytes]))
                        text = transcribe_pcm_wav(pcm, whisper_model, whisper_bin)
                        if text:
                            speaker, spk_score, _ = speaker_rec.identify(pcm)
                            ts = datetime.now()
                            out_fp = append_daytalk(daytalk_dir, text, ts=ts, speaker=speaker)
                            with state_lock:
                                daytalk_state["total_transcribed"] += 1
                                daytalk_state["last_error"] = ""
                                daytalk_recent.appendleft(
                                    {
                                        "time": f"{ts:%Y-%m-%d %H:%M:%S}",
                                        "speaker": speaker,
                                        "speaker_score": spk_score,
                                        "text": text,
                                        "file": str(out_fp),
                                    }
                                )
                    else:
                        break
            except Exception as exc:
                with state_lock:
                    daytalk_state["last_error"] = str(exc)
                print(f"[daytalk] {exc}", file=sys.stderr)
            stop_ev.wait(2.0)

    def transcript_watcher() -> None:
        home = Path.home()
        agy_root = home / ".gemini" / "antigravity-cli" / "brain"
        wb_root = home / ".workbuddy" / "projects"

        def newest_under(root: Path, rel_glob: str) -> Path | None:
            if not root.exists():
                return None
            best_fp: Path | None = None
            best_mt = -1.0
            for fp in root.glob(rel_glob):
                try:
                    st = fp.stat()
                    if st.st_mtime > best_mt:
                        best_mt = st.st_mtime
                        best_fp = fp
                except Exception:
                    continue
            return best_fp

        prev_fp_sig: dict[str, tuple[str, int, int, str]] = {}
        while not stop_ev.is_set():
            now_wall = time.time()
            targets = [
                ("agy", 0, "AGY", agy_root, "*/.system_generated/logs/transcript.jsonl", parse_agy_state),
                ("workbuddy", 1, "WorkBuddy", wb_root, "*/*.jsonl", parse_workbuddy_state),
            ]
            for key, slot, agent_name, root, rel_glob, parser in targets:
                try:
                    fp = newest_under(root, rel_glob)
                    if fp is None:
                        continue
                    st = fp.stat()
                    file_age_s = max(0.0, now_wall - st.st_mtime)
                    recs = read_tail_jsonl(fp)
                    new_state, new_bubble = parser(recs, file_age_s)
                    sig = (str(fp), int(st.st_mtime_ns), int(st.st_size), new_state)
                    with state_lock:
                        watcher_info[key] = {
                            "file": f"{fp.parent.name}/{fp.name}" if key == "workbuddy" else fp.parents[2].name,
                            "state": new_state,
                            "checked_ts": round(now_wall, 3),
                        }
                        already = prev_fp_sig.get(key)
                        if already == sig:
                            continue
                        prev_fp_sig[key] = sig
                        other_busy = any(
                            k != slot and (
                                pending_agents.get(k, {}).get("state") in ("thinking", "working")
                                or (k not in pending_agents and m["state"] in ("thinking", "working"))
                            )
                            for k, m in slot_meta.items()
                        )
                        active = (new_state in ("thinking", "working", "error")) or (not other_busy)
                    enqueue_agent(
                        {
                            "slot": slot,
                            "name": agent_name,
                            "state": new_state,
                            "bubble": new_bubble,
                            "active": active,
                        }
                    )
                except Exception as exc:
                    print(f"[watch:{key}] {exc}", file=sys.stderr)
            stop_ev.wait(0.6)

    def rpc_worker() -> None:
        while not stop_ev.is_set():
            wake_ev.wait(timeout=1.0)
            wake_ev.clear()
            if stop_ev.is_set():
                break

            now_m = time.monotonic()
            with state_lock:
                agent_batch = sorted(pending_agents.values(), key=lambda x: x["_seq"])
                pending_agents.clear()
                stats_item = pending_stats[0]
                pending_stats[0] = None
                quota_item = pending_quota[0]
                pending_quota[0] = None

                busy_slots = {
                    s
                    for s, m in slot_meta.items()
                    if m["state"] in ("thinking", "working") and (now_m - m["ts"]) < 180.0
                }
                for item in agent_batch:
                    if item["state"] in ("thinking", "working"):
                        busy_slots.add(item["slot"])
                    else:
                        busy_slots.discard(item["slot"])

                decay_batch: list[dict[str, Any]] = []
                queued_slots = {it["slot"] for it in agent_batch}
                for s, m in slot_meta.items():
                    if s in queued_slots or m["ts"] <= 0.0:
                        continue
                    age = now_m - m["ts"]
                    if m["state"] == "done" and age >= 15.0:
                        other_busy = bool(busy_slots - {s})
                        decay_batch.append(
                            {
                                "slot": s,
                                "name": m["name"],
                                "state": "idle",
                                "bubble": f"{m['name']} 已完成任务，待命中。",
                                "active": not other_busy,
                                "_mono": now_m,
                            }
                        )
                    elif m["state"] in ("thinking", "working") and age >= 180.0:
                        busy_slots.discard(s)
                        other_busy = bool(busy_slots)
                        decay_batch.append(
                            {
                                "slot": s,
                                "name": m["name"],
                                "state": "idle",
                                "bubble": f"{m['name']} 空闲待命中。",
                                "active": not other_busy,
                                "_mono": now_m,
                            }
                        )

            for item in agent_batch + decay_batch:
                payload = {
                    "slot": item["slot"],
                    "name": item["name"],
                    "state": item["state"],
                    "bubble": item["bubble"],
                    "active": item["active"],
                }
                dedup_sig = (item["name"], item["state"], item["bubble"], item["active"])
                with state_lock:
                    if last_sent.get(item["slot"]) == dedup_sig:
                        slot_meta[item["slot"]] = {
                            "name": item["name"],
                            "state": item["state"],
                            "bubble": item["bubble"],
                            "ts": item["_mono"] if item["state"] != "idle" else 0.0,
                            "active": item["active"],
                        }
                        continue
                try:
                    send_rpc_locked(METHOD_SET_AGENT, payload)
                    with state_lock:
                        last_sent[item["slot"]] = dedup_sig
                        slot_meta[item["slot"]] = {
                            "name": item["name"],
                            "state": item["state"],
                            "bubble": item["bubble"],
                            "ts": item["_mono"] if item["state"] != "idle" else 0.0,
                            "active": item["active"],
                        }
                except Exception as exc:
                    print(f"[agent] {exc}", file=sys.stderr)

            if stats_item is not None:
                try:
                    send_rpc_locked(METHOD_SET_PC_STATS, stats_item)
                except Exception as exc:
                    print(f"[stats] {exc}", file=sys.stderr)

            if quota_item is not None:
                try:
                    send_rpc_locked(METHOD_CONTROL, quota_item)
                    with state_lock:
                        last_quota_sent[0] = dict(quota_item)
                except Exception as exc:
                    print(f"[quota] {exc}", file=sys.stderr)

    def pc_brightness_loop() -> None:
        while not stop_ev.is_set():
            with state_lock:
                cfg = dict(pc_brightness_cfg)
            interval = float(cfg.get("poll_interval_s", 2.0))
            if cfg.get("enabled", True):
                try:
                    snap = send_rpc_locked(METHOD_POLL_STATE, {})
                    light_ready = bool(snap.get("light_ready"))
                    light_lvl = snap.get("light_lvl")
                    dev_auto = bool(snap.get("auto_bright", True))
                    with state_lock:
                        pc_brightness_state["light_ready"] = light_ready
                        pc_brightness_state["light_lvl"] = light_lvl
                        pc_brightness_state["device_auto_bright"] = dev_auto
                        pc_brightness_state["last_error"] = ""
                    if light_ready and light_lvl is not None and (
                        not cfg.get("follow_device_switch", True) or dev_auto
                    ):
                        raw_lvl = float(max(0, min(100, int(light_lvl))))
                        with state_lock:
                            prev_ema = pc_brightness_state["ema_lvl"]
                            alpha = float(cfg["ema_alpha"])
                            ema = raw_lvl if prev_ema is None else (alpha * raw_lvl + (1.0 - alpha) * float(prev_ema))
                            pc_brightness_state["ema_lvl"] = round(ema, 2)
                            norm = (max(0.0, min(75.0, ema)) / 75.0) ** 0.85
                            min_p = int(cfg["min_pct"])
                            max_p = int(cfg["max_pct"])
                            target = int(round(min_p + (max_p - min_p) * norm))
                            pc_brightness_state["target_pct"] = target
                            last_app = pc_brightness_state["last_applied_pct"]
                            deadband = int(cfg["deadband_pct"])
                        if last_app is None or abs(target - int(last_app)) >= deadband:
                            brightness_ctrl.ramp_to_brightness(
                                int(last_app) if last_app is not None else None,
                                target,
                                cfg.get("display_calibration"),
                                int(cfg.get("ramp_step_pct", 3)),
                                float(cfg.get("ramp_interval_s", 0.08)),
                                stop_ev,
                            )
                            with state_lock:
                                pc_brightness_state["last_applied_pct"] = target
                                pc_brightness_state["last_update_ts"] = time.time()
                except Exception as exc:
                    with state_lock:
                        pc_brightness_state["last_error"] = str(exc)
            stop_ev.wait(interval)

    class BridgeHandler(BaseHTTPRequestHandler):
        def _send(self, code: int, body: dict[str, Any]) -> None:
            raw = json.dumps(body, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self) -> None:
            if self.path == "/health":
                with state_lock:
                    body = {
                        "ok": True,
                        "uptime_s": round(time.monotonic() - started_mono, 1),
                        "rpc_ok_count": health["rpc_ok_count"],
                        "rpc_err_count": health["rpc_err_count"],
                        "last_rpc_ok_ts": health["last_rpc_ok_ts"],
                        "last_rpc_err": health["last_rpc_err"],
                        "slots": {
                            str(k): {
                                "name": v["name"],
                                "state": v["state"],
                                "bubble": v["bubble"],
                            }
                            for k, v in slot_meta.items()
                        },
                        "watchers": watcher_info,
                        "quota": quota_state,
                        "pc_brightness": {
                            "enabled": pc_brightness_cfg["enabled"],
                            "light_lvl": pc_brightness_state["light_lvl"],
                            "last_applied_pct": pc_brightness_state["last_applied_pct"],
                            "displays": len(brightness_ctrl.get_displays()),
                        },
                    }
                self._send(200, body)
                return
            if self.path == "/state":
                try:
                    snap = send_rpc_locked(METHOD_POLL_STATE, {})
                    self._send(200, snap)
                except Exception as exc:
                    self._send(500, {"ok": False, "err": str(exc)})
                return
            if self.path == "/daytalk":
                today_fp = daytalk_dir / f"{datetime.now():%Y-%m-%d}.md"
                spk_info = speaker_rec.list_speakers()
                with state_lock:
                    body = {
                        "ok": True,
                        **daytalk_state,
                        "speakers_count": len(spk_info["enrolled"]) + len(spk_info["clusters"]),
                        "today_file": str(today_fp),
                        "recent": list(daytalk_recent),
                    }
                self._send(200, body)
                return
            if self.path == "/speakers":
                self._send(200, {"ok": True, **speaker_rec.list_speakers()})
                return
            if self.path == "/pc-brightness":
                with state_lock:
                    body = {
                        "ok": True,
                        "config": dict(pc_brightness_cfg),
                        "state": dict(pc_brightness_state),
                        "displays": brightness_ctrl.get_displays(),
                    }
                self._send(200, body)
                return
            if self.path == "/wifi":
                try:
                    snap = send_rpc_locked(METHOD_POLL_STATE, {})
                    self._send(
                        200,
                        {
                            "ok": True,
                            "wifi_en": bool(snap.get("wifi_en")),
                            "wifi_conn": bool(snap.get("wifi_conn")),
                            "bt_en": bool(snap.get("bt_en")),
                            "bt_conn": bool(snap.get("bt_conn")),
                        },
                    )
                except Exception as exc:
                    self._send(500, {"ok": False, "err": str(exc)})
                return
            self._send(404, {"ok": False, "err": "not_found"})

        def do_POST(self) -> None:
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b"{}"
            try:
                data = json.loads(raw.decode("utf-8"))
                if not isinstance(data, dict):
                    raise ValueError("payload must be JSON object")
            except Exception:
                self._send(400, {"ok": False, "err": "bad_json"})
                return

            if self.path == "/agent":
                try:
                    self._send(200, enqueue_agent(data))
                except Exception as exc:
                    self._send(400, {"ok": False, "err": str(exc)})
                return

            if self.path == "/stats":
                with state_lock:
                    pending_stats[0] = data
                wake_ev.set()
                self._send(200, {"ok": True, "queued": True})
                return

            if self.path == "/quota":
                try:
                    if "wb_balance" in data and data["wb_balance"] is not None:
                        save_workbuddy_balance_calibration(float(data["wb_balance"]))
                    with state_lock:
                        merged = dict(quota_state)
                    fresh = build_quota_payload(merged)
                    for k in ("agy_valid", "agy_5h", "agy_wk", "wb_valid", "wb_title", "wb_val", "wb_sub"):
                        if k in data:
                            fresh[k] = data[k]
                    with state_lock:
                        quota_state.update(fresh)
                        quota_state["checked_ts"] = round(time.time(), 3)
                        pending_quota[0] = fresh
                    wake_ev.set()
                    self._send(200, {"ok": True, "quota": fresh})
                except Exception as exc:
                    self._send(400, {"ok": False, "err": str(exc)})
                return

            if self.path == "/mic":
                try:
                    enabled = bool(data.get("enabled", True))
                    reply = send_rpc_locked(METHOD_CONTROL, {"action": "mic_on" if enabled else "mic_off"})
                    with state_lock:
                        daytalk_state["mic_enabled"] = enabled
                    self._send(200, {"ok": True, "enabled": enabled, "reply": reply})
                except Exception as exc:
                    self._send(500, {"ok": False, "err": str(exc)})
                return

            if self.path == "/speakers/rename":
                try:
                    src = str(data.get("from") or "")
                    dst = str(data.get("to") or "")
                    res = speaker_rec.rename_speaker(src, dst, daytalk_dir=daytalk_dir)
                    self._send(200, res)
                except Exception as exc:
                    self._send(400, {"ok": False, "err": str(exc)})
                return

            if self.path == "/speakers/enroll-last":
                try:
                    name = str(data.get("name") or "")
                    res = speaker_rec.enroll_last(name, daytalk_dir=daytalk_dir)
                    self._send(200, res)
                except Exception as exc:
                    self._send(400, {"ok": False, "err": str(exc)})
                return

            if self.path == "/speakers/delete":
                try:
                    name = str(data.get("name") or "")
                    removed = speaker_rec.delete_speaker(name)
                    self._send(200, {"ok": True, "removed": removed, "name": name})
                except Exception as exc:
                    self._send(400, {"ok": False, "err": str(exc)})
                return

            if self.path == "/wifi":
                try:
                    ssid = str(data.get("ssid") or "").strip()
                    password = str(data.get("password") or "")
                    if not ssid:
                        self._send(400, {"ok": False, "err": "missing_ssid"})
                        return
                    reply = send_rpc_locked(
                        METHOD_CONTROL,
                        {"action": "wifi_config", "ssid": ssid, "password": password},
                    )
                    self._send(200, {"ok": True, "ssid": ssid, "reply": reply})
                except Exception as exc:
                    self._send(500, {"ok": False, "err": str(exc)})
                return

            if self.path == "/pc-brightness":
                try:
                    if data.get("rediscover"):
                        brightness_ctrl.discover_displays()
                    if data.get("restore_gamma"):
                        brightness_ctrl.restore_gamma()
                    with state_lock:
                        for k in ("enabled", "follow_device_switch"):
                            if k in data:
                                pc_brightness_cfg[k] = bool(data[k])
                        if "min_pct" in data:
                            pc_brightness_cfg["min_pct"] = max(1, min(90, int(data["min_pct"])))
                        if "max_pct" in data:
                            pc_brightness_cfg["max_pct"] = max(
                                pc_brightness_cfg["min_pct"] + 5, min(100, int(data["max_pct"]))
                            )
                        if "deadband_pct" in data:
                            pc_brightness_cfg["deadband_pct"] = max(1, min(25, int(data["deadband_pct"])))
                        if "ramp_step_pct" in data:
                            pc_brightness_cfg["ramp_step_pct"] = max(1, min(20, int(data["ramp_step_pct"])))
                        if "ramp_interval_s" in data:
                            pc_brightness_cfg["ramp_interval_s"] = max(
                                0.02, min(0.5, float(data["ramp_interval_s"]))
                            )
                        if "ema_alpha" in data:
                            pc_brightness_cfg["ema_alpha"] = max(0.05, min(1.0, float(data["ema_alpha"])))
                        if "poll_interval_s" in data:
                            pc_brightness_cfg["poll_interval_s"] = max(
                                0.8, min(30.0, float(data["poll_interval_s"]))
                            )
                        save_pc_brightness_cfg(pc_brightness_cfg)
                        cfg_snap = dict(pc_brightness_cfg)

                    if "set_pct" in data and data["set_pct"] is not None:
                        pct = max(1, min(100, int(data["set_pct"])))
                        brightness_ctrl.set_brightness(pct, cfg_snap.get("display_calibration"))
                        with state_lock:
                            pc_brightness_state["last_applied_pct"] = pct
                            pc_brightness_state["target_pct"] = pct
                            pc_brightness_state["last_update_ts"] = time.time()

                    with state_lock:
                        st_snap = dict(pc_brightness_state)
                    self._send(
                        200,
                        {
                            "ok": True,
                            "config": cfg_snap,
                            "state": st_snap,
                            "displays": brightness_ctrl.get_displays(),
                        },
                    )
                except Exception as exc:
                    self._send(400, {"ok": False, "err": str(exc)})
                return

            route_map = {
                "/approval": METHOD_APPROVAL_REQ,
                "/control": METHOD_CONTROL,
            }
            method = route_map.get(self.path)
            if not method:
                self._send(404, {"ok": False, "err": "not_found"})
                return
            try:
                reply = send_rpc_locked(method, data)
                self._send(200, reply)
            except Exception as exc:
                self._send(500, {"ok": False, "err": str(exc)})

        def log_message(self, fmt: str, *msg_args: Any) -> None:
            return

    worker = threading.Thread(target=rpc_worker, daemon=True)
    stats_worker = threading.Thread(target=stats_loop, daemon=True)
    watch_worker = threading.Thread(target=transcript_watcher, daemon=True)
    quota_worker = threading.Thread(target=quota_loop, daemon=True)
    daytalk_worker = threading.Thread(target=daytalk_loop, daemon=True)
    pc_bright_worker = threading.Thread(target=pc_brightness_loop, daemon=True)
    worker.start()
    stats_worker.start()
    watch_worker.start()
    quota_worker.start()
    daytalk_worker.start()
    pc_bright_worker.start()
    server = ThreadingHTTPServer(("127.0.0.1", args.port), BridgeHandler)
    print(f"HachimoDock HTTP bridge listening on http://127.0.0.1:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop_ev.set()
        wake_ev.set()
        brightness_ctrl.restore_gamma()
        server.server_close()


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="HachimoDock ESP-Mosaico host bridge")
    parser.add_argument("--device-id", default=None, help="Explicit Mosaico Device ID")
    sub = parser.add_subparsers(dest="command", required=True)

    p_agent = sub.add_parser("agent", help="Update an AI agent slot on device")
    p_agent.add_argument("--slot", type=int, default=0, choices=[0, 1, 2])
    p_agent.add_argument("--name", default="AGY")
    p_agent.add_argument(
        "--state",
        default="working",
        choices=["idle", "thinking", "working", "waiting", "done", "error", "sleep"],
    )
    p_agent.add_argument("--bubble", default="Working on your task...")
    p_agent.add_argument("--inactive", action="store_true")
    p_agent.set_defaults(func=cmd_agent)

    p_stats = sub.add_parser("stats", help="Push host CPU/RAM/Battery stats once")
    p_stats.add_argument("--cpu", type=int, default=None)
    p_stats.add_argument("--mem", type=int, default=None)
    p_stats.add_argument("--bat", type=int, default=None)
    p_stats.set_defaults(func=cmd_stats)

    p_appr = sub.add_parser("approval", help="Show an approval modal on device")
    p_appr.add_argument("--id", required=True)
    p_appr.add_argument("--agent", default="AGY")
    p_appr.add_argument("--tool", default="bash")
    p_appr.add_argument("--reason", default="Allow requested tool execution?")
    p_appr.add_argument("--ttl-ms", type=int, default=30000)
    p_appr.add_argument("--wait", action="store_true", help="Poll until user decides")
    p_appr.set_defaults(func=cmd_approval)

    p_ctrl = sub.add_parser("control", help="Switch page or trigger an action")
    p_ctrl.add_argument("--page", type=int, choices=[0, 1, 2, 3, 4], default=None)
    p_ctrl.add_argument("--action", default="")
    p_ctrl.set_defaults(func=cmd_control)

    p_poll = sub.add_parser("poll", help="Read current device state snapshot")
    p_poll.set_defaults(func=cmd_poll)

    p_quota = sub.add_parser("quota", help="Fetch and push AGY/WorkBuddy quota once")
    p_quota.add_argument("--wb-balance", type=float, default=None, help="Calibrate remaining WorkBuddy credits")
    p_quota.set_defaults(func=cmd_quota)

    p_demo = sub.add_parser("demo", help="Run a short live showcase on device")
    p_demo.set_defaults(func=cmd_demo)

    p_srv = sub.add_parser("serve", help="Run local HTTP hook server + stats sync")
    p_srv.add_argument("--port", type=int, default=18484)
    p_srv.add_argument("--stats-interval", type=float, default=5.0)
    p_srv.add_argument("--daytalk-dir", default=str(DEFAULT_DAYTALK_DIR))
    p_srv.add_argument("--whisper-model", default=str(DEFAULT_WHISPER_MODEL))
    p_srv.add_argument("--speaker-model", default=str(DEFAULT_SPEAKER_MODEL))
    p_srv.set_defaults(func=cmd_serve)

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    args.func(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
