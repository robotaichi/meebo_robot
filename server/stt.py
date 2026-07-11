import os
import re
import json
import logging
import tempfile
from pathlib import Path
from faster_whisper import WhisperModel
from config import ROBOT_NAME, USER_NAME

log = logging.getLogger("miibo")

# RTX 3060 + CUDA float16: ~0.2秒/3秒音声
_model = WhisperModel("small", device="cuda", compute_type="float16")

# Whisper にロボット名・ユーザー名を事前に覚えさせるプロンプト
_INITIAL_PROMPT = f"{ROBOT_NAME}、こんにちは。{USER_NAME}だよ。今日はいい天気だね。"

_CORRECTIONS_FILE = Path(__file__).parent / "stt_corrections.json"
_corrections: list = []   # [(compiled_pattern, replacement), ...]
_corrections_mtime: float = 0.0

def _load_corrections():
    global _corrections, _corrections_mtime
    mtime = _CORRECTIONS_FILE.stat().st_mtime
    if mtime == _corrections_mtime:
        return
    with open(_CORRECTIONS_FILE, encoding="utf-8") as f:
        pairs = json.load(f)
    _corrections = [(re.compile(src), dst) for src, dst in pairs]
    _corrections_mtime = mtime
    log.info(f"STT corrections loaded: {len(_corrections)} rules from {_CORRECTIONS_FILE.name}")

def _correct(text: str) -> str:
    _load_corrections()
    for pattern, replacement in _corrections:
        text = pattern.sub(replacement, text)
    return text

def transcribe(wav_bytes: bytes) -> str:
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as f:
        f.write(wav_bytes)
        tmp = f.name
    try:
        segments, info = _model.transcribe(
            tmp, language="ja", beam_size=5,
            initial_prompt=_INITIAL_PROMPT,
        )
        text = "".join(s.text for s in segments).strip()
    finally:
        os.unlink(tmp)
    corrected = _correct(text)
    if corrected != text:
        log.info(f"STT corrected: {text!r} -> {corrected!r}")
    return corrected
