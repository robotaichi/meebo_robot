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

### [Release v2.1] 2026-11-30 23:30 — 音質・速度修正(24kHz高音質) / 口元ゴミ除去 / 音量バー非表示 / 新考え中アニメ / Gemma3 12B化
- **Git タグ**: `release/v2.1-audio-thinking-gemma3`
- **変更ファイル**:
  - `firmware/main/audio.c`: I2S DMA を `dma_desc_num=6, dma_frame_num=512` へ変更し、`audio_spk_play()` に全バイト書き込み保証ループを追加（倍速・ガビガビの原因だった部分書き込みを解消）
  - `firmware/main/realtime.c`: WebSocket 継続フレーム (`op_code=0x00`)・奇数バイト境界キャリー対応、24kHz ネイティブ入力（2×線形補間→48kHz）と 170ms ジッター吸収プリバッファ・384KB PSRAM リングバッファを実装
  - `firmware/main/camera.c`: `fb_count=1` + `CAMERA_GRAB_WHEN_EMPTY` へ変更し、音声再生中のカメラ DMA / PSRAM 帯域干渉（`FB-SIZE` / `FB-OVF`）を完全排除
  - `firmware/main/display.h`, `firmware/main/display.c`:
    - `display_draw_balloon(NULL)` のクリア開始位置を口の上端 (`MOUTH_Y - 18`) まで拡張し、`display_draw_mouth()` で口パク内部状態もリセット（喋り終わり後の口元ゴミ残りを完全解消）
    - 新規「考え中」アニメーション `display_draw_thinking()` / `display_clear_thinking()` を実装（斜め上を見る視線移動 + 「うーん」の小さな丸口 + 右上の思考バブル ○○○）
  - `firmware/main/main.c`, `firmware/main/settings.c`: テスト用音量バー (`display_draw_db_gauge`) を非表示化、新しい考え中アニメーションを接続
  - `server/config.py`, `server/llm.py`, `server/main.py`:
    - LLM を完全無料ローカル高精度モデル **`gemma3:12b`** (`num_ctx=2048`) へアップグレード
    - TTS を VOICEVOX ネイティブ **24kHz** (`SPEECH_SPEED=0.90`)・1024B チャンク配信へ変更
  - `README.md`: v2.1 の構成 (`gemma3:12b`, 24kHz TTS, 新考え中アニメ) に更新
- **実機検証結果**:
  - 24kHz 音声 (`230400B = 4.80s`) が実時間 ~5.0s で 1.00 倍速・途切れなし・カメラ DMA 干渉ゼロで再生されることを確認
  - カメラ JPEG 配信 (`HTTP 200`)・`gemma3:12b` VRAM 収容 (`10.0GB / 12.0GB`) を確認
- **ロールバック方法**:
  - v2.1 へ戻す: `git checkout release/v2.1-audio-thinking-gemma3`
  - v2.0 へ戻す: `git checkout release/v2.0-realtime-face`
  - v2 実装前へ戻す: `git reset --hard backup/pre-realtime-v2`

### [Release v2.2] 2026-11-30 23:41 — お出かけ用リモート WSS 接続基盤・トークン認証・LAN/外出自動切替を実装
- **Git タグ**: `release/v2.2-remote-wss`
- **変更ファイル**:
  - `server/tunnel.py`: 外部アクセス用トークン自動生成 (`server/.auth_token`)・リモート URL 管理 (`MEEBO_REMOTE_URL` / `server/.tunnel_url`)・ローカル/外部アクセス判定を実装
  - `server/main.py`: 外部アクセス向け認証ミドルウェア (`?token=` / Cookie / `X-Meebo-Token`)、WebSocket 接続時の `remote_ws_url` 自動配布、管理画面へのお出かけトンネルバー追加
  - `server/start.sh`: `cloudflared` Quick Tunnel 自動起動＆ URL 抽出を追加（DNS ブロック時は警告出力して継続）
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`:
    - `wss://` TLS 接続 (`esp_crt_bundle_attach`) に対応
    - 自宅 LAN 接続時にサーバーから最新のお出かけ WSS URL を自動受信して NVS (`meebo_net/remote_ws`) に保存
    - 自宅 Wi-Fi (`WIFI_SSID_1`) 時は LAN 優先、テザリング (`WIFI_SSID_2`) 時は自動で WSS へ切替、未接続継続時は LAN↔WSS 自動フォールバック
    - 外出先 (WSS) 時はジッター吸収プリバッファを 256ms、カメラ送信間隔を 4.5 秒へ自動最適化
  - `firmware/main/settings.c`, `firmware/main/main.c`: 設定パネルに `WSS: AUTO / ON` 切替ボタンを追加、WiFi アイコンタップ時に `LAN:OK` / `WSS:OK` を表示
  - `firmware/main/meebo_config.h.example`, `.gitignore`: 固定リモート URL 例と `.auth_token` / `.tunnel_url` 除外を追加
- **確認結果**:
  - CoreS3 ビルド・書き込み・自宅 LAN 接続 OK
  - 外部アクセス認証検証 OK（トークン無し `403` / トークン付き `200` / 自宅 LAN `200`）
  - 現地環境確認: 自宅 DNS (AdGuard Home 等) にて `api.trycloudflare.com` が `0.0.0.0` でブロックされていることを確認。許可リスト追加 (`@@||trycloudflare.com^`) または Tailscale Funnel / Cloudflare Named Tunnel 連携で即外出利用可能
- **ロールバック方法**:
  - v2.2 へ戻す: `git checkout release/v2.2-remote-wss`
  - v2.1 へ戻す: `git checkout release/v2.1-audio-thinking-gemma3`

### [Release v2.3] 2026-11-30 23:54 — Silero VAD v6 騒音完全除外自動聞き取り / Googleスプレッドシート記憶連携 / 考え中アニメ刷新
- **Git タグ**: `release/v2.3-silero-vad-sheets`
- **変更ファイル**:
  - `server/vad_engine.py`: `Silero VAD v6` (ONNX, 32ms フレーム) + 2段 250Hz ハイパスフィルタ + 動的ノイズ床 + 512ms プリロールによる人間音声専用リアルタイム検出器を実装（電子レンジ・洗濯機・換気扇・ドア音 0% 誤検知、騒音下での人声 100% 検知を検証）
  - `server/sheets_memory.py`, `server/gas/Code.gs`: Google スプレッドシート (`1ssDS12qmJWC34CsJGQSWCH1LSwMWI2H17ieHqJZG0kA`) の `会話履歴`・`記憶メモ` シートと非同期双方向同期し、キャッシュ経由でゼロ遅延の文脈注入を実現
  - `server/main.py`: `PKT_AUDIO_STREAM (0x04)` 常時ストリーム受信と Silero VAD 自動聞き取り制御、スプレッドシート文脈統合＆非同期追記、管理画面への「Silero VAD 感度設定」「Google スプレッドシート連携パネル (Code.gs コピー機能付き)」を追加
  - `firmware/main/display.c`: 考え中アニメーションを刷新（不評だった小さい片目・穴あき丸口・丸3つ思考バブルを撤廃し、元の大きな白楕円目 `42x50` を保ったまま「コテンと首かしげ＋上目視線きょろきょろ＋ときどきまばたき＋引き締め口」へ変更）
  - `firmware/main/audio.h`, `firmware/main/audio.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - 常時 16kHz 音声ストリーム送信 (`PKT_AUDIO_STREAM = 0x04`) によりタッチ不要の自動聞き取りを実現（外出 WSS 時は音声帯域ゲートでギガ節約）
    - 考え中吹き出しのドットアニメーション (`考え中.` → `考え中..` → `考え中...`) を追加
    - `rt_tx_task` の CPU 0 Watchdog 防止と NVS 無効キャッシュ URL の自動クリーンアップを実装
  - `.gitignore`: `server/.sheets_config.json`, `server/google_service_account.json` を追加
- **実機検証結果**:
  - CoreS3 実機へビルド・書き込み・常時ストリーム接続 (`connected=True`, `last_prob=0.005`, Watchdog ゼロ) を確認
  - Silero VAD ユニットテスト: 電子レンジ・洗濯機・換気扇すべて `[]` (誤検知 0%)、人声および電子レンジ騒音下の人声 100% 検知を確認
- **ロールバック方法**:
  - v2.3 へ戻す: `git checkout release/v2.3-silero-vad-sheets`
  - v2.2 へ戻す: `git checkout release/v2.2-remote-wss`
  - v2.1 へ戻す: `git checkout release/v2.1-audio-thinking-gemma3`

### [Fix v2.3.1] 2026-11-30 23:59 — 管理画面の Code.gs コピー非HTTPS対応 & 初回スプレッドシート自動バックフィル
- **変更ファイル**: `server/main.py`
  - `http://192.168.8.189:8000/`（非 HTTPS）環境でも「📋 Code.gs をコピー」が確実に動くよう `textarea` フォールバックを追加
  - 初回 Web App URL 登録時に直近のローカル会話履歴を自動でスプレッドシートへ書き込む処理を追加

### [Release v2.4] 2026-12-01 00:05 — Silero VAD CoreS3マイク(+20dB)最適化 / 上目づかいジト目考え中アニメ & ちらつき解消
- **Git タグ**: `release/v2.4-vad-preamp-jitome`
- **変更ファイル**:
  - `server/vad_engine.py`, `server/main.py`:
    - CoreS3 (ES7210) の低レベル生マイク向けに **+20dB (×10倍) ソフトウェアプリアンプ** を追加
    - 短い挨拶（「こんにちは」等）を確実に拾えるよう `prob_start=0.58`, `min_speech_rms=0.012`, `onset_frames=3`, `min_utterance_frames=4` へ実機チューニング
    - 電子レンジ・洗濯機・換気扇・静寂ノイズはすべて誤検知 0% (`prob <= 0.25`) を維持
  - `firmware/main/display.c`, `firmware/main/main.c`:
    - 考え中アニメーションを **「上目づかいのジト目（半目）で斜め上をじっくり見て『うーん…』波口で考える顔」** へ刷新
    - ほっぺ・吹き出し領域と完全非干渉の一括 SPI 転送キャンバス化＋400ms 吹き出し再描画の廃止により、ちらつきを完全に解消
- **実機検証結果**:
  - Cloudflare Quick Tunnel 開通・外部トークン認証 (`403`/`200`)・CoreS3 への NVS 自動同期 OK
  - CoreS3 実機接続 + プリアンプ後 Silero VAD ストリーム (`last_prob=0.685`, `last_rms=0.0152`) を確認
- **ロールバック方法**:
  - v2.4 へ戻す: `git checkout release/v2.4-vad-preamp-jitome`
  - v2.3 へ戻す: `git checkout release/v2.3-silero-vad-sheets`

### [Release v2.5] 2026-12-01 00:08 — 音声ストリーム途絶バグ完全修正 / VAD普段声感度最適化(+25dB) / 「きいてるよ」頷きアニメ実装
- **Git タグ**: `release/v2.5-listening-anim-vad-fix`
- **変更ファイル**:
  - `firmware/main/audio.c`: `audio_set_stream_callback()` が毎フレーム (16ms) 同じコールバックで呼ばれた際に `s_always_pos = 0` リセットしていた致命的バグを修正（「きいてるよ」が終わらない問題を完全解消）
  - `server/vad_engine.py`, `server/main.py`: CoreS3 マイクプリアンプを `+25dB (×18倍)`、`prob_start=0.50`, `min_speech_rms=0.018`, `end_silence_frames=16 (512ms)` へ最適化（普段の自然な声の大きさで即反応＆話し終わり 0.5 秒で即認識完了、電子レンジ・洗濯機・換気扇の誤検知 0% を維持）
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`: 聞き取り中アニメーション `display_draw_listening()` / `display_clear_listening()` を実装（声の大きさに合わせてパッチリ頷く目＋やさしい微笑み口、ちらつき 0%）
- **実機検証結果**:
  - Google スプレッドシート (`Meebo`) 連携成功 (`connected=True`) を確認
  - 連続サンプリングで CoreS3 → サーバー Silero VAD への音声ストリーム途絶ゼロ・リアルタイム更新を確認
- **ロールバック方法**:
  - v2.5 へ戻す: `git checkout release/v2.5-listening-anim-vad-fix`
  - v2.4 へ戻す: `git checkout release/v2.4-vad-preamp-jitome`

### [Release v2.6] 2026-12-01 00:19 — STT 無音誤廃棄バグ修正 / VOICEVOX 本物メロディ歌唱 & 無茶ぶり全力対応
- **Git タグ**: `release/v2.6-stt-fix-sing-playful`
- **変更ファイル**:
  - `server/stt.py`:
    - 録音開始されたのに返答せず終わる原因だった `if rms < 0.004: return ""` を `0.0003` へ緩和し、CoreS3 の小さい生音声を最大 30 倍の自動ピーク正規化で引き上げてから Whisper へ渡すよう修正
    - Whisper 内部 VAD で空になった場合の `vad_filter=False` 即フォールバックを追加（極小音量での 0ms 空返却を完全解消）
  - `server/singer.py`: VOICEVOX の各モーラ `pitch` (Hz) と `vowel_length` を制御して本物の音階メロディで歌う歌唱エンジンを新規実装（きらきら星・かえるのうた・チューリップ・ハッピーバースデー・ミーボのうた ＋ 任意テーマの即興作詞ソング対応）
  - `server/llm.py`: モノマネ・ダジャレ・なぞなぞ・早口言葉・ツンデレ・関西弁・応援・しりとり等の無茶ぶりに断らずノリノリで応えるプロンプト・文字数自動拡張（最大 65 文字）および即興歌詞生成を追加
  - `server/main.py`: 歌唱リクエスト自動ルーティング・スプレッドシート履歴保存連携を統合
- **検証結果**:
  - 極小音量 STT テスト (`'何か歌って'` 100% 認識)・きらきら星＆ラーメン即興ソング 24kHz メロディ合成・無茶ぶり応答（猫モノマネ・ダジャレ・ツンデレ）すべて合格
  - CoreS3 接続 (`True`)・Google スプレッドシート (`Meebo`, 20件同期)・Cloudflare お出かけトンネル自動開通を確認
- **ロールバック方法**:
  - v2.6 へ戻す: `git checkout release/v2.6-stt-fix-sing-playful`
  - v2.5 へ戻す: `git checkout release/v2.5-listening-anim-vad-fix`

### [Release v2.7] 2026-12-01 00:28 — 実機バッテリー・Wi-Fi SSID テレメトリ / 正確な日時・曜日・リアルタイム天気対応
- **Git タグ**: `release/v2.7-telemetry-weather`
- **変更ファイル**:
  - `firmware/main/board.h`, `firmware/main/board.c`: AXP2101 PMU (`0x34`) の VBAT ADC・Fuel Gauge を有効化し、実測バッテリー残量 (`0xA4`)・電圧 (`0x34`/`0x35`)・充電状態/充電完了/USB VBUS 有無 (`0x00`/`0x01`) を読み取る `board_read_battery()` を実装
  - `firmware/main/wifi.h`, `firmware/main/wifi.c`: 接続中 AP の電波強度 `wifi_get_rssi()` と IP アドレス `wifi_get_ip()` を追加
  - `firmware/main/realtime.c`: WebSocket 接続時および 10 秒ごとに実機テレメトリ（バッテリー残量・電圧・充電状態・Wi-Fi SSID・RSSI・IP・LAN/WSS 通信モード・スピーカー音量・自動聞き取り設定・PSRAM 空き容量）をサーバーへ自動送信
  - `server/context_info.py`: JST 正確日時（年月日・曜日・午前/午後時刻）、Open-Meteo（完全無料・APIキー不要）＋ IP 位置情報による現在地天気の 15 分バックグラウンドキャッシュ、指定都市（例:「大阪の天気」）のオンデマンド天気検索、CoreS3 実機テレメトリの統合管理を新規実装
  - `server/llm.py`, `server/main.py`: `gemma3:12b` のシステムプロンプトに最新リアルタイム情報を注入し、推測や嘘を言わず実測値で正確に回答するよう強化。Web 管理コンソール (`http://192.168.8.189:8000/`) にもバッテリー・Wi-Fi・天気のリアルタイム表示バーを追加
- **実機検証結果**:
  - CoreS3 実機 AXP2101 より実測テレメトリ受信確認（`battery_pct=100%`, `battery_mv=4132mV`, `charge_done=true`, `vbus=true`, 接続 SSID / `rssi=-38dBm` / `volume=30%`）
  - リアルタイム Q&A 全 7 問（充電残量・接続 Wi-Fi SSID・年月日/曜日/現在時刻・今日の天気と気温・明日の天気と傘判断・大阪の天気・現在音量）すべて実測値で正確に回答することを確認
- **ロールバック方法**:
  - v2.7 へ戻す: `git checkout release/v2.7-telemetry-weather`
  - v2.6 へ戻す: `git checkout release/v2.6-stt-fix-sing-playful`

### [Release v2.8] 2026-12-01 00:44 — 歌唱ノイズ修正 (log-F0) / 声紋による話者識別 / 右上バッテリーアイコン / 気分(口笛・涙・怒り・笑顔) & 文脈イベント演出アニメ
- **Git タグ**: `release/v2.8-voiceid-mood-scenes`
- **変更ファイル**:
  - `server/singer.py`:
    - VOICEVOX `audio_query` の `mora["pitch"]` に線形 Hz ではなく自然対数 `math.log(Hz)` を設定するよう修正し、無声化母音の有声化対応を追加（歌唱時のノイズを完全解消し、本物のクリアな歌声・音階メロディに修正）
    - ごきげん時・リクエスト時に滑らかな音色で口笛を吹く `synthesize_whistle_pcm16()` を新規実装
  - `server/voice_id.py`, `.gitignore`:
    - Alibaba 3D-Speaker CAM++ (ONNX, 192次元話者埋め込み) と Kaldi 互換 80次元 Log Mel Fbank による高速声紋話者識別 (`~20ms`) を実装（`server/voice_data/` を `.gitignore` へ追加）
    - 音声コマンド（「私は〇〇だよ」「〇〇って呼んで」「〇〇の声を覚えて」）および管理画面から声紋を登録でき、話しかけた人の声に応じて呼び名を自動切替
  - `server/mood_scene.py`:
    - 気分スコア (`-100..+100`) と 4 状態（`normal` / `happy` / `sad` / `angry`）を実装。会話内容（褒める・楽しい・ひどい言葉・謝罪）で動的に変動し、超ごきげん時は口笛を吹く
    - 会話文脈に応じた 7 種の特別演出シーン（誕生日・クリスマス・七夕・夜空・快晴/鳥・雨/傘・台風/強風＆目回し）を自動判定
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/settings.c`, `firmware/main/main.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`:
    - Wi-Fi アイコンを左 (`x=264`) へシフトし、右隣 (`x=282..317`) に実測バッテリー残量・充電状態（稲妻マーク・残量色分け）を正確に表示するバッテリーステータスアイコンを実装（3秒ごと差分更新・タップで Wi-Fi＋バッテリー残量スクロール表示）
    - 気分表情アニメーション（笑顔 `⌒ ⌒`・涙ぽろぽろ・怒り眉＋脈打つ `💢`・口笛 `♪`＋丸口）と 7 種のイベント／天気／時間帯アニメーション（パーティーハット＆紙吹雪・サンタ帽＆雪＆イルミ・天の川＆短冊・三日月＆星・太陽＆飛ぶ鳥・傘＆ザーザー雨・強風＆ぐるぐる渦巻き目 `@_@`）をすべてちらつき 0% の非干渉キャンバスで実装
  - `server/llm.py`, `server/main.py`: 声紋識別された相手名・現在の気分をプロンプトへ反映。STT と声紋識別を並列実行（遅延 0ms）、管理画面に声紋登録カードと気分・演出ワンクリックテストカードを追加
- **実機検証結果**:
  - 歌唱修正テスト: 「きらきら星」4.93s 合成・クリッピング `0.00%`・Whisper 歌詞認識 `「キラキラ光る、お空の星よ」` 100% 確認
  - 声紋識別テスト: 3 話者別文テスト全問正解（同一話者 `0.75〜0.79` vs 別話者 `0.17〜0.51`, 処理時間 `18〜32ms`）
  - CoreS3 実機書き込み・接続・AXP2101 実測バッテリーアイコン表示・管理 API からの演出アニメーション送信＆復帰を確認
- **ロールバック方法**:
  - v2.8 へ戻す: `git checkout release/v2.8-voiceid-mood-scenes`
  - v2.7 へ戻す: `git checkout release/v2.7-telemetry-weather`

### [Release v2.9] 2026-12-01 00:56 — スプレッドシート完結コントロールセンター (GAS v2) / 発話者 `meebo` 化 / 音声認識自動補完修正 / VAD ノイズ床ロック修正
- **Git タグ**: `release/v2.9-sheets-control-stt-repair`
- **変更ファイル**:
  - `server/vad_engine.py`: 突発音や生活音で `noise_rms_ema` が急上昇し、通常音量の話し声が遮断されるバグを修正（`noise_rms_ema` 上限を `0.028` へ制限、Silero 高確信 `prob >= 0.72` 時は `min_speech_rms` のみで即通すバイパスを追加、`prob_start=0.45`, `min_speech_rms=0.014`, `onset_frames=2` へ最適化）
  - `server/stt.py`, `server/stt_corrections.json`, `server/llm.py`, `server/singer.py`:
    - Whisper デコードを `beam_size=3` + 語彙強化 `initial_prompt` へ改善
    - 2段階の聞き間違い・言い間違い自動補完修正を実装（Stage 1: 即時辞書＋スプレッドシート `言い間違い辞書` / Stage 2: `llm.repair_transcript()` による文脈ベースの聞き間違い・言い間違い・言いよどみ自動補完）
    - `singer.py` に「ドレミの歌」を追加し、カタカナ・ひらがな両表記の曲名判定に対応
  - `server/gas/Code.gs`, `server/sheets_memory.py`, `server/context_info.py`, `server/main.py`:
    - スプレッドシートの `会話履歴` で発話者を `assistant` から **`meebo`**（ユーザー側は声紋識別された呼び名）へ変更（過去の `assistant` 行も互換読み込み＆GAS メニューから一括変換可能）
    - スプレッドシートだけで完結できる **6シート統合コントロールセンター (GAS v2)** を実装：
      - `ステータス`: 接続・実測バッテリー・Wi-Fi・天気・気分・演出・最新話者・声紋/顔登録・URL を自動同期表示
      - `設定`: 呼び名・VAD感度・顔認識/声紋閾値・音声自動補完ON/OFF・天気都市名をシート上で直接変更（約10秒でライブ反映）
      - `リモコン` ＋ 上部メニュー **`🤖 ミーボ操作`**: 発話テスト・口笛・気分変更・イベント演出・声紋/顔登録・おかえりテストをスプレッドシート内から直接実行
      - `言い間違い辞書`: 誤認識パターン→正しい言葉を自由に追記して即反映
- **検証結果**:
  - 聞き間違い・言い間違い自動補完テスト全問合格（`'今のキムは?'`→`'今の気分は？'`、`'イーヴァの方、好き'`→`'ミーボのこと好き'`、`'口ブレ吹いて'`/`'こっちで拭いて'`→`'口笛吹いて'`、`'どれ身の歌を歌って'`→`'ドレミの歌を歌って'`、`'ギラギラ星を歌って'`→`'きらきら星を歌って'`）
  - `ドレミの歌` 合成クリッピング `0.00%`、大音量ノイズ後の VAD `noise_rms_ema <= 0.028` 上限維持を確認
  - CoreS3 接続 (`True`)・Google スプレッドシート接続 (`True`)・Cloudflare お出かけトンネル自動開通を確認
- **ロールバック方法**:
  - v2.9 へ戻す: `git checkout release/v2.9-sheets-control-stt-repair`
  - v2.8 へ戻す: `git checkout release/v2.8-voiceid-mood-scenes`

### [Release v3.0] 2026-12-01 01:07 — 可愛い笑顔改修＆通常顔自動復帰 / 本物の童謡レパートリー拡充 / おやすみモード / 未知の声自動質問＆登録 / お祝いクラッカー演出 / なでなで＆手のアイコン（タッチ録音廃止）
- **Git タグ**: `release/v3.0-petting-sleep-celebrate`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`:
    - 笑顔の目を太く丸みのあるふっくらアーチ（丸端キャップ付き）＋小さめ可愛いニコ口へ全面刷新
    - **おやすみモード演出** `display_draw_sleeping()`（すやすや閉じた目 `⌣ ⌣`＋ゆっくり上下する寝息口＋浮かぶ `Z z z`）を実装
    - **お祝い演出** `DISPLAY_SCENE_CELEBRATE`（左右コーナーから飛び出すクラッカー🎉＋カラフル紙テープ＋紙吹雪＋キラキラ星）を実装
    - **なでなで演出** `display_draw_petting()`（タッチ座標に追従する可愛い手のアイコン＋照れ笑顔＋左右に浮かぶピンクのハート `♥`）を実装
  - `firmware/main/main.c`, `firmware/main/settings.h`, `firmware/main/settings.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`:
    - **タッチによる音声録音を廃止**し、画面タッチ＆なで動作をすべて「なでなで」へ変更（手のアイコン表示＋喜ぶ反応＆サーバー通知）
    - 笑顔などの表情が残り続けないよう、発話終了・なで終了後約 3.2 秒で自動的に通常のまばたき顔へ戻るよう修正
    - **おやすみモード**を実装（音声「おやすみモード」「仕事するから静かにして」／設定パネル／スプレッドシート／管理画面から ON、おやすみ中はマイク＆カメラ送信を完全停止し声に一切反応しない。1.2秒長押し・設定パネル・スプレッドシートから起床）
  - `server/singer.py`, `server/llm.py`:
    - 実在する定番童謡 11 曲（きらきら星・かえるのうた・チューリップ・ドレミの歌・ちょうちょう・むすんでひらいて・ぞうさん・どんぐりころころ・ハッピーバースデー・ジングルベル・たなばたさま）を本物の歌詞＆本物のメロディへ拡充＋リスト外の現存曲は本物の歌詞優先で歌唱、オリジナルテーマなら即興ソング
    - 「あなたは誰？」への返答から名前を抽出する `extract_person_name()` を追加
  - `server/voice_id.py`, `server/mood_scene.py`, `server/main.py`, `server/gas/Code.gs`:
    - 登録済みと違う声だと判断した場合、ミーボから「はじめましての声だね！あなたは誰？お名前教えて！」と尋ね、返答された名前で最初＋返答の 2 サンプル声紋を自動登録
    - お祝い (`celebrate`) 演出・おやすみモード (`ON`/`OFF`) を会話文脈・Web 管理画面・Google スプレッドシート `🤖 ミーボ操作` メニューへ統合
