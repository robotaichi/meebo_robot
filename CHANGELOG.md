# 変更履歴・ロールバック記録 (CHANGELOG)

このファイルは「ミーボ (Meebo)」のすべての変更履歴と、任意の時点へ安全にロールバックするための手順を記録します。

## ロールバック手順（共通）

特定のタグまたはコミットへ戻す場合：

```bash
# 変更履歴のタグ一覧を確認
git tag -l

# 指定したタグの状態へ戻す（作業ツリーを完全復元）
git checkout <タグ名>
# または main ブランチを指定コミットまで巻き戻す場合:
# git reset --hard <コミットハッシュまたはタグ名>

# もし firmware/main/meebo_config.h がプレースホルダーに戻った場合は、
# ローカル環境に合わせて WiFi SSID/PASS とサーバーIPを設定してください。
```

---

## 履歴一覧

### [Baseline] 2026-11-30 22:57 — リアルタイム化・顔認識実装前のバックアップ
- **Git タグ**: `backup/pre-realtime-v2` (コミット `23a1fd8`)
- **内容**:
  - `main` ブランチの最新コミット (`23a1fd8`: ローカルサーバー HTTP POST 版) にロールバック用タグ `backup/pre-realtime-v2` を付与。
  - 作業開始時にワークスペース上に存在していた未コミット差分（Gemini API 直結の試験実装）を [docs/rollback_patches/2026-11-30_pre_v2_gemini_direct_wip.patch](docs/rollback_patches/2026-11-30_pre_v2_gemini_direct_wip.patch) に退避（`meebo_config.h` の機密情報は除外）。
- **ロールバック方法**:
  - HTTPローカルサーバー版 (`23a1fd8`) へ戻す: `git reset --hard backup/pre-realtime-v2`
  - 直前の Gemini 直結 WIP 版へ戻す: `git reset --hard backup/pre-realtime-v2 && git apply docs/rollback_patches/2026-11-30_pre_v2_gemini_direct_wip.patch`

### [Step 2] 2026-11-30 23:02 — CoreS3 8MB Quad PSRAM有効化 & GC0308内蔵カメラ実機検証完了
- **変更ファイル**:
  - `firmware/sdkconfig.defaults`: 8MB Quad PSRAM (`CONFIG_SPIRAM_MODE_QUAD=y`, `CONFIG_SPIRAM_IGNORE_NOTFOUND=y`) および GC0308 カメラ設定を追加
  - `firmware/main/idf_component.yml`: `espressif/esp32-camera` と `espressif/esp_websocket_client` を追加
  - `firmware/main/camera.h`, `firmware/main/camera.c`: CoreS3 内蔵カメラ (GC0308) ドライバ & JPEG キャプチャ実装
- **実機確認結果**:
  - 8MB Quad PSRAM (80MHz) 正常認識 (`free ~8MB`)
  - I2C `0x21` にて GC0308 カメラ検出、320x240 RGB565 フレーム取得 & JPEG 変換成功
  - マイク (ES7210)・LCD・WiFi との同時動作を確認
  - GPU VOICEVOX (`0.14.4` CUDA) 実測 **198ms**（CPU版 1289ms から 6.5 倍高速化）
  - `faster-whisper small` (CUDA float16, beam=1) 実測 **107ms**
  - Ollama `qwen2.5:3b` 実測 **256ms**

