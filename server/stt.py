import gc
import io
import json
import logging
import os
import re
import threading
import time
import wave
from pathlib import Path

import httpx
import numpy as np
import speech_recognition as sr
from speech_recognition.recognizers.google import ENDPOINT as _GOOGLE_ENDPOINT
from speech_recognition.recognizers.google import OutputParser as _GoogleOutputParser
from speech_recognition.recognizers.google import create_request_builder as _create_google_rb

from config import (
    ROBOT_NAME,
    STT_COMPUTE_TYPE,
    STT_ENGINE,
    STT_FALLBACK_WHISPER,
    STT_GOOGLE_TIMEOUT,
    STT_LANGUAGE,
    STT_MODEL,
    USER_NAME,
)

log = logging.getLogger("miibo.stt")

# ── Google Speech Recognition (無料 Google Web Speech API / Keep-Alive 高速接続) ──
_google_client_lock = threading.Lock()
_google_client: httpx.Client | None = None
_google_rb = _create_google_rb(
    endpoint=_GOOGLE_ENDPOINT,
    key=None,
    language=STT_LANGUAGE,
    filter_level=0,
)
_google_url = _google_rb.build_url()
_google_parser = _GoogleOutputParser(show_all=True, with_confidence=False)


def _get_google_client() -> httpx.Client:
    global _google_client
    with _google_client_lock:
        if _google_client is None or _google_client.is_closed:
            _google_client = httpx.Client(
                timeout=STT_GOOGLE_TIMEOUT,
                limits=httpx.Limits(max_keepalive_connections=4, max_connections=8, keepalive_expiry=60.0),
            )
        return _google_client

# ── オフライン緊急フォールバック用 Whisper (起動時はロードせず VRAM 0MB) ──
_whisper_lock = threading.Lock()
_whisper_model = None
_whisper_device = None

# ── 統計情報 ──
_stats_lock = threading.Lock()
_stats = {
    "google_ok": 0,
    "google_empty": 0,
    "google_err": 0,
    "fallback_used": 0,
    "last_engine": STT_ENGINE,
    "last_ms": 0,
}

# Google 認識候補 (N-best) から優先採用したいミーボ固有語彙・コマンド語彙
_DOMAIN_BOOST_WORDS = tuple(
    w
    for w in (
        ROBOT_NAME,
        USER_NAME,
        "口笛",
        "タイマー",
        "ストップウォッチ",
        "アラーム",
        "時報",
        "おやすみモード",
        "じゃんけん",
        "あっち向いてホイ",
        "しりとり",
        "なぞなぞ",
        "きらきら星",
        "ドレミの歌",
        "かえるのうた",
        "チューリップ",
        "ぞうさん",
        "どんぐりころころ",
        "メリーさんのひつじ",
        "むすんでひらいて",
        "ちょうちょう",
        "たなばたさま",
        "ラストクリスマス",
        "粉雪",
        "ハピネス",
        "すてきなホリデイ",
        "赤鼻のトナカイ",
        "真っ赤なお鼻のトナカイ",
        "いきものがかり",
        "気まぐれロマンティック",
        "ハッピーバースデー",
        "ジングルベル",
        "きよしこの夜",
        "赤鼻のトナカイ",
        "サンタが街にやってくる",
        "あわてんぼうのサンタクロース",
        "SixTONES",
        "Snow Man",
        "YOASOBI",
        "Mrs. GREEN APPLE",
        "米津玄師",
        "Ado",
    )
    if w
)

# Whisper フォールバック時のみ使用するヒント語彙
_INITIAL_PROMPT = (
    f"{ROBOT_NAME}、{USER_NAME}、口笛、気分、バッテリー、充電、Wi-Fi、天気、気温、"
    "タイマー、ストップウォッチ、アラーム、時報、お知らせ、セットして、かけて、止めて、"
    "歯医者、病院、美容院、午前中、午後、買い物、仕事、学校、散歩、"
    "きらきら星、ドレミの歌、かえるのうた、チューリップ、ぞうさん、どんぐりころころ、"
    "メリーさんのひつじ、むすんでひらいて、ちょうちょう、たなばたさま、ハッピーバースデー、"
    "ジングルベル、きよしこの夜、赤鼻のトナカイ、サンタが街にやってくる、あわてんぼうのサンタクロース、おめでとうクリスマス、We Wish You a Merry Christmas、"
    "SixTONES、Snow Man、YOASOBI、Mrs. GREEN APPLE、米津玄師、Ado、誕生日、クリスマス、七夕、台風、お祝い、おやすみモード"
)

_CORRECTIONS_FILE = Path(__file__).parent / "stt_corrections.json"
_corrections: list = []
_dynamic_corrections: list = []
_corrections_mtime: float = 0.0

