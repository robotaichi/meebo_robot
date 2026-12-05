"""
context_info.py — ミーボのリアルタイム状況・メタ情報（日時・天気・バッテリー・Wi-Fi等）管理モジュール

- 現在日時（年月日・曜日・時刻・午前/午後）を正確な JST で提供
- Open-Meteo API（完全無料・APIキー不要）で現在地＆指定都市の天気・気温・降水確率を取得＆キャッシュ
- M5Stack CoreS3 から WebSocket 経由で届く実機テレメトリ（AXP2101バッテリー残量・充電状態・Wi-Fi SSID・電波強度・音量など）を保持
- LLM のシステムプロンプトに注入するリアルタイム情報ブロックを生成
"""

import logging
import os
import re
import threading
import time
from datetime import datetime, timedelta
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

    # ── 確定日時・曜日応答 (0ms・カレンダー計算誤りゼロ) ──

    def build_direct_datetime_reply(self, user_text: str) -> Optional[str]:
        """
        「明日の曜日は？」「今日何日？」「今何時？」等の直接的な日時・曜日質問を
        LLM の曜日計算ミスを完全に防いで 0ms で正確に回答する。
        """
        t = (user_text or "").strip().replace(" ", "").replace("　", "")
        if not t:
            return None
        # 誕生日・記念日・天気・タイマー等の他話題は除外
        if any(k in t for k in ("誕生日", "記念日", "天気", "気温", "雨", "タイマー", "アラーム", "覚えて", "リマイン")):
            return None

        now = datetime.now(JST)

        # 現在時刻質問
        if any(k in t for k in ("今何時", "いま何時", "今なんじ", "いまなんじ", "現在時刻", "今の時間", "いまの時間", "何時ですか", "何時？", "何時?")):
            if not any(k in t for k in ("アラーム", "起き", "寝", "開店", "閉店", "から", "まで")):
                return f"いまは{now.hour}時{now.minute}分だよ！"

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
        lines = [
            f"- 現在日時: {_format_datetime_ja(now)}",
            (
                f"- 前後の日付と曜日（厳守）: "
                f"昨日={yest.month}月{yest.day}日({WEEKDAYS_JA[yest.weekday()]}) / "
                f"今日={now.month}月{now.day}日({WEEKDAYS_JA[now.weekday()]}) / "
                f"明日={tom.month}月{tom.day}日({WEEKDAYS_JA[tom.weekday()]}) / "
                f"明後日={dat.month}月{dat.day}日({WEEKDAYS_JA[dat.weekday()]})"
            ),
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
