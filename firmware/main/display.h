// display.h — LCD 描画関数 (ILI9342C, 320x240, RGB565)
#pragma once

#include "driver/spi_master.h"
#include <stdint.h>
#include <stdbool.h>

// ── RGB565 色定義 ──
#define COLOR_BLACK    0x0000
#define COLOR_WHITE    0xFFFF
#define COLOR_HOTPINK  0xFB56   // 頬の色
#define COLOR_GOLD     0xFEA0   // 拍手時の背景 (既存デモと同一)
#define COLOR_LIME     0x07E0
#define COLOR_GRAY     0x7BEF
#define COLOR_DIMGRAY     0x6B4D   // DIM_GRAY (吹き出し枠)
#define COLOR_BLUE        0x001F   // 青 (音声認識テキスト用)
#define COLOR_LISTEN_BLUE 0x01BF   // 聞き取り中の認識内容表示用（白背景でくっきり読みやすい鮮やかな青）
#define COLOR_SING_PINK   0xC8AD   // 歌唱中の歌詞テキスト用（白吹き出しに映える鮮やかなベリーピンク）

// LCD に全画面塗りつぶし
void display_clear(spi_device_handle_t spi, uint16_t color);

// 顔全体の傾き（首をかしげる動作）を設定
void display_set_tilt(bool tilt);
void display_set_tilt_state(int state);
void display_set_tilt_f(float tilt);  // スムーズ傾き (-1.0〜+1.0)

// かわいい顔を描画 (目・頬・口)
void display_draw_face_full(spi_device_handle_t spi, int eye_open_pct);
void display_draw_face(spi_device_handle_t spi, int eye_open_pct);

// 目だけ再描画 (まばたき用)
void display_draw_eyes(spi_device_handle_t spi, int eye_open_pct);

// 口を描画 (smile: 笑顔 / false: 一文字)
void display_draw_mouth(spi_device_handle_t spi, bool smile);

// 口を開けて描画 (open_pct: 0=閉じている ~ 100=最大)
void display_draw_mouth_open(spi_device_handle_t spi, int open_pct);

// 矩形塗りつぶし
void display_fill_rect(spi_device_handle_t spi, int x, int y, int w, int h, uint16_t color);

// 楕円塗りつぶし (顔パーツ用)
void display_fill_ellipse(spi_device_handle_t spi, int cx, int cy, int rx, int ry, uint16_t color);

// 円塗りつぶし
void display_fill_circle(spi_device_handle_t spi, int cx, int cy, int r, uint16_t color);

// 音量ゲージ (右上, 0-100)
void display_draw_db_gauge(spi_device_handle_t spi, int level);

// 録音中インジケータ (赤丸)
void display_draw_rec_indicator(spi_device_handle_t spi, bool recording);

// ── テキスト描画 ──

// 文字描画 (ASCII 8x8 ビットマップ)
void display_draw_char(spi_device_handle_t spi, int x, int y, char c, uint16_t color, uint16_t bg_color);

// 文字列描画
void display_draw_string(spi_device_handle_t spi, int x, int y, const char *str, uint16_t color, uint16_t bg_color);

// ── 吹き出し（バルーン）描画 ──
// m5stack-chan LLM スタイル: 画面下部の角丸矩形 + 口元へのしっぽ
// text: 表示するメッセージ。NULL の場合は吹き出し領域をクリアして消去。
void display_draw_balloon(spi_device_handle_t spi, const char *text);
// 色指定・長文自動末尾追従（ちらつきゼロ）の吹き出し描画（聞き取り内容の青字表示など）
void display_draw_balloon_colored(spi_device_handle_t spi, const char *text, uint16_t text_color);
// 吹き出し内任意Xオフセット描画（聞き取り青字テキストのなめらかスクロール専用・はみ出し完全クリップ）
void display_draw_balloon_text_at(spi_device_handle_t spi, const char *text, int start_x, uint16_t text_color);

// ── リアルタイム日時・曜日表示 (画面左上 x=4..87, y=2..32 — 録音赤丸の左・目/アイコン非干渉) ──
void display_draw_clock(spi_device_handle_t spi, int month, int day, int wday, int hour, int min, bool valid);

// ── タイマー / ストップウォッチ ミニバッジ (画面上部中央 x=114..213, y=2..20) ──
// mode: 0=非表示クリア, 1=タイマー(シアン), 2=ストップウォッチ(ライム)
void display_draw_timer_badge(spi_device_handle_t spi, int mode, const char *text);

// ── カメラ稼働ステータスアイコン描画（サーバーアイコンの左隣 x=196..219, y=0..21）──
// status: 0=未使用(非表示クリア), 1=顔認識中(シアン本体＋緑LED), 2=高速ゲーム/視覚スナップ中(シアン本体＋赤LIVE LED)
void display_draw_camera_icon(spi_device_handle_t spi, int status);

