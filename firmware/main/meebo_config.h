// meebo_config.h — ミーボ全体の設定ファイル
// ★ このファイルをコピーして自分の環境に合わせて書き換えてください ★
#pragma once

// ── WiFi 設定 1: 自宅用 ──
#define WIFI_SSID_1 "YOUR_HOME_WIFI_SSID"
#define WIFI_PASS_1 "YOUR_HOME_WIFI_PASSWORD"

// ── WiFi 設定 2: テザリング用 ──
#define WIFI_SSID_2 "YOUR_TETHER_WIFI_SSID"
#define WIFI_PASS_2 "YOUR_TETHER_WIFI_PASSWORD"

// ── ミーボサーバー設定 ──
// 自宅 LAN: http://{サーバーIP}:8000/chat
// 外出先 (Cloudflare Tunnel 設定後): https://miibo.yourdomain.com/chat
#define MIIBO_SERVER_URL "http://YOUR_SERVER_IP:8000/chat"

// ── 表示・レイアウト設定 ──
// 吹き出し内の文字のフォントサイズ (1: 8x8px, 2: 16x16px, 3: 24x24px, 4:
// 32x32px) デフォルトを少し大きくして 3 (24x24px) にします
#define FONT_SCALE 3

// ── キャラクター設定 ──
// ロボットのなまえ (StackChan の名前)
#define ROBOT_NAME "ミーボ"

// ユーザーの呼び名 (ロボットが話しかける名前)
#define USER_NAME "たいち"

// 音声キャラクター設定
// 利用可能なボイス名: "Puck" (可愛い声), "Fenrir" (落ち着いた声), "Kore",
// "Aoede", "Charon" など
#define VOICE_NAME "Puck"

// ── VOICEVOX TTS 設定 (su-shiki 公開 API) ──
// su-shiki VOICEVOX API: GET /audio/?key=KEY&speaker=ID&text=TEXT → WAV
#define VOICEVOX_BASE_URL   "https://deprecatedapis.tts.quest/v2/voicevox/audio/"
#define VOICEVOX_API_KEY    "YOUR_VOICEVOX_API_KEY"
// speaker ID: 1=ずんだもん(ノーマル), 0=四国めたん(ノーマル), 8=春日部つむぎ
#define VOICEVOX_SPEAKER_ID 1

// ── ウェイクワード設定 ──
// ウェイクワード名 (吹き出し表示用)
#define WAKE_WORD               ROBOT_NAME

// 環境ノイズ適応マージン: 自計測した ambient_avg に足す値 (dB換算)
// 誤検知が多ければ上げる, 反応しなければ下げる (推奨: 10-15)
#define WAKE_MARGIN             12
// 無音判定マージン: ambient_avg に足す値 (小さいほど発話後すぐ停止)
#define WAKE_SILENCE_MARGIN     3
// 音声開始確定に必要な連続フレーム数 (1フレーム=16ms)
#define WAKE_ONSET_FRAMES       2
// 発話終了確定に必要な連続無音フレーム数 (5×16ms=80ms)
#define WAKE_SILENCE_FRAMES     5
// スペクトル傾き最小値: 差分フィルタ HP 比 (低周波ノイズ=TV/空調 の除外用)
#define WAKE_MIN_HP_RATIO       0.003f
// ウェイクワードの最短継続時間 (ms): これより短い音は無視
#define WAKE_MIN_DURATION_MS    320
// ウェイクワードの最長継続時間 (ms): これより長い音は無視 (会話・TV音声排除)
#define WAKE_MAX_DURATION_MS    900
// ── /b/ 音素ギャップ検出 (ミーボの /b/ = 両唇破裂音による短い閉鎖) ──
// 追跡開始後この時間(ms)が経過してからギャップ検出を開始する
#define WAKE_SEG_BURST1_MIN_MS   80
// /b/ 閉鎖の最短時間 (ms)
#define WAKE_SEG_GAP_MIN_MS      40
// /b/ 閉鎖の最長時間 (ms): これより長い無音は単語境界と判断して無視
#define WAKE_SEG_GAP_MAX_MS     150
// /o/ 部分の最短継続時間 (ms)
#define WAKE_SEG_POST_GAP_MIN_MS 120
// ギャップ位置の有効範囲 (単語全体に対する割合)
#define WAKE_SEG_GAP_POS_MIN    0.25f
#define WAKE_SEG_GAP_POS_MAX    0.82f
// 有声判定の最低割合
#define WAKE_VOICED_RATIO_MIN   0.55f
// 検出後のクールダウン時間 (ms)
#define WAKE_COOLDOWN_MS        800
// 録音中: 発話終了後この時間 (ms) 無音が続いたら自動停止
#define WAKE_REC_SILENCE_MS     1500

// キャラクターのシステムプロンプト (ロボットの性格や話し方)
#define SYSTEM_PROMPT                                                          \
  "あなたはM5StackコアS3内蔵 of 可愛いロボット『" ROBOT_NAME                   \
  "』です。自分の名前はひら"                                                   \
  "がなではなく必ずカタカナで『" ROBOT_NAME "』と書いてください。"             \
  "対話相手であるユーザーのことは『" USER_NAME "』と呼んでください。"          \
  "入力された音声に対し、必ず12文字以内の1文で可愛い日本語で応答してください。" \
  "語尾は『〜だよ』『〜だね』などを自然に使った口調で。語尾に無理やり『〜だよ』"\
  "をつける必要はありません。絶対に12文字を超えないでください。"                \
  "自分の名前の表記は『" ROBOT_NAME "』です。"
