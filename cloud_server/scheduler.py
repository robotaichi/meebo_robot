"""
scheduler.py — ミーボ 高堅牢タイマー・ストップウォッチ・時報・アラーム・ボイスリマインダー基盤

設計方針（絶対に「なかったこと」にしない・確実に実行する）:
1. SQLite WAL (`PRAGMA journal_mode=WAL; synchronous=FULL`) で全予定・ストップウォッチ・時報設定を即時永続化
   → サーバー再起動・PC再起動・ファーム書き換え・切断でも一切消失しない。
2. 配信成功（CoreS3 へ音声送信完了）までステータスを `fired` にしない（送信失敗・話中・一時切断時は自動リトライ＆再接続時キャッチアップ配信）。
3. 変更時・再接続時に `schedule_sync` を CoreS3 へ送信し、CoreS3 内蔵 NVS にもミラー保存。
   万一オフライン／サーバー障害時でも CoreS3 単体でチャイム＋吹き出し通知を確実実行（エッジ・フェイルセーフ）。
"""

from __future__ import annotations

import json
import logging
import math
import re
import sqlite3
import threading
import time
from dataclasses import dataclass
from datetime import datetime, timedelta
from pathlib import Path
from typing import Optional
from zoneinfo import ZoneInfo

import numpy as np

log = logging.getLogger("miibo.scheduler")

JST = ZoneInfo("Asia/Tokyo")
_DB_PATH = str(Path(__file__).parent / "scheduler.db")


@dataclass
class ScheduleCommandResult:
    handled: bool = False
    reply: str = ""
    mood: str = "normal"
    scene: str = "none"
    sync_needed: bool = False
    action: str = ""


# ── 日本語数字・時刻パーサー ──

_KANJI_DIGITS = {
    "〇": 0, "零": 0, "一": 1, "二": 2, "三": 3, "四": 4,
    "五": 5, "六": 6, "七": 7, "八": 8, "九": 9,
}
_KANJI_UNITS = {"十": 10, "百": 100}

_FULLWIDTH_TRANS = str.maketrans("０１２３４５６７８９：　", "0123456789: ")


def _kanji_to_int(s: str) -> Optional[int]:
    if not s:
        return None
    if s.isdigit():
        return int(s)
    total = 0
    cur = 0
    matched = False
    for ch in s:
        if ch in _KANJI_DIGITS:
            cur = _KANJI_DIGITS[ch]
            matched = True
        elif ch in _KANJI_UNITS:
            unit = _KANJI_UNITS[ch]
            total += (cur if cur > 0 else 1) * unit
            cur = 0
            matched = True
        else:
            return None
    if not matched:
        return None
    return total + cur


def normalize_jp_numbers(text: str) -> str:
    """全角数字や漢数字（三十分、一時半、十秒など）を算用数字へ正規化する。"""
    t = (text or "").translate(_FULLWIDTH_TRANS).strip()
    # 「一人」「一日」等の誤変換を避けるため、時間単位直前の漢数字のみ変換
    unit_pat = re.compile(r"([〇零一二三四五六七八九十百]+)(?=(?:時間|時|分間|分|秒間|秒|日後))")

    def _repl(m: re.Match) -> str:
        v = _kanji_to_int(m.group(1))
        return str(v) if v is not None else m.group(0)

    return unit_pat.sub(_repl, t)


def format_duration_ja(sec: float) -> str:
    s = max(0, int(round(sec)))
    h = s // 3600
    m = (s % 3600) // 60
    rem = s % 60
    parts = []
    if h > 0:
        parts.append(f"{h}時間")
    if m > 0:
        parts.append(f"{m}分")
    if rem > 0 or not parts:
        parts.append(f"{rem}秒")
    return "".join(parts)


def format_clock_ja(ts: int, now_dt: Optional[datetime] = None) -> str:
    dt = datetime.fromtimestamp(ts, tz=JST)
    now_dt = now_dt or datetime.now(JST)
    day_diff = (dt.date() - now_dt.date()).days
    prefix = ""
    if day_diff == 1:
        prefix = "明日の"
    elif day_diff == 2:
        prefix = "明後日の"
    elif day_diff > 2:
        prefix = f"{dt.month}月{dt.day}日の"
    if dt.minute == 0:
        return f"{prefix}{dt.hour}時"
    return f"{prefix}{dt.hour}時{dt.minute}分"


def parse_relative_duration_sec(text: str) -> Optional[int]:
    """「3分」「1分半」「10秒後」「1時間20分」「2時間半」等の相対時間を秒へ変換する。"""
    t = normalize_jp_numbers(text)
    total = 0
    matched = False

    m_h = re.search(r"(\d+)\s*時間\s*(半)?", t)
    if m_h:
        total += int(m_h.group(1)) * 3600
        if m_h.group(2):
            total += 1800
        matched = True

    m_m = re.search(r"(\d+)\s*分間?\s*(半)?", t)
    if m_m:
        total += int(m_m.group(1)) * 60
        if m_m.group(2):
            total += 30
        matched = True

    m_s = re.search(r"(\d+)\s*秒間?", t)
    if m_s:
        total += int(m_s.group(1))
        matched = True

    if not matched or total <= 0:
        return None
    # 安全上限: 7日 (604800秒)
    return min(total, 7 * 86400)


