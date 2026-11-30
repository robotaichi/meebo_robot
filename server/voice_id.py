"""
voice_id.py — 3D-Speaker CAM++ (ONNX) による話者識別（声紋認識）エンジン

- 16kHz PCM16 音声から Kaldi 互換 80次元 Log Mel Filterbank を抽出
- Alibaba 3D-Speaker CAM++ ONNX モデルで 192次元話者埋め込みベクトルを高速生成 (~10ms)
- 登録済みの声紋とコサイン類似度で照合し、話している人に応じた呼び名を自動で切り替える
- 音声コマンド（「〇〇の声を覚えて」「私は〇〇だよ」「〇〇って呼んで」）および管理画面から登録可能
"""

import json
import logging
import os
import re
import threading
import time
from pathlib import Path
from typing import Optional

import numpy as np
import onnxruntime as ort

import config

log = logging.getLogger("miibo.voice_id")

BASE_DIR = Path(__file__).resolve().parent
MODEL_PATH = BASE_DIR / "models" / "campplus_sv.onnx"
DATA_DIR = BASE_DIR / "voice_data"
PROFILES_PATH = DATA_DIR / "profiles.json"

MAX_SAMPLES_PER_SPEAKER = 8

# ── Kaldi 互換 80-bin Mel Filterbank (16kHz, 512-pt FFT, 20Hz..7600Hz) ──

def _hz_to_mel(hz: np.ndarray) -> np.ndarray:
    return 1127.0 * np.log(1.0 + hz / 700.0)


def _mel_to_hz(mel: np.ndarray) -> np.ndarray:
    return 700.0 * (np.exp(mel / 1127.0) - 1.0)


def _build_mel_filterbank(sr: int = 16000, n_fft: int = 512, n_mels: int = 80,
                          fmin: float = 20.0, fmax: float = 7600.0) -> np.ndarray:
    n_freqs = n_fft // 2 + 1
    freqs = np.linspace(0.0, sr / 2.0, n_freqs)
    mel_pts = np.linspace(_hz_to_mel(np.array(fmin)), _hz_to_mel(np.array(fmax)), n_mels + 2)
    hz_pts = _mel_to_hz(mel_pts)

    fb = np.zeros((n_mels, n_freqs), dtype=np.float32)
    for m in range(n_mels):
        f_l, f_c, f_r = hz_pts[m], hz_pts[m + 1], hz_pts[m + 2]
        up = (freqs - f_l) / max(f_c - f_l, 1e-6)
        down = (f_r - freqs) / max(f_r - f_c, 1e-6)
        fb[m] = np.maximum(0.0, np.minimum(up, down))
    return fb


_MEL_FB = _build_mel_filterbank()
_POVEY_WIN = np.power(0.5 - 0.5 * np.cos(2.0 * np.pi * np.arange(400) / 399.0), 0.85).astype(np.float32)


def extract_fbank_80(pcm16_bytes: bytes, sr: int = 16000) -> Optional[np.ndarray]:
    """16kHz PCM16 バイト列から (T, 80) float32 の CMN 済み Log Mel Fbank を抽出する。"""
    if not pcm16_bytes or len(pcm16_bytes) < sr * 2 * 0.25:
        return None
    if len(pcm16_bytes) % 2 == 1:
        pcm16_bytes = pcm16_bytes[:-1]

    wav = np.frombuffer(pcm16_bytes, dtype=np.int16).astype(np.float32) / 32768.0
    # DC 除去 + ピーク正規化 (CoreS3 ES7210 の小さい生音声を安定化)
    wav = wav - float(np.mean(wav))
    peak = float(np.max(np.abs(wav)))
    if peak < 1e-4:
        return None
    wav = wav * (0.7 / peak)

    # 25ms フレーム (400), 10ms ホップ (160)
    win_len = 400
    hop_len = 160
    if len(wav) < win_len:
        return None

    # Pre-emphasis (0.97)
    wav_pe = np.empty_like(wav)
    wav_pe[0] = wav[0]
    wav_pe[1:] = wav[1:] - 0.97 * wav[:-1]

    n_frames = 1 + (len(wav_pe) - win_len) // hop_len
    if n_frames < 15:
        return None

    strides = (wav_pe.strides[0] * hop_len, wav_pe.strides[0])
    frames = np.lib.stride_tricks.as_strided(wav_pe, shape=(n_frames, win_len), strides=strides).copy()

    # 有声・エネルギーの高いフレームを優先抽出（無音区間による埋め込み希薄化を防止）
    frame_e = np.mean(frames ** 2, axis=1)
    thr = max(float(np.percentile(frame_e, 85)) * 0.04, 1e-6)
    active = frames[frame_e >= thr]
    if len(active) >= 15:
        frames = active

    frames -= np.mean(frames, axis=1, keepdims=True)
    frames *= _POVEY_WIN[None, :]

    spec = np.fft.rfft(frames, n=512, axis=1)
    power = (spec.real ** 2 + spec.imag ** 2).astype(np.float32)
    mel_e = np.matmul(power, _MEL_FB.T)
    log_mel = np.log(np.maximum(mel_e, 1e-10)).astype(np.float32)

    # Utterance-level Cepstral Mean Normalization (CMN)
    log_mel -= np.mean(log_mel, axis=0, keepdims=True)
    return log_mel


