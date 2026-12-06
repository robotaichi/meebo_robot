"""
context_info.py — ミーボのリアルタイム状況・メタ情報（日時・天気・バッテリー・Wi-Fi等）管理モジュール

- 現在日時（年月日・曜日・時刻・午前/午後）を正確な JST で提供
- Open-Meteo API（完全無料・APIキー不要）で現在地＆指定都市の天気・気温・降水確率を取得＆キャッシュ
- M5Stack CoreS3 から WebSocket 経由で届く実機テレメトリ（AXP2101バッテリー残量・充電状態・Wi-Fi SSID・電波強度・音量など）を保持
- LLM のシステムプロンプトに注入するリアルタイム情報ブロックを生成
"""

import calendar
import logging
import os
import re
import threading
import time
from datetime import date, datetime, timedelta
from typing import Any, Optional
from zoneinfo import ZoneInfo

import httpx

log = logging.getLogger("miibo.context")

JST = ZoneInfo("Asia/Tokyo")
WEEKDAYS_JA = ["月曜日", "火曜日", "水曜日", "木曜日", "金曜日", "土曜日", "日曜日"]

WEATHER_TTL_SEC = 900  # 15分キャッシュ
CITY_WEATHER_TTL_SEC = 900

WMO_CODE_JA = {
    0: "快晴",
    1: "晴れ",
    2: "晴れ時々くもり",
    3: "くもり",
    45: "霧",
    48: "濃い霧",
    51: "弱い霧雨",
    53: "霧雨",
    55: "強い霧雨",
    56: "冷たい霧雨",
    57: "強い冷たい霧雨",
    61: "弱い雨",
    63: "雨",
    65: "強い雨",
    66: "みぞれ",
    67: "強いみぞれ",
    71: "弱い雪",
    73: "雪",
    75: "大雪",
    77: "あられ",
    80: "にわか雨",
    81: "強いにわか雨",
    82: "激しいにわか雨",
    85: "にわか雪",
    86: "強いにわか雪",
    95: "雷雨",
    96: "ひょうを伴う雷雨",
    99: "激しい雷雨",
}

_WEATHER_KEYWORDS = (
    "天気", "てんき", "気温", "きおん", "雨", "あめ", "雪", "ゆき", "晴れ", "はれ",
    "曇", "くもり", "傘", "かさ", "暑い", "寒い", "暖かい", "涼しい", "湿度", "降水",
)

_NON_CITY_WORDS = {
    "今日", "きょう", "明日", "あした", "あす", "明後日", "あさって", "昨日", "きのう",
    "今", "いま", "現在", "ここ", "外", "そと", "今週", "来週", "週末", "朝", "昼",
    "夕方", "夜", "午前", "午後", "ミーボ", "みーぼ", "たいち", "日本", "全国",
    "これから", "あと", "このあと", "さっき", "最近", "毎日", "いつも",
}

_CITY_PATTERNS = [
    re.compile(r"([一-龯ァ-ヶぁ-ん]{2,8}?)(?:市|区|町|村|都|府|県)?の(?:天気|てんき|気温|きおん|降水|雨|雪)"),
    re.compile(r"([一-龯ァ-ヶ]{2,6})(?:は|って)(?:晴れ|雨|くもり|曇り|雪|暑い|寒い|天気)"),
]


def wmo_to_ja(code: Optional[int]) -> str:
    if code is None:
        return "不明"
    return WMO_CODE_JA.get(int(code), "くもり")


def _format_datetime_ja(now: datetime) -> str:
    wd = WEEKDAYS_JA[now.weekday()]
    ampm = "午前" if now.hour < 12 else "午後"
    h12 = now.hour % 12
    return (
        f"{now.year}年{now.month}月{now.day}日（{wd}） "
        f"{ampm}{h12}時{now.minute}分（24時間表記 {now.hour:02d}:{now.minute:02d}）"
    )


def _rssi_label(rssi: Optional[int]) -> str:
    if rssi is None or rssi == 0:
        return "不明"
    if rssi >= -55:
        return "とても強い"
    if rssi >= -68:
        return "良好"
    if rssi >= -78:
        return "ふつう"
    return "弱め"