def parse_target_clock(text: str, now_dt: Optional[datetime] = None) -> Optional[tuple[int, str]]:
    """
    「7時」「朝7時30分」「夜9時半」「明日の8時」「23:15」「毎日7時」などを
    (fire_unix_ts, repeat_rule) に変換する。
    """
    t = normalize_jp_numbers(text)
    now_dt = now_dt or datetime.now(JST)

    repeat_rule = "daily" if ("毎日" in t or "まいにち" in t) else ""

    hour = None
    minute = 0

    m_jp = re.search(r"(午前|午後|朝|あさ|昼|ひる|夕方|ゆうがた|夜|よる)?\s*(\d{1,2})\s*時\s*(?:(\d{1,2})\s*分|(半))?", t)
    m_colon = re.search(r"(午前|午後|朝|あさ|昼|ひる|夕方|ゆうがた|夜|よる)?\s*(\d{1,2}):(\d{2})", t)

    if m_jp:
        merid = m_jp.group(1) or ""
        hour = int(m_jp.group(2))
        if m_jp.group(3):
            minute = int(m_jp.group(3))
        elif m_jp.group(4):
            minute = 30
    elif m_colon:
        merid = m_colon.group(1) or ""
        hour = int(m_colon.group(2))
        minute = int(m_colon.group(3))
    else:
        return None

    if hour < 0 or hour > 24 or minute < 0 or minute > 59:
        return None

    # 午前/午後・朝/夜補正
    if merid in ("午後", "昼", "ひる", "夕方", "ゆうがた", "夜", "よる"):
        if 1 <= hour <= 11:
            hour += 12
    elif merid in ("午前", "朝", "あさ"):
        if hour == 12:
            hour = 0

    if hour == 24:
        hour = 0
        extra_day = 1
    else:
        extra_day = 0

    target = now_dt.replace(hour=hour, minute=minute, second=0, microsecond=0)
    if extra_day:
        target += timedelta(days=1)

    if "明後日" in t or "あさって" in t:
        target = now_dt.replace(hour=hour, minute=minute, second=0, microsecond=0) + timedelta(days=2)
    elif "明日" in t or "あした" in t or "あす" in t:
        target = now_dt.replace(hour=hour, minute=minute, second=0, microsecond=0) + timedelta(days=1)
    elif "今日" in t or "きょう" in t:
        if target <= now_dt:
            # 「今日の7時」等で既に過ぎており 1..11 時なら 12時間後（午後）を優先チェック
            if not merid and 1 <= hour <= 11 and (target + timedelta(hours=12)) > now_dt:
                target += timedelta(hours=12)
            else:
                target += timedelta(days=1)
    else:
        if target <= now_dt:
            # 午前/午後指定がなく 1..11時で、12時間後が未来ならそちら（例: 朝10時に「3時に教えて」→15時）
            if not merid and 1 <= hour <= 11 and (target + timedelta(hours=12)) > now_dt:
                target += timedelta(hours=12)
            else:
                target += timedelta(days=1)

    return int(target.timestamp()), repeat_rule


def _extract_reminder_message(text: str) -> str:
    """
    「19時になったら薬を飲むって伝えて」「30分後に洗濯物を取り込むって教えて」
    などから、伝えるべきメッセージ本体を綺麗に抽出する。
    """
    t = normalize_jp_numbers(text).strip()
    # カギカッコがあれば最優先
    m_q = re.search(r"[「『\"']([^」』\"']{1,60})[」』\"']", t)
    if m_q:
        return m_q.group(1).strip()

    # 時刻/相対時間指定より後ろを切り出す
    patterns = [
        r"(?:になったら|に|後に|したら|たったら)\s*(.+?)(?:って|と|を)?(?:伝えて|教えて|知らせて|お知らせして|リマインドして|言って|声かけて|起こして|アラーム|タイマー)",
        r"(?:タイマー|アラーム|リマインダー)\s*(?:で|は)?\s*(.+?)(?:を|って)?(?:セット|設定|かけて|お願い)",
    ]
    for pat in patterns:
        m = re.search(pat, t)
        if m:
            cand = m.group(1).strip(" 、。！？!?　をにでへとって")
            # 単なる定型語だけならラベルなし扱い
            if cand and cand not in ("時間", "お知らせ", "タイマー", "アラーム", "リマインダー", "それ", "これ", "セット", "設定"):
                # 先頭の時刻残骸を軽く掃除
                cand = re.sub(r"^(?:明日|あした|明後日|今日|毎日)?の?(?:午前|午後|朝|昼|夕方|夜)?\d{1,2}時(?:\d{1,2}分|半)?(?:に|になったら)?", "", cand).strip(" 、。を")
                cand = re.sub(r"^(?:\d+時間)?(?:\d+分)?(?:\d+秒)?(?:半)?(?:後|したら|たったら)(?:に)?", "", cand).strip(" 、。を")
                if len(cand) >= 2:
                    return cand[:40]
    return ""


