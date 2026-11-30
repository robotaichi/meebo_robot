import logging
import math
import random
import re
import time
import httpx
import numpy as np
import config
import tts

log = logging.getLogger("miibo.singer")

# ずんだもん (speaker=3) の一番クリアで可愛い声域に合わせた音名→周波数 (Hz) テーブル (C4〜D5)
# VOICEVOX audio_query の mora["pitch"] は自然対数 log(Hz) (例: C4=5.567, A4=6.087)
NOTE_HZ = {
    "C4": 261.63, "D4": 293.66, "E4": 329.63, "F4": 349.23,
    "G4": 392.00, "A4": 440.00, "B4": 493.88,
    "C5": 523.25, "D5": 587.33,
}


def _build_songs(user_name: str) -> dict:
    return {
        "twinkle": {
            "title": "きらきらぼし",
            "display": "♪きらきらひかる おそらのほしよ♪",
            "phrases": [
                ("きらきらひかる", [
                    ("C4", 0.25), ("C4", 0.25), ("G4", 0.25), ("G4", 0.25),
                    ("A4", 0.25), ("A4", 0.25), ("G4", 0.45),
                ]),
                ("おそらのほしよ", [
                    ("F4", 0.25), ("F4", 0.25), ("E4", 0.25), ("E4", 0.25),
                    ("D4", 0.25), ("D4", 0.25), ("C4", 0.48),
                ]),
            ],
        },
        "frog": {
            "title": "かえるのうた",
            "display": "♪かえるのうたが きこえてくるよ♪",
            "phrases": [
                ("かえるのうたが", [
                    ("C4", 0.23), ("D4", 0.23), ("E4", 0.23), ("F4", 0.23),
                    ("E4", 0.23), ("D4", 0.23), ("C4", 0.38),
                ]),
                ("きこえてくるよ", [
                    ("E4", 0.23), ("F4", 0.23), ("G4", 0.23), ("A4", 0.23),
                    ("G4", 0.23), ("F4", 0.23), ("E4", 0.42),
                ]),
            ],
        },
        "tulip": {
            "title": "チューリップ",
            "display": "♪さいたさいた ちゅーりっぷのはなが♪",
            "phrases": [
                ("さいたさいた", [
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.36),
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.36),
                ]),
                ("ちゅーりっぷのはなが", [
                    ("G4", 0.20), ("E4", 0.20), ("D4", 0.20), ("C4", 0.20),
                    ("D4", 0.20), ("E4", 0.20), ("D4", 0.20), ("C4", 0.40),
                ]),
            ],
        },
        "birthday": {
            "title": "ハッピーバースデー",
            "display": f"♪ハッピーバースデー {user_name}♪",
            "phrases": [
                ("はっぴーばーすでー", [
                    ("C4", 0.18), ("C4", 0.18), ("D4", 0.30), ("C4", 0.30),
                    ("F4", 0.30), ("E4", 0.45),
                ]),
                (f"おめでとう{user_name}", [
                    ("C4", 0.18), ("C4", 0.18), ("D4", 0.28), ("C4", 0.28),
                    ("G4", 0.30), ("F4", 0.50),
                ]),
            ],
        },
        "meebo": {
            "title": "ミーボのうた",
            "display": f"♪ミーボだよ {user_name}だいすき いっしょにあそぼ♪",
            "phrases": [
                ("みーぼだよ", [
                    ("C4", 0.22), ("E4", 0.22), ("G4", 0.22), ("A4", 0.22), ("G4", 0.36),
                ]),
                (f"{user_name}だいすき", [
                    ("F4", 0.22), ("E4", 0.22), ("D4", 0.22), ("E4", 0.22),
                    ("F4", 0.22), ("G4", 0.38),
                ]),
                ("いっしょにあそぼ", [
                    ("G4", 0.20), ("A4", 0.20), ("G4", 0.20), ("F4", 0.20),
                    ("E4", 0.20), ("D4", 0.20), ("C4", 0.46),
                ]),
            ],
        },
        "doremi": {
            "title": "ドレミのうた",
            "display": "♪どはどーなつのど れはれもんのれ みはみんなのみ♪",
            "phrases": [
                ("どはどーなつのど", [
                    ("C4", 0.28), ("D4", 0.16), ("E4", 0.28), ("C4", 0.16),
                    ("E4", 0.22), ("C4", 0.22), ("E4", 0.40),
                ]),
                ("れはれもんのれ", [
                    ("D4", 0.28), ("E4", 0.16), ("F4", 0.18), ("F4", 0.18),
                    ("E4", 0.18), ("D4", 0.18), ("F4", 0.42),
                ]),
                ("みはみんなのみ", [
                    ("E4", 0.28), ("F4", 0.16), ("G4", 0.28), ("E4", 0.16),
                    ("G4", 0.22), ("E4", 0.22), ("G4", 0.42),
                ]),
            ],
        },
    }


