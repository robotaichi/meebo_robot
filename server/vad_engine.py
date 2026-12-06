import logging
import time
from collections import deque
import numpy as np
from faster_whisper.vad import get_vad_model

log = logging.getLogger("miibo.vad")

SAMPLE_RATE = 16000
FRAME_SAMPLES = 512      # 32ms @ 16kHz (Silero VAD v6 固定フレーム長)
CONTEXT_SAMPLES = 64     # Silero VAD v6 コンテキスト長


class RealtimeSpeechDetector:
    """
    Silero VAD v6 (ONNX) + CoreS3 ES7210 向けプリアンプ (+20dB) +
    2段ハイパスフィルタ + 動的ノイズ床によるリアルタイム人間音声専用検出器。
    洗濯機・電子レンジ・換気扇・ドア音などの非音声ノイズを除外し、
    人間のはっきりした話し声だけを自動検出する。
    """

    def __init__(
        self,
        preamp_gain: float = 18.0,      # CoreS3 ES7210 の生マイク (+25dB 増幅で普段の自然な声に即反応)
        prob_start: float = 0.45,       # 発話開始に必要な人間音声確率 (騒音 < 0.15, 自然な人声 > 0.70)
        prob_keep: float = 0.28,        # 発話継続とみなす確率
        min_speech_rms: float = 0.014,  # プリアンプ適用後の最小音声帯域 RMS (生マイク ~0.0008 相当)
        onset_frames: int = 2,          # 2フレーム (64ms) 連続で人声なら開始確定
        end_silence_frames: int = 16,   # 16フレーム (512ms) 無音でキビキビ発話終了確定
        min_utterance_frames: int = 4,  # 最低 128ms の有声フレームがあれば短い挨拶も確実に拾う
        max_utterance_sec: float = 10.0,
        preroll_frames: int = 16,       # 直前 512ms のプリロール保持 (語頭欠けゼロ)
    ):
        self.model = get_vad_model()
        self.preamp_gain = preamp_gain
        self.prob_start = prob_start
        self.prob_keep = prob_keep
        self.min_speech_rms = min_speech_rms
        self.onset_frames = onset_frames
        self.end_silence_frames = end_silence_frames
        self.min_utterance_frames = min_utterance_frames
        self.max_frames = int(max_utterance_sec * SAMPLE_RATE / FRAME_SAMPLES)
        self.preroll_frames = preroll_frames

        self._last_debug_ts = 0.0
        self.reset()

    def reset(self):
        self._h = np.zeros((1, 1, 128), dtype=np.float32)
        self._c = np.zeros((1, 1, 128), dtype=np.float32)
        self._context = np.zeros((1, CONTEXT_SAMPLES), dtype=np.float32)
        self._hp1_x = 0.0
        self._hp1_y = 0.0
        self._hp2_x = 0.0
        self._hp2_y = 0.0
        self.noise_rms_ema = 0.010

        self._pcm_remainder = bytearray()
        self._preroll: deque[bytes] = deque(maxlen=self.preroll_frames)
        self._speaking = False
        self._onset_cnt = 0
        self._silence_cnt = 0
        self._voiced_frames = 0
        self._total_frames = 0
        self._speech_buf = bytearray()
        self.last_prob = 0.0
        self.last_rms = 0.0

    def get_current_speech_pcm(self) -> bytes:
        """聞き取り中の現在までの発話 PCM スナップショットを返す（ライブ部分認識用）。"""
        if not self._speaking or not self._speech_buf:
            return b""
        return bytes(self._speech_buf)

    def _highpass_250hz(self, x: np.ndarray) -> np.ndarray:
        """2段カスケード ハイパスフィルタ (~220Hz) で洗濯機・電子レンジの 50/60/100/120/150Hz うなりを強力除去。"""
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

    def _infer_frame_prob(self, frame_f32: np.ndarray) -> float:
        inp = np.concatenate([self._context, frame_f32.reshape(1, FRAME_SAMPLES)], axis=1)
        out, self._h, self._c = self.model.session.run(
            None,
            {"input": inp, "h": self._h, "c": self._c},
        )
        self._context = frame_f32[-CONTEXT_SAMPLES:].reshape(1, CONTEXT_SAMPLES).copy()
        return float(out.flatten()[0])

    def process_pcm16(self, pcm_bytes: bytes) -> list[tuple[str, bytes | None]]:
        """
        16kHz 16bit mono PCM チャンクを処理し、発生したイベント列を返す。
        """
        events: list[tuple[str, bytes | None]] = []
        self._pcm_remainder.extend(pcm_bytes)
        frame_bytes = FRAME_SAMPLES * 2

        while len(self._pcm_remainder) >= frame_bytes:
            raw = bytes(self._pcm_remainder[:frame_bytes])
            del self._pcm_remainder[:frame_bytes]

            # 1. CoreS3 ES7210 生マイクをソフトウェアプリアンプで最適レンジへ増幅
            x_raw = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
            x_raw = x_raw - float(np.mean(x_raw))
            x_amp = np.clip(x_raw * self.preamp_gain, -1.0, 1.0)

            # 2. 250Hz HPF で低周波騒音(洗濯機/電子レンジ)を除いた音声帯域 RMS を計算
            xf = self._highpass_250hz(x_amp)
            rms = float(np.sqrt(np.mean(xf * xf)))

            # 3. Silero VAD v6 へ増幅後の波形を渡して人間音声確率を算出
            prob = self._infer_frame_prob(x_amp)
            self.last_prob = prob
            self.last_rms = rms

            now = time.time()
            if prob >= 0.30 and (now - self._last_debug_ts) > 0.8:
                self._last_debug_ts = now
                log.info(
                    f"VAD probe: prob={prob:.2f} rms={rms:.3f} noise={self.noise_rms_ema:.3f} speaking={self._speaking}"
                )

            if not self._speaking:
                self._preroll.append(raw)
                if prob < 0.25:
                    # 突発音・生活音でノイズ床が跳ね上がって人声が遮断されないよう、穏やかに追従し上限を 0.028 に抑える
                    capped_rms = min(rms, 0.035)
                    self.noise_rms_ema = 0.985 * self.noise_rms_ema + 0.015 * capped_rms
                    if self.noise_rms_ema < 0.005:
                        self.noise_rms_ema = 0.005
                    if self.noise_rms_ema > 0.028:
                        self.noise_rms_ema = 0.028

                # はっきりした人間音声か判定:
                # Silero が高確信 (>=0.72) なら min_speech_rms のみで即通す（ノイズ床上昇による取りこぼしを完全防止）
                req_rms = self.min_speech_rms if prob >= 0.72 else max(self.min_speech_rms, self.noise_rms_ema * 1.25)
                if prob >= self.prob_start and rms >= req_rms:
                    self._onset_cnt += 1
                    if self._onset_cnt >= self.onset_frames:
                        self._speaking = True
                        self._onset_cnt = 0
                        self._silence_cnt = 0
                        self._voiced_frames = self.onset_frames
                        self._total_frames = len(self._preroll)
                        self._speech_buf.clear()
                        for pf in self._preroll:
                            self._speech_buf.extend(pf)
                        self._preroll.clear()
                        log.info(
                            f"Human speech detected! (prob={prob:.2f}, rms={rms:.3f}, req={req_rms:.3f})"
                        )
                        events.append(("speech_start", None))
                else:
                    self._onset_cnt = 0
            else:
                self._speech_buf.extend(raw)
                self._total_frames += 1

                if prob >= self.prob_keep and rms >= (self.min_speech_rms * 0.45):
                    self._silence_cnt = 0
                    self._voiced_frames += 1
                else:
                    self._silence_cnt += 1

                if self._silence_cnt >= self.end_silence_frames or self._total_frames >= self.max_frames:
                    voiced = self._voiced_frames
                    total_sec = len(self._speech_buf) / (SAMPLE_RATE * 2)
                    audio_out = bytes(self._speech_buf)
                    self._speaking = False
                    self._speech_buf.clear()
                    self._silence_cnt = 0
                    self._voiced_frames = 0
                    self._total_frames = 0

                    if voiced >= self.min_utterance_frames:
                        log.info(
                            f"Human speech ended: {total_sec:.2f}s (voiced={voiced} frames)"
                        )
                        events.append(("speech_end", audio_out))
                    else:
                        log.info(
                            f"Ignored brief non-speech sound (voiced={voiced} frames)"
                        )
                        events.append(("speech_cancel", None))

        return events
