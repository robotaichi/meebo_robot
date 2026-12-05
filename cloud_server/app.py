# cloud_server/app.py — ミーボ (Meebo) 24時間稼働クラウドサーバー (PC電源OFF対応)
# Render 無料枠 / Google Cloud Run 無料枠 / Docker どこでも稼働。
# セキュリティ対策:
#   - 暗号化通信 (WSS/HTTPS 強制, HSTS & セキュリティヘッダー付与)
#   - 定数時間トークン認証 (未設定時はフェイルクローズで完全拒否)
#   - DDoS 対策 (Cloudflare CF-Connecting-IP 対応スライディングウィンドウ レート制限)
#   - 不正アクセス自動遮断 (5回認証失敗で15分IP自動BAN + WSフレームサイズ/速度上限 + 同時接続1台制限)
from __future__ import annotations

# Hugging Face ZeroGPU (Free) Space 対応: 最優先で import spaces を実行して gradio/torch パッチを有効化
try:
    import spaces  # type: ignore
except Exception:
    spaces = None

import asyncio
import base64
import datetime
import glob
import io
import json
import logging
import os
import random
import re
import subprocess
import tarfile
import threading
import time
import urllib.request
import wave
from collections import OrderedDict, deque
from typing import Optional

import edge_tts
import httpx
import numpy as np
from fastapi import FastAPI, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse

from games import GameManager
from scheduler import MeeboScheduler, synthesize_chime_pcm16
from security import (
    SecurityGuard,
    WsFrameLimiter,
    apply_security_headers,
    constant_time_token_match,
    get_client_ip,
)

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s [%(name)s] %(message)s")
log = logging.getLogger("meebo.cloud")

# ── 環境変数設定 (機密情報はすべて環境変数で注入・ソースには一切書かない) ──
AUTH_TOKEN = os.environ.get("MEEBO_AUTH_TOKEN", "").strip()
GEMINI_API_KEY = os.environ.get("GEMINI_API_KEY", "").strip().strip('"').strip("'")
GEMINI_MODEL = os.environ.get("GEMINI_MODEL", "gemini-3.5-flash").strip().strip('"').strip("'")
ROBOT_NAME = os.environ.get("ROBOT_NAME", "ミーボ").strip()
USER_NAME = os.environ.get("USER_NAME", "たいち").strip()
SHEETS_WEBAPP_URL = os.environ.get("SHEETS_WEBAPP_URL", "").strip().strip('"').strip("'")
ENFORCE_HTTPS = os.environ.get("ENFORCE_HTTPS", "1").strip() == "1"
TTS_VOICE = os.environ.get("MEEBO_EDGE_VOICE", "ja-JP-NanamiNeural").strip()
VOICEVOX_DIR = os.environ.get("VOICEVOX_DIR", "/opt/voicevox").strip()
VOICEVOX_API_URL = os.environ.get("VOICEVOX_API_URL", "").strip().strip('"').strip("'").rstrip("/")
VOICEVOX_SPEAKER_ID = int(os.environ.get("MEEBO_SPEAKER_ID", "3"))  # 3 = ずんだもん（ノーマル）
VOICEVOX_SPEECH_SPEED = float(os.environ.get("MEEBO_SPEECH_SPEED", "0.90"))
VOICEVOX_THREADS = int(os.environ.get("VOICEVOX_THREADS", "2"))
VOICEVOX_FORCE_LOCAL = os.environ.get("VOICEVOX_FORCE_LOCAL", "0").strip() == "1"
VOICEVOX_MAX_BENCH_SEC = float(os.environ.get("VOICEVOX_MAX_BENCH_SEC", "2.5"))
TTS_SAMPLE_RATE = 24000
PCM_STREAM_CHUNK = 1024

PKT_AUDIO_UP = 0x01
PKT_CAMERA_FRAME = 0x02
PKT_CAMERA_REG = 0x03
PKT_AUDIO_STREAM = 0x04
PKT_AUDIO_DOWN = 0x10

JST = datetime.timezone(datetime.timedelta(hours=9))
WEEKDAYS_JA = ["月", "火", "水", "木", "金", "土", "日"]

WMO_JA = {
    0: "快晴", 1: "晴れ", 2: "晴れ時々くもり", 3: "くもり",
    45: "霧", 48: "霧", 51: "弱い霧雨", 53: "霧雨", 55: "強い霧雨",
    61: "弱い雨", 63: "雨", 65: "強い雨", 71: "弱い雪", 73: "雪", 75: "大雪",
    80: "にわか雨", 81: "雨", 82: "激しい雨", 95: "雷雨", 96: "雷雨", 99: "激しい雷雨",
}


class LightweightSpeechVAD:
    """CoreS3 ES7210 生マイク向け (+25dB プリアンプ + 250Hz 2段HPF + 動的ノイズ床) 超軽量ハンズフリー音声検知器。"""

    FRAME_SAMPLES = 512  # 32ms @ 16kHz

    def __init__(self, sample_rate: int = 16000, preamp_gain: float = 18.0):
        self.sr = sample_rate
        self.preamp_gain = preamp_gain
        self.noise_rms = 0.015
        self._hp1_x = 0.0
        self._hp1_y = 0.0
        self._hp2_x = 0.0
        self._hp2_y = 0.0
        self._rem = bytearray()
        self.in_speech = False
        self.speech_buf = bytearray()
        self.preroll: deque[bytes] = deque(maxlen=16)  # 直前 512ms 保持 (語頭欠け防止)
        self.onset_cnt = 0
        self.voiced_frames = 0
        self.silence_frames = 0
        self.speech_start_ts = 0.0

    def reset(self):
        self._hp1_x = self._hp1_y = 0.0
        self._hp2_x = self._hp2_y = 0.0
        self._rem.clear()
        self.in_speech = False
        self.speech_buf.clear()
        self.preroll.clear()
        self.onset_cnt = 0
        self.voiced_frames = 0
        self.silence_frames = 0

    def _highpass_250hz(self, x: np.ndarray) -> np.ndarray:
        alpha = 0.918
        y = np.empty_like(x)
        x1, y1 = self._hp1_x, self._hp1_y
        x2, y2 = self._hp2_x, self._hp2_y
        for i in range(len(x)):
            cx = float(x[i])
            ny1 = alpha * (y1 + cx - x1)
            ny2 = alpha * (y2 + ny1 - x2)
            y[i] = ny2
            x1, y1 = cx, ny1
            x2, y2 = ny1, ny2
        self._hp1_x, self._hp1_y = x1, y1
        self._hp2_x, self._hp2_y = x2, y2
        return y

    def process_pcm16(self, pcm_bytes: bytes) -> list[tuple[str, Optional[bytes]]]:
        events: list[tuple[str, Optional[bytes]]] = []
        if not pcm_bytes:
            return events
        self._rem.extend(pcm_bytes)
        frame_bytes = self.FRAME_SAMPLES * 2

        while len(self._rem) >= frame_bytes:
            raw = bytes(self._rem[:frame_bytes])
            del self._rem[:frame_bytes]

            # 1. CoreS3 ES7210 の小さい生マイクを自宅サーバーと同じ 18倍 (+25dB) で増幅
            x_raw = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
            x_raw = x_raw - float(np.mean(x_raw))
            x_amp = np.clip(x_raw * self.preamp_gain, -1.0, 1.0)

            # 2. 250Hz 2段HPF で換気扇・冷蔵庫等の低周波うなりを除去
            xf = self._highpass_250hz(x_amp)
            rms = float(np.sqrt(np.mean(xf * xf)))
            # 人間音声の帯域らしさ確認 (極端な超低周波/単発クリックを抑制)
            zcr = float(np.mean(xf[:-1] * xf[1:] < 0.0)) if len(xf) > 1 else 0.1

            start_thresh = max(0.030, self.noise_rms * 2.2)
            keep_thresh = max(0.020, self.noise_rms * 1.45)

            if not self.in_speech:
                self.preroll.append(raw)
                is_voice = (rms >= start_thresh) and (0.015 <= zcr <= 0.50)
                if is_voice:
                    self.onset_cnt += 1
                    if self.onset_cnt >= 3:  # 96ms 連続発声で確定
                        self.in_speech = True
                        self.onset_cnt = 0
                        self.voiced_frames = 3
                        self.silence_frames = 0
                        self.speech_buf.clear()
                        for p in self.preroll:
                            self.speech_buf.extend(p)
                        self.preroll.clear()
                        self.speech_start_ts = time.time()
                        log.info("Cloud VAD speech_start (rms=%.3f noise=%.3f zcr=%.2f)", rms, self.noise_rms, zcr)
                        events.append(("speech_start", None))
                else:
                    self.onset_cnt = 0
                    capped = min(rms, 0.085)
                    self.noise_rms = max(0.006, min(0.075, 0.97 * self.noise_rms + 0.03 * capped))
            else:
                self.speech_buf.extend(raw)
                if rms >= keep_thresh:
                    self.silence_frames = 0
                    self.voiced_frames += 1
                else:
                    self.silence_frames += 1
                elapsed = time.time() - self.speech_start_ts
                if self.silence_frames >= 18 or elapsed >= 9.0:
                    audio = bytes(self.speech_buf)
                    voiced = self.voiced_frames
                    self.reset()
                    if len(audio) >= 9600 and voiced >= 4:  # >= 0.3s かつ有声 >= 128ms
                        events.append(("speech_end", audio))
                    else:
                        events.append(("speech_cancel", None))
        return events