# ── 音声による名前・声登録コマンド検出 ──

_REGISTER_PATTERNS = [
    re.compile(r"(?:わたし|私|ぼく|僕|おれ|俺|あたし)(?:の名前)?は([一-龯ァ-ヶぁ-んA-Za-z]{1,10})(?:だよ|です|だ|っていいます|と言います|といいます|と申します)"),
    re.compile(r"([一-龯ァ-ヶぁ-んA-Za-z]{1,10})(?:って呼んで|と呼んで|とよんで|ってよんで)"),
    re.compile(r"([一-龯ァ-ヶぁ-んA-Za-z]{1,10})の(?:声|こえ)を(?:覚えて|おぼえて|登録|とうろく)"),
    re.compile(r"(?:声|こえ)を(?:覚えて|おぼえて|登録して)[、,\s]*(?:わたしは|私は|僕は|俺は)?([一-龯ァ-ヶぁ-んA-Za-z]{1,10})(?:だよ|です|だ)?"),
]

_INVALID_NAMES = {
    "だれ", "誰", "なに", "何", "ミーボ", "みーぼ", "ロボット", "あなた", "きみ", "君",
    "これ", "それ", "あれ", "ここ", "今日", "明日", "今", "声", "名前", "私", "僕", "俺",
}


def extract_voice_register_name(transcript: str) -> Optional[str]:
    """「私は〇〇だよ」「〇〇って呼んで」「〇〇の声を覚えて」等から登録名を抽出する。"""
    t = transcript.strip().replace(" ", "").replace("　", "")
    # 疑問文（「私の名前はなに？」等）は除外
    if t.endswith("？") or t.endswith("?") or "なに" in t or "何" in t or "誰" in t or "だれ" in t:
        return None
    for pat in _REGISTER_PATTERNS:
        m = pat.search(t)
        if m:
            name = m.group(1).strip("、。！？!?")
            if name and name not in _INVALID_NAMES and 1 <= len(name) <= 10:
                return name
    return None


