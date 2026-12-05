// scheduler_edge.c — CoreS3 内蔵 NVS フェイルセーフ・スケジューラ
#include "scheduler_edge.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "sched_edge";

#define NVS_SCHED_NS     "meebo_sched"
#define NVS_SCHED_KEY    "state_v1"
#define SCHED_BLOB_MAGIC 0x4D425331u
#define MAX_EDGE_JOBS    16
#define MAX_OFFLINE_ACKS 8

typedef struct {
    int32_t id;
    int64_t fire_ts;
    uint8_t kind;           // 1=timer, 2=alarm, 3=reminder
    uint8_t repeat_daily;
    uint8_t fired_offline;
    char    label[44];
} sched_edge_job_t;

typedef struct {
    uint32_t magic;
    uint8_t  hourly_chime;
    uint8_t  sw_running;
    int16_t  job_count;
    int64_t  last_hourly_key;
    int64_t  sw_started_ts;
    int32_t  sw_acc_sec;
    int32_t  offline_fired_cnt;
    int32_t  offline_fired_ids[MAX_OFFLINE_ACKS];
    sched_edge_job_t jobs[MAX_EDGE_JOBS];
} sched_nvs_blob_t;

static sched_nvs_blob_t s_state;
static SemaphoreHandle_t s_mux = NULL;

static void save_nvs_locked(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_SCHED_NS, NVS_READWRITE, &h) == ESP_OK) {
        s_state.magic = SCHED_BLOB_MAGIC;
        esp_err_t err = nvs_set_blob(h, NVS_SCHED_KEY, &s_state, sizeof(s_state));
        if (err == ESP_OK) {
            nvs_commit(h);
        } else {
            ESP_LOGW(TAG, "NVS save failed: %s", esp_err_to_name(err));
        }
        nvs_close(h);
    }
}

void scheduler_edge_init(void)
{
    if (!s_mux) {
        s_mux = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    memset(&s_state, 0, sizeof(s_state));
    s_state.magic = SCHED_BLOB_MAGIC;

    nvs_handle_t h;
    if (nvs_open(NVS_SCHED_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_state);
        sched_nvs_blob_t tmp;
        if (nvs_get_blob(h, NVS_SCHED_KEY, &tmp, &sz) == ESP_OK &&
            sz == sizeof(tmp) && tmp.magic == SCHED_BLOB_MAGIC) {
            s_state = tmp;
            if (s_state.job_count < 0 || s_state.job_count > MAX_EDGE_JOBS) {
                s_state.job_count = 0;
            }
            if (s_state.offline_fired_cnt < 0 || s_state.offline_fired_cnt > MAX_OFFLINE_ACKS) {
                s_state.offline_fired_cnt = 0;
            }
            ESP_LOGI(TAG, "Restored from NVS: jobs=%d hourly=%d sw_run=%d",
                     s_state.job_count, s_state.hourly_chime, s_state.sw_running);
        }
        nvs_close(h);
    }
    xSemaphoreGive(s_mux);
}

static bool was_fired_offline_locked(int32_t id)
{
    for (int i = 0; i < s_state.offline_fired_cnt; i++) {
        if (s_state.offline_fired_ids[i] == id) return true;
    }
    for (int i = 0; i < s_state.job_count; i++) {
        if (s_state.jobs[i].id == id && s_state.jobs[i].fired_offline) return true;
    }
    return false;
}

static uint8_t parse_kind(const char *s)
{
    if (!s) return 2;
    if (strcmp(s, "timer") == 0)    return 1;
    if (strcmp(s, "reminder") == 0) return 3;
    return 2;
}

void scheduler_edge_apply_sync(const cJSON *root)
{
    if (!root || !s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);

    const cJSON *hc = cJSON_GetObjectItem(root, "hourly_chime");
    if (hc && cJSON_IsBool(hc)) {
        s_state.hourly_chime = cJSON_IsTrue(hc) ? 1 : 0;
    }

    const cJSON *sw = cJSON_GetObjectItem(root, "stopwatch");
    if (sw && cJSON_IsObject(sw)) {
        const cJSON *run = cJSON_GetObjectItem(sw, "running");
        const cJSON *st  = cJSON_GetObjectItem(sw, "started_ts");
        const cJSON *acc = cJSON_GetObjectItem(sw, "accumulated_sec");
        s_state.sw_running    = (run && cJSON_IsBool(run) && cJSON_IsTrue(run)) ? 1 : 0;
        s_state.sw_started_ts = (st && cJSON_IsNumber(st)) ? (int64_t)st->valuedouble : 0;
        s_state.sw_acc_sec    = (acc && cJSON_IsNumber(acc)) ? acc->valueint : 0;
    }

    const cJSON *jobs = cJSON_GetObjectItem(root, "jobs");
    if (jobs && cJSON_IsArray(jobs)) {
        sched_edge_job_t new_jobs[MAX_EDGE_JOBS];
        int cnt = 0;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, jobs) {
            if (cnt >= MAX_EDGE_JOBS) break;
            if (!cJSON_IsObject(it)) continue;
            const cJSON *jid = cJSON_GetObjectItem(it, "id");
            const cJSON *fts = cJSON_GetObjectItem(it, "fire_ts");
            const cJSON *knd = cJSON_GetObjectItem(it, "kind");
            const cJSON *lbl = cJSON_GetObjectItem(it, "label");
            const cJSON *rep = cJSON_GetObjectItem(it, "repeat");
            if (!jid || !cJSON_IsNumber(jid) || !fts || !cJSON_IsNumber(fts)) continue;

            sched_edge_job_t *dst = &new_jobs[cnt++];
            memset(dst, 0, sizeof(*dst));
            dst->id           = jid->valueint;
            dst->fire_ts      = (int64_t)fts->valuedouble;
            dst->kind         = parse_kind((knd && cJSON_IsString(knd)) ? knd->valuestring : "alarm");
            dst->repeat_daily = (rep && cJSON_IsString(rep) && strcmp(rep->valuestring, "daily") == 0) ? 1 : 0;
            dst->fired_offline = was_fired_offline_locked(dst->id) ? 1 : 0;
            if (lbl && cJSON_IsString(lbl)) {
                strncpy(dst->label, lbl->valuestring, sizeof(dst->label) - 1);
            }
        }
        memcpy(s_state.jobs, new_jobs, sizeof(new_jobs));
        s_state.job_count = (int16_t)cnt;
    }

    save_nvs_locked();
    ESP_LOGI(TAG, "Synced to NVS: jobs=%d hourly=%d sw_run=%d",
             s_state.job_count, s_state.hourly_chime, s_state.sw_running);
    xSemaphoreGive(s_mux);
}