def normalize_pcm16_for_stt(pcm: bytes) -> bytes:
    """CoreS3 ES7210 の小さい生マイクをフルスケール 70% へ自動増幅し、Gemini STT 認識率を最大化する。"""
    n = len(pcm) // 2
    if n < 160:
        return b""
    audio = np.frombuffer(pcm[: n * 2], dtype=np.int16).astype(np.float32) / 32768.0
    audio = audio - float(np.mean(audio))
    rms = float(np.sqrt(np.mean(audio * audio)))
    peak = float(np.max(np.abs(audio)))
    if rms < 0.0003 or peak < 0.001:
        return b""
    if peak < 0.70:
        gain = min(0.70 / peak, 30.0)
        audio = np.clip(audio * gain, -1.0, 1.0)
    return (audio * 32767.0).astype(np.int16).tobytes()


def pcm16_to_wav(pcm: bytes, sr: int = 16000) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sr)
        wf.writeframes(pcm)
    return buf.getvalue()


def _gemini_thinking_config(model: str) -> dict:
    """音声会話の低遅延化と出力欠け防止のため、モデル世代に応じた最適 thinkingConfig を返す。"""
    m = (model or "").lower()
    if "3.7" in m or "3.8" in m or "pro" in m:
        return {"thinkingLevel": "low"}
    if "gemini-3" in m:
        return {"thinkingLevel": "minimal"}
    if "2.5" in m or "flash-latest" in m:
        return {"thinkingBudget": 0}
    return {}


def _extract_gemini_text(data: dict) -> str:
    """Gemini レスポンスから thought 部分を除いた発話テキストを安全に抽出する。"""
    cands = data.get("candidates") or []
    if not cands:
        return ""
    parts = (cands[0].get("content") or {}).get("parts") or []
    return "".join(p.get("text", "") for p in parts if isinstance(p, dict) and not p.get("thought")).strip()


_last_gemini_error: str = ""
_last_stt_result: str = ""


def _gemini_model_candidates() -> list[str]:
    out: list[str] = []
    for m in (GEMINI_MODEL, "gemini-3.5-flash", "gemini-2.5-flash"):
        if m and m not in out:
            out.append(m)
    return out


async def _post_gemini_with_fallback(client: httpx.AsyncClient, payload_fn, timeout: float = 15.0) -> Optional[dict]:
    global _last_gemini_error
    if not GEMINI_API_KEY:
        _last_gemini_error = "GEMINI_API_KEY empty"
        return None
    last_err = ""
    for model in _gemini_model_candidates():
        url = f"https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent"
        try:
            r = await client.post(url, params={"key": GEMINI_API_KEY}, json=payload_fn(model), timeout=timeout)
            if r.status_code == 200:
                _last_gemini_error = ""
                return r.json()
            # エラー本文から機密情報を除外して診断記録
            detail = r.text[:220].replace(GEMINI_API_KEY, "***")
            last_err = f"{model} HTTP {r.status_code}: {detail}"
            log.error("Gemini API error: %s", last_err)
            if r.status_code in (400, 401, 403):
                # API キー無効・権限エラーは他モデルでも同じなので即終了
                if "API_KEY" in detail or "API key" in detail or r.status_code in (401, 403):
                    break
        except Exception as e:
            last_err = f"{model} {type(e).__name__}: {str(e).replace(GEMINI_API_KEY, '***')[:160]}"
            log.error("Gemini request error: %s", last_err)
    _last_gemini_error = last_err
    return None


async def gemini_transcribe_pcm16(client: httpx.AsyncClient, pcm: bytes) -> str:
    """Gemini (デフォルト: gemini-3.5-flash) で 16kHz PCM 音声を自動増幅＋高速高精度に日本語文字起こしする。"""
    global _last_stt_result
    if not GEMINI_API_KEY:
        return ""
    norm_pcm = normalize_pcm16_for_stt(pcm)
    if not norm_pcm:
        return ""
    wav_b64 = base64.b64encode(pcm16_to_wav(norm_pcm, 16000)).decode("ascii")

    def _build(model: str) -> dict:
        gen_cfg: dict = {"temperature": 0.0, "maxOutputTokens": 128}
        tc = _gemini_thinking_config(model)
        if tc:
            gen_cfg["thinkingConfig"] = tc
        return {
            "contents": [{
                "parts": [
                    {"text": "次の日本語音声をそのまま正確に文字起こししてください。発話テキストのみ出力し、無音・雑音のみの場合は空文字を返してください。"},
                    {"inline_data": {"mime_type": "audio/wav", "data": wav_b64}},
                ]
            }],
            "generationConfig": gen_cfg,
        }

    data = await _post_gemini_with_fallback(client, _build, timeout=15.0)
    if not data:
        return ""
    txt = _extract_gemini_text(data).strip("「」\"' ")
    _last_stt_result = txt[:60]
    return txt


async def gemini_chat(
    client: httpx.AsyncClient,
    user_text: str,
    history: list[dict],
    live_ctx: str,
) -> str:
    """Gemini (デフォルト: gemini-3.5-flash) でミーボの可愛い返答を生成する。"""
    if not GEMINI_API_KEY:
        return "ごめんね、クラウドのAIキーがまだ設定されていないみたい！"
    sys_prompt = (
        f"あなたは手のひらサイズの可愛いAIロボット「{ROBOT_NAME}」です。"
        f"ユーザーの名前は「{USER_NAME}」です。"
        "敬語は使わず、明るく優しいタメ口で、1〜2文（40〜70文字以内）で可愛く答えてください。"
        "絵文字・記号・マークダウンは使わないでください。\n"
        f"{live_ctx}"
    )
    contents = []
    for h in history[-8:]:
        role = "user" if h["role"] == "user" else "model"
        contents.append({"role": role, "parts": [{"text": h["text"]}]})
    contents.append({"role": "user", "parts": [{"text": user_text}]})

    def _build(model: str) -> dict:
        gen_cfg: dict = {"temperature": 0.7, "maxOutputTokens": 256}
        tc = _gemini_thinking_config(model)
        if tc:
            gen_cfg["thinkingConfig"] = tc
        return {
            "system_instruction": {"parts": [{"text": sys_prompt}]},
            "contents": contents,
            "generationConfig": gen_cfg,
        }

    data = await _post_gemini_with_fallback(client, _build, timeout=15.0)
    if not data:
        return "ちょっと頭がぼーっとしちゃった、もう一回話しかけてね！"
    return _extract_gemini_text(data) or "えへへ、もう一回話しかけてね！"


