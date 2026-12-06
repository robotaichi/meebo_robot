# ミーボ設定ファイル — ここを編集してカスタマイズする
import os

USER_NAME  = os.environ.get("MEEBO_USER_NAME", "たいち")      # ユーザーの名前
ROBOT_NAME = os.environ.get("MEEBO_ROBOT_NAME", "ミーボ")     # ロボットの名前

# STT — Google 音声認識 (無料 Google Web Speech API / ja-JP) を標準採用
# ネット障害時のみ CPU 版 faster-whisper へ自動フォールバック (VRAM 消費ゼロ)
STT_ENGINE = os.environ.get("MEEBO_STT_ENGINE", "google")  # "google" | "whisper"
STT_LANGUAGE = os.environ.get("MEEBO_STT_LANGUAGE", "ja-JP")
STT_GOOGLE_TIMEOUT = float(os.environ.get("MEEBO_STT_GOOGLE_TIMEOUT", "8.0"))
STT_FALLBACK_WHISPER = os.environ.get("MEEBO_STT_FALLBACK_WHISPER", "1").lower() not in ("0", "false", "off", "no")
STT_MODEL = os.environ.get("MEEBO_STT_MODEL", "small")
STT_COMPUTE_TYPE = os.environ.get("MEEBO_STT_COMPUTE_TYPE", "int8")

# LLM (Ollama) — 完全無料ローカル高精度モデル gemma3:12b
LLM_MODEL = os.environ.get("MEEBO_LLM_MODEL", "gemma3:12b")
# 視覚認識 VLM (Ollama) — 320x240 カメラ画像を1秒台でリアルタイム理解する軽量高精度マルチモーダルモデル
VISION_MODEL = os.environ.get("MEEBO_VISION_MODEL", "qwen2.5vl:3b")

# TTS (VOICEVOX) — GPU版 (50022) を優先し、無ければ CPU版 (50021) へフォールバック
VOICEVOX_URLS = [
    os.environ.get("MEEBO_VOICEVOX_GPU_URL", "http://127.0.0.1:50022"),
    os.environ.get("MEEBO_VOICEVOX_URL", "http://127.0.0.1:50021"),
]
SPEAKER_ID = int(os.environ.get("MEEBO_SPEAKER_ID", "3"))  # 3 = ずんだもん（ノーマル）
SPEECH_SPEED = float(os.environ.get("MEEBO_SPEECH_SPEED", "0.90"))
TTS_SAMPLE_RATE = 24000  # VOICEVOX ネイティブ 24kHz 高音質出力 (CoreS3 で 2x 補間 -> 48kHz)

# 顔認識設定 (OpenCV YuNet + SFace)
FACE_SIMILARITY_THRESHOLD = float(os.environ.get("MEEBO_FACE_THRESHOLD", "0.38"))
FACE_ABSENCE_SEC = float(os.environ.get("MEEBO_FACE_ABSENCE_SEC", "60.0"))
FACE_CONFIRM_FRAMES = int(os.environ.get("MEEBO_FACE_CONFIRM_FRAMES", "2"))

# 長期記憶 (ChromaDB) 検索タイムアウト (リアルタイム応答を遅延させない)
LONG_TERM_MEMORY_ENABLED = True
