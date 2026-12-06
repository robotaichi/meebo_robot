"""
web_search.py — ミーボの自動オンデマンド・ネット検索モジュール（完全無料・APIキー不要）

映画の公開情報・最新ニュース・知らない用語や人物・最新のイベント情報など、
ローカルLLMが知らない/古い情報になりやすい質問を自動判定し、
- Bing Web RSS (日本語一般ウェブ検索 + スニペット)
- Google News JP RSS (最新ニュース・トピック検索)
- Yahoo!ニュース JP RSS (国内トップニュース)
- Wikipedia JP API (人物・作品・用語の正確な概要)
を Keep-Alive + 並列フェッチで高速取得して LLM のコンテキストへ注入する。
"""

from __future__ import annotations

import html
import logging
import re
import threading
import time
import xml.etree.ElementTree as ET
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime
from email.utils import parsedate_to_datetime
from typing import Optional
from zoneinfo import ZoneInfo

import httpx

log = logging.getLogger("miibo.web_search")

JST = ZoneInfo("Asia/Tokyo")
CACHE_TTL_SEC = 300.0
HTTP_TIMEOUT_SEC = 2.8

_client_lock = threading.Lock()
_http_client: Optional[httpx.Client] = None
_cache_lock = threading.Lock()
_cache: dict[tuple[str, str], tuple[float, str]] = {}
_last_news_headlines: list[str] = []
_last_news_ts: float = 0.0

_HEADERS = {
    "User-Agent": (
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36"
    ),
    "Accept-Language": "ja,en-US;q=0.8,en;q=0.5",
}


def _get_client() -> httpx.Client:
    global _http_client
    with _client_lock:
        if _http_client is None or _http_client.is_closed:
            _http_client = httpx.Client(
                timeout=HTTP_TIMEOUT_SEC,
                follow_redirects=True,
                headers=_HEADERS,
                limits=httpx.Limits(max_keepalive_connections=6, max_connections=10),
            )
        return _http_client


# ── 自動検索トリガー判定 ──

_SKIP_LOCAL_KEYWORDS = (
    "バッテリー", "充電", "電池残量", "wi-fi", "wifi", "ワイファイ", "ssid",
    "音量", "ボリューム", "タイマー", "アラーム", "リマインダ", "リマインド",
    "モノマネ", "ものまね", "ダジャレ", "だじゃれ", "しりとり", "なぞなぞ",
    "じゃんけん", "ジャンケン", "早口言葉", "ツンデレ", "関西弁", "褒めて", "ほめて",
    "おやすみ", "おきて", "起きて", "おはよう", "こんにちは", "こんばんは", "ただいま",
    "覚えて", "おぼえて", "忘れて", "わすれて", "私の名前", "僕の名前", "俺の名前",
)

_EXPLICIT_SEARCH_KEYWORDS = (
    "調べて", "しらべて", "検索", "けんさく", "ググって", "ぐぐって",
    "ネットで", "ウェブで", "webで", "調べてみて", "しらべてみて",
)

_NEWS_KEYWORDS = (
    "ニュース", "にゅーす", "最新ニュース", "今日のニュース", "時事", "速報",
    "トレンド", "話題の出来事", "最近あった", "世の中", "何が起きて",
)

_DETAIL_KEYWORDS = (
    "詳細", "しょうさい", "詳しく", "くわしく", "じっくり", "しっかり",
    "まとめて", "原稿", "アナウンサー", "キャスター", "読み上げ", "ニュース番組",
    "長めに", "もっと教えて", "もっと詳しく", "どういうこと", "内容を教えて",
)

_LATEST_INFO_KEYWORDS = (
    "映画", "公開日", "公開中", "公開予定", "上映", "ロードショー", "劇場版",
    "新作", "最新作", "最新情報", "最新", "発売", "発売日", "新曲", "新アルバム",
    "ドラマ", "アニメ", "ゲーム", "漫画", "マンガ", "小説", "ライブ", "コンサート",
    "イベント", "チケット", "展示", "フェス", "オープン", "開店", "閉店",
    "試合", "試合結果", "勝った", "負けた", "優勝", "順位", "ランキング", "興行収入",
    "株価", "為替", "ドル円", "円相場", "日経平均", "ビットコイン", "物価",
    "値段", "価格", "いくら", "営業時間", "アクセス", "最寄り",
    "監督", "主演", "出演", "キャスト", "声優", "主題歌", "あらすじ", "作者",
    "2025", "2026", "2027", "今年公開", "来年公開", "今月公開", "今話題", "いま流行",
)