async def gemini_reading(client: httpx.AsyncClient, word: str) -> str:
    """しりとり用: 漢字単語のひらがな読みを Gemini で取得 (内蔵辞書ヒット外のフォールバック)。"""
    if not GEMINI_API_KEY:
        return ""
    url = f"https://generativelanguage.googleapis.com/v1beta/models/{GEMINI_MODEL}:generateContent"
    gen_cfg: dict = {"temperature": 0.0, "maxOutputTokens": 64}
    tc = _gemini_thinking_config(GEMINI_MODEL)
    if tc:
        gen_cfg["thinkingConfig"] = tc
    payload = {
        "contents": [{"parts": [{"text": f"「{word}」の読み方をひらがなだけで出力してください。余計な文字は書かないでください。"}]}],
        "generationConfig": gen_cfg,
    }
    try:
        r = await client.post(url, params={"key": GEMINI_API_KEY}, json=payload, timeout=6.0)
        r.raise_for_status()
        return _extract_gemini_text(r.json())
    except Exception:
        return ""


# ── VOICEVOX Core (ずんだもん speaker=3, 24kHz) 自前省メモリエンジン ──
_KON_COMPOUND_NEXT = "日度回週月年朝晩夜後期季春夏秋冬世生般昔次"
_TTS_REPLACEMENTS: list[tuple[re.Pattern, object]] = [
    (re.compile(r"([をにでへ、,])?長押し"), lambda m: (m.group(1) or "") + ("、" if (m.group(1) and m.group(1) not in "、,") else "") + "ながおし"),
    (re.compile(r"℃|°C"), "ど"),
    (re.compile(r"Wi-?Fi", re.IGNORECASE), "ワイファイ"),
    (re.compile(rf"今(?![{_KON_COMPOUND_NEXT}])"), "いま"),
]
_SENTENCE_SPLIT_RE = re.compile(r"(?<=[。！？!?])+")


def normalize_for_tts(text: str) -> str:
    s = text
    for pat, repl in _TTS_REPLACEMENTS:
        s = pat.sub(repl, s)
    return s


def _split_tts_chunks(text: str) -> list[str]:
    """ピーク RAM を 512MB 枠内に抑えるため、文単位（最大 ~38文字）に分割して合成する。"""
    parts = [p.strip() for p in _SENTENCE_SPLIT_RE.split(text) if p and p.strip()]
    chunks: list[str] = []
    for p in parts:
        while len(p) > 38:
            cut = p.rfind("、", 0, 38)
            if cut < 12:
                cut = 38
            chunks.append(p[: cut + 1].strip())
            p = p[cut + 1 :].strip()
        if p:
            chunks.append(p)
    return chunks or [text]


class VoicevoxZundamonTTS:
    """自宅 GPU サーバーと完全同一の VOICEVOX ずんだもん (speaker=3, speed=0.90, 24kHz) 合成器。
    起動時に 1文字ベンチマークを実行し、Render 無料枠 (0.1 vCPU) のように合成に 30〜90秒掛かる
    極低速 CPU 環境では自動的に高速フォールバックへ切り替えて無応答フリーズを防ぐ。
    """

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._synth = None
        self._init_done = False
        self._bench_sec: Optional[float] = None
        self._mode: str = "initializing"
        self._error: Optional[str] = None
        self._cache: OrderedDict[str, bytes] = OrderedDict()
        self._cache_max = 32

    def _ensure_assets_sync(self) -> tuple[str, str, str]:
        """/opt/voicevox にモデルが無ければ (Gradio Space 等)、/tmp/voicevox へ初回のみ自動取得する。"""
        base = VOICEVOX_DIR if os.path.isdir(VOICEVOX_DIR) else "/tmp/voicevox"
        ort_dir = os.path.join(base, "ort")
        dict_dir = os.path.join(base, "dict")
        mod_dir = os.path.join(base, "models")
        vvm_path = os.path.join(mod_dir, "0.vvm")

        ort_cands = sorted(glob.glob(f"{ort_dir}/**/libvoicevox_onnxruntime.so*", recursive=True))
        dict_cands = sorted(glob.glob(f"{dict_dir}/open_jtalk_dic*"))
        if ort_cands and dict_cands and os.path.exists(vvm_path):
            return ort_cands[-1], dict_cands[0], vvm_path

        os.makedirs(ort_dir, exist_ok=True)
        os.makedirs(dict_dir, exist_ok=True)
        os.makedirs(mod_dir, exist_ok=True)
        log.info("Downloading VOICEVOX Zundamon assets into %s (one-time startup)...", base)

        if not ort_cands:
            ort_tgz = os.path.join(base, "ort.tgz")
            urllib.request.urlretrieve(
                "https://github.com/VOICEVOX/onnxruntime-builder/releases/download/voicevox_onnxruntime-1.17.3/voicevox_onnxruntime-linux-x64-1.17.3.tgz",
                ort_tgz,
            )
            with tarfile.open(ort_tgz, "r:gz") as tf:
                tf.extractall(ort_dir)
            os.remove(ort_tgz)
            ort_cands = sorted(glob.glob(f"{ort_dir}/**/libvoicevox_onnxruntime.so*", recursive=True))

        if not dict_cands:
            dic_tgz = os.path.join(base, "dic.tgz")
            urllib.request.urlretrieve(
                "https://downloads.sourceforge.net/open-jtalk/open_jtalk_dic_utf_8-1.11.tar.gz",
                dic_tgz,
            )
            with tarfile.open(dic_tgz, "r:gz") as tf:
                tf.extractall(dict_dir)
            os.remove(dic_tgz)
            dict_cands = sorted(glob.glob(f"{dict_dir}/open_jtalk_dic*"))

        if not os.path.exists(vvm_path):
            urllib.request.urlretrieve(
                "https://github.com/VOICEVOX/voicevox_vvm/raw/main/vvms/0.vvm",
                vvm_path,
            )

        return (ort_cands[-1] if ort_cands else ""), (dict_cands[0] if dict_cands else ""), vvm_path

    def init_sync(self) -> bool:
        if self._init_done:
            return self._synth is not None
        try:
            from voicevox_core.blocking import Onnxruntime, OpenJtalk, Synthesizer, VoiceModelFile

            ort_so, dict_dir, vvm_path = self._ensure_assets_sync()
            if not ort_so or not dict_dir or not os.path.exists(vvm_path):
                self._error = "VOICEVOX assets missing"
                self._mode = "edge_tts_no_assets"
                self._init_done = True
                log.warning("VOICEVOX Core disabled (%s) — will use Edge-TTS fallback", self._error)
                return False

            t0 = time.perf_counter()
            ort = Onnxruntime.load_once(filename=ort_so)
            ojt = OpenJtalk(dict_dir)
            synth = Synthesizer(ort, ojt, cpu_num_threads=VOICEVOX_THREADS)
            with VoiceModelFile.open(vvm_path) as vm:
                synth.load_voice_model(vm)
            init_sec = time.perf_counter() - t0

            # CPU 速度実測 (1文字合成で 0.1 vCPU 環境の 30〜90秒フリーズを自動検知)
            tb = time.perf_counter()
            aq = synth.create_audio_query("あ", style_id=VOICEVOX_SPEAKER_ID)
            synth.synthesis(aq, style_id=VOICEVOX_SPEAKER_ID)
            bench_sec = time.perf_counter() - tb
            self._bench_sec = round(bench_sec, 2)

            if not VOICEVOX_FORCE_LOCAL and bench_sec > VOICEVOX_MAX_BENCH_SEC:
                self._mode = "edge_tts_cpu_guard"
                self._error = f"CPU too slow for realtime VOICEVOX (1ch={bench_sec:.2f}s > {VOICEVOX_MAX_BENCH_SEC}s)"
                self._init_done = True
                del synth
                log.warning(
                    "VOICEVOX Core auto-paused due to slow CPU (init=%.2fs, 1ch=%.2fs) — using fast Edge-TTS (~0.7s). "
                    "Set VOICEVOX_API_URL or deploy on >=1 vCPU (HF Spaces / Cloud Run) for ~1s Zundamon.",
                    init_sec,
                    bench_sec,
                )
                return False

            with self._lock:
                self._synth = synth
                self._mode = "voicevox_zundamon"
                self._init_done = True
            log.info(
                "VOICEVOX Core Zundamon ready! speaker=%d speed=%.2f init=%.2fs bench_1ch=%.2fs",
                VOICEVOX_SPEAKER_ID,
                VOICEVOX_SPEECH_SPEED,
                init_sec,
                bench_sec,
            )
            return True
        except Exception as e:
            self._error = str(e)
            self._mode = "edge_tts_init_error"
            self._init_done = True
            log.warning("VOICEVOX Core init failed (%s) — falling back to Edge-TTS", e)
            return False

    @property
    def ready(self) -> bool:
        return self._synth is not None

    @property
    def engine_name(self) -> str:
        if VOICEVOX_API_URL:
            return "voicevox_remote_api"
        return self._mode

    def synthesize_pcm24k_sync(self, text: str) -> bytes:
        clean = (text or "").strip()
        if not clean or self._synth is None:
            return b""

        with self._lock:
            if self._synth is None:
                return b""
            cached = self._cache.get(clean)
            if cached is not None:
                self._cache.move_to_end(clean)
                return cached

            spoken = normalize_for_tts(clean)
            chunks = _split_tts_chunks(spoken)
            out = bytearray()
            t0 = time.perf_counter()
            for idx, ch in enumerate(chunks):
                aq = self._synth.create_audio_query(ch, style_id=VOICEVOX_SPEAKER_ID)
                aq.speed_scale = VOICEVOX_SPEECH_SPEED
                aq.pre_phoneme_length = 0.0
                aq.post_phoneme_length = 0.04 if idx == len(chunks) - 1 else 0.08
                wav = self._synth.synthesis(aq, style_id=VOICEVOX_SPEAKER_ID)
                pcm = wav[44:]
                d_idx = wav.find(b"data")
                if d_idx != -1 and d_idx + 8 <= len(wav):
                    d_len = int.from_bytes(wav[d_idx + 4 : d_idx + 8], "little")
                    pcm = wav[d_idx + 8 : d_idx + 8 + d_len]
                if len(pcm) % 2 == 1:
                    pcm = pcm[:-1]
                out.extend(pcm)

            result = bytes(out)
            log.info(
                "VOICEVOX Zundamon synth: %d chars (%d chunks) -> %.2fs audio in %.2fs",
                len(clean),
                len(chunks),
                len(result) / (TTS_SAMPLE_RATE * 2),
                time.perf_counter() - t0,
            )
            if result and len(result) < 400_000:
                self._cache[clean] = result
                while len(self._cache) > self._cache_max:
                    self._cache.popitem(last=False)
            return result


