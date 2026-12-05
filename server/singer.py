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
                    ("り", "E4", 0.35), ("っ", "CL", 0.15),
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
                    ("な", "C4", 1.75), ("R", "R", 0.25),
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
                [("お", "F4", 0.5), ("そ", "F4", 0.5), ("ら", "E4", 0.5), ("の", "E4", 0.5), ("ほ", "D4", 0.5), ("し", "D4", 0.5), ("よ", "C4", 1.0)],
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
                    ("ぐ", "C4", 0.18), ("わ", "C4", 0.32), ("R", "R", 0.50),
                    ("ぐ", "C4", 0.18), ("わ", "C4", 0.32), ("R", "R", 0.50),
                    ("ぐ", "C4", 0.18), ("わ", "C4", 0.32), ("R", "R", 0.50),
                    ("ぐ", "C4", 0.18), ("わ", "C4", 0.32), ("R", "R", 0.50),
                ],
                [
                    ("け", "C4", 0.25), ("ろ", "C4", 0.25), ("け", "D4", 0.25), ("ろ", "D4", 0.25),
                    ("け", "E4", 0.25), ("ろ", "E4", 0.25), ("け", "F4", 0.25), ("ろ", "F4", 0.25),
                    ("ぐ", "E4", 0.18), ("わ", "E4", 0.32), ("ぐ", "D4", 0.18), ("わ", "D4", 0.32),
                    ("ぐ", "C4", 0.20), ("わ", "C4", 0.80),
                ],
            ],
        },
        # ドレミの歌 (リチャード・ロジャース, C major 4/4, BPM 144, 各2小節=8.0拍厳密)
        "doremi": {
            "title": "ドレミの歌",
            "bpm": 144,
            "display": "♪どはどーなつのど れはれもんのれ みはみんなのみ ふぁはふぁいとのふぁ♪",
            "bars": [
                [("ど", "C4", 1.5), ("は", "D4", 0.5), ("ど", "E4", 1.0), ("お", "E4", 0.5), ("な", "C4", 0.5), ("つ", "E4", 1.0), ("の", "C4", 1.0), ("ど", "E4", 1.75), ("R", "R", 0.25)],
                [("れ", "D4", 1.5), ("は", "E4", 0.5), ("れ", "F4", 0.5), ("も", "F4", 0.5), ("ん", "E4", 0.5), ("の", "D4", 0.5), ("れ", "F4", 3.25), ("R", "R", 0.75)],
                [("み", "E4", 1.5), ("は", "F4", 0.5), ("み", "G4", 1.5), ("ん", "E4", 0.5), ("な", "G4", 1.0), ("の", "E4", 1.0), ("み", "G4", 1.75), ("R", "R", 0.25)],
                [("ふぁ", "F4", 1.5), ("は", "G4", 0.5), ("ふぁ", "A4", 0.5), ("い", "A4", 0.5), ("と", "G4", 0.5), ("の", "F4", 0.5), ("ふぁ", "A4", 3.5), ("R", "R", 0.5)],
            ],
        },
        # ちょうちょう (ドイツ民謡, C major 4/4, BPM 112: ソミミー/ファレレー 原曲忠実)
        "butterfly": {
            "title": "ちょうちょう",
            "bpm": 112,
            "display": "♪ちょうちょう ちょうちょう なのはにとまれ なのはにあいたら さくらにとまれ♪",
            "bars": [
                [
                    ("ちょ", "G4", 0.5), ("う", "E4", 0.5), ("ちょ", "E4", 0.45), ("う", "E4", 0.40), ("R", "R", 0.15),
                    ("ちょ", "F4", 0.5), ("う", "D4", 0.5), ("ちょ", "D4", 0.45), ("う", "D4", 0.40), ("R", "R", 0.15),
                ],
                [("な", "C4", 0.5), ("の", "D4", 0.5), ("は", "E4", 0.5), ("に", "F4", 0.5), ("と", "G4", 0.5), ("ま", "G4", 0.5), ("れ", "G4", 0.85), ("R", "R", 0.15)],
                [("な", "G4", 0.5), ("の", "E4", 0.5), ("は", "E4", 0.5), ("に", "E4", 0.5), ("あ", "F4", 0.5), ("い", "D4", 0.5), ("た", "D4", 0.5), ("ら", "D4", 0.5)],
                [("さ", "C4", 0.5), ("く", "E4", 0.5), ("ら", "G4", 0.5), ("に", "G4", 0.5), ("と", "E4", 0.5), ("ま", "E4", 0.5), ("れ", "E4", 1.0)],
            ],
        },
        # むすんでひらいて (ルソー, C major 4/4, BPM 116: 原曲 E4 E8 D8 C4 C4 | D4 D4 E8 D8 C4 | G4 G8 F8 E4 E4 | D8 C8 D8 E8 C2)
        "musunde": {
            "title": "むすんでひらいて",
            "bpm": 116,
            "display": "♪むすんで ひらいて てをうって むすんで また ひらいて てをうって♪",
            "bars": [
                [("む", "E4", 0.5), ("す", "E4", 0.5), ("ん", "E4", 0.5), ("で", "D4", 0.5), ("ひ", "C4", 0.5), ("ら", "C4", 0.5), ("い", "C4", 0.5), ("て", "C4", 0.5)],
                [("て", "D4", 0.5), ("を", "D4", 0.5), ("う", "D4", 0.35), ("っ", "CL", 0.15), ("て", "D4", 0.5), ("む", "E4", 0.5), ("す", "D4", 0.25), ("ん", "D4", 0.25), ("で", "C4", 0.85), ("R", "R", 0.15)],
                [("ま", "G4", 0.5), ("た", "G4", 0.5), ("ひ", "G4", 0.5), ("ら", "F4", 0.5), ("い", "E4", 1.0), ("て", "E4", 1.0)],
                [("て", "D4", 0.5), ("を", "C4", 0.5), ("う", "D4", 0.40), ("う", "E4", 0.40), ("っ", "CL", 0.20), ("て", "C4", 1.5), ("R", "R", 0.5)],
            ],
        },
        # ぞうさん (團伊玖磨, 原曲 F major 3/4 ワルツ, BPM 104, 8小節×3拍=24.0拍厳密)
        # ファ(1.5)レ(0.5)ド(1) | ファ(1.5)レ(0.5)ド(1) | ファ(1.5)ソ(0.5)ラ(0.5)ド(0.5) | ラ(0.5)ラ(0.5)ソ(0.5)ファ(0.5)ソ(1)
        # ド(1.5)ド(0.5)ラ(1) | レ(0.5)ド(0.5)ラ(1)ファ(1) | ソ(1.5)ラ(0.5)レ(0.5)ド(0.5) | ファ(3)
        "zousan": {
            "title": "ぞうさん",
            "bpm": 104,
            "display": "♪ぞうさん ぞうさん おはながながいのね そうよ かあさんも ながいのよ♪",
            "bars": [
                [
                    ("ぞ", "F4", 1.5), ("う", "D4", 0.5), ("さ", "C4", 0.55), ("ん", "C4", 0.45),
                    ("ぞ", "F4", 1.5), ("う", "D4", 0.5), ("さ", "C4", 0.55), ("ん", "C4", 0.45),
                ],
                [
                    ("お", "F4", 1.5), ("は", "G4", 0.5), ("な", "A4", 0.5), ("が", "C5", 0.5),
                    ("な", "A4", 0.5), ("が", "A4", 0.5), ("い", "G4", 0.5), ("の", "F4", 0.5), ("ね", "G4", 0.85), ("R", "R", 0.15),
                ],
                [
                    ("そ", "C5", 1.5), ("う", "C5", 0.5), ("よ", "A4", 1.0),
                    ("か", "D5", 0.5), ("あ", "C5", 0.5), ("さ", "A4", 0.55), ("ん", "A4", 0.45), ("も", "F4", 1.0),
                ],
                [
                    ("な", "G4", 1.5), ("が", "A4", 0.5), ("い", "D4", 0.5), ("の", "C4", 0.5),
                    ("よ", "F4", 2.5), ("R", "R", 0.5),
                ],
            ],
        },
        # どんぐりころころ (梁田貞, 原曲 C major 2/4 マーチ, BPM 114, 16小節×2拍=32.0拍厳密)
        "donguri": {
            "title": "どんぐりころころ",
            "bpm": 114,
            "display": "♪どんぐりころころ どんぶりこ おいけにはまって さあたいへん どじょうがでてきて こんにちは ぼっちゃんいっしょに あそびましょう♪",
            "bars": [
                [
                    ("ど", "G4", 0.6), ("ん", "G4", 0.4), ("ぐ", "E4", 0.5), ("り", "E4", 0.5),
                    ("こ", "F4", 0.5), ("ろ", "E4", 0.5), ("こ", "D4", 0.5), ("ろ", "C4", 0.5),
                    ("ど", "G4", 0.6), ("ん", "G4", 0.4), ("ぶ", "E4", 0.5), ("り", "E4", 0.5),
                    ("こ", "D4", 1.0), ("R", "R", 1.0),
                ],
                [
                    ("お", "E4", 0.5), ("い", "E4", 0.5), ("け", "G4", 0.5), ("に", "G4", 0.5),
                    ("は", "A4", 0.5), ("ま", "A4", 0.75), ("っ", "CL", 0.25), ("て", "A4", 0.5),
                    ("さ", "C5", 0.6), ("あ", "C5", 0.4), ("た", "E4", 0.5), ("い", "E4", 0.5),
                    ("へ", "G4", 0.6), ("ん", "G4", 0.4), ("R", "R", 1.0),
                ],
                [
                    ("ど", "G4", 0.5), ("じょ", "G4", 0.5), ("う", "E4", 0.5), ("が", "E4", 0.5),
                    ("で", "F4", 0.5), ("て", "E4", 0.5), ("き", "D4", 0.5), ("て", "C4", 0.5),
                    ("こ", "G4", 0.6), ("ん", "G4", 0.4), ("に", "E4", 0.5), ("ち", "E4", 0.5),
                    ("は", "D4", 1.0), ("R", "R", 1.0),
                ],
                [
                    ("ぼ", "G4", 0.70), ("っ", "CL", 0.30), ("ちゃ", "E4", 0.60), ("ん", "E4", 0.40),
                    ("い", "A4", 0.70), ("っ", "CL", 0.30), ("しょ", "G4", 0.50), ("に", "G4", 0.50),
                    ("あ", "A4", 0.50), ("そ", "A4", 0.50), ("び", "B4", 0.50), ("ま", "B4", 0.50),
                    ("しょ", "C5", 0.75), ("う", "C5", 1.00), ("R", "R", 0.25),
                ],
            ],
        },
        # ハッピーバースデー (原曲 F major 3/4, アウフタクト1拍+3拍+2拍=各6.0拍厳密, BPM 112)
        "birthday": {
            "title": "ハッピーバースデー",
            "bpm": 112,
            "display": f"♪ハッピーバースデー トゥーユー ハッピーバースデー トゥーユー ハッピーバースデー ディア {user_name} ハッピーバースデー トゥーユー♪",
            "bars": [
                [
                    ("は", "C4", 0.45), ("っ", "CL", 0.15), ("ぴ", "C4", 0.20), ("い", "C4", 0.20),
                    ("ば", "D4", 0.60), ("あ", "D4", 0.40), ("す", "C4", 0.50), ("で", "C4", 0.50),
                    ("とぅ", "F4", 0.60), ("う", "F4", 0.40), ("ゆ", "E4", 1.00), ("う", "E4", 0.75), ("R", "R", 0.25),
                ],
                [
                    ("は", "C4", 0.45), ("っ", "CL", 0.15), ("ぴ", "C4", 0.20), ("い", "C4", 0.20),
                    ("ば", "D4", 0.60), ("あ", "D4", 0.40), ("す", "C4", 0.50), ("で", "C4", 0.50),
                    ("とぅ", "G4", 0.60), ("う", "G4", 0.40), ("ゆ", "F4", 1.00), ("う", "F4", 0.75), ("R", "R", 0.25),
                ],
                [
                    ("は", "C4", 0.45), ("っ", "CL", 0.15), ("ぴ", "C4", 0.20), ("い", "C4", 0.20),
                    ("ば", "C5", 0.60), ("あ", "C5", 0.40), ("す", "A4", 0.50), ("で", "A4", 0.50),
                    ("でぃ", "F4", 0.60), ("あ", "F4", 0.40), ("き", "E4", 1.00), ("み", "D4", 0.80), ("R", "R", 0.20),
                ],
                [
                    ("は", "Bb4", 0.45), ("っ", "CL", 0.15), ("ぴ", "Bb4", 0.20), ("い", "Bb4", 0.20),
                    ("ば", "A4", 0.60), ("あ", "A4", 0.40), ("す", "F4", 0.50), ("で", "F4", 0.50),
                    ("とぅ", "G4", 0.60), ("う", "G4", 0.40), ("ゆ", "F4", 1.10), ("う", "F4", 0.90),
                ],
            ],
        },
        # ジングルベル (C major 4/4, BPM 184, 各2小節=8.0拍厳密)
        "jingle": {
            "title": "ジングルベル",
            "bpm": 184,
            "display": "♪はしれそりよ かぜのように ゆきのなかを かるくはやくすすめ♪",
            "bars": [
                [("は", "E4", 1.0), ("し", "E4", 1.0), ("れ", "E4", 1.75), ("R", "R", 0.25), ("そ", "E4", 1.0), ("り", "E4", 1.0), ("よ", "E4", 1.75), ("R", "R", 0.25)],
                [("か", "E4", 1.0), ("ぜ", "G4", 1.0), ("の", "C4", 1.5), ("よ", "D4", 0.5), ("う", "E4", 1.0), ("に", "E4", 2.0), ("R", "R", 1.0)],
                [("ゆ", "F4", 1.0), ("き", "F4", 1.0), ("の", "F4", 1.5), ("な", "F4", 0.5), ("か", "F4", 1.0), ("を", "E4", 1.0), ("か", "E4", 1.0), ("る", "E4", 0.5), ("く", "E4", 0.5)],
                [("は", "G4", 1.0), ("や", "G4", 1.0), ("く", "F4", 1.0), ("す", "D4", 0.5), ("す", "D4", 0.5), ("め", "C4", 3.5), ("R", "R", 0.5)],
            ],
        },
        # きよしこの夜 (F.X.グルーバー, 原曲 Bb major 6/8, BPM 116, 全12小節×3.0拍=36.0拍厳密)
        "silent_night": {
            "title": "きよしこの夜",
            "bpm": 116,
            "display": "♪きよしこのよ ほしはひかり すくいのみこは まぶねのなかに ねむりたもう いとやすく♪",
            "bars": [
                [
                    ("き", "F4", 0.75), ("よ", "G4", 0.25), ("し", "F4", 0.5), ("こ", "D4", 0.5), ("の", "D4", 0.5), ("よ", "D4", 0.5),
                    ("ほ", "F4", 0.75), ("し", "G4", 0.25), ("は", "F4", 0.5), ("ひ", "D4", 0.5), ("か", "D4", 0.5), ("り", "D4", 0.5),
                ],
                [
                    ("す", "C5", 0.5), ("く", "C5", 0.5), ("い", "C5", 0.5), ("の", "A4", 1.5),
                    ("み", "Bb4", 1.0), ("こ", "Bb4", 0.5), ("は", "F4", 1.25), ("R", "R", 0.25),
                ],
                [
                    ("ま", "G4", 1.0), ("ぶ", "G4", 0.5), ("ね", "Bb4", 0.75), ("の", "A4", 0.25), ("な", "G4", 0.5),
                    ("か", "F4", 0.75), ("あ", "G4", 0.25), ("に", "F4", 0.5), ("い", "D4", 1.25), ("R", "R", 0.25),
                ],
                [
                    ("ね", "G4", 1.0), ("む", "G4", 0.5), ("り", "Bb4", 0.75), ("い", "A4", 0.25), ("た", "G4", 0.5),
                    ("も", "F4", 0.75), ("お", "G4", 0.25), ("う", "F4", 0.5), ("う", "D4", 1.25), ("R", "R", 0.25),
                ],
                [
                    ("い", "C5", 1.0), ("と", "C5", 0.5), ("お", "Eb5", 0.75), ("や", "C5", 0.25), ("す", "A4", 0.5),
                    ("く", "Bb4", 1.5), ("う", "D5", 1.0), ("R", "R", 0.5),
                ],
                [
                    ("ね", "Bb4", 0.75), ("む", "F4", 0.25), ("り", "D4", 0.5), ("た", "F4", 0.75), ("も", "Eb4", 0.25), ("う", "C4", 0.5),
                    ("う", "Bb3", 2.5), ("R", "R", 0.5),
                ],
            ],
        },
        # おめでとうクリスマス / We Wish You a Merry Christmas (イギリス民謡, G major 3/4, BPM 138, 各6.0拍厳密)
        "we_wish": {
            "title": "おめでとうクリスマス",
            "bpm": 138,
            "display": "♪おめでとうクリスマス おめでとうクリスマス おめでとうクリスマス よいおとしを♪",
            "bars": [
                [
                    ("お", "D4", 1.0), ("め", "G4", 1.0), ("で", "G4", 0.5), ("と", "A4", 0.5), ("う", "G4", 0.5), ("く", "F#4", 0.5),
                    ("り", "E4", 0.5), ("す", "E4", 0.5), ("ま", "E4", 0.5), ("す", "E4", 0.5),
                ],
                [
                    ("お", "E4", 1.0), ("め", "A4", 1.0), ("で", "A4", 0.5), ("と", "B4", 0.5), ("う", "A4", 0.5), ("く", "G4", 0.5),
                    ("り", "F#4", 0.5), ("す", "F#4", 0.5), ("ま", "D4", 0.5), ("す", "D4", 0.5),
                ],
                [
                    ("お", "D4", 1.0), ("め", "B4", 1.0), ("で", "B4", 0.5), ("と", "C5", 0.5), ("う", "B4", 0.5), ("く", "A4", 0.5),
                    ("り", "G4", 0.5), ("す", "G4", 0.5), ("ま", "E4", 0.5), ("す", "E4", 0.5),
                ],
                [
                    ("よ", "D4", 0.5), ("い", "D4", 0.5), ("お", "E4", 1.0), ("と", "A4", 1.0), ("し", "F#4", 1.0),
                    ("を", "G4", 1.75), ("R", "R", 0.25),
                ],
            ],
        },
        # 赤鼻のトナカイ (Johnny Marks, 原曲 C major 4/4, BPM 144, 各2小節=8.0拍厳密)
        "rudolph": {
            "title": "赤鼻のトナカイ",
            "bpm": 144,
            "display": "♪まっかなおはなの トナカイさんは いつもみんなの わらいもの♪",
            "bars": [
                [
                    ("ま", "G4", 0.35), ("っ", "CL", 0.15), ("か", "A4", 1.0), ("な", "G4", 0.5),
                    ("お", "E4", 1.0), ("は", "C5", 1.0), ("な", "A4", 1.0), ("の", "G4", 2.5), ("R", "R", 0.5),
                ],
                [
                    ("と", "G4", 0.5), ("な", "A4", 0.5), ("か", "G4", 0.5), ("い", "A4", 0.5),
                    ("さ", "G4", 1.0), ("ん", "C5", 1.0), ("は", "B4", 3.5), ("R", "R", 0.5),
                ],
                [
                    ("い", "F4", 0.5), ("つ", "G4", 1.0), ("も", "F4", 0.5),
                    ("み", "D4", 1.0), ("ん", "B4", 1.0), ("な", "A4", 1.0), ("の", "G4", 2.5), ("R", "R", 0.5),
                ],
                [
                    ("わ", "G4", 1.0), ("ら", "A4", 1.0), ("い", "G4", 1.0), ("も", "A4", 1.0),
                    ("の", "E4", 3.5), ("R", "R", 0.5),
                ],
            ],
        },
        # サンタが街にやってくる (J. Fred Coots, 原曲 C major 4/4, BPM 138, アウフタクト1拍+7小節×4拍=29.0拍厳密)
        "santa_town": {
            "title": "サンタが街にやってくる",
            "bpm": 138,
            "display": "♪さああなたから メリークリスマス わたしから メリークリスマス サンタクロースイズ カミングトゥータウン♪",
            "bars": [
                [
                    ("さ", "G4", 0.6), ("あ", "G4", 0.4),
                    ("あ", "E4", 0.5), ("な", "F4", 0.5), ("た", "G4", 0.5), ("か", "G4", 0.5), ("ら", "G4", 1.0), ("R", "R", 1.0),
                ],
                [
                    ("め", "A4", 0.5), ("り", "B4", 0.5), ("い", "C5", 0.5), ("く", "C5", 0.5),
                    ("り", "C5", 0.5), ("す", "C5", 0.5), ("ま", "C5", 0.5), ("す", "C5", 0.5),
                ],
                [
                    ("わ", "E4", 0.5), ("た", "F4", 0.5), ("し", "G4", 1.0), ("か", "G4", 1.0), ("ら", "G4", 1.0),
                    ("め", "A4", 0.5), ("り", "G4", 0.5), ("い", "F4", 0.5), ("く", "F4", 0.5),
                    ("り", "F4", 0.5), ("す", "F4", 0.5), ("ま", "F4", 0.5), ("す", "F4", 0.5),
                ],
                [
                    ("さ", "E4", 0.6), ("ん", "E4", 0.4), ("た", "G4", 1.0), ("く", "C4", 0.5), ("ろ", "C4", 0.5), ("う", "E4", 0.5), ("す", "E4", 0.5),
                    ("い", "D4", 0.5), ("ず", "D4", 0.5), ("か", "F4", 0.5), ("み", "F4", 0.5), ("ん", "F4", 0.5), ("ぐ", "F4", 0.5), ("とぅ", "B3", 0.6), ("う", "B3", 0.4),
                    ("た", "C4", 1.0), ("う", "C4", 1.0), ("ん", "C4", 1.5), ("R", "R", 0.5),
                ],
            ],
        },
        # あわてんぼうのサンタクロース (小林亜星, F major 4/4, BPM 122, アウフタクト1拍+10小節×4拍=41.0拍厳密)
        "awatenbou": {
            "title": "あわてんぼうのサンタクロース",
            "bpm": 122,
            "display": "♪あわてんぼうのサンタクロース クリスマスまえにやってきた いそいでリンリンリン ならしておくれよかねを リンリンリン♪",
            "bars": [
                [
                    ("あ", "C4", 0.5), ("わ", "F4", 0.5),
                    ("て", "A4", 0.5), ("ん", "A4", 0.5), ("ぼ", "G4", 0.5), ("う", "G4", 0.5), ("の", "F4", 1.0), ("さ", "F4", 0.5), ("ん", "G4", 0.5),
                    ("た", "F4", 0.5), ("く", "F4", 0.5), ("ろ", "F4", 0.5), ("う", "D4", 0.5), ("す", "C4", 1.0), ("く", "C4", 0.5), ("り", "C4", 0.5),
                ],
                [
                    ("す", "F4", 0.5), ("ま", "F4", 0.5), ("す", "F4", 0.5), ("ま", "A4", 0.5), ("え", "C5", 1.0), ("に", "A4", 1.0),
                    ("や", "G4", 0.7), ("っ", "CL", 0.3), ("て", "A4", 0.5), ("き", "F4", 0.5), ("た", "G4", 1.0), ("い", "C4", 0.5), ("そ", "F4", 0.5),
                ],
                [
                    ("い", "A4", 0.5), ("で", "A4", 0.5), ("り", "A4", 0.5), ("ん", "G4", 0.5), ("り", "F4", 0.6), ("ん", "F4", 0.4), ("り", "F4", 0.5), ("ん", "F4", 0.5),
                    ("い", "Bb4", 0.5), ("そ", "Bb4", 0.5), ("い", "Bb4", 0.5), ("で", "C5", 0.5), ("り", "D5", 0.6), ("ん", "D5", 0.4), ("り", "D5", 0.6), ("ん", "D5", 0.4),
                ],
                [
                    ("な", "C5", 0.5), ("ら", "C5", 0.5), ("し", "A4", 0.5), ("て", "C5", 0.5), ("お", "Bb4", 0.5), ("く", "Bb4", 0.5), ("れ", "A4", 0.5), ("よ", "G4", 0.5),
                    ("か", "F4", 0.5), ("ね", "F4", 0.5), ("を", "F4", 1.0), ("R", "R", 1.0), ("り", "D5", 0.5), ("ん", "D5", 0.5),
                ],
                [
                    ("り", "C5", 0.55), ("ん", "C5", 0.45), ("り", "A4", 0.5), ("ん", "C5", 0.5),
                    ("り", "Bb4", 0.55), ("ん", "Bb4", 0.45), ("り", "A4", 0.5), ("ん", "G4", 0.5),
                    ("り", "F4", 1.0), ("ん", "F4", 1.5), ("R", "R", 1.5),
                ],
            ],
        },
        # たなばたさま (下総皖一, 原曲 F major 4/4, BPM 144, 8小節×4拍=32.0拍厳密)
        "tanabata": {
            "title": "たなばたさま",
            "bpm": 144,
            "display": "♪ささのはさらさら のきばにゆれる おほしさまきらきら きんぎんすなご♪",
            "bars": [
                [("さ", "C4", 1.0), ("さ", "C4", 1.0), ("の", "F4", 1.0), ("は", "G4", 1.0), ("さ", "A4", 1.0), ("ら", "A4", 0.5), ("さ", "A4", 0.5), ("ら", "A4", 1.0), ("R", "R", 1.0)],
                [("の", "A4", 1.0), ("き", "C5", 1.0), ("ば", "C5", 1.0), ("に", "A4", 1.0), ("ゆ", "G4", 1.0), ("れ", "A4", 1.0), ("る", "G4", 1.0), ("R", "R", 1.0)],
                [("お", "A4", 1.0), ("ほ", "A4", 0.5), ("し", "A4", 0.5), ("さ", "C5", 1.0), ("ま", "A4", 1.0), ("き", "G4", 1.0), ("ら", "F4", 0.5), ("き", "F4", 0.5), ("ら", "D4", 1.0), ("R", "R", 1.0)],
                [("き", "F4", 1.0), ("ん", "D4", 1.0), ("ぎ", "C4", 1.0), ("ん", "F4", 1.0), ("す", "G4", 1.0), ("な", "A4", 1.0), ("ご", "F4", 1.5), ("R", "R", 0.5)],
            ],
        },
        # メリーさんのひつじ (C major 4/4, BPM 180, 原曲 E4. D8 C4 D4 | E4 E4 E4 R4 | D4 D4 D4 R4 | E4 G4 G4 R4 ...)
        "mary": {
            "title": "メリーさんのひつじ",
            "bpm": 180,
            "display": "♪めりーさんのひつじ ひつじ ひつじ めりーさんのひつじ まっしろけのけ♪",
            "bars": [
                [
                    ("め", "E4", 1.30), ("り", "D4", 0.40), ("い", "D4", 0.30), ("さ", "C4", 0.55), ("ん", "C4", 0.45), ("の", "D4", 1.0),
                    ("ひ", "E4", 1.0), ("つ", "E4", 1.0), ("じ", "E4", 1.0), ("R", "R", 1.0),
                ],
                [
                    ("ひ", "D4", 1.0), ("つ", "D4", 1.0), ("じ", "D4", 1.0), ("R", "R", 1.0),
                    ("ひ", "E4", 1.0), ("つ", "G4", 1.0), ("じ", "G4", 1.0), ("R", "R", 1.0),
                ],
                [
                    ("め", "E4", 1.30), ("り", "D4", 0.40), ("い", "D4", 0.30), ("さ", "C4", 0.55), ("ん", "C4", 0.45), ("の", "D4", 1.0),
                    ("ひ", "E4", 1.0), ("つ", "E4", 1.0), ("じ", "E4", 1.0),
                ],
                [
                    ("ま", "E4", 0.70), ("っ", "CL", 0.30),
                    ("し", "D4", 1.0), ("ろ", "D4", 1.0), ("け", "E4", 1.0), ("の", "D4", 1.0),
                    ("け", "C4", 2.5), ("R", "R", 1.5),
                ],
            ],
        },
        # ミーボのうた (オリジナル, C major 4/4, BPM 118, 各4.0拍厳密)
        "meebo": {
            "title": "ミーボのうた",
            "bpm": 118,
            "display": f"♪ミーボだよ {user_name}だいすき いっしょにあそぼ♪",
            "bars": [
                [("み", "C4", 0.5), ("い", "E4", 0.5), ("ぼ", "G4", 0.5), ("だ", "A4", 0.5), ("よ", "G4", 1.5), ("R", "R", 0.5)],
                [("だ", "F4", 0.5), ("い", "E4", 0.5), ("す", "D4", 0.5), ("き", "E4", 0.5), ("だ", "F4", 0.5), ("よ", "G4", 1.0), ("R", "R", 0.5)],
                [("い", "G4", 0.5), ("っ", "CL", 0.15), ("しょ", "A4", 0.35), ("に", "G4", 0.5), ("あ", "F4", 0.5), ("そ", "E4", 0.5), ("ぼ", "D4", 0.5), ("う", "C4", 1.0)],
            ],
        },
    }