class VoiceIdentifier:
    """CAM++ 話者埋め込みによるリアルタイム声紋識別器。"""

    def __init__(self, threshold: float = 0.52):
        self._lock = threading.Lock()
        self.threshold = threshold
        self.profiles: dict[str, list[np.ndarray]] = {}
        self.last_embedding: Optional[np.ndarray] = None
        self.pending_unknown_embedding: Optional[np.ndarray] = None
        self.awaiting_name_until: float = 0.0
        self.last_asked_unknown_ts: float = 0.0
        self.last_result: dict = {
            "speaker": config.USER_NAME,
            "recognized": False,
            "score": 0.0,
            "scores": {},
            "updated_at": 0.0,
        }
        self._session: Optional[ort.InferenceSession] = None
        self._input_name: str = "x"
        self._load_model()
        self._load_profiles()

    def _load_model(self):
        if not MODEL_PATH.exists():
            log.warning(f"CAM++ speaker model not found at {MODEL_PATH}")
            return
        try:
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 2
            opts.inter_op_num_threads = 1
            self._session = ort.InferenceSession(
                str(MODEL_PATH), sess_options=opts, providers=["CPUExecutionProvider"]
            )
            self._input_name = self._session.get_inputs()[0].name
            log.info(f"Loaded CAM++ speaker verification model ({MODEL_PATH.name})")
        except Exception as e:
            log.error(f"Failed to load CAM++ model: {e}")
            self._session = None

    def _load_profiles(self):
        if not PROFILES_PATH.exists():
            return
        try:
            raw = json.loads(PROFILES_PATH.read_text(encoding="utf-8"))
            loaded = {}
            for name, vecs in raw.items():
                arrs = []
                for v in vecs:
                    a = np.asarray(v, dtype=np.float32)
                    n = float(np.linalg.norm(a))
                    if n > 1e-6:
                        arrs.append(a / n)
                if arrs:
                    loaded[name] = arrs[-MAX_SAMPLES_PER_SPEAKER:]
            with self._lock:
                self.profiles = loaded
            log.info(f"Loaded voice profiles: { {k: len(v) for k, v in loaded.items()} }")
        except Exception as e:
            log.warning(f"Failed to load voice profiles: {e}")

    def _save_profiles(self):
        DATA_DIR.mkdir(parents=True, exist_ok=True)
        with self._lock:
            serializable = {
                name: [v.tolist() for v in vecs]
                for name, vecs in self.profiles.items()
            }
        PROFILES_PATH.write_text(json.dumps(serializable, ensure_ascii=False), encoding="utf-8")

    def extract_embedding(self, pcm16_bytes: bytes, sr: int = 16000) -> Optional[np.ndarray]:
        if self._session is None:
            return None
        fbank = extract_fbank_80(pcm16_bytes, sr=sr)
        if fbank is None:
            return None
        inp = fbank[None, :, :].astype(np.float32)
        out = self._session.run(None, {self._input_name: inp})[0][0]
        emb = np.asarray(out, dtype=np.float32)
        norm = float(np.linalg.norm(emb))
        if norm < 1e-6:
            return None
        return emb / norm

    def identify(self, pcm16_bytes: bytes, sr: int = 16000) -> dict:
        """
        発話 PCM から話者を識別して結果を返す。
        未登録時はデフォルト名 (config.USER_NAME) を返す。
        """
        t0 = time.perf_counter()
        emb = self.extract_embedding(pcm16_bytes, sr=sr)
        elapsed_ms = int((time.perf_counter() - t0) * 1000)

        if emb is None:
            return {
                "speaker": self.last_result.get("speaker") or config.USER_NAME,
                "recognized": False,
                "score": 0.0,
                "scores": {},
                "ms": elapsed_ms,
                "has_profiles": bool(self.profiles),
            }

        with self._lock:
            self.last_embedding = emb
            profiles_snap = {k: list(v) for k, v in self.profiles.items()}

        if not profiles_snap:
            res = {
                "speaker": config.USER_NAME,
                "recognized": False,
                "score": 0.0,
                "scores": {},
                "ms": elapsed_ms,
                "has_profiles": False,
                "updated_at": time.time(),
            }
            self.last_result = res
            return res

        scores: dict[str, float] = {}
        for name, vecs in profiles_snap.items():
            centroid = np.mean(np.stack(vecs, axis=0), axis=0)
            cn = float(np.linalg.norm(centroid))
            if cn > 1e-6:
                centroid = centroid / cn
            sim_c = float(np.dot(emb, centroid))
            sim_max = max(float(np.dot(emb, v)) for v in vecs)
            score = 0.65 * sim_c + 0.35 * sim_max
            scores[name] = round(score, 3)

        best_name = max(scores, key=lambda k: scores[k])
        best_score = scores[best_name]
        recognized = best_score >= self.threshold

        # 登録話者が 1 人以上いて誰とも似ていない場合: 未知の話者として名前を尋ねる対象にする
        if recognized:
            active_speaker = best_name
            is_unknown = False
        else:
            active_speaker = "おともだち"
            is_unknown = True

        res = {
            "speaker": active_speaker,
            "best_candidate": best_name,
            "recognized": recognized,
            "is_unknown": is_unknown,
            "score": best_score,
            "scores": scores,
            "ms": elapsed_ms,
            "has_profiles": True,
            "updated_at": time.time(),
        }
        self.last_result = res
        log.info(f"VoiceID ({elapsed_ms}ms): speaker={active_speaker} recognized={recognized} scores={scores}")
        return res

    def begin_ask_unknown_name(self):
        """未知の声に対して「あなたは誰？」と尋ねた状態を記録する（45秒間有効）。"""
        now = time.time()
        with self._lock:
            self.pending_unknown_embedding = self.last_embedding
            self.awaiting_name_until = now + 45.0
            self.last_asked_unknown_ts = now

    def is_awaiting_name(self) -> bool:
        with self._lock:
            return self.pending_unknown_embedding is not None and time.time() < self.awaiting_name_until

    def can_ask_unknown_now(self) -> bool:
        """連続で「あなたは誰？」と聞き続けないよう 20 秒のクールダウンを設ける。"""
        with self._lock:
            return (time.time() - self.last_asked_unknown_ts) >= 20.0

    def cancel_awaiting_name(self):
        with self._lock:
            self.pending_unknown_embedding = None
            self.awaiting_name_until = 0.0

    def register_pending_speaker(self, name: str, current_pcm16: Optional[bytes] = None, sr: int = 16000) -> dict:
        """「あなたは誰？」への返答で名前を言われたら、最初の声＋今の声の2サンプルをまとめて自動登録！"""
        name = (name or "").strip()
        if not name:
            return {"ok": False, "error": "名前が空です"}
        with self._lock:
            first_emb = self.pending_unknown_embedding
            self.pending_unknown_embedding = None
            self.awaiting_name_until = 0.0

        second_emb = self.extract_embedding(current_pcm16, sr=sr) if current_pcm16 else self.last_embedding
        added = 0
        with self._lock:
            vecs = self.profiles.setdefault(name, [])
            if first_emb is not None:
                vecs.append(first_emb)
                added += 1
            if second_emb is not None:
                vecs.append(second_emb)
                added += 1
            if len(vecs) > MAX_SAMPLES_PER_SPEAKER:
                self.profiles[name] = vecs[-MAX_SAMPLES_PER_SPEAKER:]
            count = len(self.profiles[name])
        if added == 0:
            return {"ok": False, "error": "声紋サンプルが取得できませんでした"}
        self._save_profiles()
        self.last_result = {
            "speaker": name,
            "recognized": True,
            "is_unknown": False,
            "score": 1.0,
            "scores": {name: 1.0},
            "updated_at": time.time(),
        }
        log.info(f"Auto-registered unknown speaker as {name!r} (+{added}, total={count})")
        return {"ok": True, "name": name, "count": count, "profiles": self.list_profiles()}

    def register_speaker(self, name: str, pcm16_bytes: Optional[bytes] = None, sr: int = 16000) -> dict:
        """直前の発話声紋（または指定 PCM）を指定した名前で登録・追記する。"""
        name = (name or "").strip()
        if not name:
            return {"ok": False, "error": "名前が空です"}

        emb = self.extract_embedding(pcm16_bytes, sr=sr) if pcm16_bytes else self.last_embedding
        if emb is None:
            return {"ok": False, "error": "まだ声を受信していません。ミーボに話しかけてから登録してください"}

        with self._lock:
            vecs = self.profiles.setdefault(name, [])
            vecs.append(emb)
            if len(vecs) > MAX_SAMPLES_PER_SPEAKER:
                self.profiles[name] = vecs[-MAX_SAMPLES_PER_SPEAKER:]
            count = len(self.profiles[name])
        self._save_profiles()

        self.last_result = {
            "speaker": name,
            "recognized": True,
            "score": 1.0,
            "scores": {name: 1.0},
            "updated_at": time.time(),
        }
        log.info(f"Registered voice profile for {name!r} (samples={count})")
        return {"ok": True, "name": name, "count": count, "profiles": self.list_profiles()}

    def delete_speaker(self, name: Optional[str] = None):
        with self._lock:
            if name:
                self.profiles.pop(name, None)
            else:
                self.profiles.clear()
        self._save_profiles()

    def list_profiles(self) -> dict[str, int]:
        with self._lock:
            return {k: len(v) for k, v in self.profiles.items()}

    def get_status(self) -> dict:
        return {
            "model_loaded": self._session is not None,
            "threshold": self.threshold,
            "profiles": self.list_profiles(),
            "last_result": self.last_result,
            "has_last_sample": self.last_embedding is not None,
        }


voice_id = VoiceIdentifier()
