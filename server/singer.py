"""
singer.py — 正確な拍・音階 (log-F0 + 子音含めた厳密ビート長制御) による
VOICEVOX リアルタイム歌唱エンジン & 口笛シンセサイザー

対応レイヤー:
  1. スプレッドシート「曲リスト」のユーザー登録曲（任意アーティスト・任意メロディ）
  2. 本家楽譜に忠実な童謡・定番曲 12 曲（チューリップ・きらきら星・かえるのうた・ドレミの歌・
     ちょうちょう・むすんでひらいて・ぞうさん・どんぐりころころ・ハッピーバースデー・
     ジングルベル・たなばたさま・メリーさんのひつじ）＋ ミーボのうた
  3. 全アーティスト・J-POP 網羅モード（SixTONES / Snow Man / YOASOBI / Ado / 米津玄師 /
     Mrs. GREEN APPLE / 嵐 ほか何でも iTunes JP API で実在曲名・アーティストを照合し、
     LLM が曲調・BPM・キー・リズム付きスコアを生成して歌唱）
"""

import logging
import math
import random
import re
import time
from typing import Optional

import httpx
import numpy as np

import config
import tts

log = logging.getLogger("miibo.singer")

# ── クロマチック全半音テーブル (G3〜F5, シャープ・フラット両対応) ──
NOTE_HZ: dict[str, float] = {
    "G3": 196.00, "G#3": 207.65, "Ab3": 207.65,
    "A3": 220.00, "A#3": 233.08, "Bb3": 233.08,
    "B3": 246.94,
    "C4": 261.63, "C#4": 277.18, "Db4": 277.18,
    "D4": 293.66, "D#4": 311.13, "Eb4": 311.13,
    "E4": 329.63,
    "F4": 349.23, "F#4": 369.99, "Gb4": 369.99,
    "G4": 392.00, "G#4": 415.30, "Ab4": 415.30,
    "A4": 440.00, "A#4": 466.16, "Bb4": 466.16,
    "B4": 493.88,
    "C5": 523.25, "C#5": 554.37, "Db5": 554.37,
    "D5": 587.33, "D#5": 622.25, "Eb5": 622.25,
    "E5": 659.25,
    "F5": 698.46,
}

# 各音符イベント: (1モーラひらがな or "R", 音名 or "R" or "CL", 四分音符ベースの拍数)
ScoreEvent = tuple[str, str, float]

# ── スプレッドシート「曲リスト」からの動的カスタム曲キャッシュ ──
_custom_songs: list[dict] = []


def set_custom_songs(rows: list[dict]):
    """スプレッドシート「曲リスト」シートのデータを反映する。"""
    global _custom_songs
    parsed = []
    for r in rows:
        title = str(r.get("title") or "").strip()
        artist = str(r.get("artist") or "").strip()
        bpm = float(r.get("bpm") or 116)
        score_str = str(r.get("score") or "").strip()
        if not title or not score_str:
            continue
        events = parse_compact_score(score_str)
        if events:
            parsed.append({"title": title, "artist": artist, "bpm": bpm, "events": events})
    _custom_songs = parsed
    if parsed:
        log.info(f"Loaded {len(parsed)} custom songs from Sheets")


def parse_compact_score(score_str: str) -> list[ScoreEvent]:
    """
    コンパクト記法を ScoreEvent 列にパースする。
    例: "さ:C4:0.5 い:D4:0.5 た:E4:1.0 R:R:0.5"
    """
    events: list[ScoreEvent] = []
    for tok in re.split(r"[\s,、]+", score_str.strip()):
        if not tok:
            continue
        parts = tok.split(":")
        if len(parts) < 2:
            continue
        mora = parts[0].strip()
        note = parts[1].strip()
        beats = 0.5
        if len(parts) >= 3:
            try:
                beats = max(0.1, min(4.0, float(parts[2])))
            except ValueError:
                beats = 0.5
        if mora.upper() == "R" or note.upper() == "R":
            events.append(("R", "R", beats))
        elif note in NOTE_HZ or note.upper() == "CL":
            events.append((mora, note, beats))
    return events


# ── 本家楽譜に 100% 忠実な童謡・定番曲スコア (BPM + 1モーラ1音符厳密ビート) ──

