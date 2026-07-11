# ミーボ (Meebo) — M5Stack CoreS3 会話ロボット

M5Stack CoreS3 上で動作する、完全ローカル AI 会話ロボット「ミーボ」のリポジトリです。  
音声認識 → LLM 返答生成 → 音声合成のパイプラインを、外部 API 課金ゼロで実現します。

```
firmware/   ESP32-S3 ファームウェア (ESP-IDF v5.2)
server/     Python サーバー (STT / LLM / TTS / 記憶)
```

> **機密情報について**  
> WiFi パスワード・サーバー IP は `firmware/main/meebo_config.h` にプレースホルダーとして記載しています。  
> クローン後、自分の環境に合わせて書き換えてから使用してください。

---

## システム構成

```
M5Stack CoreS3 (ESP32-S3)
    │  タッチ録音 (16kHz PCM, 最大 4.5 秒)
    │  POST multipart/form-data WAV
    ▼
server/  (Ubuntu PC / Raspberry Pi 等)
    ├─ STT   : faster-whisper (CUDA)      音声 → テキスト
    ├─ LLM   : Ollama qwen2.5:14b         返答生成 (20文字以内)
    ├─ TTS   : VOICEVOX                   テキスト → 音声 (16kHz WAV)
    ├─ 短期記憶: SQLite                   セッション内の会話履歴
    └─ 長期記憶: ChromaDB                 セッション横断ベクトル検索
         │
         │  [2B text_len][UTF-8 text][WAV bytes]
         ▼
    M5Stack CoreS3
        └─ 16kHz WAV → 3× アップサンプル → 48kHz I2S 再生
```

---

## ハードウェア

| 項目 | 仕様 |
|---|---|
| 本体 | [M5Stack CoreS3](https://docs.m5stack.com/en/core/CoreS3) |
| MCU | ESP32-S3 dual-core 240MHz |
| RAM | 内部 SRAM 約 280KB（PSRAM なし） |
| マイク | ES7210 (I2S, 16kHz モノラル) |
| スピーカー | AW88298 (I2S, 48kHz ステレオ) |
| ディスプレイ | 2.0インチ IPS LCD 320×240 (SPI) |

---

## セットアップ

### 必要なもの

- **PC サーバー**: NVIDIA GPU 推奨（CUDA 対応）、Ubuntu 20.04 以降
- **ESP-IDF v5.2**: [公式インストール手順](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/)
- **Ollama**: `ollama pull qwen2.5:14b` + `ollama pull nomic-embed-text`
- **VOICEVOX**: Docker または公式エンジン（ポート 50021）

### 1. サーバーセットアップ

```bash
cd server

# VOICEVOX + NVIDIA Container Toolkit のセットアップ (初回のみ)
bash setup.sh

# Ollama の設定 (初回のみ)
bash setup_ollama.sh

# Python 仮想環境の作成
python3 -m venv venv
source venv/bin/activate
pip install -r requirements.txt

# 必要なモデルをダウンロード (初回のみ)
ollama pull qwen2.5:14b
ollama pull nomic-embed-text

# サーバー起動
bash start.sh
```

### 2. ファームウェアのビルドと書き込み

```bash
# ESP-IDF 環境をアクティベート
source ~/esp/esp-idf/export.sh

# 設定ファイルを編集
vi firmware/main/meebo_config.h
# WIFI_SSID_1, WIFI_PASS_1, MIIBO_SERVER_URL を自分の環境に合わせて変更

# ビルド & 書き込み
cd firmware
idf.py build
idf.py flash
```

### 3. `meebo_config.h` の設定項目

```c
#define WIFI_SSID_1      "your_home_ssid"
#define WIFI_PASS_1      "your_home_password"
#define MIIBO_SERVER_URL "http://YOUR_SERVER_IP:8000/chat"
#define ROBOT_NAME       "ミーボ"   // ロボットの名前
#define USER_NAME        "たいち"   // ユーザーの呼び名
```

また `server/config.py` も同様に編集してください：

```python
USER_NAME  = "たいち"
ROBOT_NAME = "ミーボ"
```

---

## サーバーの詳細

### STT（音声認識）

- **エンジン**: `faster-whisper` small モデル（CUDA float16）
- **initial_prompt**: ロボット名・ユーザー名を事前渡しして固有名詞の誤認識を低減
- **自動修正辞書**: `server/stt_corrections.json` を保存するだけで即時反映（再起動不要）

```json
[
  ["ミーゴ", "ミーボ"],
  ["いい電気", "いい天気"]
]
```

### LLM（返答生成）

- **モデル**: Ollama `qwen2.5:14b`（完全ローカル・無料）
- **返答**: 20 文字以内の日本語 1 文
- **記憶**: ChromaDB（長期）+ SQLite（短期）を組み合わせて過去の会話を参照

### TTS（音声合成）

- **エンジン**: VOICEVOX ずんだもんノーマル（speaker=3）
- **`outputSamplingRate: 16000`** — WAV サイズを 24kHz 比 2/3 に削減し、ESP32 の 144KB バッファに収める
- **再生方式**: Download-then-play（TCP 完了後に I2S 開始、Wi-Fi/DMA 干渉ゼロ）

---

## ファームウェアの詳細

### メモリレイアウト（ESP32-S3 内部 SRAM 約 280KB）

```
[WiFi+System 84KB][record_buf 144KB][I2S DMA 17KB][Stack 12KB][空き ~23KB]
```

`record_buf` は録音バッファと WAV ダウンロードバッファを兼用します（録音後に再利用）。

### 状態機械

```
IDLE → RECORDING → THINKING_GEMINI → THINKING_VOICEVOX → SPEAKING → IDLE
                                              ↓
                                           ERROR
```

### 機能一覧

| 機能 | 詳細 |
|---|---|
| タッチ録音 | タッチで開始/停止、1.5秒無音で自動停止 |
| 環境ノイズ適応 | EMA で環境ノイズを計測、動的に無音閾値を調整 |
| 顔アニメーション | 傾き (sin波)・まばたき・口パク |
| テキストスクロール | 応答テキストを 150px/s でスクロール表示 |
| 2 SSID フォールバック | 自宅 / テザリングを自動切り替え |

---

## ライセンス

MIT License

---

## 関連リンク

- [M5Stack CoreS3](https://docs.m5stack.com/en/core/CoreS3)
- [VOICEVOX](https://voicevox.hiroshiba.jp/)
- [Ollama](https://ollama.com/)
- [faster-whisper](https://github.com/SYSTRAN/faster-whisper)
- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/)
