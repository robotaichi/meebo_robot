# ミーボ設定ファイル — ここを編集してカスタマイズする
import os

USER_NAME  = os.environ.get("MEEBO_USER_NAME", "たいち")      # ユーザーの名前
ROBOT_NAME = os.environ.get("MEEBO_ROBOT_NAME", "ミーボ")     # ロボットの名前

# STT (faster-whisper CUDA float16)
STT_MODEL = os.environ.get("MEEBO_STT_MODEL", "small")

# LLM (Ollama) — 速度重視なら qwen2.5:3b (~250ms), 表現力重視なら qwen2.5:14b (~1000ms)
LLM_MODEL = os.environ.get("MEEBO_LLM_MODEL", "qwen2.5:3b")

# TTS (VOICEVOX) — GPU版 (50022, ~190ms) を優先し、無ければ CPU版 (50021) へフォールバック
VOICEVOX_URLS = [
    os.environ.get("MEEBO_VOICEVOX_GPU_URL", "http://127.0.0.1:50022"),
    os.environ.get("MEEBO_VOICEVOX_URL", "http://127.0.0.1:50021"),
]
SPEAKER_ID = int(os.environ.get("MEEBO_SPEAKER_ID", "3"))  # 3 = ずんだもん（ノーマル）
SPEECH_SPEED = float(os.environ.get("MEEBO_SPEECH_SPEED", "1.0"))
TTS_SAMPLE_RATE = 16000

# 顔認識設定 (OpenCV YuNet + SFace)
FACE_SIMILARITY_THRESHOLD = float(os.environ.get("MEEBO_FACE_THRESHOLD", "0.38"))
FACE_ABSENCE_SEC = float(os.environ.get("MEEBO_FACE_ABSENCE_SEC", "60.0"))
FACE_CONFIRM_FRAMES = int(os.environ.get("MEEBO_FACE_CONFIRM_FRAMES", "2"))

# 長期記憶 (ChromaDB) 検索タイムアウト (リアルタイム応答を遅延させない)
LONG_TERM_MEMORY_ENABLED = True