def _build_songs(user_name: str) -> dict:
    return {
        # チューリップ (井上武士, C major 4/4, BPM 112)
        # ドレミー ドレミー ソミレドレミレー ドレミー ドレミー ソミレドレミドー ソソミソララソー ミミレレドー
        "tulip": {
            "title": "チューリップ",
            "bpm": 112,
            "display": "♪さいた さいた ちゅーりっぷのはなが ならんだ ならんだ あかしろきいろ どのはなみても きれいだな♪",
            "bars": [
                [
                    ("さ", "C4", 0.5), ("い", "D4", 0.5), ("た", "E4", 1.0),
                    ("さ", "C4", 0.5), ("い", "D4", 0.5), ("た", "E4", 1.0),
                ],
                [
                    ("ちゅ", "G4", 0.25), ("う", "G4", 0.25),
                    ("り", "E4", 0.38), ("っ", "CL", 0.12),
                    ("ぷ", "D4", 0.5), ("の", "C4", 0.5),
                    ("は", "D4", 0.5), ("な", "E4", 0.5), ("が", "D4", 1.0),
                ],
                [
                    ("な", "C4", 0.5), ("ら", "D4", 0.35), ("ん", "D4", 0.15), ("だ", "E4", 1.0),
                    ("な", "C4", 0.5), ("ら", "D4", 0.35), ("ん", "D4", 0.15), ("だ", "E4", 1.0),
                ],
                [
                    ("あ", "G4", 0.5), ("か", "E4", 0.5), ("し", "D4", 0.5), ("ろ", "C4", 0.5),
                    ("き", "D4", 0.5), ("い", "E4", 0.5), ("ろ", "C4", 1.0),
                ],
                [
                    ("ど", "G4", 0.5), ("の", "G4", 0.5), ("は", "E4", 0.5), ("な", "G4", 0.5),
                    ("み", "A4", 0.5), ("て", "A4", 0.5), ("も", "G4", 1.0),
                ],
                [
                    ("き", "E4", 0.5), ("れ", "E4", 0.5), ("い", "D4", 0.5), ("だ", "D4", 0.5),
                    ("な", "C4", 1.6),
                ],
            ],
        },
        # きらきら星 (フランス民謡, C major 4/4, BPM 108)
        "twinkle": {
            "title": "きらきら星",
            "bpm": 108,
            "display": "♪きらきらひかる おそらのほしよ まばたきしては みんなをみてる きらきらひかる おそらのほしよ♪",
            "bars": [
                [("き", "C4", 0.5), ("ら", "C4", 0.5), ("き", "G4", 0.5), ("ら", "G4", 0.5), ("ひ", "A4", 0.5), ("か", "A4", 0.5), ("る", "G4", 1.0)],
                [("お", "F4", 0.5), ("そ", "F4", 0.5), ("ら", "E4", 0.5), ("の", "E4", 0.5), ("ほ", "D4", 0.5), ("し", "D4", 0.5), ("よ", "C4", 1.0)],
                [("ま", "G4", 0.5), ("ば", "G4", 0.5), ("た", "F4", 0.5), ("き", "F4", 0.5), ("し", "E4", 0.5), ("て", "E4", 0.5), ("は", "D4", 1.0)],
                [("み", "G4", 0.5), ("ん", "G4", 0.5), ("な", "F4", 0.5), ("を", "F4", 0.5), ("み", "E4", 0.5), ("て", "E4", 0.5), ("る", "D4", 1.0)],
                [("き", "C4", 0.5), ("ら", "C4", 0.5), ("き", "G4", 0.5), ("ら", "G4", 0.5), ("ひ", "A4", 0.5), ("か", "A4", 0.5), ("る", "G4", 1.0)],
                [("お", "F4", 0.5), ("そ", "F4", 0.5), ("ら", "E4", 0.5), ("の", "E4", 0.5), ("ほ", "D4", 0.5), ("し", "D4", 0.5), ("よ", "C4", 1.3)],
            ],
        },
        # かえるのうた (ドイツ民謡, C major 4/4, BPM 114)
        "frog": {
            "title": "かえるのうた",
            "bpm": 114,
            "display": "♪かえるのうたが きこえてくるよ ぐわ ぐわ ぐわ ぐわ けろけろけろけろ ぐわぐわぐわ♪",
            "bars": [
                [("か", "C4", 0.5), ("え", "D4", 0.5), ("る", "E4", 0.5), ("の", "F4", 0.5), ("う", "E4", 0.5), ("た", "D4", 0.5), ("が", "C4", 1.0)],
                [("き", "E4", 0.5), ("こ", "F4", 0.5), ("え", "G4", 0.5), ("て", "A4", 0.5), ("く", "G4", 0.5), ("る", "F4", 0.5), ("よ", "E4", 1.0)],
                [
                    ("ぐ", "C4", 0.2), ("わ", "C4", 0.35), ("R", "R", 0.45),
                    ("ぐ", "C4", 0.2), ("わ", "C4", 0.35), ("R", "R", 0.45),
                    ("ぐ", "C4", 0.2), ("わ", "C4", 0.35), ("R", "R", 0.45),
                    ("ぐ", "C4", 0.2), ("わ", "C4", 0.35), ("R", "R", 0.45),
                ],
                [
                    ("け", "C4", 0.25), ("ろ", "C4", 0.25), ("け", "D4", 0.25), ("ろ", "D4", 0.25),
                    ("け", "E4", 0.25), ("ろ", "E4", 0.25), ("け", "F4", 0.25), ("ろ", "F4", 0.25),
                    ("ぐ", "E4", 0.2), ("わ", "E4", 0.3), ("ぐ", "D4", 0.2), ("わ", "D4", 0.3),
                    ("ぐ", "C4", 0.2), ("わ", "C4", 0.9),
                ],
            ],
        },
        # ドレミの歌 (リチャード・ロジャース, C major 4/4, BPM 126)
        "doremi": {
            "title": "ドレミの歌",
            "bpm": 126,
            "display": "♪どはどーなつのど れはれもんのれ みはみんなのみ ふぁはふぁいとのふぁ♪",
            "bars": [
                [("ど", "C4", 1.5), ("は", "D4", 0.5), ("ど", "E4", 1.0), ("お", "E4", 0.5), ("な", "C4", 0.5), ("つ", "E4", 1.0), ("の", "C4", 1.0), ("ど", "E4", 1.8)],
                [("れ", "D4", 1.5), ("は", "E4", 0.5), ("れ", "F4", 0.5), ("も", "F4", 0.5), ("ん", "E4", 0.5), ("の", "D4", 0.5), ("れ", "F4", 2.2)],
                [("み", "E4", 1.5), ("は", "F4", 0.5), ("み", "G4", 1.5), ("ん", "E4", 0.5), ("な", "G4", 1.0), ("の", "E4", 1.0), ("み", "G4", 1.8)],
                [("ふぁ", "F4", 1.5), ("は", "G4", 0.5), ("ふぁ", "A4", 0.5), ("い", "A4", 0.5), ("と", "G4", 0.5), ("の", "F4", 0.5), ("ふぁ", "A4", 2.2)],
            ],
        },
        # ちょうちょう (ドイツ民謡, C major 4/4, BPM 112)
        "butterfly": {
            "title": "ちょうちょう",
            "bpm": 112,
            "display": "♪ちょうちょう ちょうちょう なのはにとまれ なのはにあいたら さくらにとまれ♪",
            "bars": [
                [
                    ("ちょ", "G4", 0.25), ("う", "G4", 0.25), ("ちょ", "E4", 0.5), ("う", "E4", 0.75), ("R", "R", 0.25),
                    ("ちょ", "F4", 0.25), ("う", "F4", 0.25), ("ちょ", "D4", 0.5), ("う", "D4", 0.75), ("R", "R", 0.25),
                ],
                [("な", "C4", 0.5), ("の", "D4", 0.5), ("は", "E4", 0.5), ("に", "F4", 0.5), ("と", "G4", 0.5), ("ま", "G4", 0.5), ("れ", "G4", 1.0)],
                [("な", "G4", 0.5), ("の", "E4", 0.5), ("は", "E4", 0.5), ("に", "E4", 0.5), ("あ", "F4", 0.5), ("い", "D4", 0.5), ("た", "D4", 0.5), ("ら", "D4", 0.5)],
                [("さ", "C4", 0.5), ("く", "E4", 0.5), ("ら", "G4", 0.5), ("に", "G4", 0.5), ("と", "E4", 0.5), ("ま", "E4", 0.5), ("れ", "E4", 1.2)],
            ],
        },
        # むすんでひらいて (ルソー, C major 4/4, BPM 108)
        "musunde": {
            "title": "むすんでひらいて",
            "bpm": 108,
            "display": "♪むすんで ひらいて てをうって むすんで またひらいて てをうって そのてをうえに♪",
            "bars": [
                [("む", "E4", 0.5), ("す", "E4", 0.5), ("ん", "E4", 0.5), ("で", "D4", 0.5), ("ひ", "C4", 0.5), ("ら", "C4", 0.5), ("い", "C4", 0.5), ("て", "C4", 0.5)],
                [("て", "D4", 0.5), ("を", "D4", 0.5), ("う", "F4", 0.38), ("っ", "CL", 0.12), ("て", "E4", 0.5), ("む", "D4", 0.5), ("す", "D4", 0.5), ("ん", "C4", 0.5), ("で", "C4", 0.8)],
                [("ま", "G4", 0.5), ("た", "G4", 0.5), ("ひ", "F4", 0.5), ("ら", "F4", 0.5), ("い", "E4", 0.5), ("て", "E4", 0.5), ("て", "D4", 0.5), ("を", "D4", 0.5)],
                [("う", "G4", 0.38), ("っ", "CL", 0.12), ("て", "F4", 0.5), ("そ", "E4", 0.5), ("の", "E4", 0.5), ("て", "D4", 0.5), ("を", "D4", 0.5), ("う", "C4", 0.5), ("え", "C4", 0.5), ("に", "C4", 1.0)],
            ],
        },
        # ぞうさん (團伊玖磨, 3/4 ワルツ, BPM 122)
        "zousan": {
            "title": "ぞうさん",
            "bpm": 122,
            "display": "♪ぞうさん ぞうさん おはながながいのね そうよ かあさんも ながいのよ♪",
            "bars": [
                [("ぞ", "G4", 1.0), ("う", "G4", 0.5), ("さ", "E4", 0.5), ("ん", "G4", 1.0), ("ぞ", "A4", 1.0), ("う", "G4", 0.5), ("さ", "E4", 0.5), ("ん", "E4", 1.0)],
                [("お", "C4", 0.5), ("は", "D4", 0.5), ("な", "E4", 0.5), ("が", "G4", 0.5), ("な", "A4", 0.5), ("が", "G4", 0.5), ("い", "E4", 0.5), ("の", "D4", 0.5), ("ね", "E4", 1.5)],
                [("そ", "A4", 1.0), ("う", "A4", 0.5), ("よ", "A4", 0.5), ("か", "G4", 0.5), ("あ", "E4", 0.5), ("さ", "G4", 0.5), ("ん", "G4", 0.5), ("も", "E4", 1.0)],
                [("な", "C4", 0.5), ("が", "D4", 0.5), ("い", "E4", 0.5), ("の", "G4", 0.5), ("よ", "C4", 1.8)],
            ],
        },
        # どんぐりころころ (梁田貞, 2/4 マーチ, BPM 116)
        "donguri": {
            "title": "どんぐりころころ",
            "bpm": 116,
            "display": "♪どんぐりころころ どんぶりこ おいけにはまって さあたいへん♪",
            "bars": [
                [
                    ("ど", "G4", 0.38), ("ん", "G4", 0.12), ("ぐ", "A4", 0.25), ("り", "G4", 0.25),
                    ("こ", "E4", 0.25), ("ろ", "C4", 0.25), ("こ", "D4", 0.25), ("ろ", "E4", 0.25),
                    ("ど", "G4", 0.25), ("ん", "G4", 0.25), ("ぶ", "E4", 0.25), ("り", "E4", 0.25), ("こ", "E4", 0.8),
                ],
                [
                    ("お", "G4", 0.38), ("い", "G4", 0.12), ("け", "A4", 0.25), ("に", "G4", 0.25),
                    ("は", "E4", 0.25), ("ま", "C4", 0.25), ("っ", "CL", 0.12), ("て", "D4", 0.25),
                    ("さ", "E4", 0.25), ("あ", "E4", 0.25), ("た", "D4", 0.25), ("い", "D4", 0.25),
                    ("へ", "C4", 0.5), ("ん", "C4", 0.7),
                ],
            ],
        },
        # ハッピーバースデー (3/4, F major -> C4開始・Bb4正確対応, BPM 116)
        "birthday": {
            "title": "ハッピーバースデー",
            "bpm": 116,
            "display": f"♪ハッピーバースデー トゥーユー ハッピーバースデー ディア {user_name}♪",
            "bars": [
                [("は", "C4", 0.35), ("っ", "CL", 0.12), ("ぴ", "C4", 0.28), ("い", "C4", 0.25), ("ば", "D4", 0.75), ("あ", "D4", 0.25), ("す", "C4", 0.75), ("で", "F4", 0.75), ("え", "E4", 1.3)],
                [("は", "C4", 0.35), ("っ", "CL", 0.12), ("ぴ", "C4", 0.28), ("い", "C4", 0.25), ("ば", "D4", 0.75), ("あ", "D4", 0.25), ("す", "C4", 0.75), ("で", "G4", 0.75), ("え", "F4", 1.3)],
                [("は", "C4", 0.35), ("っ", "CL", 0.12), ("ぴ", "C4", 0.28), ("い", "C4", 0.25), ("ば", "C5", 0.75), ("す", "A4", 0.75), ("で", "F4", 0.75), ("でぃ", "E4", 0.75), ("あ", "D4", 0.9)],
                [("は", "Bb4", 0.35), ("っ", "CL", 0.12), ("ぴ", "Bb4", 0.28), ("い", "Bb4", 0.25), ("ば", "A4", 0.75), ("す", "F4", 0.75), ("で", "G4", 0.75), ("え", "F4", 1.5)],
            ],
        },
        # ジングルベル (C major 4/4, BPM 132)
        "jingle": {
            "title": "ジングルベル",
            "bpm": 132,
            "display": "♪はしれそりよ かぜのように ゆきのなかを かるくはやく♪",
            "bars": [
                [("は", "E4", 0.5), ("し", "E4", 0.5), ("れ", "E4", 1.0), ("そ", "E4", 0.5), ("り", "E4", 0.5), ("よ", "E4", 1.0)],
                [("か", "E4", 0.5), ("ぜ", "G4", 0.5), ("の", "C4", 0.75), ("よ", "D4", 0.25), ("う", "E4", 0.5), ("に", "E4", 1.3)],
                [("ゆ", "F4", 0.5), ("き", "F4", 0.5), ("の", "F4", 0.75), ("な", "F4", 0.25), ("か", "F4", 0.5), ("を", "E4", 0.5), ("か", "E4", 0.5), ("る", "E4", 0.25), ("く", "E4", 0.25)],
                [("は", "G4", 0.5), ("や", "G4", 0.5), ("く", "F4", 0.5), ("す", "D4", 0.5), ("す", "C4", 0.5), ("め", "C4", 1.2)],
            ],
        },
        # たなばたさま (下総皖一, C major 4/4, BPM 104)
        "tanabata": {
            "title": "たなばたさま",
            "bpm": 104,
            "display": "♪ささのはさらさら のきばにゆれる おほしさまきらきら きんぎんすなご♪",
            "bars": [
                [("さ", "G4", 0.5), ("さ", "G4", 0.5), ("の", "A4", 0.5), ("は", "G4", 0.5), ("さ", "E4", 0.5), ("ら", "G4", 0.5), ("さ", "A4", 0.5), ("ら", "G4", 0.5)],
                [("の", "E4", 0.5), ("き", "D4", 0.5), ("ば", "C4", 0.5), ("に", "D4", 0.5), ("ゆ", "E4", 0.5), ("れ", "G4", 0.5), ("る", "E4", 1.2)],
                [("お", "G4", 0.5), ("ほ", "G4", 0.5), ("し", "A4", 0.5), ("さ", "G4", 0.5), ("ま", "E4", 0.5), ("き", "G4", 0.5), ("ら", "A4", 0.5), ("き", "G4", 0.5), ("ら", "G4", 0.5)],
                [("き", "E4", 0.5), ("ん", "D4", 0.5), ("ぎ", "C4", 0.5), ("ん", "D4", 0.5), ("す", "E4", 0.5), ("な", "D4", 0.5), ("ご", "C4", 1.4)],
            ],
        },
        # メリーさんのひつじ (C major 4/4, BPM 116)
        "mary": {
            "title": "メリーさんのひつじ",
            "bpm": 116,
            "display": "♪めりーさんのひつじ めえめえひつじ めりーさんのひつじ まっしろけ♪",
            "bars": [
                [("め", "E4", 0.5), ("り", "D4", 0.5), ("い", "C4", 0.5), ("さ", "D4", 0.5), ("ん", "E4", 0.5), ("の", "E4", 0.5), ("ひ", "E4", 0.5), ("つ", "E4", 0.25), ("じ", "E4", 0.25)],
                [("め", "D4", 0.5), ("え", "D4", 0.5), ("め", "D4", 0.5), ("え", "D4", 0.5), ("ひ", "E4", 0.5), ("つ", "G4", 0.5), ("じ", "G4", 1.0)],
                [("め", "E4", 0.5), ("り", "D4", 0.5), ("い", "C4", 0.5), ("さ", "D4", 0.5), ("ん", "E4", 0.5), ("の", "E4", 0.5), ("ひ", "E4", 0.5), ("つ", "E4", 0.25), ("じ", "E4", 0.25)],
                [("ま", "D4", 0.5), ("っ", "CL", 0.15), ("し", "D4", 0.35), ("ろ", "E4", 0.5), ("け", "D4", 0.5), ("え", "C4", 1.3)],
            ],
        },
        # ミーボのうた (オリジナル, C major 4/4, BPM 118)
        "meebo": {
            "title": "ミーボのうた",
            "bpm": 118,
            "display": f"♪ミーボだよ {user_name}だいすき いっしょにあそぼ♪",
            "bars": [
                [("み", "C4", 0.5), ("い", "E4", 0.5), ("ぼ", "G4", 0.5), ("だ", "A4", 0.5), ("よ", "G4", 1.0)],
                [("だ", "F4", 0.5), ("い", "E4", 0.5), ("す", "D4", 0.5), ("き", "E4", 0.5), ("だ", "F4", 0.5), ("よ", "G4", 1.0)],
                [("い", "G4", 0.5), ("っ", "CL", 0.15), ("しょ", "A4", 0.35), ("に", "G4", 0.5), ("あ", "F4", 0.5), ("そ", "E4", 0.5), ("ぼ", "D4", 0.5), ("う", "C4", 1.2)],
            ],
        },
    }