_IMPROV_MELODY = [
    ("C4", 0.23), ("D4", 0.23), ("E4", 0.23), ("G4", 0.26),
    ("A4", 0.23), ("G4", 0.23), ("E4", 0.23), ("D4", 0.26),
    ("E4", 0.23), ("F4", 0.23), ("G4", 0.23), ("A4", 0.24),
    ("G4", 0.23), ("E4", 0.23), ("D4", 0.23), ("C4", 0.42),
]

# ごきげん口笛メロディ（複数バリエーション、周波数 Hz & 長さ秒）
_WHISTLE_MELODIES = [
    [
        (1046.5, 0.16), (1174.7, 0.14), (1318.5, 0.20), (0.0, 0.05),
        (1568.0, 0.18), (1318.5, 0.16), (1568.0, 0.34),
    ],
    [
        (1318.5, 0.15), (1568.0, 0.15), (1760.0, 0.22), (0.0, 0.05),
        (1568.0, 0.16), (1318.5, 0.16), (1046.5, 0.30),
    ],
    [
        (1046.5, 0.14), (1318.5, 0.14), (1568.0, 0.18), (1760.0, 0.14),
        (1568.0, 0.32),
    ],
]

_last_song_key: str | None = None


def is_sing_request(text: str) -> bool:
    t = text.replace(" ", "").replace("　", "")
    keywords = (
        "歌って", "うたって", "歌うたって", "歌をうたって", "歌を歌って",
        "なにか歌", "何か歌", "一曲", "うたきかせて", "歌聞かせて", "歌聴かせて",
        "ハッピーバースデー", "きらきら星", "かえるの歌", "チューリップ",
    )
    return any(k in t for k in keywords)


def is_whistle_request(text: str) -> bool:
    t = text.replace(" ", "").replace("　", "")
    return any(k in t for k in ("口笛", "くちぶえ", "クチブエ"))


def _extract_improv_theme(text: str) -> str | None:
    m = re.search(r"([一-龯ァ-ヾぁ-んA-Za-z0-9]{1,12})(?:の歌|のうた|について歌|についてうた|を歌|をうた)", text)
    if not m:
        return None
    theme = m.group(1)
    if theme in ("何か", "なにか", "ひとつ", "一曲", "いい", "かわいい", "楽しい", "ミーボ", "きらきら星", "かえる", "チューリップ"):
        return None
    return theme


def _apply_melody_to_query(q: dict, notes: list[tuple[str, float]]) -> dict:
    """
    VOICEVOX audio_query の各モーラに音程 (自然対数 log-F0) と長さ (vowel_length) を適用する。
    ※ VOICEVOX 0.14.x の mora["pitch"] は Hz ではなく自然対数 log(Hz) (約 5.5〜6.4)。
    """
    idx = 0
    for ap in q.get("accent_phrases", []):
        for mora in ap.get("moras", []):
            note_name, dur = notes[idx % len(notes)]
            hz = NOTE_HZ.get(note_name, 392.0)
            # 無声化母音 (A/I/U/E/O) を有声母音 (a/i/u/e/o) にしてメロディを途切れさせない
            v = mora.get("vowel", "")
            if v in ("A", "I", "U", "E", "O"):
                mora["vowel"] = v.lower()
            # 促音(cl)以外は log(Hz) を設定
            if mora.get("vowel") != "cl":
                mora["pitch"] = math.log(hz)
            if mora.get("vowel_length", 0) > 0:
                mora["vowel_length"] = dur
            if mora.get("consonant_length") is not None and mora["consonant_length"] > 0:
                mora["consonant_length"] = min(mora["consonant_length"], 0.075)
            idx += 1
        if ap.get("pause_mora"):
            ap["pause_mora"]["vowel_length"] = 0.08
    q["speedScale"] = 1.0
    q["pitchScale"] = 0.0
    q["intonationScale"] = 1.0
    q["volumeScale"] = 1.0
    q["outputSamplingRate"] = config.TTS_SAMPLE_RATE
    q["prePhonemeLength"] = 0.03
    q["postPhonemeLength"] = 0.06
    return q


def _synth_melody_phrase(phrase_text: str, notes: list[tuple[str, float]]) -> bytes:
    url = tts.get_active_voicevox_url()
    client = httpx.Client(timeout=15.0)
    try:
        q = client.post(
            f"{url}/audio_query",
            params={"text": phrase_text, "speaker": config.SPEAKER_ID},
        ).json()
        q = _apply_melody_to_query(q, notes)
        wav = client.post(
            f"{url}/synthesis",
            params={"speaker": config.SPEAKER_ID},
            json=q,
        ).content
    finally:
        client.close()

    pcm = wav[44:]
    idx = wav.find(b"data")
    if idx != -1 and idx + 8 <= len(wav):
        dlen = int.from_bytes(wav[idx + 4 : idx + 8], "little")
        pcm = wav[idx + 8 : idx + 8 + dlen]
    if len(pcm) % 2 == 1:
        pcm = pcm[:-1]
    return pcm