### [Step 3 & 4] 2026-11-30 23:07 — リアルタイム WebSocket 会話サーバー & 顔認識エンジン・管理画面を実装
- **変更ファイル**:
  - `server/config.py`: GPU VOICEVOX 優先接続・高速 LLM (`qwen2.5:3b`)・顔認識パラメータ設定を追加
  - `server/stt.py`: ディスク I/O なしのインメモリ PCM16 → `faster-whisper` CUDA 高速認識 (`~100ms`)・ハルシネーションフィルタを実装
  - `server/llm.py`: Ollama ストリーミング文分割生成・顔認識挨拶生成・音声コマンドによる顔登録判定を実装
  - `server/tts.py`: GPU VOICEVOX (`:50022`) 自動優先 + CPU版 (`:50021`) フォールバック・生 PCM16 出力・フレーズキャッシュを実装
  - `server/memory.py`: SQLite スレッドセーフ化・ChromaDB 例外耐性強化
  - `server/face_rec.py`: OpenCV YuNet + SFace による顔検出・128次元顔識別・在席/不在ステートマシン（「おかえり」自動挨拶トリガー）を実装
  - `server/main.py`: `WS /ws/meebo` 双方向リアルタイムストリーミングエンドポイント & Web 管理コンソール (`GET /`) を実装
  - `server/start.sh`: GPU VOICEVOX 自動起動 + FastAPI 起動スクリプトへ更新
  - `server/requirements.txt`: `websockets`, `numpy`, `opencv-python-headless`, `pillow` を追加
- **確認結果**:
  - YuNet + SFace モデル読み込み・推論スモークテスト OK
  - ストリーミング LLM (`qwen2.5:3b`) & 顔認識挨拶生成 (`おかえり、たいち！`) 動作確認 OK

### [Release v2.0] 2026-11-30 23:16 — リアルタイム高速音声会話 & 顔認識「おかえり」機能 実機検証完了
- **Git タグ**: `release/v2.0-realtime-face`
- **変更ファイル**:
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`: WebSocket 双方向リアルタイム音声送受信（PSRAM 256KB スピーカーリングバッファ + 3×線形補間アップサンプリング + 音声波形連動口パク + 128KB 上りリングバッファ + 低優先度カメラ顔認識送信タスク）を新規実装
  - `firmware/main/audio.h`, `firmware/main/audio.c`: 320ms プリロールリングバッファと 32ms チャンク即時配信コールバックを追加（語頭・語尾欠けを防止）
  - `firmware/main/main.c`: 既存の表情アニメーション (`display.c`) を完全維持しつつ、ハンズフリー VAD + タップ併用 + バージイン割り込み + 顔認識プッシュ挨拶（「おかえり」時の笑顔演出付き）を統合
  - `firmware/main/settings.h`, `firmware/main/settings.c`: 設定パネルに「自動会話 ON/OFF（NVS保存）」と「顔を登録する」ボタンを追加
  - `firmware/main/camera.c`: GC0308 の自動露出/自動ゲイン/ホワイトバランスを最適化、無害な `cam_hal` 警告を抑制
  - `firmware/sdkconfig.defaults`: CPU 240MHz 化 + 8MB Quad PSRAM 有効化
  - `firmware/main/CMakeLists.txt`: `realtime.c`, `camera.c` を組み込み
  - `server/main.py`, `server/stt.py`: LLM ストリーミングタスクの並列実行修正 (`asyncio.create_task`)、Whisper ハルシネーション抑制強化
  - `README.md`: v2 構成・セットアップ手順・実測速度を反映
- **実機検証結果**:
  - M5Stack CoreS3 実機へビルド・書き込み成功（8MB Quad PSRAM 動作、空き約 7.3MB）
  - 実機発話 → STT (`259ms`) → LLM (`qwen2.5:3b`) → GPU VOICEVOX (`73ms`) → CoreS3 再生開始まで **`544ms`** を実測
  - CoreS3 内蔵カメラ (GC0308) からの JPEG 映像配信 (`HTTP 200`) と Web 管理画面 (`http://192.168.8.189:8000/`) 動作確認 OK
  - `POST /api/speak` による「おかえり、たいち！ミーボだよ！」の笑顔＋口パク再生 OK
- **ロールバック方法**:
  - 本リリースへ戻す: `git checkout release/v2.0-realtime-face`
  - 実装前の安定版へ戻す: `git reset --hard backup/pre-realtime-v2`