_WHISTLE_MELODIES = [
    [(1046.5, 0.16), (1174.7, 0.14), (1318.5, 0.20), (0.0, 0.05), (1568.0, 0.18), (1318.5, 0.16), (1568.0, 0.34)],
    [(1318.5, 0.15), (1568.0, 0.15), (1760.0, 0.22), (0.0, 0.05), (1568.0, 0.16), (1318.5, 0.16), (1046.5, 0.30)],
    [(1046.5, 0.14), (1318.5, 0.14), (1568.0, 0.18), (1760.0, 0.14), (1568.0, 0.32)],
]

_last_song_key: Optional[str] = None
_itunes_cache: dict[str, tuple[float, list[dict]]] = {}


def is_sing_request(text: str) -> bool:
    t = text.replace(" ", "").replace("　", "")
    keywords = (
        "歌って", "うたって", "歌うたって", "歌をうたって", "歌を歌って",
        "うたして", "歌して", "歌ってください", "うたってください",
        "なにか歌", "何か歌", "何が歌", "一曲", "うたきかせて", "歌聞かせて", "歌聴かせて",
        "ハッピーバースデー", "きらきら星", "キラキラ星", "かえるの歌", "チューリップ",
        "ドレミの歌", "ちょうちょう", "ぞうさん", "どんぐりころころ", "むすんでひらいて",
        "ジングルベル", "たなばたさま", "メリーさんのひつじ",
    )
    return any(k in t for k in keywords)