void scheduler_edge_ack(int32_t job_id)
{
    if (!s_mux || job_id <= 0) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    bool changed = false;
    for (int i = 0; i < s_state.job_count; i++) {
        if (s_state.jobs[i].id == job_id) {
            if (s_state.jobs[i].repeat_daily) {
                s_state.jobs[i].fire_ts += 86400;
                s_state.jobs[i].fired_offline = 0;
            } else {
                for (int j = i; j < s_state.job_count - 1; j++) {
                    s_state.jobs[j] = s_state.jobs[j + 1];
                }
                s_state.job_count--;
            }
            changed = true;
            break;
        }
    }
    if (changed) {
        save_nvs_locked();
        ESP_LOGI(TAG, "Server ACK job #%d -> NVS updated (remaining=%d)", (int)job_id, s_state.job_count);
    }
    xSemaphoreGive(s_mux);
}

bool scheduler_edge_pop_offline_fired(int32_t *out_id)
{
    if (!s_mux || !out_id) return false;
    bool got = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_state.offline_fired_cnt > 0) {
        *out_id = s_state.offline_fired_ids[0];
        for (int i = 0; i < s_state.offline_fired_cnt - 1; i++) {
            s_state.offline_fired_ids[i] = s_state.offline_fired_ids[i + 1];
        }
        s_state.offline_fired_cnt--;
        save_nvs_locked();
        got = true;
    }
    xSemaphoreGive(s_mux);
    return got;
}

