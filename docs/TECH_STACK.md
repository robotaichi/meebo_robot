# ミーボ (Meebo) 技術スタック・使用ツール一覧

- **最終更新日**: 2026-12-05
- **対象バージョン**: Release `v5.0.2` (`release/v5.0.2-exact-weekday-and-clean-clock`)

このドキュメントは、会話型 AI ロボット「ミーボ (Meebo)」を構成するすべてのハードウェア・ファームウェア・ローカル AI サーバー・24時間クラウドサーバー・記憶基盤・開発／デプロイツールについて、**名称・実測バージョン・用途**を一覧化したものです。

---

## 1. システム全体構成

```mermaid
flowchart LR
    subgraph Edge["M5Stack CoreS3 (ESP32-S3)"]
        MIC["ES7210 マイク"]
        CAM["GC0308 カメラ"]
        LCD["ILI9342C 320x240 LCD + FT6336 タッチ"]
        SPK["AW88298 スピーカーアンプ"]
        NVS["ESP32 NVS (設定 / WSS URL / フェイルセーフ予定)"]
    end

    subgraph Local["自宅 GPU サーバー (Ubuntu 24.04 / RTX 3060 12GB)"]
        FAST["FastAPI + Uvicorn (WebSocket / REST / 管理UI)"]
        VAD["Silero VAD"]
        STT["faster-whisper (small / CUDA int8)"]
        VID["CAM++ 声紋認識 (ONNX)"]
        FACE["YuNet + SFace 顔認識 (OpenCV)"]
        LLM["Ollama gemma3:12b"]
        TTS["VOICEVOX Engine GPU (ずんだもん 24kHz)"]
        DB["SQLite (会話履歴 + WALスケジューラ) / ChromaDB"]
    end

    subgraph Cloud["24時間クラウド (Google Cloud Run 東京)"]
        CR["FastAPI + Docker (2 vCPU / 2GiB)"]
        GEM["Gemini 3.5 Flash (STT + 会話LLM)"]
        VVC["VOICEVOX Core 0.17.1 (CPU ずんだもん 24kHz)"]
    end

    subgraph Ext["外部サービス / 記憶基盤"]
        SHEET["Google スプレッドシート + GAS v3"]
        METEO["Open-Meteo API / ip-api.com"]
        CF["Cloudflare Quick Tunnel"]
    end

    Edge <-- "自宅 Wi-Fi (LAN WS)" --> Local
    Edge <-- "外出先 / PC電源OFF時 (WSS 自動切替)" --> Cloud
    Local <--> SHEET
    Cloud <--> SHEET
    Local --> METEO
    Cloud --> METEO
    Local --> CF
```

---

## 2. ハードウェア構成

### 2-1. ロボット本体（エッジデバイス）

| 部品 / チップ | 仕様・型番 | 用途 |
|---|---|---|
| マイコンボード | **M5Stack CoreS3** (ESP32-S3, Dual-Core 240MHz, 16MB Flash, 8MB Quad PSRAM) | ミーボ本体。音声入出力・画面アニメーション・タッチ・Wi-Fi・NVS 永続化を実行 |
| ディスプレイ | **ILI9342C** (320×240 IPS LCD, SPI 40MHz) | 表情アニメ・吹き出しスクロール・天気/イベント演出・時刻・バッテリー表示 |
| タッチパネル | **FT6336** (I2C `0x38`) | スワイプダウン設定画面・なでなで反応・じゃんけんボタン・おやすみ解除 |
| マイク ADC | **ES7210** (I2C `0x40`, I2S 48kHz→16kHz 3:1 ダウンサンプリング) | ハンズフリー音声取得・320ms プリロール録音 |
| スピーカーアンプ | **AW88298** (I2C `0x36`, I2S 48kHz 補間再生) | ずんだもん音声・歌・口笛・エラー内蔵音声・チャイム音の再生 |
| 内蔵カメラ | **GC0308** (QVGA 320×240, RGB565 → JPEG) | 定期顔認識（「おかえり！」挨拶）・設定画面からの顔登録 |
| 電源管理 IC | **AXP2101** (I2C `0x34`) | バッテリー残量 (%)・電圧・充電状態 (VBUS/CHG) 監視・電源レール管理 |
| GPIO 拡張 IC | **AW9523** (I2C `0x58`) | LCD リセット・バックライト制御 |

