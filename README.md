# ミーボ (Meebo) — M5Stack CoreS3 リアルタイム会話 & 顔認識ロボット

M5Stack CoreS3 上で動作する、完全ローカル・超低遅延 AI 会話ロボット「ミーボ」のリポジトリです。  
既存の可愛い表情アニメーション（まばたき・首傾げ・口パク・吹き出しスクロール）をそのまま維持しつつ、**WebSocket によるリアルタイム高速音声会話**と **内蔵カメラ (GC0308) による顔認識「おかえり」挨拶機能**を実現します。

```
firmware/       ESP32-S3 ファームウェア (ESP-IDF v5.2, 8MB Quad PSRAM + GC0308 カメラ)
server/         Python リアルタイムサーバー (WebSocket / STT / LLM / GPU TTS / 顔認識 / Web管理画面)
CHANGELOG.md    変更履歴とロールバック手順
```

> **機密情報について**  
> WiFi パスワード・サーバー IP を記載する `firmware/main/meebo_config.h` は `.gitignore` 対象です。  
> クローン後は `firmware/main/meebo_config.h.example` を `firmware/main/meebo_config.h` にコピーして環境に合わせて書き換えてください。

---

## システム構成 (v2 リアルタイム構成)

```
M5Stack CoreS3 (ESP32-S3, 240MHz, 8MB Quad PSRAM)
    │  ▲  常時接続 WebSocket (ws://<SERVER_IP>:8000/ws/meebo)
    │  │  上り: 16kHz PCM ストリーミング (ハンズフリー VAD + 320msプリロール / タップ対応)
    │  │        320x240 カラー JPEG (内蔵カメラ GC0308, IDLE時 1.5秒間隔)
    │  │  下り: 16kHz PCM チャンク即時ストリーミング再生 + 表情/吹き出しイベント
    ▼  │
server/  (NVIDIA GPU 搭載 PC)
    ├─ STT   : faster-whisper small (CUDA float16, インメモリ, ~100-260ms)
    ├─ LLM   : Ollama gemma3:12b (完全無料ローカル高精度モデル・ストリーミング文分割生成)
    ├─ TTS   : VOICEVOX GPU 24kHz ネイティブ高音質 (:50022, ~70-200ms) ※未起動時は CPU版 (:50021) 自動フォールバック
    ├─ 顔認識 : OpenCV YuNet (顔検出) + SFace (128次元顔識別) + 在席/不在ステートマシン
    ├─ 記憶   : SQLite (短期) + ChromaDB (長期・非同期保存)
    └─ 管理UI : http://<SERVER_IP>:8000/ (カメラ映像・顔登録・おかえりテスト・会話ログ)
```

### 実測レスポンス速度（RTX 3060 + M5Stack CoreS3 実機）
- **STT (`faster-whisper small` CUDA)**: 約 100〜260 ms
- **TTS (GPU VOICEVOX ずんだもん)**: 約 73〜200 ms
- **発話終了 → ミーボが話し始めるまで**: **約 0.54 秒 (544 ms)**

---

## 主な機能

| 機能 | 詳細 |
|---|---|
| リアルタイム高速会話 | ハンズフリー自動発話検知（VAD + 語頭欠け防止プリロール）＆タップ併用、バージイン（割り込み）対応 |
| 顔認識「おかえり」挨拶 | 内蔵カメラで登録済みの顔を認識すると、不在状態からの復帰時に笑顔で「おかえり、たいち！」等を自動発話 |
| 3通りの簡単な顔登録 | ①ブラウザ管理画面の「顔を登録」ボタン / ②CoreS3設定パネルの「顔を登録する」 / ③「顔を覚えて」と話しかける |
| 表情アニメーション維持 | まばたき・考え中の首傾げ・実音声波形連動の口パク・吹き出しテキストスクロール・嬉しい時の笑顔 |
| スワイプダウン設定パネル | 画面上端から下にスワイプで「音量」「自動会話 ON/OFF」「顔を登録する」を操作（NVS永続保存） |
| 変更履歴とロールバック | すべての変更を [CHANGELOG.md](CHANGELOG.md) に記録し、Git タグからいつでも過去バージョンへ復元可能 |

---

## セットアップ & 起動

### 1. サーバーセットアップ & 起動

```bash
cd server
python3 -m venv venv
source venv/bin/activate
pip install -r requirements.txt

# 必要な Ollama モデル
ollama pull gemma3:12b
ollama pull nomic-embed-text

# サーバー起動 (GPU VOICEVOX 自動起動 + FastAPI :8000)
bash start.sh
```

起動後、ブラウザで `http://<サーバーIP>:8000/` を開くと、CoreS3 のカメラ映像確認・顔登録・おかえりテスト・会話ログ閲覧ができます。

### 2. ファームウェアのビルド & 書き込み

```bash
cp firmware/main/meebo_config.h.example firmware/main/meebo_config.h
# firmware/main/meebo_config.h を編集して WiFi SSID/PASS と MEEBO_SERVER_HOST を設定

source ~/esp/esp-idf/export.sh
cd firmware
idf.py build
idf.py flash
```

---

## 変更履歴・ロールバック

詳細な変更履歴およびロールバック手順は [CHANGELOG.md](CHANGELOG.md) を参照してください。

---

## ライセンス

MIT License