bool scheduler_edge_poll_due(int64_t now_ts, bool server_connected, bool is_sleeping, sched_edge_due_t *out_due)
{
    if (!s_mux || !out_due || now_ts < 1700000000LL) return false;
    memset(out_due, 0, sizeof(*out_due));
    bool fired = false;

    // サーバー接続中はサーバー側のずんだもん音声発火を優先するため 6 秒の猶予を設ける。
    // オフライン時、またはサーバー側が 6 秒経っても配信できない障害時は CoreS3 単体で確実に発火！
    int64_t grace = server_connected ? 6 : 0;

    xSemaphoreTake(s_mux, portMAX_DELAY);
    for (int i = 0; i < s_state.job_count; i++) {
        sched_edge_job_t *j = &s_state.jobs[i];
        if (j->fired_offline) continue;
        if (now_ts >= j->fire_ts + grace && now_ts <= j->fire_ts + 1800) {
            out_due->id = j->id;
            out_due->kind = j->kind;
            out_due->is_hourly = false;
            if (j->label[0]) {
                snprintf(out_due->message, sizeof(out_due->message), "時間だよ！「%s」", j->label);
            } else if (j->kind == 1) {
                snprintf(out_due->message, sizeof(out_due->message), "タイマーの時間だよ！");
            } else if (j->kind == 3) {
                snprintf(out_due->message, sizeof(out_due->message), "お知らせの時間だよ！");
            } else {
                snprintf(out_due->message, sizeof(out_due->message), "アラームの時間だよ！");
            }

            if (j->repeat_daily) {
                j->fire_ts += 86400;
            } else {
                j->fired_offline = 1;
            }
            if (s_state.offline_fired_cnt < MAX_OFFLINE_ACKS) {
                s_state.offline_fired_ids[s_state.offline_fired_cnt++] = j->id;
            }
            save_nvs_locked();
            ESP_LOGW(TAG, "Edge failsafe fired job #%d (srv=%d): %s",
                     (int)j->id, server_connected ? 1 : 0, out_due->message);
            fired = true;
            break;
        }
    }

    // オフライン時の時報フェイルセーフ (7時〜23時・おやすみ中はスキップ)
    if (!fired && !server_connected && s_state.hourly_chime && !is_sleeping) {
        time_t t = (time_t)now_ts;
        struct tm tm_now;
        localtime_r(&t, &tm_now);
        if (tm_now.tm_min == 0 && tm_now.tm_sec <= 15 && tm_now.tm_hour >= 7 && tm_now.tm_hour <= 23) {
            int64_t hkey = (int64_t)(tm_now.tm_year + 1900) * 1000000LL +
                           (int64_t)(tm_now.tm_mon + 1) * 10000LL +
                           (int64_t)tm_now.tm_mday * 100LL +
                           (int64_t)tm_now.tm_hour;
            if (hkey != s_state.last_hourly_key) {
                s_state.last_hourly_key = hkey;
                save_nvs_locked();
                out_due->id = 0;
                out_due->kind = 0;
                out_due->is_hourly = true;
                snprintf(out_due->message, sizeof(out_due->message), "%d時になったよ！", tm_now.tm_hour);
                ESP_LOGI(TAG, "Edge offline hourly chime: %s", out_due->message);
                fired = true;
            }
        }
    }
    xSemaphoreGive(s_mux);
    return fired;
}

int scheduler_edge_get_badge(int64_t now_ts, char *out_text, size_t max_len)
{
    if (!s_mux || !out_text || max_len < 10) return 0;
    out_text[0] = '\0';
    int mode = 0;

    xSemaphoreTake(s_mux, portMAX_DELAY);
    // 1. 最も近い稼働中タイマーを優先表示 (T02:45)
    int64_t best_rem = -1;
    if (now_ts > 1700000000LL) {
        for (int i = 0; i < s_state.job_count; i++) {
            const sched_edge_job_t *j = &s_state.jobs[i];
            if (j->kind == 1 && !j->fired_offline) {
                int64_t rem = j->fire_ts - now_ts;
                if (rem >= 0 && rem < 360000 && (best_rem < 0 || rem < best_rem)) {
                    best_rem = rem;
                }
            }
        }
    }
    if (best_rem >= 0) {
        int m = (int)(best_rem / 60);
        int s = (int)(best_rem % 60);
        if (m >= 100) {
            snprintf(out_text, max_len, "%dh%02d", m / 60, m % 60);
        } else {
            snprintf(out_text, max_len, "%02d:%02d", m, s);
        }
        mode = 1;
    } else if (s_state.sw_running && now_ts > 1700000000LL) {
        int64_t el = s_state.sw_acc_sec + (now_ts > s_state.sw_started_ts ? (now_ts - s_state.sw_started_ts) : 0);
        if (el < 0) el = 0;
        int m = (int)(el / 60);
        int s = (int)(el % 60);
        if (m >= 100) {
            snprintf(out_text, max_len, "%dh%02d", m / 60, m % 60);
        } else {
            snprintf(out_text, max_len, "%02d:%02d", m, s);
        }
        mode = 2;
    } else if (now_ts > 1700000000LL) {
        // 3. 24時間以内の予約アラーム／リマインダーがあれば目覚まし時計アイコン＋時刻(HH:MM)を表示
        int64_t best_alarm_ts = -1;
        for (int i = 0; i < s_state.job_count; i++) {
            const sched_edge_job_t *j = &s_state.jobs[i];
            if ((j->kind == 2 || j->kind == 3) && !j->fired_offline) {
                int64_t rem = j->fire_ts - now_ts;
                if (rem >= 0 && rem <= 86400 && (best_alarm_ts < 0 || j->fire_ts < best_alarm_ts)) {
                    best_alarm_ts = j->fire_ts;
                }
            }
        }
        if (best_alarm_ts > 0) {
            time_t tt = (time_t)best_alarm_ts;
            struct tm lt;
            localtime_r(&tt, &lt);
            snprintf(out_text, max_len, "%02d:%02d", lt.tm_hour, lt.tm_min);
            mode = 3;
        }
    }
    xSemaphoreGive(s_mux);
    return mode;
}
