import os
import ipaddress
import secrets
import logging
from pathlib import Path

log = logging.getLogger("miibo.tunnel")

_BASE = Path(__file__).parent
_TOKEN_FILE = _BASE / ".auth_token"
_URL_FILE = _BASE / ".tunnel_url"


def get_auth_token() -> str:
    """外部アクセス認証用の共有トークンを取得（初回はランダム生成して永続保存）。"""
    env_tok = os.environ.get("MEEBO_AUTH_TOKEN", "").strip()
    if env_tok:
        return env_tok
    if _TOKEN_FILE.exists():
        tok = _TOKEN_FILE.read_text(encoding="utf-8").strip()
        if len(tok) >= 16:
            return tok
    tok = secrets.token_urlsafe(24)
    _TOKEN_FILE.write_text(tok + "\n", encoding="utf-8")
    os.chmod(_TOKEN_FILE, 0o600)
    log.info("Generated new auth token at server/.auth_token")
    return tok


def get_remote_base_url() -> str | None:
    """外部公開ベース URL (https://xxxx.trycloudflare.com 等) を取得。"""
    env_url = os.environ.get("MEEBO_REMOTE_URL", "").strip().rstrip("/")
    if env_url:
        return env_url
    if _URL_FILE.exists():
        url = _URL_FILE.read_text(encoding="utf-8").strip().rstrip("/")
        if url.startswith("https://") or url.startswith("http://"):
            return url
    return None


def get_remote_ws_url() -> str | None:
    """CoreS3 に自動同期する認証トークン付き WSS URL を返す。"""
    base = get_remote_base_url()
    if not base:
        return None
    if base.startswith("https://"):
        ws_base = "wss://" + base[len("https://") :]
    elif base.startswith("http://"):
        ws_base = "ws://" + base[len("http://") :]
    else:
        return None
    return f"{ws_base}/ws/meebo?token={get_auth_token()}"


def get_remote_dashboard_url() -> str | None:
    """外出先のスマホブラウザから開けるトークン付き管理画面 URL を返す。"""
    base = get_remote_base_url()
    if not base:
        return None
    return f"{base}/?token={get_auth_token()}"


def is_local_request(headers, client_host: str | None) -> bool:
    """自宅 LAN からの直接アクセスか判定（Cloudflare 経由なら False）。"""
    if headers.get("cf-connecting-ip") or headers.get("x-forwarded-for"):
        return False
    if not client_host:
        return False
    try:
        ip = ipaddress.ip_address(client_host)
        return ip.is_private or ip.is_loopback
    except ValueError:
        return False


def verify_token(token: str | None) -> bool:
    if not token:
        return False
    return secrets.compare_digest(token.strip(), get_auth_token())