_RECOMMEND_KEYWORDS = (
    "おすすめ", "オススメ", "お薦め", "お奨め", "人気", "話題", "流行", "ランキング",
    "名作", "名曲", "ヒット", "定番", "神曲", "神アニメ", "面白い", "おもしろい", "泣ける", "感動する",
)

_MEDIA_KEYWORDS = (
    "映画", "劇場版", "曲", "歌", "音楽", "ソング", "ドラマ", "アニメ",
    "漫画", "マンガ", "本", "小説", "ゲーム", "アーティスト", "バンド",
)

_KNOWLEDGE_PATTERNS = (
    re.compile(r"(.{2,})って(?:何|なに|なん|誰|だれ|どんな|どういう|いつ|どこ)"),
    re.compile(r"(.{2,})とは(?:何|なに|なん|どんな|？|\?|$)"),
    re.compile(r"(?:いつ|何年|何月|何日)(?:公開|発売|放送|開催|オープン|始まった|生まれた|できた)"),
    re.compile(r"(?:誰が|だれが|どこで|どこにある|なんで|どうして|なぜ).{2,}"),
    re.compile(r"(.{2,})(?:の意味|の由来|のあらすじ|の正体|について教えて|を知ってる|知ってる？|しってる？)"),
)


def _recent_had_news(recent_history: list | None) -> bool:
    if (time.time() - _last_news_ts) <= 180.0 and _last_news_headlines:
        if not recent_history:
            return True
        tail = " ".join(str(m.get("content", "")) for m in recent_history[-4:])
        if any(k in tail for k in ("ニュース", "利上げ", "速報", "報道", "発表", "出没", "事件", "記事", "調べ")):
            return True
    if not recent_history:
        return False
    tail_u = " ".join(str(m.get("content", "")) for m in recent_history[-3:])
    return any(k in tail_u for k in ("ニュース", "速報", "最新ニュース", "今日のニュース"))


def should_search(user_text: str, recent_history: list | None = None) -> Optional[str]:
    """
    発話がネット検索を必要とするか判定する。
    戻り値:
      - "news_detail": アナウンサー原稿風のニュース詳細要約検索
      - "news":        最新ニュース検索
      - "web":         最新情報・映画公開・発売・一般Web検索
      - "wiki":        人物・用語・作品などの知識検索 (+ Bing Web 併用)
      - None:          通常の雑談・ローカル情報（検索不要）
    """
    raw = (user_text or "").strip()
    if not raw:
        return None
    compact = re.sub(r"[\s　]+", "", raw)
    low = compact.lower()

    explicit = any(k in low for k in _EXPLICIT_SEARCH_KEYWORDS)
    wants_detail = any(k in compact for k in _DETAIL_KEYWORDS)

    # ニュース系は最優先（詳細指定があればキャスター原稿モード）
    if any(k in low for k in _NEWS_KEYWORDS):
        return "news_detail" if wants_detail else "news"

    # 直前がニュース話題で「もっと詳しく」「詳細に教えて」等の追質問が来た場合
    if wants_detail and _recent_had_news(recent_history):
        return "news_detail"

    if not explicit:
        # 短すぎる相槌・挨拶・ローカル本体操作は検索しない
        if len(compact) <= 5:
            return None
        if any(k in low for k in _SKIP_LOCAL_KEYWORDS):
            return None
        # ローカル天気・日時・単純カウントダウンは context_info が即答するため除外
        if any(k in compact for k in ("天気", "気温", "降水", "今何時", "何曜日", "今日何日", "明日何日")):
            return None
        # 個人的な記憶（家族・誕生日・記念日）はスプレッドシート記憶メモ優先
        if any(k in compact for k in ("誕生日", "記念日", "たいち", "ななえ", "ミーボ", "みーぼ")) and not any(
            k in compact for k in ("映画", "公開", "発売", "最新", "優勝", "試合", "ランキング")
        ):
            return None

    # おすすめの映画・曲・アニメ・ドラマ等は専用「具体名必須」検索モードへ!
    if any(k in compact for k in _RECOMMEND_KEYWORDS) and any(k in compact for k in _MEDIA_KEYWORDS):
        return "recommend"

    if explicit:
        return "web"

    if any(k in low for k in _LATEST_INFO_KEYWORDS):
        return "web"

    for pat in _KNOWLEDGE_PATTERNS:
        if pat.search(compact):
            return "wiki"

    return None


