# cloud_server/app.py — ミーボ (Meebo) 24時間稼働クラウドサーバー (PC電源OFF対応)
# Render 無料枠 / Google Cloud Run 無料枠 / Docker どこでも稼働。
# セキュリティ対策:
#   - 暗号化通信 (WSS/HTTPS 強制, HSTS & セキュリティヘッダー付与)
#   - 定数時間トークン認証 (未設定時はフェイルクローズで完全拒否)
#   - DDoS 対策 (Cloudflare CF-Connecting-IP 対応スライディングウィンドウ レート制限)
#   - 不正アクセス自動遮断 (5回認証失敗で15分IP自動BAN + WSフレームサイズ/速度上限 + 同時接続1台制限)
from __future__ import annotations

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
import threading
import time
import wave
from collections import OrderedDict, deque
from typing import Optional

import edge_tts
import httpx
import numpy as np
from fastapi import FastAPI, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse

from games import GameManager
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
GEMINI_API_KEY = os.environ.get("GEMINI_API_KEY", "").strip()
GEMINI_MODEL = os.environ.get("GEMINI_MODEL", "gemini-3.5-flash").strip()
ROBOT_NAME = os.environ.get("ROBOT_NAME", "ミーボ").strip()
USER_NAME = os.environ.get("USER_NAME", "たいち").strip()
SHEETS_WEBAPP_URL = os.environ.get("SHEETS_WEBAPP_URL", "").strip()
ENFORCE_HTTPS = os.environ.get("ENFORCE_HTTPS", "1").strip() == "1"
TTS_VOICE = os.environ.get("MEEBO_EDGE_VOICE", "ja-JP-NanamiNeural").strip()
VOICEVOX_DIR = os.environ.get("VOICEVOX_DIR", "/opt/voicevox").strip()
VOICEVOX_SPEAKER_ID = int(os.environ.get("MEEBO_SPEAKER_ID", "3"))  # 3 = ずんだもん（ノーマル）
VOICEVOX_SPEECH_SPEED = float(os.environ.get("MEEBO_SPEECH_SPEED", "0.90"))
VOICEVOX_THREADS = int(os.environ.get("VOICEVOX_THREADS", "2"))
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
    """512MB 無料クラウドコンテナ向けの超軽量ハンズフリー音声検知器 (numpy のみ)。"""

    def __init__(self, sample_rate: int = 16000):
        self.sr = sample_rate
        self.noise_rms = 0.012
        self.in_speech = False
        self.speech_buf = bytearray()
        self.preroll: deque[bytes] = deque(maxlen=8)
        self.voiced_frames = 0
        self.silence_frames = 0
        self.speech_start_ts = 0.0

    def reset(self):
        self.in_speech = False
        self.speech_buf.clear()
        self.voiced_frames = 0
        self.silence_frames = 0

    def process_pcm16(self, pcm_bytes: bytes) -> list[tuple[str, Optional[bytes]]]:
        events: list[tuple[str, Optional[bytes]]] = []
        if len(pcm_bytes) < 64:
            return events
        samples = np.frombuffer(pcm_bytes, dtype=np.int16).astype(np.float32) / 32768.0
        rms = float(np.sqrt(np.mean(samples * samples)))
        # 簡易ハイパス (直流・低周波風切り音除去)
        diff = np.diff(samples)
        hp_rms = float(np.sqrt(np.mean(diff * diff))) if len(diff) else rms

        thresh = max(0.018, min(0.045, self.noise_rms * 2.4))
        is_voice = rms >= thresh and hp_rms >= thresh * 0.35

        if not self.in_speech:
            self.preroll.append(pcm_bytes)
            if is_voice:
                self.voiced_frames += 1
                if self.voiced_frames >= 3:
                    self.in_speech = True
                    self.speech_buf.clear()
                    for p in self.preroll:
                        self.speech_buf.extend(p)
                    self.silence_frames = 0
                    self.speech_start_ts = time.time()
                    events.append(("speech_start", None))
            else:
                self.voiced_frames = 0
                self.noise_rms = min(0.025, 0.96 * self.noise_rms + 0.04 * rms)
        else:
            self.speech_buf.extend(pcm_bytes)
            if is_voice:
                self.silence_frames = 0
            else:
                self.silence_frames += 1
            elapsed = time.time() - self.speech_start_ts
            if self.silence_frames >= 18 or elapsed >= 9.0:
                audio = bytes(self.speech_buf)
                self.reset()
                if len(audio) >= 9600:  # >= 0.3s
                    events.append(("speech_end", audio))
                else:
                    events.append(("speech_cancel", None))
        return events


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


