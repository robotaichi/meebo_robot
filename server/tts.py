import logging
import re
import threading
import time
from collections import OrderedDict
import httpx
from config import VOICEVOX_URLS, SPEAKER_ID, SPEECH_SPEED, TTS_SAMPLE_RATE

log = logging.getLogger("miibo.tts")

# OpenJTalk (VOICEVOX 内蔵辞書) の漢字誤読・記号誤読・エンタメ固有名詞読みを合成直前に補正する
# （LCD 吹き出しの表示文字は元の自然な漢字・英字のまま保持される）
_KON_COMPOUND_NEXT = "日度回週月年朝晩夜後期季春夏秋冬世生般昔次"
_IMA_RE = re.compile(rf"今(?![{_KON_COMPOUND_NEXT}])")

_TTS_REPLACEMENTS: list[tuple[re.Pattern, object]] = [
    # 「長押し」が「ナゲシシ」と誤読される問題 & 前の助詞「を」と繋がって「をなが／おし」になる問題を防止
    (re.compile(r"([をにでへ、,])?長押し"), lambda m: (m.group(1) or "") + ("、" if (m.group(1) and m.group(1) not in "、,") else "") + "ながおし"),
    # 「6.3℃」が「ロクテンサンドシイ」と読まれる問題を防止
    (re.compile(r"℃|°C"), "ど"),
    # 映画・ドラマ・エンタメ固有名詞・アーティスト名の正確な日本語読み
    (re.compile(r"(?<![A-Za-z0-9])VIVANT\s*[（(][ァ-ヴー・\s]{2,12}[）)]", re.IGNORECASE), "ヴィバン"),
    (re.compile(r"(?<![A-Za-z0-9])VIVANT(?![A-Za-z0-9])", re.IGNORECASE), "ヴィバン"),
    (re.compile(r"ゴジラ\s*[-－−]\s*0\.0"), "ゴジラマイナスゼロテンゼロ"),
    (re.compile(r"ゴジラ\s*[-－−]\s*1\.0"), "ゴジラマイナスワン"),
    (re.compile(r"SixTONES", re.IGNORECASE), "ストーンズ"),
    (re.compile(r"Snow\s*Man", re.IGNORECASE), "スノーマン"),
    (re.compile(r"YOASOBI", re.IGNORECASE), "ヨアソビ"),
    (re.compile(r"Mrs\.?\s*GREEN\s*APPLE", re.IGNORECASE), "ミセスグリーンアップル"),
    (re.compile(r"Official髭男dism", re.IGNORECASE), "オフィシャルヒゲダンディズム"),
    (re.compile(r"King\s*&\s*Prince", re.IGNORECASE), "キングアンドプリンス"),
    (re.compile(r"King\s*Gnu", re.IGNORECASE), "キングヌー"),
    (re.compile(r"Creepy\s*Nuts", re.IGNORECASE), "クリーピーナッツ"),
    (re.compile(r"BUMP\s+OF\s+CHICKEN", re.IGNORECASE), "バンプオブチキン"),
    (re.compile(r"ONE\s+OK\s+ROCK", re.IGNORECASE), "ワンオクロック"),
    (re.compile(r"SEKAI\s+NO\s+OWARI", re.IGNORECASE), "セカイノオワリ"),
    (re.compile(r"RADWIMPS", re.IGNORECASE), "ラッドウィンプス"),
    (re.compile(r"back\s+number", re.IGNORECASE), "バックナンバー"),
    (re.compile(r"BE:FIRST", re.IGNORECASE), "ビーファースト"),
    (re.compile(r"Vaundy", re.IGNORECASE), "バウンディ"),
    (re.compile(r"Number_i", re.IGNORECASE), "ナンバーアイ"),
    (re.compile(r"timelesz", re.IGNORECASE), "タイムレス"),
    (re.compile(r"M!LK", re.IGNORECASE), "ミルク"),
    (re.compile(r"&TEAM", re.IGNORECASE), "エンティーム"),
    (re.compile(r"EBiDAN", re.IGNORECASE), "エビダン"),
    (re.compile(r"NiziU", re.IGNORECASE), "ニジュー"),
    (re.compile(r"TWICE", re.IGNORECASE), "トゥワイス"),
    (re.compile(r"NewJeans", re.IGNORECASE), "ニュージーンズ"),
    (re.compile(r"LE\s*SSERAFIM", re.IGNORECASE), "ルセラフィム"),
    (re.compile(r"ILLIT", re.IGNORECASE), "アイリット"),
    (re.compile(r"aespa", re.IGNORECASE), "エスパ"),
    (re.compile(r"(?<![A-Za-z0-9])BTS(?![A-Za-z0-9])", re.IGNORECASE), "ビーティーエス"),
    (re.compile(r"(?<![A-Za-z0-9])INI(?![A-Za-z0-9])"), "アイエヌアイ"),
    (re.compile(r"(?<![A-Za-z0-9])JO1(?![A-Za-z0-9])", re.IGNORECASE), "ジェイオーワン"),
    (re.compile(r"(?<![A-Za-z0-9])Ado(?![A-Za-z0-9])"), "アド"),
    (re.compile(r"(?<![A-Za-z0-9])imase(?![A-Za-z0-9])", re.IGNORECASE), "イマセ"),
    (re.compile(r"IRIS\s+OUT", re.IGNORECASE), "アイリスアウト"),
    (re.compile(r"Imitation\s*Rain", re.IGNORECASE), "イミテーションレイン"),
    (re.compile(r"SPY[×xX]FAMILY", re.IGNORECASE), "スパイファミリー"),
    (re.compile(r"ONE\s+PIECE", re.IGNORECASE), "ワンピース"),
    (re.compile(r"Billboard\s*JAPAN", re.IGNORECASE), "ビルボードジャパン"),
    (re.compile(r"Netflix", re.IGNORECASE), "ネットフリックス"),
    (re.compile(r"YouTube", re.IGNORECASE), "ユーチューブ"),
    (re.compile(r"TVer", re.IGNORECASE), "ティーバー"),
    (re.compile(r"U-NEXT", re.IGNORECASE), "ユーネクスト"),
    (re.compile(r"Disney\+", re.IGNORECASE), "ディズニープラス"),
    (re.compile(r"Amazon\s*Prime", re.IGNORECASE), "アマゾンプライム"),
    (re.compile(r"ChatGPT", re.IGNORECASE), "チャットジーピーティー"),
    (re.compile(r"M5Stack", re.IGNORECASE), "エムファイブスタック"),
    (re.compile(r"CoreS3", re.IGNORECASE), "コアエススリー"),
    (re.compile(r"iPhone", re.IGNORECASE), "アイフォーン"),
    (re.compile(r"Wi-?Fi", re.IGNORECASE), "ワイファイ"),
    # 単独の「今」(今ミーボ / 今の / 今充電 / 今外は 等) が「コン」と誤読されるのを防止
    (_IMA_RE, "いま"),
]

