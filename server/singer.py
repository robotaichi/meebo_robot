import logging
import random
import re
import time
import httpx
import config
import tts

log = logging.getLogger("miibo.singer")

# ずんだもん (speaker=3) の可愛い声域に合わせた音名→周波数 (Hz) テーブル (C4〜G5)
NOTE_HZ = {
    "C4": 261.63, "D4": 293.66, "E4": 329.63, "F4": 349.23,
    "G4": 392.00, "A4": 440.00, "B4": 493.88,
    "C5": 523.25, "D5": 587.33, "E5": 659.25, "F5": 698.46, "G5": 783.99,
}

# レパートリー: (タイトル, 吹き出しテキスト, [(フレーズ, [モーラごとの (音名, 母音長sec), ...]), ...])
SONGS = {
    "twinkle": {
        "title": "きらきらぼし",
        "display": "♪きらきらひかる おそらのほしよ♪",
        "phrases": [
            ("きらきらひかる", [
                ("C4", 0.24), ("C4", 0.24), ("G4", 0.24), ("G4", 0.24),
                ("A4", 0.24), ("A4", 0.24), ("G4", 0.45),
            ]),
            ("おそらのほしよ", [
                ("F4", 0.24), ("F4", 0.24), ("E4", 0.24), ("E4", 0.24),
                ("D4", 0.24), ("D4", 0.24), ("C4", 0.48),
            ]),
        ],
    },
    "frog": {
        "title": "かえるのうた",
        "display": "♪かえるのうたが きこえてくるよ♪",
        "phrases": [
            ("かえるのうたが", [
                ("C4", 0.22), ("D4", 0.22), ("E4", 0.22), ("F4", 0.22),
                ("E4", 0.22), ("D4", 0.22), ("C4", 0.36),
            ]),
            ("きこえてくるよ", [
                ("E4", 0.22), ("F4", 0.22), ("G4", 0.22), ("A4", 0.22),
                ("G4", 0.22), ("F4", 0.22), ("E4", 0.42),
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
        "display": f"♪ハッピーバースデー {config.USER_NAME}♪",
        "phrases": [
            ("はっぴーばーすでー", [
                ("C4", 0.16), ("C4", 0.16), ("D4", 0.30), ("C4", 0.30),
                ("F4", 0.30), ("E4", 0.45),
            ]),
            (f"おめでとう{config.USER_NAME}", [
                ("C4", 0.18), ("C4", 0.18), ("D4", 0.28), ("C4", 0.28),
                ("G4", 0.30), ("F4", 0.50),
            ]),
        ],
    },
    "meebo": {
        "title": "ミーボのうた",
        "display": f"♪ミーボだよ {config.USER_NAME}だいすき いっしょにあそぼ♪",
        "phrases": [
            ("みーぼだよ", [
                ("C4", 0.22), ("E4", 0.22), ("G4", 0.22), ("A4", 0.22), ("G4", 0.35),
            ]),
            (f"{config.USER_NAME}だいすき", [
                ("F4", 0.22), ("E4", 0.22), ("D4", 0.22), ("E4", 0.22),
                ("F4", 0.22), ("G4", 0.38),
            ]),
            ("いっしょにあそぼ", [
                ("G4", 0.20), ("A4", 0.20), ("G4", 0.20), ("F4", 0.20),
                ("E4", 0.20), ("D4", 0.20), ("C4", 0.46),
            ]),
        ],
    },
}

# 即興ソング用の明るい基本メロディループ
_IMPROV_MELODY = [
    ("C4", 0.22), ("D4", 0.22), ("E4", 0.22), ("G4", 0.26),
    ("A4", 0.22), ("G4", 0.22), ("E4", 0.22), ("D4", 0.26),
    ("E4", 0.22), ("F4", 0.22), ("G4", 0.22), ("A4", 0.24),
    ("G4", 0.22), ("E4", 0.22), ("D4", 0.22), ("C4", 0.42),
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


def _extract_improv_theme(text: str) -> str | None:
    """「ラーメンの歌を歌って」「猫について歌って」のような即興テーマを抽出する。"""
    m = re.search(r"([一-龯ァ-ヾぁ-んA-Za-z0-9]{1,12})(?:の歌|のうた|について歌|についてうた|を歌|をうた)", text)
    if not m:
        return None
    theme = m.group(1)
    if theme in ("何か", "なにか", "ひとつ", "一曲", "いい", "かわいい", "楽しい", "ミーボ", "きらきら星", "かえる", "チューリップ"):
        return None
    return theme


def _apply_melody_to_query(q: dict, notes: list[tuple[str, float]]) -> dict:
    """VOICEVOX audio_query の各モーラに音程 (pitch Hz) と長さ (vowel_length) を適用する。"""
    idx = 0
    for ap in q.get("accent_phrases", []):
        for mora in ap.get("moras", []):
            note_name, dur = notes[idx % len(notes)]
            hz = NOTE_HZ.get(note_name, 392.0)
            mora["pitch"] = hz
            if mora.get("vowel_length", 0) > 0:
                mora["vowel_length"] = dur
            if mora.get("consonant_length") is not None and mora["consonant_length"] > 0:
                mora["consonant_length"] = min(mora["consonant_length"], 0.08)
            idx += 1
        if ap.get("pause_mora"):
            ap["pause_mora"]["vowel_length"] = 0.08
    q["speedScale"] = 1.0
    q["pitchScale"] = 0.0
    q["intonationScale"] = 1.0
    q["outputSamplingRate"] = config.TTS_SAMPLE_RATE
    q["prePhonemeLength"] = 0.02
    q["postPhonemeLength"] = 0.05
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


def sing(user_text: str, improv_lyric_fn=None) -> tuple[str, bytes]:
    """
    リクエストに応じた歌を VOICEVOX メロディ付きで合成し、(表示テキスト, 24kHz PCM16) を返す。
    """
    global _last_song_key
    t0 = time.perf_counter()

    # 1. 曲名指定の判定
    song_key = None
    if "きらきら" in user_text:
        song_key = "twinkle"
    elif "かえる" in user_text or "カエル" in user_text:
        song_key = "frog"
    elif "チューリップ" in user_text or "ちゅーりっぷ" in user_text:
        song_key = "tulip"
    elif "バースデー" in user_text or "誕生日" in user_text or "たんじょうび" in user_text:
        song_key = "birthday"
    elif "ミーボ" in user_text:
        song_key = "meebo"

    # 2. テーマ指定の即興ソング (例: 「ラーメンの歌を歌って！」)
    theme = _extract_improv_theme(user_text) if song_key is None else None
    if theme and improv_lyric_fn is not None:
        lyric = improv_lyric_fn(theme)
        if lyric:
            pcm = _synth_melody_phrase(lyric, _IMPROV_MELODY)
            log.info(f"Sang improv song on {theme!r}: {lyric!r} ({len(pcm)}B in {(time.perf_counter()-t0)*1000:.0f}ms)")
            return f"♪{lyric}♪", pcm

    # 3. ランダム選曲（前回と被らないように）
    if song_key is None:
        candidates = [k for k in ("twinkle", "frog", "tulip", "meebo") if k != _last_song_key]
        song_key = random.choice(candidates)
    _last_song_key = song_key

    song = SONGS[song_key]
    pcm_parts = []
    # 短いブレス (120ms 無音)
    breath = b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.12)
    for phrase_text, notes in song["phrases"]:
        pcm_parts.append(_synth_melody_phrase(phrase_text, notes))
    full_pcm = breath.join(pcm_parts)
    log.info(f"Sang {song['title']}: {len(full_pcm)}B PCM in {(time.perf_counter()-t0)*1000:.0f}ms")
    return song["display"], full_pcm