async def gemini_transcribe_pcm16(client: httpx.AsyncClient, pcm: bytes) -> str:
    """Gemini (デフォルト: gemini-3.5-flash) で 16kHz PCM 音声を高速高精度に日本語文字起こしする。"""
    if not GEMINI_API_KEY:
        return ""
    wav_b64 = base64.b64encode(pcm16_to_wav(pcm, 16000)).decode("ascii")
    url = f"https://generativelanguage.googleapis.com/v1beta/models/{GEMINI_MODEL}:generateContent"
    gen_cfg: dict = {"temperature": 0.0, "maxOutputTokens": 128}
    tc = _gemini_thinking_config(GEMINI_MODEL)
    if tc:
        gen_cfg["thinkingConfig"] = tc
    payload = {
        "contents": [{
            "parts": [
                {"text": "次の日本語音声をそのまま正確に文字起こししてください。発話テキストのみ出力し、無音・雑音のみの場合は空文字を返してください。"},
                {"inline_data": {"mime_type": "audio/wav", "data": wav_b64}},
            ]
        }],
        "generationConfig": gen_cfg,
    }
    try:
        r = await client.post(url, params={"key": GEMINI_API_KEY}, json=payload, timeout=15.0)
        r.raise_for_status()
        return _extract_gemini_text(r.json()).strip("「」\"' ")
    except Exception as e:
        log.error("Gemini STT error: %s", e)
        return ""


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

    url = f"https://generativelanguage.googleapis.com/v1beta/models/{GEMINI_MODEL}:generateContent"
    gen_cfg: dict = {"temperature": 0.7, "maxOutputTokens": 256}
    tc = _gemini_thinking_config(GEMINI_MODEL)
    if tc:
        gen_cfg["thinkingConfig"] = tc
    payload = {
        "system_instruction": {"parts": [{"text": sys_prompt}]},
        "contents": contents,
        "generationConfig": gen_cfg,
    }
    try:
        r = await client.post(url, params={"key": GEMINI_API_KEY}, json=payload, timeout=15.0)
        r.raise_for_status()
        out = _extract_gemini_text(r.json())
        return out or "えへへ、もう一回話しかけてね！"
    except Exception as e:
        log.error("Gemini chat error: %s", e)
        return "ちょっと頭がぼーっとしちゃった、もう一回話しかけてね！"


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
    """自宅 GPU サーバーと完全同一の VOICEVOX ずんだもん (speaker=3, speed=0.90, 24kHz) 合成器。"""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._synth = None
        self._init_done = False
        self._error: Optional[str] = None
        self._cache: OrderedDict[str, bytes] = OrderedDict()
        self._cache_max = 32

    def init_sync(self) -> bool:
        with self._lock:
            if self._init_done:
                return self._synth is not None
            self._init_done = True
            try:
                from voicevox_core.blocking import Onnxruntime, OpenJtalk, Synthesizer, VoiceModelFile

                ort_cands = sorted(glob.glob(f"{VOICEVOX_DIR}/ort/lib/libvoicevox_onnxruntime.so*"))
                dict_cands = sorted(glob.glob(f"{VOICEVOX_DIR}/dict/open_jtalk_dic*"))
                vvm_path = os.path.join(VOICEVOX_DIR, "models", "0.vvm")
                if not ort_cands or not dict_cands or not os.path.exists(vvm_path):
                    self._error = f"assets missing in {VOICEVOX_DIR}"
                    log.warning("VOICEVOX Core disabled (%s) — will use Edge-TTS fallback", self._error)
                    return False

                t0 = time.perf_counter()
                ort = Onnxruntime.load_once(filename=ort_cands[-1])
                ojt = OpenJtalk(dict_cands[0])
                synth = Synthesizer(ort, ojt, cpu_num_threads=VOICEVOX_THREADS)
                with VoiceModelFile.open(vvm_path) as vm:
                    synth.load_voice_model(vm)
                self._synth = synth
                log.info(
                    "VOICEVOX Core Zundamon ready! speaker=%d speed=%.2f init=%.2fs",
                    VOICEVOX_SPEAKER_ID,
                    VOICEVOX_SPEECH_SPEED,
                    time.perf_counter() - t0,
                )
                return True
            except Exception as e:
                self._error = str(e)
                log.warning("VOICEVOX Core init failed (%s) — falling back to Edge-TTS", e)
                return False

    @property
    def ready(self) -> bool:
        return self._synth is not None

    def synthesize_pcm24k_sync(self, text: str) -> bytes:
        clean = (text or "").strip()
        if not clean:
            return b""
        if not self._init_done:
            self.init_sync()
        if self._synth is None:
            return b""

        with self._lock:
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
    """VOICEVOX Core ずんだもん (speaker=3, 24kHz) を最優先で合成。失敗時のみ Edge-TTS -> gTTS へフォールバック。"""
    clean = (text or "").strip()
    if not clean:
        return b""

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


