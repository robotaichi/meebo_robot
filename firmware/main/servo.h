// servo.h — M5Stack 公式 Stack-chan (Feetech SCS0009 ×2: ID=1 Pan / ID=2 Tilt) サーボドライバ
// ・CoreS3 Port A (GPIO 2 / GPIO 1) を最優先で自動検出し、配線逆転 (G1/G2) や公式内部UART (G6/G7) も自動フォールバック
// ・1,000,000 bps 半二重 UART / SCS シリーズ Big-Endian プロトコル (0..1023, センター 512)
#pragma once

#include <stdbool.h>
#include <stdint.h>

// サーボ ID 割り当て (Stack-chan 標準)
#define SERVO_ID_PAN   1   // 水平方向 (左右)
#define SERVO_ID_TILT  2   // 垂直方向 (上下)

// センター位置 (0..1023 の中央 = 150度)
#define SERVO_CENTER_POS  512

// サーボホーン取り付け向き反転フラグ (実機で左右・上下が逆なら 1 に変更)
#define SERVO_PAN_INVERT   0
#define SERVO_TILT_INVERT  0

// 安全可動リミット (筐体・ケーブル保護、K151 460/660 および 512/512 両対応)
#define SERVO_PAN_MIN   160
#define SERVO_PAN_MAX   760
#define SERVO_TILT_MIN  360
#define SERVO_TILT_MAX  880

// 音声コマンド・ジェスチャーアクションID
typedef enum {
    SERVO_ACT_CENTER      = 0,
    SERVO_ACT_UP          = 1,
    SERVO_ACT_DOWN        = 2,
    SERVO_ACT_LEFT        = 3,
    SERVO_ACT_RIGHT       = 4,
    SERVO_ACT_LOOK_AROUND = 5, // あたりを見渡す
    SERVO_ACT_NOD         = 6, // うなずく
    SERVO_ACT_SHAKE       = 7, // 首を横に振る
} servo_action_t;

// UART1 初期化 + Stack-chan K151 (G6/G7) / Port A / Port C 自動検出 + 正面センター復帰
void servo_init(void);

// 起動時または移動時に SCS0009 が応答したか
bool servo_is_detected(void);

// パン/チルトを正面へ滑らかに戻す
void servo_center(uint16_t time_ms);

// あっち向いてホイ連動: 指定方向へ物理的に顔を向ける
// dir: 0=正面, 1=上, 2=下, 3=左(プレイヤーから見て左), 4=右(プレイヤーから見て右)
// role: 1=防御(顔を大きくクイッと向ける), 2=攻撃(指差し方向へさりげなく頭を向ける)
void servo_look_dir(int dir, int role);

// 音声コマンド等のモーション実行 (非ブロッキング・連続モーションは servo_tick で進行)
void servo_run_action(servo_action_t act);

// 顔追尾用の相対スムーズ移動 (dp: 左右ステップ, dt: 上下ステップ[+=上], time_ms: 移動時間)
void servo_track_delta(int dp, int dt, uint16_t time_ms);

// メインループから定期呼び出し: あたり見渡し・うなずき等の非ブロッキングシーケンス進行
void servo_tick(int64_t now_ms);

// おやすみモード連動 (sleeping=true で軽くうつむいて脱力、false でトルクON＆正面復帰)
void servo_set_sleep_pose(bool sleeping);
