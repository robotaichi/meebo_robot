"""
mood_scene.py — ミーボの「気分 (Mood)」と「会話文脈に応じたイベント・天気・時間帯演出 (Scene)」エンジン

気分 (mood):
  - normal  : ふつう（かわいいまばたき）
  - happy   : ごきげん・笑顔（score >= 30、超ごきげん時は口笛を吹く！）
  - sad     : 悲しい・泣いちゃう（涙アニメーション）
  - angry   : 怒り・プンプン（怒り眉＋💢アニメーション）

イベント・天気・時間帯シーン (scene — 会話の文脈に応じて発生):
  - birthday  : 誕生日（紙吹雪＋パーティーハット）
  - christmas : クリスマス（雪＋サンタ帽＋イルミネーション）
  - tanabata  : 七夕（星空＋天の川＋カラフル短冊）
  - night     : 夜・夜空（三日月＋きらめく星）
  - sunny     : 快晴（太陽＋空を飛ぶかわいい鳥）
  - rain      : 雨（ザーザー降る雨＋かわいい傘）
  - typhoon   : 台風・強風（ビュービュー斜め風＋目が回る渦巻き目）
"""

import logging
import threading
import time
from datetime import datetime
from typing import Optional
from zoneinfo import ZoneInfo

log = logging.getLogger("miibo.mood")

JST = ZoneInfo("Asia/Tokyo")

# ── 気分変動キーワード ──

_ANGRY_WORDS = (
    "バカ", "ばか", "馬鹿", "アホ", "あほ", "うるさい", "黙れ", "だまれ",
    "うざい", "ウザい", "ポンコツ", "ぽんこつ", "使えない", "つかえない",
    "むかつく", "ムカつく", "あっち行け", "あっちいけ", "消えろ", "きえろ",
    "最低", "最悪", "クズ", "ゴミ", "ごみ", "おこ", "怒", "むー",
)

_SAD_WORDS = (
    "嫌い", "きらい", "大嫌い", "だいきらい", "ひどい", "酷い", "悲しい", "かなしい",
    "さみしい", "寂しい", "つらい", "辛い", "泣く", "なく", "泣いちゃ", "いじわる",
    "意地悪", "もう遊ばない", "ばいばい", "さよなら", "ダメ", "だめ", "嫌だ", "いやだ",
    "しんどい", "疲れ", "つかれ", "落ち込", "ショック",
)

_APOLOGY_WORDS = (
    "ごめん", "ごめんなさい", "悪かった", "わるかった", "許して", "ゆるして",
    "仲直り", "なかなおり", "よしよし", "なでなで", "嘘だよ", "うそだよ", "冗談", "大丈夫",
)

_HAPPY_WORDS = (
    "かわいい", "可愛い", "カワイイ", "すごい", "凄い", "えらい", "偉い", "天才",
    "大好き", "だいすき", "好き", "すき", "ありがとう", "ありがと", "楽しい", "たのしい",
    "うれしい", "嬉しい", "最高", "さいこう", "面白い", "おもしろい", "やった", "わーい",
    "おめでとう", "いいね", "いい子", "素敵", "すてき", "ハッピー", "幸せ", "しあわせ",
    "かっこいい", "頭いい", "おりこう", "褒めて", "ほめて", "歌って", "うたって",
    "笑顔", "えがお", "にっこり", "ニコニコ", "ごきげん", "口笛", "くちぶえ",
    "誕生日", "たんじょうび", "バースデー", "クリスマス", "メリークリスマス",
)

# ── 会話文脈イベント・シーン判定キーワード ──

