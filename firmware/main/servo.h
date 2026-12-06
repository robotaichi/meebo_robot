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

// 安全可動リミット (筐体・ケーブル保護、K151 460/620 および 512/512 両対応)
#define SERVO_PAN_MIN   200
#define SERVO_PAN_MAX   820
#define SERVO_TILT_MIN  340
#define SERVO_TILT_MAX  760

// UART1 初期化 + Port A (G2/G1, G1/G2) / 内部 M-Bus (G6/G7) 自動検出 + 正面センター復帰
void servo_init(void);

// 起動時または移動時に SCS0009 が応答したか
bool servo_is_detected(void);

// パン/チルトを正面 (512, 512) へ滑らかに戻す
void servo_center(uint16_t time_ms);

// あっち向いてホイ連動: 指定方向へ物理的に顔を向ける
// dir: 0=正面, 1=上, 2=下, 3=左(プレイヤーから見て左), 4=右(プレイヤーから見て右)
// role: 1=防御(顔を大きくクイッと向ける), 2=攻撃(指差し方向へさりげなく頭を向ける)
void servo_look_dir(int dir, int role);

// おやすみモード連動 (sleeping=true で軽くうつむいて脱力、false でトルクON＆正面復帰)
void servo_set_sleep_pose(bool sleeping);