def is_whistle_request(text: str) -> bool:
    t = text.replace(" ", "").replace("　", "")
    return any(k in t for k in ("口笛", "くちぶえ", "クチブエ"))


def _extract_song_topic(text: str) -> Optional[str]:
    """「SixTONESのImitation Rain歌って」「SixTONESの曲歌って」「〇〇を歌って」から曲/アーティスト名を抽出。
    「何か歌って」「何か歌を歌って」「楽しい歌を歌って」などの汎用リクエストは None を返し、
    確実に本家楽譜の内蔵レパートリーから選曲させる。
    """
    t_raw = text.strip()
    t_nospace = re.sub(r"[\s　]+", "", t_raw)
    # まず先頭の呼びかけや汎用修飾を取り除いた文字列が汎用歌リクエストそのものなら None
    generic_full = re.sub(
        r"^(?:ねえ|なあ|ミーボ|みーぼ)?[、,]*"
        r"(?:ちょっと|なんか|何か|なにか|何が|なにが|ひとつ|1曲|一曲|いい|かわいい|可愛い|楽しい|たのしい|好きな|すきな|おすすめ|おすすめの|オリジナル|また|もう一回|もう1回)*"
        r"(?:の)?(?:歌|うた|曲|きょく)?(?:を)?(?:歌って|うたって|歌して|うたして|聴かせて|聞かせて|きかせて)(?:ください|くれ|ね|よ)?[！!？?。]*$",
        "",
        t_nospace,
    )
    if generic_full == "":
        return None

    patterns = [
        r"^(.{1,30}?)(?:の曲|の歌|のうた|について歌|についてうた)(?:を)?(?:歌って|うたって|聴かせて|聞かせて)",
        r"^(.{1,30}?)(?:を歌って|をうたって|歌って|うたって)",
    ]
    ignore = {
        "何か", "なにか", "何が", "なにが", "何か歌", "なにか歌", "何かうた", "なにかうた",
        "何か曲", "なにか曲", "ひとつ", "一曲", "1曲", "いい", "いい歌", "いい曲",
        "かわいい", "かわいい歌", "楽しい", "楽しい歌", "オリジナル", "オリジナルの歌",
        "ちょっと", "なんか", "もう一回", "また", "歌", "うた", "曲", "きょく", "ミーボ",
    }
    for pat in patterns:
        m = re.search(pat, t_raw)
        if m:
            topic = re.sub(r"^(?:ミーボ[、,\s]*|ねえ[、,\s]*|ちょっと\s*|なんか\s*)", "", m.group(1)).strip("、。！？!? のを")
            topic_ns = re.sub(r"[\s　]+", "", topic)
            topic_clean = re.sub(r"(?:の)?(?:歌|うた|曲|きょく)$", "", topic_ns).strip()
            if topic and topic_ns not in ignore and topic_clean and topic_clean not in ignore:
                return topic
    return None