# ── 24kHz チャイム音合成（ピ・ピ・ピ・ポーン！）──

def synthesize_chime_pcm16(kind: str = "alarm", sample_rate: int = 24000) -> bytes:
    """
    聞き心地がよくハッキリ届く 24kHz PCM16 チャイム音を生成する。
    - hourly: NHK 時報風のやさしい「ポ・ポ・ポ・ポーン」
    - timer / alarm / reminder: 明るい「ピ・ピ・ピ・ポーン！」
    """
    if kind == "hourly":
        notes = [(440.0, 0.08, 0.08), (440.0, 0.08, 0.08), (440.0, 0.08, 0.08), (880.0, 0.36, 0.12)]
        amp = 0.28
    else:
        notes = [(880.0, 0.075, 0.055), (880.0, 0.075, 0.055), (880.0, 0.075, 0.055), (1760.0, 0.34, 0.10)]
        amp = 0.32

    chunks: list[np.ndarray] = []
    for freq, dur_s, gap_s in notes:
        n = int(sample_rate * dur_s)
        t = np.arange(n, dtype=np.float32) / float(sample_rate)
        # 基音 + やわらかい2倍音 + 滑らかなアタック＆自然減衰
        wave = 0.80 * np.sin(2.0 * math.pi * freq * t) + 0.20 * np.sin(2.0 * math.pi * (freq * 2.0) * t)
        env = np.exp(-t * (5.5 if dur_s > 0.2 else 8.0))
        attack = min(int(sample_rate * 0.006), n)
        if attack > 0:
            env[:attack] *= np.linspace(0.0, 1.0, attack, dtype=np.float32)
        sig = np.clip(wave * env * amp * 32767.0, -32768.0, 32767.0).astype(np.int16)
        chunks.append(sig)
        if gap_s > 0:
            chunks.append(np.zeros(int(sample_rate * gap_s), dtype=np.int16))

    return np.concatenate(chunks).tobytes()


# ── 高堅牢スケジューラ本体 (SQLite WAL) ──