// ── サーバー接続ステータスアイコン描画（WiFiアイコンの左隣）──
// mode: 0=未接続(赤×), 1=自宅LAN接続中(緑), 2=クラウド/外出先WSS接続中(シアン), 3=サーバーエラー(赤!)
void display_draw_server_icon(spi_device_handle_t spi, int mode);

// ── WiFi アイコン描画（扇形の電波マーク、バッテリーアイコンの左に配置）──
// status: 0=未接続/切断(グレー), 1=接続中(黄色アニメーション), 2=接続完了(緑)
// step: 接続中アニメーションの進捗 (0~2)
void display_draw_wifi_icon(spi_device_handle_t spi, int status, int step);

// ── バッテリー残量ステータスアイコン描画（画面右上・WiFiアイコンの右隣）──
// pct: 0-100 (未検出時 -1), charging: 充電中, vbus: USB接続中, battery_present: バッテリー有無
void display_draw_battery_icon(spi_device_handle_t spi, int pct, bool charging, bool vbus, bool battery_present);

// ── 気分 (Mood) & イベント演出シーン (Scene) ──
typedef enum {
    DISPLAY_MOOD_NORMAL = 0,
    DISPLAY_MOOD_HAPPY,     // ニコニコ笑顔
    DISPLAY_MOOD_SAD,       // 悲しい・涙ぽろぽろ
    DISPLAY_MOOD_ANGRY,     // プンプン怒り眉＋💢
    DISPLAY_MOOD_WHISTLE,   // ごきげん口笛 (音符♪＋すぼめ口)
} display_mood_t;

typedef enum {
    DISPLAY_SCENE_NONE = 0,
    DISPLAY_SCENE_BIRTHDAY,   // 誕生日: パーティーハット＋紙吹雪
    DISPLAY_SCENE_CHRISTMAS,  // クリスマス: サンタ帽＋雪＋イルミ
    DISPLAY_SCENE_TANABATA,   // 七夕: 星空・天の川＋カラフル短冊
    DISPLAY_SCENE_NIGHT,      // 夜・夜空: 三日月＋きらめく星
    DISPLAY_SCENE_SUNNY,      // 快晴: 太陽＋空を飛ぶ鳥
    DISPLAY_SCENE_RAIN,       // 雨: 傘＋ザーザー降る雨
    DISPLAY_SCENE_TYPHOON,    // 台風: ビュービュー強風＋渦巻き目(@_@)
    DISPLAY_SCENE_CELEBRATE,  // お祝い: 左右クラッカー＋紙吹雪＋キラキラ星
    DISPLAY_SCENE_SNOW,         // 雪: ふんわり雪結晶＋雪原＆ミニ雪だるま
    DISPLAY_SCENE_THUNDER,      // 雷・雷雨: 雷雲＋ピカッと走る稲妻⚡＋激しい雨
    DISPLAY_SCENE_LIGHT_RAIN,   // 弱い雨・霧雨: 傘＋しとしと控えめな小雨
    DISPLAY_SCENE_HEAVY_RAIN,   // 強い雨・激しい雨: 暗い雨雲＋傘＋ザーザー豪雨
    DISPLAY_SCENE_SUNNY_CLOUDY, // 晴れ時々くもり・晴れのちくもり: 太陽＋ふわふわ漂う雲
    DISPLAY_SCENE_CLOUDY,       // くもり・霧: ふわふわ重なる雲
    DISPLAY_SCENE_EATING,       // 食事・もぐもぐ: 有名な食べ物アイコン＋電気スナック⚡＋実際に食べる口アニメ!
    DISPLAY_SCENE_MAX = DISPLAY_SCENE_EATING,
} display_scene_t;

// 気分アニメーション描画（IDLE/発話時の目・口・涙・💢を描画、mouth_busy=true時は口パクを優先）
void display_draw_mood(spi_device_handle_t spi, display_mood_t mood, int64_t now_ms, bool mouth_busy);
void display_clear_mood(spi_device_handle_t spi);
void display_clear_mood_ex(spi_device_handle_t spi, bool restore_face);

// 歌唱中の音符アニメーション (♪ / ♫ が左右でふわふわ弾む・シーン合成対応・追加DRAMゼロ)
void display_set_singing_notes(bool active);
void display_draw_singing_notes(spi_device_handle_t spi, int64_t now_ms);
void display_clear_singing_notes(spi_device_handle_t spi);

// インターネット検索中アニメーション (回転する地球儀🌐＋スキャン虫眼鏡🔍＋ミーボ本来の可愛い目・追加DRAMゼロ)
void display_draw_web_search(spi_device_handle_t spi, int64_t now_ms, int mouth_pct);
void display_clear_web_search(spi_device_handle_t spi);
void display_clear_web_search_ex(spi_device_handle_t spi, bool restore_face);