vv_tts = VoicevoxZundamonTTS()


def _extract_wav_pcm(wav: bytes) -> bytes:
    pcm = wav[44:]
    d_idx = wav.find(b"data")
    if d_idx != -1 and d_idx + 8 <= len(wav):
        d_len = int.from_bytes(wav[d_idx + 4 : d_idx + 8], "little")
        pcm = wav[d_idx + 8 : d_idx + 8 + d_len]
    return pcm[:-1] if len(pcm) % 2 == 1 else pcm


async def _synthesize_remote_voicevox_pcm24k(text: str) -> bytes:
    if not VOICEVOX_API_URL:
        return b""
    spoken = normalize_for_tts(text)
    try:
        r1 = await http_client.post(
            f"{VOICEVOX_API_URL}/audio_query",
            params={"text": spoken, "speaker": VOICEVOX_SPEAKER_ID},
            timeout=6.0,
        )
        r1.raise_for_status()
        q = r1.json()
        q["speedScale"] = VOICEVOX_SPEECH_SPEED
        q["outputSamplingRate"] = TTS_SAMPLE_RATE
        q["prePhonemeLength"] = 0.0
        q["postPhonemeLength"] = 0.04
        r2 = await http_client.post(
            f"{VOICEVOX_API_URL}/synthesis",
            params={"speaker": VOICEVOX_SPEAKER_ID},
            json=q,
            timeout=10.0,
        )
        r2.raise_for_status()
        return _extract_wav_pcm(r2.content)
    except Exception as e:
        log.warning("Remote VOICEVOX API failed (%s)", e)
        return b""


def _mp3_bytes_to_pcm24k(mp3_bytes: bytes) -> bytes:
    proc = subprocess.run(
        ["ffmpeg", "-hide_banner", "-loglevel", "error", "-i", "pipe:0",
         "-f", "s16le", "-acodec", "pcm_s16le", "-ac", "1", "-ar", str(TTS_SAMPLE_RATE), "pipe:1"],
        input=mp3_bytes,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=15,
    )
    pcm = proc.stdout
    return pcm[:-1] if len(pcm) % 2 == 1 else pcm


async def synthesize_cloud_pcm24k(text: str) -> bytes:
    """外部 VOICEVOX API -> ローカル VOICEVOX ずんだもん (高速CPU時) -> Edge-TTS -> gTTS の順で低遅延合成する。"""
    clean = (text or "").strip()
    if not clean:
        return b""

    if VOICEVOX_API_URL:
        pcm = await _synthesize_remote_voicevox_pcm24k(clean)
        if pcm:
            return pcm

    if vv_tts.ready:
        try:
            pcm = await asyncio.to_thread(vv_tts.synthesize_pcm24k_sync, clean)
            if pcm:
                return pcm
        except Exception as e:
            log.warning("VOICEVOX Zundamon synth error (%s), falling back to edge-tts", e)

    try:
        comm = edge_tts.Communicate(clean, voice=TTS_VOICE, pitch="+10Hz", rate="+4%")
        mp3_buf = bytearray()
        async for chunk in comm.stream():
            if chunk["type"] == "audio":
                mp3_buf.extend(chunk["data"])
        if mp3_buf:
            return await asyncio.to_thread(_mp3_bytes_to_pcm24k, bytes(mp3_buf))
    except Exception as e:
        log.warning("edge-tts failed (%s), falling back to gTTS", e)

    try:
        from gtts import gTTS

        def _gtts_mp3() -> bytes:
            b = io.BytesIO()
            gTTS(text=clean, lang="ja").write_to_fp(b)
            return b.getvalue()

        mp3 = await asyncio.to_thread(_gtts_mp3)
        return await asyncio.to_thread(_mp3_bytes_to_pcm24k, mp3)
    except Exception as e:
        log.error("gTTS fallback also failed: %s", e)
        return b""


def _weather_desc_to_cloud_scene(desc: str, allow_night: bool = True) -> str:
    cw = str(desc or "")
    if not cw:
        return "none"
    if "雷" in cw:
        return "thunder"
    if "雪" in cw or "あられ" in cw:
        return "snow"
    if "暴風" in cw or "台風" in cw:
        return "typhoon"
    if any(k in cw for k in ("強い雨", "激しい", "どしゃ降り", "豪雨", "強い霧雨", "強いみぞれ")):
        return "heavy_rain"
    if any(k in cw for k in ("弱い雨", "弱い霧雨", "霧雨", "小雨")):
        return "light_rain"
    if "雨" in cw or "みぞれ" in cw:
        return "rain"
    if ("晴" in cw) and ("くもり" in cw or "曇" in cw):
        return "sunny_cloudy"
    if "快晴" in cw or "晴" in cw:
        if allow_night:
            hr = datetime.datetime.now(JST).hour
            if hr >= 19 or hr < 5:
                return "night"
        return "sunny"
    if "くもり" in cw or "曇" in cw or "霧" in cw:
        return "cloudy"
    return "none"