# 無音・環境音で誤生成されやすい典型ノイズを除外
_HALLUCINATION_EXACT = {
    "ご視聴ありがとうございました",
    "ご視聴ありがとうございました。",
    "チャンネル登録よろしくお願いします",
    "チャンネル登録よろしくお願いします。",
    "お疲れ様でした",
    "お疲れ様でした。",
    "字幕",
    "ん",
    "あ",
    "え",
    "。",
    "、",
}

# 日本語文字同士・数字と日本語の間の不要な半角スペースのみ除去（英語固有名詞のスペースは保持）
_RE_JA_SPACE_1 = re.compile(r"(?<=[ぁ-んァ-ヶ一-龥ー々、。！？])\s+(?=[ぁ-んァ-ヶ一-龥ー々0-9０-９])")
_RE_JA_SPACE_2 = re.compile(r"(?<=[0-9０-９])\s+(?=[ぁ-んァ-ヶ一-龥ー々])")


def _load_corrections():
    global _corrections, _corrections_mtime
    if not _CORRECTIONS_FILE.exists():
        return
    mtime = _CORRECTIONS_FILE.stat().st_mtime
    if mtime == _corrections_mtime:
        return
    with open(_CORRECTIONS_FILE, encoding="utf-8") as f:
        pairs = json.load(f)
    _corrections = [(re.compile(src), dst) for src, dst in pairs]
    _corrections_mtime = mtime
    log.info(f"STT corrections loaded: {len(_corrections)} rules")


def set_dynamic_corrections(pairs: list[tuple[str, str]]):
    """スプレッドシートの「言い間違い辞書」から同期した置換ルールを反映する。"""
    global _dynamic_corrections
    compiled = []
    for src, dst in pairs:
        src = str(src or "").strip()
        dst = str(dst or "").strip()
        if not src or not dst:
            continue
        try:
            compiled.append((re.compile(src), dst))
        except re.error:
            compiled.append((re.compile(re.escape(src)), dst))
    _dynamic_corrections = compiled


def _normalize_ja_spaces(text: str) -> str:
    text = text.strip()
    if not text:
        return ""
    text = _RE_JA_SPACE_1.sub("", text)
    text = _RE_JA_SPACE_2.sub("", text)
    return text.strip()


def _correct(text: str) -> str:
    _load_corrections()
    for pattern, replacement in _dynamic_corrections:
        text = pattern.sub(replacement, text)
    for pattern, replacement in _corrections:
        text = pattern.sub(replacement, text)
    return text


def _is_hallucination(text: str) -> bool:
    t = text.strip()
    if not t:
        return True
    if t in _HALLUCINATION_EXACT:
        return True
    if "視聴ありがとう" in t or "チャンネル登録" in t or "高評価" in t:
        return True
    return False


def _select_best_alternative(alternatives: list[dict]) -> str:
    """Google 認識の複数候補 (N-best) から、ミーボ固有語彙を考慮して最適候補を選ぶ。"""
    valid = [a for a in alternatives if isinstance(a, dict) and str(a.get("transcript", "")).strip()]
    if not valid:
        return ""

    top_text = str(valid[0]["transcript"]).strip()
    top_norm = _normalize_ja_spaces(top_text)

    def _domain_score(s: str) -> int:
        return sum(1 for w in _DOMAIN_BOOST_WORDS if w in s)

    top_score = _domain_score(top_norm)
    best_text = top_text
    best_score = top_score

    # 1位候補に固有語彙が無く、2〜5位候補に自然な長さで固有語彙が含まれる場合はそちらを優先
    for alt in valid[1:5]:
        cand = str(alt["transcript"]).strip()
        cand_norm = _normalize_ja_spaces(cand)
        if len(cand_norm) < max(2, int(len(top_norm) * 0.70)):
            continue
        sc = _domain_score(cand_norm)
        if sc > best_score:
            best_score = sc
            best_text = cand

    return best_text


