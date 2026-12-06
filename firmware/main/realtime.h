// realtime.h — WebSocket 双方向リアルタイム音声会話 & カメラ顔認識クライアント
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    RT_EVENT_NONE = 0,
    RT_EVENT_LISTENING,     // サーバー側 Silero VAD が人間のはっきりした声を検知して聞き取り開始
    RT_EVENT_THINKING,      // サーバーが STT/LLM 処理中
    RT_EVENT_WEB_SEARCH,    // インターネットで検索中（音声アナウンス＋地球儀＆虫眼鏡アニメーション）
    RT_EVENT_SPEECH_START,  // 発話開始 (text, happy, mood, scene あり)
    RT_EVENT_SPEECH_TEXT,   // 2文目以降のテキスト更新
    RT_EVENT_EXPRESSION,    // 気分・イベント演出シーンの即時更新
    RT_EVENT_SLEEP,         // おやすみモード切替 (happy=true でおやすみ開始, false で起床)
    RT_EVENT_JANKEN_UI,     // じゃんけんタッチボタン UI 表示切替 (happy=true で表示, false で非表示)
    RT_EVENT_SERVO,         // サーボ指示 / 顔追尾 (mood=action 0..8, scene=dp, duration_ms=dt, audio_duration_ms=ms)
    RT_EVENT_FACE_REG_UI,   // 顔登録プレビューモード UI (happy=active, is_blue=face_ok, text=ガイド文字)
    RT_EVENT_IDLE,          // 空発話・非音声キャンセルで即 IDLE 復帰
    RT_EVENT_ERROR,         // エラー表示
} rt_event_type_t;

typedef struct {
    rt_event_type_t type;
    char text[512];
    bool happy;
    bool is_blue;            // 聞き取り内容・音声認識テキストを青字表示するフラグ
    int  mood;               // display_mood_t (0=normal,1=happy,2=sad,3=angry,4=whistle)
    int  scene;              // display_scene_t (0=none..8=celebrate)
    int  duration_ms;        // シーン持続時間 (ms)
    int  audio_duration_ms;  // 音声/歌唱の総再生時間 (ms, 吹き出しカラオケ同期用)
} rt_event_t;

// WebSocket クライアント・再生タスク・送信タスク・カメラタスクを初期化起動
// WiFi 接続完了後に呼ぶこと
esp_err_t realtime_start(void);

// サーバーと WebSocket 接続中か / 接続モード (0=未接続, 1=自宅LAN, 2=クラウド/お出かけWSS)
bool realtime_is_connected(void);
bool realtime_is_remote(void);
bool realtime_is_cloud(void);
int  realtime_get_conn_mode(void);
bool realtime_has_remote_url(void);

// 接続モード切替 (false=自動: 自宅LAN / 外出WSS, true=強制お出かけWSSテスト)
void realtime_set_force_remote(bool force);
bool realtime_get_force_remote(void);

// 手動サーバー再接続を即時リクエスト
void realtime_force_reconnect(void);

// サーバー切断・タスク中断時に再生中ストリームと上り送信バッファを即時停止
void realtime_abort_playback(void);

// 上り発話制御
void realtime_speech_start(const char *trigger, const int16_t *preroll, size_t preroll_samples);
void realtime_feed_pcm(const int16_t *samples, size_t count);
void realtime_feed_stream_pcm(const int16_t *samples, size_t count); // Silero VAD 常時自動聞き取り用
void realtime_speech_end(void);
void realtime_barge_in(void);

// カメラ顔認識の送信許可フラグ (IDLE かつ設定パネル閉時のみ true)
void realtime_set_camera_enabled(bool enabled);

// カメラ実使用ステータス (0=未使用[非表示], 1=通常顔認識中[緑LED], 2=高速ゲーム/視覚スナップ中[赤LIVE LED])
int  realtime_get_camera_status(void);

// 設定パネル等から即時顔登録をリクエスト
void realtime_request_face_register(void);

// メインループ用: サーバーからの最新イベントをノンブロッキングで 1 件取り出す
bool realtime_poll_event(rt_event_t *out_ev);

// 現在スピーカーで再生中か / 現在の再生経過時間 (ms) / 最後に再生終了した時刻 (ms)
bool    realtime_is_speaking(void);
int     realtime_get_played_ms(void);
int64_t realtime_last_speak_end_ms(void);

// なでなで通知 & おやすみモード状態通知 & じゃんけんタッチ選択送信 & 顔登録操作送信
void realtime_send_petted(void);
void realtime_send_sleep_state(bool sleeping);
void realtime_send_janken_choice(const char *hand);
void realtime_send_face_reg_action(const char *action);

// 本体内蔵の IMA-ADPCM 音声 (サーバーエラー時の定型音声等) をオフライン再生
void realtime_play_adpcm(const uint8_t *adpcm_data, size_t num_samples, int sample_rate);

// 本体内蔵のデジタルチャイム音 (ピ・ピ・ピ・ポーン！) をオフライン再生 (タイマー/アラーム/時報フェイルセーフ用)
void realtime_play_chime(bool gentle);

// バッテリー駆動中 (非充電時) の待機省電力モード通知 (反応速度を落とさずカメラ・テレメトリ周期を最適化)
void realtime_set_battery_mode(bool on_battery);
