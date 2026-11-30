import os
import re
import io
import wave
import json
import logging
import numpy as np
from pathlib import Path
from faster_whisper import WhisperModel
from config import ROBOT_NAME, USER_NAME, STT_MODEL

log = logging.getLogger("miibo.stt")

# RTX 3060 + CUDA float16: ~100ms / 2秒音声 (インメモリ numpy 入力)
_model = WhisperModel(STT_MODEL, device="cuda", compute_type="float16")

# Whisper にロボット名・ユーザー名を事前に覚えさせるプロンプト (定型挨拶ハルシネーションを防ぐため最小限)
_INITIAL_PROMPT = f"{ROBOT_NAME}、{USER_NAME}"

_CORRECTIONS_FILE = Path(__file__).parent / "stt_corrections.json"
_corrections: list = []
_corrections_mtime: float = 0.0

# 無音・環境音で Whisper が誤生成しがちな典型ハルシネーションを除外
_HALLUCINATION_EXACT = {
    "ご視聴ありがとうございました",
    "ご視聴ありがとうございました。",
    "チャンネル登録よろしくお願いします",
    "チャンネル登録よろしくお願いします。",
    "お疲れ様でした",
    "お疲れ様でした。",
    "字幕",
    "ありがとうございます",
    "ありがとうございました",
    "ん",
    "あ",
    "え",
    "。",
    "、",
}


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


def _correct(text: str) -> str:
    _load_corrections()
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


def transcribe_pcm16(pcm_bytes: bytes, sample_rate: int = 16000) -> str:
    """16kHz 16bit signed LE mono PCM をディスク I/O なしで高速認識する。"""
    if len(pcm_bytes) < sample_rate * 2 * 0.2:  # 0.2秒未満は無視
        return ""

    # int16 -> float32 (-1.0..1.0)
    n_samples = len(pcm_bytes) // 2
    audio = np.frombuffer(pcm_bytes[: n_samples * 2], dtype=np.int16).astype(np.float32) / 32768.0

    # 音量が小さすぎる場合は無音として即スキップ
    rms = float(np.sqrt(np.mean(audio * audio)))
    if rms < 0.004:
        return ""

    # ピーク正規化 (小さな声でも高精度に認識)
    peak = float(np.max(np.abs(audio)))
    if 0.01 < peak < 0.65:
        gain = min(0.65 / peak, 8.0)
        audio = np.clip(audio * gain, -1.0, 1.0)

    segments, _ = _model.transcribe(
        audio,
        language="ja",
        beam_size=1,
        best_of=1,
        temperature=0.0,
        condition_on_previous_text=False,
        initial_prompt=_INITIAL_PROMPT,
        vad_filter=True,
        vad_parameters={"min_silence_duration_ms": 250, "speech_pad_ms": 150},
        no_speech_threshold=0.6,
    )
    kept = []
    for s in segments:
        if getattr(s, "no_speech_prob", 0.0) > 0.65:
            continue
        if getattr(s, "avg_logprob", 0.0) < -1.1:
            continue
        kept.append(s.text)
    text = "".join(kept).strip()
    if _is_hallucination(text):
        log.info(f"STT filtered hallucination: {text!r}")
        return ""

    corrected = _correct(text)
    if corrected != text:
        log.info(f"STT corrected: {text!r} -> {corrected!r}")
    return corrected


def transcribe(wav_bytes: bytes) -> str:
    """後方互換: WAV バイト列から認識する。"""
    try:
        with wave.open(io.BytesIO(wav_bytes), "rb") as w:
            sr = w.getframerate()
            pcm = w.readframes(w.getnframes())
        return transcribe_pcm16(pcm, sample_rate=sr)
    except Exception:
        # ヘッダー省略など不正 WAV 時は 44B スキップを試す
        return transcribe_pcm16(wav_bytes[44:] if len(wav_bytes) > 44 else wav_bytes, 16000)