def _run_google(pcm_bytes: bytes, sample_rate: int, *, timeout: float | None = None, retries: int = 2) -> tuple[str, bool]:
    """
    Google 無料音声認識 (Google Web Speech API / ja-JP) を Keep-Alive 接続で高速認識する。
    戻り値: (認識テキスト, 成功フラグ)
      - 発話が聞き取れなかった場合 (UnknownValueError) は ("", True) を返す（正常処理・ハルシネーションなし）。
      - 通信エラー・タイムアウト等の場合のみ ("", False) を返しフォールバック対象にする。
    """
    # 前後に 60ms のクリーンな無音パディングを付加して語頭・語尾の子音欠けを防ぎつつ送信サイズを最小化
    pad_bytes = b"\x00\x00" * int(sample_rate * 0.06)
    audio_data = sr.AudioData(pad_bytes + pcm_bytes + pad_bytes, sample_rate, 2)
    flac_data = _google_rb.build_data(audio_data)
    headers = _google_rb.build_headers(audio_data)
    req_timeout = timeout if timeout is not None else STT_GOOGLE_TIMEOUT

    last_err = None
    for attempt in range(max(1, retries)):
        try:
            client = _get_google_client()
            resp = client.post(_google_url, content=flac_data, headers=headers, timeout=req_timeout)
            if resp.status_code != 200:
                raise sr.RequestError(f"HTTP {resp.status_code}")
            raw = _google_parser.parse(resp.text)
            if not raw or not isinstance(raw, dict):
                with _stats_lock:
                    _stats["google_empty"] += 1
                return "", True

            alts = raw.get("alternative")
            if not alts and isinstance(raw.get("result"), list) and raw["result"]:
                alts = raw["result"][0].get("alternative")
            if not alts:
                with _stats_lock:
                    _stats["google_empty"] += 1
                return "", True

            chosen = _select_best_alternative(alts)
            with _stats_lock:
                _stats["google_ok"] += 1
            return chosen, True
        except sr.UnknownValueError:
            with _stats_lock:
                _stats["google_empty"] += 1
            return "", True
        except (httpx.HTTPError, sr.RequestError, TimeoutError, OSError) as e:
            last_err = e
            if attempt + 1 < retries:
                time.sleep(0.10)
                continue
        except Exception as e:
            last_err = e
            break

    with _stats_lock:
        _stats["google_err"] += 1
    log.warning(f"Google STT request failed: {last_err}")
    return "", False


def _ensure_whisper_loaded(prefer_cpu: bool = True):
    global _whisper_model, _whisper_device
    with _whisper_lock:
        if _whisper_model is not None:
            return _whisper_model
        from faster_whisper import WhisperModel

        candidates = (
            [("small", "cpu", "int8"), ("base", "cpu", "int8")]
            if prefer_cpu
            else [(STT_MODEL, "cuda", STT_COMPUTE_TYPE), ("small", "cpu", "int8")]
        )
        last_err = None
        for model_name, dev, ctype in candidates:
            try:
                kwargs = {"device": dev, "compute_type": ctype}
                if dev == "cpu":
                    kwargs["cpu_threads"] = max(4, min(8, os.cpu_count() or 4))
                _whisper_model = WhisperModel(model_name, **kwargs)
                _whisper_device = dev
                log.info(f"Whisper fallback loaded: model={model_name} device={dev} compute_type={ctype}")
                return _whisper_model
            except Exception as e:
                last_err = e
                log.warning(f"Whisper load failed ({model_name}/{dev}/{ctype}): {e}")
        raise RuntimeError(f"Failed to load Whisper model: {last_err}")


def _run_whisper_audio(audio_f32: np.ndarray, prefer_cpu: bool = True) -> str:
    global _whisper_model, _whisper_device
    model = _ensure_whisper_loaded(prefer_cpu=prefer_cpu)
    kwargs = dict(
        language="ja",
        beam_size=3,
        best_of=1,
        temperature=0.0,
        condition_on_previous_text=False,
        initial_prompt=_INITIAL_PROMPT,
        no_speech_threshold=0.72,
        vad_filter=True,
        vad_parameters={"threshold": 0.35, "min_silence_duration_ms": 350, "speech_pad_ms": 250},
    )
    with _whisper_lock:
        try:
            segments, _ = model.transcribe(audio_f32, **kwargs)
            kept = [
                s.text
                for s in segments
                if getattr(s, "no_speech_prob", 0.0) <= 0.78 and getattr(s, "avg_logprob", 0.0) >= -1.35
            ]
            text = "".join(kept).strip()
            if not text:
                kwargs["vad_filter"] = False
                segments, _ = model.transcribe(audio_f32, **kwargs)
                kept = [
                    s.text
                    for s in segments
                    if getattr(s, "no_speech_prob", 0.0) <= 0.78 and getattr(s, "avg_logprob", 0.0) >= -1.35
                ]
                text = "".join(kept).strip()
            return text
        except Exception as e:
            if _whisper_device == "cuda":
                log.warning(f"Whisper CUDA error ({e}) -> switching to CPU int8")
                _whisper_model = None
                gc.collect()
                return _run_whisper_audio(audio_f32, prefer_cpu=True)
            raise


def get_status() -> dict:
    with _stats_lock:
        s = dict(_stats)
    engine_label = (
        f"Google Speech Recognition ({STT_LANGUAGE})"
        if STT_ENGINE != "whisper"
        else f"faster-whisper ({STT_MODEL}/{_whisper_device or 'lazy'})"
    )
    return {
        "engine": engine_label,
        "engine_id": STT_ENGINE,
        "language": STT_LANGUAGE,
        "fallback_whisper": STT_FALLBACK_WHISPER,
        "whisper_loaded": _whisper_model is not None,
        **s,
    }