def detect_cloud_scene(user_text: str, reply_text: str = "", weather_info: Optional[dict] = None) -> str:
    ut = (user_text or "").strip()
    is_weather_q = any(k in ut for k in ("天気", "てんき", "気温", "外", "空")) or (
        any(k in ut for k in ("明日", "あした", "あす", "明後日", "あさって", "今日", "きょう", "今", "いま"))
        and any(k in ut for k in ("晴れ", "雨", "雪", "雷", "台風", "傘", "くもり", "曇り", "降る", "降って"))
    )
    if is_weather_q and weather_info:
        if any(k in ut for k in ("明後日", "あさって")):
            sc = _weather_desc_to_cloud_scene(weather_info.get("day_after", ""), allow_night=False)
            if sc != "none":
                return sc
        elif any(k in ut for k in ("明日", "あした", "あす")):
            sc = _weather_desc_to_cloud_scene(weather_info.get("tomorrow", ""), allow_night=False)
            if sc != "none":
                return sc
        elif any(k in ut for k in ("今日", "きょう")) and not any(k in ut.replace("今日", "") for k in ("今", "いま", "現在")):
            sc = _weather_desc_to_cloud_scene(weather_info.get("today", ""), allow_night=False)
            if sc != "none":
                return sc
        else:
            sc = _weather_desc_to_cloud_scene(weather_info.get("current", ""), allow_night=True)
            if sc != "none":
                return sc

    text = f"{ut} {reply_text}"
    if any(k in text for k in ("おめでとう", "お祝い", "お祝", "やったー", "合格", "記念")):
        return "celebrate"
    if any(k in text for k in ("誕生日", "ハッピーバースデー")):
        return "birthday"
    if any(k in text for k in ("クリスマス", "サンタ")):
        return "christmas"
    if any(k in text for k in ("七夕", "たなばた")):
        return "tanabata"
    if any(k in text for k in ("雷雨", "雷", "かみなり", "カミナリ", "稲妻")):
        return "thunder"
    if any(k in text for k in ("台風", "暴風")):
        return "typhoon"
    if any(k in text for k in ("雪", "吹雪", "雪だるま")):
        return "snow"
    if any(k in text for k in ("強い雨", "激しい雨", "どしゃ降り", "豪雨")):
        return "heavy_rain"
    if any(k in text for k in ("弱い雨", "霧雨", "小雨")):
        return "light_rain"
    if any(k in text for k in ("雨", "傘")):
        return "rain"
    if any(k in text for k in ("晴れ時々くもり", "晴れのちくもり", "くもり時々晴れ", "くもりのち晴れ")):
        return "sunny_cloudy"
    if any(k in text for k in ("快晴", "晴れ", "いい天気")):
        return "sunny"
    if any(k in text for k in ("くもり", "曇り")):
        return "cloudy"
    if any(k in text for k in ("夜空", "星", "おやすみ")):
        return "night"
    return "none"


def is_sleep_cmd(text: str) -> bool:
    return any(k in text for k in ("おやすみモード", "お休みモード", "寝てて", "静かにして", "仕事するから"))


async def fetch_tokyo_weather(client: httpx.AsyncClient) -> tuple[str, dict]:
    """Open-Meteo から現在＋今日・明日・明後日の正確な予報を取得する。"""
    try:
        r = await client.get(
            "https://api.open-meteo.com/v1/forecast",
            params={
                "latitude": 35.6895,
                "longitude": 139.6917,
                "current": "temperature_2m,relative_humidity_2m,weather_code",
                "daily": "weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max",
                "timezone": "Asia/Tokyo",
                "forecast_days": 3,
            },
            timeout=5.0,
        )
        j = r.json()
        cur = j.get("current") or {}
        daily = j.get("daily") or {}
        w_cur = WMO_JA.get(cur.get("weather_code", 0), "晴れ")
        parts = [f"東京の天気(Open-Meteo実測): 現在{w_cur} 気温{cur.get('temperature_2m', '?')}度 湿度{cur.get('relative_humidity_2m', '?')}%"]
        labels = ("今日", "明日", "明後日")
        codes = daily.get("weather_code") or []
        dates = daily.get("time") or []
        tmax = daily.get("temperature_2m_max") or []
        tmin = daily.get("temperature_2m_min") or []
        pprob = daily.get("precipitation_probability_max") or []
        info = {"current": w_cur, "today": "", "tomorrow": "", "day_after": ""}
        keys = ("today", "tomorrow", "day_after")
        for i, lbl in enumerate(labels):
            if i < len(codes):
                d_str = dates[i] if i < len(dates) else ""
                w_day = WMO_JA.get(codes[i], "くもり")
                info[keys[i]] = w_day
                parts.append(
                    f"{lbl}({d_str}): {w_day} "
                    f"最高{tmax[i]}度/最低{tmin[i]}度 降水確率{pprob[i]}%"
                )
        return " / ".join(parts), info
    except Exception:
        return "", {}


_sheets_memos_cache: list[dict] = []
_sheets_memos_ts: float = 0.0


async def fetch_sheets_memos(client: httpx.AsyncClient, force: bool = False) -> list[dict]:
    """スプレッドシートの最新の「記憶メモ」一覧を取得 (30秒キャッシュ、記憶質問時は即時更新)。"""
    global _sheets_memos_cache, _sheets_memos_ts
    if not SHEETS_WEBAPP_URL:
        return []
    now = time.time()
    if not force and _sheets_memos_cache and (now - _sheets_memos_ts) < 30.0:
        return list(_sheets_memos_cache)
    try:
        r = await client.get(
            SHEETS_WEBAPP_URL,
            params={"action": "context", "limit": 20},
            timeout=6.0,
            follow_redirects=True,
        )
        data = r.json()
        if data.get("ok"):
            memos = [
                m for m in (data.get("memos") or [])
                if isinstance(m, dict)
                and str(m.get("content", "")).strip()
                and "ここにミーボに覚えておいてほしいこと" not in str(m.get("content", ""))
            ]
            _sheets_memos_cache = memos
            _sheets_memos_ts = now
    except Exception as e:
        log.debug("Sheets cloud memos fetch skipped: %s", e)
    return list(_sheets_memos_cache)


def _filter_cloud_stale_history(history: list[dict], memos: list[dict]) -> list[dict]:
    """クラウド会話履歴から、最新のスプレッドシート記憶メモと矛盾する古い発話を除外する。"""
    if not memos:
        return list(history)
    pairs: list[tuple[list[str], str]] = []
    for m in memos:
        c = str(m.get("content", "")).strip()
        for sep in ("は", "：", ":"):
            idx = c.find(sep)
            if 1 <= idx < len(c) - 1:
                subj = re.sub(r"^(僕の|私の|俺の|たいちの|たいちと)", "", c[:idx].strip()).strip()
                val = c[idx + 1 :].strip().rstrip("。！!だよです")
                toks = [t for t in re.findall(r"[一-龯ァ-ヾA-Za-z0-9]{2,}|[ぁ-ん]{3,}", subj) if len(t) >= 2]
                if toks and val:
                    pairs.append((toks, val))
                break
    if not pairs:
        return list(history)
    out = []
    for h in history:
        txt = str(h.get("text", ""))
        stale = False
        for toks, val in pairs:
            hits = sum(1 for tok in toks if tok in txt)
            if ((hits == len(toks)) or (len(toks) >= 2 and hits >= 2)) and (val not in txt):
                stale = True
                break
        if not stale:
            out.append(h)
    return out


async def push_sheets_turn(client: httpx.AsyncClient, user_text: str, reply_text: str) -> None:
    if not SHEETS_WEBAPP_URL:
        return
    try:
        now_str = datetime.datetime.now(JST).strftime("%Y-%m-%d %H:%M:%S")
        rows = [
            {"timestamp": now_str, "session_id": "cloud", "role": USER_NAME, "content": user_text},
            {"timestamp": now_str, "session_id": "cloud", "role": "meebo", "content": reply_text},
        ]
        await client.post(
            SHEETS_WEBAPP_URL,
            json={"action": "append_chat", "rows": rows},
            timeout=6.0,
            follow_redirects=True,
        )
    except Exception as e:
        log.debug("Sheets cloud sync skipped: %s", e)