class MeeboScheduler:
    def __init__(self, db_path: str = _DB_PATH):
        self.db_path = db_path
        self._lock = threading.Lock()
        self._con = sqlite3.connect(self.db_path, check_same_thread=False)
        self._con.row_factory = sqlite3.Row
        self._init_schema()

    def _init_schema(self):
        with self._lock:
            self._con.execute("PRAGMA journal_mode=WAL;")
            self._con.execute("PRAGMA synchronous=FULL;")
            self._con.executescript("""
                CREATE TABLE IF NOT EXISTS scheduled_jobs (
                    id           INTEGER PRIMARY KEY AUTOINCREMENT,
                    kind         TEXT NOT NULL,          -- timer | alarm | reminder
                    label        TEXT NOT NULL DEFAULT '',
                    fire_ts      INTEGER NOT NULL,
                    repeat_rule  TEXT NOT NULL DEFAULT '', -- '' | 'daily'
                    duration_sec INTEGER NOT NULL DEFAULT 0,
                    status       TEXT NOT NULL DEFAULT 'pending', -- pending | fired | cancelled
                    created_ts   INTEGER NOT NULL,
                    fired_ts     INTEGER DEFAULT NULL
                );
                CREATE INDEX IF NOT EXISTS idx_jobs_status_fire ON scheduled_jobs(status, fire_ts);

                CREATE TABLE IF NOT EXISTS stopwatch_state (
                    id              INTEGER PRIMARY KEY CHECK (id = 1),
                    running         INTEGER NOT NULL DEFAULT 0,
                    started_ts      REAL NOT NULL DEFAULT 0.0,
                    accumulated_sec REAL NOT NULL DEFAULT 0.0,
                    laps_json       TEXT NOT NULL DEFAULT '[]'
                );
                INSERT OR IGNORE INTO stopwatch_state (id, running, started_ts, accumulated_sec, laps_json)
                VALUES (1, 0, 0.0, 0.0, '[]');

                CREATE TABLE IF NOT EXISTS scheduler_prefs (
                    key   TEXT PRIMARY KEY,
                    value TEXT NOT NULL
                );
                INSERT OR IGNORE INTO scheduler_prefs (key, value) VALUES ('hourly_chime', '0');
                INSERT OR IGNORE INTO scheduler_prefs (key, value) VALUES ('last_hourly_key', '');
            """)
            self._con.commit()

    def close(self):
        with self._lock:
            self._con.close()

    # ── 設定 (時報など) ──

    def get_pref(self, key: str, default: str = "") -> str:
        with self._lock:
            row = self._con.execute("SELECT value FROM scheduler_prefs WHERE key=?", (key,)).fetchone()
            return str(row["value"]) if row else default

    def set_pref(self, key: str, value: str):
        with self._lock:
            self._con.execute(
                "INSERT INTO scheduler_prefs (key, value) VALUES (?, ?) "
                "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                (key, str(value)),
            )
            self._con.commit()

    def is_hourly_chime_enabled(self) -> bool:
        return self.get_pref("hourly_chime", "0") == "1"

    def set_hourly_chime(self, enabled: bool):
        self.set_pref("hourly_chime", "1" if enabled else "0")

    # ── ジョブ CRUD ──

    def add_job(self, kind: str, fire_ts: int, label: str = "", repeat_rule: str = "", duration_sec: int = 0) -> dict:
        now_ts = int(time.time())
        clean_label = (label or "").strip()[:60]
        with self._lock:
            cur = self._con.execute(
                "INSERT INTO scheduled_jobs (kind, label, fire_ts, repeat_rule, duration_sec, status, created_ts) "
                "VALUES (?, ?, ?, ?, ?, 'pending', ?)",
                (kind, clean_label, int(fire_ts), repeat_rule, int(duration_sec), now_ts),
            )
            self._con.commit()
            job_id = cur.lastrowid
        job = {
            "id": job_id,
            "kind": kind,
            "label": clean_label,
            "fire_ts": int(fire_ts),
            "repeat_rule": repeat_rule,
            "duration_sec": int(duration_sec),
            "status": "pending",
            "created_ts": now_ts,
        }
        log.info(f"Scheduled job #{job_id}: kind={kind} fire_ts={fire_ts} ({format_clock_ja(fire_ts)}) label={clean_label!r} repeat={repeat_rule!r}")
        return job

    def list_pending(self, kind: Optional[str] = None) -> list[dict]:
        with self._lock:
            if kind:
                rows = self._con.execute(
                    "SELECT * FROM scheduled_jobs WHERE status='pending' AND kind=? ORDER BY fire_ts ASC",
                    (kind,),
                ).fetchall()
            else:
                rows = self._con.execute(
                    "SELECT * FROM scheduled_jobs WHERE status='pending' ORDER BY fire_ts ASC"
                ).fetchall()
        return [dict(r) for r in rows]

    def cancel_job(self, job_id: int) -> bool:
        with self._lock:
            cur = self._con.execute(
                "UPDATE scheduled_jobs SET status='cancelled' WHERE id=? AND status='pending'",
                (int(job_id),),
            )
            self._con.commit()
            return cur.rowcount > 0

    def cancel_pending(self, kind: Optional[str] = None, keyword: str = "") -> list[dict]:
        pending = self.list_pending(kind=kind)
        targets = pending
        if keyword:
            matched = [j for j in pending if keyword in (j.get("label") or "")]
            if matched:
                targets = matched
        if not targets:
            return []
        ids = [int(j["id"]) for j in targets]
        with self._lock:
            self._con.executemany(
                "UPDATE scheduled_jobs SET status='cancelled' WHERE id=?",
                [(i,) for i in ids],
            )
            self._con.commit()
        return targets

    def get_due_jobs(self, now_ts: Optional[int] = None) -> list[dict]:
        """
        現在時刻を過ぎた未配信ジョブを返す。
        - 配信成功まで status='pending' を維持するため、送信途中で切断しても絶対に消失しない。
        - 著しく古い期限切れ（タイマー > 5分遅れ / アラーム・リマインダー > 30分遅れ）のみ自動失効し、
          daily アラームは翌日の正確な時刻へ自動ロールオーバーする。
        """
        now_ts = int(now_ts if now_ts is not None else time.time())
        due: list[dict] = []
        expired_ids: list[int] = []
        rollover_daily: list[tuple[int, int]] = []

        with self._lock:
            rows = self._con.execute(
                "SELECT * FROM scheduled_jobs WHERE status='pending' AND fire_ts <= ? ORDER BY fire_ts ASC",
                (now_ts,),
            ).fetchall()

        for r in rows:
            j = dict(r)
            delay = now_ts - int(j["fire_ts"])
            max_late = 300 if j["kind"] == "timer" else 1800
            if delay > max_late:
                if j["repeat_rule"] == "daily":
                    next_ts = self._next_daily_ts(int(j["fire_ts"]), now_ts)
                    rollover_daily.append((next_ts, int(j["id"])))
                else:
                    expired_ids.append(int(j["id"]))
            else:
                j["delay_sec"] = delay
                due.append(j)

        if expired_ids or rollover_daily:
            with self._lock:
                for jid in expired_ids:
                    self._con.execute(
                        "UPDATE scheduled_jobs SET status='fired', fired_ts=? WHERE id=?",
                        (now_ts, jid),
                    )
                for next_ts, jid in rollover_daily:
                    self._con.execute(
                        "UPDATE scheduled_jobs SET fire_ts=?, fired_ts=? WHERE id=?",
                        (next_ts, now_ts, jid),
                    )
                self._con.commit()

        return due

    @staticmethod
    def _next_daily_ts(prev_fire_ts: int, now_ts: int) -> int:
        prev_dt = datetime.fromtimestamp(prev_fire_ts, tz=JST)
        now_dt = datetime.fromtimestamp(now_ts, tz=JST)
        cand = now_dt.replace(hour=prev_dt.hour, minute=prev_dt.minute, second=0, microsecond=0)
        while int(cand.timestamp()) <= now_ts:
            cand += timedelta(days=1)
        return int(cand.timestamp())

    def mark_job_delivered(self, job_id: int, now_ts: Optional[int] = None):
        """CoreS3 への配信完了後にのみ呼ぶ。daily アラームは翌日の同時刻へ安全に繰り越す。"""
        now_ts = int(now_ts if now_ts is not None else time.time())
        with self._lock:
            row = self._con.execute("SELECT * FROM scheduled_jobs WHERE id=?", (int(job_id),)).fetchone()
            if not row:
                return
            if row["repeat_rule"] == "daily":
                next_ts = self._next_daily_ts(int(row["fire_ts"]), now_ts)
                self._con.execute(
                    "UPDATE scheduled_jobs SET fire_ts=?, fired_ts=?, status='pending' WHERE id=?",
                    (next_ts, now_ts, int(job_id)),
                )
                log.info(f"Daily job #{job_id} delivered -> next fire_ts={next_ts} ({format_clock_ja(next_ts)})")
            else:
                self._con.execute(
                    "UPDATE scheduled_jobs SET status='fired', fired_ts=? WHERE id=?",
                    (now_ts, int(job_id)),
                )
                log.info(f"Job #{job_id} marked delivered (fired)")
            self._con.commit()

    def build_announcement_text(self, job: dict, user_name: str = "たいち") -> str:
        kind = job.get("kind", "timer")
        label = (job.get("label") or "").strip()
        delay = int(job.get("delay_sec", 0) or 0)
        late_prefix = "少し遅れちゃったけど、" if delay >= 20 else ""

        if kind == "timer":
            dur = format_duration_ja(job.get("duration_sec", 0)) if job.get("duration_sec") else ""
            if label:
                return f"{late_prefix}{user_name}、{label}のタイマーの時間だよ！"
            if dur:
                return f"{late_prefix}{user_name}、{dur}タイマーの時間だよ！"
            return f"{late_prefix}{user_name}、タイマーの時間だよ！"

        if kind == "reminder":
            if label:
                return f"{late_prefix}{user_name}、時間だよ！「{label}」を忘れないでね！"
            return f"{late_prefix}{user_name}、お知らせの時間だよ！"

        # alarm
        dt = datetime.fromtimestamp(int(job["fire_ts"]), tz=JST)
        hm = f"{dt.hour}時" if dt.minute == 0 else f"{dt.hour}時{dt.minute}分"
        if label:
            return f"{late_prefix}{user_name}、{hm}になったよ！{label}の時間だよ！"
        if 5 <= dt.hour <= 10:
            return f"{late_prefix}おはよう、{user_name}！{hm}のアラームだよ！"
        return f"{late_prefix}{user_name}、{hm}になったよ！アラームの時間だよ！"

    # ── 時報チェック ──

    def check_hourly_chime(self, now_ts: Optional[int] = None, sleeping: bool = False) -> Optional[tuple[str, str]]:
        """
        時報が有効かつ毎正時 (:00:00〜:00:15) で未通知なら (chime_key, 読み上げ文) を返す。
        おやすみモード中および深夜 (0時〜6時) は自動で静かにスキップ。
        """
        if sleeping or not self.is_hourly_chime_enabled():
            return None
        now_dt = datetime.fromtimestamp(now_ts if now_ts is not None else time.time(), tz=JST)
        if now_dt.minute != 0 or now_dt.second > 15:
            return None
        if now_dt.hour < 7 or now_dt.hour > 23:
            return None
        key = now_dt.strftime("%Y-%m-%d %H")
        if self.get_pref("last_hourly_key", "") == key:
            return None
        return key, f"{now_dt.hour}時になったよ！"

    def mark_hourly_chime_delivered(self, chime_key: str):
        self.set_pref("last_hourly_key", chime_key)

    # ── ストップウォッチ ──

    def get_stopwatch(self) -> dict:
        with self._lock:
            row = self._con.execute("SELECT * FROM stopwatch_state WHERE id=1").fetchone()
        running = bool(row["running"])
        started_ts = float(row["started_ts"])
        acc = float(row["accumulated_sec"])
        elapsed = acc + (max(0.0, time.time() - started_ts) if running else 0.0)
        try:
            laps = json.loads(row["laps_json"] or "[]")
        except Exception:
            laps = []
        return {
            "running": running,
            "started_ts": started_ts,
            "accumulated_sec": acc,
            "elapsed_sec": elapsed,
            "laps": laps,
        }

    def stopwatch_start(self) -> dict:
        sw = self.get_stopwatch()
        if not sw["running"]:
            now = time.time()
            with self._lock:
                self._con.execute(
                    "UPDATE stopwatch_state SET running=1, started_ts=? WHERE id=1",
                    (now,),
                )
                self._con.commit()
        return self.get_stopwatch()

    def stopwatch_stop(self) -> dict:
        sw = self.get_stopwatch()
        if sw["running"]:
            elapsed = sw["elapsed_sec"]
            with self._lock:
                self._con.execute(
                    "UPDATE stopwatch_state SET running=0, started_ts=0.0, accumulated_sec=? WHERE id=1",
                    (elapsed,),
                )
                self._con.commit()
        return self.get_stopwatch()

    def stopwatch_reset(self) -> dict:
        with self._lock:
            self._con.execute(
                "UPDATE stopwatch_state SET running=0, started_ts=0.0, accumulated_sec=0.0, laps_json='[]' WHERE id=1"
            )
            self._con.commit()
        return self.get_stopwatch()

    def stopwatch_lap(self) -> tuple[float, int]:
        sw = self.get_stopwatch()
        laps = list(sw["laps"])
        laps.append(round(sw["elapsed_sec"], 1))
        with self._lock:
            self._con.execute(
                "UPDATE stopwatch_state SET laps_json=? WHERE id=1",
                (json.dumps(laps[-20:]),),
            )
            self._con.commit()
        return sw["elapsed_sec"], len(laps)

    # ── CoreS3 NVS エッジ同期用ペイロード ──

    def get_sync_payload(self) -> dict:
        pending = self.list_pending()[:16]
        sw = self.get_stopwatch()
        compact_jobs = [
            {
                "id": int(j["id"]),
                "kind": j["kind"],
                "fire_ts": int(j["fire_ts"]),
                "label": (j.get("label") or "")[:40],
                "repeat": j.get("repeat_rule") or "",
            }
            for j in pending
        ]
        return {
            "type": "schedule_sync",
            "unix_ts": int(time.time()),
            "hourly_chime": self.is_hourly_chime_enabled(),
            "jobs": compact_jobs,
            "stopwatch": {
                "running": sw["running"],
                "started_ts": int(sw["started_ts"]),
                "accumulated_sec": int(sw["accumulated_sec"]),
            },
        }

    # ── 音声コマンド解析＆実行 ──

    def handle_voice_command(self, transcript: str, user_name: str = "たいち") -> ScheduleCommandResult:
        raw = (transcript or "").strip()
        if not raw:
            return ScheduleCommandResult(handled=False)

        t = normalize_jp_numbers(raw)
        now_dt = datetime.now(JST)
        now_ts = int(now_dt.timestamp())

        # ── 1. 時報 (ON / OFF / 確認) ──
        if "時報" in t or "じほう" in t:
            if any(k in t for k in ("オフ", "OFF", "off", "止め", "やめ", "消して", "切って", "無効", "解除", "いらない")):
                self.set_hourly_chime(False)
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"わかったよ、{user_name}！時報をオフにしたよ！",
                    mood="normal",
                    sync_needed=True,
                    action="hourly_off",
                )
            if any(k in t for k in ("オン", "ON", "on", "つけ", "点け", "有効", "鳴らして", "お願い", "して", "開始")):
                self.set_hourly_chime(True)
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"了解だよ、{user_name}！時報をオンにしたよ！朝7時から夜11時まで毎正時にお知らせするね！",
                    mood="happy",
                    sync_needed=True,
                    action="hourly_on",
                )
            st = "オン" if self.is_hourly_chime_enabled() else "オフ"
            return ScheduleCommandResult(
                handled=True,
                reply=f"いま時報は{st}になってるよ！",
                mood="normal",
                action="hourly_status",
            )

        # ── 2. ストップウォッチ ──
        if "ストップウォッチ" in t or "計測" in t or "タイムを測" in t or "時間を測" in t:
            if any(k in t for k in ("リセット", "クリア", "ゼロ", "0に")):
                self.stopwatch_reset()
                return ScheduleCommandResult(
                    handled=True,
                    reply="ストップウォッチをリセットしたよ！",
                    mood="normal",
                    sync_needed=True,
                    action="sw_reset",
                )
            if any(k in t for k in ("止め", "とめ", "ストップ", "終了", "終わり")) and not any(k in t for k in ("スタート", "開始", "始め")):
                sw = self.stopwatch_stop()
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"ストップ！記録は{format_duration_ja(sw['elapsed_sec'])}だったよ！",
                    mood="happy",
                    sync_needed=True,
                    action="sw_stop",
                )
            if any(k in t for k in ("ラップ", "途中", "いま何", "今何", "経過", "何秒", "何分")):
                sw = self.get_stopwatch()
                if "ラップ" in t and sw["running"]:
                    el, idx = self.stopwatch_lap()
                    return ScheduleCommandResult(
                        handled=True,
                        reply=f"ラップ{idx}、{format_duration_ja(el)}だよ！計測は続けてるよ！",
                        mood="normal",
                        action="sw_lap",
                    )
                st_str = "計測中" if sw["running"] else "停止中"
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"ストップウォッチは{st_str}で、いま{format_duration_ja(sw['elapsed_sec'])}だよ！",
                    mood="normal",
                    action="sw_status",
                )
            if any(k in t for k in ("スタート", "開始", "始め", "測って", "はかって", "オン")):
                self.stopwatch_reset()
                self.stopwatch_start()
                return ScheduleCommandResult(
                    handled=True,
                    reply="ストップウォッチ、スタートだよ！",
                    mood="happy",
                    sync_needed=True,
                    action="sw_start",
                )

        # ストップウォッチ稼働中の短縮コマンド（「ラップ」「ストップウォッチじゃなくて単に『今何秒？』」）
        sw_cur = self.get_stopwatch()
        if sw_cur["running"]:
            if re.fullmatch(r"(?:ラップ|ラップタイム)[！!。]?", t):
                el, idx = self.stopwatch_lap()
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"ラップ{idx}、{format_duration_ja(el)}だよ！",
                    mood="normal",
                    action="sw_lap",
                )
            if any(k in t for k in ("計測止め", "計測終了", "計測ストップ")):
                sw = self.stopwatch_stop()
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"ストップ！記録は{format_duration_ja(sw['elapsed_sec'])}だったよ！",
                    mood="happy",
                    sync_needed=True,
                    action="sw_stop",
                )

        # ── 3. タイマー / アラーム / リマインダーのキャンセル・削除 ──
        cancel_words = ("キャンセル", "止め", "とめ", "解除", "消して", "削除", "取り消", "やめ")
        if any(k in t for k in cancel_words):
            if "タイマー" in t:
                removed = self.cancel_pending(kind="timer")
                if removed:
                    return ScheduleCommandResult(
                        handled=True,
                        reply=f"タイマーを{len(removed)}件キャンセルしたよ！",
                        mood="normal",
                        sync_needed=True,
                        action="cancel_timer",
                    )
                return ScheduleCommandResult(
                    handled=True,
                    reply="いま動いてるタイマーはないよ！",
                    mood="normal",
                    action="cancel_timer_none",
                )
            if "アラーム" in t or "目覚まし" in t:
                removed = self.cancel_pending(kind="alarm")
                if removed:
                    return ScheduleCommandResult(
                        handled=True,
                        reply=f"アラームを{len(removed)}件キャンセルしたよ！",
                        mood="normal",
                        sync_needed=True,
                        action="cancel_alarm",
                    )
                return ScheduleCommandResult(
                    handled=True,
                    reply="いま設定されてるアラームはないよ！",
                    mood="normal",
                    action="cancel_alarm_none",
                )
            if "リマインダー" in t or "お知らせ" in t or "通知" in t:
                removed = self.cancel_pending(kind="reminder")
                if removed:
                    return ScheduleCommandResult(
                        handled=True,
                        reply=f"お知らせリマインダーを{len(removed)}件キャンセルしたよ！",
                        mood="normal",
                        sync_needed=True,
                        action="cancel_reminder",
                    )
                return ScheduleCommandResult(
                    handled=True,
                    reply="いま登録されてるお知らせリマインダーはないよ！",
                    mood="normal",
                    action="cancel_reminder_none",
                )

        # ── 4. 残り時間・設定一覧の確認 ──
        if any(k in t for k in ("あと何分", "あと何秒", "残り時間", "タイマー確認", "タイマーいくつ", "タイマー残")):
            timers = self.list_pending(kind="timer")
            if not timers:
                return ScheduleCommandResult(
                    handled=True,
                    reply="いま動いてるタイマーはないよ！",
                    mood="normal",
                    action="list_timer_none",
                )
            parts = []
            for j in timers[:3]:
                rem = max(0, int(j["fire_ts"]) - now_ts)
                lbl = f"{j['label']}が" if j.get("label") else ""
                parts.append(f"{lbl}あと{format_duration_ja(rem)}")
            return ScheduleCommandResult(
                handled=True,
                reply=f"タイマーは{'、'.join(parts)}だよ！",
                mood="normal",
                action="list_timer",
            )

        if (
            any(k in t for k in ("アラーム確認", "アラーム一覧", "アラーム何時", "アラームある", "リマインダー確認", "リマインダー一覧", "設定した予定", "お知らせ確認", "お知らせ一覧"))
            or (any(k in t for k in ("アラーム", "リマインダー")) and any(k in t for k in ("確認", "一覧", "教えて", "ある？", "あるか", "何時")))
        ) and not parse_target_clock(t, now_dt) and not parse_relative_duration_sec(t):
            pending = self.list_pending()
            if not pending:
                ch = "時報だけはオンになってるよ！" if self.is_hourly_chime_enabled() else ""
                return ScheduleCommandResult(
                    handled=True,
                    reply=f"いま登録されてるタイマーやアラームはないよ！{ch}",
                    mood="normal",
                    action="list_all_none",
                )
            descs = []
            for j in pending[:4]:
                if j["kind"] == "timer":
                    rem = max(0, int(j["fire_ts"]) - now_ts)
                    descs.append(f"あと{format_duration_ja(rem)}のタイマー")
                else:
                    tm = format_clock_ja(int(j["fire_ts"]), now_dt)
                    rep = "毎日" if j.get("repeat_rule") == "daily" else ""
                    lbl = f"「{j['label']}」" if j.get("label") else ("アラーム" if j["kind"] == "alarm" else "お知らせ")
                    descs.append(f"{rep}{tm}の{lbl}")
            return ScheduleCommandResult(
                handled=True,
                reply=f"いま登録されてるのは、{'と、'.join(descs)}だよ！",
                mood="normal",
                action="list_all",
            )

        # ── 5. 相対時間トリガー（タイマー / ◯分後に〜って伝えて）──
        rel_sec = parse_relative_duration_sec(t)
        has_rel_intent = (
            "タイマー" in t
            or "後" in t
            or "たったら" in t
            or "経ったら" in t
            or "したら" in t
        )
        has_notify_verb = any(
            k in t for k in ("タイマー", "セット", "設定", "かけて", "教えて", "知らせて", "伝えて", "お知らせ", "鳴らして", "起こして", "リマインド", "お願い")
        )
        if rel_sec is not None and has_rel_intent and has_notify_verb:
            fire_ts = now_ts + rel_sec
            label = _extract_reminder_message(raw)
            kind = "reminder" if (label and "タイマー" not in t) else "timer"
            self.add_job(kind=kind, fire_ts=fire_ts, label=label, duration_sec=rel_sec)
            dur_str = format_duration_ja(rel_sec)
            clk_str = format_clock_ja(fire_ts, now_dt)
            if kind == "reminder":
                reply = f"了解だよ、{user_name}！{dur_str}後（{clk_str}）に「{label}」ってしっかり伝えるね！"
            elif label:
                reply = f"了解だよ、{user_name}！{label}の{dur_str}タイマーをセットしたよ！"
            else:
                reply = f"了解だよ、{user_name}！{dur_str}タイマーをセットしたよ！"
            return ScheduleCommandResult(
                handled=True,
                reply=reply,
                mood="happy",
                sync_needed=True,
                action=f"add_{kind}",
            )

        # ── 6. 指定時刻トリガー（アラーム / 設定時刻お知らせ / ボイスメモ的リマインダー）──
        clk_parsed = parse_target_clock(t, now_dt)
        has_sched_intent = any(
            k in t for k in (
                "アラーム", "目覚まし", "起こして", "おこして", "リマインダー", "リマインド",
                "になったら", "伝えて", "つたえて", "知らせて", "しらせて", "お知らせ", "教えて", "声かけて", "鳴らして",
            )
        )
        # 「今何時？」等の時刻質問を誤検出しないため、必ず時刻数字がパースでき＋通知意図があること
        if clk_parsed is not None and has_sched_intent:
            fire_ts, repeat_rule = clk_parsed
            label = _extract_reminder_message(raw)
            is_alarm_word = any(k in t for k in ("アラーム", "目覚まし", "起こして", "おこして"))
            kind = "reminder" if (label and not is_alarm_word) else "alarm"
            self.add_job(kind=kind, fire_ts=fire_ts, label=label, repeat_rule=repeat_rule)
            tm_str = format_clock_ja(fire_ts, now_dt)
            rep_str = "毎日" if repeat_rule == "daily" else ""
            if kind == "reminder":
                reply = f"了解だよ、{user_name}！{rep_str}{tm_str}になったら「{label}」ってしっかり伝えるね！"
            elif label:
                reply = f"了解だよ、{user_name}！{rep_str}{tm_str}に「{label}」のアラームをセットしたよ！"
            else:
                reply = f"了解だよ、{user_name}！{rep_str}{tm_str}にアラームをセットしたよ！"
            return ScheduleCommandResult(
                handled=True,
                reply=reply,
                mood="happy",
                sync_needed=True,
                action=f"add_{kind}",
            )

        return ScheduleCommandResult(handled=False)


scheduler = MeeboScheduler()