def _clean_html(text: str) -> str:
    if not text:
        return ""
    s = html.unescape(text)
    s = re.sub(r"<[^>]+>", " ", s)
    s = re.sub(r"https?://\S+", "", s)
    s = re.sub(r"\s+", " ", s).strip()
    return s


def _format_pubdate_ja(pub_str: Optional[str]) -> str:
    if not pub_str:
        return ""
    try:
        dt = parsedate_to_datetime(pub_str)
        if dt.tzinfo is not None:
            dt = dt.astimezone(JST)
        return f"{dt.month}/{dt.day}"
    except Exception:
        return ""


def _build_search_query(user_text: str, mode: str) -> str:
    """話し言葉のフィラーを取り除いて検索エンジンに最適な日本語クエリへ整形する。"""
    q = (user_text or "").strip()
    # 先頭の呼びかけ除去
    q = re.sub(r"^(?:ねえ|なあ|ちょっと|あの|えっと|ミーボ|みーぼ)[、,\s　]*", "", q)
    # 末尾の依頼・疑問フレーズ除去
    q = re.sub(
        r"(?:を)?(?:ネットで|ウェブで|webで|ちょっと)?(?:調べてみて|調べて|しらべてみて|しらべて|検索して|ググって|読み上げて|読んで|要約して|話して|伝えて|聞かせて|教えて(?:ください|くれ|ね|よ)?|知ってる|しってる|かな|ですか|でしょうか|なの|ってなに|って何|ってだれ|って誰|とは)[？?！!。]*$",
        "",
        q,
        flags=re.IGNORECASE,
    )
    q = re.sub(r"(?:ネットで|ウェブで|webで)", " ", q, flags=re.IGNORECASE)
    q = re.sub(r"[？?！!。、,「」『』]", " ", q)
    q = re.sub(r"\s+", " ", q).strip()

    if mode in ("news", "news_detail"):
        # 汎用「今日の最新ニュースを詳細に教えて」等なら空文字扱いにしてトップニュース＋深掘り取得
        core = re.sub(
            r"(?:(?:今日|きょう|最新|いま|今|最近|話題|トップ|国内|日本|それ|その|さっき|今の)(?:の)?)*"
            r"(?:ニュース|にゅーす|速報|トレンド|出来事|記事)?(?:を|について|の)?",
            "",
            q,
            count=1,
        ).strip()
        core = re.sub(
            r"(?:詳細|しょうさい|詳しく|くわしく|じっくり|しっかり|まとめて|原稿|アナウンサー|キャスター|読み上げ|ニュース番組|長め|もっと|みたい)(?:に|で|して|って|みたいに|ふうに|風に)?",
            "",
            core,
        ).strip()
        core = re.sub(r"(?:ニュース|にゅーす|速報|トレンド|出来事|記事)", "", core).strip()
        core = re.sub(r"^(?:の|を|について|それ|その)+|(?:の|を|について|って)+$", "", core).strip()
        return core

    # 先頭の「今話題の」「最近人気の」などの曖昧修飾語を整理して検索精度アップ
    q = re.sub(r"^(?:いま|今|最近|現在)(?:の|話題の|人気の)?\s*", "", q).strip()
    # 映画・公開・新作などで年指定がなければ現在年を補って鮮度を上げる
    now_year = datetime.now(JST).year
    if any(k in q for k in ("公開中", "公開予定", "最新作", "新作", "ランキング", "映画")) and not re.search(r"20\d{2}", q):
        q = f"{q} {now_year}"
    return q or (user_text or "").strip()


# ── 各ソースフェッチャー ──