def lookup_itunes_jp(query: str) -> Optional[dict]:
    """iTunes JP Search API（無料・キー不要）でアーティスト名・実在曲名を高速検索する。"""
    q = (query or "").strip()
    if not q:
        return None
    now = time.time()
    cached = _itunes_cache.get(q)
    if cached and (now - cached[0]) < 3600:
        results = cached[1]
    else:
        results = []
        try:
            r = httpx.get(
                "https://itunes.apple.com/search",
                params={"term": q, "country": "jp", "entity": "song", "limit": 8},
                timeout=2.5,
            )
            if r.status_code == 200:
                results = r.json().get("results") or []
                _itunes_cache[q] = (now, results)
        except Exception as e:
            log.debug(f"iTunes lookup failed ({q}): {e}")
    if not results:
        return None
    # Backing Track / Instrumental / カラオケ版は除外して本物の歌を優先
    vocal_results = [
        it for it in results
        if not any(b in str(it.get("trackName", "")).lower() for b in ("backing track", "instrumental", "karaoke", "カラオケ", "off vocal"))
    ]
    if vocal_results:
        results = vocal_results
    # アーティスト名だけ指定された場合は人気曲上位からランダム選択して毎回楽しめるように！
    top_pool = results[: min(5, len(results))]
    pick = results[0]
    q_low = q.lower()
    if any(q_low == str(it.get("artistName", "")).lower() for it in top_pool):
        pick = random.choice(top_pool)
    return {
        "artist": str(pick.get("artistName") or ""),
        "track": str(pick.get("trackName") or ""),
        "genre": str(pick.get("primaryGenreName") or "J-Pop"),
    }


