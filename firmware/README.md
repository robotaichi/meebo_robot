# ミーボ (Meebo) ファームウェア

M5Stack CoreS3 上で動作する会話ロボット「ミーボ」のファームウェアです。  
音声認識 → LLM → 音声合成 のパイプラインをローカルサーバーと連携して実現します。

> **注意**: WiFi パスワード・サーバー IP などの機密情報は `meebo_config.h` に記載します。  
> このファイルはテンプレートです。自分の環境に合わせて書き換えてから使用してください。

---

## システム構成

```
M5Stack CoreS3 (ESP32-S3)
    │  タッチ録音 (16kHz PCM)
    │  WAV multipart/form-data POST
    ▼
ミーボサーバー (Ubuntu PC / Raspberry Pi 等)
    ├─ STT: faster-whisper (CUDA) — 音声→テキスト
    ├─ LLM: Ollama qwen2.5:14b   — 返答生成
    ├─ TTS: VOICEVOX              — テキスト→音声 (16kHz WAV)
    ├─ 短期記憶: SQLite           — セッション内の直近会話履歴
    └─ 長期記憶: ChromaDB         — セッション間の話題ベクトル検索
         │
         │  バイナリレスポンス: [2B text_len][UTF-8 text][WAV bytes]
         ▼
    M5Stack CoreS3
        └─ 再生 (16kHz → 48kHz 3x アップサンプル, I2S)
```

---

## ハードウェア

| 項目 | 仕様 |
|---|---|
| 本体 | M5Stack CoreS3 |
| MCU | ESP32-S3 (Xtensa dual-core 240MHz) |
| RAM | 内部 SRAM 約 280KB (PSRAM なし) |
| マイク | ES7210 (I2S PDM, 16kHz モノラル) |
| スピーカー | AW88298 (I2S, 48kHz ステレオ) |
| ディスプレイ | 2.0インチ IPS LCD 320×240 (SPI) |
| タッチ | FT6336U 静電容量式 |

---

## ソフトウェア構成

### ファームウェア (ESP-IDF v5.2)

| ファイル | 役割 |
|---|---|
| `main/main.c` | メインループ、状態機械、表示制御 |
| `main/gemini.c` | サーバー連携 (HTTP POST → WAV ダウンロード → I2S 再生) |
| `main/audio.c` | I2S 初期化、マイク録音、スピーカー再生 |
| `main/display.c` | 顔描画 (目・口・傾きアニメーション、吹き出し) |
| `main/board.c` | CoreS3 ハードウェア初期化 (I2C, SPI, 電源) |
| `main/wifi.c` | WiFi 接続 (2 SSID フォールバック) |
| `main/meebo_config.h` | **ユーザー設定ファイル** (WiFi/IP/名前など) |

### 音声処理の仕様

```
録音: 16kHz モノラル 16bit PCM → 最大 4.5 秒 (144KB バッファ)
再生: VOICEVOX 16kHz WAV → 3x アップサンプル → 48kHz I2S
```

**ぶつ切り・途切れがない理由**:
- `outputSamplingRate=16000` により WAV が 24kHz 比 2/3 のサイズ (20文字≒110KB < 144KB)
- TCP ダウンロード完了後に I2S 再生開始 → Wi-Fi/I2S DMA 干渉ゼロ

---

## サーバー側 (別リポジトリ)

サーバー (`miibo-server/`) は別途セットアップが必要です:

```
Python 3.11+
fastapi, uvicorn
faster-whisper (CUDA推奨)
ollama (qwen2.5:14b)
VOICEVOX (ローカル実行)
chromadb, sqlite3
```

### STT (音声認識)

- **エンジン**: faster-whisper `small` モデル (CUDA float16)
- **言語**: 日本語固定
- **initial_prompt**: ロボット名・ユーザー名を事前に渡して誤認識を低減
- **自動修正辞書**: `stt_corrections.json` — ファイルを保存するだけで即時反映 (mtime 監視)

### LLM (返答生成)

- **モデル**: Ollama `qwen2.5:14b` (ローカル実行、完全無料)
- **システムプロンプト**: Markdown 形式
  - キャラクター名「ミーボ」で自称、ユーザーを名前で呼ぶ
  - 返答は 20 文字以内の日本語 1 文
  - 挨拶には挨拶で返す、質問も許可 (`？`で終わってよい)
- **num_predict**: 55 トークンに制限 (生成速度 + 長さ制御)

### TTS (音声合成)

- **エンジン**: VOICEVOX (ずんだもん ノーマル, speaker=3)
- **speedScale**: 0.85 (ゆっくりめ)
- **outputSamplingRate**: 16000 Hz (WAV サイズ削減のため)
- **postPhonemeLength**: 0.05 (末尾に短い無音を追加して安定化)

### 記憶システム

- **短期記憶 (SQLite)**: セッション内の直近会話ターンを保持
- **長期記憶 (ChromaDB)**: セッションをまたいで話題をベクトル検索
  - 完全ローカル動作、課金なし
  - 関連する過去の会話をシステムプロンプトに自動追記

---

## セットアップ

### 1. 必要ツール

- ESP-IDF v5.2
- Python 3.11+ (サーバー側)
- VOICEVOX エンジン (ローカル)
- Ollama + qwen2.5:14b

### 2. ファームウェアのビルドと書き込み

```bash
# ESP-IDF 環境をアクティベート
source ~/esp/esp-idf/export.sh

# 設定ファイルを編集
cp main/meebo_config.h main/meebo_config.h.orig
vi main/meebo_config.h  # WiFi SSID/パスワード、サーバー IP を設定

# ビルド & フラッシュ
idf.py build
idf.py flash
```

### 3. `meebo_config.h` の設定項目

```c
// WiFi
#define WIFI_SSID_1  "your_home_ssid"
#define WIFI_PASS_1  "your_home_password"

// サーバー IP (サーバー側で `ip addr` で確認)
#define MIIBO_SERVER_URL  "http://192.168.x.x:8000/chat"

// ロボット名・ユーザー名
#define ROBOT_NAME  "ミーボ"
#define USER_NAME   "たいち"
```

### 4. サーバー起動

```bash
cd miibo-server
source venv/bin/activate

# VOICEVOX をバックグラウンドで起動しておく
# Ollama をバックグラウンドで起動しておく (ollama serve)

uvicorn main:app --host 0.0.0.0 --port 8000 --reload
```

---

## 使い方

1. M5Stack CoreS3 の電源を入れる
2. WiFi 接続を待つ (画面右上のアイコンが点灯)
3. 画面をタッチして話しかける (最大 4.5 秒)
4. もう一度タッチするか、1.5 秒の無音で自動停止
5. ミーボが返答を音声と画面テキストで答える

---

## メモリ設計

```
ESP32-S3 内部 SRAM: 約 280KB
├─ WiFi + システム:       ~84KB  (起動時固定)
├─ record_buf (録音兼WAV): 144KB  (audio_init() で最初に確保)
├─ I2S DMA (TX+RX):       ~17KB  (I2S 初期化時)
├─ タスクスタック等:       ~12KB
└─ 空き (TCP用):          ~23KB
```

WAV ダウンロードには `record_buf` を再利用 (録音後なので安全)。  
16kHz 出力で 20文字≒110KB < 144KB なので常にバッファに収まる。

---

## ライセンス

MIT License

---

## 関連

- [M5Stack CoreS3](https://docs.m5stack.com/en/core/CoreS3)
- [VOICEVOX](https://voicevox.hiroshiba.jp/)
- [Ollama](https://ollama.com/)
- [faster-whisper](https://github.com/SYSTRAN/faster-whisper)
