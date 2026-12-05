// scheduler_edge.h — CoreS3 内蔵 NVS フェイルセーフ・スケジューラ
// サーバー切断・再起動・ファーム書き換え後でもタイマー／アラーム／リマインダー／時報を確実に実行
#pragma once

#include "cJSON.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int32_t id;
    uint8_t kind;        // 1=timer, 2=alarm, 3=reminder
    bool    is_hourly;
    char    message[128];
} sched_edge_due_t;

// NVS から保存済みのタイマー／アラーム／時報／ストップウォッチを復元
void scheduler_edge_init(void);

// サーバーからの schedule_sync JSON を反映して NVS へ即時永続化
void scheduler_edge_apply_sync(const cJSON *root);

// サーバーが正常配信済みのジョブ ID を確定 (二重発火防止)
void scheduler_edge_ack(int32_t job_id);

// 500ms ごとに呼ぶ: 発火時刻到来 (切断時は即、接続時は6秒猶予でサーバー未配信時のフェイルセーフ)
bool scheduler_edge_poll_due(int64_t now_ts, bool server_connected, bool is_sleeping, sched_edge_due_t *out_due);

// オフライン発火済み ID を 1 件取り出す (サーバー再接続時の重複防止通知用)
bool scheduler_edge_pop_offline_fired(int32_t *out_id);

// 上部中央ミニバッジ表示用: 0=非表示, 1=タイマー(シアン), 2=ストップウォッチ(ライム)
int scheduler_edge_get_badge(int64_t now_ts, char *out_text, size_t max_len);