- **実機検証結果**:
  - CoreS3 v3.0 ファームウェアビルド・書き込み（0エラー・0警告）・ライブ接続・Google スプレッドシート GASv2 同期確認
  - 童謡 4 曲・おやすみコマンド判定・お祝いクラッカー演出・通常顔復帰 (`display_mood: normal`)・名前抽出テスト全問合格
- **ロールバック方法**:
  - v3.0 へ戻す: `git checkout release/v3.0-petting-sleep-celebrate`
  - v2.9 へ戻す: `git checkout release/v2.9-sheets-control-stt-repair`

### [Release v3.1] 2026-12-01 06:56 — チューリップほか全童謡の本家楽譜＆厳密ビート再現 / SixTONES 等全アーティスト歌唱対応 / スプレッドシート曲リスト対応
- **Git タグ**: `release/v3.1-exact-melody-artists`
- **変更ファイル**:
  - `server/singer.py`:
    - **1モーラ対1音符・厳密ビート長エンジン** (`_synth_events_bar`) を実装（子音長＋母音長が四分音符 BPM ベースの拍数とミリ秒単位で一致、休符 `R`・促音 `CL`・クロマチック全半音 `#/b` に完全対応）
    - **チューリップ**（「さいた さいた チューリップの花が / ならんだ ならんだ 赤白黄色 / どの花見ても きれいだな」`C-D-E / G-E-D-C-D-E-D / C-D-E / G-E-D-C-D-E-C / G-G-E-G-A-A-G / E-E-D-D-C`）をはじめ、**全 12 曲の童謡＋ミーボのうた**（きらきら星・かえるのうた・ドレミの歌・ちょうちょう・むすんでひらいて・ぞうさん・どんぐりころころ・メリーさんのひつじ・ハッピーバースデー・ジングルベル・たなばたさま）を本家楽譜のリズム・音階に 100% 合わせて全面刷新
    - **全アーティスト・J-POP 網羅モード**: iTunes JP Search API（無料・キー不要）で SixTONES・Snow Man・YOASOBI・Ado・Mrs. GREEN APPLE・米津玄師 などの実在曲・アーティストを照合し、曲調・BPM・音階付き楽譜で歌唱
  - `server/llm.py`: 曲調・BPM・調に合わせた 1モーラ1音符 JSON 楽譜を生成する `compose_song_score()` を追加
  - `server/stt_corrections.json`, `server/stt.py`: `SixTONES`（シックストーンズ／ストーンズ）、`Imitation Rain`、`Snow Man`、`YOASOBI`、`Mrs. GREEN APPLE`、`King & Prince`、`Ado` の音声認識補正を追加
  - `server/gas/Code.gs`, `server/sheets_memory.py`, `server/main.py`: スプレッドシートに **`曲リスト`** シート（`曲名 | アーティスト | BPM | スコア`）を追加し、任意の好きな曲を正確な楽譜で登録可能に
  - `server/context_info.py`: スプレッドシート設定の `天気_都市名=自動` 時に不要な天気再取得が起きないようキャッシュ判定を最適化
- **検証結果**:
  - 全 13 内蔵曲の VOICEVOX モーラ数 vs 楽譜音符数オーディット **`TOTAL_MORA_MISMATCHES: 0`** を確認
  - チューリップ 13.15 秒（クリッピング `0.00%`）・SixTONES「Imitation Rain」／SixTONES ランダム選曲／YOASOBI「アイドル」すべて合成＆クリア音声を確認
- **ロールバック方法**:
  - v3.1 へ戻す: `git checkout release/v3.1-exact-melody-artists`
  - v3.0 へ戻す: `git checkout release/v3.0-petting-sleep-celebrate`

### [Release v3.2] 2026-12-01 06:58 — VOICEVOX 誤読修正（「今」→「こん」/「長押し」→「なげしし」/「℃」/ SixTONES 等）
- **Git タグ**: `release/v3.2-tts-pronunciation-fix`
- **変更ファイル**:
  - `server/tts.py`: VOICEVOX (OpenJTalk) への送信直前に読みを補正する `normalize_for_tts()` を追加（LCD 吹き出しの漢字表記は維持したまま発声のみ正確に補正）
    - 単独の「今」（「今ミーボ」「今の」「今充電」等）が「コン」と誤読される問題を「いま」へ補正（「今日」「今度」「今週」「今朝」「今夜」等の複合語は維持）
    - 「長押し」が「ナゲシシ」と誤読される問題を「ながおし」へ補正
    - 「℃」が「ドシー」と読まれる問題を「ど」へ補正、`SixTONES`→「ストーンズ」等の英語アーティスト名読みを追加
- **検証結果**:
  - VOICEVOX `/audio_query` 読み確認: 「今ミーボの気分は38！」→`イ'マ/ミ'イボノ…`、「画面を長押ししてね！」→`ガメンオ'、ナ'ガ/オシ_シテネ'`、「6.3℃」→`ロ'_クテン/サン'ド`、「SixTONES」→`_スト'オンズ` すべて正確な読みを確認
- **ロールバック方法**:
  - v3.2 へ戻す: `git checkout release/v3.2-tts-pronunciation-fix`
  - v3.1 へ戻す: `git checkout release/v3.1-exact-melody-artists`

### [Release v3.3] 2026-12-01 08:07 — 歌唱・発話と吹き出しスクロールのカラオケ実時間同期
- **Git タグ**: `release/v3.3-lyric-balloon-sync`
- **変更ファイル**:
  - `server/main.py`: `speech_start` および 2文目以降の `speech_text` パケットに、合成済み PCM から算出した正確な総再生時間 (`duration_ms`) を付与して配信
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`: スピーカーが実際に再生した PCM バイト数からリアルタイム経過時間 `realtime_get_played_ms()` を算出し、`speech_start` / `speech_text` の `audio_duration_ms` をメインループへ通知
  - `firmware/main/main.c`: 固定速度 (`150px/s`) で吹き出しが先に終わってしまう問題を解消し、`played_ms / duration_ms` に連動して **いま歌っている・喋っている部分が常に吹き出し中央を流れるカラオケ同期スクロール** へ刷新（発話終了直後に最後の数文字をスッと流し切って自然にクローズ）
- **実機検証結果**:
  - CoreS3 ビルド・書き込み（0エラー）・サーバー再起動・CoreS3 ライブ接続・スプレッドシート＆Cloudflare トンネル正常稼働を確認
- **ロールバック方法**:
  - v3.3 へ戻す: `git checkout release/v3.3-lyric-balloon-sync`
  - v3.2 へ戻す: `git checkout release/v3.2-tts-pronunciation-fix`

### [Release v3.4] 2026-12-01 18:41 — 終盤早口/字幕加速バグ修正・24時間PC-OFFクラウドサーバー＆セキュリティ強化・サーバー接続アイコン・顔下部アニメーション拡張＆お祝い位置補正・じゃんけん/しりとり確定判定エンジン
- **Git タグ**: `release/v3.4-cloud-security-games`
- **変更ファイル**:
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`:
    - スピーカー用 PSRAM リングバッファを `384KB (8.2秒)` → **`1.5MB (32.7秒 @ 24kHz)`** へ 4倍拡張し、長い歌やセリフの終盤でバッファ溢れによる早口・音飛びが発生する問題を根本解消
    - 3段階自動接続フォールバック (`自宅LAN → 24時間クラウドWSS → お出かけWSS`) と `realtime_get_conn_mode()` / `realtime_is_cloud()`、`welcome.cloud_ws_url` の NVS 自動同期を実装
  - `firmware/main/main.c`, `firmware/main/settings.c`:
    - 音声終了後の吹き出しスクロールが `220px/s` へ急加速していた問題を修正し、再生中と同じ一定速度 (`last_scroll_vel`) のまま自然に閉じ切る滑らかスクロールへ改善
    - サーバー接続ステータスアイコンを Wi-Fi アイコン左側にリアルタイム描画（右上ステータス判定領域を `x>=220` へ拡張）
  - `firmware/main/display.h`, `firmware/main/display.c`:
    - Wi-Fi マーク左隣 (`x=222..245`) にサーバー接続ステータスアイコン（灰×=未接続 / 緑=自宅LAN / 水色=クラウド・WSS）を追加
    - 晴れ（草原＋揺れる花）・雨（降り落ちる雨＋水たまりの波紋）・台風（強風ライン＋舞う葉）・お祝い/誕生日（下部紙吹雪）・クリスマス（雪原）・夜/七夕（星屑）を **顔の下側エリア (`y=176..235`) まで全面拡張**
    - お祝いクラッカー (`DISPLAY_SCENE_CELEBRATE`) を完全左右鏡面対称描画へ刷新し、左右の位置ずれを完全解消
  - `server/games.py` *(新規)*, `server/tts.py`, `server/main.py`:
    - LLM 任せの誤判定を排除した **100% 決定論的ミニゲームエンジン** (`じゃんけん` / `あっち向いてホイ` / `しりとり`) を実装（じゃんけん全9通りの厳密判定、しりとりの頭文字・既出・「ん」負け・小文字/長音「ー」・VOICEVOX 漢字読み取得に完全対応）
    - `send_pcm_stream()` を先頭 72KB バースト＋以降 12ms/chunk ペーシングへ最適化
  - `server/security.py` *(新規)*, `server/main.py`:
    - DDoS 対策スライド窓レート制限 (`90 HTTP/min`, `12 WS/min` / `CF-Connecting-IP` 対応)、5回認証失敗で15分自動 IP BAN、定数時間トークン照合、WS フレームサイズ＆速度制限、HTTP セキュリティヘッダー (`HSTS`, `nosniff`, `X-Frame-Options: DENY` 等) を実装
  - `cloud_server/` *(新規: `app.py`, `security.py`, `games.py`, `Dockerfile`, `render.yaml`, `requirements.txt`, `README.md`)*:
    - PC 電源 OFF でも 24時間稼働可能な無料枠対応クラウドサーバー（Render / Cloud Run / Docker 共通、Gemini 2.5 Flash + 無料 Edge TTS + Google スプレッドシート共通連携 + 上記全セキュリティ対策＋非root実行）
- **実機＆自動テスト検証結果**:
  - CoreS3 ビルド・書き込み（0エラー、残 PSRAM 6,057KB）、サーバー接続アイコン＆テレメトリ正常反映確認
  - じゃんけん 9×9 全組み合わせ完全一致、しりとり漢字読み・小文字・長音・「ん」負け全パス
  - 外部認証失敗4回 `403` → 5回目 `429` 自動BAN、セキュリティヘッダー全付与、Docker イメージビルド正常完了を確認
- **ロールバック方法**:
  - v3.4 へ戻す: `git checkout release/v3.4-cloud-security-games`
  - v3.3 へ戻す: `git checkout release/v3.3-lyric-balloon-sync`

### [Release v3.4.1] 2026-12-01 22:59 — クラウドサーバー Gemini モデルを `gemini-3.5-flash` へアップグレード＆思考トークン最適化
- **Git タグ**: `release/v3.4.1-gemini-3.5-flash`
- **変更ファイル**:
  - `cloud_server/app.py`, `cloud_server/render.yaml`:
    - クラウドサーバーのデフォルトモデルを `gemini-2.5-flash` → **`gemini-3.5-flash`** (GA 安定版) へ引き上げ
    - モデル世代に応じた最適 `thinkingConfig` (`gemini-3.5-flash` は `thinkingLevel: minimal`) と `_extract_gemini_text()`（思考トークン除外・空レスポンス保護）を実装
    - `/healthz` を `GET / HEAD` 両対応化（UptimeRobot 10分監視対応）および `/api/cloud/status` に `gemini_model` を追加
- **実測ベンチマーク比較 (同一 API キー・実音声検証)**:
  - `gemini-2.5-flash`: 会話 `1050ms` / 日本語STT `2902ms`（「ミーボ」欠落）
  - **`gemini-3.5-flash (minimal)`**: 会話 **`1240ms`** / 日本語STT **`1997ms`**（「こんにちはミーボ」完全一致・最速バランス）
  - `gemini-3.8-flash (low)`: 会話 `5500ms` / 日本語STT `2363ms`
- **ロールバック方法**:
  - v3.4.1 へ戻す: `git checkout release/v3.4.1-gemini-3.5-flash`
  - v3.4 へ戻す: `git checkout release/v3.4-cloud-security-games`

### [Release v3.4.2] 2026-12-01 23:06 — 「明日の天気」「何か歌って」「お祝いして」の過剰音声補完バグ＆汎用歌唱誤検索バグ修正
- **Git タグ**: `release/v3.4.2-stt-weather-sing-fix`
- **原因と修正内容**:
  - `server/llm.py` (`repair_transcript`): 直前会話の引きずりにより「明日の天気は何ですか？」→「今日の天気は？」、「何かお祝いして」→「ドレミの歌を歌って」、「何か歌って」→「ドレミの歌を歌って」と過剰書き換えされていたバグを修正。正常文の0msスキップ、直前会話引きずりの排除、時間語（明日/今日/明後日/昨日）および意図語（お祝い/じゃんけん/しりとり）の改変・曲名捏造をブロックする決定論的ガードレールを追加
  - `server/singer.py` (`_extract_song_topic`, `lookup_itunes_jp`): 「何か歌を歌って」「何 か歌を歌って」「何かうたしてください」等の汎用リクエストが iTunes で無関係な曲（Backing Track 等）として誤検索されていた問題を修正し、確実に本家楽譜の童謡レパートリーから即時歌唱するように改善（Backing Track / カラオケ版も自動除外）
  - `cloud_server/app.py` (`fetch_tokyo_weather`): クラウドモード（PC OFF時）でも Open-Meteo から現在＋今日・明日・明後日の正確な予報（天気・最高/最低気温・降水確率）を取得して返答するよう拡張
- **ロールバック方法**:
  - v3.4.2 へ戻す: `git checkout release/v3.4.2-stt-weather-sing-fix`
  - v3.4.1 へ戻す: `git checkout release/v3.4.1-gemini-3.5-flash`

### [Release v3.5] 2026-12-01 23:14 — ノーマル顔調和の笑顔/泣き顔/怒り顔＆夜空演出洗練・画面タッチじゃんけんUI・じゃんけん終了バグ修正
- **Git タグ**: `release/v3.5-refined-faces-touch-janken`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`:
    - **笑顔・泣き顔・怒り顔の造形を洗練**: ノーマル顔の愛らしい丸楕円 (`rx=21, ry=25`) シルエットをベースに、滑らかな三日月笑顔目・うるうる曲線ハイライト＆しずく涙の泣き顔・丸みを残した可愛いプンプン怒り目＆丸カーブ💢・丸キャップ口へ統一
    - **夜空アニメーション (`DISPLAY_SCENE_NIGHT`) 洗練**: 月光ハロー付き三日月＋寄り添う小星＋奥行きのある星くず＋滑らかに瞬く4点ダイヤ星＋定期的な流れ星＋顔下エリアの深い藍色シルエット丘＆星あかりへ刷新
    - **画面下部タッチじゃんけん UI (`y=176..235`)**: じゃんけん中に顔の下へ ✊グー / ✌️チョキ / 🖐パー / ✕やめる の4つの角丸タッチカードを表示（押下ハイライト付き）
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - `RT_EVENT_JANKEN_UI` 受信と `realtime_send_janken_choice()` 送信、タッチボタン判定・なでなで干渉防止を実装
  - `server/games.py`, `cloud_server/games.py`, `server/main.py`, `cloud_server/app.py`:
    - `janken_ui` / `janken_choice` 双方向プロトコルを自宅サーバー・24時間クラウドサーバーの両方に実装
    - 「やめます」「やめました」「やめて」「おわり」「ストップ」等の終了語を完全認識＆無関係な質問時は自動終了して通常会話へ戻すよう修正
- **ロールバック方法**:
  - v3.5 へ戻す: `git checkout release/v3.5-refined-faces-touch-janken`
  - v3.4.2 へ戻す: `git checkout release/v3.4.2-stt-weather-sing-fix`

### [Release v3.5.1] 2026-12-01 23:24 — 笑顔の不気味さ解消（ふっくら丸ドーム笑顔目）・ミーボのじゃんけん手アイコン表示＆セリフ短縮
- **Git タグ**: `release/v3.5.1-cute-smile-janken-hand`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`:
    - 笑顔目を細い三日月カットから、ノーマル丸楕円目のふっくら感を保ったままほっぺに押されて下縁だけ 4.5px 柔らかく持ち上がる **ふっくらドーム型笑顔目**＋控えめ可愛い小さめほほえみ口へ刷新（不気味さを完全解消）
    - ミーボが出したじゃんけんの手アイコンを大きく表示する `display_draw_janken_meebo_hand()` を顔右側 (`x=260..313, y=72..135`) に追加（勝敗に応じた枠色＋✊/✌️/🖐＋ラベル表示）
  - `firmware/main/realtime.c`, `firmware/main/main.c`:
    - `janken_ui` パケットの `meebo_hand` / `result` を受信して即座にミーボの手アイコンを描画・終了時に自動消去
  - `server/games.py`, `cloud_server/games.py`, `server/main.py`, `cloud_server/app.py`:
    - じゃんけんセリフを「じゃんけん、ぽん！」「あいこでしょ！」「たいちの勝ち！すごい！」「やったー、ミーボの勝ち！」へ大幅短縮し、見てすぐわかるテンポの良いじゃんけんへ改善
- **ロールバック方法**:
  - v3.5.1 へ戻す: `git checkout release/v3.5.1-cute-smile-janken-hand`
  - v3.5 へ戻す: `git checkout release/v3.5-refined-faces-touch-janken`

