# security.py — DDoS対策・ブルートフォース自動BAN・暗号化通信・ペイロード検証モジュール
# 自宅サーバー (server/main.py) と 24時間クラウドサーバー (cloud_server/app.py) で共通利用可能
from __future__ import annotations

import hmac
import logging
import time
from collections import defaultdict, deque
from typing import Mapping, Optional

log = logging.getLogger("meebo.security")

# ── セキュリティ制限値 ──
HTTP_RATE_LIMIT_PER_MIN = 90          # リモート HTTP: 90 req / 60s / IP
WS_CONNECT_LIMIT_PER_MIN = 12         # リモート WS接続試行: 12 / 60s / IP
AUTH_FAIL_BAN_THRESHOLD = 5           # 連続認証失敗 5 回で自動 IP BAN
AUTH_FAIL_WINDOW_SEC = 600.0          # 失敗カウント窓 (10分)
BAN_DURATION_SEC = 900.0              # 自動 BAN 期間 (15分)

MAX_WS_TEXT_BYTES = 8 * 1024          # WS テキストフレーム上限 (8KB)
MAX_WS_BINARY_BYTES = 160 * 1024      # WS バイナリフレーム上限 (160KB: JPEG/PCM に十分)
MAX_WS_FRAMES_PER_SEC = 120           # WS フレーム/秒上限 (CoreS3 通常 32fps の約3.7倍の余裕)


def get_client_ip(headers: Mapping[str, str], fallback_host: Optional[str]) -> str:
    """Cloudflare (CF-Connecting-IP) やリバースプロキシ経由の実クライアント IP を取得する。"""
    cf_ip = headers.get("cf-connecting-ip") or headers.get("CF-Connecting-IP")
    if cf_ip:
        return cf_ip.strip()
    xff = headers.get("x-forwarded-for") or headers.get("X-Forwarded-For")
    if xff:
        return xff.split(",")[0].strip()
    return (fallback_host or "unknown").strip()


def constant_time_token_match(provided: Optional[str], expected: str) -> bool:
    """タイミング攻撃耐性のある定数時間トークン照合。"""
    if not provided or not expected:
        return False
    return hmac.compare_digest(provided.strip().encode("utf-8"), expected.strip().encode("utf-8"))


def apply_security_headers(headers_obj, is_https: bool = True) -> None:
    """主要 HTTP セキュリティヘッダーを付与する。"""
    headers_obj["X-Content-Type-Options"] = "nosniff"
    headers_obj["X-Frame-Options"] = "DENY"
    headers_obj["Referrer-Policy"] = "no-referrer"
    headers_obj["Permissions-Policy"] = "camera=(), microphone=(), geolocation=()"
    headers_obj["X-Permitted-Cross-Domain-Policies"] = "none"
    if is_https:
        headers_obj["Strict-Transport-Security"] = "max-age=31536000; includeSubDomains"


