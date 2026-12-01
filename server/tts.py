import logging
import re
import time
from collections import OrderedDict
import httpx
from config import VOICEVOX_URLS, SPEAKER_ID, SPEECH_SPEED, TTS_SAMPLE_RATE

log = logging.getLogger("miibo.tts")

# OpenJTalk (VOICEVOX 内蔵辞書) の漢字誤読・記号誤読・アーティスト名読みを合成直前に補正する
# （LCD 吹き出しの表示文字は元の自然な漢字・英字のまま保持される）
_KON_COMPOUND_NEXT = "日度回週月年朝晩夜後期季春夏秋冬世生般昔次"
_IMA_RE = re.compile(rf"今(?![{_KON_COMPOUND_NEXT}])")

_TTS_REPLACEMENTS: list[tuple[re.Pattern, str]] = [
    # 「長押し」が「ナゲシシ」と誤読される問題 & 前の助詞「を」と繋がって「をなが／おし」になる問題を防止
    (re.compile(r"([をにでへ、,])?長押し"), lambda m: (m.group(1) or "") + ("、" if (m.group(1) and m.group(1) not in "、,") else "") + "ながおし"),
    # 「6.3℃」が「ロクテンサンドシイ」と読まれる問題を防止
    (re.compile(r"℃|°C"), "ど"),
    # アーティスト名・英語表記を正しい日本語読みへ
    (re.compile(r"SixTONES", re.IGNORECASE), "ストーンズ"),
    (re.compile(r"Snow\s*Man", re.IGNORECASE), "スノーマン"),
    (re.compile(r"YOASOBI", re.IGNORECASE), "ヨアソビ"),
    (re.compile(r"Mrs\.?\s*GREEN\s*APPLE", re.IGNORECASE), "ミセスグリーンアップル"),
    (re.compile(r"King\s*&\s*Prince", re.IGNORECASE), "キングアンドプリンス"),
    (re.compile(r"\bAdo\b"), "アド"),
    (re.compile(r"Imitation\s*Rain", re.IGNORECASE), "イミテーションレイン"),
    (re.compile(r"Wi-?Fi", re.IGNORECASE), "ワイファイ"),
    # 単独の「今」(今ミーボ / 今の / 今充電 / 今外は 等) が「コン」と誤読されるのを防止
    (_IMA_RE, "いま"),
]


def normalize_for_tts(text: str) -> str:
    """VOICEVOX の誤読を防ぐ読み補正を適用する。"""
    s = text
    for pat, repl in _TTS_REPLACEMENTS:
        s = pat.sub(repl, s)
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


def warmup():
    """起動時暖機: 接続先選択 + GPU 推論カーネルの初回初期化"""
    url = get_active_voicevox_url()
    log.info(f"Warming up VOICEVOX at {url}...")
    try:
        synthesize_pcm16("テスト", use_cache=False)
    except Exception as e:
        log.warning(f"VOICEVOX warmup failed: {e}")