def _fetch_yahoo_news_top(limit: int = 5) -> list[dict]:
    items = []
    try:
        r = _get_client().get("https://news.yahoo.co.jp/rss/topics/top-picks.xml")
        if r.status_code != 200 or "<item>" not in r.text:
            return []
        root = ET.fromstring(r.text)
        for it in root.findall(".//item")[:limit]:
            title = _clean_html(it.findtext("title") or "")
            date_s = _format_pubdate_ja(it.findtext("pubDate"))
            if title:
                items.append({"source": "Yahoo!ニュース", "date": date_s, "title": title, "snippet": ""})
    except Exception as e:
        log.debug(f"Yahoo News RSS failed: {e}")
    return items


def _fetch_google_news(query: str = "", limit: int = 5) -> list[dict]:
    items = []
    try:
        if query:
            url = "https://news.google.com/rss/search"
            params = {"q": query, "hl": "ja", "gl": "JP", "ceid": "JP:ja"}
        else:
            url = "https://news.google.com/rss"
            params = {"hl": "ja", "gl": "JP", "ceid": "JP:ja"}
        r = _get_client().get(url, params=params)
        if r.status_code != 200 or "<item>" not in r.text:
            return []
        root = ET.fromstring(r.text)
        for it in root.findall(".//item")[:limit]:
            title = _clean_html(it.findtext("title") or "")
            date_s = _format_pubdate_ja(it.findtext("pubDate"))
            if title:
                items.append({"source": "Googleニュース", "date": date_s, "title": title, "snippet": ""})
    except Exception as e:
        log.debug(f"Google News RSS failed ({query!r}): {e}")
    return items


def _fetch_bing_web(query: str, limit: int = 4) -> list[dict]:
    if not query:
        return []
    items = []
    try:
        r = _get_client().get(
            "https://www.bing.com/search",
            params={"q": query, "format": "rss", "setlang": "ja", "cc": "JP"},
        )
        if r.status_code != 200 or "<item>" not in r.text:
            return []
        root = ET.fromstring(r.text)
        for it in root.findall(".//item")[:limit]:
            title = _clean_html(it.findtext("title") or "")
            desc = _clean_html(it.findtext("description") or "")
            if title or desc:
                items.append({"source": "Web", "date": "", "title": title, "snippet": desc[:130]})
    except Exception as e:
        log.debug(f"Bing Web RSS failed ({query!r}): {e}")
    return items


def _fetch_wikipedia_ja(query: str) -> list[dict]:
    if not query:
        return []
    # 「○○って何」等のノイズを落とした短い見出しで検索
    clean_q = re.sub(r"\s*20\d{2}$", "", query).strip()
    if not clean_q:
        return []
    items = []
    try:
        r = _get_client().get(
            "https://ja.wikipedia.org/w/api.php",
            params={
                "action": "query",
                "generator": "search",
                "gsrsearch": clean_q,
                "gsrlimit": 2,
                "prop": "extracts",
                "exintro": 1,
                "explaintext": 1,
                "exsentences": 4,
                "format": "json",
            },
        )
        if r.status_code != 200:
            return []
        pages = (r.json().get("query") or {}).get("pages") or {}
        for p in sorted(pages.values(), key=lambda x: x.get("index", 99)):
            title = str(p.get("title") or "").strip()
            extract = _clean_html(str(p.get("extract") or ""))
            if title and extract:
                items.append({"source": "Wikipedia", "date": "", "title": title, "snippet": extract[:260]})
    except Exception as e:
        log.debug(f"Wikipedia JP API failed ({query!r}): {e}")
    return items