def synthesize_whistle_pcm16(sample_rate: int = config.TTS_SAMPLE_RATE) -> bytes:
    """ごきげんな可愛い口笛メロディを滑らかな 24kHz PCM16 で生成する。"""
    melody = random.choice(_WHISTLE_MELODIES)
    chunks = []
    phase = 0.0
    rng = np.random.default_rng()

    for freq, dur in melody:
        n = max(1, int(sample_rate * dur))
        t = np.arange(n, dtype=np.float64) / sample_rate
        if freq <= 0.0:
            chunks.append(np.zeros(n, dtype=np.float64))
            continue

        # 優しい立ち上がりピッチグライド + 自然なビブラート (5.5Hz, ±1.1%)
        glide = 1.0 - 0.03 * np.exp(-t / 0.025)
        vib = 1.0 + 0.011 * np.sin(2.0 * math.pi * 5.5 * t)
        inst_freq = freq * glide * vib
        dphase = 2.0 * math.pi * inst_freq / sample_rate
        ph = phase + np.cumsum(dphase)
        phase = float(ph[-1] % (2.0 * math.pi))

        # 口笛らしい純音 + わずかな2倍音 + 柔らかい息音
        sig = np.sin(ph) + 0.07 * np.sin(2.0 * ph)
        breath = rng.normal(0.0, 0.012, size=n)
        # 簡易ローパスで息音をマイルドに
        breath = np.convolve(breath, np.ones(5) / 5.0, mode="same")
        sig = sig + breath

        # 滑らかな ADSR エンベロープ（プチノイズ完全防止）
        att = min(n // 4, int(sample_rate * 0.028))
        rel = min(n // 3, int(sample_rate * 0.045))
        env = np.ones(n, dtype=np.float64)
        if att > 0:
            env[:att] = 0.5 * (1.0 - np.cos(math.pi * np.arange(att) / att))
        if rel > 0:
            env[-rel:] = 0.5 * (1.0 + np.cos(math.pi * np.arange(rel) / rel))

        chunks.append(sig * env * 0.22)

    wave_f = np.concatenate(chunks)
    pcm16 = np.clip(wave_f * 32767.0, -32768, 32767).astype(np.int16)
    return pcm16.tobytes()


def sing(user_text: str, improv_lyric_fn=None, user_name: str = config.USER_NAME) -> tuple[str, bytes]:
    """
    リクエストに応じた歌を VOICEVOX メロディ付き (log-F0 制御) で合成し、
    (表示テキスト, 24kHz PCM16) を返す。
    """
    global _last_song_key
    t0 = time.perf_counter()
    songs = _build_songs(user_name or config.USER_NAME)

    song_key = None
    if "きらきら" in user_text or "キラキラ" in user_text:
        song_key = "twinkle"
    elif "ドレミ" in user_text or "どれみ" in user_text:
        song_key = "doremi"
    elif "かえる" in user_text or "カエル" in user_text:
        song_key = "frog"
    elif "チューリップ" in user_text or "ちゅーりっぷ" in user_text:
        song_key = "tulip"
    elif "バースデー" in user_text or "誕生日" in user_text or "たんじょうび" in user_text:
        song_key = "birthday"
    elif "ミーボ" in user_text:
        song_key = "meebo"

    theme = _extract_improv_theme(user_text) if song_key is None else None
    if theme and improv_lyric_fn is not None:
        lyric = improv_lyric_fn(theme)
        if lyric:
            pcm = _synth_melody_phrase(lyric, _IMPROV_MELODY)
            log.info(f"Sang improv song on {theme!r}: {lyric!r} ({len(pcm)}B in {(time.perf_counter()-t0)*1000:.0f}ms)")
            return f"♪{lyric}♪", pcm

    if song_key is None:
        candidates = [k for k in ("twinkle", "frog", "tulip", "meebo") if k != _last_song_key]
        song_key = random.choice(candidates)
    _last_song_key = song_key

    song = songs[song_key]
    pcm_parts = []
    breath = b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.12)
    for phrase_text, notes in song["phrases"]:
        pcm_parts.append(_synth_melody_phrase(phrase_text, notes))
    full_pcm = breath.join(pcm_parts)
    log.info(f"Sang {song['title']}: {len(full_pcm)}B PCM in {(time.perf_counter()-t0)*1000:.0f}ms")
    return song["display"], full_pcm