def _synth_events_bar(events: list[ScoreEvent], bpm: float, client: httpx.Client, url: str) -> bytes:
    """
    1小節〜1フレーズの ScoreEvent 列を、子音長＋母音長＝厳密ビート長 (60/bpm * beats) で
    1モーラ対1音符の完全同期合成する。休符 (R) は正確な無音サンプルを挿入する。
    """
    beat_sec = 60.0 / max(50.0, min(220.0, bpm))
    sr = config.TTS_SAMPLE_RATE

    # 休符 "R" で連続歌唱セグメントに分割して合成
    segments: list[list[ScoreEvent] | float] = []
    cur: list[ScoreEvent] = []
    for ev in events:
        if ev[0].upper() == "R" or ev[1].upper() == "R":
            if cur:
                segments.append(cur)
                cur = []
            segments.append(float(ev[2]))
        else:
            cur.append(ev)
    if cur:
        segments.append(cur)

    pcm_chunks: list[bytes] = []
    for seg in segments:
        if isinstance(seg, float):
            n_sil = max(1, int(sr * seg * beat_sec))
            pcm_chunks.append(b"\x00\x00" * n_sil)
            continue

        phrase_text = "".join(ev[0] for ev in seg)
        if not phrase_text:
            continue

        q = client.post(
            f"{url}/audio_query",
            params={"text": phrase_text, "speaker": config.SPEAKER_ID},
        ).json()

        # VOICEVOX の全モーラをフラット展開
        moras = []
        for ap in q.get("accent_phrases", []):
            for m in ap.get("moras", []):
                moras.append(m)
            if ap.get("pause_mora"):
                ap["pause_mora"]["vowel_length"] = 0.0

        # 1モーラ対1音符で厳密に音程(log-F0)と合計長さ(子音+母音 == target_sec)を合わせる！
        for i, m in enumerate(moras):
            ev = seg[i] if i < len(seg) else seg[-1]
            note_name = ev[1]
            target_sec = max(0.06, float(ev[2]) * beat_sec)

            v = m.get("vowel", "")
            if v in ("A", "I", "U", "E", "O"):
                m["vowel"] = v.lower()

            if m.get("vowel") == "cl" or note_name.upper() == "CL":
                m["pitch"] = 0.0
                m["vowel_length"] = min(target_sec, 0.09)
            else:
                hz = NOTE_HZ.get(note_name, 392.0)
                m["pitch"] = math.log(hz)
                c_len = m.get("consonant_length")
                if c_len is not None and c_len > 0:
                    c_clamped = min(float(c_len), target_sec * 0.28, 0.060)
                    m["consonant_length"] = c_clamped
                    m["vowel_length"] = max(0.045, target_sec - c_clamped)
                else:
                    m["vowel_length"] = max(0.045, target_sec)

        q["speedScale"] = 1.0
        q["pitchScale"] = 0.0
        q["intonationScale"] = 1.0
        q["volumeScale"] = 1.0
        q["outputSamplingRate"] = sr
        q["prePhonemeLength"] = 0.015
        q["postPhonemeLength"] = 0.025

        wav = client.post(
            f"{url}/synthesis",
            params={"speaker": config.SPEAKER_ID},
            json=q,
        ).content

        pcm = wav[44:]
        idx = wav.find(b"data")
        if idx != -1 and idx + 8 <= len(wav):
            dlen = int.from_bytes(wav[idx + 4 : idx + 8], "little")
            pcm = wav[idx + 8 : idx + 8 + dlen]
        if len(pcm) % 2 == 1:
            pcm = pcm[:-1]
        pcm_chunks.append(pcm)

    return b"".join(pcm_chunks)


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


