import logging
import time
from collections import OrderedDict
import httpx
from config import VOICEVOX_URLS, SPEAKER_ID, SPEECH_SPEED, TTS_SAMPLE_RATE

log = logging.getLogger("miibo.tts")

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
    """テキストから 16kHz モノラル WAV バイト列を生成する。"""
    url = get_active_voicevox_url()
    q = _client.post(
        f"{url}/audio_query",
        params={"text": text, "speaker": SPEAKER_ID},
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


def warmup():
    """起動時暖機: 接続先選択 + GPU 推論カーネルの初回初期化"""
    url = get_active_voicevox_url()
    log.info(f"Warming up VOICEVOX at {url}...")
    try:
        synthesize_pcm16("テスト", use_cache=False)
    except Exception as e:
        log.warning(f"VOICEVOX warmup failed: {e}")