### [Release v3.5.2] 2026-12-01 23:27 — 「ききとり中...」表示を廃止し即座に「考え中...」へすっきり遷移
- **変更ファイル**: `server/main.py`, `cloud_server/app.py`
  - 発話終了直後の冗長な「ききとり中...」吹き出し表示を廃止し、そのまま「考え中...」へ直接遷移するよう整理

### [Release v3.5.3] 2026-12-01 23:30 — 笑顔をプレビュー採用デザイン C（綺麗な円弧のにっこり目 `◠ ◠` ＋小さめ微笑み口）へ反映
- **Git タグ**: `release/v3.5.3-nikkori-arch-smile`
- **変更ファイル**: `firmware/main/display.c`
  - 4案の実寸プレビューから選択されたデザイン C（真円弧 `sqrt(1-u^2)` のすっきり可愛い `◠ ◠` にっこり目＋小さめ微笑み口）を完全一致で実装・実機書き込み
- **ロールバック方法**:
  - v3.5.3 へ戻す: `git checkout release/v3.5.3-nikkori-arch-smile`

### [Release v3.5.4] 2026-12-01 23:37 — 泣き顔 (S1: `> <` えーん＋しずく涙) ＆ 怒り顔 (A2: ノーマル丸目＋怒り眉 `\ /`＋💢) をプレビュー完全一致で実装
- **Git タグ**: `release/v3.5.4-sad-angry-faces`
- **変更ファイル**: `firmware/main/display.c`
  - **泣き顔 (採用デザイン S1)**: ぎゅっと閉じた `> <` えーん目（丸キャップ `r=3`・かすかな震え付き）＋目尻＆落下する艶のある水色しずく涙
  - **怒り顔 (採用デザイン A2)**: ノーマルの可愛い丸楕円目 (`rx=17, ry=18`) のすぐ上にキリッとした丸線の怒り眉 (`\ /`) ＋脈打つコーラルレッド 💢
- **ロールバック方法**:
  - v3.5.4 へ戻す: `git checkout release/v3.5.4-sad-angry-faces`
  - v3.5.3 へ戻す: `git checkout release/v3.5.3-nikkori-arch-smile`

### [Release v3.6] 2026-12-01 23:41 — 雪＆雷/雷雨アニメーション追加・笑顔のU字口サイズ拡大調整
- **Git タグ**: `release/v3.6-snow-thunder-smile-mouth`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - 笑顔の U 字口を幅 `28px` → **`44px`（深さ 8px）** へバランス良く拡大（`◠ ◠` 目はそのまま維持）
    - **雪シーン (`DISPLAY_SCENE_SNOW`)** を追加：上部冬雲＋結晶付き雪片＋左右の舞う雪＋顔下エリアのふかふか雪原＆赤いマフラーのミニ雪だるま
    - **雷・雷雨シーン (`DISPLAY_SCENE_THUNDER`)** を追加：暗い雷雲＋ピカッと走る黄色/白の稲妻⚡＋激しい斜め雨＋顔下エリアの稲妻反射つき水たまり＆波紋
  - `server/mood_scene.py`, `cloud_server/app.py`:
    - 会話文脈（「雪」「雪だるま」「吹雪」「雷」「雷雨」「カミナリ」「稲妻」等）および実際の Open-Meteo 天気（雪／雷雨）に応じて `snow` / `thunder` シーンを自動発動
- **ロールバック方法**:
  - v3.6 へ戻す: `git checkout release/v3.6-snow-thunder-smile-mouth`
  - v3.5.4 へ戻す: `git checkout release/v3.5.4-sad-angry-faces`

### [Release v3.6.1] 2026-12-01 23:46 — 夜空シーン下部の星整列を解消し自然な夜の丘＋不規則な蛍・遠景星へ調整
- **変更ファイル**: `firmware/main/display.c`
  - `DISPLAY_SCENE_NIGHT` / `TANABATA` の下部エリアにあった等間隔の星列を廃止し、口元直下をすっきり空けた自然な不規則配置の遠景星と丘沿いの3匹の蛍へ変更

### [Release v3.6.2] 2026-12-01 23:53 — おやすみ寝顔をプレビュー採用デザイン Z2（真円弧すやすや目 `◡ ◡`＋微笑み口＋ぷくっと鼻ちょうちん🫧）へ刷新
- **Git タグ**: `release/v3.6.2-sleep-face-bubble`
- **変更ファイル**: `firmware/main/display.c`
  - 笑顔 C と完全統一の真円弧すやすや目 (`◡ ◡`) ＋ 安らかな微笑み口 ＋ 3.2秒周期の寝息でぷくーっと膨らみ縮む鼻ちょうちん 🫧 を実装
  - `Zzz` 描画領域を `x=148..215` へ調整し、右上のサーバーアイコン (`x>=222`) との干渉を完全解消
- **ロールバック方法**:
  - v3.6.2 へ戻す: `git checkout release/v3.6.2-sleep-face-bubble`

### [Release v3.6.3 / v3.6.4] 2026-12-01 23:57 — おやすみ時のサーバーアイコン保護 ＆ 寝顔の山型口 (`⌒`) 調整
- **変更ファイル**: `firmware/main/display.c`, `firmware/main/main.c`
  - おやすみ開始時の上部クリア範囲を `x=0..217` に制限・なでなで手アイコンの右上回避・3秒ごとのサーバーアイコン定期保護を追加し、おやすみ中にサーバーアイコンが消えないように修正
  - 寝顔の口を安らかな小さな山型 (`⌒`) に反転調整

### [Release v3.7] 2026-12-02 00:05 — 画面上部にリアルタイム JST 時刻表示 (`HH:MM:SS`) を追加
- **Git タグ**: `release/v3.7-realtime-clock`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`:
    - 画面上部左寄り (`x=26..137, y=2..20`) に **`HH:MM`（`scale=2`・アイスホワイト）＋ `:SS`（`scale=1`・ベースライン揃え）** のリアルタイム時計を 112×19 一括 SPI 転送でちらつき 0% 表示
    - 録音赤丸 (`x=4..23`)・おやすみ `Zzz` (`x=148..215`)・サーバー/Wi-Fi/バッテリーアイコン (`x>=222`) と完全非干渉
    - 天気/イベントシーン描画 (`render_sky_strip`) 上にも角丸ダークバッジ付きで合成描画し、シーン中・おやすみ中・なでなで中でも常時くっきり表示
  - `firmware/main/main.c`, `firmware/main/realtime.c`, `firmware/main/settings.c`:
    - `TZ="JST-9"`（日本標準時）設定 ＋ **二重時刻同期**（WebSocket `welcome.unix_ts` による接続即時 `settimeofday()` 同期 ＋ ESP-IDF SNTP `ntp.nict.jp` / `pool.ntp.org` フォールバック）
    - 1秒ごとにリアルタイム更新、設定パネルを閉じた際も即座に時計を復元
  - `server/main.py`, `cloud_server/app.py`:
    - 自宅 LAN サーバー・24時間クラウドサーバー双方の WebSocket `welcome` メッセージに `"unix_ts": int(time.time())` を追加
- **ロールバック方法**:
  - v3.7 へ戻す: `git checkout release/v3.7-realtime-clock`
  - v3.6.2 へ戻す: `git checkout release/v3.6.2-sleep-face-bubble`

### [Release v3.7.1] 2026-12-02 00:08 — 時刻表示を秒なし `HH:MM` のみ・1分ごと省電力更新へ最適化
- **変更ファイル**: `firmware/main/display.c`, `firmware/main/main.c`
  - バッテリー持ち優先のため秒表示 (`:SS`) を削除し、`HH:MM` のみ表示（キャンバス幅 `112px` → `84px` へスリム化）
  - LCD 書き換えを毎秒 → **1分ごと（および未同期→同期完了時）** へ削減（SPI 描画回数 1/60）

### [Release v3.8] 2026-12-02 00:46 — 24時間クラウドサーバーも自宅 GPU と完全同一の VOICEVOX ずんだもんボイス化
- **Git タグ**: `release/v3.8-cloud-zundamon`
- **変更ファイル**:
  - `cloud_server/Dockerfile`:
    - **VOICEVOX Core 0.17.1** + **VOICEVOX ONNX Runtime 1.17.3 (CPU)** + **OpenJTalk 辞書** + ずんだもん最小モデル **`0.vvm`** のみを組み込み（`MALLOC_ARENA_MAX=2`, `OMP_NUM_THREADS=2` で Render 無料枠 512MB 内に収束）
  - `cloud_server/app.py`:
    - `VoicevoxZundamonTTS` を実装し、自宅 GPU サーバーと完全同一の **ずんだもん（ノーマル `speaker=3`, `speedScale=0.90`, 24kHz ネイティブ PCM16）** で音声合成
    - OpenJTalk 誤読補正 (`normalize_for_tts`)・省メモリ文分割合成・32件 LRU PCM キャッシュ・起動時 0.5秒ウォームアップ・万一の Edge-TTS/gTTS 自動フォールバックを搭載
    - `/api/cloud/status` に `tts_engine` (`voicevox_zundamon`) と `speaker_id` を追加
- **実機 512MB Docker 検証結果**:
  - コンテナ常駐メモリ **190.6 MiB / 512 MiB (37.2%)**、ピーク RSS **326.2 MB**（OOM ゼロ）
  - 合成速度 **0.84〜1.97秒**（初回起動ロード **0.51秒**）
- **ロールバック方法**:
  - v3.8 へ戻す: `git checkout release/v3.8-cloud-zundamon`
  - v3.7 へ戻す: `git checkout release/v3.7-realtime-clock`

### [Release v3.8.1] 2026-12-02 21:06 — クラウド (青いアイコン) 接続時の無反応・30秒無音フリーズを根本修正
- **Git タグ**: `release/v3.8.1-cloud-vad-speed-fix`
- **原因と修正内容** (`cloud_server/app.py`, `cloud_server/Dockerfile`):
  1. **声に反応しなかった原因**: `LightweightSpeechVAD` に CoreS3 ES7210 生マイク用の 18倍 (+25dB) プリアンプがなく、閾値が自宅サーバーの 22.5倍も高かった → 自宅サーバー (`server/vad_engine.py`) と同一の **18倍プリアンプ＋250Hz 2段HPF＋帯域 ZCR＋動的ノイズ床** を実装し、自然な声量で即反応するように修正
  2. **文字起こし精度改善**: `normalize_pcm16_for_stt()` でフルスケール 70% へ自動増幅してから Gemini 3.5 Flash へ送信
  3. **喋らなかった原因**: Render 無料枠の **0.1 vCPU** では VOICEVOX Core CPU 合成に 1文あたり **28〜90秒** 掛かりタイムアウト／無応答状態になっていた → 起動時 1文字ベンチマークによる自動速度ガードを搭載（HF Spaces / Cloud Run 等の 1〜2 vCPU 環境や `VOICEVOX_API_URL` 設定時は ~1秒ずんだもん、Render 0.1 vCPU 環境では 0.7秒高速フォールバックで確実に即応答）
- **ロールバック方法**:
  - v3.8.1 へ戻す: `git checkout release/v3.8.1-cloud-vad-speed-fix`
  - v3.8 へ戻す: `git checkout release/v3.8-cloud-zundamon`

### [Release v3.9] 2026-12-05 17:53 — 24時間クラウドサーバーを Google Cloud Run (東京 `asia-northeast1`, 2 vCPU / 2GB) へ移行・ずんだもん＋Gemini 3.5 Flash 本番稼働完了
- **Git タグ**: `release/v3.9-cloud-run-tokyo-zundamon`
- **変更内容**:
  - Render EU リージョン起因の Gemini API 地域ブロック (`FAILED_PRECONDITION: User location is not supported`) および 0.1 vCPU での VOICEVOX 30〜90秒遅延を、**Google Cloud Run 東京リージョン (`asia-northeast1`, 2 vCPU / 2GiB)** へ移行して完全解決
  - `cloud_server/app.py`, `cloud_server/Dockerfile`, `cloud_server/requirements.txt`: ルートヘルスチェック (`/` & `/healthz`), 2スレッド VOICEVOX Core 0.17.1 ずんだもん, Gemini モデルフォールバック・エラー診断を統合
  - 本番実音声 E2E 検証済み：`tts_engine: "voicevox_zundamon"` (`speaker_id=3`, 1文字ベンチ `0.65秒`), CoreS3 小声 (`RMS=0.006`) → `Gemini 3.5 Flash` 日本語文字起こし 1.2秒 → ずんだもん 24kHz 音声応答 (`8.10秒`)、Google スプレッドシート連携有効
  - CoreS3 本体 NVS へ新しい Cloud Run WSS URL を自動同期済み
- **ロールバック方法**:
  - v3.9 へ戻す: `git checkout release/v3.9-cloud-run-tokyo-zundamon`
  - v3.8.1 へ戻す: `git checkout release/v3.8.1-cloud-vad-speed-fix`

### [Release v4.0] 2026-12-05 21:25 — 音声による記憶メモ自動登録/修正/忘却・予報日連動天気アニメ・吹き出し上側アニメ配置
- **Git タグ**: `release/v4.0-voice-memory-forecast-scenes`
- **変更ファイル**:
  - `server/voice_memo.py` *(新規)*, `server/sheets_memory.py`, `server/gas/Code.gs`, `server/main.py`, `.gitignore`:
    - 「覚えておいて」「記憶して」「メモして」「忘れないで」等の音声指示から人物名・記念日・好み・予定を自動整理して **Google スプレッドシート「記憶メモ」シートへ自動追加**
    - 音声での **修正（「〜じゃなくて〜に修正して」）**・**忘却（「〜のこと忘れて」「記憶を消して」）** に対応（`Code.gs` GAS v3 に `update_memo` / `delete_memo` を追加、さらに GAS v2 のままでもローカル永続オーバーライド `.memo_local_state.json` で修正・削除が復活しないよう保護）
    - 「鍵を忘れちゃった」等の日常雑談は誤削除しないよう判定
  - `server/context_info.py`, `server/mood_scene.py`, `cloud_server/app.py`:
    - 「明日の天気は？」「明後日雨降る？」など予報日を尋ねた際は現在天気ではなく **その予報日の天気（晴れ/雨/雪/雷/台風）** をアニメーション表示するよう修正（夜間に明日の晴れを聞いても夜空にならず快晴アニメを表示）
    - 「今の天気」「天気教えて」等は現在の実天気に連動、特定都市の天気質問にも対応
  - `firmware/main/display.c`:
    - 時刻表示を左上詰め (`x=4..87`)・録音赤丸を右隣 (`x=92..109`) へ調整
    - 全シーンアニメーションを **吹き出しより上側 (`y=0..167`)** に収め、吹き出しの後ろに隠れないよう改善（太陽・三日月も左詰め時計と非干渉の `x=114..116` へ調整し、雪だるまも吹き出し上の左マージンへ配置）
- **ロールバック方法**:
  - v4.0 へ戻す: `git checkout release/v4.0-voice-memory-forecast-scenes`
  - v3.9 へ戻す: `git checkout release/v3.9-cloud-run-tokyo-zundamon`

### [Release v4.1] 2026-12-05 22:13 — 発話終了・吹き出し消去までアニメ維持・雨強弱3段階・晴れ時々くもり/くもりアニメ追加
- **Git タグ**: `release/v4.1-weather-scenes-balloon-sync`
- **変更ファイル**:
  - `firmware/main/main.c`:
    - 発話連動シーンはしゃべり終わって吹き出しが完全に消えるまで途中終了せず維持し、吹き出し消去と同時に綺麗に終了するように修正
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/realtime.c`:
    - 雨の強さ3段階アニメーションを追加：`light_rain`（弱い雨・霧雨：控えめな細雨）、`rain`（雨：通常雨量）、`heavy_rain`（強い雨・激しい雨：暗い雨雲＋太く激しい豪雨）
    - `sunny_cloudy`（晴れ時々くもり・晴れのちくもり：輝く太陽＋ふわふわ漂う白雲の同時表示）および `cloudy`（くもり・霧：重なり流れる雲）を追加（すべて吹き出し上側・左詰め時計非干渉）
  - `server/mood_scene.py`, `server/context_info.py`, `server/main.py`, `cloud_server/app.py`:
    - 天気質問を Open-Meteo 実データから 0ms・誤読ゼロで確定応答するよう強化し、雨強弱・晴れ時々くもり・くもりをアニメーションへ完全連動
- **ロールバック方法**:
  - v4.1 へ戻す: `git checkout release/v4.1-weather-scenes-balloon-sync`
  - v4.0 へ戻す: `git checkout release/v4.0-voice-memory-forecast-scenes`

### [Release v4.2] 2026-12-05 22:24 — サーバーエラー内蔵音声読み上げ & CUDA OOM根治 & エラー時サーバーアイコン連動
- **Git タグ**: `release/v4.2-error-voice-and-oom-fix`
- **変更ファイル**:
  - `server/config.py`, `server/stt.py`:
    - 「緑のサーバー接続中アイコンなのに『サーバーエラーだよ』が出る」根本原因（RTX 3060 12GB 上で `faster-whisper medium` 推論時に VRAM が枯渇し `CUDA out of memory` → `cudaErrorInvalidDevice` が発生）を解消
    - デフォルト STT を省 VRAM・高速な `small / cuda / int8`（空き VRAM 約1.7GB確保・約100ms推論）へ最適化し、万一 CUDA 例外が発生しても自動で CPU `int8` へ切り替えて即座に透過リトライする耐障害フォールバックを追加
  - `firmware/main/error_voice_adpcm.h`, `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - VOICEVOX ずんだもん（24kHz）の事前録音エラー案内音声（「ごめんね、サーバーエラーだよ。もう一回話しかけてね！」）を IMA-ADPCM 圧縮（56KB）で本体フラッシュに内蔵し、`realtime_play_adpcm()` 経由で口パク・吹き出しスクロール連動オフライン再生に対応（サーバーエラー受信時および15秒応答タイムアウト時に自動発話）
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`, `firmware/main/realtime.c`:
    - サーバーアイコンにエラー状態（`mode=3`: 赤枠＋赤丸黄色「!」バッジ）を追加し、`ROBOT_STATE_ERROR` 中は接続中（緑/シアン）ではなく確実にエラー表示へ切替。また `realtime_is_connected()` / `WEBSOCKET_EVENT_ERROR` で実ソケット生存状態も厳密確認
- **実機確認結果**:
  - CoreS3 v4.2 ビルド（0エラー・0警告・残パーティション 13% 空き）・フラッシュ・ローカル LAN 再接続 (`core_s3_connected: true`) 確認
  - CUDA `small/int8` 音声認識＆擬似 CUDA OOM からの CPU 自動切替リトライ試験パス、空き VRAM 1,675 MiB 確保を確認
- **ロールバック方法**:
  - v4.2 へ戻す: `git checkout release/v4.2-error-voice-and-oom-fix`
  - v4.1 へ戻す: `git checkout release/v4.1-weather-scenes-balloon-sync`

### [Release v4.3] 2026-12-05 22:30 — スプレッドシート記憶メモ最優先化・旧記憶の自動除外 & クラウド記憶メモ同期
- **Git タグ**: `release/v4.3-authoritative-sheets-memory`
- **変更ファイル**:
  - `server/sheets_memory.py`:
    - 記憶メモ（`pinned_memos`）と過去会話履歴（`past_related` / `recent_msgs`）を完全分離する `build_split_context()` を追加
    - 記憶メモの主題・値（例: `彼女の名前はななえ`）と矛盾する古い会話ログ・以前の誤認識回答・旧記憶登録ログ（例: `ナナちゃん`）を過去会話・直近履歴・ChromaDB から自動除外する `_is_stale_against_memos()` / `filter_stale_messages()` / `filter_stale_texts()` を実装
  - `server/llm.py`, `server/main.py`:
    - システムプロンプトに「【最優先・最新の確定記憶（スプレッドシート記憶メモ）】」専用セクションと省略・言い換え禁止ルールを追加し、記憶系質問時は `temperature=0.25` ＋ 3秒以上経過していれば即座に最新シート同期を実行
  - `cloud_server/app.py`:
    - 24時間クラウドサーバー側にもスプレッドシート「記憶メモ」同期（`fetch_sheets_memos`）と旧履歴矛盾フィルタ、および正しい `append_chat` 履歴追記を実装
- **動作確認結果**:
  - 履歴に古い「ナナちゃん」が残った実スプレッドシートに対し、ローカル Ollama (`gemma3:12b`) で「僕の彼女の名前は？」→「たいちの彼女はななえだよ！」、「僕の弟の名前は？」→「しゅんた」、「彼女の誕生日は？」→「7月6日」、「付き合い記念日は？」→「12月14日」の全件一致を確認
- **ロールバック方法**:
  - v4.3 へ戻す: `git checkout release/v4.3-authoritative-sheets-memory`
  - v4.2 へ戻す: `git checkout release/v4.2-error-voice-and-oom-fix`

### [Release v4.4] 2026-12-05 22:38 — 充電サンダーマーク＆バッテリー残量%表示・反応速度維持の非充電待機省電力化 & Cloud Run自動デプロイ
- **Git タグ**: `release/v4.4-battery-icon-and-standby-power`
- **変更ファイル**:
  - `firmware/main/display.c`:
    - バッテリー領域を `38×36` アトミック描画へ拡張（`x=280..317, y=0..35`、目・シーン・時計・アイコンと完全非干渉）
    - 充電中／USB給電中（`charging || vbus`）は黄枠＋黒フチ付き黄色サンダーマーク（⚡）を表示し、ケーブルを外すと即座に消えるように改善
    - バッテリーアイコン直下（`y=24..31`）に `8×8px` のくっきりしたバッテリー残量 `%`（例：`100%`, `85%`、残量低下時はオレンジ/赤）を常時表示
  - `firmware/sdkconfig.defaults`, `firmware/main/main.c`, `firmware/main/wifi.h`, `firmware/main/wifi.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`:
    - **反応速度を一切落とさない非充電待機省電力（外出先バッテリー駆動の長時間化）**を実装：
      1. ESP32-S3 CPU 動的周波数スケーリング（`CONFIG_PM_ENABLE=y`, `240MHz ↔ 80MHz`, `light_sleep=false` で I2S/SPI/Wi-Fi 遅延ゼロ維持）
      2. 非充電時の無音待機中は無駄な Wi-Fi 連続送信を止め、発声を検知した瞬間（32ms以内）に直前 320ms プリロール音声付きで即全速復帰するスマート音声ゲート
      3. 非充電・静穏待機中のみ `WIFI_PS_MIN_MODEM` を動的適用（発声・会話・充電中は即 `WIFI_PS_NONE` へ復帰）
      4. クラウド接続時の不要な定期カメラ送信スキップ＋バッテリー駆動時の顔認識/テレメトリ間隔最適化（8秒 / 30秒）
      5. 完全静止待機中のみメインループ周期を 32ms 化（タッチ・まばたき・アニメ・発声時は即 16ms=60FPS）
      6. 充電ケーブル挿抜の検出周期を 3秒→1.5秒へ短縮
  - Cloud Run (`meebo-cloud` / 東京 `asia-northeast1`): ローカル `gcloud CLI` から自動デプロイを実行し v4.3 までの改善（雨強弱・晴れ時々くもり・スプレッドシート記憶メモ同期）を反映