### 2-2. 自宅 AI サーバー用ホスト PC

| 項目 | 実測仕様 / バージョン | 用途 |
|---|---|---|
| OS | **Ubuntu 24.04.5 LTS** (Linux Kernel `7.0.0-44-generic`) | 自宅ローカルサーバー稼働環境・ファームウェア開発環境 |
| GPU | **NVIDIA GeForce RTX 3060** (12,288 MiB VRAM / Driver `615.71.09`) | Ollama LLM・VOICEVOX GPU・faster-whisper CUDA の高速ローカル推論 |

---

## 3. エッジ・ファームウェア (`firmware/`)

| ツール / ライブラリ | バージョン | 用途 |
|---|---|---|
| **ESP-IDF** | `v5.2.3` | ESP32-S3 公式 C/C++ フレームワーク（FreeRTOS, Wi-Fi, NVS, SNTP, PM/DFS, I2S, SPI, I2C） |
| **xtensa-esp-elf-gcc** | `13.2.0` (`esp-13.2.0_20230928`) | ESP32-S3 向けクロスコンパイラ |
| **esptool.py** | `v4.11.0` | USB シリアル (`/dev/ttyACM0`) 経由のファームウェア書き込み |
| **espressif/esp_websocket_client** | `1.8.0` | 自宅 LAN (`ws://`)・クラウド (`wss://` + `esp_crt_bundle`) 双方向リアルタイム音声通信 |
| **espressif/esp32-camera** | `2.2.0` | GC0308 カメラ制御・PSRAM フレーム取得 |
| **espressif/esp_jpeg** | `1.3.2` | カメラ画像の JPEG エンコード（顔認識用送信） |
| **cJSON** | ESP-IDF 同梱 | サーバーとの JSON 制御プロトコル（イベント・予定同期・テレメトリ）の解析・生成 |
| **ESP32-S3 PM / DFS (`esp_pm`)** | ESP-IDF 同梱 (`CONFIG_PM_ENABLE=y`) | 240MHz↔80MHz 動的周波数スケーリングによる無遅延省電力化 |
| **Wi-Fi Modem Sleep (`WIFI_PS_MIN_MODEM`)** | ESP-IDF 同梱 | 非充電・無音待機中のみ省電力化し、発声検知で即 `WIFI_PS_NONE` へ復帰 |
| **IMA-ADPCM デコーダ（自前実装）** | 4-bit / 24kHz | 本体フラッシュ内蔵のサーバーエラー用ずんだもん音声 (`error_voice_adpcm.h`, 56KB) のオフライン再生 |
| **エッジ・フェイルセーフスケジューラ (`scheduler_edge.c`)** | NVS (`meebo_sched`) | サーバー切断・障害・ファーム書き換え後でもタイマー／アラーム／時報を内蔵チャイムで確実に実行 |
| **SNTP (`ntp.nict.jp` / `time.google.com`)** | ESP-IDF 同梱 | 日本標準時 (JST) 時刻同期（WebSocket `welcome` の `unix_ts` による即時同期も併用） |

---

## 4. 自宅ローカル AI サーバー (`server/`)

### 4-1. ランタイム・Web フレームワーク