def _format_results(query: str, mode: str, items: list[dict], max_items: int = 5) -> str:
    if not items:
        return ""
    is_detail = (mode == "news_detail")
    is_rec = (mode == "recommend")
    max_line_len = 220 if (is_detail or is_rec) else 165
    max_total = 1050 if (is_detail or is_rec) else 680
    seen: set[str] = set()
    lines: list[str] = []
    total_chars = 0
    for it in items:
        title = (it.get("title") or "").strip()
        snippet = (it.get("snippet") or "").strip()
        # 漢字の意味辞典記事（「お勧め/お薦め の違い」等）を除外
        if any(bad in title for bad in ("の違い", "漢字別", "意味と違い", "意味や使い方")):
            continue
        key = re.sub(r"[\s・\-|｜/]+", "", title[:18]).lower()
        if not title or key in seen:
            continue
        seen.add(key)
        date_tag = f"[{it['date']}] " if it.get("date") else ""
        if snippet:
            line = f"- {date_tag}{title}: {snippet}"
        else:
            line = f"- {date_tag}{title}"
        if len(line) > max_line_len:
            line = line[: max_line_len - 1] + "…"
        lines.append(line)
        total_chars += len(line)
        if len(lines) >= max_items or total_chars >= max_total:
            break

    if not lines:
        return ""
    label = f"検索キーワード「{query}」" if query else "今日の国内最新ニュース"
    if is_detail:
        return (
            f"# 最新のネット検索結果【ニュース詳細・キャスター原稿モード】（{label}・以下の正確な事実をニュース番組のアナウンサー原稿のように分かりやすく構成し、ミーボらしく可愛く読み上げること）\n"
            + "\n".join(lines)
        )
    if is_rec:
        return (
            f"# 最新のネット検索結果【おすすめ・具体名必須モード】（{label}・以下の最新ランキングや話題作から必ず具体的な作品名・曲名・アーティスト名を2〜3個はっきり挙げて、それぞれの魅力を一言添えて紹介すること！）\n"
            + "\n".join(lines)
        )
    return (
        f"# 最新のネット検索結果（{label}・必ずこの検索結果の事実を優先して答えること）\n"
        + "\n".join(lines)
    )


def _fetch_bing_web_deep(query: str, limit: int = 3) -> list[dict]:
    """ニュース詳細モード用: より長いスニペット (最大190文字) を取得する。"""
    if not query:
        return []
    items = []
    try:
        r = _get_client().get(
            "https://www.bing.com/search",
            params={"q": query, "format": "rss", "setlang": "ja", "cc": "JP"},
        )
        if r.status_code != 200 or "<item>" not in r.text:
            return []
        root = ET.fromstring(r.text)
        for it in root.findall(".//item")[:limit]:
            title = _clean_html(it.findtext("title") or "")
            desc = _clean_html(it.findtext("description") or "")
            if title or desc:
                items.append({"source": "Web詳細", "date": "", "title": title, "snippet": desc[:190]})
    except Exception as e:
        log.debug(f"Bing Web deep RSS failed ({query!r}): {e}")
    return items