def transcribe_pcm16(pcm_bytes: bytes, sample_rate: int = 16000) -> str:
    """16kHz 16bit signed LE mono PCM を Google 無料音声認識で高精度テキスト化する。"""
    if len(pcm_bytes) < int(sample_rate * 2 * 0.2):  # 0.2秒未満は無視
        return ""

    t0 = time.perf_counter()

    # int16 -> float32 (-1.0..1.0) + DC オフセット除去
    n_samples = len(pcm_bytes) // 2
    audio = np.frombuffer(pcm_bytes[: n_samples * 2], dtype=np.int16).astype(np.float32) / 32768.0
    audio = audio - float(np.mean(audio))

    # 完全無音のみスキップ (CoreS3 ES7210 の生マイクは RMS 0.001-0.015 と小さいため厳しく切らない)
    rms = float(np.sqrt(np.mean(audio * audio)))
    peak = float(np.max(np.abs(audio)))
    if rms < 0.0003 or peak < 0.001:
        log.info(f"STT skipped true silence (rms={rms:.5f}, peak={peak:.5f})")
        return ""

    # 自動ゲイン正規化 (CoreS3 の小さい生音声をフルスケール 75% へ持ち上げて認識精度を最大化)
    if peak < 0.75:
        gain = min(0.75 / peak, 28.0)
        audio = np.clip(audio * gain, -1.0, 1.0)

    norm_pcm = np.clip(audio * 32767.0, -32768.0, 32767.0).astype(np.int16).tobytes()

    text = ""
    used_engine = STT_ENGINE

    if STT_ENGINE == "whisper":
        text = _run_whisper_audio(audio, prefer_cpu=False)
    else:
        text, ok = _run_google(norm_pcm, sample_rate)
        used_engine = "google"
        if not ok and STT_FALLBACK_WHISPER:
            try:
                log.warning("Falling back to local CPU Whisper for this utterance...")
                text = _run_whisper_audio(audio, prefer_cpu=True)
                used_engine = "whisper_fallback"
                with _stats_lock:
                    _stats["fallback_used"] += 1
            except Exception as e:
                log.error(f"Whisper fallback also failed: {e}")
                text = ""

    elapsed_ms = int((time.perf_counter() - t0) * 1000)
    with _stats_lock:
        _stats["last_engine"] = used_engine
        _stats["last_ms"] = elapsed_ms

    text = _normalize_ja_spaces(text)
    if _is_hallucination(text):
        log.info(f"STT filtered hallucination ({used_engine}): {text!r}")
        return ""

    corrected = _correct(text)
    if corrected != text:
        log.info(f"STT corrected ({used_engine}): {text!r} -> {corrected!r}")
    return corrected


def transcribe_pcm16_partial(pcm_bytes: bytes, sample_rate: int = 16000) -> str:
    """聞き取り中の途中発話 PCM を軽量認識してリアルタイム青字表示用テキストを返す。"""
    if STT_ENGINE == "whisper":
        return ""
    if len(pcm_bytes) < int(sample_rate * 2 * 0.50):  # 0.5秒未満はスキップ
        return ""

    n_samples = len(pcm_bytes) // 2
    audio = np.frombuffer(pcm_bytes[: n_samples * 2], dtype=np.int16).astype(np.float32) / 32768.0
    audio = audio - float(np.mean(audio))
    rms = float(np.sqrt(np.mean(audio * audio)))
    peak = float(np.max(np.abs(audio)))
    if rms < 0.0004 or peak < 0.0015:
        return ""

    if peak < 0.75:
        gain = min(0.75 / peak, 28.0)
        audio = np.clip(audio * gain, -1.0, 1.0)
    norm_pcm = np.clip(audio * 32767.0, -32768.0, 32767.0).astype(np.int16).tobytes()

    text, ok = _run_google(norm_pcm, sample_rate, timeout=3.5, retries=1)
    if not ok or not text:
        return ""
    text = _normalize_ja_spaces(text)
    if _is_hallucination(text):
        return ""
    return _correct(text)


def transcribe(wav_bytes: bytes) -> str:
    """後方互換: WAV バイト列から認識する。"""
    try:
        with wave.open(io.BytesIO(wav_bytes), "rb") as w:
            sr_rate = w.getframerate()
            pcm = w.readframes(w.getnframes())
        return transcribe_pcm16(pcm, sample_rate=sr_rate)
    except Exception:
        return transcribe_pcm16(wav_bytes[44:] if len(wav_bytes) > 44 else wav_bytes, 16000)