| ツール / ライブラリ | バージョン | 用途 |
|---|---|---|
| **Python** | `3.12.3` (`server/venv`) | サーバーアプリ実行環境 |
| **FastAPI** | `0.165.0` | WebSocket (`/ws/meebo`)・REST API (`/health`, `/api/schedules` 等)・管理ダッシュボード |
| **Uvicorn** | `0.55.0` | 非同期 ASGI サーバー（ポート `8000`） |
| **websockets** | `17.4` | CoreS3 との低遅延双方向バイナリ／JSON ストリーミング |
| **Pydantic** | `2.14.4` | REST API リクエストのスキーマ検証 |
| **HTTPX** | `0.29.0` | VOICEVOX・Google Apps Script・Open-Meteo への非同期／同期 HTTP 通信 |
| **NumPy** | `2.5.5` | PCM 音声ゲイン正規化・チャイム音／口笛合成・声紋／顔特徴ベクトル計算 |

### 4-2. AI・音声・画像モデル

| 技術 / モデル | バージョン / ファイル | 実行デバイス | 用途 |
|---|---|---|---|
| **Ollama** | `0.30.10` (`ollama` Python SDK `0.6.3`) | GPU (RTX 3060) | ローカル LLM・Embedding モデルの常駐推論エンジン |
| **gemma3:12b** | `8.1 GB` (Ollama) | GPU (~6.8GB VRAM) | 会話応答ストリーミング生成・音声メモ抽出・即興歌詞生成・発話補正 |
| **nomic-embed-text** | `274 MB` (Ollama) | GPU/CPU | ChromaDB 長期記憶検索用のテキスト埋め込みベクトル生成 |
| **faster-whisper** + **CTranslate2** | `1.2.1` / `4.9.1` (`small` / `int8`) | GPU (OOM時自動CPU退避) | 日本語音声認識 (STT, 約100ms推論)＋同音異義語辞書補正 |
| **Silero VAD** | `faster-whisper` 同梱 ONNX | CPU | 32ms フレーム単位のリアルタイム人間発話区間検出（ハンズフリー会話） |
| **VOICEVOX Engine (GPU版)** | `0.14.4` (ポート `50022`) | GPU (~1.2GB VRAM) | ずんだもん (`speaker=3`, `speed=0.90`, 24kHz) の高速日本語音声合成・歌唱・かな変換 |
| **ONNX Runtime** | `1.32.0` | CPU | 声紋認識モデル (`CAM++`) の高速推論 |
| **CAM++ Speaker Verification** | `campplus_sv.onnx` (27MB) | CPU (ONNX) | 話者の声紋識別（誰が話しかけているかを自動判別） |
| **OpenCV (`opencv-python-headless`)** | `5.1.0.95` | CPU | カメラ画像のデコードおよび顔検出・顔認識パイプライン |
| **YuNet** / **SFace** | `face_detection_yunet_2023mar.onnx` / `face_recognition_sface_2021dec.onnx` | CPU (OpenCV) | CoreS3 カメラ映像からの顔検出と個人識別（「おかえり！」挨拶） |

### 4-3. データ永続化・記憶・スケジュール管理

| ツール / ライブラリ | バージョン / ファイル | 用途 |
|---|---|---|
| **SQLite 3** (Python 標準) | `server/miibo.db` | セッション・短期会話履歴・ユーザープロフィールのローカル永続化 |
| **SQLite 3 (WAL + `synchronous=FULL`)** | `server/scheduler.db` | タイマー・アラーム・ボイスリマインダー・ストップウォッチ・時報の耐障害永続化 |
| **ChromaDB** | `1.5.9` (`server/chroma/`) | 過去会話のセマンティック長期記憶検索（最新スプレッドシート記憶メモと矛盾する古い履歴は自動除外） |

### 4-4. 外部連携 API

| サービス | 認証 / 料金 | 用途 |
|---|---|---|
| **Open-Meteo API** | APIキー不要・無料 | 現在地および指定都市の現在天気＋3日間予報（気温・降水確率・WMOコード）取得 |
| **ip-api.com** | APIキー不要・無料 | サーバー起動時の現在地（都市名・緯度経度）自動推定 |

---

## 5. 24時間クラウドサーバー (`cloud_server/`)

PC の電源が OFF のときや外出先のテザリング接続時に、CoreS3 が 6 秒で自動フェイルオーバーして会話を継続するためのクラウドサーバーです。