# ネット検索結果（Wikipedia/ニュース等）から自動抽出した「英字固有名詞（カタカナ読み）」の動的辞書
_dyn_lock = threading.Lock()
_dynamic_readings: OrderedDict[str, tuple[re.Pattern, str]] = OrderedDict()
_DYN_MAX = 128
_WEB_READING_PAIR_RE = re.compile(
    r"(?<![A-Za-z0-9])([A-Za-z][A-Za-z0-9!&:+.\-×' ]{1,24}?)\s*[（(]([ァ-ヴー・]{2,20})[）)]"
)
# 「英字（カタカナ）」の直後重複読みを1回に統合する汎用パターン
_INLINE_PAREN_READING_RE = re.compile(
    r"(?<![A-Za-z0-9])[A-Za-z][A-Za-z0-9!&:+.\-×' ]{1,24}?\s*[（(]([ァ-ヴー・]{2,20})[）)]"
)
# 「カタカナ（同一カタカナ）」の重複除去
_DUP_KATA_PAREN_RE = re.compile(r"([ァ-ヴー・]{2,16})\s*[（(]\1[）)]")


def register_readings_from_text(text: str) -> int:
    """
    ネット検索結果や Wikipedia 概要から `TERM（カタカナ読み）` ペアを自動学習し、
    VOICEVOX 読み上げ時に正確な発音へ補正できるようにする。
    """
    if not text:
        return 0
    added = 0
    with _dyn_lock:
        for m in _WEB_READING_PAIR_RE.finditer(text):
            term = re.sub(r"\s+", " ", m.group(1)).strip()
            reading = m.group(2).strip()
            if len(term) < 2 or len(reading) < 2:
                continue
            key = term.lower()
            # 固定の高優先辞書にある語（例: VIVANT → ヴィバン）は上書きしない
            if key in ("vivant", "wifi", "wi-fi", "sixtones", "yoasobi", "ado"):
                continue
            pat = re.compile(rf"(?<![A-Za-z0-9]){re.escape(term)}(?![A-Za-z0-9])", re.IGNORECASE)
            _dynamic_readings[key] = (pat, reading)
            _dynamic_readings.move_to_end(key)
            while len(_dynamic_readings) > _DYN_MAX:
                _dynamic_readings.popitem(last=False)
            added += 1
    if added:
        log.info(f"Learned {added} pronunciation reading(s) from web context")
    return added