# ── FastAPI アプリ & セキュリティミドルウェア ──
app = FastAPI(title="Meebo 24/7 Cloud Server", docs_url=None, redoc_url=None, openapi_url=None)
sec_guard = SecurityGuard()
cloud_scheduler = MeeboScheduler(db_path="/tmp/meebo_cloud_scheduler.db")
http_client = httpx.AsyncClient(timeout=15.0)
active_ws_lock = asyncio.Lock()
active_ws: Optional[WebSocket] = None


@app.middleware("http")
async def cloud_security_middleware(request: Request, call_next):
    # ヘルスチェック・最小ステータスUIのみ許可 (Hugging Face Spaces / Render / UptimeRobot 向け、内部情報ゼロ)
    if request.url.path in ("/", "/healthz") or request.url.path.startswith("/ui"):
        resp = await call_next(request)
        apply_security_headers(resp.headers, is_https=True)
        return resp

    # 本番環境で HTTPS 強制 (リバースプロキシの X-Forwarded-Proto を検証)
    proto = (request.headers.get("x-forwarded-proto") or request.url.scheme).lower()
    if ENFORCE_HTTPS and proto != "https" and (request.client and request.client.host not in ("127.0.0.1", "::1")):
        resp = JSONResponse({"detail": "HTTPS required"}, status_code=426)
        apply_security_headers(resp.headers, is_https=True)
        return resp

    client_ip = get_client_ip(request.headers, request.client.host if request.client else None)
    allowed, reason = sec_guard.check_http_rate(client_ip)
    if not allowed:
        resp = JSONResponse({"detail": reason}, status_code=429)
        apply_security_headers(resp.headers, is_https=True)
        return resp

    if not AUTH_TOKEN:
        resp = JSONResponse({"detail": "Server auth token not configured"}, status_code=503)
        apply_security_headers(resp.headers, is_https=True)
        return resp

    tok = request.query_params.get("token") or request.headers.get("x-meebo-token")
    if not constant_time_token_match(tok, AUTH_TOKEN):
        banned = sec_guard.record_auth_failure(client_ip)
        resp = JSONResponse({"detail": "Unauthorized"}, status_code=429 if banned else 403)
        apply_security_headers(resp.headers, is_https=True)
        return resp

    sec_guard.record_auth_success(client_ip)
    resp = await call_next(request)
    apply_security_headers(resp.headers, is_https=True)
    return resp


@app.on_event("startup")
async def _startup_warmup():
    asyncio.create_task(asyncio.to_thread(vv_tts.init_sync))


@app.api_route("/", methods=["GET", "HEAD"])
@app.api_route("/healthz", methods=["GET", "HEAD"])
def healthz():
    return {"status": "ok"}


@app.get("/api/cloud/status")
def cloud_status():
    return {
        "status": "ok",
        "mode": "24/7_cloud",
        "core_s3_connected": active_ws is not None,
        "gemini_configured": bool(GEMINI_API_KEY),
        "gemini_key_len": len(GEMINI_API_KEY),
        "gemini_model": GEMINI_MODEL,
        "last_gemini_error": _last_gemini_error,
        "last_stt_result": _last_stt_result,
        "tts_engine": vv_tts.engine_name,
        "voicevox_bench_sec": vv_tts._bench_sec,
        "speaker_id": VOICEVOX_SPEAKER_ID,
        "sheets_configured": bool(SHEETS_WEBAPP_URL),
        "security": sec_guard.get_stats(),
    }