// 特別イベント・天気・時間帯シーンの背景＆演出アニメーション描画
void display_draw_scene(spi_device_handle_t spi, display_scene_t scene, int64_t now_ms);
void display_clear_scene(spi_device_handle_t spi);
// 食事シーン専用: 食べるアイテム1種類だけを指定 & 口元「あーん→ぱくっ→もぐもぐ」アニメーション
// food_id: 0=おにぎり🍙, 1=電気⚡, 2=ハンバーガー🍔, 3=ケーキ🍰, 4=お寿司🍣,
//          5=ラーメン🍜, 6=ドーナツ🍩, 7=ピザ🍕, 8=カレー🍛, 9=りんご🍎
void display_set_eating_food(int food_id);
void display_draw_eating_mouth(spi_device_handle_t spi, int64_t now_ms);

// おやすみモードアニメーション (すやすや閉じた目 + ゆったり呼吸口 + 浮かぶ Zzz)
void display_draw_sleeping(spi_device_handle_t spi, int64_t now_ms);
void display_clear_sleeping(spi_device_handle_t spi);

// なでなで演出 (タッチ位置に可愛い手のアイコン + 照れ笑顔 + 浮かぶハート ♥)
void display_draw_petting(spi_device_handle_t spi, int tx, int ty, int64_t now_ms);
void display_clear_petting(spi_device_handle_t spi);

// じゃんけん / あっち向いてホイ タッチボタン UI (顔の下 y=176..235)
// mode: 0=じゃんけん, 1=あっち向いてホイボタン, 2/3/4=カメラライブプレビューガイド + やめる
void display_set_game_ui_mode(int mode);
int  display_get_game_ui_mode(void);
void display_draw_janken_ui(spi_device_handle_t spi, int pressed_idx);
void display_clear_janken_ui(spi_device_handle_t spi);
int  display_janken_hit_test(int tx, int ty);
// カメラモード中のライブミニプレビュー (64x48 RGB565) を下部バー左枠 (x=10..73, y=181..228) へ描画
void display_draw_camera_preview(spi_device_handle_t spi, const uint16_t *rgb565_64x48);

// ミーボが出した手 / あっち向いてホイ方向カード (顔右側 x=262..315, y=72..135)
// hand: 0=消去, 1=グー, 2=チョキ, 3=パー, 4=上, 5=下, 6=左, 7=右
// result: 0=なし, 1=ユーザー勝ち, 2=ミーボ勝ち, 3=あいこ/セーフ
void display_draw_janken_meebo_hand(spi_device_handle_t spi, int hand, int result);
void display_clear_janken_meebo_hand(spi_device_handle_t spi);

// あっち向いてホイ: 顔を上下左右に向ける / 視線を向けるアニメーション
// dir: 1=上, 2=下, 3=左, 4=右 / role: 1=顔を向ける(防御), 2=指差し視線(攻撃)
// result: 1=ユーザー勝ち, 2=ミーボ勝ち, 3=セーフ / mouth_open_pct: -1=表情口, 0..100=口パク連動
void display_draw_acchi_look(spi_device_handle_t spi, int dir, int role, int result, int64_t now_ms, int mouth_open_pct);
void display_clear_acchi_look(spi_device_handle_t spi);

// 対話型「顔登録モード」UI (128x96 ライブミラーカメラ + [とうろく]/[やめる] ボタン, 追加DRAM 0B)
void display_draw_face_reg_ui(spi_device_handle_t spi, bool face_ok, const char *hint, bool full_redraw);
void display_draw_face_reg_preview(spi_device_handle_t spi, const uint16_t *rgb565_64x48, bool face_ok);
int  display_face_reg_hit_test(int tx, int ty); // 1=とうろく, 2=やめる, -1=なし

// 拡大した UTF-8 文字列描画 (1バイト/3バイト日本語混在)
void display_draw_string_utf8_scaled(spi_device_handle_t spi, int x, int y, const char *str, int scale, uint16_t color, uint16_t bg_color);

// 吹き出し内のスムーズスクロールテキスト描画 (text_color: 文字色)
void display_draw_scroll_text(spi_device_handle_t spi, const char *text, int scroll_px, uint16_t text_color);

// 音声認識テキスト (青) を画面上部に表示。text=NULL または "" でクリア。(非推奨: 吹き出しスクロールを使用)
void display_show_recognized_text(spi_device_handle_t spi, const char *text);

// 画面輝度設定 (ILI9342C WRDISBV 0x51, pct: 0-100)
void display_set_brightness(spi_device_handle_t spi, int pct);

// 考え中アニメーション (上目づかいジト目 + うーん波口)
void display_draw_thinking(spi_device_handle_t spi, int64_t now_ms);
void display_clear_thinking(spi_device_handle_t spi);
void display_clear_thinking_ex(spi_device_handle_t spi, bool restore_face);

// 聞き取り中アニメーション (声に合わせたパッチリ目 + うんうん頷き + やさしい微笑み)
void display_draw_listening(spi_device_handle_t spi, int64_t now_ms, int mic_level);
void display_clear_listening(spi_device_handle_t spi);
void display_clear_listening_ex(spi_device_handle_t spi, bool restore_face);

extern volatile bool g_balloon_active;
extern volatile bool g_janken_ui_visible;
extern bool g_lips_open;  // 口パク中フラグ (display_draw_mouth_open で管理)
