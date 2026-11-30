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

# ずんだもん (speaker=3) のクリアで可愛い声域に合わせた音名→周波数 (Hz) テーブル (G3〜E5)
# VOICEVOX audio_query の mora["pitch"] は自然対数 log(Hz)
NOTE_HZ = {
    "G3": 196.00, "A3": 220.00, "B3": 246.94,
    "C4": 261.63, "D4": 293.66, "E4": 329.63, "F4": 349.23,
    "G4": 392.00, "A4": 440.00, "B4": 493.88,
    "C5": 523.25, "D5": 587.33, "E5": 659.25,
}


def _build_songs(user_name: str) -> dict:
    """実在する童謡・定番曲（本物の歌詞＆本物のメロディ）＋オリジナル「ミーボのうた」。"""
    return {
        "twinkle": {
            "title": "きらきら星",
            "display": "♪きらきらひかる おそらのほしよ まばたきしては みんなをみてる♪",
            "phrases": [
                ("きらきらひかる", [
                    ("C4", 0.24), ("C4", 0.24), ("G4", 0.24), ("G4", 0.24),
                    ("A4", 0.24), ("A4", 0.24), ("G4", 0.44),
                ]),
                ("おそらのほしよ", [
                    ("F4", 0.24), ("F4", 0.24), ("E4", 0.24), ("E4", 0.24),
                    ("D4", 0.24), ("D4", 0.24), ("C4", 0.44),
                ]),
                ("まばたきしては", [
                    ("G4", 0.24), ("G4", 0.24), ("F4", 0.24), ("F4", 0.24),
                    ("E4", 0.24), ("E4", 0.24), ("D4", 0.44),
                ]),
                ("みんなをみてる", [
                    ("G4", 0.24), ("G4", 0.24), ("F4", 0.24), ("F4", 0.24),
                    ("E4", 0.24), ("E4", 0.24), ("D4", 0.46),
                ]),
            ],
        },
        "frog": {
            "title": "かえるのうた",
            "display": "♪かえるのうたが きこえてくるよ くわっくわっくわっくわっ けろけろけろけろ くわっくわっくわっ♪",
            "phrases": [
                ("かえるのうたが", [
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.22), ("F4", 0.22),
                    ("E4", 0.22), ("D4", 0.22), ("C4", 0.36),
                ]),
                ("きこえてくるよ", [
                    ("E4", 0.22), ("F4", 0.22), ("G4", 0.22), ("A4", 0.22),
                    ("G4", 0.22), ("F4", 0.22), ("E4", 0.38),
                ]),
                ("くわけろくわけろ", [
                    ("C4", 0.28), ("C4", 0.28), ("C4", 0.28), ("C4", 0.28),
                    ("C4", 0.16), ("D4", 0.16), ("E4", 0.16), ("F4", 0.16),
                ]),
                ("ぐわぐわぐわ", [
                    ("E4", 0.24), ("D4", 0.24), ("C4", 0.44),
                    ("E4", 0.22), ("D4", 0.22), ("C4", 0.44),
                ]),
            ],
        },
        "tulip": {
            "title": "チューリップ",
            "display": "♪さいた さいた ちゅーりっぷのはなが ならんだ ならんだ あかしろきいろ♪",
            "phrases": [
                ("さいたさいた", [
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.36),
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.36),
                ]),
                ("ちゅーりっぷのはなが", [
                    ("G4", 0.19), ("E4", 0.19), ("D4", 0.19), ("C4", 0.19),
                    ("D4", 0.19), ("E4", 0.19), ("D4", 0.19), ("C4", 0.38),
                ]),
                ("ならんだならんだ", [
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.32), ("C4", 0.14),
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.32), ("C4", 0.14),
                ]),
                ("あかしろきいろ", [
                    ("G4", 0.22), ("E4", 0.22), ("D4", 0.22), ("C4", 0.22),
                    ("D4", 0.22), ("E4", 0.22), ("C4", 0.44),
                ]),
            ],
        },
        "doremi": {
            "title": "ドレミの歌",
            "display": "♪どはどーなつのど れはれもんのれ みはみんなのみ ふぁはふぁいとのふぁ♪",
            "phrases": [
                ("どはどーなつのど", [
                    ("C4", 0.28), ("D4", 0.16), ("E4", 0.26), ("C4", 0.16),
                    ("E4", 0.22), ("C4", 0.22), ("E4", 0.38),
                ]),
                ("れはれもんのれ", [
                    ("D4", 0.28), ("E4", 0.16), ("F4", 0.18), ("F4", 0.18),
                    ("E4", 0.18), ("D4", 0.18), ("F4", 0.40),
                ]),
                ("みはみんなのみ", [
                    ("E4", 0.28), ("F4", 0.16), ("G4", 0.26), ("E4", 0.16),
                    ("G4", 0.22), ("E4", 0.22), ("G4", 0.38),
                ]),
                ("ふぁはふぁいとのふぁ", [
                    ("F4", 0.26), ("G4", 0.16), ("A4", 0.18), ("A4", 0.18),
                    ("G4", 0.18), ("F4", 0.18), ("A4", 0.44),
                ]),
            ],
        },
        "butterfly": {
            "title": "ちょうちょう",
            "display": "♪ちょうちょう ちょうちょう なのはにとまれ なのはにあいたら さくらにとまれ♪",
            "phrases": [
                ("ちょうちょうちょうちょう", [
                    ("G4", 0.24), ("E4", 0.24), ("E4", 0.34), ("G4", 0.16),
                    ("F4", 0.24), ("D4", 0.24), ("D4", 0.36), ("F4", 0.16),
                ]),
                ("なのはにとまれ", [
                    ("C4", 0.22), ("D4", 0.22), ("E4", 0.22), ("F4", 0.22),
                    ("G4", 0.22), ("G4", 0.22), ("G4", 0.40),
                ]),
                ("なのはにあいたら", [
                    ("G4", 0.22), ("E4", 0.22), ("E4", 0.22), ("E4", 0.22),
                    ("F4", 0.22), ("D4", 0.22), ("D4", 0.38), ("D4", 0.16),
                ]),
                ("さくらにとまれ", [
                    ("C4", 0.22), ("E4", 0.22), ("G4", 0.22), ("G4", 0.22),
                    ("E4", 0.22), ("E4", 0.22), ("C4", 0.44),
                ]),
            ],
        },
        "musunde": {
            "title": "むすんでひらいて",
            "display": "♪むすんで ひらいて てをうって むすんで♪",
            "phrases": [
                ("むすんでひらいて", [
                    ("E4", 0.22), ("E4", 0.22), ("E4", 0.22), ("D4", 0.22),
                    ("C4", 0.22), ("C4", 0.22), ("D4", 0.22), ("E4", 0.36),
                ]),
                ("てをうってむすんで", [
                    ("G4", 0.22), ("G4", 0.22), ("F4", 0.22), ("F4", 0.22),
                    ("E4", 0.22), ("E4", 0.22), ("D4", 0.22), ("C4", 0.44),
                ]),
            ],
        },
        "zousan": {
            "title": "ぞうさん",
            "display": "♪ぞうさん ぞうさん おはながながいのね そうよ かあさんも ながいのよ♪",
            "phrases": [
                ("ぞうさんぞうさん", [
                    ("G4", 0.26), ("E4", 0.18), ("G4", 0.26), ("E4", 0.18),
                    ("A4", 0.26), ("G4", 0.18), ("E4", 0.38), ("C4", 0.18),
                ]),
                ("おはながながいのね", [
                    ("D4", 0.20), ("E4", 0.20), ("F4", 0.20), ("G4", 0.20),
                    ("A4", 0.20), ("G4", 0.20), ("E4", 0.22), ("D4", 0.40),
                ]),
                ("そうよかあさんも", [
                    ("C4", 0.26), ("E4", 0.20), ("G4", 0.26), ("E4", 0.20),
                    ("A4", 0.22), ("G4", 0.22), ("E4", 0.22), ("G4", 0.22),
                ]),
                ("ながいのよ", [
                    ("A4", 0.24), ("G4", 0.24), ("E4", 0.24), ("D4", 0.24), ("C4", 0.46),
                ]),
            ],
        },
        "donguri": {
            "title": "どんぐりころころ",
            "display": "♪どんぐりころころ どんぶりこ おいけにはまって さあたいへん♪",
            "phrases": [
                ("どんぐりころころ", [
                    ("C4", 0.18), ("C4", 0.18), ("D4", 0.18), ("E4", 0.18),
                    ("G4", 0.18), ("G4", 0.18), ("A4", 0.18), ("G4", 0.30),
                ]),
                ("どんぶりこ", [
                    ("E4", 0.22), ("D4", 0.22), ("C4", 0.22), ("D4", 0.22), ("E4", 0.40),
                ]),
                ("おいけにはまって", [
                    ("G4", 0.18), ("G4", 0.18), ("A4", 0.18), ("G4", 0.18),
                    ("E4", 0.18), ("D4", 0.18), ("C4", 0.18), ("E4", 0.32),
                ]),
                ("さあたいへん", [
                    ("D4", 0.22), ("E4", 0.22), ("G4", 0.22), ("E4", 0.22), ("D4", 0.22), ("C4", 0.44),
                ]),
            ],
        },
        "birthday": {
            "title": "ハッピーバースデー",
            "display": f"♪ハッピーバースデー トゥーユー ハッピーバースデー ディア {user_name}♪",
            "phrases": [
                ("はっぴーばーすでーとぅーゆー", [
                    ("C4", 0.16), ("C4", 0.16), ("D4", 0.28), ("C4", 0.28),
                    ("F4", 0.28), ("E4", 0.42),
                ]),
                ("はっぴーばーすでーとぅーゆー", [
                    ("C4", 0.16), ("C4", 0.16), ("D4", 0.28), ("C4", 0.28),
                    ("G4", 0.28), ("F4", 0.44),
                ]),
                (f"はっぴーばーすでーでぃあ{user_name}", [
                    ("C4", 0.16), ("C4", 0.16), ("C5", 0.26), ("A4", 0.26),
                    ("F4", 0.26), ("E4", 0.26), ("D4", 0.42),
                ]),
                ("はっぴーばーすでーとぅーゆー", [
                    ("A4", 0.18), ("A4", 0.18), ("G4", 0.28), ("F4", 0.28),
                    ("G4", 0.28), ("F4", 0.48),
                ]),
            ],
        },
        "jingle": {
            "title": "ジングルベル",
            "display": "♪はしれそりよ かぜのように ゆきのはらを かるくはやく♪",
            "phrases": [
                ("はしれそりよ", [
                    ("E4", 0.22), ("E4", 0.22), ("E4", 0.36),
                    ("E4", 0.22), ("E4", 0.22), ("E4", 0.36),
                ]),
                ("かぜのように", [
                    ("E4", 0.22), ("G4", 0.22), ("C4", 0.26), ("D4", 0.18),
                    ("E4", 0.44),
                ]),
                ("ゆきのはらを", [
                    ("F4", 0.22), ("F4", 0.22), ("F4", 0.22), ("F4", 0.22),
                    ("F4", 0.22), ("E4", 0.34),
                ]),
                ("かるくはやく", [
                    ("E4", 0.22), ("E4", 0.22), ("G4", 0.22), ("G4", 0.22),
                    ("F4", 0.22), ("D4", 0.22), ("C4", 0.46),
                ]),
            ],
        },
        "tanabata": {
            "title": "たなばたさま",
            "display": "♪ささのはさらさら のきばにゆれる おほしさまきらきら きんぎんすなご♪",
            "phrases": [
                ("ささのはさらさら", [
                    ("G4", 0.20), ("G4", 0.20), ("A4", 0.20), ("G4", 0.20),
                    ("E4", 0.20), ("G4", 0.20), ("A4", 0.20), ("G4", 0.36),
                ]),
                ("のきばにゆれる", [
                    ("E4", 0.22), ("D4", 0.22), ("C4", 0.22), ("D4", 0.22),
                    ("E4", 0.22), ("G4", 0.22), ("E4", 0.40),
                ]),
                ("おほしさまきらきら", [
                    ("G4", 0.18), ("G4", 0.18), ("A4", 0.18), ("G4", 0.18),
                    ("E4", 0.18), ("G4", 0.18), ("A4", 0.18), ("G4", 0.34),
                ]),
                ("きんぎんすなご", [
                    ("E4", 0.22), ("D4", 0.22), ("C4", 0.22), ("D4", 0.22),
                    ("E4", 0.22), ("D4", 0.22), ("C4", 0.46),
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
    }


_IMPROV_MELODY = [
    ("C4", 0.23), ("D4", 0.23), ("E4", 0.23), ("G4", 0.26),
    ("A4", 0.23), ("G4", 0.23), ("E4", 0.23), ("D4", 0.26),
    ("E4", 0.23), ("F4", 0.23), ("G4", 0.23), ("A4", 0.24),
    ("G4", 0.23), ("E4", 0.23), ("D4", 0.23), ("C4", 0.42),
]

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
        "ハッピーバースデー", "きらきら星", "キラキラ星", "かえるの歌", "チューリップ",
        "ドレミの歌", "ちょうちょう", "ぞうさん", "どんぐりころころ", "むすんでひらいて",
        "ジングルベル", "たなばたさま",
    )
    return any(k in t for k in keywords)


def is_whistle_request(text: str) -> bool:
    t = text.replace(" ", "").replace("　", "")
    return any(k in t for k in ("口笛", "くちぶえ", "クチブエ"))


def _extract_song_topic(text: str) -> str | None:
    """「〇〇の歌を歌って」「〇〇を歌って」「〇〇歌って」から曲名/テーマを抽出する。"""
    m = re.search(r"([一-龯ァ-ヾぁ-んA-Za-z0-9・ー]{1,16})(?:の歌|のうた|について歌|についてうた|を歌|をうた|歌って|うたって)", text)
    if not m:
        return None
    theme = m.group(1).strip("、。！？!? ")
    ignore = {
        "何か", "なにか", "ひとつ", "一曲", "いい", "かわいい", "楽しい", "オリジナル",
        "ちょっと", "なんか", "もう一回", "また", "歌", "うた", "曲", "きょく",
    }
    if not theme or theme in ignore:
        return None
    return theme


def _apply_melody_to_query(q: dict, notes: list[tuple[str, float]]) -> dict:
    """VOICEVOX audio_query の各モーラに音程 (自然対数 log-F0) と長さを適用する。"""
    idx = 0
    for ap in q.get("accent_phrases", []):
        for mora in ap.get("moras", []):
            note_name, dur = notes[idx % len(notes)]
            hz = NOTE_HZ.get(note_name, 392.0)
            v = mora.get("vowel", "")
            if v in ("A", "I", "U", "E", "O"):
                mora["vowel"] = v.lower()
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

        glide = 1.0 - 0.03 * np.exp(-t / 0.025)
        vib = 1.0 + 0.011 * np.sin(2.0 * math.pi * 5.5 * t)
        inst_freq = freq * glide * vib
        dphase = 2.0 * math.pi * inst_freq / sample_rate
        ph = phase + np.cumsum(dphase)
        phase = float(ph[-1] % (2.0 * math.pi))

        sig = np.sin(ph) + 0.07 * np.sin(2.0 * ph)
        breath = rng.normal(0.0, 0.012, size=n)
        breath = np.convolve(breath, np.ones(5) / 5.0, mode="same")
        sig = sig + breath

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


def sing(user_text: str, lyric_fn=None, user_name: str = config.USER_NAME) -> tuple[str, bytes]:
    """
    実在する童謡・定番曲は本物の歌詞＆本物のメロディで歌唱。
    リスト外の現存曲は LLM が実際の1番歌詞を思い出して歌唱、オリジナルテーマなら即興歌詞で歌唱。
    """
    global _last_song_key
    t0 = time.perf_counter()
    songs = _build_songs(user_name or config.USER_NAME)

    # 1. 内蔵レパートリー（実在童謡・定番曲 11 曲 + ミーボのうた）の照合
    song_key = None
    if any(k in user_text for k in ("きらきら", "キラキラ")):
        song_key = "twinkle"
    elif any(k in user_text for k in ("ドレミ", "どれみ")):
        song_key = "doremi"
    elif any(k in user_text for k in ("かえる", "カエル")):
        song_key = "frog"
    elif any(k in user_text for k in ("チューリップ", "ちゅーりっぷ")):
        song_key = "tulip"
    elif any(k in user_text for k in ("ちょうちょう", "チョウチョウ", "蝶々")):
        song_key = "butterfly"
    elif any(k in user_text for k in ("むすんで", "結んで")):
        song_key = "musunde"
    elif any(k in user_text for k in ("ぞうさん", "ゾウサン", "象さん")):
        song_key = "zousan"
    elif any(k in user_text for k in ("どんぐり", "ドングリ")):
        song_key = "donguri"
    elif any(k in user_text for k in ("バースデー", "誕生日", "たんじょうび")):
        song_key = "birthday"
    elif any(k in user_text for k in ("ジングルベル", "じんぐるべる", "クリスマス")):
        song_key = "jingle"
    elif any(k in user_text for k in ("たなばた", "七夕")):
        song_key = "tanabata"
    elif "ミーボ" in user_text and "オリジナル" not in user_text:
        song_key = "meebo"

    # 2. リスト外の曲名・テーマ指定 → 現存曲なら本物の歌詞、オリジナルテーマなら即興歌詞
    topic = _extract_song_topic(user_text) if song_key is None else None
    if topic and lyric_fn is not None:
        lyric = lyric_fn(topic)
        if lyric:
            # 長めの歌詞は 12 文字ごとにブレス分割して綺麗に歌唱
            breath = b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.10)
            parts = [lyric[i : i + 12] for i in range(0, len(lyric), 12)]
            pcm_parts = [_synth_melody_phrase(p, _IMPROV_MELODY) for p in parts if p]
            pcm = breath.join(pcm_parts)
            log.info(f"Sang requested song {topic!r}: {lyric!r} ({len(pcm)}B in {(time.perf_counter()-t0)*1000:.0f}ms)")
            return f"♪{lyric}♪", pcm

    # 3. 曲名指定なしの「何か歌って」→ 実在する定番童謡を中心にランダム選曲
    if song_key is None:
        pool = ["twinkle", "frog", "tulip", "doremi", "butterfly", "zousan", "donguri", "meebo"]
        if "オリジナル" in user_text:
            song_key = "meebo"
        else:
            candidates = [k for k in pool if k != _last_song_key]
            song_key = random.choice(candidates)
    _last_song_key = song_key

    song = songs[song_key]
    pcm_parts = []
    breath = b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.11)
    for phrase_text, notes in song["phrases"]:
        pcm_parts.append(_synth_melody_phrase(phrase_text, notes))
    full_pcm = breath.join(pcm_parts)
    log.info(f"Sang {song['title']}: {len(full_pcm)}B PCM in {(time.perf_counter()-t0)*1000:.0f}ms")
    return song["display"], full_pcm