_WHISTLE_MELODIES = [
    [(1046.5, 0.16), (1174.7, 0.14), (1318.5, 0.20), (0.0, 0.05), (1568.0, 0.18), (1318.5, 0.16), (1568.0, 0.34)],
    [(1318.5, 0.15), (1568.0, 0.15), (1760.0, 0.22), (0.0, 0.05), (1568.0, 0.16), (1318.5, 0.16), (1046.5, 0.30)],
    [(1046.5, 0.14), (1318.5, 0.14), (1568.0, 0.18), (1760.0, 0.14), (1568.0, 0.32)],
]

_CHRISTMAS_SONG_KEYS = ("jingle", "silent_night", "we_wish", "rudolph", "santa_town", "awatenbou")
_last_song_key: Optional[str] = None
_itunes_cache: dict[str, tuple[float, list[dict]]] = {}


def is_last_song_christmas() -> bool:
    return _last_song_key in _CHRISTMAS_SONG_KEYS


def is_sing_request(text: str) -> bool:
    t = text.replace(" ", "").replace("　", "")
    keywords = (
        "歌って", "うたって", "歌うたって", "歌をうたって", "歌を歌って",
        "うたして", "歌して", "歌ってください", "うたってください",
        "なにか歌", "何か歌", "何が歌", "一曲", "うたきかせて", "歌聞かせて", "歌聴かせて",
        "ハッピーバースデー", "きらきら星", "キラキラ星", "かえるの歌", "チューリップ",
        "ドレミの歌", "ちょうちょう", "ぞうさん", "どんぐりころころ", "むすんでひらいて",
        "ジングルベル", "たなばたさま", "メリーさんのひつじ",
        "クリスマスソング", "クリスマスの歌", "クリスマスのうた",
        "きよしこの夜", "きよしこのよる", "サイレントナイト",
        "赤鼻のトナカイ", "あかはなのとなかい", "トナカイ",
        "サンタが街に", "サンタがまちに", "あわてんぼう", "おめでとうクリスマス",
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
                m["vowel_length"] = max(0.04, target_sec)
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
        # 小節間の余分な無音ドリフトを防ぎ、楽譜内の休符 (R) でメトロノーム厳密拍を守る
        q["prePhonemeLength"] = 0.005
        q["postPhonemeLength"] = 0.005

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
    elif any(k in user_text for k in ("ジングルベル", "じんぐるべる")):
        song_key = "jingle"
    elif any(k in user_text for k in ("きよしこの", "サイレントナイト", "silent night", "Silent Night")):
        song_key = "silent_night"
    elif any(k in user_text for k in ("おめでとうクリスマス", "ウィーウィッシュ", "ウィッシュユー", "we wish", "We Wish")):
        song_key = "we_wish"
    elif any(k in user_text for k in ("赤鼻", "あかはな", "トナカイ", "となかい", "ルドルフ")):
        song_key = "rudolph"
    elif any(k in user_text for k in ("サンタが街", "サンタがまち", "カミングトゥ")):
        song_key = "santa_town"
    elif any(k in user_text for k in ("あわてんぼう", "リンリンリン", "りんりんりん")):
        song_key = "awatenbou"
    elif any(k in user_text for k in ("クリスマス", "サンタ")):
        cands = [k for k in _CHRISTMAS_SONG_KEYS if k != _last_song_key]
        song_key = random.choice(cands)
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
    client = httpx.Client(timeout=18.0)
    try:
        pcm_parts = [_synth_events_bar(bar, bpm, client, url) for bar in song["bars"]]
    finally:
        client.close()
    full_pcm = b"".join(pcm_parts)
    log.info(f"Sang {song['title']} (BPM={bpm}): {len(full_pcm)}B ({len(full_pcm)/48000:.2f}s) in {(time.perf_counter()-t0)*1000:.0f}ms")
    return song["display"], full_pcm