- **実機確認結果**:
  - CoreS3 v4.4 ビルド（0エラー・0警告・残パーティション 13% 空き）・フラッシュ・LAN 接続（`core_s3_connected: true`, `bat=100%(CHG/USB)`）を確認
- **ロールバック方法**:
  - v4.4 へ戻す: `git checkout release/v4.4-battery-icon-and-standby-power`
  - v4.3 へ戻す: `git checkout release/v4.3-authoritative-sheets-memory`

### [Release v4.4.1] 2026-12-05 22:42 — バッテリー残量%＆サンダーマークをバッテリーアイコン内部へ統合表示
- **Git タグ**: `release/v4.4.1-battery-pct-inside-icon`
- **変更ファイル**:
  - `firmware/main/display.c`:
    - バッテリーアイコン（`x=279..318, y=0..21`, 内部 `32×13px`）の中に 1px 黒フチ付き 5×7 ピクセルフォントで残量 `%`（例：`100%`, `85%`）を中央表示し、充電中／USB給電時は右横に黒フチ付き黄色サンダーマーク（⚡）を統合表示（ケーブルを外すと ⚡ は消えて残量 `%` のみ中央表示）
- **実機＆クラウド確認結果**:
  - CoreS3 v4.4.1 ビルド・フラッシュ・LAN 接続確認完了
  - Cloud Run 東京 (`meebo-cloud-00005-f8b`) 自動デプロイ＆ `/api/cloud/status`（`voicevox_zundamon`, `0.66s`, `gemini-3.5-flash`, `sheets_configured: true`）正常稼働を確認
- **ロールバック方法**:
  - v4.4.1 へ戻す: `git checkout release/v4.4.1-battery-pct-inside-icon`
  - v4.4 へ戻す: `git checkout release/v4.4-battery-icon-and-standby-power`

### [Release v5.0] 2026-12-05 22:53 — 高堅牢タイマー・ストップウォッチ・時報・アラーム・ボイスリマインダー (WAL永続化＋CoreS3 NVSフェイルセーフ)
- **Git タグ**: `release/v5.0-robust-scheduler-timer-alarm`
- **変更ファイル**:
  - `server/scheduler.py`, `cloud_server/scheduler.py`, `.gitignore`:
    - SQLite WAL (`PRAGMA journal_mode=WAL; synchronous=FULL`, `server/scheduler.db`) で全タイマー・アラーム・リマインダー・ストップウォッチ・時報設定を即時永続化（再起動・クラッシュ・切断・ファーム書き換えでも消失しない）
    - 日本語自然発話パーサー（漢数字・全角・半・午前/午後/朝/夜・明日/明後日・毎日・相対時間・ボイスメモ的内容抽出）と 24kHz チャイム音合成（ピ・ピ・ピ・ポーン！）を実装
    - 配信完了（WebSocket 送信成功）まで `pending` を維持し、話中待機・切断後リトライ＆再接続時キャッチアップ配信・毎日アラーム自動ロールオーバーを保証
  - `server/main.py`, `cloud_server/app.py`:
    - 0.5秒周期の例外隔離バックグラウンドスケジューラループを追加し、チャイム音＋ずんだもん音声で確実に通知＆ `schedule_ack` を送信
    - 接続・再接続・変更時に `schedule_sync` を CoreS3 NVS へ即時同期、オフライン発火済みジョブの `schedule_offline_fired` 重複防止ハンドシェイク、および `/api/schedules` REST API を追加
  - `firmware/main/scheduler_edge.h`, `firmware/main/scheduler_edge.c`, `firmware/main/CMakeLists.txt`, `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`:
    - CoreS3 本体 NVS (`meebo_sched`) に最大 16 件の予定・時報・ストップウォッチをミラー永続化（再起動・電源断・通常 `idf.py flash` でも保持）
    - オフライン時（即時）およびサーバー接続中で6秒以上未配信時の障害フェイルセーフとして、CoreS3 単体で内蔵デジタルチャイム (`realtime_play_chime`) ＋お祝いアニメ＋吹き出し通知を確実実行（おやすみ中のアラーム/タイマーは自動起床、時報は静かにスキップ）
    - 画面上部中央（`x=114..213, y=2..20`）に稼働中タイマー（`T02:45` シアン）／ストップウォッチ（`S00:12` ライム）のライブミニバッジを追加
- **検証結果**:
  - パーサー・誤検出防止・SQLite WAL 再オープン永続性・切断後キャッチアップ・毎日ロールオーバー・チャイム合成の全 10 項目テストパス
  - CoreS3 v5.0 ビルド・フラッシュ・LAN 接続確認、ローカルサーバー起動、Cloud Run 東京自動デプロイ完了
- **ロールバック方法**:
  - v5.0 へ戻す: `git checkout release/v5.0-robust-scheduler-timer-alarm`
  - v4.4.1 へ戻す: `git checkout release/v4.4.1-battery-pct-inside-icon`

### [Release v5.0.1] 2026-12-05 22:57 — 左上に日付＋曜日追加・バッテリー内数字のボールド大型化（%削除）& Cloud Run v5.0 デプロイ修正
- **Git タグ**: `release/v5.0.1-date-wday-and-bold-battery`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`, `firmware/main/settings.c`:
    - 画面左上の時計表示を `HH:MM`（1行目）＋ `MM/DD(曜)`（2行目、漢字8×8ビットマップで土=水色・日=薄赤）へ拡張（シーン背景の上でも `y<36` で常時保護合成）
    - バッテリーアイコン内の `%` 記号を削除し、代わりに太く大きい `6×9px` ボールド数字（例：`100`, `85`）＋充電中サンダーマーク（⚡）で視認性を大幅向上
  - `cloud_server/Dockerfile`, `cloud_server/scheduler.py`:
    - Dockerfile に `scheduler.py` を追加し、コンテナ内 SQLite パスを `/tmp/meebo_cloud_scheduler.db` へ統一して Cloud Run 東京へデプロイ完了
- **ロールバック方法**:
  - v5.0.1 へ戻す: `git checkout release/v5.0.1-date-wday-and-bold-battery`
  - v5.0 へ戻す: `git checkout release/v5.0-robust-scheduler-timer-alarm`

### [Release v5.0.2] 2026-12-05 22:59 — 明日/昨日/今日の曜日・日付の0ms確定応答修正 & 左上時刻シンプル化
- **Git タグ**: `release/v5.0.2-exact-weekday-and-clean-clock`
- **変更ファイル**:
  - `server/context_info.py`, `server/main.py`, `cloud_server/app.py`:
    - 「明日の曜日は？」等で LLM が曜日計算を誤る問題を根治する `build_direct_datetime_reply()`（0ms・カレンダー計算誤りゼロ）を追加し、プロンプトにも昨日・今日・明日・明後日の日付と曜日を明記
  - `firmware/main/display.c`:
    - 左上表示を `HH:MM` のみのシンプル表示へ戻し、バッテリーアイコン内の大型ボールド数字（`%` なし）＋充電サンダーマーク（⚡）は維持
- **ロールバック方法**:
  - v5.0.2 へ戻す: `git checkout release/v5.0.2-exact-weekday-and-clean-clock`
  - v5.0.1 へ戻す: `git checkout release/v5.0.1-date-wday-and-bold-battery`

### [Release v5.1] 2026-12-05 23:55 — 内蔵13曲の原曲楽譜ベース全面監査・拍子/メロディ/リズム完全修正
- **Git タグ**: `release/v5.1-authentic-song-rhythms`
- **変更ファイル**:
  - `server/singer.py`:
    - **合成タイミングのメトロノーム精度化**: 小節間の固定無音挿入 (`0.06s`) を撤廃し、促音 (`CL`) の不当な短縮クランプを削除、`prePhonemeLength` / `postPhonemeLength` を `0.005s` に最適化して休符 `R` による厳密な拍管理を実現（全13曲の実測長ドリフト `±1.1%` 以内）
    - **ぞうさん（團伊玖磨）**: 原曲 F major 3/4 ワルツ（`ファ(1.5)レ(0.5)ド(1)`〜全8小節×3拍=`[6.0, 6.0, 6.0, 6.0]`、BPM 104）へ音程・リズムを完全刷新
    - **メリーさんのひつじ**: 原曲 4/4（`E4. D8 C4 D4 | E4 E4 E4 R4 | D4 D4 D4 R4 | E4 G4 G4 R4 ...`、BPM 180、計32拍）へ歌詞・音符ズレを完全修正
    - **どんぐりころころ（梁田貞）**: 原曲 C major 2/4 マーチ（全16小節×2拍=`[8.0, 8.0, 8.0, 8.0]`、BPM 114、1番フルコーラス「あそびましょう」まで収録）へ刷新
    - **たなばたさま（下総皖一）**: 原曲 F major 4/4（全8小節×4拍=`[8.0, 8.0, 8.0, 8.0]`、BPM 144）へ刷新
    - **むすんでひらいて（ルソー）**: 原曲 C major 4/4（`E4 E8 D8 C4 C4 | D4 D4 E8 D8 C4 | G4 G8 F8 E4 E4 | D8 C8 D8 E8 C2`、`[4.0, 4.0, 4.0, 4.0]`、BPM 116）へ刷新
    - **ドレミの歌**: 原曲 4/4（2小節=8.0拍×4、`れはれもんのれ` / `ふぁはふぁいとのふぁ` の全音符伸び不足を修正、BPM 144）
    - **ハッピーバースデー**: 原曲 F major 3/4（アウフタクト1拍＋3拍＋2拍=各6.0拍×4、欠落していた「トゥーユー」を全フレーズに正しく復元、BPM 112）
    - **ちょうちょう**: 原曲 4/4（冒頭「ちょ(G)う(E)ちょう(E-) / ちょ(F)う(D)ちょう(D-)」の音符割り当てと拍合計 `[4.0, 4.0, 4.0, 4.0]` を修正）
    - **ジングルベル**: 原曲 4/4（2小節=8.0拍×4、BPM 184）へ休符・拍合計を修正
    - **チューリップ・かえるのうた・きらきら星・ミーボのうた**: 全小節の拍合計を厳密化（きらきら星は高評価のリズムを維持）
- **検証結果**:
  - 実機 VOICEVOX (`http://127.0.0.1:50022`) で全13曲の全セグメントを検証し、**モーラ数不一致 0 件**・**実測再生時間ドリフト -1.1%〜+1.1%** を確認
- **ロールバック方法**:
  - v5.1 へ戻す: `git checkout release/v5.1-authentic-song-rhythms`
  - v5.0.2 へ戻す: `git checkout release/v5.0.2-exact-weekday-and-clean-clock`

### [Release v5.2] 2026-12-06 00:01 — タイマー/ストップウォッチ/アラームの時計アイコン化 & 本格パーティークラッカー(🎉)演出強化
- **Git タグ**: `release/v5.2-clock-badges-and-party-cracker`
- **変更ファイル**:
  - `firmware/main/scheduler_edge.c`, `firmware/main/display.c`:
    - 上部バッジの文字プレフィックス（`T` / `S`）を廃止し、**13×13px の本格ドット絵時計アイコン＋時刻**へ刷新：
      - **タイマー稼働中**（シアン枠）：ツインベル付き目覚まし時計アイコン（1秒ごとに針がチクタク動作）＋残り時間 `MM:SS`
      - **ストップウォッチ稼働中**（ライム枠）：上部リューズ＋ラップボタン付きストップウォッチアイコン（針が4方向に回転）＋経過時間 `MM:SS`
      - **アラーム／お知らせ予約中**（24時間以内・ゴールド枠）：赤ツインベル付き目覚まし時計アイコン＋予約時刻 `HH:MM`
    - **お祝い＆タイマー/アラーム終了時のクラッカー演出（`DISPLAY_SCENE_CELEBRATE`）を大幅強化**：
      - 立体3Dハイライト＆陰影付き**紅白金らせん縞模様の三角コーン**、**フリル縁取り＋暗い空洞の立体口元**、先っぽの**引きひも＆引き輪**を完全左右対称で描画
      - 口元から**破裂フラッシュ**と**4本のくるくる紙テープ**が飛び出し、直上エリア（`part == 0`）および頭上の空エリアまでシームレスに紙テープ・紙吹雪・キラキラ4芒星（✦）が弾ける演出へアップグレード
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・LAN 再接続確認完了
- **ロールバック方法**:
  - v5.2 へ戻す: `git checkout release/v5.2-clock-badges-and-party-cracker`
  - v5.1 へ戻す: `git checkout release/v5.1-authentic-song-rhythms`

### [Release v5.3] 2026-12-06 00:08 — 原曲楽譜準拠のクリスマスソング5曲追加（全6曲体制）& サンタ帽シーン自動連動
- **Git タグ**: `release/v5.3-christmas-songs-pack`
- **変更ファイル**:
  - `server/singer.py`:
    - 従来の「ジングルベル」に加え、原曲楽譜準拠のクリスマス定番 **5曲**（計 **6曲**）を新規追加：
      - **きよしこの夜**（Bb major 6/8, BPM 116, 全12小節×3拍=36.0拍）
      - **おめでとうクリスマス / We Wish You a Merry Christmas**（G major 3/4, BPM 138, 24.0拍）
      - **赤鼻のトナカイ**（C major 4/4, BPM 144, 32.0拍）
      - **サンタが街にやってくる**（C major 4/4, BPM 138, 29.0拍）
      - **あわてんぼうのサンタクロース**（F major 4/4, BPM 122, 41.0拍）
    - 「クリスマスソング歌って」「クリスマスの歌うたって」の汎用リクエスト時は、前回と重複しないよう全6曲からランダムローテーション選曲
  - `server/mood_scene.py`, `server/main.py`:
    - クリスマス曲キーワード判定を `celebrate` より優先配置し、どのクリスマス曲を歌う時も自動で **クリスマス演出シーン（サンタ帽＋降雪＋イルミネーション）** を表示するよう連動
- **検証結果**:
  - 実機 VOICEVOX (`http://127.0.0.1:50022`) で全6クリスマス曲を実合成検証し、**モーラ不一致 0件・実測再生時間ドリフト -0.1%〜+0.8%**、全プロンプトでのクリスマスシーン連動を確認
- **ロールバック方法**:
  - v5.3 へ戻す: `git checkout release/v5.3-christmas-songs-pack`
  - v5.2 へ戻す: `git checkout release/v5.2-clock-badges-and-party-cracker`

### [Release v5.3.1] 2026-12-06 00:14 — クラッカー紙テープの逆戻り修正 & 曲名誤認識時のバグ応答を4重ガードで根治
- **Git タグ**: `release/v5.3.1-cracker-physics-and-song-guards`
- **原因調査（「ジングルベルを歌って」後の異常応答）**:
  - 実機ログより、音声認識が「ジングルベル」を1文字違いの「リングルベル」と誤認識 → 内蔵曲の完全一致から漏れて iTunes 検索へフォールバック → スパム系カバー曲（`Relaxing BGM Lab「ジングルベル〜波音に包まれる聖夜のオルゴール〜 (Cover) [ディズニーソング]」`）を取得 → LLM 作曲が意味不明文字列（`ららみめぬるふゆほしかさきら`）を生成し、そのまま検証なしで読み上げてしまったことが判明。
  - 併せて「1分間のタイマーをセットして」→「1分間の台湾をセットして」の音声認識ミスも確認。
- **変更ファイル**:
  - `firmware/main/display.c`:
    - シーン開始時刻 `s_scene_start_ms` を導入し、クラッカーの破裂フラッシュ・紙テープ4本・直上テープ・頭上テープを**ワンショット発射（0〜760ms で伸びきり）→ 伸びた状態を維持して外向きにひらひら揺れ続ける**自然な物理アニメーションへ刷新（ループ時に筒へ吸い戻る不自然挙動を完全解消）
  - `server/stt.py`, `server/stt_corrections.json`:
    - Whisper 初期プロンプトに全内蔵曲名・クリスマス曲名・タイマー/ストップウォッチ/アラーム語彙を追加し、「リングルベル→ジングルベル」「〜の台湾→〜のタイマー」「タイマーをベッド→タイマーをセット」等の自動補正ルールを追加
  - `server/singer.py`, `server/llm.py`:
    - **4重の再発防止ガード**を実装：
      1. `_match_builtin_song()` に `difflib.SequenceMatcher` による**ファジー照合（閾値 0.72）**を追加し、1〜2文字の聞き間違い（「リングルベル」「メリーさんのひつぎ」等）を即座に本家内蔵曲へ救済
      2. **iTunes 検索結果のスパム除外**（オルゴール / BGM / Relaxing / Cover / 睡眠用 等）＆**解決済み曲名の内蔵曲再照合**（カバー曲にヒットしても本家内蔵楽譜へ自動切替）
      3. `_is_valid_composed_song()` 品質ゲートを新設し、空表示・不整合モーラ・意味不明な文字羅列を厳格に拒否して安全な内蔵曲へフォールバック
      4. `llm.compose_song_score()` のプロンプトに「意味の通じる自然な日本語ひらがな・displayとscoreの一致」を明示
- **検証結果**:
  - 誤認識・ファジー照合・iTunes 再照合・異常スコア拒否の全リグレッションテスト通過、CoreS3 実機フラッシュ＆再接続確認完了
- **ロールバック方法**:
  - v5.3.1 へ戻す: `git checkout release/v5.3.1-cracker-physics-and-song-guards`
  - v5.3 へ戻す: `git checkout release/v5.3-christmas-songs-pack`

### [Release v5.3.2] 2026-12-06 00:21 — 「We Wish You a Merry Christmas」英語版追加（クリスマス全7曲）
- **Git タグ**: `release/v5.3.2-we-wish-english`
- **変更ファイル**:
  - `server/singer.py`, `server/stt.py`, `server/mood_scene.py`:
    - 日本語版「おめでとうクリスマス」に加えて、原曲 3/4 拍子（G major, BPM 138, `[6.0, 6.0, 6.0, 6.0]`）の英語版 **`We Wish You a Merry Christmas`** (`we_wish_en`) を追加（クリスマス曲全7曲体制）
    - 「We Wish You a Merry Christmas」「ウィーウィッシュユーアメリークリスマス」「英語でクリスマスソング歌って」等で自動選曲＋サンタ帽クリスマス演出連動
- **検証結果**:
  - 実機 VOICEVOX でモーラ不一致 0件・実測再生時間 `10.46s`（理論 `10.43s`、+0.2%）・ルーティング＆シーン連動を確認
- **ロールバック方法**:
  - v5.3.2 へ戻す: `git checkout release/v5.3.2-we-wish-english`
  - v5.3.1 へ戻す: `git checkout release/v5.3.1-cracker-physics-and-song-guards`

### [Release v5.4] 2026-12-06 00:26 — 歌唱時の長い伸ばしノイズ根治（ピッチ同期 PSOLA クリーンサステイン DSP）
- **Git タグ**: `release/v5.4-clean-psola-sustain`
- **原因**:
  - VOICEVOX `0.14.4` トークモデルの HiFi-GAN ボコーダは母音長が `~0.35s` を超えると周期性が急激に崩壊し（実測 `0.91 → 0.21`）、高域ノイズ（`>4kHz`）が約4倍に跳ね上がってザラザラ・息漏れノイズが発生する特性があった。
- **変更ファイル**:
  - `server/singer.py`:
    - 長い伸ばし（`vowel_length > 0.32s`）の母音は VOICEVOX に最もクリアな **`0.28s`** だけ合成させ、超過分を新設の `_stretch_vowel_psola()`（自己相関でピーク定常母音コアから最適ピッチ周期を特定＋位相ロック Hann クロスフェードによるピッチ同期オーバーラップ加算＋自然な語尾ダイナミクス `1.0 → 0.88`）でノイズゼロ延長する方式へ刷新
    - 各フレーズ両端に極短 `2ms` コサインフェードを追加し、休符境界のプチノイズも根治
- **検証結果**:
  - ぞうさん「よーーー」1.44秒伸ばしの周期性が `0.213 → 0.974`、赤鼻のトナカイ「はーーー」`0.965`、ドレミの歌「れーーー」`0.875` へ劇的改善
  - 全19曲のタイミングドリフト `-1.2%〜+0.6%` 以内を確認
- **ロールバック方法**:
  - v5.4 へ戻す: `git checkout release/v5.4-clean-psola-sustain`
  - v5.3.2 へ戻す: `git checkout release/v5.3.2-we-wish-english`

### [Release v5.4.1] 2026-12-06 00:30 — 口笛を吹くときの「すぼめた口笛の口（😙）」常時表示＆息ライン演出
- **Git タグ**: `release/v5.4.1-whistle-mouth-animation`
- **原因**:
  - 口笛再生中も通常の口パク（`g_lip_sync_active`）が有効になっていたため、`display_draw_mouth_open()` が口笛の丸口を上書きし、`display_draw_mood(..., mouth_busy=true)` が口笛口の描画をスキップしていた。
- **変更ファイル**:
  - `firmware/main/main.c`:
    - `g_mood == DISPLAY_MOOD_WHISTLE` の再生中は通常口パク描画を抑止し、`display_draw_mood(..., false)` で再生開始フレームから終了まで口笛の口を常時アニメーション表示するよう修正
  - `firmware/main/display.c`:
    - `DISPLAY_MOOD_WHISTLE` の口描画を、リズムに合わせてぷくっと脈動する**くっきりすぼめた丸口（r=7..8 / 内穴 r=3..4）**＋音符♪方向へふわっと流れる**口笛の息ライン（ペールシアン＆ゴールド）**へアップグレード
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・LAN 再接続確認完了
- **ロールバック方法**:
  - v5.4.1 へ戻す: `git checkout release/v5.4.1-whistle-mouth-animation`
  - v5.4 へ戻す: `git checkout release/v5.4-clean-psola-sustain`