def sing(user_text: str, score_fn=None, user_name: str = config.USER_NAME) -> tuple[str, bytes]:
    """
    1) スプレッドシート「曲リスト」登録曲
    2) 本家楽譜に忠実な童謡・定番曲 12 曲
    3) SixTONES ほか全アーティスト・J-POP 曲（iTunes JP 実在曲検索 + LLM BPM/音階スコア作曲）
    を厳密ビート＆クロマチック音階で歌唱し、(表示テキスト, 24kHz PCM16) を返す。
    """
    global _last_song_key
    t0 = time.perf_counter()
    url = tts.get_active_voicevox_url()
    songs = _build_songs(user_name or config.USER_NAME)

    # 1. スプレッドシート「曲リスト」のユーザー登録曲と照合
    low_text = user_text.lower()
    for cs in _custom_songs:
        if cs["title"].lower() in low_text or (cs["artist"] and cs["artist"].lower() in low_text):
            client = httpx.Client(timeout=15.0)
            try:
                pcm = _synth_events_bar(cs["events"], cs["bpm"], client, url)
            finally:
                client.close()
            disp = f"♪{cs['title']}♪"
            log.info(f"Sang Sheets song {cs['title']!r} ({len(pcm)}B in {(time.perf_counter()-t0)*1000:.0f}ms)")
            return disp, pcm

    # 2. 内蔵レパートリー（本家楽譜に忠実な 12 曲 + ミーボのうた）の照合
    song_key = None
    if any(k in user_text for k in ("チューリップ", "ちゅーりっぷ")):
        song_key = "tulip"
    elif any(k in user_text for k in ("きらきら", "キラキラ")):
        song_key = "twinkle"
    elif any(k in user_text for k in ("ドレミ", "どれみ")):
        song_key = "doremi"
    elif any(k in user_text for k in ("かえる", "カエル")):
        song_key = "frog"
    elif any(k in user_text for k in ("ちょうちょう", "チョウチョウ", "蝶々")):
        song_key = "butterfly"
    elif any(k in user_text for k in ("むすんで", "結んで")):
        song_key = "musunde"
    elif any(k in user_text for k in ("ぞうさん", "ゾウサン", "象さん")):
        song_key = "zousan"
    elif any(k in user_text for k in ("どんぐり", "ドングリ")):
        song_key = "donguri"
    elif any(k in user_text for k in ("メリーさん", "めりーさん", "ひつじ")):
        song_key = "mary"
    elif any(k in user_text for k in ("バースデー", "誕生日", "たんじょうび")):
        song_key = "birthday"
    elif any(k in user_text for k in ("ジングルベル", "じんぐるべる", "クリスマス")):
        song_key = "jingle"
    elif any(k in user_text for k in ("たなばた", "七夕")):
        song_key = "tanabata"
    elif "ミーボ" in user_text and "オリジナル" not in user_text:
        song_key = "meebo"

    # 3. SixTONES ほか任意アーティスト・任意曲名・オリジナルテーマ → iTunes JP 照合 + LLM 音階スコア作曲
    topic = _extract_song_topic(user_text) if song_key is None else None
    if topic and score_fn is not None:
        info = lookup_itunes_jp(topic)
        artist = info["artist"] if info else ""
        track = info["track"] if info else topic
        genre = info["genre"] if info else ""
        composed = score_fn(topic=topic, artist=artist, track=track, genre=genre)
        if composed and composed.get("events"):
            bpm = float(composed.get("bpm") or 120)
            events: list[ScoreEvent] = composed["events"]
            # 12音符ごとに小節分割して自然なブレスで合成
            client = httpx.Client(timeout=18.0)
            try:
                pcm_parts = []
                breath = b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.08)
                for i in range(0, len(events), 12):
                    pcm_parts.append(_synth_events_bar(events[i : i + 12], bpm, client, url))
                pcm = breath.join(pcm_parts)
            finally:
                client.close()
            title_label = f"{artist}「{track}」" if artist else track
            lyric_disp = composed.get("display") or "".join(e[0] for e in events if e[0] != "R")
            log.info(f"Sang artist/custom song {title_label} (BPM={bpm}, {len(events)} notes, {len(pcm)}B in {(time.perf_counter()-t0)*1000:.0f}ms)")
            return f"♪{title_label} {lyric_disp}♪", pcm

    # 4. 曲名指定なしの「何か歌って」→ 実在する定番童謡を中心にランダム選曲
    if song_key is None:
        pool = ["tulip", "twinkle", "frog", "doremi", "butterfly", "zousan", "donguri", "mary", "meebo"]
        if "オリジナル" in user_text:
            song_key = "meebo"
        else:
            candidates = [k for k in pool if k != _last_song_key]
            song_key = random.choice(candidates)
    _last_song_key = song_key

    song = songs[song_key]
    bpm = float(song["bpm"])
    breath = b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.06)
    client = httpx.Client(timeout=18.0)
    try:
        pcm_parts = [_synth_events_bar(bar, bpm, client, url) for bar in song["bars"]]
    finally:
        client.close()
    full_pcm = breath.join(pcm_parts)
    log.info(f"Sang {song['title']} (BPM={bpm}): {len(full_pcm)}B ({len(full_pcm)/48000:.2f}s) in {(time.perf_counter()-t0)*1000:.0f}ms")
    return song["display"], full_pcm