_SCENE_RULES: list[tuple[str, tuple[str, ...]]] = [
    ("christmas", ("クリスマス", "サンタ", "トナカイ", "となかい", "赤鼻", "あかはな", "ジングルベル", "じんぐるべる", "きよしこの", "サイレントナイト", "あわてんぼう", "ウィーウィッシュ", "ウィッシュユー", "we wish", "We Wish", "メリークリスマス", "クリスマスツリー", "イブ")),
    ("birthday", ("誕生日", "たんじょうび", "バースデー", "ハッピーバースデー", "歳になった", "才になった")),
    ("celebrate", ("お祝い", "おいわい", "祝って", "いわって", "クラッカー", "乾杯", "かんぱい", "合格", "優勝", "記念日", "おめでとう")),
    ("tanabata", ("七夕", "たなばた", "織姫", "おりひめ", "彦星", "ひこぼし", "天の川", "あまのがわ", "短冊", "たんざく")),
    ("thunder", ("雷雨", "らいう", "雷", "かみなり", "カミナリ", "稲妻", "いなずま", "ゴロゴロ", "落雷", "サンダー")),
    ("typhoon", ("台風", "たいふう", "暴風", "嵐", "あらし", "ビュービュー", "強風", "目が回る", "めがまわる", "目がまわ")),
    ("snow", ("大雪", "吹雪", "ふぶき", "雪だるま", "ゆきだるま", "雪合戦", "粉雪", "雪景色", "雪が降", "雪降", "雪")),
    ("heavy_rain", ("強い雨", "激しい雨", "どしゃ降り", "土砂降り", "豪雨", "バケツをひっくり返した")),
    ("light_rain", ("弱い雨", "小雨", "こさめ", "霧雨", "きりさめ", "パラパラ雨")),
    ("rain", ("雨", "あめ", "ザーザー", "ざーざー", "傘", "かさ", "梅雨", "にわか雨")),
    ("sunny_cloudy", ("晴れ時々くもり", "晴れ時々曇", "晴れのちくもり", "晴れのち曇", "くもり時々晴れ", "曇り時々晴れ", "くもりのち晴れ", "曇りのち晴れ")),
    ("sunny", ("快晴", "かいせい", "いい天気", "晴天", "青空", "あおぞら", "晴れ", "はれ", "ぽかぽか", "ピクニック", "鳥が飛")),
    ("cloudy", ("くもり", "曇り", "どんより")),
    ("night", ("夜空", "よぞら", "星空", "ほしぞら", "三日月", "満月", "お月様", "こんばんは", "夜だね", "ねむい", "眠い", "星がきれい")),
    # 食事・食べ物の話題: 話に出た「その1品だけ」を専用シーンとして表示・もぐもぐ食べる!
    ("eating_ramen",   ("ラーメン", "らーめん", "うどん", "そば", "パスタ", "スパゲッティ", "麺", "カップ麺", "焼きそば")),
    ("eating_sushi",   ("お寿司", "寿司", "すし", "まぐろ", "サーモン", "刺身", "回転寿司")),
    ("eating_curry",   ("カレー", "かれー", "カレーライス", "シチュー", "ハヤシライス", "オムライス")),
    ("eating_pizza",   ("ピザ", "ぴざ")),
    ("eating_burger",  ("ハンバーガー", "バーガー", "マック", "マクドナルド", "ハンバーグ", "ステーキ", "焼肉", "やきにく", "唐揚げ", "からあげ", "とんかつ", "肉")),
    ("eating_cake",    ("ショートケーキ", "ケーキ", "スイーツ", "デザート", "いちご", "苺", "プリン", "パフェ", "アイス", "アイスクリーム", "チョコ")),
    ("eating_donut",   ("ドーナツ", "どーなつ", "パン", "クッキー", "たこ焼き", "たい焼き", "おやつ")),
    ("eating_apple",   ("りんご", "リンゴ", "林檎", "アップル", "果物", "フルーツ")),
    ("eating_onigiri", ("おにぎり", "おむすび", "お弁当", "弁当", "白米", "お米", "和食")),
    ("eating_electric", (
        "ごはん", "ご飯", "食事", "食べる", "食べた", "食べて", "食べよう", "食べたい", "たべたい", "たべる", "たべた",
        "お腹すいた", "おなかすいた", "腹減った", "腹へった", "はらへった", "お腹ぺこ", "おなかぺこ",
        "おいしい", "美味しい", "うまい", "美味い", "もぐもぐ", "いただきま", "ごちそうさま",
        "ランチ", "ディナー", "朝ごはん", "昼ごはん", "夜ごはん", "晩ごはん", "夕飯", "食べ物",
    )),
]