def detect_cloud_scene(text: str) -> str:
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
    if any(k in text for k in ("雨", "傘")):
        return "rain"
    if any(k in text for k in ("快晴", "晴れ", "いい天気")):
        return "sunny"
    if any(k in text for k in ("夜空", "星", "おやすみ")):
        return "night"
    return "none"


def is_sleep_cmd(text: str) -> bool:
    return any(k in text for k in ("おやすみモード", "お休みモード", "寝てて", "静かにして", "仕事するから"))


async def fetch_tokyo_weather(client: httpx.AsyncClient) -> str:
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
        for i, lbl in enumerate(labels):
            if i < len(codes):
                d_str = dates[i] if i < len(dates) else ""
                parts.append(
                    f"{lbl}({d_str}): {WMO_JA.get(codes[i], 'くもり')} "
                    f"最高{tmax[i]}度/最低{tmin[i]}度 降水確率{pprob[i]}%"
                )
        return " / ".join(parts)
    except Exception:
        return ""


async def push_sheets_turn(client: httpx.AsyncClient, user_text: str, reply_text: str) -> None:
    if not SHEETS_WEBAPP_URL:
        return
    try:
        await client.post(
            SHEETS_WEBAPP_URL,
            json={"action": "append_turn", "session_id": 0, "user": user_text, "assistant": reply_text, "speaker": USER_NAME},
            timeout=6.0,
            follow_redirects=True,
        )
    except Exception as e:
        log.debug("Sheets cloud sync skipped: %s", e)


# ── FastAPI アプリ & セキュリティミドルウェア ──
app = FastAPI(title="Meebo 24/7 Cloud Server", docs_url=None, redoc_url=None, openapi_url=None)
sec_guard = SecurityGuard()
http_client = httpx.AsyncClient(timeout=15.0)
active_ws_lock = asyncio.Lock()
active_ws: Optional[WebSocket] = None


@app.middleware("http")
async def cloud_security_middleware(request: Request, call_next):
    # ヘルスチェックのみ最小レスポンス許可 (内部情報ゼロ)
    if request.url.path == "/healthz":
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
        "gemini_model": GEMINI_MODEL,
        "tts_engine": "voicevox_zundamon" if vv_tts.ready else "edge_tts_fallback",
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

            await send_json({"type": "status", "state": "thinking", "text": "考え中..."})
            now_jst = datetime.datetime.now(JST)
            ctx_lines = [
                f"現在日時(日本時間): {now_jst.year}年{now_jst.month}月{now_jst.day}日({WEEKDAYS_JA[now_jst.weekday()]}) {now_jst.hour}時{now_jst.minute:02d}分",
                "接続先: 24時間クラウドサーバー (PC電源OFFでも動作中)",
            ]
            if telemetry:
                if telemetry.get("battery_pct", -1) >= 0:
                    ctx_lines.append(f"本体バッテリー残量: {telemetry['battery_pct']}% ({'充電中' if telemetry.get('charging') else 'バッテリー駆動'})")
                if telemetry.get("ssid"):
                    ctx_lines.append(f"Wi-Fi SSID: {telemetry['ssid']}")
            if any(k in transcript for k in ("天気", "気温", "雨", "傘", "晴れ", "くもり", "曇り", "雪", "降水", "明日", "明後日")):
                w = await fetch_tokyo_weather(http_client)
                if w:
                    ctx_lines.append(w)

            reply = await gemini_chat(http_client, transcript, history, "\n".join(ctx_lines))
            history.append({"role": "user", "text": transcript})
            history.append({"role": "assistant", "text": reply})
            if len(history) > 20:
                del history[:-20]

            scene = detect_cloud_scene(transcript + " " + reply)
            mood = "happy" if any(k in reply for k in ("うれし", "ありがと", "やった", "楽し", "おめでとう")) else "normal"
            await speak(reply, emotion=mood, mood=mood, scene=scene)
            asyncio.create_task(push_sheets_turn(http_client, transcript, reply))
        except Exception as e:
            log.exception("Cloud pipeline error: %s", e)
            await send_json({"type": "error", "message": "クラウド通信エラーだよ"})
        finally:
            is_busy = False

    try:
        await send_json({
            "type": "welcome",
            "robot_name": ROBOT_NAME,
            "user_name": USER_NAME,
            "via": "CLOUD(WSS)",
            "unix_ts": int(time.time()),
            "registered_faces": 0,
        })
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
        async with active_ws_lock:
            if active_ws is websocket:
                active_ws = None