@app.websocket("/ws/meebo")
async def ws_meebo_cloud(websocket: WebSocket):
    global active_ws
    client_ip = get_client_ip(websocket.headers, websocket.client.host if websocket.client else None)

    if not AUTH_TOKEN:
        log.error("MEEBO_AUTH_TOKEN is unset — refusing WebSocket connection (fail-closed)")
        await websocket.close(code=4503)
        return

    allowed, reason = sec_guard.check_ws_rate(client_ip)
    if not allowed:
        log.warning("Cloud WS rate-limit/ban (%s): %s", client_ip, reason)
        await websocket.close(code=4429)
        return

    tok = websocket.query_params.get("token") or websocket.headers.get("x-meebo-token")
    if not constant_time_token_match(tok, AUTH_TOKEN):
        sec_guard.record_auth_failure(client_ip)
        log.warning("Rejected unauthorized Cloud WS from %s", client_ip)
        await websocket.close(code=4403)
        return
    sec_guard.record_auth_success(client_ip)

    # 同時接続数を 1 台に制限 (接続枯渇 DoS 対策: 新しい正規 CoreS3 が来たら古い接続を閉じる)
    async with active_ws_lock:
        if active_ws is not None:
            try:
                await active_ws.close(code=4000)
            except Exception:
                pass
        await websocket.accept()
        active_ws = websocket

    log.info("CoreS3 connected to 24/7 Cloud Server from %s", client_ip)
    ws_tx_lock = asyncio.Lock()
    frame_limiter = WsFrameLimiter()
    vad = LightweightSpeechVAD()
    games = GameManager()
    history: list[dict] = []
    telemetry: dict = {}
    sleeping = False
    is_busy = False
    last_speak_end_ts = 0.0
    audio_buf = bytearray()
    receiving_audio = False

    async def send_json(data: dict):
        async with ws_tx_lock:
            await websocket.send_text(json.dumps(data, ensure_ascii=False))

    async def send_pcm_stream(pcm: bytes):
        if not pcm:
            return
        bps = TTS_SAMPLE_RATE * 2
        burst_limit = int(bps * 1.5)
        for offset in range(0, len(pcm), PCM_STREAM_CHUNK):
            chunk = pcm[offset : offset + PCM_STREAM_CHUNK]
            async with ws_tx_lock:
                await websocket.send_bytes(bytes([PKT_AUDIO_DOWN]) + chunk)
            await asyncio.sleep(0.004 if offset < burst_limit else 0.012)

    async def speak(text: str, emotion: str = "normal", mood: str = "normal", scene: str = "none"):
        nonlocal is_busy, last_speak_end_ts
        is_busy = True
        try:
            pcm = await synthesize_cloud_pcm24k(text)
            if not pcm:
                await send_json({"type": "status", "state": "idle", "text": ""})
                return
            dur_ms = int(len(pcm) / (TTS_SAMPLE_RATE * 2) * 1000)
            payload = {
                "type": "speech_start",
                "text": text,
                "emotion": emotion,
                "mood": mood,
                "sample_rate": TTS_SAMPLE_RATE,
                "duration_ms": dur_ms,
            }
            if scene and scene != "none":
                payload["scene"] = scene
            await send_json(payload)
            await send_pcm_stream(pcm)
            await send_json({"type": "speech_end"})
        finally:
            is_busy = False
            last_speak_end_ts = time.time()
            vad.reset()

    async def deliver_cloud_announcement(text: str, chime_kind: str = "alarm", job_id: Optional[int] = None) -> bool:
        nonlocal is_busy, last_speak_end_ts
        waited = 0.0
        while is_busy and waited < 10.0:
            await asyncio.sleep(0.25)
            waited += 0.25
        is_busy = True
        try:
            chime_pcm = await asyncio.to_thread(synthesize_chime_pcm16, chime_kind, TTS_SAMPLE_RATE)
            voice_pcm = b""
            try:
                voice_pcm = await synthesize_cloud_pcm24k(text)
            except Exception as e:
                log.warning("Cloud scheduler TTS fallback to chime-only: %s", e)
            full_pcm = chime_pcm + (voice_pcm or b"")
            if not full_pcm:
                return False
            dur_ms = int(len(full_pcm) / (TTS_SAMPLE_RATE * 2) * 1000)
            payload = {
                "type": "speech_start",
                "text": text,
                "emotion": "happy",
                "mood": "happy",
                "sample_rate": TTS_SAMPLE_RATE,
                "duration_ms": dur_ms,
            }
            if chime_kind != "hourly":
                payload["scene"] = "celebrate"
            await send_json(payload)
            await send_pcm_stream(full_pcm)
            await send_json({"type": "speech_end"})
            if job_id is not None:
                await send_json({"type": "schedule_ack", "id": int(job_id)})
            return True
        except Exception as e:
            log.warning("Cloud deliver_cloud_announcement failed: %s", e)
            return False
        finally:
            is_busy = False
            last_speak_end_ts = time.time()
            vad.reset()

    async def _cloud_sched_loop():
        while True:
            try:
                await asyncio.sleep(0.5)
                now_ts = int(time.time())
                due_jobs = await asyncio.to_thread(cloud_scheduler.get_due_jobs, now_ts)
                for job in due_jobs:
                    msg = cloud_scheduler.build_announcement_text(job, user_name=USER_NAME)
                    ok = await deliver_cloud_announcement(
                        msg, chime_kind=job.get("kind", "alarm"), job_id=int(job["id"])
                    )
                    if ok:
                        await asyncio.to_thread(cloud_scheduler.mark_job_delivered, int(job["id"]), int(time.time()))
                        await send_json(cloud_scheduler.get_sync_payload())
                    else:
                        break
                hourly = await asyncio.to_thread(cloud_scheduler.check_hourly_chime, now_ts, sleeping)
                if hourly:
                    ckey, cmsg = hourly
                    if await deliver_cloud_announcement(cmsg, chime_kind="hourly"):
                        await asyncio.to_thread(cloud_scheduler.mark_hourly_chime_delivered, ckey)
            except asyncio.CancelledError:
                raise
            except Exception as e:
                log.warning("Cloud scheduler loop error (isolated): %s", e)
                await asyncio.sleep(1.0)

    async def handle_audio(pcm: bytes):
        nonlocal sleeping, is_busy
        is_busy = True
        try:
            await send_json({"type": "status", "state": "thinking", "text": "考え中..."})
            transcript = await gemini_transcribe_pcm16(http_client, pcm)
            log.info("Cloud STT: %r", transcript)
            if not transcript:
                await send_json({"type": "status", "state": "idle", "text": ""})
                return

            if is_sleep_cmd(transcript):
                msg = f"おやすみ、{USER_NAME}！起きるときは画面を長押ししてね！"
                await speak(msg, emotion="normal", mood="normal")
                sleeping = True
                await send_json({"type": "sleep", "sleeping": True})
                asyncio.create_task(push_sheets_turn(http_client, transcript, msg))
                return

            # 確定判定ゲーム (じゃんけん / あっち向いてホイ / しりとり)
            was_jui = games.is_janken_ui_active()
            gres = await games.handle_turn(
                transcript,
                user_name=USER_NAME,
                reading_fn=lambda w: gemini_reading(http_client, w),
            )
            now_jui = games.is_janken_ui_active()
            if now_jui != was_jui or gres.meebo_hand:
                await send_json({
                    "type": "janken_ui",
                    "active": now_jui,
                    "meebo_hand": gres.meebo_hand,
                    "result": gres.janken_result,
                })
            if gres.handled:
                await speak(gres.reply, emotion=gres.emotion, mood=gres.mood, scene=gres.scene or "none")
                if now_jui:
                    await send_json({
                        "type": "janken_ui",
                        "active": True,
                        "meebo_hand": gres.meebo_hand,
                        "result": gres.janken_result,
                    })
                asyncio.create_task(push_sheets_turn(http_client, transcript, gres.reply))
                return

            # 高堅牢タイマー・ストップウォッチ・時報・アラーム・ボイスリマインダー (CoreS3 NVS へ即時同期)
            sres = await asyncio.to_thread(cloud_scheduler.handle_voice_command, transcript, USER_NAME)
            if sres.handled:
                if sres.sync_needed:
                    await send_json(cloud_scheduler.get_sync_payload())
                await speak(sres.reply, emotion=sres.mood, mood=sres.mood, scene=sres.scene)
                asyncio.create_task(push_sheets_turn(http_client, transcript, sres.reply))
                return

            # 直接的な日時・曜日質問（「明日の曜日は？」「今日何日？」等）は 0ms・計算ミスゼロで確定応答
            t_dt = transcript.replace(" ", "").replace("　", "")
            if not any(k in t_dt for k in ("誕生日", "記念日", "天気", "気温", "雨", "タイマー", "アラーム", "覚えて", "リマイン")):
                now_jst_q = datetime.datetime.now(JST)
                direct_dt_reply = ""
                if any(k in t_dt for k in ("今何時", "いま何時", "今なんじ", "現在時刻", "今の時間", "何時ですか", "何時？", "何時?")):
                    if not any(k in t_dt for k in ("アラーム", "起き", "寝", "から", "まで")):
                        direct_dt_reply = f"いまは{now_jst_q.hour}時{now_jst_q.minute}分だよ！"
                elif any(k in t_dt for k in ("何曜日", "なんようび", "曜日", "何日", "なんにち", "日付")):
                    is_wd = any(k in t_dt for k in ("何曜日", "なんようび", "曜日"))
                    is_dd = any(k in t_dt for k in ("何日", "なんにち", "日付"))
                    if any(k in t_dt for k in ("一昨日", "おととい")):
                        off, lbl, tense = -2, "一昨日", "だったよ"
                    elif any(k in t_dt for k in ("昨日", "きのう")):
                        off, lbl, tense = -1, "昨日", "だったよ"
                    elif any(k in t_dt for k in ("明後日", "あさって")):
                        off, lbl, tense = 2, "明後日", "だよ"
                    elif any(k in t_dt for k in ("明日", "あした", "あす")):
                        off, lbl, tense = 1, "明日", "だよ"
                    else:
                        off, lbl, tense = 0, "今日", "だよ"
                    tgt = now_jst_q + datetime.timedelta(days=off)
                    wd_full = f"{WEEKDAYS_JA[tgt.weekday()]}曜日"
                    if is_wd and not is_dd:
                        direct_dt_reply = f"{lbl}（{tgt.month}月{tgt.day}日）は{wd_full}{tense}！"
                    else:
                        direct_dt_reply = f"{lbl}は{tgt.month}月{tgt.day}日の{wd_full}{tense}！"
                if direct_dt_reply:
                    await speak(direct_dt_reply, emotion="normal", mood="normal")
                    asyncio.create_task(push_sheets_turn(http_client, transcript, direct_dt_reply))
                    return

            await send_json({"type": "status", "state": "thinking", "text": "考え中..."})
            now_jst = datetime.datetime.now(JST)
            yest_jst = now_jst - datetime.timedelta(days=1)
            tom_jst  = now_jst + datetime.timedelta(days=1)
            dat_jst  = now_jst + datetime.timedelta(days=2)
            ctx_lines = [
                f"現在日時(日本時間): {now_jst.year}年{now_jst.month}月{now_jst.day}日({WEEKDAYS_JA[now_jst.weekday()]}曜日) {now_jst.hour}時{now_jst.minute:02d}分",
                (
                    f"前後の日付と曜日(厳守): "
                    f"昨日={yest_jst.month}月{yest_jst.day}日({WEEKDAYS_JA[yest_jst.weekday()]}曜日) / "
                    f"今日={now_jst.month}月{now_jst.day}日({WEEKDAYS_JA[now_jst.weekday()]}曜日) / "
                    f"明日={tom_jst.month}月{tom_jst.day}日({WEEKDAYS_JA[tom_jst.weekday()]}曜日) / "
                    f"明後日={dat_jst.month}月{dat_jst.day}日({WEEKDAYS_JA[dat_jst.weekday()]}曜日)"
                ),
                "接続先: 24時間クラウドサーバー (PC電源OFFでも動作中)",
            ]
            if telemetry:
                if telemetry.get("battery_pct", -1) >= 0:
                    ctx_lines.append(f"本体バッテリー残量: {telemetry['battery_pct']}% ({'充電中' if telemetry.get('charging') else 'バッテリー駆動'})")
                if telemetry.get("ssid"):
                    ctx_lines.append(f"Wi-Fi SSID: {telemetry['ssid']}")
            weather_info: dict = {}
            if any(k in transcript for k in ("天気", "気温", "雨", "傘", "晴れ", "くもり", "曇り", "雪", "降水", "明日", "明後日")):
                w, weather_info = await fetch_tokyo_weather(http_client)
                if w:
                    ctx_lines.append(w)

            is_memo_q = any(k in transcript for k in ("名前", "なまえ", "誕生日", "記念日", "弟", "彼女", "彼氏", "家族", "覚えて", "誰", "いつ"))
            memos = await fetch_sheets_memos(http_client, force=is_memo_q)
            if memos:
                ctx_lines.append(
                    "# 【最優先・最新の確定記憶（スプレッドシート記憶メモ）】\n"
                    "※過去の会話と矛盾する場合は必ずこちらを正とし、名前や日付は省略せず正確にそのまま答えること！"
                )
                for m in memos[-30:]:
                    ctx_lines.append(f"- [{m.get('category', 'メモ')}] {m.get('content', '')}")

            clean_history = _filter_cloud_stale_history(history, memos)
            reply = await gemini_chat(http_client, transcript, clean_history, "\n".join(ctx_lines))
            history.append({"role": "user", "text": transcript})
            history.append({"role": "assistant", "text": reply})
            if len(history) > 20:
                del history[:-20]

            scene = detect_cloud_scene(transcript, reply, weather_info=weather_info)
            mood = "happy" if any(k in reply for k in ("うれし", "ありがと", "やった", "楽し", "おめでとう")) else "normal"
            await speak(reply, emotion=mood, mood=mood, scene=scene)
            asyncio.create_task(push_sheets_turn(http_client, transcript, reply))
        except Exception as e:
            log.exception("Cloud pipeline error: %s", e)
            await send_json({"type": "error", "message": "クラウド通信エラーだよ"})
        finally:
            is_busy = False

    sched_task = asyncio.create_task(_cloud_sched_loop())
    try:
        await send_json({
            "type": "welcome",
            "robot_name": ROBOT_NAME,
            "user_name": USER_NAME,
            "via": "CLOUD(WSS)",
            "unix_ts": int(time.time()),
            "registered_faces": 0,
        })
        if cloud_scheduler.list_pending() or cloud_scheduler.is_hourly_chime_enabled() or cloud_scheduler.get_stopwatch()["running"]:
            await send_json(cloud_scheduler.get_sync_payload())
        while True:
            msg = await websocket.receive()
            if msg["type"] == "websocket.disconnect":
                break

            if "text" in msg and msg["text"] is not None:
                ok_f, f_err = frame_limiter.allow_frame(len(msg["text"].encode("utf-8")), is_binary=False)
                if not ok_f:
                    log.warning("Cloud WS text guard (%s): %s", client_ip, f_err)
                    await websocket.close(code=1009)
                    break
                try:
                    data = json.loads(msg["text"])
                except Exception:
                    continue
                mtype = data.get("type")
                if mtype == "telemetry":
                    telemetry = data
                    if "sleeping" in data:
                        sleeping = bool(data.get("sleeping"))
                elif mtype == "sleep":
                    was_sl = sleeping
                    sleeping = bool(data.get("sleeping"))
                    if was_sl and not sleeping and not is_busy:
                        asyncio.create_task(speak("ふぁ〜、よく寝たよ！おはよう！", emotion="happy", mood="happy"))
                elif mtype == "petted":
                    if not sleeping and not is_busy:
                        line = random.choice([
                            f"えへへ、なでなで気持ちいいよ、{USER_NAME}！",
                            f"わぁい、なでてくれてありがとう、{USER_NAME}！",
                            "くすぐったいよ〜、えへへ！",
                        ])
                        asyncio.create_task(speak(line, emotion="happy", mood="happy"))
                elif mtype == "speech_start":
                    audio_buf.clear()
                    receiving_audio = True
                elif mtype == "speech_end":
                    receiving_audio = False
                    pcm = bytes(audio_buf)
                    audio_buf.clear()
                    if len(pcm) >= 6400 and not is_busy:
                        asyncio.create_task(handle_audio(pcm))
                elif mtype == "janken_choice":
                    hand = str(data.get("hand") or "").strip().lower()
                    gres = games.handle_janken_choice(hand, user_name=USER_NAME)
                    await send_json({
                        "type": "janken_ui",
                        "active": games.is_janken_ui_active(),
                        "meebo_hand": gres.meebo_hand,
                        "result": gres.janken_result,
                    })
                    if gres.handled and not is_busy:
                        asyncio.create_task(speak(gres.reply, emotion=gres.emotion, mood=gres.mood, scene=gres.scene or "none"))
                        asyncio.create_task(push_sheets_turn(http_client, f"じゃんけん({hand})", gres.reply))
                elif mtype == "ping":
                    await send_json({"type": "pong"})
                elif mtype == "schedule_offline_fired":
                    jid = data.get("id")
                    if isinstance(jid, int) and jid > 0:
                        await asyncio.to_thread(cloud_scheduler.mark_job_delivered, jid, int(time.time()))
                        await send_json(cloud_scheduler.get_sync_payload())

            elif "bytes" in msg and msg["bytes"] is not None:
                raw = msg["bytes"]
                ok_f, f_err = frame_limiter.allow_frame(len(raw), is_binary=True)
                if not ok_f:
                    log.warning("Cloud WS binary guard (%s): %s", client_ip, f_err)
                    await websocket.close(code=1009)
                    break
                if len(raw) < 2:
                    continue
                pkt_type, payload = raw[0], raw[1:]
                if pkt_type == PKT_AUDIO_UP and receiving_audio and len(audio_buf) < 16000 * 2 * 10:
                    audio_buf.extend(payload)
                elif pkt_type == PKT_AUDIO_STREAM:
                    if sleeping or is_busy or receiving_audio or (time.time() - last_speak_end_ts) < 0.75:
                        continue
                    for ev_name, ev_pcm in vad.process_pcm16(payload):
                        if ev_name == "speech_start":
                            await send_json({"type": "status", "state": "listening", "text": "きいてるよ..."})
                        elif ev_name == "speech_cancel":
                            await send_json({"type": "status", "state": "idle", "text": ""})
                        elif ev_name == "speech_end" and ev_pcm:
                            asyncio.create_task(handle_audio(ev_pcm))
                            break
    except WebSocketDisconnect:
        log.info("CoreS3 disconnected from Cloud Server")
    except Exception as e:
        log.warning("Cloud WS error: %s", e)
    finally:
        sched_task.cancel()
        async with active_ws_lock:
            if active_ws is websocket:
                active_ws = None