### [Release v5.4.2] 2026-12-06 00:40 — ジングルベルのサビ歌詞×メロディ一致修正 & 真の単調1周期 TD-PSOLA による伸ばしノイズ完全解消
- **Git タグ**: `release/v5.4.2-jingle-bells-and-monotonic-tdpsola`
- **原因**:
  1. **ジングルベル**: Aメロ歌詞（「はしれそりよ かぜのように…」）をサビメロディ（`ミ ミ ミー / ミ ミ ミー / ミ ソ ド レ / ミーーー`）に載せてしまっていたため、原曲と合致していなかった。
  2. **伸ばしノイズ悪化（v5.4）**: 4〜5周期（約15ms）グレインの折り返しループにより **60〜70Hz 帯のブブブ変調ノイズ** が発生し、さらに語尾減衰部の息漏れ波形まで伸ばしていた。
- **変更ファイル**:
  - `server/singer.py`:
    - **ジングルベル**: 原曲サビ楽譜（`ミ ミ ミー / ミ ミ ミー / ミ ソ ド. レ / ミーーー / ファ ファ ファ. ファ / ファ ミ ミ ミミ / ソ ソ ファ レ / ドーーー`, C major 4/4, BPM 180）に正しいサビ歌詞 **「ジングルベル ジングルベル すずがなる / すずのリズムに ひかりのわがまう」** を1モーラ1音符で厳密対応
    - **`_stretch_vowel_psola()` を真の単調1周期線形時間伸長 TD-PSOLA へ全面刷新**:
      - 折り返しループを完全廃止し、実波形から真のピッチ周期 `P` を検出して高エネルギー連続定常コアのみを抽出、1周期 `P` ステップ × `2*P` Hann 窓（数学的 COLA=1.000）＋隣接周期モーフィングで先頭から末尾へ単調伸長
      - 適用対象も `> 0.38s` の長音のみに絞り、短・中音はネイティブ VOICEVOX のまま保持
- **検証結果**:
  - 全19曲（延べ104箇所の長音）で `20〜120Hz` 変調ノイズ最大 **`0.29%`**・タイミングドリフト **`-1.2%〜+0.7%`**・ジングルベルモーラ不一致 **0件** を確認
- **ロールバック方法**:
  - v5.4.2 へ戻す: `git checkout release/v5.4.2-jingle-bells-and-monotonic-tdpsola`
  - v5.4.1 へ戻す: `git checkout release/v5.4.1-whistle-mouth-animation`

### [Release v5.4.3] 2026-12-06 02:50 — 伸ばしのキンキン感解消（温かみシェルフ＆微細ビブラート）＋「きよしこの夜」讃美歌109番 3/4 楽譜準拠＋「なのはにとまれ」等 OpenJTalk 誤読一括修正
- **Git タグ**: `release/v5.4.3-warm-sustain-and-silent-night`
- **原因**:
  1. **伸ばしのキンキン感（金属的響き）**: v5.4.2 の固定整数周期 TD-PSOLA により 3〜6kHz 帯の倍音が規則的コム状に立ち、CoreS3 の小型スピーカーでキンキンした響きになっていた。また `し` 等の摩擦音直後で raw RMS 探索が摩擦音側を拾うケースがあった。
  2. **「きよしこの夜」のリズム・歌詞ズレ**: 旧スコアは 6/8 の 8分音符を 16分音符相当（約2倍速）に詰め込んだうえ、1小節目に「きよしこのよ」の6モーラ全部を押し込んでおり、本来の讃美歌109番（由木康訳・3/4拍子・全24小節）とフレーズ全体がズレていた。
  3. **「なのはにとまれ」等の OpenJTalk 誤読**: ひらがな `なのはにとまれ` が助詞 `は` と誤解析され `ナノワニトマレ` と歌唱されていた。全19曲監査の結果、`ちょうちょう` 2箇所（`なのはにとまれ`/`なのはにあいたら`）、`たなばたさま`（`ささのは→ササノワ`）、`ドレミの歌`（`れは→レハ`）、`かえるのうた`（`のうたが→ノオタガ`）も同時に発見。
- **変更ファイル**:
  - `server/singer.py`:
    - **温かみのある TD-PSOLA 伸ばし**: `_warm_sustain_filter()`（ゼロ位相 2.55kHz 穏やかシェルフ＋75Hz DC/ランブル除去）を伸ばし区間のみに滑らかブレンド、パラボラ補間によるサブサンプル基本周期推定（`p_exact`）、140ms後から入るごく自然な歌声微細ビブラート（`±0.55%`, `5.2Hz`）＋ `win_sum` 厳密正規化、有声周期性優先ピッチ検出＆摩擦音除外フィルタ、適用閾値を `> 0.42s`（`_MAX_CLEAN_VOWEL_SEC = 0.34`）へ引き上げ
    - **「きよしこの夜 (`silent_night`)」全面書き直し**: 讃美歌109番（由木康訳）の公式 3/4 拍子楽譜（全24小節×3.0拍＝72.0拍、原調 Bb major `Bb3..Eb5`、BPM 104）に 100% 準拠（`きーいよ しーーー / こーのよ るーー / ほーし はーーー / ひーか りーー / すーく いーいの みーいこ はーー / まーぶ ねーえの なーあか にーー / ねーむ りーいた もーーー うーー / いーいと やーあす くーーーー`）
    - **全19曲 OpenJTalk 発音修正**: `ちょうちょう`（`なのハにとまれ` / `なのハにあいたら` → `ナノハ`）、`たなばたさま`（`ささのハさらさら` → `ササノハ`）、`ドレミの歌`（`どわ`/`れわ`/`みわ`/`ふぁわ` → 全4フレーズ `ワ` 統一）、`かえるのうた`（`かえるのウたが` → `カエルノウタガ`）
- **検証結果**:
  - 実稼働 GPU VOICEVOX (`127.0.0.1:50022`) で全19曲を合成検証：モーラ不一致 **0件**、TD-PSOLA フォールバック **0件**、全19曲タイミング誤差 **`±1.00%` 以内**（`silent_night`: `41.54s` 対 `41.69s`, `+0.36%`）、全19曲 `20〜120Hz` バズ最大 **`0.02%`**、主要長音の `200〜2500Hz` 温かみ帯域 **`95〜99.8%`** を確認
- **ロールバック方法**:
  - v5.4.3 へ戻す: `git checkout release/v5.4.3-warm-sustain-and-silent-night`
  - v5.4.2 へ戻す: `git checkout release/v5.4.2-jingle-bells-and-monotonic-tdpsola`

### [Release v5.5] 2026-12-06 03:10 — 誕生日の歌（名前呼び対応＋日本語版＋誕生日演出連動）＆全内蔵曲の1番フル歌唱対応
- **Git タグ**: `release/v5.5-full-verse1-and-birthday-songs`
- **変更ファイル**:
  - `server/singer.py`:
    - **誕生日の歌の強化＆日本語版追加**:
      - `birthday`（ハッピーバースデー トゥーユー）の第3フレーズ「ディア 〇〇」がユーザー名（`_split_kana_moras()` で 2〜4モーラ自動分割、例：`ディア たいち`）を実際に歌唱するよう改善
      - 日本語版 `birthday_jp`（たんじょうびのうた：`たんじょうび おめでとう〜 / おたんじょうびい 〇〇〜`）を新設（「日本語の誕生日の歌」「おたんじょうびおめでとうの歌」で起動）
      - `is_sing_request()`・`_match_builtin_song()`・ファジー辞書に「誕生日の歌」「たんじょうびのうた」「誕生日ソング」「バースデーソング」「happy birthday」を追加、`is_last_song_birthday()` を新設
    - **途中で終わっていた全6曲を本家楽譜どおり 1番フルへ拡張**（全20曲すべて 1番フル完結）:
      - **ドレミの歌 (`doremi`)**: `そはあおいそら / らはらっぱのら / しはしあわせよ / さあうたいましょう` まで全16小節（64拍）へ完全収録
      - **ちょうちょう (`butterfly`)**: `さくらのはなの / はなからはなへ / とまれよあそべ / あそべよとまれ` まで全16小節（32拍）へ完全収録
      - **むすんでひらいて (`musunde`)**: `またひらいて てをうって そのてをうえに`〜終結まで全12小節（A-B-A）へ完全収録
      - **ジングルベル (`jingle`)**: Aメロ（`はしれそりよ〜はなになるよ`）＋サビ前後半（`すずのリズムに〜` / `もりにはやしに ひびきながら`）の全32小節フル収録
      - **赤鼻のトナカイ (`rudolph`)**: `でもそのとしの クリスマスのひ〜こよいこそはと よろこびました` まで全32小節（128拍）フル収録（`こよいこそわと` 発音修正済み）
      - **サンタが街にやってくる (`santa_town`)**: A1→A2（`ねえきこえてくるでしょ〜`）→B（`まちきれないで〜プレゼントもって`）→A3 の 1番フル構成へ拡張
  - `server/main.py`:
    - 誕生日の歌を歌う際に自動的に CoreS3 画面を `scene="birthday"`（パーティーハット＋紙吹雪）へ切り替え
