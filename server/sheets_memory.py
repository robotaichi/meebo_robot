import json
import logging
import os
import re
import threading
import time
from datetime import datetime
from pathlib import Path
import httpx

log = logging.getLogger("miibo.sheets")

_BASE = Path(__file__).parent
_CFG_FILE = _BASE / ".sheets_config.json"
_GAS_CODE_FILE = _BASE / "gas" / "Code.gs"

SPREADSHEET_ID = "1ssDS12qmJWC34CsJGQSWCH1LSwMWI2H17ieHqJZG0kA"
SPREADSHEET_URL = f"https://docs.google.com/spreadsheets/d/{SPREADSHEET_ID}/edit?usp=sharing"


class SheetsMemory:
    """
    Google スプレッドシートと会話履歴・記憶メモを同期し、
    インメモリキャッシュ経由でゼロ遅延の文脈把握を提供するモジュール。
    """

    def __init__(self):
        self._lock = threading.Lock()
        self._client = httpx.Client(timeout=15.0, follow_redirects=True)
        self.webapp_url: str = ""
        self.spreadsheet_name: str = ""
        self.last_sync_ts: float = 0.0
        self.last_error: str = ""
        self.connected: bool = False

        # インメモリキャッシュ (会話時に 0ms で参照)
        self._history: list[dict] = []  # [{"timestamp", "session_id", "role", "content"}]
        self._memos: list[dict] = []    # [{"updated_at", "category", "content"}]

        self._load_config()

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
                "spreadsheet_name": self.spreadsheet_name,
                "history_count": len(self._history),
                "memo_count": len(self._memos),
                "last_sync_ts": self.last_sync_ts,
                "last_error": self.last_error,
            }

    def sync_from_sheet(self) -> dict:
        """スプレッドシートから最新の会話履歴(直近200件)と記憶メモを読み込んでキャッシュ更新。"""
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

            with self._lock:
                self._history = data.get("history", [])
                self._memos = data.get("memos", [])
                self.spreadsheet_name = data.get("spreadsheet_name", "")
                self.connected = True
                self.last_sync_ts = time.time()
                self.last_error = ""
            log.info(
                f"Sheets synced ({self.spreadsheet_name}): "
                f"history={len(self._history)}, memos={len(self._memos)}"
            )
            return {
                "ok": True,
                "connected": True,
                "spreadsheet_name": self.spreadsheet_name,
                "history_count": len(self._history),
                "memo_count": len(self._memos),
            }
        except Exception as e:
            err = str(e)
            with self._lock:
                self.connected = False
                self.last_error = err
            log.warning(f"Sheets sync failed: {err}")
            return {"ok": False, "error": err}

    def append_turn(self, session_id: int, user_text: str, assistant_text: str):
        """1往復の会話をキャッシュとスプレッドシートへ追記する（バックグラウンド実行用）。"""
        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        rows = [
            {"timestamp": now_str, "session_id": str(session_id), "role": "user", "content": user_text},
            {"timestamp": now_str, "session_id": str(session_id), "role": "assistant", "content": assistant_text},
        ]
        with self._lock:
            self._history.extend(rows)
            if len(self._history) > 300:
                self._history = self._history[-300:]

        # 「覚えておいて」「メモして」などの発話は自動で記憶メモにも保存
        memo_text = self._extract_memo_if_requested(user_text)
        if memo_text:
            self.add_memo("ユーザー発話メモ", memo_text)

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
        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        with self._lock:
            self._memos.append({"updated_at": now_str, "category": category, "content": content})
        if not self.webapp_url:
            return False
        try:
            r = self._client.post(
                self.webapp_url,
                json={"action": "add_memo", "category": category, "content": content, "timestamp": now_str},
                timeout=10.0,
            )
            return bool(r.json().get("ok"))
        except Exception as e:
            log.warning(f"Sheets add_memo failed: {e}")
            return False

    def _extract_memo_if_requested(self, text: str) -> str | None:
        triggers = ("覚えておいて", "おぼえておいて", "メモして", "めもして", "忘れないで", "わすれないで")
        if any(t in text for t in triggers):
            return text.strip()
        return None

    def build_context(self, query: str, max_recent: int = 8, max_related: int = 4) -> tuple[list[str], list[dict]]:
        """
        スプレッドシートキャッシュから LLM 用の (長期記憶・メモリスト, 直近会話メッセージ列) を構築する。
        """
        with self._lock:
            history = list(self._history)
            memos = list(self._memos)

        memory_lines: list[str] = []

        # 1. 記憶メモシートの内容を最優先で文脈に含める
        for m in memos[-12:]:
            c = m.get("content", "").strip()
            if c and "ここにミーボに覚えておいてほしいこと" not in c:
                cat = m.get("category", "メモ")
                memory_lines.append(f"[{cat}] {c}")

        # 2. 過去の会話履歴からクエリと関連する発話をキーワード検索 (日本語 2文字以上の名詞・語句)
        if query and len(history) > max_recent:
            older = history[:-max_recent]
            tokens = [t for t in re.findall(r"[一-龯ァ-ヾA-Za-z0-9]{2,}|[ぁ-ん]{3,}", query) if len(t) >= 2]
            if tokens:
                scored: list[tuple[int, dict]] = []
                for row in older:
                    txt = row.get("content", "")
                    hits = sum(1 for tok in tokens if tok in txt)
                    if hits > 0:
                        scored.append((hits, row))
                scored.sort(key=lambda x: x[0], reverse=True)
                for _, row in scored[:max_related]:
                    who = "ユーザー" if row.get("role") == "user" else "ミーボ"
                    ts = str(row.get("timestamp", ""))[:16]
                    memory_lines.append(f"({ts}) {who}: {row.get('content', '')}")

        # 3. 直近の会話履歴をチャットメッセージ形式に変換
        recent_msgs: list[dict] = []
        for row in history[-max_recent:]:
            role = row.get("role", "")
            content = row.get("content", "").strip()
            if role in ("user", "assistant") and content:
                recent_msgs.append({"role": role, "content": content})

        return memory_lines, recent_msgs


sheets_memory = SheetsMemory()