_WEATHER_TALK_WORDS = ("天気", "てんき", "気温", "外", "空", "そら")

_SLEEP_COMMANDS = (
    "おやすみモード", "お休みモード", "ねんねモード", "スリープモード",
    "寝てて", "ねてて", "ねんねして", "眠ってて", "おやすみなさい",
    "仕事するから静かにして", "在宅勤務", "会議だから静かにして", "静かにしてて", "おやすみ",
)


def is_sleep_command(text: str) -> bool:
    t = (text or "").strip().replace(" ", "").replace("　", "")
    # 「おやすみモード」や「おやすみ」などの睡眠コマンドを検出（「おやすみって何」等の質問は除外）
    if "?" in t or "？" in t:
        return False
    return any(k in t for k in _SLEEP_COMMANDS)


class MoodSceneManager:
    def __init__(self):
        self._lock = threading.Lock()
        self.score: int = 15          # -100 .. +100
        self.mood: str = "normal"     # normal | happy | sad | angry
        self.last_update_ts: float = time.time()
        self.last_whistle_ts: float = 0.0
        self.active_scene: str = "none"
        self.scene_until_ts: float = 0.0
        self.reason: str = "ふつう"

    def _apply_decay_locked(self):
        """時間経過で極端な気分を少しずつ通常 (+10) へ自然回復させる。"""
        now = time.time()
        elapsed = now - self.last_update_ts
        if elapsed < 45.0:
            return
        steps = int(elapsed // 45.0)
        if steps <= 0:
            return
        target = 10
        for _ in range(min(steps, 10)):
            if self.score > target:
                self.score = max(target, self.score - 6)
            elif self.score < target:
                self.score = min(target, self.score + 8)
        self.last_update_ts = now
        if -18 < self.score < 28:
            self.mood = "normal"
            self.reason = "落ち着いてきた"
        elif self.score >= 28:
            self.mood = "happy"

    def analyze_user_turn(self, user_text: str, current_weather: Optional[dict] = None) -> dict:
        """
        ユーザー発話の内容から気分を更新し、会話文脈に応じたイベント演出シーンを判定する。
        戻り値: {"mood", "score", "scene", "should_whistle", "reason"}
        """
        text = (user_text or "").strip()
        now = time.time()
        should_whistle = False

        with self._lock:
            self._apply_decay_locked()

            has_apology = any(w in text for w in _APOLOGY_WORDS)
            has_angry = any(w in text for w in _ANGRY_WORDS)
            has_sad = any(w in text for w in _SAD_WORDS)
            has_happy = any(w in text for w in _HAPPY_WORDS)

            if has_apology and self.score < 10:
                self.score = 20
                self.mood = "normal"
                self.reason = "仲直りした"
            elif has_angry:
                self.score = max(-100, self.score - 45)
                self.mood = "angry"
                self.reason = "ひどいことを言われてプンプン"
            elif has_sad:
                self.score = max(-100, self.score - 40)
                self.mood = "sad"
                self.reason = "悲しくて泣きそう"
            elif has_happy:
                self.score = min(100, self.score + 30)
                self.mood = "happy"
                self.reason = "楽しくてごきげん"
            else:
                # 通常の会話でも少しずつごきげん寄りへ回復
                if self.score < 10:
                    self.score = min(10, self.score + 8)
                    if self.score > -18:
                        self.mood = "normal"
                        self.reason = "ふつう"
                else:
                    self.score = min(45, self.score + 3)

            # 超ごきげん (score >= 60) ならたまに口笛を吹く (クールダウン 55 秒)
            if self.mood == "happy" and self.score >= 60 and (now - self.last_whistle_ts) >= 55.0:
                should_whistle = True
                self.last_whistle_ts = now

            self.last_update_ts = now
            cur_mood = self.mood
            cur_score = self.score
            cur_reason = self.reason

        scene = self.detect_scene(text, current_weather=current_weather)
        # 誕生日＋お祝い同時言及は誕生日優先（「お祝いして！」単独なら celebrate クラッカー演出）
        if scene == "celebrate" and any(k in text for k in ("誕生日", "たんじょうび", "バースデー")):
            scene = "birthday"
        if scene != "none":
            with self._lock:
                self.active_scene = scene
                self.scene_until_ts = now + 12.0

        # 画面の表情 (display_mood):
        # 通常の返答でずっと笑顔のままにならないよう、嬉しい・褒められた・お祝い発話のときだけ笑顔を出し、
        # 普通の会話のときは通常顔 (normal) に戻す（悲しい・怒りはそのまま表情に出す）
        if cur_mood in ("sad", "angry"):
            display_mood = cur_mood
        elif has_happy or scene in ("celebrate", "birthday", "christmas") or scene.startswith("eating"):
            display_mood = "happy"
        else:
            display_mood = "normal"

        log.info(
            f"Mood/Scene: mood={cur_mood} (score={cur_score}, display={display_mood}, {cur_reason}) "
            f"scene={scene} whistle={should_whistle}"
        )
        return {
            "mood": cur_mood,
            "display_mood": display_mood,
            "score": cur_score,
            "scene": scene,
            "should_whistle": should_whistle,
            "reason": cur_reason,
        }

    @staticmethod
    def _weather_desc_to_scene(desc: str, allow_night: bool = True) -> str:
        cw = str(desc or "")
        if not cw:
            return "none"
        if "雷" in cw:
            return "thunder"
        if "雪" in cw or "あられ" in cw:
            return "snow"
        if "暴風" in cw or "台風" in cw:
            return "typhoon"
        if any(k in cw for k in ("強い雨", "激しい", "どしゃ降り", "豪雨", "強い霧雨", "強い冷たい霧雨", "強いみぞれ")):
            return "heavy_rain"
        if any(k in cw for k in ("弱い雨", "弱い霧雨", "霧雨", "小雨", "冷たい霧雨")):
            return "light_rain"
        if "雨" in cw or "みぞれ" in cw:
            return "rain"
        if ("晴" in cw) and ("くもり" in cw or "曇" in cw):
            return "sunny_cloudy"
        if "快晴" in cw or "晴" in cw:
            if allow_night:
                hour = datetime.now(JST).hour
                if hour >= 19 or hour < 5:
                    return "night"
            return "sunny"
        if "くもり" in cw or "曇" in cw or "霧" in cw:
            return "cloudy"
        return "none"

    def detect_scene(self, text: str, current_weather: Optional[dict] = None) -> str:
        """会話の文脈から特別イベント・天気・時間帯のアニメーション演出を決定する。
        明日・明後日の天気予報を聞かれた場合は現在天気ではなく、その予報日の天気アニメを返す。
        """
        t = (text or "").strip()
        if not t:
            return "none"

        # 0. 天気予報・現在の天気を尋ねる発話を最優先で実際の天気データに連動させる
        #    (「明日雨降る？」で実際は晴れなのに rain が出る誤判定も防止!)
        is_weather_query = (
            any(k in t for k in _WEATHER_TALK_WORDS)
            or (
                any(k in t for k in ("明日", "あした", "あす", "明後日", "あさって", "今日", "きょう", "今", "いま"))
                and any(k in t for k in ("晴れ", "雨", "雪", "雷", "台風", "傘", "くもり", "曇り", "降る", "降って"))
                and not any(k in t for k in ("見せて", "出して", "アニメ", "演出"))
            )
        )
        if is_weather_query and current_weather:
            if any(k in t for k in ("明後日", "あさって")):
                fc = current_weather.get("day_after_tomorrow") or {}
                sc = self._weather_desc_to_scene(fc.get("weather", ""), allow_night=False)
                if sc != "none":
                    return sc
            elif any(k in t for k in ("明日", "あした", "あす")):
                fc = current_weather.get("tomorrow") or {}
                sc = self._weather_desc_to_scene(fc.get("weather", ""), allow_night=False)
                if sc != "none":
                    return sc
            elif any(k in t for k in ("今日", "きょう")) and not any(k in t.replace("今日", "") for k in ("今", "いま", "現在")):
                fc = current_weather.get("today") or {}
                sc = self._weather_desc_to_scene(fc.get("weather", ""), allow_night=False)
                if sc != "none":
                    return sc
            else:
                # 今の天気・指定なし → 現在の実際の天気に連動
                sc = self._weather_desc_to_scene(current_weather.get("current_weather", ""), allow_night=True)
                if sc != "none":
                    return sc

        # 1. 会話文脈の明示キーワード (優先度順: お祝い/誕生日/クリスマス/七夕/雷/台風/雪/雨/快晴/夜)
        for scene_name, kws in _SCENE_RULES:
            if any(k in t for k in kws):
                return scene_name

        # 2. 時間帯の話題（「今何時」など）で夜遅い・深夜の文脈
        if any(k in t for k in ("何時", "なんじ", "時間", "時刻")):
            hour = datetime.now(JST).hour
            if hour >= 20 or hour < 4:
                return "night"

        return "none"

    def set_manual(self, mood: Optional[str] = None, scene: Optional[str] = None):
        """管理画面等からのテスト用オーバーライド。"""
        now = time.time()
        with self._lock:
            if mood in ("normal", "happy", "sad", "angry"):
                self.mood = mood
                self.score = {"happy": 75, "normal": 15, "sad": -50, "angry": -55}[mood]
                self.reason = f"手動テスト ({mood})"
                self.last_update_ts = now
            if scene in ("none", "birthday", "christmas", "tanabata", "night", "sunny", "rain", "typhoon", "celebrate", "snow", "thunder") or (scene and scene.startswith("eating")):
                self.active_scene = scene
                self.scene_until_ts = now + (12.0 if scene != "none" else 0.0)

    def on_petted(self) -> dict:
        """なでなで（画面タッチ）されたときに気分を上げてごきげんにする。"""
        now = time.time()
        with self._lock:
            self.score = min(100, max(self.score, 20) + 22)
            self.mood = "happy"
            self.reason = "なでなでされて嬉しい"
            self.last_update_ts = now
            return {"mood": self.mood, "score": self.score, "reason": self.reason}

    def build_mood_prompt(self) -> str:
        with self._lock:
            self._apply_decay_locked()
            m = self.mood
            sc = self.score

        if m == "happy":
            extra = "とてもごきげんで鼻歌や口笛を吹きたくなるほどルンルン！" if sc >= 60 else "明るくてニコニコごきげん！"
            return f"- 今のミーボの気分: ごきげん（スコア {sc} / {extra} 嬉しそうに可愛く返事する）"
        if m == "sad":
            return f"- 今のミーボの気分: 悲しい・泣きそう（スコア {sc} / しょんぼりして「うぅ…」「ひどいよぉ…」など少し泣きそうな可愛い口調で返事する）"
        if m == "angry":
            return f"- 今のミーボの気分: プンプン怒っている（スコア {sc} / 「むー！」「もう知らないんだから！」など可愛くプンプン怒った口調で返事する）"
        return f"- 今のミーボの気分: ふつう（スコア {sc} / いつも通り仲良く元気におしゃべりする）"

    def get_status(self) -> dict:
        now = time.time()
        with self._lock:
            self._apply_decay_locked()
            scene = self.active_scene if now < self.scene_until_ts else "none"
            return {
                "mood": self.mood,
                "score": self.score,
                "reason": self.reason,
                "scene": scene,
            }


mood_scene = MoodSceneManager()