class ContextManager:
    def __init__(self):
        self._lock = threading.Lock()
        self.telemetry: dict[str, Any] = {}
        self.location: dict[str, Any] = {
            "city": os.getenv("MEEBO_WEATHER_CITY", ""),
            "region": "",
            "lat": float(os.getenv("MEEBO_WEATHER_LAT", "0") or 0),
            "lon": float(os.getenv("MEEBO_WEATHER_LON", "0") or 0),
            "resolved": bool(os.getenv("MEEBO_WEATHER_LAT") and os.getenv("MEEBO_WEATHER_LON")),
        }
        self.weather: dict[str, Any] = {}
        self.weather_updated_at: float = 0.0
        self._city_cache: dict[str, tuple[float, dict[str, Any]]] = {}

    # ── CoreS3 ハードウェアテレメトリ ──

    def update_telemetry(self, data: dict[str, Any]):
        now = time.time()
        clean = {
            "battery_pct": data.get("battery_pct"),
            "battery_mv": data.get("battery_mv"),
            "battery_present": bool(data.get("battery_present", False)),
            "charging": bool(data.get("charging", False)),
            "charge_done": bool(data.get("charge_done", False)),
            "vbus": bool(data.get("vbus", False)),
            "ssid": str(data.get("ssid") or ""),
            "rssi": data.get("rssi"),
            "ip": str(data.get("ip") or ""),
            "mode": str(data.get("mode") or "LAN"),
            "volume": data.get("volume"),
            "handsfree": data.get("handsfree"),
            "free_psram_kb": data.get("free_psram_kb"),
            "updated_at": now,
        }
        with self._lock:
            self.telemetry = clean

    def clear_telemetry(self):
        with self._lock:
            self.telemetry = {}

    def get_telemetry(self) -> dict[str, Any]:
        with self._lock:
            t = dict(self.telemetry)
        if t.get("updated_at"):
            t["age_sec"] = round(time.time() - t["updated_at"], 1)
        return t

    # ── 天気取得 (Open-Meteo + IP Geolocation) ──

    def _resolve_location(self):
        with self._lock:
            if self.location["resolved"]:
                return dict(self.location)

        loc = {"city": "東京", "region": "東京都", "lat": 35.6895, "lon": 139.6917, "resolved": True}
        try:
            r = httpx.get("http://ip-api.com/json/?lang=ja", timeout=4.0)
            if r.status_code == 200:
                j = r.json()
                if j.get("status") == "success" and j.get("lat") is not None and j.get("lon") is not None:
                    loc = {
                        "city": j.get("city") or j.get("regionName") or "東京",
                        "region": j.get("regionName") or "",
                        "lat": float(j["lat"]),
                        "lon": float(j["lon"]),
                        "resolved": True,
                    }
                    log.info(f"Resolved weather location: {loc['city']} ({loc['region']}) [{loc['lat']}, {loc['lon']}]")
        except Exception as e:
            log.warning(f"IP geolocation failed, using default Tokyo: {e}")

        with self._lock:
            self.location = loc
        return loc

    def _fetch_open_meteo(self, lat: float, lon: float, place_name: str, timeout: float = 5.0) -> Optional[dict[str, Any]]:
        try:
            r = httpx.get(
                "https://api.open-meteo.com/v1/forecast",
                params={
                    "latitude": lat,
                    "longitude": lon,
                    "current": "temperature_2m,relative_humidity_2m,apparent_temperature,weather_code",
                    "daily": "weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max",
                    "timezone": "Asia/Tokyo",
                    "forecast_days": 3,
                },
                timeout=timeout,
            )
            r.raise_for_status()
            j = r.json()
            cur = j.get("current") or {}
            daily = j.get("daily") or {}

            def _day(idx: int) -> Optional[dict[str, Any]]:
                codes = daily.get("weather_code") or []
                if idx >= len(codes):
                    return None
                return {
                    "date": (daily.get("time") or [""] * 3)[idx],
                    "weather": wmo_to_ja(codes[idx]),
                    "temp_max": (daily.get("temperature_2m_max") or [None] * 3)[idx],
                    "temp_min": (daily.get("temperature_2m_min") or [None] * 3)[idx],
                    "precip_prob": (daily.get("precipitation_probability_max") or [None] * 3)[idx],
                }

            return {
                "place": place_name,
                "current_weather": wmo_to_ja(cur.get("weather_code")),
                "temp_c": cur.get("temperature_2m"),
                "apparent_temp_c": cur.get("apparent_temperature"),
                "humidity_pct": cur.get("relative_humidity_2m"),
                "today": _day(0),
                "tomorrow": _day(1),
                "day_after_tomorrow": _day(2),
                "updated_at": time.time(),
            }
        except Exception as e:
            log.warning(f"Open-Meteo fetch failed ({place_name}): {e}")
            return None

    def refresh_weather(self, force: bool = False) -> dict[str, Any]:
        now = time.time()
        with self._lock:
            if not force and self.weather and (now - self.weather_updated_at) < WEATHER_TTL_SEC:
                return dict(self.weather)

        loc = self._resolve_location()
        data = self._fetch_open_meteo(loc["lat"], loc["lon"], loc["city"] or "現在地")
        if data:
            with self._lock:
                self.weather = data
                self.weather_updated_at = time.time()
            log.info(
                f"Weather updated ({data['place']}): {data['current_weather']} "
                f"{data['temp_c']}°C (today max={data['today']['temp_max']}°C, rain={data['today']['precip_prob']}%)"
            )
            return dict(data)
        with self._lock:
            return dict(self.weather)

    def get_weather(self) -> dict[str, Any]:
        with self._lock:
            return dict(self.weather)

    def get_weather_for_query(self, user_text: str = "") -> dict[str, Any]:
        """質問に特定都市名が含まれる場合はその都市の天気、なければ現在地の天気を返す。"""
        w = self.get_weather() or self.refresh_weather()
        if user_text:
            city = self._extract_queried_city(user_text)
            if city and (not w or city not in str(w.get("place", ""))):
                cw = self._lookup_city_weather(city)
                if cw:
                    return dict(cw)
        return dict(w) if w else {}

    def set_city_override(self, city_name: str):
        """スプレッドシート設定の「天気_都市名」を反映する（「自動」なら IP 位置情報に戻す）。"""
        city = (city_name or "").strip()
        normalized = "" if (not city or city == "自動") else city
        with self._lock:
            cur_override = self.location.get("override_city", "")
            if normalized == cur_override:
                return
            self.location["override_city"] = normalized
            if not normalized:
                self.location["resolved"] = False
        if not normalized:
            self.refresh_weather(force=True)
            return
        data = self._lookup_city_weather(normalized)
        if data:
            with self._lock:
                self.weather = data
                self.weather_updated_at = time.time()
            log.info(f"Weather city overridden via Sheets -> {data['place']} ({data['current_weather']} {data['temp_c']}°C)")

    def _lookup_city_weather(self, city_name: str) -> Optional[dict[str, Any]]:
        now = time.time()
        with self._lock:
            cached = self._city_cache.get(city_name)
            if cached and (now - cached[0]) < CITY_WEATHER_TTL_SEC:
                return cached[1]
        try:
            r = httpx.get(
                "https://geocoding-api.open-meteo.com/v1/search",
                params={"name": city_name, "count": 1, "language": "ja", "format": "json"},
                timeout=2.5,
            )
            r.raise_for_status()
            results = r.json().get("results") or []
            if not results:
                return None
            top = results[0]
            lat, lon = float(top["latitude"]), float(top["longitude"])
            resolved_name = top.get("name") or city_name
            data = self._fetch_open_meteo(lat, lon, resolved_name, timeout=2.5)
            if data:
                with self._lock:
                    self._city_cache[city_name] = (time.time(), data)
            return data
        except Exception as e:
            log.debug(f"City weather lookup failed for {city_name}: {e}")
            return None

    def _extract_queried_city(self, user_text: str) -> Optional[str]:
        if not any(k in user_text for k in _WEATHER_KEYWORDS):
            return None
        for pat in _CITY_PATTERNS:
            m = pat.search(user_text)
            if m:
                cand = m.group(1).strip()
                if cand and cand not in _NON_CITY_WORDS and len(cand) >= 2:
                    return cand
        return None

    @staticmethod
    def _format_weather_line(label: str, w: dict[str, Any]) -> str:
        place = w.get("place") or "現在地"
        rows = []
        cur_parts = [f"【現在(いま)】{label}({place}): {w.get('current_weather', '不明')}"]
        if w.get("temp_c") is not None:
            cur_parts.append(f"気温{w['temp_c']}度")
        if w.get("humidity_pct") is not None:
            cur_parts.append(f"湿度{w['humidity_pct']}%")
        rows.append("・".join(cur_parts))
        for key, lbl in (("today", "今日"), ("tomorrow", "明日"), ("day_after_tomorrow", "明後日")):
            d = w.get(key)
            if d:
                rows.append(
                    f"【{lbl}({d.get('date', '')})】{place}: {d['weather']} / "
                    f"最高{d['temp_max']}度・最低{d['temp_min']}度 / 降水確率{d['precip_prob']}%"
                )
        return "\n- ".join(rows)

    @staticmethod
    def build_direct_weather_reply(user_text: str, w: dict[str, Any]) -> Optional[str]:
        """
        「明日の天気は？」「今の天気は？」「明後日雨降る？」等の直接的な天気質問に対し、
        Open-Meteo の正確な実測・予報データから 0ms・誤読ゼロで返答文を生成する。
        """
        t = (user_text or "").strip()
        if not t or not w:
            return None
        # アニメ演出リクエスト（「雨のアニメ見せて」等）や雑談（「雨やだな」）は除外
        if any(k in t for k in ("見せて", "出して", "アニメ", "演出", "ピクニック", "洗濯", "服", "コーデ", "旅行")):
            return None
        is_direct = (
            any(k in t for k in ("天気", "てんき", "気温", "きおん"))
            or (
                any(k in t for k in ("今日", "きょう", "明日", "あした", "あす", "明後日", "あさって", "今", "いま"))
                and any(k in t for k in ("雨降", "雪降", "晴れ", "傘", "降る", "降って"))
            )
        )
        if not is_direct:
            return None

        place = w.get("place") or "現在地"

        def _fmt_date(d_str: str) -> str:
            parts = str(d_str or "").split("-")
            if len(parts) == 3:
                return f"{int(parts[1])}月{int(parts[2])}日"
            return ""

        def _umbrella_tip(weather_ja: str, prob) -> str:
            if any(k in weather_ja for k in ("雨", "雪", "雷", "みぞれ")) or (isinstance(prob, (int, float)) and prob >= 50):
                return "傘を持っていくと安心だよ！"
            return ""

        if any(k in t for k in ("明後日", "あさって")):
            d = w.get("day_after_tomorrow")
            if not d:
                return None
            dt = _fmt_date(d.get("date", ""))
            dt_s = f"（{dt}）" if dt else ""
            tip = _umbrella_tip(d["weather"], d.get("precip_prob"))
            return (
                f"明後日{dt_s}の{place}は{d['weather']}だよ！"
                f"最高{d['temp_max']}度、最低{d['temp_min']}度で、降水確率は{d['precip_prob']}%だよ！{tip}"
            )

        if any(k in t for k in ("明日", "あした", "あす")):
            d = w.get("tomorrow")
            if not d:
                return None
            dt = _fmt_date(d.get("date", ""))
            dt_s = f"（{dt}）" if dt else ""
            tip = _umbrella_tip(d["weather"], d.get("precip_prob"))
            return (
                f"明日{dt_s}の{place}は{d['weather']}だよ！"
                f"最高{d['temp_max']}度、最低{d['temp_min']}度で、降水確率は{d['precip_prob']}%だよ！{tip}"
            )

        t_no_today = t.replace("今日", "")
        if any(k in t for k in ("今日", "きょう")) and not any(k in t_no_today for k in ("今", "いま", "現在")):
            d = w.get("today")
            cur = w.get("current_weather", "")
            temp = w.get("temp_c")
            if d:
                cur_s = f"今は{cur}・{temp}度で、" if cur and temp is not None else ""
                tip = _umbrella_tip(d["weather"], d.get("precip_prob"))
                return (
                    f"今日の{place}は{d['weather']}だよ！{cur_s}"
                    f"最高{d['temp_max']}度、最低{d['temp_min']}度、降水確率は{d['precip_prob']}%だよ！{tip}"
                )

        # 今の天気・指定なしの「天気は？」
        cur = w.get("current_weather", "不明")
        temp = w.get("temp_c")
        d = w.get("today")
        temp_s = f"気温は{temp}度" if temp is not None else ""
        if d:
            return (
                f"いまの{place}は{cur}で、{temp_s}だよ！"
                f"今日は最高{d['temp_max']}度、最低{d['temp_min']}度、降水確率は{d['precip_prob']}%だよ！"
            )
        return f"いまの{place}は{cur}で、{temp_s}だよ！"

    # ── カウントダウン・残り日数計算 (0ms・カレンダー計算誤りゼロ) ──

    # (表示名, 月, 日, 検出キーワード群, 当日メッセージ) — 長い語を先に判定
    _ANNUAL_EVENTS: tuple[tuple[str, int, int, tuple[str, ...], str], ...] = (
        ("クリスマスイブ", 12, 24, ("クリスマスイブ", "くりすますいぶ", "イブ"), "すてきなイブをすごしてね！"),
        ("クリスマス", 12, 25, ("クリスマス", "くりすます", "サンタの日", "xmas"), "メリークリスマス！"),
        ("大晦日", 12, 31, ("大晦日", "おおみそか", "年末"), "今年もおつかれさま！"),
        ("お正月", 1, 1, ("お正月", "正月", "しょうがつ", "元日", "がんじつ", "元旦", "がんたん", "新年", "来年"), "あけましておめでとう！"),
        ("バレンタインデー", 2, 14, ("バレンタインデー", "バレンタイン", "ばれんたいん"), "ハッピーバレンタイン！"),
        ("ホワイトデー", 3, 14, ("ホワイトデー", "ほわいとでー"), "すてきなホワイトデーを！"),
        ("ひな祭り", 3, 3, ("ひな祭り", "ひなまつり", "雛祭り"), "たのしいひな祭りだね！"),
        ("エイプリルフール", 4, 1, ("エイプリルフール", "えいぷりるふーる"), "楽しいうそならいいかもね！"),
        ("こどもの日", 5, 5, ("こどもの日", "子供の日", "子どもの日", "端午の節句"), "こいのぼりが元気だね！"),
        ("七夕", 7, 7, ("七夕", "たなばた"), "お願いごとは決まった？"),
        ("ハロウィン", 10, 31, ("ハロウィン", "ハロウィーン", "はろうぃん"), "トリックオアトリート！"),
        ("七五三", 11, 15, ("七五三", "しちごさん"), "おめでとうの日だね！"),
        ("節分", 2, 3, ("節分", "せつぶん"), "鬼は外、福は内だね！"),
        ("建国記念の日", 2, 11, ("建国記念の日", "建国記念日"), "祝日だね！"),
        ("昭和の日", 4, 29, ("昭和の日",), "ゴールデンウィークだね！"),
        ("憲法記念日", 5, 3, ("憲法記念日",), "祝日だね！"),
        ("みどりの日", 5, 4, ("みどりの日",), "自然がいっぱいの日だね！"),
        ("山の日", 8, 11, ("山の日",), "山の日だね！"),
        ("文化の日", 11, 3, ("文化の日",), "文化の日だね！"),
        ("勤労感謝の日", 11, 23, ("勤労感謝の日",), "いつもおつかれさま！"),
    )

    _RE_EXPLICIT_DATE = re.compile(
        r"(?:([0-9０-９]{4})年)?([0-9０-９一二三四五六七八九十]{1,3})月([0-9０-９一二三四五六七八九十]{1,3})日"
    )
    _WDAY_MAP = {
        "月": 0, "火": 1, "水": 2, "木": 3, "金": 4, "土": 5, "日": 6,
    }

    @staticmethod
    def _parse_ja_int(s: str) -> Optional[int]:
        if not s:
            return None
        trans = str.maketrans("０１２３４５６７８９", "0123456789")
        s = s.translate(trans)
        if s.isdigit():
            return int(s)
        kmap = {"一": 1, "二": 2, "三": 3, "四": 4, "五": 5, "六": 6, "七": 7, "八": 8, "九": 9}
        if "十" in s:
            parts = s.split("十", 1)
            tens = kmap.get(parts[0], 1) if parts[0] else 1
            ones = kmap.get(parts[1], 0) if parts[1] else 0
            return tens * 10 + ones
        return kmap.get(s)

    @staticmethod
    def _next_annual_date(today: date, month: int, day: int, name: str = "") -> date:
        yr = today.year
        # 節分は 2025/2029 年など 4 年周期の閏年翌年のみ 2 月 2 日
        if name == "節分" and yr in (2025, 2029, 2033):
            day = 2
        cand = date(yr, month, day)
        if cand < today:
            yr += 1
            if name == "節分" and yr in (2025, 2029, 2033):
                day = 2
            elif name == "節分":
                day = 3
            cand = date(yr, month, day)
        return cand

    def _format_countdown(self, label: str, target: date, today: date, ask_weeks: bool, today_extra: str = "") -> str:
        days = (target - today).days
        wd = WEEKDAYS_JA[target.weekday()]
        md_s = f"{target.month}月{target.day}日"
        dt_s = wd if md_s in label else f"{md_s}・{wd}"
        if days == 0:
            extra = f"{today_extra}" if today_extra else "今日だよ！"
            return f"なんと今日（{dt_s}）が{label}だよ！{extra}"
        if days == 1:
            return f"{label}（{dt_s}）まで、あと1日！いよいよ明日だね、わくわくするよ！"
        if ask_weeks:
            w, r = divmod(days, 7)
            if w > 0 and r > 0:
                return f"{label}（{dt_s}）まで、あと約{w}週間と{r}日（ちょうど{days}日）だよ！"
            if w > 0:
                return f"{label}（{dt_s}）まで、ちょうどあと{w}週間（{days}日）だよ！"
        return f"{label}（{dt_s}）まで、あと{days}日だよ！楽しみだね！"

    def _build_countdown_reply(self, t: str, now: datetime) -> Optional[str]:
        """
        「クリスマスまであと何日？」「お正月まであと何週間？」「12月31日まであと何日？」
        「今月あと何日？」「週末まであと何日？」等の日数カウントダウンを正確に回答する。
        """
        is_cd = any(
            k in t
            for k in (
                "あと何日", "あとなんにち", "残り何日", "のこり何日", "のこりなんにち",
                "何日後", "なんにちご", "何日ある", "何日残", "あと何週間", "あとなんしゅうかん",
                "まであと", "まで何日", "までなんにち", "まで何週間", "までどれくらい",
            )
        )
        if not is_cd:
            return None

        today = now.date()
        ask_weeks = any(k in t for k in ("何週間", "なんしゅうかん"))

        # 1. 明示的な日付指定 (例: 「12月25日まであと何日」「2027年1月1日まであと何日」)
        m = self._RE_EXPLICIT_DATE.search(t)
        if m:
            yr_s, mo_s, dy_s = m.group(1), m.group(2), m.group(3)
            mo = self._parse_ja_int(mo_s)
            dy = self._parse_ja_int(dy_s)
            if mo and dy and 1 <= mo <= 12 and 1 <= dy <= 31:
                try:
                    if yr_s:
                        yr = int(yr_s.translate(str.maketrans("０１２３４５６７８９", "0123456789")))
                        target = date(yr, mo, dy)
                    else:
                        yr = today.year
                        if mo == 2 and dy == 29 and not calendar.isleap(yr):
                            while not calendar.isleap(yr):
                                yr += 1
                        target = date(yr, mo, dy)
                        if target < today:
                            yr += 1
                            if mo == 2 and dy == 29:
                                while not calendar.isleap(yr):
                                    yr += 1
                            target = date(yr, mo, dy)
                    days = (target - today).days
                    if days < 0:
                        return f"{target.year}年{mo}月{dy}日は{-days}日前だったよ！"
                    lbl = f"{target.year}年{mo}月{dy}日" if yr_s else f"{mo}月{dy}日"
                    return self._format_countdown(lbl, target, today, ask_weeks)
                except ValueError:
                    pass

        # 2. 定番の年間イベント・祝日 (クリスマス・お正月・バレンタイン・七夕・ハロウィン等)
        t_low = t.lower()
        for name, mo, dy, kws, today_extra in self._ANNUAL_EVENTS:
            if any(kw in t or kw in t_low for kw in kws):
                target = self._next_annual_date(today, mo, dy, name)
                return self._format_countdown(name, target, today, ask_weeks, today_extra)

        # 3. 今月 / 月末の残り日数
        if any(k in t for k in ("今月", "こんげつ", "月末", "げつまつ")):
            last_day = calendar.monthrange(today.year, today.month)[1]
            rem = last_day - today.day
            if rem == 0:
                return f"今日（{today.month}月{today.day}日）が今月の最終日だよ！"
            return f"今月（{today.month}月は{last_day}日まで）は、今日をのぞいてあと{rem}日だよ！"

        # 4. 今年の残り日数
        if any(k in t for k in ("今年", "ことし")):
            dec31 = date(today.year, 12, 31)
            rem = (dec31 - today).days
            if rem == 0:
                return "なんと今日が今年の最終日、大晦日だよ！今年もおつかれさま！"
            return f"{today.year}年は、今日をのぞいてあと{rem}日だよ！（来年まではあと{rem + 1}日！）"

        # 5. 週末（土曜日）までの残り日数
        if any(k in t for k in ("週末", "しゅうまつ", "休みまで")):
            wd = today.weekday()
            if wd in (5, 6):
                return f"やったね、今日は{WEEKDAYS_JA[wd]}でもう週末だよ！"
            rem = 5 - wd
            sat = today + timedelta(days=rem)
            if rem == 1:
                return f"週末（{sat.month}月{sat.day}日・土曜日）まであと1日！もう明日だね！"
            return f"週末（{sat.month}月{sat.day}日・土曜日）まで、あと{rem}日だよ！"

        # 6. 特定の曜日までの残り日数 (例: 「次の日曜日まであと何日？」)
        mw = re.search(r"([月火水木金土日])曜", t)
        if mw:
            twd = self._WDAY_MAP[mw.group(1)]
            diff = (twd - today.weekday()) % 7
            wname = WEEKDAYS_JA[twd]
            if diff == 0:
                nxt = today + timedelta(days=7)
                return f"今日が{wname}だよ！次の{wname}（{nxt.month}月{nxt.day}日）まではあと7日だよ！"
            target = today + timedelta(days=diff)
            return self._format_countdown(f"次の{wname}", target, today, ask_weeks)

        return None

    # ── 確定日時・曜日応答 (0ms・カレンダー計算誤りゼロ) ──

    def build_direct_datetime_reply(self, user_text: str) -> Optional[str]:
        """
        「クリスマスまであと何日？」「明日の曜日は？」「今日何日？」「今何時？」等の
        日時・曜日・カウントダウン質問を LLM の計算ミスを完全に防いで 0ms で正確に回答する。
        """
        t = (user_text or "").strip().replace(" ", "").replace("　", "")
        if not t:
            return None
        # 天気・タイマー・メモ等の他話題は除外
        if any(k in t for k in ("天気", "気温", "雨", "タイマー", "アラーム", "覚えて", "リマイン")):
            return None

        now = datetime.now(JST)

        # 1. イベント・日付カウントダウン質問を最優先で正確回答（誕生日・記念日は個人日付なので除外）
        if not any(k in t for k in ("誕生日", "記念日")):
            cd_reply = self._build_countdown_reply(t, now)
            if cd_reply:
                return cd_reply

        if any(k in t for k in ("誕生日", "記念日")):
            return None

        # 2. 現在時刻質問
        if any(k in t for k in ("今何時", "いま何時", "今なんじ", "いまなんじ", "現在時刻", "今の時間", "いまの時間", "何時ですか", "何時？", "何時?")):
            if not any(k in t for k in ("アラーム", "起き", "寝", "開店", "閉店", "から", "まで")):
                return f"いまは{now.hour}時{now.minute}分だよ！"

        # 「〜まであと何日」「〜から何日」などの未知カウントダウンに「今日は○月○日」と誤答しないよう保護
        if any(k in t for k in ("あと", "まで", "残り", "のこり", "何日後", "何日前")):
            return None

        is_wday_q = any(k in t for k in ("何曜日", "なんようび", "曜日"))
        is_date_q = any(k in t for k in ("何日", "なんにち", "日付", "ひづけ"))
        if not (is_wday_q or is_date_q):
            return None

        if any(k in t for k in ("一昨日", "おととい")):
            offset, label, tense = -2, "一昨日", "だったよ"
        elif any(k in t for k in ("昨日", "きのう")):
            offset, label, tense = -1, "昨日", "だったよ"
        elif any(k in t for k in ("明後日", "あさって")):
            offset, label, tense = 2, "明後日", "だよ"
        elif any(k in t for k in ("明日", "あした", "あす")):
            offset, label, tense = 1, "明日", "だよ"
        else:
            offset, label, tense = 0, "今日", "だよ"

        target = now + timedelta(days=offset)
        wd = WEEKDAYS_JA[target.weekday()]
        if is_wday_q and not is_date_q:
            return f"{label}（{target.month}月{target.day}日）は{wd}{tense}！"
        return f"{label}は{target.month}月{target.day}日の{wd}{tense}！"

    # ── LLM プロンプト用リアルタイム情報生成 ──

    def build_live_context_prompt(self, user_text: str = "") -> str:
        now = datetime.now(JST)
        yest = now - timedelta(days=1)
        tom  = now + timedelta(days=1)
        dat  = now + timedelta(days=2)
        today = now.date()
        upcoming = []
        for ev_name, mo, dy in (("クリスマス", 12, 25), ("お正月", 1, 1), ("バレンタイン", 2, 14), ("七夕", 7, 7), ("ハロウィン", 10, 31)):
            td = self._next_annual_date(today, mo, dy, ev_name)
            diff = (td - today).days
            upcoming.append((diff, f"{ev_name}({mo}/{dy})まであと{diff}日"))
        upcoming.sort(key=lambda x: x[0])
        upcoming_str = " / ".join(s for _, s in upcoming[:3])

        lines = [
            f"- 現在日時: {_format_datetime_ja(now)}",
            (
                f"- 前後の日付と曜日（厳守）: "
                f"昨日={yest.month}月{yest.day}日({WEEKDAYS_JA[yest.weekday()]}) / "
                f"今日={now.month}月{now.day}日({WEEKDAYS_JA[now.weekday()]}) / "
                f"明日={tom.month}月{tom.day}日({WEEKDAYS_JA[tom.weekday()]}) / "
                f"明後日={dat.month}月{dat.day}日({WEEKDAYS_JA[dat.weekday()]})"
            ),
            f"- 直近の季節イベントまでの日数（厳守）: {upcoming_str}",
        ]

        # デバイステレメトリ
        tel = self.get_telemetry()
        if tel:
            bp = tel.get("battery_pct")
            mv = tel.get("battery_mv")
            pres = tel.get("battery_present", False)
            chg = tel.get("charging", False)
            done = tel.get("charge_done", False)
            vbus = tel.get("vbus", False)

            if pres and isinstance(bp, (int, float)) and 0 <= bp <= 100:
                if chg:
                    st = "充電中"
                elif done and vbus:
                    st = "満充電・USB給電中"
                elif vbus:
                    st = "USB接続中"
                else:
                    st = "バッテリー駆動中"
                v_str = f"・電圧{mv / 1000:.2f}V" if mv else ""
                lines.append(f"- ミーボ本体の充電・バッテリー残量: {int(bp)}%（{st}{v_str}）")
            elif vbus:
                lines.append("- ミーボ本体の充電・バッテリー: バッテリー未接続またはOFF（USB給電で動作中）")
            else:
                lines.append("- ミーボ本体の充電・バッテリー: 計測値が取得できていない")

            ssid = tel.get("ssid") or "未接続"
            rssi = tel.get("rssi")
            mode_ja = "お出かけリモート(WSS)" if tel.get("mode") == "WSS" else "自宅LAN"
            ip_str = f" / IP: {tel['ip']}" if tel.get("ip") else ""
            rssi_str = f"電波{_rssi_label(rssi)}({rssi}dBm)" if rssi else "電波不明"
            lines.append(f"- 接続中のWi-Fi (SSID): {ssid}（{rssi_str} / 通信モード: {mode_ja}{ip_str}）")

            vol = tel.get("volume")
            hf = tel.get("handsfree")
            if vol is not None:
                hf_str = "ON" if hf else "OFF"
                lines.append(f"- ミーボ本体設定: スピーカー音量 {vol}% / 自動聞き取り {hf_str}")
        else:
            lines.append("- ミーボ本体のバッテリー・Wi-Fi情報: まだ本体から受信できていない")

        # 現在地の天気（キャッシュから 0ms で取得、期限切れのみ更新）
        w = self.get_weather()
        if not w:
            w = self.refresh_weather()
        if w:
            lines.append(f"- {self._format_weather_line('現在地', w)}")

        # 特定の地名の天気を聞かれた場合のみオンデマンド検索
        if user_text:
            city = self._extract_queried_city(user_text)
            if city and (not w or city not in str(w.get("place", ""))):
                cw = self._lookup_city_weather(city)
                if cw:
                    lines.append(f"- {self._format_weather_line('質問された場所', cw)}")

        return "\n".join(lines)

    def get_dashboard_summary(self) -> dict[str, Any]:
        return {
            "now_ja": _format_datetime_ja(datetime.now(JST)),
            "telemetry": self.get_telemetry(),
            "weather": self.get_weather(),
        }


context_info = ContextManager()