class SecurityGuard:
    """IP ベースのスライディングウィンドウ DDoS レート制限 & ブルートフォース自動 BAN。"""

    def __init__(
        self,
        http_limit_per_min: int = HTTP_RATE_LIMIT_PER_MIN,
        ws_limit_per_min: int = WS_CONNECT_LIMIT_PER_MIN,
        ban_threshold: int = AUTH_FAIL_BAN_THRESHOLD,
        ban_duration_sec: float = BAN_DURATION_SEC,
    ):
        self.http_limit_per_min = http_limit_per_min
        self.ws_limit_per_min = ws_limit_per_min
        self.ban_threshold = ban_threshold
        self.ban_duration_sec = ban_duration_sec

        self._http_hits: dict[str, deque[float]] = defaultdict(deque)
        self._ws_hits: dict[str, deque[float]] = defaultdict(deque)
        self._auth_fails: dict[str, deque[float]] = defaultdict(deque)
        self._banned_until: dict[str, float] = {}

        # 監査カウンタ
        self.total_rate_limited = 0
        self.total_auth_rejected = 0
        self.total_bans_issued = 0

    def _prune(self, dq: deque[float], now: float, window: float) -> None:
        cutoff = now - window
        while dq and dq[0] < cutoff:
            dq.popleft()

    def is_banned(self, ip: str) -> tuple[bool, int]:
        now = time.time()
        until = self._banned_until.get(ip, 0.0)
        if until > now:
            return True, int(until - now) + 1
        if until:
            self._banned_until.pop(ip, None)
        return False, 0

    def check_http_rate(self, ip: str) -> tuple[bool, str]:
        banned, rem = self.is_banned(ip)
        if banned:
            return False, f"IP temporarily banned ({rem}s remaining)"
        now = time.time()
        dq = self._http_hits[ip]
        self._prune(dq, now, 60.0)
        if len(dq) >= self.http_limit_per_min:
            self.total_rate_limited += 1
            log.warning("HTTP rate limit exceeded for %s (%d/min)", ip, len(dq))
            return False, "Too many requests"
        dq.append(now)
        return True, ""

    def check_ws_rate(self, ip: str) -> tuple[bool, str]:
        banned, rem = self.is_banned(ip)
        if banned:
            return False, f"IP temporarily banned ({rem}s remaining)"
        now = time.time()
        dq = self._ws_hits[ip]
        self._prune(dq, now, 60.0)
        if len(dq) >= self.ws_limit_per_min:
            self.total_rate_limited += 1
            log.warning("WS connect rate limit exceeded for %s (%d/min)", ip, len(dq))
            return False, "Too many WebSocket connection attempts"
        dq.append(now)
        return True, ""

    def record_auth_failure(self, ip: str) -> bool:
        """認証失敗を記録し、閾値到達で自動 BAN を発動する。BAN された場合 True を返す。"""
        now = time.time()
        self.total_auth_rejected += 1
        dq = self._auth_fails[ip]
        self._prune(dq, now, AUTH_FAIL_WINDOW_SEC)
        dq.append(now)
        if len(dq) >= self.ban_threshold:
            self._banned_until[ip] = now + self.ban_duration_sec
            dq.clear()
            self.total_bans_issued += 1
            log.warning(
                "SECURITY AUTO-BAN: IP=%s banned for %.0fs after %d failed auth attempts",
                ip, self.ban_duration_sec, self.ban_threshold,
            )
            return True
        return False

    def record_auth_success(self, ip: str) -> None:
        self._auth_fails.pop(ip, None)

    def get_stats(self) -> dict:
        now = time.time()
        active_bans = sum(1 for u in self._banned_until.values() if u > now)
        return {
            "active_bans": active_bans,
            "total_rate_limited": self.total_rate_limited,
            "total_auth_rejected": self.total_auth_rejected,
            "total_bans_issued": self.total_bans_issued,
            "http_limit_per_min": self.http_limit_per_min,
            "ws_limit_per_min": self.ws_limit_per_min,
            "ban_threshold": self.ban_threshold,
            "ban_duration_sec": int(self.ban_duration_sec),
        }


class WsFrameLimiter:
    """接続済み WebSocket 1本あたりのフレーム流量＆サイズ検証 (WS フラッド攻撃防止)。"""

    def __init__(self, max_fps: int = MAX_WS_FRAMES_PER_SEC):
        self.max_fps = max_fps
        self._ts: deque[float] = deque()

    def allow_frame(self, size_bytes: int, is_binary: bool) -> tuple[bool, str]:
        limit = MAX_WS_BINARY_BYTES if is_binary else MAX_WS_TEXT_BYTES
        if size_bytes > limit:
            return False, f"Frame too large ({size_bytes}B > {limit}B)"
        now = time.monotonic()
        cutoff = now - 1.0
        while self._ts and self._ts[0] < cutoff:
            self._ts.popleft()
        if len(self._ts) >= self.max_fps:
            return False, "WebSocket frame flood detected"
        self._ts.append(now)
        return True, ""