# Hugging Face ZeroGPU (Free) Space 用: gr.mount_gradio_app で ZeroGPUMiddleware & startup_report を自動登録
if spaces is not None:
    @spaces.GPU
    def _hf_zerogpu_ready(msg: str = "ok") -> str:
        return f"Meebo Cloud Ready: {msg}"

    try:
        import gradio as gr  # type: ignore

        with gr.Blocks(title="Meebo Cloud Server") as _gradio_ui:
            gr.Markdown("## Meebo 24/7 Cloud Server (VOICEVOX Zundamon)")
            _inp = gr.Textbox(value="ok", visible=False)
            _out = gr.Textbox(label="Status", value="Running")
            _btn = gr.Button("Check")
            _btn.click(fn=_hf_zerogpu_ready, inputs=_inp, outputs=_out)

        app = gr.mount_gradio_app(app, _gradio_ui, path="/ui")
        log.info("Mounted Gradio UI at /ui for Hugging Face ZeroGPU startup handshake")
    except Exception as _gr_err:
        log.warning("Gradio mount skipped: %s", _gr_err)


if __name__ == "__main__":
    import uvicorn

    port = int(os.environ.get("PORT", "7860"))
    uvicorn.run(
        app,
        host="0.0.0.0",
        port=port,
        proxy_headers=True,
        forwarded_allow_ips="*",
        ws_max_size=262144,
    )
