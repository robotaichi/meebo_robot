import gc
import os
import re
import io
import wave
import json
import logging
import threading
import numpy as np
from pathlib import Path
from faster_whisper import WhisperModel
from config import ROBOT_NAME, USER_NAME, STT_MODEL, STT_COMPUTE_TYPE

log = logging.getLogger("miibo.stt")

_model_lock = threading.Lock()
_model_device = "cuda"


def _load_whisper_model(prefer_cpu: bool = False) -> tuple[WhisperModel, str]:
    # RTX 3060 12GB (gemma3:12b + GPU VOICEVOX 共存環境):
    # small/cuda/int8 なら ~450MB VRAM / ~100ms で安定稼働し、万一の CUDA OOM 時も即 CPU int8 へ自動退避する
    if prefer_cpu:
        candidates = [
            ("small", "cpu", "int8"),
            ("base", "cpu", "int8"),
        ]
    else:
        candidates = [
            (STT_MODEL, "cuda", STT_COMPUTE_TYPE),
            ("small", "cuda", "int8"),
            ("small", "cpu", "int8"),
        ]
    last_err = None
    for model_name, dev, ctype in candidates:
        try:
            kwargs = {"device": dev, "compute_type": ctype}
            if dev == "cpu":
                kwargs["cpu_threads"] = max(4, min(8, os.cpu_count() or 4))
            m = WhisperModel(model_name, **kwargs)
            log.info(f"Whisper loaded: model={model_name} device={dev} compute_type={ctype}")
            return m, dev
        except Exception as e:
            last_err = e
            log.warning(f"Whisper load failed ({model_name}/{dev}/{ctype}): {e}")
    raise RuntimeError(f"Failed to load Whisper model: {last_err}")


_model, _model_device = _load_whisper_model()


def _fallback_to_cpu(err: Exception):
    global _model, _model_device
    log.warning(f"Whisper CUDA runtime error ({err}) -> switching permanently to CPU int8 fallback!")
    try:
        old = _model
        _model = None
        del old
    except Exception:
        pass
    gc.collect()
    _model, _model_device = _load_whisper_model(prefer_cpu=True)

# Whisper にロボット名・日常語彙を事前に覚えさせるプロンプト (ハルシネーションを防ぐため語彙のみ)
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

# 無音・環境音で Whisper が誤生成しがちな典型ハルシネーションを除外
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


def _run_whisper(audio: np.ndarray, use_vad: bool) -> str:
    kwargs = dict(
        language="ja",
        beam_size=3,
        best_of=1,
        temperature=0.0,
        condition_on_previous_text=False,
        initial_prompt=_INITIAL_PROMPT,
        no_speech_threshold=0.72,
    )
    if use_vad:
        kwargs["vad_filter"] = True
        kwargs["vad_parameters"] = {
            "threshold": 0.35,
            "min_silence_duration_ms": 350,
            "speech_pad_ms": 250,
        }
    else:
        kwargs["vad_filter"] = False

    with _model_lock:
        for attempt in range(2):
            try:
                segments, _ = _model.transcribe(audio, **kwargs)
                kept = []
                for s in segments:
                    if getattr(s, "no_speech_prob", 0.0) > 0.78:
                        continue
                    if getattr(s, "avg_logprob", 0.0) < -1.35:
                        continue
                    kept.append(s.text)
                return "".join(kept).strip()
            except Exception as e:
                err_s = str(e).lower()
                is_cuda_err = any(k in err_s for k in ("cuda", "out of memory", "cublas", "cudnn", "device ordinal"))
                if attempt == 0 and _model_device == "cuda" and is_cuda_err:
                    _fallback_to_cpu(e)
                    continue
                raise
    return ""


def transcribe_pcm16(pcm_bytes: bytes, sample_rate: int = 16000) -> str:
    """16kHz 16bit signed LE mono PCM をディスク I/O なしで高速認識する。"""
    if len(pcm_bytes) < int(sample_rate * 2 * 0.2):  # 0.2秒未満は無視
        return ""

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

    # 強力な自動ゲイン正規化 (CoreS3 の小さい生音声をフルスケール 70% へ持ち上げて認識精度を最大化)
    if peak < 0.70:
        gain = min(0.70 / peak, 30.0)
        audio = np.clip(audio * gain, -1.0, 1.0)

    text = _run_whisper(audio, use_vad=True)
    # サーバー側 Silero VAD を通過済みなので、Whisper 側 VAD で空になった場合は vad_filter=False で即再試行
    if not text:
        text = _run_whisper(audio, use_vad=False)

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
        return transcribe_pcm16(wav_bytes[44:] if len(wav_bytes) > 44 else wav_bytes, 16000)