| ツール / サービス | バージョン / 仕様 | 用途 |
|---|---|---|
| **Google Cloud Run** | 東京リージョン (`asia-northeast1`) / `2 vCPU` / `2 GiB RAM` / `min=0, max=1` / timeout `3600s` | 24時間稼働サーバーのホスティング（`meebo-cloud-230845618517.asia-northeast1.run.app`） |
| **Docker** | Base Image: `python:3.11-slim` | コンテナビルド（非 root ユーザー `meebo` UID 1000 で実行） |
| **Gemini API** | `gemini-3.5-flash` (フォールバック: `gemini-2.5-flash`) | クラウド側の日本語音声認識 (STT)・会話生成 (LLM)・しりとり読み取得 |
| **VOICEVOX Core** | `0.17.1` (`onnxruntime 1.17.3` + `OpenJTalk 1.11` + `0.vvm` ずんだもん) | クラウド上でも自宅と同じずんだもん声 (24kHz, 約0.66秒/文) を自前合成 |
| **edge-tts** / **gTTS** / **ffmpeg** | `requirements.txt` + Debian `ffmpeg` | VOICEVOX 初期化不可・極低速 CPU 環境用の安全フォールバック TTS |
| **FastAPI** + **Uvicorn** + **HTTPX** + **NumPy** | `cloud_server/requirements.txt` | WebSocket (`/ws/meebo`)・ヘルスチェック (`/healthz`, `/api/cloud/status`)・軽量 VAD・スケジューラ |
| **自前セキュリティガード (`security.py`)** | 定数時間トークン認証 + レート制限 + 自動 BAN | HTTPS/WSS 強制・HSTS・ブルートフォース5回失敗で15分自動遮断・同時接続1台制限 |

---

## 6. 記憶管理・コントロールセンター (`server/gas/Code.gs`)

| ツール / 技術 | バージョン | 用途 |
|---|---|---|
| **Google スプレッドシート** | — | 会話履歴・覚えておくべき記憶メモ（最優先確定記憶）・本体設定・言い間違い辞書・カスタム曲・ステータス・リモコンコマンドの一元管理 UI |
| **Google Apps Script (GAS)** | **GAS v3** (`server/gas/Code.gs`) | ローカルサーバーおよび Cloud Run から HTTPS 経由でスプレッドシートを読み書きする Web App API（記憶メモの追加・修正・削除 CRUD 対応） |

---

## 7. ネットワーク・開発・デプロイツール

| ツール | 実測バージョン | 用途 |
|---|---|---|
| **Google Cloud CLI (`gcloud`)** | `594.0.1` (`~/google-cloud-sdk`) | ローカル PC から Google Cloud Run (`robotaichi` / `asia-northeast1`) への自動ビルド＆デプロイ |
| **Cloudflare Tunnel (`cloudflared`)** | `2026.11.2` | 自宅 GPU サーバーを外出先から安全に利用するための暗号化 Quick Tunnel (`wss://`) |
| **Git** / **GitHub** | `git 2.43.0` (`robotaichi/meebo_robot`) | ソースコード管理・リリースタグによる任意バージョンへのロールバック管理 |
| **pyserial** | Python 環境同梱 | CoreS3 シリアルログ確認・RTS リセット制御 |

---

## 8. 現行バージョン・コスト概要

| 構成要素 | 現行バージョン / リビジョン | ランニングコスト |
|---|---|---|
| CoreS3 ファームウェア | `v5.0.2` (`release/v5.0.2-exact-weekday-and-clean-clock`) | 0円 |
| 自宅ローカル AI サーバー | `v5.0.2` (Ollama + VOICEVOX GPU + faster-whisper) | 0円（電気代のみ） |
| 24時間クラウドサーバー (Cloud Run 東京) | `meebo-cloud-00007-99z` | 自宅 PC 稼働中は 0円（クラウド WebSocket 接続時のみ無料枠: 2 vCPU で月約25時間相当） |
| Google スプレッドシート / Open-Meteo | GAS v3 / Free API | 0円 |