def normalize_for_tts(text: str) -> str:
    """VOICEVOX の誤読を防ぐ読み補正を適用する（固定辞書 → ネット自動学習辞書 → 括弧重複整理）。"""
    s = text
    # 1) 固定辞書を最優先適用 (VIVANT -> ヴィバン 等)
    for pat, repl in _TTS_REPLACEMENTS:
        s = pat.sub(repl, s)
    # 2) 文中に「英字（カタカナ読み）」が残っていればカタカナ読み1回にまとめる
    s = _INLINE_PAREN_READING_RE.sub(r"\1", s)
    # 3) ネット検索から学習した動的読み辞書を適用
    with _dyn_lock:
        dyn_items = list(_dynamic_readings.values())
    for pat, reading in dyn_items:
        s = pat.sub(reading, s)
    # 4) 「ヴィバン（ヴィバン）」のような重複読みを整理
    s = _DUP_KATA_PAREN_RE.sub(r"\1", s)
    return s

# 持続接続クライアント (TCP ハンドシェイク省略でレイテンシ削減)
_client = httpx.Client(timeout=15.0)
_active_url: str | None = None

# よく使う定型フレーズ（挨拶など）の PCM キャッシュ
_pcm_cache: OrderedDict[str, bytes] = OrderedDict()
_CACHE_MAX = 64


def get_active_voicevox_url() -> str:
    global _active_url
    if _active_url:
        try:
            r = _client.get(f"{_active_url}/version", timeout=1.0)
            if r.status_code == 200:
                return _active_url
        except Exception:
            _active_url = None

    for url in VOICEVOX_URLS:
        try:
            r = _client.get(f"{url}/version", timeout=1.5)
            if r.status_code == 200:
                _active_url = url
                log.info(f"VOICEVOX connected: {url} (v{r.text.strip()})")
                return url
        except Exception:
            continue
    return VOICEVOX_URLS[-1]


def synthesize(text: str) -> bytes:
    """テキストから 24kHz モノラル WAV バイト列を生成する（OpenJTalk 誤読補正付き）。"""
    url = get_active_voicevox_url()
    spoken = normalize_for_tts(text)
    q = _client.post(
        f"{url}/audio_query",
        params={"text": spoken, "speaker": SPEAKER_ID},
        timeout=10.0,
    ).json()
    q["speedScale"] = SPEECH_SPEED
    q["outputSamplingRate"] = TTS_SAMPLE_RATE
    q["prePhonemeLength"] = 0.0
    q["postPhonemeLength"] = 0.04
    wav = _client.post(
        f"{url}/synthesis",
        params={"speaker": SPEAKER_ID},
        json=q,
        timeout=20.0,
    ).content
    return wav


def synthesize_pcm16(text: str, use_cache: bool = True) -> bytes:
    """16kHz 16bit signed LE mono の生 PCM バイト列を返す（WAV 44B ヘッダー除去済み）。"""
    key = text.strip()
    if not key:
        return b""

    if use_cache and key in _pcm_cache:
        _pcm_cache.move_to_end(key)
        return _pcm_cache[key]

    t0 = time.perf_counter()
    wav = synthesize(key)
    # RIFF WAV から "data" チャンクを探して生 PCM のみ抽出
    pcm = wav[44:]
    idx = wav.find(b"data")
    if idx != -1 and idx + 8 <= len(wav):
        data_len = int.from_bytes(wav[idx + 4 : idx + 8], "little")
        pcm = wav[idx + 8 : idx + 8 + data_len]

    # 偶数バイト保証
    if len(pcm) % 2 == 1:
        pcm = pcm[:-1]

    if use_cache:
        _pcm_cache[key] = pcm
        while len(_pcm_cache) > _CACHE_MAX:
            _pcm_cache.popitem(last=False)

    dt_ms = (time.perf_counter() - t0) * 1000
    log.info(f"TTS ({_active_url}): {key!r} -> {len(pcm)}B PCM in {dt_ms:.0f}ms")
    return pcm


def get_kana(text: str) -> str:
    """VOICEVOX /audio_query を使って任意の漢字・英単語の正確な読み仮名(カタカナ)を取得する。"""
    key = (text or "").strip()
    if not key:
        return ""
    try:
        url = get_active_voicevox_url()
        q = _client.post(
            f"{url}/audio_query",
            params={"text": normalize_for_tts(key), "speaker": SPEAKER_ID},
            timeout=3.0,
        ).json()
        return str(q.get("kana") or "")
    except Exception as e:
        log.debug("get_kana failed for %r: %s", key, e)
        return ""


THINKING_CUES: tuple[str, ...] = (
    "うーん、ちょっと考えてるよ！",
    "えーっと、考えてみるね！",
    "ふむふむ、考えてるよ〜！",
)


def warmup():
    """起動時暖機: 接続先選択 + GPU 推論カーネルの初回初期化 + 定型キュー事前キャッシュ"""
    url = get_active_voicevox_url()
    log.info(f"Warming up VOICEVOX at {url}...")
    try:
        synthesize_pcm16("テスト", use_cache=False)
        for cue in (
            *THINKING_CUES,
            "インターネットで調べてみるね！",
            "インターネットで詳しく調べてみるね！",
            "カメラで見て考えてるよ！",
        ):
            synthesize_pcm16(cue, use_cache=True)
    except Exception as e:
        log.warning(f"VOICEVOX warmup failed: {e}")