def search_for_context(user_text: str, recent_history: list | None = None) -> str:
    """
    発話に応じて必要なネット検索を並列実行し、LLM プロンプト注入用の文字列を返す。
    検索不要または結果なしの場合は空文字列を返す。
    """
    global _last_news_headlines, _last_news_ts
    mode = should_search(user_text, recent_history)
    if not mode:
        return ""

    query = _build_search_query(user_text, mode)
    cache_key = (mode, query)
    now = time.time()
    with _cache_lock:
        hit = _cache.get(cache_key)
        if hit and (now - hit[0]) < CACHE_TTL_SEC:
            log.info(f"Web search cache hit ({mode}: {query!r})")
            return hit[1]

    t0 = time.perf_counter()
    tasks = []
    if mode == "news":
        if not query:
            tasks = [(_fetch_yahoo_news_top, (4,)), (_fetch_google_news, ("", 4))]
        else:
            tasks = [(_fetch_google_news, (query, 4)), (_fetch_bing_web, (f"{query} ニュース", 3))]
    elif mode == "news_detail":
        if not query:
            tasks = [(_fetch_yahoo_news_top, (4,)), (_fetch_google_news, ("", 4))]
        else:
            tasks = [(_fetch_google_news, (query, 4)), (_fetch_bing_web_deep, (f"{query} ニュース 詳細", 4))]
    elif mode == "recommend":
        # 具体的な作品名・曲名が確実に取れるチャート/ランキング検索を並列実行（「お勧め」の漢字辞典ノイズを回避！）
        now_y = datetime.now(JST).year
        clean_topic = re.sub(r"(?:おすすめ|オススメ|お薦め|お奨め)(?:の)?", "", query).strip()
        if any(k in user_text for k in ("映画", "劇場版")):
            tasks = [
                (_fetch_google_news, ("週末 映画動員ランキング 1位", 5)),
                (_fetch_google_news, (f"{clean_topic or '映画'} ランキング 話題作 {now_y}", 4)),
            ]
        elif any(k in user_text for k in ("曲", "歌", "音楽", "ソング", "アーティスト", "バンド")):
            tasks = [
                (_fetch_google_news, ("オリコン 週間 ストリーミング ランキング 1位", 4)),
                (_fetch_google_news, ("オリコン 週間 デジタルシングル ランキング 1位", 4)),
                (_fetch_google_news, ("Billboard JAPAN Hot 100 1位", 3)),
            ]
            if clean_topic and not re.fullmatch(r"(?:曲|歌|音楽|ソング|人気(?:の)?(?:曲|歌))", clean_topic):
                tasks.append((_fetch_google_news, (f"{clean_topic} 代表曲 人気曲", 3)))
        else:
            rec_q = f"{clean_topic or query} 人気 ランキング 1位 {now_y}".strip()
            tasks = [(_fetch_google_news, (rec_q, 5)), (_fetch_bing_web_deep, (rec_q, 4))]
    elif mode == "wiki":
        tasks = [(_fetch_wikipedia_ja, (query,)), (_fetch_bing_web, (query, 3))]
    else:
        # 映画公開・最新情報・一般検索: Bing Web + Google News を並列で取り鮮度と網羅性を両立
        tasks = [(_fetch_bing_web, (query, 4)), (_fetch_google_news, (query, 4))]

    merged: list[dict] = []
    results_by_idx: dict[int, list[dict]] = {}
    with ThreadPoolExecutor(max_workers=len(tasks)) as pool:
        futs = {pool.submit(fn, *args): idx for idx, (fn, args) in enumerate(tasks)}
        for fut in as_completed(futs, timeout=HTTP_TIMEOUT_SEC + 0.5):
            idx = futs[fut]
            try:
                results_by_idx[idx] = fut.result() or []
            except Exception as e:
                log.debug(f"Web search worker {idx} error: {e}")
                results_by_idx[idx] = []

    # ソースを交互に混ぜて偏りを防ぐ
    lists = [results_by_idx.get(i, []) for i in range(len(tasks))]
    max_len = max((len(lst) for lst in lists), default=0)
    for k in range(max_len):
        for lst in lists:
            if k < len(lst):
                merged.append(lst[k])

    # ニュース系は直近見出しを記憶（「もっと詳しく」追質問やトップニュース深掘り用）
    if mode in ("news", "news_detail") and merged:
        _last_news_headlines = [it["title"] for it in merged[:4] if it.get("title")]
        _last_news_ts = now

    # news_detail で汎用トップニュースの場合は、上位2トピックの詳細スニペットを並列で追加取得！
    if mode == "news_detail" and not query and merged:
        top_queries = []
        for it in merged:
            t = re.sub(r"\s*[-|｜]\s*[^-|｜]{2,20}$", "", it.get("title") or "").strip()
            if t and t not in top_queries:
                top_queries.append(t[:32])
            if len(top_queries) >= 2:
                break
        if top_queries:
            detail_items: list[dict] = []
            try:
                with ThreadPoolExecutor(max_workers=len(top_queries)) as pool:
                    futs = [pool.submit(_fetch_bing_web_deep, tq, 2) for tq in top_queries]
                    for fut in as_completed(futs, timeout=2.2):
                        try:
                            detail_items.extend(fut.result() or [])
                        except Exception:
                            pass
            except Exception:
                pass
            # 詳細スニペット付きを先頭寄りに混ぜてキャスター原稿の情報量を大幅アップ
            merged = detail_items[:4] + merged

    formatted = _format_results(query, mode, merged, max_items=6 if mode in ("news_detail", "recommend") else 5)
    ms = int((time.perf_counter() - t0) * 1000)
    log.info(f"Web search ({mode}: {query!r}) -> {len(merged)} raw items in {ms}ms")

    if formatted:
        try:
            import tts as _tts
            _tts.register_readings_from_text(formatted)
        except Exception:
            pass
        with _cache_lock:
            _cache[cache_key] = (now, formatted)
            # キャッシュ肥大防止
            if len(_cache) > 80:
                oldest = min(_cache.items(), key=lambda kv: kv[1][0])[0]
                _cache.pop(oldest, None)

    return formatted
