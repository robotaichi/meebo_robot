import json
import logging
import os
import re
import threading
import time
from datetime import datetime
from pathlib import Path
from typing import Any
import httpx

log = logging.getLogger("miibo.sheets")

_BASE = Path(__file__).parent
_CFG_FILE = _BASE / ".sheets_config.json"
_MEMO_STATE_FILE = _BASE / ".memo_local_state.json"
_GAS_CODE_FILE = _BASE / "gas" / "Code.gs"

SPREADSHEET_ID = "1ssDS12qmJWC34CsJGQSWCH1LSwMWI2H17ieHqJZG0kA"
SPREADSHEET_URL = f"https://docs.google.com/spreadsheets/d/{SPREADSHEET_ID}/edit?usp=sharing"


def _is_meebo_role(role: str) -> bool:
    return str(role or "").strip().lower() in ("meebo", "assistant", "ミーボ")


class SheetsMemory:
    """
    Google スプレッドシートと会話履歴・記憶メモ・設定・ステータス・リモコン・言い間違い辞書を
    双方向同期する統合マネージャ（会話時はインメモリキャッシュから 0ms 参照）。
    """

    def __init__(self):
        self._lock = threading.Lock()
        self._client = httpx.Client(timeout=15.0, follow_redirects=True)
        self.webapp_url: str = ""
        self.spreadsheet_name: str = ""
        self.gas_version: int = 1
        self.last_sync_ts: float = 0.0
        self.last_status_push_ts: float = 0.0
        self._last_status_sig: str = ""
        self.last_error: str = ""
        self.connected: bool = False

        # インメモリキャッシュ (会話時に 0ms で参照)
        self._history: list[dict] = []      # [{"timestamp", "session_id", "role", "content"}]
        self._memos: list[dict] = []        # [{"updated_at", "category", "content"}]
        self._settings: dict[str, Any] = {}
        self._corrections: list[tuple[str, str]] = []
        self._pending_commands: list[dict] = []
        self._songs: list[dict] = []
        # ローカル永続オーバーライド (GAS v2 でも修正・削除が同期で復活しないよう保護)
        self._deleted_contents: set[str] = set()
        self._local_overrides: dict[str, dict] = {}

        self._load_config()
        self._load_local_memo_state()

    def _load_local_memo_state(self):
        if not _MEMO_STATE_FILE.exists():
            return
        try:
            d = json.loads(_MEMO_STATE_FILE.read_text(encoding="utf-8"))
            self._deleted_contents = set(d.get("deleted") or [])
            self._local_overrides = dict(d.get("overrides") or {})
        except Exception as e:
            log.warning(f"Failed to load .memo_local_state.json: {e}")

    def _save_local_memo_state_locked(self):
        try:
            _MEMO_STATE_FILE.write_text(
                json.dumps(
                    {"deleted": sorted(self._deleted_contents), "overrides": self._local_overrides},
                    ensure_ascii=False,
                    indent=2,
                ),
                encoding="utf-8",
            )
            os.chmod(_MEMO_STATE_FILE, 0o600)
        except Exception as e:
            log.warning(f"Failed to save .memo_local_state.json: {e}")

    def _apply_local_memo_filters_locked(self, raw_memos: list[dict]) -> list[dict]:
        out: list[dict] = []
        seen: set[str] = set()
        for m in raw_memos:
            c = str(m.get("content", "")).strip()
            if not c or "ここにミーボに覚えておいてほしいこと" in c:
                continue
            if c in self._deleted_contents:
                continue
            if c in self._local_overrides:
                ov = self._local_overrides[c]
                c2 = str(ov.get("content", "")).strip()
                if not c2 or c2 in self._deleted_contents:
                    continue
                if c2 not in seen:
                    seen.add(c2)
                    out.append({
                        "updated_at": ov.get("updated_at", m.get("updated_at", "")),
                        "category": ov.get("category", m.get("category", "メモ")),
                        "content": c2,
                    })
                continue
            if c not in seen:
                seen.add(c)
                out.append({
                    "updated_at": str(m.get("updated_at", "")),
                    "category": str(m.get("category", "メモ") or "メモ"),
                    "content": c,
                })
        return out

    def _load_config(self):
        env_url = os.environ.get("MEEBO_SHEETS_WEBAPP_URL", "").strip()
        if env_url:
            self.webapp_url = env_url
            return
        if _CFG_FILE.exists():
            try:
                data = json.loads(_CFG_FILE.read_text(encoding="utf-8"))
                self.webapp_url = str(data.get("webapp_url", "")).strip()
            except Exception as e:
                log.warning(f"Failed to read .sheets_config.json: {e}")

    def set_webapp_url(self, url: str) -> dict:
        url = url.strip()
        with self._lock:
            self.webapp_url = url
            _CFG_FILE.write_text(
                json.dumps({"webapp_url": url, "spreadsheet_id": SPREADSHEET_ID}, ensure_ascii=False, indent=2),
                encoding="utf-8",
            )
            os.chmod(_CFG_FILE, 0o600)
        if not url:
            self.connected = False
            self.last_error = ""
            return {"ok": True, "connected": False}
        return self.sync_from_sheet()

    def get_gas_code(self) -> str:
        if _GAS_CODE_FILE.exists():
            return _GAS_CODE_FILE.read_text(encoding="utf-8")
        return ""

    def get_status(self) -> dict:
        with self._lock:
            return {
                "spreadsheet_url": SPREADSHEET_URL,
                "spreadsheet_id": SPREADSHEET_ID,
                "configured": bool(self.webapp_url),
                "connected": self.connected,
                "gas_version": self.gas_version,
                "spreadsheet_name": self.spreadsheet_name,
                "history_count": len(self._history),
                "memo_count": len(self._memos),
                "dict_count": len(self._corrections),
                "last_sync_ts": self.last_sync_ts,
                "last_error": self.last_error,
            }

    def get_settings(self) -> dict[str, Any]:
        with self._lock:
            return dict(self._settings)

    def get_corrections(self) -> list[tuple[str, str]]:
        with self._lock:
            return list(self._corrections)

    def get_songs(self) -> list[dict]:
        with self._lock:
            return list(self._songs)

    def get_memos(self) -> list[dict]:
        """現在有効な記憶メモ一覧を返す (サンプル行・削除済み行を除外)。"""
        with self._lock:
            return self._apply_local_memo_filters_locked(self._memos)

    def pop_pending_commands(self) -> list[dict]:
        with self._lock:
            cmds = list(self._pending_commands)
            self._pending_commands.clear()
            return cmds

    def sync_from_sheet(self) -> dict:
        """スプレッドシートから履歴・メモ・設定・言い間違い辞書・リモコンコマンドを一括取得する。"""
        url = self.webapp_url
        if not url:
            return {"ok": False, "error": "Web App URL が未設定です"}
        try:
            r = self._client.get(url, params={"action": "context", "limit": 200}, timeout=12.0)
            r.raise_for_status()
            data = r.json()
            if not data.get("ok"):
                err = str(data.get("error", "unknown error"))
                with self._lock:
                    self.connected = False
                    self.last_error = err
                return {"ok": False, "error": err}

            raw_corr = data.get("corrections") or []
            corr_pairs = [(str(p[0]), str(p[1])) for p in raw_corr if isinstance(p, (list, tuple)) and len(p) >= 2]

            with self._lock:
                self._history = data.get("history", [])
                self._memos = self._apply_local_memo_filters_locked(data.get("memos", []))
                self._settings = data.get("settings") or {}
                self._corrections = corr_pairs
                self._pending_commands = data.get("commands") or []
                self._songs = data.get("songs") or []
                self.gas_version = int(data.get("version", 1) or 1)
                self.spreadsheet_name = data.get("spreadsheet_name", "")
                self.connected = True
                self.last_sync_ts = time.time()
                self.last_error = ""
            log.info(
                f"Sheets synced ({self.spreadsheet_name} GASv{self.gas_version}): "
                f"history={len(self._history)}, memos={len(self._memos)}, "
                f"settings={len(self._settings)}, dict={len(self._corrections)}, cmds={len(self._pending_commands)}"
            )
            return {
                "ok": True,
                "connected": True,
                "gas_version": self.gas_version,
                "spreadsheet_name": self.spreadsheet_name,
                "history_count": len(self._history),
                "memo_count": len(self._memos),
                "settings": dict(self._settings),
                "corrections": corr_pairs,
                "commands": list(self._pending_commands),
            }
        except Exception as e:
            err = str(e)
            with self._lock:
                self.connected = False
                self.last_error = err
            log.warning(f"Sheets sync failed: {err}")
            return {"ok": False, "error": err}

    def push_status(self, items: list[tuple[str, str]], force: bool = False) -> bool:
        """「ステータス」シートへ最新のサーバー＆CoreS3状態を書き込む (GAS v2 対応時のみ実行)。"""
        if not self.webapp_url or self.gas_version < 2:
            return False
        sig = json.dumps(items, ensure_ascii=False)
        now = time.time()
        if not force and sig == self._last_status_sig and (now - self.last_status_push_ts) < 60.0:
            return True
        try:
            r = self._client.post(
                self.webapp_url,
                json={
                    "action": "update_status",
                    "items": [[k, v] for k, v in items],
                    "timestamp": datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
                },
                timeout=10.0,
            )
            if r.json().get("ok"):
                self._last_status_sig = sig
                self.last_status_push_ts = now
                return True
        except Exception as e:
            log.debug(f"Sheets push_status skipped: {e}")
        return False

    def ack_commands(self, results: list[dict]) -> bool:
        """実行済みのリモコンコマンドをスプレッドシート上で「完了」に更新する。"""
        if not self.webapp_url or not results or self.gas_version < 2:
            return False
        try:
            r = self._client.post(
                self.webapp_url,
                json={
                    "action": "ack_commands",
                    "results": results,
                    "timestamp": datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
                },
                timeout=10.0,
            )
            return bool(r.json().get("ok"))
        except Exception as e:
            log.warning(f"Sheets ack_commands failed: {e}")
            return False

    def append_turn(self, session_id: int, user_text: str, meebo_text: str, speaker_name: str = "user"):
        """1往復の会話をキャッシュとスプレッドシートへ追記する（発話者は話者名 / meebo）。"""
        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        user_role = (speaker_name or "user").strip()
        rows = [
            {"timestamp": now_str, "session_id": str(session_id), "role": user_role, "content": user_text},
            {"timestamp": now_str, "session_id": str(session_id), "role": "meebo", "content": meebo_text},
        ]
        with self._lock:
            self._history.extend(rows)
            if len(self._history) > 300:
                self._history = self._history[-300:]

        if not self.webapp_url:
            return
        try:
            r = self._client.post(
                self.webapp_url,
                json={"action": "append_chat", "rows": rows},
                timeout=12.0,
            )
            data = r.json()
            if data.get("ok"):
                with self._lock:
                    self.connected = True
                    self.last_error = ""
            else:
                log.warning(f"Sheets append error: {data}")
        except Exception as e:
            log.warning(f"Sheets append failed: {e}")

    def add_memo(self, category: str, content: str) -> bool:
        content = (content or "").strip()
        category = (category or "メモ").strip()
        if not content:
            return False
        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        with self._lock:
            self._deleted_contents.discard(content)
            # 重複登録を防止
            if not any(m.get("content", "").strip() == content for m in self._memos):
                self._memos.append({"updated_at": now_str, "category": category, "content": content})
            self._save_local_memo_state_locked()
        if not self.webapp_url:
            return True
        try:
            r = self._client.post(
                self.webapp_url,
                json={"action": "add_memo", "category": category, "content": content, "timestamp": now_str},
                timeout=10.0,
            )
            ok = bool(r.json().get("ok"))
            log.info(f"Sheets add_memo [{category}] {content!r} -> ok={ok}")
            return ok
        except Exception as e:
            log.warning(f"Sheets add_memo failed: {e}")
            return False

    def update_memo(self, old_content: str, new_category: str, new_content: str) -> dict:
        """記憶メモを修正する (GAS v3 は直接上書き、GAS v2 は旧行をローカル除外＋新行を追記)。"""
        old_content = (old_content or "").strip()
        new_content = (new_content or "").strip()
        new_category = (new_category or "メモ").strip()
        if not new_content:
            return {"ok": False, "sheet_synced": False}
        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        with self._lock:
            self._deleted_contents.discard(new_content)
            replaced = False
            for m in self._memos:
                if m.get("content", "").strip() == old_content:
                    m["updated_at"] = now_str
                    m["category"] = new_category
                    m["content"] = new_content
                    replaced = True
                    break
            if not replaced:
                self._memos.append({"updated_at": now_str, "category": new_category, "content": new_content})
            if old_content and old_content != new_content:
                self._local_overrides[old_content] = {
                    "updated_at": now_str,
                    "category": new_category,
                    "content": new_content,
                }
            self._save_local_memo_state_locked()

        if not self.webapp_url:
            return {"ok": True, "sheet_synced": False}
        try:
            r = self._client.post(
                self.webapp_url,
                json={
                    "action": "update_memo",
                    "old_content": old_content,
                    "category": new_category,
                    "content": new_content,
                    "timestamp": now_str,
                },
                timeout=10.0,
            )
            data = r.json()
            if data.get("ok"):
                with self._lock:
                    self._local_overrides.pop(old_content, None)
                    self._save_local_memo_state_locked()
                log.info(f"Sheets update_memo {old_content!r} -> [{new_category}] {new_content!r} (GAS v3)")
                return {"ok": True, "sheet_synced": True, "gas_v3": True}
            # GAS v2 の場合: 旧行をローカル非表示にしたまま新行をシートへ追記して確実に永続化
            r2 = self._client.post(
                self.webapp_url,
                json={"action": "add_memo", "category": new_category, "content": new_content, "timestamp": now_str},
                timeout=10.0,
            )
            with self._lock:
                if old_content and old_content != new_content:
                    self._deleted_contents.add(old_content)
                    self._local_overrides.pop(old_content, None)
                    self._save_local_memo_state_locked()
            log.info(f"Sheets update_memo fallback via add_memo (GAS v2): {new_content!r}")
            return {"ok": True, "sheet_synced": bool(r2.json().get("ok")), "gas_v3": False}
        except Exception as e:
            log.warning(f"Sheets update_memo failed: {e}")
            return {"ok": True, "sheet_synced": False}

    def delete_memo(self, target_content: str) -> dict:
        """記憶メモを削除する (ローカル即削除＋復活防止トムストーン＋GAS v3 シート行削除)。"""
        target_content = (target_content or "").strip()
        if not target_content:
            return {"ok": False, "sheet_synced": False}
        with self._lock:
            self._memos = [m for m in self._memos if m.get("content", "").strip() != target_content]
            self._deleted_contents.add(target_content)
            self._local_overrides.pop(target_content, None)
            self._save_local_memo_state_locked()

        if not self.webapp_url:
            return {"ok": True, "sheet_synced": False}
        try:
            r = self._client.post(
                self.webapp_url,
                json={"action": "delete_memo", "target_content": target_content},
                timeout=10.0,
            )
            data = r.json()
            if data.get("ok"):
                log.info(f"Sheets delete_memo {target_content!r} -> deleted={data.get('deleted')} (GAS v3)")
                return {"ok": True, "sheet_synced": True, "gas_v3": True}
            log.info(f"Sheets delete_memo local-only (GAS v2): {target_content!r}")
            return {"ok": True, "sheet_synced": False, "gas_v3": False}
        except Exception as e:
            log.warning(f"Sheets delete_memo failed: {e}")
            return {"ok": True, "sheet_synced": False}

    @staticmethod
    def _extract_memo_subject_value(content: str) -> tuple[str, str]:
        """記憶メモ文字列（例: '彼女の名前はななえ'）を (主題, 値) に分解する。"""
        c = (content or "").strip()
        for sep in ("は", "：", ":"):
            idx = c.find(sep)
            if 1 <= idx < len(c) - 1:
                subj = c[:idx].strip()
                val = c[idx + 1 :].strip().rstrip("。！!だよです")
                if subj and val:
                    return subj, val
        return "", ""

    @classmethod
    def _memo_topic_tokens(cls, subj: str) -> list[str]:
        """主題から照合用トークンを抽出（例: 'たいちと彼女の付き合い記念日' -> ['彼女','付き合い','記念日']）。"""
        s = re.sub(r"^(僕の|私の|俺の|たいちの|たいちと)", "", subj).strip()
        toks = [t for t in re.findall(r"[一-龯ァ-ヾA-Za-z0-9]{2,}|[ぁ-ん]{3,}", s) if len(t) >= 2]
        if not toks and len(s) >= 2:
            toks = [s]
        return toks

    @classmethod
    def _is_stale_against_memos(cls, text: str, memos: list[dict]) -> bool:
        """
        過去の会話1行が、最新の「記憶メモ」と矛盾・古い記憶/聞き間違いを含んでいるか判定する。
        - 記憶登録時の過去発話（「覚えておいて」「しっかり覚えたよ」等）で、現在のメモ値と一致しないもの
        - 記憶メモの主題（例: '彼女' + '名前'）に触れているのに、最新のメモ値（例: 'ななえ'）を含まないもの
        """
        t = (text or "").strip()
        if not t or not memos:
            return False

        # 記憶登録・更新・削除の過去ログは、最新メモそのものが別枠で入るので常に古い誤認識ノイズになりやすい
        is_memo_meta = any(k in t for k in ("しっかり覚えたよ", "書き換えたよ", "忘れたよ", "覚えておいて", "記憶して"))
        active_contents = [m.get("content", "").strip() for m in memos if m.get("content", "").strip()]

        if is_memo_meta:
            # 現在の有効メモ文字列を完全一致で含まない登録ログは除外（例: 「彼女の名前はナナ」をしっかり覚えたよ！）
            if not any(c in t for c in active_contents):
                return True

        for m in memos:
            c = m.get("content", "").strip()
            if not c or "ここにミーボに覚えておいてほしいこと" in c:
                continue
            subj, val = cls._extract_memo_subject_value(c)
            if not subj or not val:
                continue
            toks = cls._memo_topic_tokens(subj)
            if not toks:
                continue
            # 主題の主要トークンがすべて含まれる（または2語以上一致）のに、最新値が含まれない過去発話は古い記憶として除外！
            hit_cnt = sum(1 for tok in toks if tok in t)
            subj_matched = (hit_cnt == len(toks)) or (len(toks) >= 2 and hit_cnt >= 2)
            if subj_matched and (val not in t):
                return True
        return False

    def get_memo_lines(self) -> list[str]:
        """最新の有効な記憶メモ一覧をプロンプト用文字列リストで返す（最大30件）。"""
        with self._lock:
            memos = self._apply_local_memo_filters_locked(self._memos)
        lines: list[str] = []
        for m in memos[-30:]:
            c = m.get("content", "").strip()
            if c and "ここにミーボに覚えておいてほしいこと" not in c:
                cat = m.get("category", "メモ")
                lines.append(f"[{cat}] {c}")
        return lines

    def filter_stale_texts(self, texts: list[str]) -> list[str]:
        """ChromaDB 等の過去テキスト一覧から、最新の記憶メモと矛盾する古い発話を除外する。"""
        with self._lock:
            memos = self._apply_local_memo_filters_locked(self._memos)
        if not memos:
            return list(texts)
        return [t for t in texts if not self._is_stale_against_memos(t, memos)]

    def filter_stale_messages(self, msgs: list[dict]) -> list[dict]:
        """直近会話履歴 (role/content dict) から、最新の記憶メモと矛盾する古いやり取りを除外する。"""
        with self._lock:
            memos = self._apply_local_memo_filters_locked(self._memos)
        if not memos:
            return list(msgs)
        out: list[dict] = []
        for msg in msgs:
            content = str(msg.get("content", ""))
            if self._is_stale_against_memos(content, memos):
                continue
            out.append(msg)
        return out

    def build_split_context(self, query: str, max_recent: int = 8, max_related: int = 4) -> tuple[list[str], list[str], list[dict]]:
        """
        スプレッドシートキャッシュから LLM 用に明確に分離した3系統を返す:
        1. pinned_memos : 【最優先・最新の確定記憶】記憶メモシートの全有効行
        2. past_related : 過去会話からの関連発話（最新記憶メモと矛盾する古い発話は除外済み）
        3. recent_msgs  : 直近会話履歴（最新記憶メモと矛盾する古い発話は除外済み）
        """
        with self._lock:
            history = list(self._history)
            memos = self._apply_local_memo_filters_locked(self._memos)

        pinned_memos: list[str] = []
        for m in memos[-30:]:
            c = m.get("content", "").strip()
            if c and "ここにミーボに覚えておいてほしいこと" not in c:
                cat = m.get("category", "メモ")
                pinned_memos.append(f"[{cat}] {c}")

        # 2. 過去の会話履歴からクエリと関連する発話をキーワード検索（最新メモと矛盾する古い行は完全除外）
        past_related: list[str] = []
        if query and len(history) > max_recent:
            older = history[:-max_recent]
            tokens = [t for t in re.findall(r"[一-龯ァ-ヾA-Za-z0-9]{2,}|[ぁ-ん]{3,}", query) if len(t) >= 2]
            if tokens:
                scored: list[tuple[int, dict]] = []
                for row in older:
                    txt = row.get("content", "")
                    if self._is_stale_against_memos(txt, memos):
                        continue
                    hits = sum(1 for tok in tokens if tok in txt)
                    if hits > 0:
                        scored.append((hits, row))
                scored.sort(key=lambda x: x[0], reverse=True)
                for _, row in scored[:max_related]:
                    raw_role = str(row.get("role", ""))
                    who = "ミーボ" if _is_meebo_role(raw_role) else (raw_role or "ユーザー")
                    ts = str(row.get("timestamp", ""))[:16]
                    past_related.append(f"({ts}) {who}: {row.get('content', '')}")

        # 3. 直近の会話履歴をチャットメッセージ形式に変換（最新メモと矛盾する古い回答は除外）
        recent_msgs: list[dict] = []
        for row in history[-max_recent:]:
            raw_role = str(row.get("role", ""))
            content = row.get("content", "").strip()
            if raw_role and content:
                if self._is_stale_against_memos(content, memos):
                    continue
                llm_role = "assistant" if _is_meebo_role(raw_role) else "user"
                recent_msgs.append({"role": llm_role, "content": content})

        return pinned_memos, past_related, recent_msgs

    def build_context(self, query: str, max_recent: int = 8, max_related: int = 4) -> tuple[list[str], list[dict]]:
        """後方互換ラッパー: (pinned_memos + past_related, recent_msgs) を返す。"""
        pinned_memos, past_related, recent_msgs = self.build_split_context(
            query, max_recent=max_recent, max_related=max_related
        )
        return pinned_memos + past_related, recent_msgs


sheets_memory = SheetsMemory()