- **検証結果**:
  - 実稼働 GPU VOICEVOX (`127.0.0.1:50022`) で全20曲を合成検証：モーラ不一致 **0件**、TD-PSOLA フォールバック **0件**、全20曲タイミング誤差 **`±1.02%` 以内**（`doremi` `+0.01%`, `rudolph` `+0.04%`, `santa_town` `+0.03%`）、`20〜120Hz` バズ最大 **`0.02%`**
  - ローカルサーバー再起動・CoreS3 LAN 再接続 (`/health` `core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.5 へ戻す: `git checkout release/v5.5-full-verse1-and-birthday-songs`
  - v5.4.3 へ戻す: `git checkout release/v5.4.3-warm-sustain-and-silent-night`

### [Release v5.5.1] 2026-12-06 03:15 — ハッピーバースデー／たんじょうびのうたの語尾途切れ解消・豊かなロングトーン化
- **Git タグ**: `release/v5.5.1-birthday-full-sustain`
- **原因**:
  - `はっぴいばあすでとぅうゆう` を 12 モーラ単一フレーズで合成していたため、VOICEVOX の文末音量減衰により後半 `とぅうゆう` の音量が最大 20 分の 1（RMS `0.001`）まで落ち込んで途切れて聞こえていた。また「ユー」を `ゆ(1.0)+う(0.75)` に分割していたため末尾 `う` が TD-PSOLA 閾値未満となりすぐ減衰していた。
- **変更ファイル**:
  - `server/singer.py`:
    - `birthday` / `birthday_jp` で「トゥーユー」「ディア〇〇」「おめでとう」直前に極短 `0.05` 拍ブレスを入れて独立セグメント化し、文末減衰を解消
    - 「ばー」「とぅー」「ゆーーー」「おめでとーーー」を単モーラ長音へ統合して TD-PSOLA で最後まで伸びやかに持続（最終音は 2.75 拍＝約 1.5 秒の豊かなロングトーン、BPM 108）
    - `_build_birthday_name_events()` も語尾が無声化しやすい名前（例：`たいち`）に純母音を続けて豊かに伸ばすよう改善
- **検証結果**:
  - `birthday` 最終 1.2 秒の RMS が `0.004 → 0.023` へ大幅改善、モーラ不一致 **0件**、フォールバック **0件**、20〜120Hz バズ **`0.01%`**
- **ロールバック方法**:
  - v5.5.1 へ戻す: `git checkout release/v5.5.1-birthday-full-sustain`
  - v5.5 へ戻す: `git checkout release/v5.5-full-verse1-and-birthday-songs`

### [Release v5.5.2] 2026-12-06 04:22 — じゃんけん時の右側「謎の縦線」バグ完全修正（右マージン上書き保護＆目クリア領域適正化）
- **Git タグ**: `release/v5.5.2-janken-right-margin-fix`
- **原因**:
  1. ミーボのじゃんけん手カード（右側 `x=260..313, y=72..135`）を表示した直後に、勝敗演出の `display_draw_mood()`（`x=268..315` を黒クリア）や `display_draw_scene()`（`x=264..315` を黒クリア）が保護なしで発火し、手カードの右側 85〜90% を消去して **左端の縦枠線（4〜8px 幅）だけを謎の線として残していた**。
  2. さらに考え中・聞き取り中・気分クリア等の目エリア消去矩形（`x=50..269`）が手カード左端（`x=260..269`）に 10px 食い込んでおり、手カードの左辺を切り欠いていた。
  3. `draw_rounded_rect()` の角丸枠計算で `a > r - 2` のときに `sqrtf(負数)` を渡していた潜在 UB も解消。
- **変更ファイル**:
  - `firmware/main/display.c`:
    - `display_draw_mood` / `display_clear_mood` / `display_draw_scene` / `display_clear_scene` / `display_draw_petting` / `display_clear_petting` の右マージン描画・消去すべてに `if (!s_janken_hand_visible)` ガードを追加
    - 目エリア消去矩形を全箇所 `x=58..257`（幅 200px）へ適正化し、左右マージン（`x<=55`）およびじゃんけん手カード（`x>=262`）と完全非干渉化
    - `display_draw_janken_meebo_hand()` を `x=262..315` へ綺麗に揃え、描画前・消去時に右マージン全体（`x=260..317, y=56..167`）を確実にクリーンアップ
    - `draw_rounded_rect()` の負数平方根ガードを追加
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・LAN 再接続 (`core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.5.2 へ戻す: `git checkout release/v5.5.2-janken-right-margin-fix`
  - v5.5.1 へ戻す: `git checkout release/v5.5.1-birthday-full-sustain`

### [Release v5.6] 2026-12-06 04:45 — クラッカーの真のワンショット「パーン！」物理化＆全アニメーション 30FPS 連続滑らか化
- **Git タグ**: `release/v5.6-smooth-30fps-and-oneshot-cracker`
- **変更ファイル**:
  - `firmware/main/display.c`:
    - **パーティークラッカー (`DISPLAY_SCENE_CELEBRATE`) を真のワンショット物理へ刷新**:
      - 発射瞬間（`0..180ms`）に筒の軽い反動キック（`2px`）＋一度きりの「パーン！」破裂フラッシュ
      - 紙テープ4本＆カラフル紙吹雪20枚が空気抵抗＋重力付き放物線で一気に打ち上がり、口元から離脱してひらひら画面外へ落ち切る（**`2.6s` 以降は再発射・ループ一切なし**。静かなクラッカーと上品に呼吸する小さな星くずの余韻のみ）
    - **全シーン＆表情演出を 30FPS（`32ms`）＋連続 float 時間（`t_sec`）へ全面刷新**（承認済み顔デザインは 100% 維持）:
      - 従来の `55ms` 更新×整数 `tick = now_ms / 45` のビートジャダー（数フレームごとのカクつき）を完全解消
      - **晴れ (`SUNNY`)**: 鳥の羽ばたきを連続サイン波化＆画面端外 `-14..232` へ自然に出入り（途中ワープ解消）、太陽光の柔らかな呼吸
      - **雪 (`SNOW`)・クリスマス (`CHRISTMAS`)**: 手前/奥の 2 層パララックス雪落下＋上品に明滅するクリスマス・イルミネーション
      - **誕生日 (`BIRTHDAY`)**: 3D 回転幅変化付きパララックス紙吹雪＋ポンポンのきらめき
      - **夜 (`NIGHT`)・七夕 (`TANABATA`)**: 緩急イージング付き流れ星＋滑らかな星の明滅
      - **雨 (`RAIN`系)・雷 (`THUNDER`)・台風 (`TYPHOON`)**: 画面外から滑らかに出入りする雨粒・強風・自然な2連稲妻
      - **気分 (`display_draw_mood`)・おやすみ (`display_draw_sleeping`)・なでなで (`display_draw_petting`)**: すべて 30FPS 化、怒りマーク💢の滑らか脈動、口笛音符♪・息ライン・`Zzz`・ハート♥の途切れゼロ連続浮遊へ改善
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・LAN 再接続 (`core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.6 へ戻す: `git checkout release/v5.6-smooth-30fps-and-oneshot-cracker`
  - v5.5.2 へ戻す: `git checkout release/v5.5.2-janken-right-margin-fix`

### [Release v5.6.1] 2026-12-06 12:38 — 勝手な「くすぐったいよ〜」誤反応（ゴーストタッチ／単発ノイズ）を完全防止
- **Git タグ**: `release/v5.6.1-phantom-touch-guard`
- **原因**:
  1. **FT6336U タッチドライバ (`board_touch_read`) のバリデーション不足**: I2C ノイズやバス浮き（`0xFF` 等）で `touches = 15`・`event = No Event (3)`・座標 `(4095, 4095)` が返っても有効タッチと誤認していた。
  2. **なでなで判定のデバウンス・動作検証なし**: 単発 1 フレーム（16ms）の静電・電源ノイズでも即座に `g_petting_now = true` となり、次フレームで `realtime_send_petted()`（「くすぐったいよ〜、えへへ！」等）が発火していた。
- **変更ファイル**:
  - `firmware/main/board.c`:
    - `board_touch_read()` で `touches ∈ [1, 2]`、Event Flag `0 (Press Down) / 2 (Contact)` のみ許可、Touch ID `0x0F` 除外、画面座標範囲 `(0..319, 0..239)` および `(0,0)` スパイク除外を厳格適用
  - `firmware/main/main.c`:
    - 2 フレーム連続接触デバウンスを導入し、単発 EMI/静電スパイクを完全遮断（実タッチ操作・じゃんけんボタン・設定パネルは従来どおり軽快に応答）
    - 起動直後 4 秒間の自己キャリブレーション猶予を追加
    - 「なでなで」アニメーションは 140ms 以上継続タッチ（または 80ms 以上＆18px 以上スライド）で開始、「くすぐったいよ〜」等の音声発火は **32px 以上×240ms 以上の実際のなで操作**、または **650ms 以上×20 フレーム以上のしっかり長押し** のみに厳格化（1 フレーム 80px 超の異常ジャンプも累積除外、通知クールダウン 6 秒）
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・LAN 再接続 (`core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.6.1 へ戻す: `git checkout release/v5.6.1-phantom-touch-guard`
  - v5.6 へ戻す: `git checkout release/v5.6-smooth-30fps-and-oneshot-cracker`

### [Release v5.7] 2026-12-06 13:54 — 食事・食べ物の話題で「有名フードアイコン＋電気スナック⚡＋実際に食べるもぐもぐ口アニメーション」を追加
- **Git タグ**: `release/v5.7-eating-animation-and-food-icons`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/realtime.c`, `firmware/main/display.c`, `firmware/main/main.c`:
    - 新シーン `DISPLAY_SCENE_EATING`（`"eating"`, ID `15`）を追加
    - **有名食べ物ピクセルアート 7 種 (`draw_food_icon_canvas`)** を実装：おにぎり🍙・**電気ボルトスナック⚡（ミーボの本物のごはん！）**・ハンバーガー🍔・ショートケーキ🍰・お寿司🍣・湯気つきラーメン🍜・ドーナツ🍩
    - **3 エリア連動 30FPS 演出**:
      - 上部スカイ：湯気立つラーメン🍜・おにぎり🍙・ショートケーキ🍰・お寿司🍣がキラキラ浮遊（時計保護）
      - 左マージン：ハンバーガー🍔・ドーナツ🍩がワクワク浮遊
      - 右マージン：充電ゲージがぐんぐん貯まる**電気エネルギーバッテリー🔋**＋きらめく**電気ボルトスナック⚡**（じゃんけん手カード表示時は自動保護）
      - **口元の本格もぐもぐアニメ (`display_draw_eating_mouth`)**: 発話終了後 約 5.5 秒間、実際に食べ物アイコン（🍙→⚡→🍰→🍔→🍣→⚡）が右から放物線で口へ運ばれ、**「あーん！」→「ぱくっ！」（スパーク＆食べかす）→「もぐもぐ…」→満足スマイル** の順で実際に食べているようにアニメーション
  - `server/mood_scene.py`, `server/llm.py`, `server/main.py`:
    - 食事・食べ物の話題（ごはん・ラーメン・お寿司・ケーキ・ハンバーガー・お腹すいた等 60+ キーワード）で自動的に `scene="eating"` + `mood="happy"` を発火（クリスマス・誕生日等の特別イベントは優先維持）
    - LLM システムプロンプトに「食べ物の話題は一緒にワクワクしつつ、ときどき『ミーボのほんとのごはんは電気だけどね！』とユーモラスに返す」ルールを追加
    - 管理 Web UI に「🍙 もぐもぐ」手動テストボタンを追加
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・ローカルサーバー再起動・LAN 再接続 (`core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.7 へ戻す: `git checkout release/v5.7-eating-animation-and-food-icons`
  - v5.6.1 へ戻す: `git checkout release/v5.6.1-phantom-touch-guard`

### [Release v5.7.1] 2026-12-06 14:02 — 食べるアニメーションを「話題に出たその 1 品だけ」表示＆ 2 口ワンショット食べきり仕様へ洗練
- **Git タグ**: `release/v5.7.1-single-food-eating`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/realtime.c`, `firmware/main/display.c`:
    - `display_set_eating_food(int food_id)` を追加し、`eating_<food>` 文字列（10 種：`onigiri`🍙 / `electric`⚡ / `burger`🍔 / `cake`🍰 / `sushi`🍣 / `ramen`🍜 / `donut`🍩 / `pizza`🍕 / `curry`🍛 / `apple`🍎）をデコードして選択中の 1 品だけをセット
    - ピクセルアートに **ピザ🍕・カレー🍛・りんご🍎** の 3 種を追加し全 10 種へ拡充
    - 上部スカイおよび左マージンへの複数食べ物アイコン同時表示を廃止（画面をすっきり整理）
    - 発話中は右端に「今から食べるその 1 品だけ」が待機し、口元のもぐもぐアニメ開始と同時に右端をクリアして **口へ運ばれるその 1 品だけ** を表示
    - `display_draw_eating_mouth()` を **選択した 1 品を 2 口（0〜4.4 秒：`あーん！→ぱくっ！→もぐもぐ…`）で食べきり、満足スマイルで終わるワンショット仕様** に変更（別料理への切り替えループや無限ループを廃止）
  - `server/mood_scene.py`, `server/main.py`:
    - 話題に出た食べ物を 10 カテゴリ別に自動判定し、`eating_ramen` / `eating_sushi` / `eating_curry` / `eating_pizza` / `eating_burger` / `eating_cake` / `eating_donut` / `eating_apple` / `eating_onigiri` を送信（具体的な料理名がない「お腹すいた」「ごはん」等の話題ではミーボの本物のごはんである `eating_electric`⚡ を送信）
    - 管理 Web UI のテストボタンを「⚡ 電気もぐもぐ」「🍜 ラーメン」「🍙 おにぎり」の 3 種へ更新
- **検証結果**:
  - Python 12 ケース（10 種＋クリスマス／誕生日優先判定）全通過
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・ローカルサーバー再起動・LAN 再接続 (`core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.7.1 へ戻す: `git checkout release/v5.7.1-single-food-eating`
  - v5.7 へ戻す: `git checkout release/v5.7-eating-animation-and-food-icons`

### [Release v5.8] 2026-12-06 15:46 — 音声認識エンジンを Google 無料音声認識（Google Speech Recognition / `ja-JP`）へ置き換え
- **Git タグ**: `release/v5.8-google-stt`
- **変更ファイル**:
  - `server/config.py`, `server/requirements.txt`:
    - `STT_ENGINE = "google"`（`MEEBO_STT_ENGINE` で切替可）、`STT_LANGUAGE = "ja-JP"`、`STT_GOOGLE_TIMEOUT = 8.0`、`STT_FALLBACK_WHISPER = True` を追加
    - `SpeechRecognition` を依存パッケージへ追加（API キー不要・完全無料）
  - `server/stt.py`:
    - 標準 STT を `faster-whisper` から **Google Speech Recognition（Google Web Speech API / `ja-JP`）** へ全面置き換え
    - 起動時に Whisper をロードしないため **GPU VRAM 約 450MB を節約**（`gemma3:12b` + GPU VOICEVOX の安定性向上）、無音時の Whisper ハルシネーション（「ご視聴ありがとうございました」等）も解消
    - CoreS3 ES7210 マイク向けの自動ゲイン正規化（最大 28 倍・ピーク 75%）＋前後 120ms 無音パディング（語頭・語尾の子音欠け防止）を実装
    - Google 認識の複数候補（N-best `show_all=True`）からミーボ固有語彙・曲名・コマンド語彙を優先選択する `_select_best_alternative()` と、英語固有名詞（`Snow Man` / `Mrs. GREEN APPLE` 等）のスペースを保持しつつ日本語間の不要スペースを除去する `_normalize_ja_spaces()` を実装
    - 既存の `stt_corrections.json` および Google スプレッドシートの「言い間違い辞書」動的同期を継続適用
    - 万一のネット障害・タイムアウト時のみ 1 回リトライ後にローカル CPU 版 `faster-whisper` へ自動フォールバック（VRAM 消費ゼロ）
  - `server/main.py`:
    - `/health`、`/api/status`、起動ログ、Google スプレッドシートステータス欄に現在の STT エンジン（`Google Speech Recognition (ja-JP)`）を表示
- **検証結果**:
  - VOICEVOX 日本語音声テスト（標準 6 文＋10.4 秒長文＋CoreS3 微小マイク 4% 音量再現 4 文）で **全件 100% 正確に認識**、`whisper_loaded: False` を確認
  - ローカルサーバー再起動・`/health` にて `"stt_engine": "Google Speech Recognition (ja-JP)"` 稼働確認完了
- **ロールバック方法**:
  - v5.8 へ戻す: `git checkout release/v5.8-google-stt`
  - v5.7.1 へ戻す: `git checkout release/v5.7.1-single-food-eating`

### [Release v5.9] 2026-12-06 16:07 — 考え中＆聞き取り中の連動ほっぺた・傾聴口・リアルタイム青字表示・イベントカウントダウン・歌唱表現強化
- **Git タグ**: `release/v5.9-expressive-ui-countdown-and-singing`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - **考え中・聞き取り中の連動ほっぺた (`draw_anim_cheek_box`)**：目・口の動き（視線の左右移動・首かしげ・うなずき・声への反応）に付随して左右のほっぺたも 30FPS・ちらつきゼロで自然に動くよう実装（目・口・じゃんけん手カード・吹き出しと完全非干渉）
    - **聞き取り中らしい口元 (`draw_listen_mouth_box`)**：従来の笑顔カーブをやめ、静かな間はすっきり引き締まった傾聴口、声に反応すると「ふむふむ・ほぉ〜」と小さく丸く開く傾聴表現へ刷新
    - **聞き取り内容のリアルタイム青字表示 (`display_draw_balloon_colored`)**：聞き取り中の途中認識・確定認識テキストを鮮やかな青字 (`COLOR_LISTEN_BLUE = 0x01BF`) で吹き出し内へちらつきゼロ表示（長文は自動で最新末尾へ追従し枠からはみ出さない）
  - `server/vad_engine.py`, `server/stt.py`, `server/main.py`:
    - 発話中の音声バッファを非同期スナップショットで軽量 Google 部分認識 (`transcribe_pcm16_partial`) し、話している最中から `partial: true` で青字テキストを CoreS3 へライブ配信（短い発話も確定直後に青字表示）
  - `server/context_info.py`:
    - **正確なイベント・日付・曜日カウントダウン応答 (`_build_countdown_reply`)** を追加：「クリスマスまであと何日？」「クリスマスイブ／お正月／大晦日／バレンタイン／ひな祭り／こどもの日／七夕／ハロウィン」「12月25日まであと何日？」「今月／今年／週末／次の○曜日まであと何日？」をカレンダー計算誤差ゼロ・0ms で即答（未知カウントダウンに「今日は○月○日」と誤答しないガードも追加、LLM コンテキストにも直近イベント残日数を自動注入）
  - `server/singer.py`:
    - **原曲準拠の歌唱表現アップグレード（ミーボらしい可愛らしさは維持）**：
      - 全内蔵曲へ拍子（2/4・3/4・4/4）と曲調スタイル（`lullaby`/`waltz`/`bouncy_waltz`/`bouncy`/`march`/`legato`/`cute`）およびアウフタクト（弱起）拍位置を設定
      - フォルマント保持 TD-PSOLA (`_shape_vowel_psola`) により、ずんだもんの可愛い声質を保ったまま **音程ズレを最大 +72c → 最大 19c へ大幅改善**＋自然なポルタメント・歌い出ししゃくり・曲調別遅延ビブラート・滑らかな伸ばし＆息抜きリリースを実装
      - 子音先取りリズム制御（母音が拍頭にジャスト着地）＋軽快な曲での同音連打アーティキュレーション＋モーラ間音量レベリング（6.7 倍ムラ → 2.5 倍の自然な強弱レンジ）＆拍子・メロディ高低アーチ連動ダイナミクスを追加
- **検証結果**:
  - カウントダウン＆日時 16 テスト全通過、ライブ部分認識テスト通過、実機 VOICEVOX 歌唱音程・音量バランス・6 曲フル合成テスト通過
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・ローカルサーバー再起動確認完了
- **ロールバック方法**:
  - v5.9 へ戻す: `git checkout release/v5.9-expressive-ui-countdown-and-singing`
  - v5.8 へ戻す: `git checkout release/v5.8-google-stt`

### [Release v5.10] 2026-12-06 16:30 — 電源ON起床・眠そう電源OFF演出＆Wi-Fi／サーバー全状態のオフライン内蔵音声＆「Wi-Fi」表記統一
- **Git タグ**: `release/v5.10-offline-voices-wakeup-shutdown-and-server-status`
- **変更ファイル**:
  - `firmware/main/system_voices_adpcm.h`, `firmware/main/error_voice_adpcm.h`, `firmware/main/system_voice.h`, `firmware/main/system_voice.c`, `firmware/main/CMakeLists.txt`:
    - ずんだもん（VOICEVOX speaker=3）のオフライン内蔵音声 **全 13 種**（12kHz アンチエイリアス IMA-ADPCM、48kHz スピーカーへ厳密 4 倍線形補間＋リアルタイム RMS 口パク）を本体フラッシュへ搭載（既存 `error_voice_adpcm.h` も 12kHz 最適化しパーティション変更・NVS 消去なしで収容）
    - **電源 ON 起床演出 (`system_voice_play_wakeup`)**：すやすや寝顔 `(◡ ◡)` からゆっくり目をぱちぱち開け、`「あーよく寝た！」` → ニコニコ笑顔で `「おはよう！」` と話して目覚めるアニメーション＋音声を実装
    - **電源 OFF 眠そうシャットダウン演出 (`system_voice_play_shutdown`)**：徐々にまぶたが重くなってトローンと目を閉じ、`「ふぁー、ねむくなっちゃった。おやすみー」` とすやすや寝顔＋`Zzz` へ寝落ちしてから画面消灯＆安全電源 OFF する演出を実装
  - `firmware/main/board.h`, `firmware/main/board.c`, `firmware/main/settings.h`, `firmware/main/settings.c`:
    - AXP2101 の電源キー設定（`Reg 0x27 = 0x18`：1.5 秒長押しで `PKEY_LONG_IRQ`、8 秒強制断）と `board_poll_power_key()` / `board_power_off()`（`Reg 0x10 |= 0x01`＋ディープスリープ保護）を実装し、**側面電源ボタン約 1.5 秒長押し** または **設定パネルの赤「電源OFF」ボタン** のどちらからでも眠そうシャットダウンを実行可能に
  - `firmware/main/wifi.c`, `firmware/main/main.c`, `firmware/main/realtime.c`:
    - 画面表示の表記をすべて **`Wi-Fi`**（ハイフン付き・全 11 文字以内で先頭文字欠けゼロ）へ統一
    - **Wi-Fi 全 7 状態**（`Wi-Fi接続中...` / `Wi-Fi接続完了！` / `Wi-Fi切替中...` / `Wi-Fi接続失敗` / `Wi-Fi再接続中` / `Wi-Fi再接続完了` / `Wi-Fi再接続失敗`）および **サーバー全 4 状態**（`サーバー接続中...` / `サーバー接続完了！` / `サーバー切断` / `サーバー再接続完了`）をすべて内蔵音声＆口パク・表情付きで発話するよう実装
  - `firmware/main/display.c`, `firmware/main/audio.c`:
    - 吹き出し描画キャンバスの共有化（+13.4KB）および `audio_spk_clear()` の無音送信省メモリ化（+12.3KB）により **内部 DRAM を約 25.7KB 解放**し、WebSocket タスク生成・TLS 接続の安定性を大幅向上
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・起床→Wi-Fi 接続→サーバー接続完了 (`core_s3_connected: true`) 確認完了
- **ロールバック方法**:
  - v5.10 へ戻す: `git checkout release/v5.10-offline-voices-wakeup-shutdown-and-server-status`
  - v5.9 へ戻す: `git checkout release/v5.9-expressive-ui-countdown-and-singing`

### [Release v5.11] 2026-12-06 16:39 — 聞き取り青字テキストのなめらか更新＆全文スクロール表示・ジングルベル原曲伸ばし＆音程修正
- **Git タグ**: `release/v5.11-smooth-blue-scroll-and-jingle-fix`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`:
    - `display_draw_balloon_text_at()` を追加し、吹き出し内側 280px 枠内へ任意 X オフセットで完全クリップ描画（はみ出しゼロ）
    - **なめらか青字ライブキャプション (`blue_caption_tick`)** を実装：
      - 部分認識の追記や後段の補正が入った際も、一致する前半（共通 UTF-8 プレフィックス）は動かさず、差分だけを 1 文字ずつ滑らかに書き換え・追加表示（急な全画面置換を解消）
      - 聞き取り中の長文は新しい語を右から左へなめらかに流し込み、確定後の考え中フェーズでは先頭から末尾まで一定速度（95px/s）で自動全文スクロールして全文字読めるように改善
  - `firmware/main/system_voices_adpcm.h`, `firmware/main/error_voice_adpcm.h`, `firmware/main/system_voice.c`, `firmware/main/realtime.c`:
    - オフライン内蔵音声全 14 種を 48kHz 厳密 5 倍比の 9.6kHz アンチエイリアス IMA-ADPCM へ最適化し、アプリパーティションの空き容量を約 42KB 回復（パーティション変更・NVS 消去なし）
  - `server/singer.py`:
    - **「ジングルベル（宮沢章二訳 / F major 4/4 / 128.0 拍）」を原曲楽譜の伸ばし・リズム・音程へ厳密修正**（BPM 166）：
      - A メロ各フレーズ末尾（`はしれそりよーーー`・`かぜのようにーーー`・`ゆきのなかをーーー`・`かるくはやくーーー`・`わらいごえをーーー`・`ゆきにまけばーーー`・`はなになるよーーー`）の伸ばし位置を原曲通り 3.25 拍へ修正し、`かるく` の誤音 `D5` → `C5` および `はなになるよ` 末尾の `C5` → `F4` を修正
      - サビの `ジン・グル・ベーール`（`べ` 1.35 拍）、`すずがなるーーー`（3.4 拍）、`ひかりのわがまーーうーー`（各 2 拍）、`もりにはやしにー ひびきながらーーー`（最終音 `ら` F4 で 3.5 拍）を原曲通りの伸ばしへ修正
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド（空き 41.7KB 確保）・CoreS3 (`/dev/ttyACM0`) フラッシュ・ローカルサーバー再起動・CoreS3 接続確認完了
  - 「ジングルベル」全 16×8.0＝128.0 拍厳密検証・実機 VOICEVOX フル合成（46.11 秒・peak 0.486）確認完了
- **ロールバック方法**:
  - v5.11 へ戻す: `git checkout release/v5.11-smooth-blue-scroll-and-jingle-fix`
  - v5.10 へ戻す: `git checkout release/v5.10-offline-voices-wakeup-shutdown-and-server-status`

### [Release v5.12] 2026-12-06 16:59 — 音声認識の高速化＆即時青字表示・クリスマス＆いきものがかり7曲追加・ジングルベル発音/リズム修正・自動ネット検索対応
- **Git タグ**: `release/v5.12-instant-stt-7songs-websearch-jingle-fix`
- **変更ファイル**:
  - `server/stt.py`, `server/main.py`, `firmware/main/main.c`:
    - **Google STT の Keep-Alive 接続化 (`httpx.Client`) & 無音パディング短縮 (120ms→60ms)** により、1回あたり約 400〜600ms 高速化（部分認識 ~630ms / 本認識 ~770〜860ms）
    - 部分認識ループの初期待機 (0.45s) を撤廃し、`repair_transcript()` による画面の事後書き換え送信を停止（LLM 内部補正のみ継続）
    - CoreS3 の青字表示から無理やり感のあるバックスペース消去・1文字タイプライタ遅延を廃止し、認識が届いた瞬間に **0ms 遅延で即時全文表示**＋12文字以上の長文のみ 115px/s でなめらかにスクロール表示するよう刷新
    - 新規追加7曲の曲名・アーティスト名を Google STT N-best 語彙ブーストへ登録
  - `server/singer.py`:
    - **クリスマス/冬＆いきものがかり 7曲を追加・強化**:
      - 「ラスト・クリスマス」（Wham!）、「粉雪」（レミオロメン）、「ハピネス」（AI / コカ・コーラCM）、「すてきなホリデイ」（竹内まりや / KFC CM）、「赤鼻のトナカイ（真っ赤なお鼻のトナカイ）」（発音・リズム調整＆表記ゆれ対応）、「ありがとう」（いきものがかり / 通常お礼と誤発火しないガード付き）、「気まぐれロマンティック」（いきものがかり）
      - 「いきものがかり歌って」での自動選曲および「クリスマスソング歌って」ランダム枠の拡充に対応
    - **「ジングルベル」の発音・リズム完全修正（BPM 152 / 全128.0拍）**:
      - 「ひかりのわがまう」の「う」直前にあった極小休符 `R:0.05` を除去し、「すずのリズムに ひかりのわがまう」を途切れのない1連続フレーズ（16拍）に統合して、`う` の末尾音量を無音 (`RMS 0.001`) → 鮮明発音 (`RMS 0.043`) へ改善
      - Aメロ・サビの単語途中分割休符を全撤廃し、「すずのリズムに」「もりにはやしに」の付点崩れを原曲通りの軽快なリズムへ修正
  - `server/web_search.py`, `server/llm.py`, `server/main.py`:
    - **自動オンデマンド・ネット検索（完全無料・APIキー不要）** を新規実装：
      - 映画の公開情報・最新ニュース・知らない用語や人物などを `web_search.should_search()` で自動判定し（通常の雑談・天気・本体ステータスは遅延ゼロでスキップ）、検索中は CoreS3 に「しらべてるよ...」を表示
      - Bing Web RSS・Google News JP RSS・Yahoo!ニュース JP RSS・Wikipedia JP API を Keep-Alive 並列フェッチ＋5分キャッシュで高速取得し、LLM が検索結果の最新事実を優先して自然な日本語で回答
- **検証結果**:
  - Google STT Keep-Alive 計測（部分認識 629〜653ms / 本認識 771〜861ms、精度 100%、Whisper 未ロード確認）
  - CoreS3 ファームウェア クリーンビルド（空き 42.4KB）・`/dev/ttyACM0` フラッシュ・サーバー再起動・`core_s3_connected: true` 確認
  - 全7曲の選曲・非誤発火ガード・全小節拍数・VOICEVOX実合成テスト、ジングルベル全15区間 RMS/128.0拍検証、実ネット検索＋LLM応答テストすべて通過
- **ロールバック方法**:
  - v5.12 へ戻す: `git checkout release/v5.12-instant-stt-7songs-websearch-jingle-fix`
  - v5.11 へ戻す: `git checkout release/v5.11-smooth-blue-scroll-and-jingle-fix`

### [Release v5.13] 2026-12-06 19:32 — 「ミーボ→二部」誤認識修正・設定画面2タブ角丸カード刷新＆手動再接続・ジングルベル伸ばし調整・サーバー切断時の待機顔即時復帰
- **Git タグ**: `release/v5.13-refined-settings-reconnect-and-disconnect-reset`
- **変更ファイル**:
  - `server/stt_corrections.json`:
    - 「ミーボ」が「二部 / 2部 / にぶ / ニボ / ミーボー / みーぼ」等へ誤認識される問題を修正（「第二部」「二部構成」「二部リーグ」「12部」など通常語は誤置換しない文脈ガード正規表現付き、部分認識の青字表示にも即時反映）
  - `firmware/main/settings.h`, `firmware/main/settings.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - **CoreS3 設定画面をモダンな2タブ角丸カード UI へ全面洗練**（追加 DRAM 消費 0 バイト）：
      - 上部ヘッダーに大型ピルタブ「きほん」「つうしん」（接続状態ドット付き）と押しやすい「とじる」ボタンを配置（未接続時は自動で「つうしん」タブを開く親切設計）
      - **「きほん」タブ**: 音量カード（押しやすい `- / +` ボタン＋太めの角丸スライダー）、自動会話カード＆おやすみカード（カード全体タップ対応＋iOS風角丸ピルトグルスイッチ）
      - **「つうしん」タブ**: Wi-Fi SSID・サーバー接続のライブステータスカード（Wi-Fi行タップでWi-Fi強制再接続も可）＋大型 2×2 カード（**「今すぐ再接続」** / 「自動:LAN・外出:WSS」切替 / 「顔を登録」 / 「電源OFF」）
    - **手動再接続機能 (`realtime_force_reconnect` / `settings_consume_reconnect_request`)**: 設定画面から 1 タップでサーバー再接続（Wi-Fi 未接続時や Wi-Fi 行タップ時は Wi-Fi も再接続）＋音声案内を実行
    - **サーバー切断時の即時タスク中断＆ノーマル顔復帰 (`realtime_abort_playback` + `main.c`)**:
      - 歌唱・発話・聞き取り・考え中などサーバー依存タスク中にサーバーが切断されたら、再生ストリームと吹き出しスクロール・演出・表情・じゃんけんUIを即座に中止・クリアし、通常の待機顔（`ROBOT_STATE_IDLE`）へ安全に復帰するよう修正（オフラインアラームのチャイムは保護）
  - `server/singer.py`:
    - **「ジングルベル」の伸ばし過多を改善**（BPM 164 / 全 128.0 拍維持）：Aメロ各フレーズ末尾（3.25拍→1.80拍）、サビ「すずがなる」（3.40拍→1.90拍）、「ジングルベル」（1.25拍→0.85拍）、「まう」（2.0/1.55→1.35/1.15拍）、「ひびきながら」（3.50拍→2.00拍）を軽快で自然な長さへ引き締め
- **検証結果**:
  - STT 補正 12/12 件（「二部」系すべて「ミーボ」化、「第二部」「二部構成」「12部」等の保護）パス
  - ジングルベル BPM 164・全 128.0 拍厳密一致・VOICEVOX 合成（46.70秒・RMS 0.039・peak 0.438）確認
  - ESP-IDF v5.2.3 クリーンビルド（空き 38.9KB）・CoreS3 (`/dev/ttyACM0`) フラッシュ・サーバー再起動・`core_s3_connected: true` 確認
- **ロールバック方法**:
  - v5.13 へ戻す: `git checkout release/v5.13-refined-settings-reconnect-and-disconnect-reset`
  - v5.12 へ戻す: `git checkout release/v5.12-instant-stt-7songs-websearch-jingle-fix`

### [Release v5.13.1] 2026-12-06 20:19 — ジングルベルの休符（間）とテンポを軽快なバランスへ最適化
- **Git タグ**: `release/v5.13.1-jingle-bells-crisp-pacing`
- **変更ファイル**:
  - `server/singer.py`:
    - 「ジングルベル」を BPM 184（全 128.0 拍の 4/4 リズム厳密維持）へ調整し、各フレーズ末尾の伸ばし（約 0.83〜0.88 秒）と休符の間（約 0.42〜0.47 秒、サビ内 0.13〜0.24 秒）を無伴奏でも間延びしない軽快なテンポバランスへ最適化（総尺 41.41 秒・RMS 0.041・peak 0.429）
- **ロールバック方法**:
  - v5.13.1 へ戻す: `git checkout release/v5.13.1-jingle-bells-crisp-pacing`
  - v5.13 へ戻す: `git checkout release/v5.13-refined-settings-reconnect-and-disconnect-reset`

### [Release v5.13.2] 2026-12-06 20:21 — サーバー切断時（および全画面再描画直後）の吹き出し枠欠落を修正
- **Git タグ**: `release/v5.13.2-disconnect-balloon-fix`
- **変更ファイル**:
  - `firmware/main/display.c`:
    - `display_draw_face_full()` で画面全体を黒クリアした際に `g_balloon_active = false`・`g_last_balloon_text[0] = '\0'`・`g_janken_ui_visible = false` を確実にリセットするよう修正し、歌唱中断後の「サーバー切断」や設定画面クローズ直後の通知でも角丸吹き出し＆しっぽが常に正しく描画されるように改善
- **ロールバック方法**:
  - v5.13.2 へ戻す: `git checkout release/v5.13.2-disconnect-balloon-fix`
  - v5.13.1 へ戻す: `git checkout release/v5.13.1-jingle-bells-crisp-pacing`

### [Release v5.14] 2026-12-06 20:30 — 歌唱中の音符アニメ＆ピンク歌詞表示・いきものがかり2曲の原曲進行修正・ネット検索アナウンス＆地球儀/虫眼鏡アニメーション追加
- **Git タグ**: `release/v5.14-singing-notes-websearch-anim-and-ikimono-fix`
- **変更ファイル**:
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`:
    - **歌唱中の音符アニメーション (`display_draw_singing_notes`) & ピンク歌詞色 (`COLOR_SING_PINK = 0xC8AD`)**:
      - 「♪」付き歌唱中、白吹き出し内の歌詞を黒ではなく視認性の高い鮮やかなベリーピンクで表示
      - 左右サイドマージン（`x=4..51`, `x=268..315`, `y=66..137`）にカラフルな 8 分音符（♪）・連桁音符（♫）・ミニ星がふわふわ舞い上がるアニメーションを追加（クリスマス雪・誕生日紙吹雪などのシーン中は 1 パス合成、追加 DRAM 0 バイト）
    - **インターネット検索中アニメーション (`display_draw_web_search` / `ROBOT_STATE_WEB_SEARCH`)**:
      - ネット検索実行中、左サイドに**回転する地球儀（🌐）＋電波パルス**、右サイドに**ウェブ行の上を周回スキャンする虫眼鏡（🔍）**、中央に**左右へキョロキョロ読む青い瞳＋連動ほっぺた＋口パク**を表示（追加 DRAM 0 バイト）
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`, `server/main.py`:
    - ネット検索が必要な質問を検知したら、裏で検索を並列開始しつつ **「インターネットで調べてみるね！」** と音声アナウンス（キャッシュ高速再生）＋ `type: "web_search"` イベントを送信して専用アニメーションを表示するよう実装（検索完了後に本回答を途切れず再生）
  - `server/singer.py`:
    - いきものがかり「ありがとう」（原曲キー C major: `C-E7-Am7-Gm7-C7-F-C/E-Dm7-G7-C` 進行・E7 の導音 `G#4` 再現）および「気まぐれロマンティック」（原曲王道進行 `FM7-G/F-Em7-Am7-Dm7-G-C` 準拠）のサビメロディを原曲和声・リズムへ全面修正
- **検証結果**:
  - いきものがかり2曲の拍数厳密一致・VOICEVOX実合成確認（「ありがとう」19.48秒 /「気まぐれロマンティック」12.30秒）
  - ESP-IDF v5.2.3 クリーンビルド（空き 34.0KB）・CoreS3 (`/dev/ttyACM0`) フラッシュ・サーバー再起動・`core_s3_connected: true` 確認
- **ロールバック方法**:
  - v5.14 へ戻す: `git checkout release/v5.14-singing-notes-websearch-anim-and-ikimono-fix`
  - v5.13.2 へ戻す: `git checkout release/v5.13.2-disconnect-balloon-fix`

### [Release v5.15] 2026-12-06 20:44 — ニュース詳細キャスター原稿モード・いきものがかり2曲の実音源採譜修正・ジングルベル冒頭の固まり解消
- **Git タグ**: `release/v5.15-news-anchor-mode-accurate-ikimono-and-smooth-start`
- **変更ファイル**:
  - `server/web_search.py`, `server/llm.py`, `server/main.py`:
    - **ニュース詳細・キャスター原稿モード (`mode="news_detail"`)** を追加：
      - 「ニュースを詳細に」「詳しく教えて」「まとめて読んで」、およびニュース直後の「もっと詳しく」追質問を自動判定し、上位トピックの深掘りスニペットまで並列取得
      - 「インターネットで詳しく調べてみるね！」＋専用アニメーション表示後、アナウンサー原稿のように「ミーボニュースの時間だよ！」から分かりやすく順序立てて 3〜5 文（最大約 240 文字）で要約しつつ、棒読みにせずミーボらしい可愛さを残して読み上げ
  - `server/singer.py`:
    - **いきものがかり2曲（「ありがとう」「気まぐれロマンティック」）を実音源ボーカル YIN 解析＋オルゴール／カバー二重照合で実測採譜へ全面修正**：
      - 「気まぐれロマンティック」（原曲 D major / BPM 164）: 「ダーリンダーリン（`A4→D5→C#5→D5→A4`）」から「心の扉を壊してよ」「大切なことは目を見て言って」「あなたとならばこの街を抜け出せる」「今すぐ連れ出して（`Gm` の `Bb4`）」まで実測一致
      - 「ありがとう」（原曲 C major / BPM 102）: 「つながれた右手は 誰よりも優しく ほらこの声を受け止めてる 眩しい朝に苦笑いしてさ あなたが窓を開ける」を実測採譜で再現
  - `server/main.py`, `firmware/main/realtime.c`:
    - **ジングルベル冒頭「はしれそりよ」の固まり解消**: `send_pcm_stream()` の初期バーストを `72KB / 4ms`（250フレーム/秒の過負荷）から `16KB / 6ms → 14ms` へ最適化し、CoreS3 の LAN プリバッファも `8KB → 4KB`（85ms）へ短縮して曲頭から滑らかに再生・スクロール開始するよう改善
- **検証結果**:
  - ニュース詳細モード判定 6/6 件＆実検索＋キャスター原稿生成（「ミーボニュースの時間だよ！」〜141文字）テスト通過
  - いきものがかり2曲＆ジングルベルの拍数厳密一致・VOICEVOX 合成テスト通過
  - ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・サーバー再起動・`core_s3_connected: true` 確認
- **ロールバック方法**:
  - v5.15 へ戻す: `git checkout release/v5.15-news-anchor-mode-accurate-ikimono-and-smooth-start`
  - v5.14 へ戻す: `git checkout release/v5.14-singing-notes-websearch-anim-and-ikimono-fix`

### [Release v5.16] 2026-12-06 — あっち向いてホイ完全対応（顔向きアニメーション＋方向タッチUI＋音声プレイ改善）
- **Git タグ**: `release/v5.16-acchi-muite-hoi-ui-and-anim`
- **背景・ユーザー要望**:
  - 「あっちむいてほいができるようにして」
- **主な変更内容**:
  - `server/games.py`, `server/main.py`:
    - **あっち向いてホイ完全フロー＆バグ修正**:
      - じゃんけん勝敗決定後に `active_game="acchi"` 中に「あっち向いてホイ、上！」と発話すると、新規ゲーム開始判定に吸われてじゃんけんへリセットされてしまっていた致命的バグを修正（`active_game == "acchi"` の方向判定を最優先処理）。
      - `is_janken_ui_active()` を `("janken", "acchi")` 両対応へ拡張し、`get_ui_mode()` (`"janken"` / `"acchi"`) および `acchi_role` (`"face"` / `"point"`)・勝敗スコア（`acchi_user_wins` / `acchi_meebo_wins`）を追加。
      - `handle_janken_choice()` を `up / down / left / right / quit` に対応させ、画面下タッチボタンでも音声（「上・下・左・右」）でもシームレスに遊べるように改善。
      - `parse_direction()` で「何を出した？」「やめて下さい」「上手」の誤反応を除外し、無関係な質問（天気・時間・歌・ニュース等）で自動終了して通常会話へ戻れるよう対応。
  - `server/stt.py`, `server/stt_corrections.json`:
    - `_DOMAIN_BOOST_WORDS` に `"あっち向いてホイ"` を追加し、「あっち向いてぽい / はい / 恋 / ほい」等の誤認識補正を追加。
  - `firmware/main/realtime.c`, `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`:
    - **あっち向いてホイ専用タッチUI (`y=176..234`)**: じゃんけん決着後に画面下のタッチボタンが `↑上 / ↓下 / ←左 / →右 / やめる` の 5 ボタンへ自動切替。
    - **ミーボの顔向き＆方向カードアニメーション (追加 DRAM 0B)**:
      - ミーボが防御（ユーザー攻撃）時は、目（視線瞳＋立体遠近感）・ほっぺ・口全体が `220ms` のキレのあるイージングで上下左右にクイッと顔を向け、当てられた時は驚き顔（`o` 口＋お祝い演出）、回避時は得意げ笑顔を表示。
      - ミーボが攻撃時は視線を指差し方向へ向けて、右側カード（`x=262..315`）に勝敗別カラーの太矢印＋「上/下/左/右」を大きく表示。
      - 切断・おやすみ・設定パネル開閉時のクリーンリセットを完備。
- **検証結果**:
  - サーバー単体テスト（STT 補正、`parse_direction` 境界値、じゃんけん→あっち向いてホイ音声/タッチ両対応、勝敗集計、自動終了）全件パス。
  - ESP-IDF v5.2.3 クリーンビルド（`meebot-fw.bin` `0x16f8a0` bytes / `0x7760` = 30.6KB free、警告・エラー 0 件）、CoreS3 (`/dev/ttyACM0`) フラッシュ、ローカルサーバー再起動、`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v5.16 へ戻す: `git checkout release/v5.16-acchi-muite-hoi-ui-and-anim`
  - v5.15 へ戻す: `git checkout release/v5.15-news-anchor-mode-accurate-ikimono-and-smooth-start`

### [Release v5.17] 2026-12-06 — ネット検索時の可愛いミーボ顔統一・読み上げ前のノーマル顔挟み込み廃止・検索中文字欠け解消
- **Git タグ**: `release/v5.17-cute-websearch-face-no-normal-flash-and-text-fix`
- **背景・ユーザー要望**:
  - 「インターネットで調べてる顔がミーボとかけ離れているのが怖いです。」
  - 「あと読み上げるときにノーマル顔になってから読み上げるというなぞの仕様もやめてください。」
  - 「あとインターネット検索中も文字が欠けています」
- **主な変更内容**:
  - `firmware/main/display.c`, `firmware/main/display.h`:
    - **ネット検索顔＆あっち向いてホイ顔を 100% 可愛いミーボ本来の白い目へ統一**:
      - `draw_web_search_eye_box()` および `draw_acchi_eye_box()` から不自然な黒目・青い瞳・黒抜き O 口を完全廃止。
      - ミーボ本来の純白な楕円目（`rx=21, ry=20`・自然なまばたき＆やさしい左右視線移動）＋本来のピンクほっぺた（`CHEEK_R=14`）＋控えめな笑顔ラインを維持し、左右マージンの回転地球儀🌐＆虫眼鏡🔍でネット検索中であることを可愛く表現。
    - **読み上げ直前のノーマル顔挟み込みを完全廃止**:
      - `display_clear_thinking_ex()`, `display_clear_listening_ex()`, `display_clear_web_search_ex()`, `display_clear_mood_ex()` を追加し、次の状態が別表情・発話表情へ直接移行するときはノーマル顔（`display_draw_eyes(100)` / `display_draw_mouth(false)`）を描き戻さないよう修正。
      - 考え中・聞き取り中・ネット検索・あっち向いてホイ描画時に `s_mood_active = false` をリセットし、発話開始フレームで `display_draw_mood` が間引かれず即時描画されるよう改善。
  - `firmware/main/main.c`, `firmware/main/realtime.c`, `server/main.py`:
    - 発話開始（`ROBOT_STATE_THINKING_VOICEVOX` 1フレーム目）の無条件 `robot_update_eyes(lcd_spi, 100)` を廃止し、最初からターゲット表情（笑顔・あっち向いてホイ等）でそのまま読み上げ開始するよう修正。
    - **ネット検索中の文字欠け解消**: 吹き出し幅 `280px`（`24px/文字` → 最大 11 文字）を超えて `"ネッ"` が左端で欠けていた `"ネットでしらべてるよ..."`（13 文字 = `312px`）を `"ネットで検索中..."`（9 文字 = `216px`）・`"ニュース調査中..."`（9 文字 = `216px`）へ変更し、万一 12 文字以上の文言が来ても自動で滑らかスクロール表示する保護を追加。
- **検証結果**:
  - `server/main.py` 構文チェック OK、ESP-IDF v5.2.3 クリーンビルド（`meebot-fw.bin` `0x16fb30` bytes / `0x74d0` = 29.9KB free、警告・エラー 0 件）、CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー再起動、`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v5.17 へ戻す: `git checkout release/v5.17-cute-websearch-face-no-normal-flash-and-text-fix`
  - v5.16 へ戻す: `git checkout release/v5.16-acchi-muite-hoi-ui-and-anim`

### [Release v6.0] 2026-12-06 — リアルタイム視覚獲得・カメラ実認識じゃんけん＆独立あっち向いてホイ・高速顔認識
- **Git タグ**: `release/v6.0-realtime-vision-camera-games-and-vlm`
- **背景・ユーザー要望**:
  - 「じゃんけんとあっち向いてホイは独立したゲームとしてください。」
  - 「あっち向いてホイとじゃんけんは今はボタンですが、リアルタイムに優れた画像処理でカメラを実際に使って見て向きや手を認識して判別するようにしてください。」
  - 「顔認識についてもリアルタイムに優れたものにしてください。これによりカメラでミーボが視覚情報を見るということもできるようにして視覚も獲得するようにしましょう」
- **主な変更内容**:
  - `server/vision_engine.py`（新規）, `server/config.py`:
    - **MediaPipe 21点 3D HandLandmarker (~18ms/frame)** によるリアルタイムじゃんけん手認識（グー/チョキ/パー：回転・距離不変の指伸展＆関節角判定＋3フレーム安定化）と、対面座標補正済みのリアルタイム指差し方向認識（上/下/左/右）。
    - **MediaPipe 478点 3D FaceLandmarker + 変換行列 (~2.4ms/frame)** によるリアルタイム 3D 顔向き認識（Yaw/Pitch 自動正面キャリブレーション＋上/下/左/右判定）。
    - **マルチモーダル視覚認識 VLM (`qwen2.5vl:3b` 100% GPU・ウォーム時 0.27〜0.46 秒応答)**: 「これ何？」「今何が見える？」「見て見て！」「どんな服着てる？」等の視覚質問を自動判定し、CoreS3 から即時撮影した最新映像を解析してミーボらしい可愛い日本語で回答（起動時バックグラウンド事前ウォームアップ付き）。
  - `server/face_rec.py`:
    - **リアルタイム顔認識の大幅高速・高精度化**: 複数テンプレートの L2 正規化行列＋セントロイド融合（NumPy 内積）、EMA スコア平滑化＋ヒステリシス（角度ブレでのチラつき防止）、暗所限定 CLAHE（通常照度で約2倍高速化）、複数ユーザー個別在席管理＆名前呼び挨拶、ライブ FPS・手骨格・指差し矢印・顔向きベクトル HUD オーバーレイを追加（`FaceRec + MediaPipe` 合計平均 `18.9ms/frame`）。
  - `server/games.py`, `server/main.py`:
    - **じゃんけん と あっち向いてホイ を完全独立ゲーム化**:
      - 「じゃんけんしよう」→ 純粋なじゃんけん（カメラで手を認識し、結果と次のじゃんけんへ継続）。
      - 「あっち向いてホイしよう」→ じゃんけんを挟まず即あっち向いてホイ開始！ユーザー攻撃（カメラに指差し→ミーボが顔を向ける）とミーボ攻撃（ミーボが指差し→カメラの前で顔を動かして避ける）を毎ラウンド交互に対戦（音声フォールバックも併用可能）。
    - ゲーム中は自動で CoreS3 カメラを高速モードへ切り替え、確定フレーム到着時に即判定＆発話。
    - `PKT_CAMERA_SNAP (0x05)` / `{"type": "camera_snap"}` による即時高画質スナップ撮影＆視覚 Q&A パイプラインを統合。
  - `firmware/main/camera.h/.c`, `firmware/main/realtime.c`, `firmware/main/display.c`, `firmware/main/main.c`:
    - `camera_capture_jpeg_ex(..., drop_stale)` を追加し、通常 LAN 顔認識を `1500ms → 350ms (~3 FPS)` へ高速化、ゲーム中は `110ms (~9 FPS)` 高速ストリームへ自動切替、さらに視覚質問時は発話・思考中でも最優先で即時スナップ送信。
    - 画面下 UI をボタン羅列から **カメラライブガイドバー**（`カメラでみてます` ＋ `てをみせてね！` / `ゆびでさしてね` / `かおをむけてね` ＋ 1タップ `やめる`）へ刷新（追加 DRAM 0B）。
- **検証結果**:
  - `vision_engine.py` / `face_rec.py` / `games.py` / `main.py` 総合単体テスト全件パス（じゃんけん手 3 種・指差し 4 方向・3D 顔向き 4 方向・視覚質問判定・実 CoreS3 画像での `18.9ms/frame` 計測・実 VLM 応答・独立ゲーム状態遷移）。
  - ESP-IDF v5.2.3 クリーンビルド（`meebot-fw.bin` `0x1700c0` bytes / `0x6f40` = 28.5KB free、警告・エラー 0 件）、CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー再起動、`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.0 へ戻す: `git checkout release/v6.0-realtime-vision-camera-games-and-vlm`
  - v5.17 へ戻す: `git checkout release/v5.17-cute-websearch-face-no-normal-flash-and-text-fix`

### [Release v6.1] 2026-12-06 — Stack-chan 公式 Feetech SCS0009 サーボモータ連動（あっち向いてホイ実物理動作）
- **Git タグ**: `release/v6.1-scs0009-servo-acchi-head-turn`
- **背景・ユーザー要望**:
  - 「ミーボは実際にサーボモータで、あっち向いてホイのときにその向きを向くようにしましょう」（M5Stack 公式 Stack-chan 搭載 Feetech SCS0009 ×2 / Port A GPIO 1・2 接続）
- **主な変更内容**:
  - `firmware/main/servo.h`, `firmware/main/servo.c`（新規）, `firmware/main/CMakeLists.txt`:
    - **Feetech SCS0009 シリアルバスサーボドライバ (1Mbps 半二重 UART1 / Big-Endian プロトコル)** を実装。
    - 起動時に **Port A (`TX=G2, RX=G1`) → Port A 逆配線 (`TX=G1, RX=G2`) → 公式 Stack-chan 内部 M-Bus (`TX=G6, RX=G7`)** を自動 PING 検出し、ID=1 (Pan/左右) と ID=2 (Tilt/上下) を安全に正面センター (`512`) へ復帰（未接続時でもエラーなく Port A 標準設定で待機）。
    - 筐体・ケーブル保護のための厳格な可動リミット (`Pan: 260..764`, `Tilt: 370..654`) と反転設定マクロ (`SERVO_PAN_INVERT` / `SERVO_TILT_INVERT`) を装備。
  - `firmware/main/main.c`:
    - **あっち向いてホイ完全連動**: 画面上の顔向きアニメーション＆発話と同時に `servo_look_dir()` で物理的に上下左右へ顔をクイッと動かし（防御時：左右約±44°・上下約±28° / 攻撃時：指差し方向へさりげなく頭を向ける）、演出終了後（3.2秒後）やゲーム終了・切断時に自動で正面 (`512, 512`) へ滑らかに戻して次ラウンドのカメラ認識位置を整列。
    - **おやすみモード連動**: 睡眠時は軽くうつむいてトルクを脱力（静音・低発熱）、起床時は正面へ自動復帰。
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド（警告・エラー 0 件）、CoreS3 (`/dev/ttyACM0`) フラッシュ、起動時サーボ検出ログ＆ローカルサーバー接続 (`core_s3_connected: true`) 確認。
- **ロールバック方法**:
  - v6.1 へ戻す: `git checkout release/v6.1-scs0009-servo-acchi-head-turn`
  - v6.0 へ戻す: `git checkout release/v6.0-realtime-vision-camera-games-and-vlm`

### [Release v6.2] 2026-12-06 — カメラ使用中限定ステータスアイコン（上部バープライバシー＆稼働表示）
- **Git タグ**: `release/v6.2-camera-active-status-icon`
- **背景・ユーザー要望**:
  - 「カメラを使ってるときだけカメラアイコンステータスを表示するようにしてください。」
- **主な変更内容**:
  - `firmware/main/realtime.h`, `firmware/main/realtime.c`:
    - `realtime_get_camera_status()` を実装し、実際に `camera_capture_jpeg` / `camera_capture_jpeg_ex` でカメラ撮影・送信を行っている間だけ稼働ステータスを返すようハードウェア連動（`0=未使用・非表示`, `1=通常顔認識中[緑LED]`, `2=高速ゲーム認識/視覚スナップ/顔登録中[赤LIVE LED]`）。
    - おやすみモード・発話中・録音中・思考中・設定パネル開時・未接続時・クラウドWSS時は自動消灯して非表示。
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`:
    - 画面上部ステータスバーのサーバーアイコン左隣（`x=196..219, y=0..21`、`24×22` キャンバス・追加 DRAM 0B）に `display_draw_camera_icon()` を追加（タイマーバッジ幅も `80px` へ整え、タイマー・時計・シーン背景すべてと完全非干渉）。
- **検証結果**:
  - ESP-IDF v5.2.3 クリーンビルド（警告・エラー 0 件）、CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー接続 (`core_s3_connected: true`) 確認。
- **ロールバック方法**:
  - v6.2 へ戻す: `git checkout release/v6.2-camera-active-status-icon`
  - v6.1 へ戻す: `git checkout release/v6.1-scs0009-servo-acchi-head-turn`

### [Release v6.3] 2026-12-06 — CoreS3 ライブカメラプレビュー追加・指差し認識高感度化・右ほっぺ残像修正
- **Git タグ**: `release/v6.3-live-camera-preview-pointing-boost-and-cheek-fix`
- **背景・ユーザー要望**:
  - 「カメラで指出してるのに反応しませんでした、プレビューを追加してください。」
  - 「あとあっちむいてほいのときに私から見て右のほっぺたにピンクの残像が残ってるのを修正して」
- **主な変更内容**:
  - `firmware/main/camera.h`, `firmware/main/camera.c`, `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/main.c`:
    - **CoreS3 本体画面ライブカメラプレビュー (`64×48` 鏡映しカラー映像・追加内部DRAM 0B)**:
      - `camera_capture_jpeg_ex()` 内で取得済みの QVGA `RGB565` フレームをそのまま PSRAM バッファへ 0.4ms でミラー縮小し、じゃんけん／あっち向いてホイのカメラプレイ中（画面下バー左枠 `x=11..74, y=181..228`）にリアルタイムで映し出すライブファインダーを実装。自分の手や指・顔がカメラにどう映っているか本体画面だけで即確認可能。
    - **右ほっぺたピンク残像の完全修正**:
      - `ANIM_CHEEK_W` を `40 → 44` (`x=218..261`, `CHEEK_R=15` が左右±7px移動しても一切クリップされない幅) へ拡張し、`display_draw_mood()`・`display_clear_thinking_ex()`・`display_clear_listening_ex()` で必ず左右ほっぺ領域を完全黒クリアしてから再描画するよう修正。
  - `server/vision_engine.py`, `server/main.py`:
    - **指差し・手認識の大幅高感度化**: MediaPipe 検出閾値を `0.45 → 0.22`（QVGA 最適化）へ引き下げ、遠近短縮した人差し指差し・斜め寄り方向（比率 `1.15`）・親指差し・手全体ジェスチャーにも対応し、確定フレーム数も `3 → 2フレーム (~0.25秒)` へ高速化＋暗所ゲイン補正＆検出ログ強化。
    - **VLM (`qwen2.5vl:3b`) 安定化**: `num_ctx=1024` ＆ タイムアウト `55s` により初回モデル切替時のタイムアウトを解消（ウォーム時 `~0.37秒` 応答）。
    - **Web ダッシュボードのカメラプレビュー高速化**: `/api/camera/latest.jpg` の自動更新間隔を `1200ms → 250ms`（4 FPS ライブ表示）へ高速化。
- **検証結果**:
  - 指差し高感度テスト（斜め上・短縮左右下・親指差し）5/5 件パス、ESP-IDF v5.2.3 クリーンビルド・CoreS3 (`/dev/ttyACM0`) フラッシュ・サーバー再起動・`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.3 へ戻す: `git checkout release/v6.3-live-camera-preview-pointing-boost-and-cheek-fix`
  - v6.2 へ戻す: `git checkout release/v6.2-camera-active-status-icon`

### [Release v6.4] 2026-12-06 22:18 — K151 サーボ電源(M5IOE1 VM_EN)実機駆動・あっち向いてホイ手カード非表示・視覚質問キープアライブ・カメラアイコン厳密化
- **Git タグ**: `release/v6.4-k151-servo-power-acchi-hand-vision-keepalive-and-cam-icon`
- **変更内容**:
  - `firmware/main/board.h`, `firmware/main/board.c`, `firmware/main/servo.h`, `firmware/main/servo.c`:
    - **M5Stack Stack-chan (K151) サーボ電源＆実機駆動の完全修正**:
      - CoreS3 `AW9523 (0x58)` の `BUS_OUT_EN (P0_1)` と `BOOST_EN (P1_7)` を起動時に有効化（`board_set_brightness()` でも `BUS_OUT_EN` を維持し、電源OFF時のみ切断）。
      - 内部 I2C バス (`I2C_NUM_0`) を `PY32L020 (M5IOE1)` 公式仕様の `100 kHz` に調整し、起動待ちリトライ（最大 1200ms）で `0x6F` (`UID=0x5CCC`) を検出してサーボ電源 `VM_EN (Pin 0)` を ON にするよう実装。
      - `servo.c` で K151 内部 UART (`TX=GPIO6 / RX=GPIO7`, 1Mbps) を最優先に Port A/C まで自動検出し、現在位置読み取り＆K151 公式ゼロ点 `(Pan=460, Tilt=620)` 基準で `SCS0009 (ID1/ID2)` を安全駆動。
  - `firmware/main/main.c`, `server/main.py`:
    - **あっち向いてホイでミーボの手・矢印カードが見え続ける問題を修正**:
      - 発話終了後の `janken_ui` 再送で前ラウンドの `meebo_hand` / `result` を空文字クリアし、次ラウンド待機中に前ラウンドの矢印カードが残らないよう修正。
      - CoreS3 側でも、あっち向いてホイ待機中やミーボが顔を向けるターン (`acchi_role="face"`) は右側カードを描画せず即消去し、`g_acchi_look_until_ms` 終了時にも `display_clear_janken_meebo_hand()` を実行。
    - **視覚質問（「今何が見えますか？」等）でノーマル顔へ戻ってから急に返答が返る問題を根絶**:
      - `is_vision_question()` を `mood_scene.analyze_user_turn()` (`gemma3:12b`) より前に実行し、VRAM 追い出しによる 34秒コールドロード遅延を回避。
      - さらに VLM 推論中は 4秒間隔で `{"type":"status","state":"thinking","text":"カメラで見てるよ..."}` のキープアライブを送信し、CoreS3 の思考タイムアウト延長（`15s → 35s`＋キープアライブ更新）および「カメラで見てるよ...」表示の確実化で、回答が返るまでノーマル顔へ戻らず途切れなく応答。
  - `firmware/main/realtime.c`:
    - **カメラステータスアイコンを物理撮影状態と 100% 同期**:
      - すべての `camera_capture_jpeg*()` 実行を `s_cam_capturing_now` で厳密計測し、発話中や待機中・ゲーム結果読み上げ中に赤 LIVE アイコンが 1.6秒残り続ける誤点灯を解消。
      - 即時スナップ／顔登録は撮影中＋500ms シャッター表示、ゲーム高速ビジョンは実際に連続撮影中のみ赤 LIVE 点灯、通常顔認識は LAN 連続撮影中のみ緑点灯・電池/外出間欠撮影時は撮影瞬間のみ点灯と厳密化。
- **検証結果**:
  - CoreS3 実機起動ログにて `INA226 (0x41) bus voltage: 4123 mV`、`M5IOE1 (PY32) detected at 0x6F (UID=0x5CCC, try=2) -> servo VM_EN ON`、`SCS0009 detected on TX=GPIO6 RX=GPIO7 (Pan ID1=OK pos=465, Tilt ID2=OK pos=642)`、`Servo -> CENTER (460, 620)` を実機確認。
  - ESP-IDF v5.2.3 クリーンビルド (`0x174290` / 空き `11.6 KB`)、CoreS3 (`/dev/ttyACM0`) フラッシュ、Python 構文検証、ローカルサーバー v6.4 再起動＆`core_s3_connected: true` を確認。
- **ロールバック方法**:
  - v6.4 へ戻す: `git checkout release/v6.4-k151-servo-power-acchi-hand-vision-keepalive-and-cam-icon`
  - v6.3 へ戻す: `git checkout release/v6.3-live-camera-preview-pointing-boost-and-cheek-fix`

### [Release v6.5] 2026-12-06 22:28 — 音声サーボ指示・自然な人顔追尾・対話型ライブ顔登録モード（品質チェック＆撮り直し対応）
- **Git タグ**: `release/v6.5-voice-servo-motions-face-tracking-and-face-reg-mode`
- **変更内容**:
  - `firmware/main/servo.h`, `firmware/main/servo.c`:
    - **K151 物理チルト極性・可動域の厳密化**: K151 公式仕様 (`angleLimit 30..870`) に合わせてチルト中心を `660`（下限 `620` 顎ストッパ保護・上限 `875`）へ最適化し、上向き＝値増加／下向き＝値減少へ完全整合。
    - **非ブロッキング・サーボモーションエンジン (`servo_run_action` / `servo_tick`)**: 描画や音声再生を一切止めずに `上 / 下 / 左 / 右 / 正面 / あたり見渡し (5ステップ滑らかスキャン) / うなずき / 首振り` を実行。
    - **スムーズ人顔追尾 (`servo_track_delta`)**: デッドゾーン＆ステップ制限付きで人の顔へ自然に首を向ける追尾機能を追加（ゲーム・顔登録・おやすみ・手動指示中は自動一時停止）。
  - `firmware/main/display.h`, `firmware/main/display.c`, `firmware/main/realtime.h`, `firmware/main/realtime.c`, `firmware/main/main.c`:
    - **対話型「顔登録モード」UI (追加内部DRAM 0B)**: 既存 64×48 PSRAM プレビューを 2倍拡大 (`128×96`) して画面中央にライブ鏡映し表示。認識品質 OK 時は枠が鮮やか緑、調整中は黄色でガイドメッセージを表示し、画面下の大きな `[とうろく]` / `[やめる]` ボタンでワンタップ操作可能。
    - WebSocket 新規コマンド `servo_cmd` / `face_reg_ui` / `face_reg_action` を追加。
  - `server/face_rec.py`, `server/main.py`:
    - **音声による動き指示 (`_parse_servo_command`)**: 「上に動いて」「下を向いて」「左見て」「右向いて」「正面を向いて」「あたり見渡して」「うなずいて」「首を振って」に即時サーボ動作＋可愛い音声で応答。
    - **自然な人顔追尾**: 通常待機時に検出した顔の中心オフセットから 0.45秒間隔でスムーズ追従し、8.5秒不在で正面へ自動復帰。
    - **品質チェック＆自動撮り直し付き顔登録 (`_parse_face_reg_trigger` / `_evaluate_face_quality`)**: 「顔を登録したい」「〇〇の顔を覚えて」で顔登録モードへ移行し、登録ボタン押下時に顔検出信頼度・サイズ・フレーム見切れ・明るさ・ブレ（Laplacian）を厳密検査。合格なら登録完了、不十分なら原因を声と画面で案内してそのままプレビュー撮り直し可能。
- **検証結果**:
  - 音声サーボ指示・顔登録トリガーパーサー単体テスト全 13 件パス、ESP-IDF v5.2.3 クリーンビルド (`0x1751f0` / 空き `7.7 KB`)、CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー v6.5 再起動＆`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.5 へ戻す: `git checkout release/v6.5-voice-servo-motions-face-tracking-and-face-reg-mode`
  - v6.4 へ戻す: `git checkout release/v6.4-k151-servo-power-acchi-hand-vision-keepalive-and-cam-icon`

### [Release v6.5.1] 2026-12-06 22:38 — SCS0009 半二重バス ACK 衝突の修正・実機チルト駆動検証
- **Git タグ**: `release/v6.5.1-scs0009-halfduplex-ack-collision-fix`
- **変更内容**:
  - `firmware/main/servo.c`:
    - 半二重シリアルバス上で `scs_set_torque()` 直後に待機なしで `scs_write_pos()` を連続送信していたため、サーボからの 6バイト ACK 応答と位置指令パケットが衝突してコマンドが破棄されていたバグを修正。
    - `scs_wait_ack()` で各 WRITE コマンドの ACK 受信完了を確実に排出してから次パケットを送信するよう変更し、毎回の冗長な `scs_set_torque` 連打を廃止（起動時・起床時のみトルク ON）。
    - 起動時に軽いチルト動作確認＆実測位置ログ (`Servo wake verify`) を追加。
- **検証結果**:
  - CoreS3 実機ログにて `SCS0009 detected on TX=GPIO6 RX=GPIO7 (Pan ID1=OK pos=464 [20..1003], Tilt ID2=OK pos=659 [20..1003])` → `Servo wake verify -> tilt_up=709, center pan=464 tilt=659`（実機物理移動を数値確認）および `core_s3_connected: true` を確認。
- **ロールバック方法**:
  - v6.5.1 へ戻す: `git checkout release/v6.5.1-scs0009-halfduplex-ack-collision-fix`
  - v6.5 へ戻す: `git checkout release/v6.5-voice-servo-motions-face-tracking-and-face-reg-mode`

### [Release v6.5.2] 2026-12-06 22:49 — FreeRTOS 100Hz 環境での ACK 待ち 0tick 切捨て修正（チルト実機移動を完全検証）
- **Git タグ**: `release/v6.5.2-scs0009-us-ack-delay-verified`
- **変更内容**:
  - `firmware/main/servo.c`:
    - `CONFIG_FREERTOS_HZ=100` (1 tick = 10ms) 環境で `pdMS_TO_TICKS(4)` が `0` に切り捨てられ、Pan (ID=1) 送信直後の ACK 応答と Tilt (ID=2) 位置指令が衝突し続けていたバグを根治。
    - `scs_wait_ack()` を `esp_rom_delay_us(1200)` + `uart_flush_input()` によるマイクロ秒精度の確実な半二重バス空け待ちへ変更し、`uart_wait_tx_done()` / `probe_pin_pair()` のタイムアウトも 100Hz 環境で切り捨てられない値 (`20ms` / `10ms`) へ修正。
  - `firmware/main/realtime.c`, `server/main.py`:
    - `servo_cmd` 受信ログおよび管理用 `POST /api/servo` API を追加。
- **検証結果**:
  - 実機へ `POST /api/servo {"action":"up"}` を送信し、CoreS3 ログ上で `t_goal=795`・`pos(464,784)`（`659 → 784`、+125 ステップ / 約40度の上向き物理移動）および `CENTER (460, 660)` 復帰を確認済み。
- **ロールバック方法**:
  - v6.5.2 へ戻す: `git checkout release/v6.5.2-scs0009-us-ack-delay-verified`
  - v6.5.1 へ戻す: `git checkout release/v6.5.1-scs0009-halfduplex-ack-collision-fix`

### [Release v6.5.3] 2026-12-06 22:59 — サーボ自動正面復帰・姿勢固定（「ずっと上を向いて」等）・「元に戻って／解除」対応
- **Git タグ**: `release/v6.5.3-servo-auto-return-and-pose-lock`
- **変更内容**:
  - `server/main.py`:
    - **自動デフォルト位置復帰 (`schedule_servo_auto_return`)**: 「上を向いて」「左見て」など通常の単発向き指示のあと、約 5.5秒キープしてから自動で通常の正面位置 (`CENTER`) へ滑らかに戻るよう実装。
    - **継続姿勢固定モード (`_servo_pose_locked`)**: 「上を見続けて」「ずっと上を向いて」「上を向いたままにして」「そのままにして」等の継続指示時は、自動復帰および人顔追尾を一時停止してその姿勢を維持。
    - **自然な復帰・解除コマンド**: 「元に戻って」「戻って」「通常の位置に戻して」「解除して」「解除」等（固定中は「もういいよ」「やめて」にも対応）で固定を解除し正面へ復帰。
- **検証結果**:
  - 通常単発／継続固定／解除復帰・誤爆防止パーサー単体テスト全件パス、ローカルサーバー v6.5.3 再起動＆`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.5.3 へ戻す: `git checkout release/v6.5.3-servo-auto-return-and-pose-lock`
  - v6.5.2 へ戻す: `git checkout release/v6.5.2-scs0009-us-ack-delay-verified`

### [Release v6.5.4] 2026-12-06 23:01 — 「あたりを見渡す」の超滑らか連続パノラマスイープ化
- **Git タグ**: `release/v6.5.4-smooth-continuous-look-around-sweep`
- **変更内容**:
  - `firmware/main/servo.c`:
    - 従来の 5ステップ断続移動を廃止し、3次イージング正弦曲線 (`5.6秒`、70ms 間隔で `120ms` オーバーラップ補間送信) により、始点→左端→正面通過→右端→正面復帰まで一度も停止せずゆっくり連続的に見渡すパノラマスイープへ刷新。
    - 左右スキャンと同期してチルト軸も興味津々にわずかに上下へ波打つ自然な視線動きを追加。
    - 未使用の診断関数 `scs_read_byte` を整理して警告ゼロ化。
  - `server/main.py`: `look_around` 中の顔追尾一時停止ホールドを `7.0秒` に延長してスイープ途中の干渉を防止。
- **検証結果**:
  - ESP-IDF v5.2.3 警告ゼロビルド (`0x1755e0`)、CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー v6.5.4 再起動＆`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.5.4 へ戻す: `git checkout release/v6.5.4-smooth-continuous-look-around-sweep`
  - v6.5.3 へ戻す: `git checkout release/v6.5.3-servo-auto-return-and-pose-lock`

### [Release v6.5.5] 2026-12-06 23:05 — 「左/右を向いて」をミーボ視点基準へ修正＆顔追尾パン極性を整合
- **Git タグ**: `release/v6.5.5-meebo-perspective-left-right-and-tracking-sign`
- **変更内容**:
  - `firmware/main/servo.c`:
    - `SERVO_ACT_LEFT` を `-175`（ミーボから見て左）、`SERVO_ACT_RIGHT` を `+175`（ミーボから見て右）へ修正。
  - `server/main.py`:
    - `GC0308` (`hmirror=0`) のカメラ視点と K151 の実機パン極性（`+pan`＝ミーボから見て右）を完全一致させ、人顔追尾の左右方向符号を `+ex` へ修正。
- **検証結果**:
  - ESP-IDF v5.2.3 ビルド＆CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー v6.5.5 再起動＆`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.5.5 へ戻す: `git checkout release/v6.5.5-meebo-perspective-left-right-and-tracking-sign`
  - v6.5.4 へ戻す: `git checkout release/v6.5.4-smooth-continuous-look-around-sweep`

### [Release v6.6] 2026-12-07 01:50 — 思考中ボイス・ネット発音自動学習(VIVANT=ヴィバン等)・具体的おすすめ作品名紹介・あっち向いてホイ毎ラウンドホーム復帰
- **Git タグ**: `release/v6.6-thinking-cue-web-pronunciation-concrete-recs-and-acchi-home`
- **変更内容**:
  - **聞き終わり後の思考中ボイス（ノーマル顔フラッシュなし）**:
    - `firmware/main/realtime.c`: `status (state == "thinking")` で任意 `sample_rate` を受理し、`ROBOT_STATE_THINKING_GEMINI` の考え中表情のまま音声ストリーム再生できるよう対応。
    - `server/tts.py`: `THINKING_CUES`（「うーん、ちょっと考えてるよ！」「えーっと、考えてみるね！」「ふむふむ、考えてるよ〜！」）およびカメラ確認キュー「カメラで見て考えてるよ！」を起動時 `warmup()` で事前 PCM キャッシュ。
    - `server/main.py`: 通常 LLM 応答および視覚質問の並列推論中に事前キャッシュ音声を即再生し、本回答の `speech_start` は思考中ボイス終了を待ってから滑らかに切り替え。
  - **VIVANT→ヴィバン等の発音補正＆ネット検索からの読み方自動学習**:
    - `server/tts.py`: 日本語文字に隣接する英字トークンでも確実にヒットするよう `(?<![A-Za-z0-9])...(?![A-Za-z0-9])` 境界で `VIVANT→ヴィバン` や主要アーティスト・作品辞書を整備。さらに `register_readings_from_text()` でネット検索結果／Wikipedia の `英字（カタカナ読み）` を自動学習・重複括弧除去。
    - `server/web_search.py`: Wikipedia 概要取得を `exsentences=4` (`[:260]`) へ拡張し、検索完了時に自動で `tts.register_readings_from_text()` を実行。
    - `server/llm.py`: 自然な日本語読み・発音への配慮ルールをシステムプロンプトへ追加。
  - **おすすめ映画・おすすめ曲で具体的な作品名・曲名を確実に紹介**:
    - `server/web_search.py`: `mode="recommend"` を新設し、映画は週末動員ランキング、曲はオリコン週間ストリーミング／デジタルシングル＆Billboard JAPAN チャートを並列取得（漢字辞典ノイズを排除）。
    - `server/llm.py`: `is_recommend_request()` とおすすめ専用文字数・トークン予算 (`max_sents=4, max_chars=195, num_predict=230`)・具体名2〜3個必須ルールを追加。
  - **あっち向いてホイ毎ラウンドのホームポジション確実復帰**:
    - `firmware/main/main.c`: `g_acchi_servo_off_home` フェイルセーフ・`g_acchi_look_start_ms`・`g_acchi_recenter_until_ms` を導入し、ゲーム開始時・各ラウンドの顔向き演出終了後（最大2.2秒または発話終了後すぐ）・ゲーム終了／中断時に毎回必ず `servo_center()` でホームポジションへ復帰。さらに復帰動作完了までカメラ判定を一時停止して下向きフレーム誤認識を防止。
    - `server/main.py`: じゃんけん／あっち向いてホイ開始時に音声姿勢ロック（`_servo_pose_locked`）を自動解除。
- **検証結果**:
  - `tts.normalize_for_tts` 単体検証で `映画VIVANTが話題だよ！VIVANT（ヴィヴァン）` → `映画ヴィバンが話題だよ！ヴィバン`、動的学習 `GQuuuuuuX（ジークアクス）` → `ジークアクス` を確認。
  - 実検索＋LLM 生成検証で「おすすめの映画教えて」→『ゴジラ－0.0』『君の話』『ワンダンス』、「おすすめの曲教えて」→ INI『Present』・BE:FIRST『BE:4U』等の具体的な最新作品名が出力されることを確認。
  - ESP-IDF v5.2.3 ビルド (`0x1757e0` bytes / `0x1820` bytes free)＆CoreS3 (`/dev/ttyACM0`) フラッシュ、サーバー v6.6 再起動＆`core_s3_connected: true` 確認。
- **ロールバック方法**:
  - v6.6 へ戻す: `git checkout release/v6.6-thinking-cue-web-pronunciation-concrete-recs-and-acchi-home`
  - v6.5.5 へ戻す: `git checkout release/v6.5.5-meebo-perspective-left-right-and-tracking-sign`
























