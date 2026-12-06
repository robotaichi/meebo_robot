# games.py — ミーボの確定判定ミニゲームエンジン (じゃんけん / あっち向いてホイ / しりとり)
# LLM に勝敗や文字ルールを任せると「パー対グーであいこ」等の誤判定が起きるため、
# すべて決定論的な Python ロジックで 100% 正確に判定します。
from __future__ import annotations

import logging
import random
import re
import time
from dataclasses import dataclass, field
from typing import Awaitable, Callable, Optional

log = logging.getLogger("meebo.games")

GAME_TIMEOUT_SEC = 90.0

# ── じゃんけん定数 ──
HAND_ROCK = "rock"
HAND_SCISSORS = "scissors"
HAND_PAPER = "paper"
ALL_HANDS = (HAND_ROCK, HAND_SCISSORS, HAND_PAPER)

HAND_JA = {
    HAND_ROCK: "グー",
    HAND_SCISSORS: "チョキ",
    HAND_PAPER: "パー",
}

# key が value に勝つ (完全決定論的テーブル)
WIN_OVER = {
    HAND_ROCK: HAND_SCISSORS,
    HAND_SCISSORS: HAND_PAPER,
    HAND_PAPER: HAND_ROCK,
}

# ── あっち向いてホイ定数 ──
DIRS = ("up", "down", "left", "right")
DIR_JA = {"up": "上", "down": "下", "left": "左", "right": "右"}

# ── かな正規化・長音母音テーブル ──
SMALL_TO_BIG = str.maketrans("ゃゅょぁぃぅぇぉゎっ", "やゆよあいうえおわつ")

VOWEL_ROW = {
    "あ": "あ", "か": "あ", "が": "あ", "さ": "あ", "ざ": "あ", "た": "あ", "だ": "あ",
    "な": "あ", "は": "あ", "ば": "あ", "ぱ": "あ", "ま": "あ", "や": "あ", "ら": "あ", "わ": "あ",
    "い": "い", "き": "い", "ぎ": "い", "し": "い", "じ": "い", "ち": "い", "ぢ": "い",
    "に": "い", "ひ": "い", "び": "い", "ぴ": "い", "み": "い", "り": "い",
    "う": "う", "く": "う", "ぐ": "う", "す": "う", "ず": "う", "つ": "う", "づ": "う",
    "ぬ": "う", "ふ": "う", "ぶ": "う", "ぷ": "う", "む": "う", "ゆ": "う", "る": "う",
    "え": "え", "け": "え", "げ": "え", "せ": "え", "ぜ": "え", "て": "え", "で": "え",
    "ね": "え", "へ": "え", "べ": "え", "ぺ": "え", "め": "え", "れ": "え",
    "お": "お", "こ": "お", "ご": "お", "そ": "お", "ぞ": "お", "と": "お", "ど": "お",
    "の": "お", "ほ": "お", "ぼ": "お", "ぽ": "お", "も": "お", "よ": "お", "ろ": "お", "を": "お",
}

EQUIV_KANA = {"ぢ": "じ", "づ": "ず", "を": "お"}

# よくある漢字単語のフォールバック読み辞書 (クラウド等で VOICEVOX が無い場合も正確に読める)
COMMON_KANJI_READINGS: dict[str, str] = {
    "林檎": "りんご", "蜜柑": "みかん", "葡萄": "ぶどう", "苺": "いちご", "桃": "もも",
    "梨": "なし", "柿": "かき", "栗": "くり", "桜": "さくら", "向日葵": "ひまわり",
    "薔薇": "ばら", "猫": "ねこ", "犬": "いぬ", "鳥": "とり", "魚": "さかな",
    "象": "ぞう", "熊": "くま", "虎": "とら", "兎": "うさぎ", "狐": "きつね",
    "狸": "たぬき", "猿": "さる", "馬": "うま", "牛": "うし", "豚": "ぶた",
    "羊": "ひつじ", "鶏": "にわとり", "亀": "かめ", "蛙": "かえる", "蛇": "へび",
    "海": "うみ", "山": "やま", "川": "かわ", "空": "そら", "雲": "くも",
    "雨": "あめ", "雪": "ゆき", "風": "かぜ", "雷": "かみなり", "太陽": "たいよう",
    "月": "つき", "星": "ほし", "虹": "にじ", "花": "はな", "木": "き",
    "森": "もり", "石": "いし", "水": "みず", "火": "ひ", "氷": "こおり",
    "車": "くるま", "電車": "でんしゃ", "飛行機": "ひこうき", "船": "ふね", "自転車": "じてんしゃ",
    "家": "いえ", "学校": "がっこう", "公園": "こうえん", "東京": "とうきょう", "日本": "にほん",
    "時計": "とけい", "傘": "かさ", "帽子": "ぼうし", "靴": "くつ", "鞄": "かばん",
    "本": "ほん", "鉛筆": "えんぴつ", "机": "つくえ", "椅子": "いす", "電話": "でんわ",
    "寿司": "すし", "刺身": "さしみ", "天ぷら": "てんぷら", "卵": "たまご", "肉": "にく",
    "米": "こめ", "餅": "もち", "豆腐": "とうふ", "納豆": "なっとう", "お茶": "おちゃ",
    "音楽": "おんがく", "歌": "うた", "太鼓": "たいこ", "笛": "ふえ", "野球": "やきゅう",
    "眼鏡": "めがね", "鏡": "かがみ", "鍵": "かぎ", "財布": "さいふ", "手紙": "てがみ",
    "手": "て", "足": "あし", "目": "め", "耳": "みみ", "鼻": "はな", "口": "くち",
    "頭": "あたま", "髪": "かみ", "心": "こころ", "夢": "ゆめ", "愛": "あい",
    "朝": "あさ", "昼": "ひる", "夜": "よる", "春": "はる", "夏": "なつ", "秋": "あき", "冬": "ふゆ",
    "赤": "あか", "青": "あお", "白": "しろ", "黒": "くろ", "緑": "みどり", "黄色": "きいろ",
}

# しりとり内蔵辞書 (全かな 5語以上・すべて「ん」で終わらない安心・楽しい語彙)
SHIRITORI_DICT: dict[str, list[tuple[str, str]]] = {
    "あ": [("あり", "あり"), ("あさがお", "あさがお"), ("あひる", "あひる"), ("あめだま", "あめだま"), ("あじさい", "あじさい"), ("あいすくりーむ", "あいすくりーむ")],
    "い": [("いちご", "いちご"), ("いるか", "いるか"), ("いぬ", "いぬ"), ("いす", "いす"), ("いもむし", "いもむし"), ("いぐあな", "いぐあな")],
    "う": [("うさぎ", "うさぎ"), ("うみ", "うみ"), ("うし", "うし"), ("うめぼし", "うめぼし"), ("うきわ", "うきわ"), ("うぐいす", "うぐいす")],
    "え": [("えんぴつ", "えんぴつ"), ("えび", "えび"), ("えのぐ", "えのぐ"), ("えいが", "えいが"), ("えだまめ", "えだまめ"), ("えぷろん", "えぷろん")],
    "お": [("おにぎり", "おにぎり"), ("おむらいす", "おむらいす"), ("おもちゃ", "おもちゃ"), ("おふろ", "おふろ"), ("おりがみ", "おりがみ"), ("おおさか", "おおさか")],
    "か": [("かめ", "かめ"), ("からす", "からす"), ("かえる", "かえる"), ("かぼちゃ", "かぼちゃ"), ("かぶとむし", "かぶとむし"), ("かれー", "かれー")],
    "き": [("きつね", "きつね"), ("きいちご", "きいちご"), ("きのこ", "きのこ"), ("きつつき", "きつつき"), ("きゅうり", "きゅうり"), ("きゃべつ", "きゃべつ")],
    "く": [("くま", "くま"), ("くじら", "くじら"), ("くり", "くり"), ("くるま", "くるま"), ("くも", "くも"), ("くっきー", "くっきー")],
    "け": [("けーき", "けーき"), ("けむし", "けむし"), ("けしごむ", "けしごむ"), ("けいと", "けいと"), ("けちゃっぷ", "けちゃっぷ"), ("けやき", "けやき")],
    "こ": [("こあら", "こあら"), ("こま", "こま"), ("こおり", "こおり"), ("こすもす", "こすもす"), ("ころっけ", "ころっけ"), ("こーひー", "こーひー")],
    "さ": [("さくら", "さくら"), ("さかな", "さかな"), ("さる", "さる"), ("さつまいも", "さつまいも"), ("さんま", "さんま"), ("さいころ", "さいころ")],
    "し": [("しまうま", "しまうま"), ("しか", "しか"), ("しいたけ", "しいたけ"), ("しろくま", "しろくま"), ("しゃぼんだま", "しゃぼんだま"), ("しゅーくりーむ", "しゅーくりーむ")],
    "す": [("すいか", "すいか"), ("すし", "すし"), ("すずめ", "すずめ"), ("すべりだい", "すべりだい"), ("すぱげってぃ", "すぱげってぃ"), ("すたー", "すたー")],
    "せ": [("せみ", "せみ"), ("せろり", "せろり"), ("せーたー", "せーたー"), ("せかい", "せかい"), ("せなか", "せなか"), ("せんべい", "せんべい")],
    "そ": [("そら", "そら"), ("そば", "そば"), ("そり", "そり"), ("そふぁー", "そふぁー"), ("そーせーじ", "そーせーじ"), ("そふとくりーむ", "そふとくりーむ")],
    "た": [("たぬき", "たぬき"), ("たまご", "たまご"), ("たこ", "たこ"), ("たいやき", "たいやき"), ("たんぽぽ", "たんぽぽ"), ("たいよう", "たいよう")],
    "ち": [("ちーず", "ちーず"), ("ちきゅう", "ちきゅう"), ("ちょうちょ", "ちょうちょ"), ("ちゅーりっぷ", "ちゅーりっぷ"), ("ちくわ", "ちくわ"), ("ちぇりー", "ちぇりー")],
    "つ": [("つみき", "つみき"), ("つばめ", "つばめ"), ("つき", "つき"), ("つくし", "つくし"), ("つり", "つり"), ("つばき", "つばき")],
    "て": [("てがみ", "てがみ"), ("てぶくろ", "てぶくろ"), ("てんとうむし", "てんとうむし"), ("てれび", "てれび"), ("てんぷら", "てんぷら"), ("てにす", "てにす")],
    "と": [("とまと", "とまと"), ("とら", "とら"), ("とけい", "とけい"), ("とんぼ", "とんぼ"), ("とうもろこし", "とうもろこし"), ("とーすと", "とーすと")],
    "な": [("なす", "なす"), ("なし", "なし"), ("なめこ", "なめこ"), ("なっとう", "なっとう"), ("なつやすみ", "なつやすみ"), ("なべ", "なべ")],
    "に": [("にじ", "にじ"), ("にわとり", "にわとり"), ("にくまん", "にくまん"), ("にんにく", "にんにく"), ("にちようび", "にちようび"), ("にぼし", "にぼし")],
    "ぬ": [("ぬいぐるみ", "ぬいぐるみ"), ("ぬりえ", "ぬりえ"), ("ぬかづけ", "ぬかづけ"), ("ぬま", "ぬま"), ("ぬの", "ぬの"), ("ぬーどる", "ぬーどる")],
    "ね": [("ねこ", "ねこ"), ("ねずみ", "ねずみ"), ("ねぎ", "ねぎ"), ("ねくたい", "ねくたい"), ("ねんど", "ねんど"), ("ねっくれす", "ねっくれす")],
    "の": [("のり", "のり"), ("のーと", "のーと"), ("のこぎり", "のこぎり"), ("のはら", "のはら"), ("のりまき", "のりまき"), ("のどあめ", "のどあめ")],
    "は": [("はなび", "はなび"), ("はむすたー", "はむすたー"), ("はちみつ", "はちみつ"), ("はみがき", "はみがき"), ("はんばーぐ", "はんばーぐ"), ("はくさい", "はくさい")],
    "ひ": [("ひまわり", "ひまわり"), ("ひこうき", "ひこうき"), ("ひよこ", "ひよこ"), ("ひつじ", "ひつじ"), ("ひるね", "ひるね"), ("ひじき", "ひじき")],
    "ふ": [("ふね", "ふね"), ("ふくろう", "ふくろう"), ("ふじさん", "ふじさん"), ("ふうりん", "ふうりん"), ("ふるーつ", "ふるーつ"), ("ふたば", "ふたば")],
    "へ": [("へび", "へび"), ("へりこぷたー", "へりこぷたー"), ("へちま", "へちま"), ("へあぴん", "へあぴん"), ("へるめっと", "へるめっと"), ("へや", "へや")],
    "ほ": [("ほたる", "ほたる"), ("ほし", "ほし"), ("ほうき", "ほうき"), ("ほたて", "ほたて"), ("ほっとけーき", "ほっとけーき"), ("ほっぺた", "ほっぺた")],
    "ま": [("まくら", "まくら"), ("まぐろ", "まぐろ"), ("まんごー", "まんごー"), ("まっちゃ", "まっちゃ"), ("まりも", "まりも"), ("まめ", "まめ")],
    "み": [("みかん", "みかん"), ("みつばち", "みつばち"), ("みずうみ", "みずうみ"), ("みそしる", "みそしる"), ("みーぼ", "みーぼ"), ("みるく", "みるく")],
    "む": [("むし", "むし"), ("むらさき", "むらさき"), ("むささび", "むささび"), ("むぎちゃ", "むぎちゃ"), ("むすび", "むすび"), ("むーす", "むーす")],
    "め": [("めだか", "めだか"), ("めがね", "めがね"), ("めだまやき", "めだまやき"), ("めいぷる", "めいぷる"), ("めろでぃー", "めろでぃー"), ("めじろ", "めじろ")],
    "も": [("もも", "もも"), ("もぐら", "もぐら"), ("もみじ", "もみじ"), ("もち", "もち"), ("もやし", "もやし"), ("もるもっと", "もるもっと")],
    "や": [("やきいも", "やきいも"), ("やきそば", "やきそば"), ("やま", "やま"), ("やぎ", "やぎ"), ("やきゅう", "やきゅう"), ("やどかり", "やどかり")],
    "ゆ": [("ゆきだるま", "ゆきだるま"), ("ゆり", "ゆり"), ("ゆびわ", "ゆびわ"), ("ゆず", "ゆず"), ("ゆかた", "ゆかた"), ("ゆうやけ", "ゆうやけ")],
    "よ": [("よぞら", "よぞら"), ("よーぐると", "よーぐると"), ("よっと", "よっと"), ("よもぎ", "よもぎ"), ("よつば", "よつば"), ("ようふく", "ようふく")],
    "ら": [("らっこ", "らっこ"), ("らっぱ", "らっぱ"), ("らくだ", "らくだ"), ("らじお", "らじお"), ("らむね", "らむね"), ("らべんだー", "らべんだー")],
    "り": [("りんご", "りんご"), ("りす", "りす"), ("りぼん", "りぼん"), ("りょこう", "りょこう"), ("りゅう", "りゅう"), ("りぞっと", "りぞっと")],
    "る": [("るびー", "るびー"), ("るーれっと", "るーれっと"), ("るすばん", "るすばん"), ("るーぺ", "るーぺ"), ("るーむ", "るーむ"), ("るーらー", "るーらー")],
    "れ": [("れもん", "れもん"), ("れたす", "れたす"), ("れいぞうこ", "れいぞうこ"), ("れっさーぱんだ", "れっさーぱんだ"), ("れーずん", "れーずん"), ("れしぴ", "れしぴ")],
    "ろ": [("ろけっと", "ろけっと"), ("ろぼっと", "ろぼっと"), ("ろーるけーき", "ろーるけーき"), ("ろば", "ろば"), ("ろうそく", "ろうそく"), ("ろーず", "ろーず")],
    "わ": [("わに", "わに"), ("わっふる", "わっふる"), ("わたあめ", "わたあめ"), ("わかめ", "わかめ"), ("わさび", "わさび"), ("わごむ", "わごむ")],
    "が": [("がっこう", "がっこう"), ("がらす", "がらす"), ("がーべら", "がーべら"), ("がまぐち", "がまぐち"), ("がちょう", "がちょう"), ("がーりっく", "がーりっく")],
    "ぎ": [("ぎたー", "ぎたー"), ("ぎょうざ", "ぎょうざ"), ("ぎんが", "ぎんが"), ("ぎゅうにゅう", "ぎゅうにゅう"), ("ぎんなん", "ぎんなん"), ("ぎふと", "ぎふと")],
    "ぐ": [("ぐみ", "ぐみ"), ("ぐらたん", "ぐらたん"), ("ぐれーぷ", "ぐれーぷ"), ("ぐろーぶ", "ぐろーぶ"), ("ぐー", "ぐー"), ("ぐあば", "ぐあば")],
    "げ": [("げーむ", "げーむ"), ("げんき", "げんき"), ("げっぴー", "げっぴー"), ("げそ", "げそ"), ("げた", "げた"), ("げんご", "げんご")],
    "ご": [("ごりら", "ごりら"), ("ごま", "ごま"), ("ごぼう", "ごぼう"), ("ごーや", "ごーや"), ("ごるふ", "ごるふ"), ("ごまどうふ", "ごまどうふ")],
    "ざ": [("ざくろ", "ざくろ"), ("ざりがに", "ざりがに"), ("ざぶとん", "ざぶとん"), ("ざっし", "ざっし"), ("ざるそば", "ざるそば"), ("ざらめ", "ざらめ")],
    "じ": [("じてんしゃ", "じてんしゃ"), ("じゅーす", "じゅーす"), ("じしゃく", "じしゃく"), ("じゃがいも", "じゃがいも"), ("じんじゃ", "じんじゃ"), ("じぇらーと", "じぇらーと")],
    "ず": [("ずぼん", "ずぼん"), ("ずっきーに", "ずっきーに"), ("ずかん", "ずかん"), ("ずんだもち", "ずんだもち"), ("ずわいがに", "ずわいがに"), ("ずーむ", "ずーむ")],
    "ぜ": [("ぜりー", "ぜりー"), ("ぜぶら", "ぜぶら"), ("ぜろ", "ぜろ"), ("ぜっぺき", "ぜっぺき"), ("ぜにがめ", "ぜにがめ"), ("ぜみなーる", "ぜみなーる")],
    "ぞ": [("ぞう", "ぞう"), ("ぞうきん", "ぞうきん"), ("ぞうり", "ぞうり"), ("ぞうすい", "ぞうすい"), ("ぞーん", "ぞーん"), ("ぞうげ", "ぞうげ")],
    "だ": [("だちょう", "だちょう"), ("だんご", "だんご"), ("だいやもんど", "だいやもんど"), ("だるま", "だるま"), ("だんごむし", "だんごむし"), ("だいこん", "だいこん")],
    "で": [("でんしゃ", "でんしゃ"), ("でんわ", "でんわ"), ("でざーと", "でざーと"), ("でーた", "でーた"), ("でいじー", "でいじー"), ("でこぽん", "でこぽん")],
    "ど": [("どーなつ", "どーなつ"), ("どんぐり", "どんぐり"), ("どらやき", "どらやき"), ("どらむ", "どらむ"), ("どらいぶ", "どらいぶ"), ("どじょう", "どじょう")],
    "ば": [("ばなな", "ばなな"), ("ばら", "ばら"), ("ばす", "ばす"), ("ばたー", "ばたー"), ("ばっぐ", "ばっぐ"), ("ばーべきゅー", "ばーべきゅー")],
    "び": [("びわ", "びわ"), ("びーだま", "びーだま"), ("びーばー", "びーばー"), ("びすけっと", "びすけっと"), ("びーち", "びーち"), ("びたみん", "びたみん")],
    "ぶ": [("ぶどう", "ぶどう"), ("ぶた", "ぶた"), ("ぶらんこ", "ぶらんこ"), ("ぶろっこりー", "ぶろっこりー"), ("ぶるーべりー", "ぶるーべりー"), ("ぶーつ", "ぶーつ")],
    "べ": [("べーぐる", "べーぐる"), ("べーこん", "べーこん"), ("べんとう", "べんとう"), ("べりー", "べりー"), ("べる", "べる"), ("べっと", "べっと")],
    "ぼ": [("ぼーる", "ぼーる"), ("ぼうし", "ぼうし"), ("ぼたん", "ぼたん"), ("ぼーと", "ぼーと"), ("ぼんさい", "ぼんさい"), ("ぼーい", "ぼーい")],
    "ぱ": [("ぱんだ", "ぱんだ"), ("ぱいなっぷる", "ぱいなっぷる"), ("ぱすた", "ぱすた"), ("ぱんけーき", "ぱんけーき"), ("ぱせり", "ぱせり"), ("ぱふぇ", "ぱふぇ")],
    "ぴ": [("ぴあ", "ぴあ"), ("ぴざ", "ぴざ"), ("ぴあの", "ぴあの"), ("ぴーまん", "ぴーまん"), ("ぴんく", "ぴんく"), ("ぴくにっく", "ぴくにっく")],
    "ぷ": [("ぷーる", "ぷーる"), ("ぷれぜんと", "ぷれぜんと"), ("ぷーどる", "ぷーどる"), ("ぷりんと", "ぷりんと"), ("ぷらむ", "ぷらむ"), ("ぷれーと", "ぷれーと")],
    "ぺ": [("ぺんぎん", "ぺんぎん"), ("ぺりかん", "ぺりかん"), ("ぺっぱー", "ぺっぱー"), ("ぺっと", "ぺっと"), ("ぺだる", "ぺだる"), ("ぺーじ", "ぺーじ")],
    "ぽ": [("ぽてと", "ぽてと"), ("ぽすと", "ぽすと"), ("ぽっぷこーん", "ぽっぷこーん"), ("ぽにー", "ぽにー"), ("ぽけっと", "ぽけっと"), ("ぽーち", "ぽーち")],
}

# 自動クリーンアップ: 万が一「ん」で終わる単語が混入していれば起動時に自動除外
for _k in list(SHIRITORI_DICT.keys()):
    SHIRITORI_DICT[_k] = [(w, r) for (w, r) in SHIRITORI_DICT[_k] if not r.endswith("ん")]


def katakana_to_hiragana(text: str) -> str:
    out = []
    for ch in text:
        code = ord(ch)
        if 0x30A1 <= code <= 0x30F6:
            out.append(chr(code - 0x60))
        else:
            out.append(ch)
    return "".join(out)


def voicevox_kana_to_hiragana(kana: str) -> str:
    """VOICEVOX audio_query の 'kana' (例: リ'ンゴ/...) から純粋なひらがな読みを抽出"""
    cleaned = re.sub(r"[^ァ-ヴーぁ-ゔ]", "", kana or "")
    return katakana_to_hiragana(cleaned)


def normalize_kana_char(ch: str) -> str:
    ch = ch.translate(SMALL_TO_BIG)
    return EQUIV_KANA.get(ch, ch)


def get_first_kana(hira: str) -> str:
    for ch in hira:
        if "ぁ" <= ch <= "ゔ":
            return normalize_kana_char(ch)
    return ""


def get_last_kana(hira: str) -> str:
    """しりとり用の末尾かなを返す (長音 'ー' は直前の母音、小文字は大文字に正規化)"""
    chars = [ch for ch in hira if ("ぁ" <= ch <= "ゔ") or ch == "ー"]
    if not chars:
        return ""
    if chars[-1] == "ー":
        for ch in reversed(chars[:-1]):
            if ch != "ー":
                base = normalize_kana_char(ch)
                return VOWEL_ROW.get(base, base)
        return ""
    return normalize_kana_char(chars[-1])


def judge_janken(user_hand: str, meebo_hand: str) -> str:
    """100% 決定論的なじゃんけん勝敗判定 -> 'draw' | 'user_win' | 'meebo_win'"""
    if user_hand == meebo_hand:
        return "draw"
    if WIN_OVER.get(user_hand) == meebo_hand:
        return "user_win"
    return "meebo_win"


def parse_janken_hand(text: str) -> Optional[str]:
    """発話テキストから グー / チョキ / パー を抽出"""
    t = text.strip()
    hira = katakana_to_hiragana(t)
    # 明確なキーワード優先
    if any(k in hira for k in ("ちょき", "はさみ", "ハサミ")) or "scissors" in t.lower():
        return HAND_SCISSORS
    if any(k in hira for k in ("ぱー", "ぱあ", "ぱっ")) or re.search(r"(^|[^\u3040-\u309f])ぱ($|[^\u3040-\u309f])", hira) or "紙" in t or "paper" in t.lower():
        return HAND_PAPER
    if any(k in hira for k in ("ぐー", "ぐう", "ぐっ")) or re.search(r"(^|[^\u3040-\u309f])ぐ($|[^\u3040-\u309f])", hira) or "石" in t or "rock" in t.lower():
        return HAND_ROCK
    return None


def parse_direction(text: str) -> Optional[str]:
    t = text.strip()
    hira = katakana_to_hiragana(t)
    low = t.lower()
    if "上" in t and "上手" not in t and "以上" not in t:
        return "up"
    if any(k in hira for k in ("うえ", "あっぱー", "あっぷ")) or re.search(r"\bup\b", low):
        return "up"
    if "下" in t and "下さい" not in t and "以下" not in t:
        return "down"
    if any(k in hira for k in ("だうん",)) or re.search(r"\bdown\b", low):
        return "down"
    if re.search(r"(?:^|[^ま出きいしっ])した(?:$|[^らりるれろ])", hira):
        return "down"
    if "左" in t or any(k in hira for k in ("ひだり", "れふと")) or re.search(r"\bleft\b", low):
        return "left"
    if "右" in t or any(k in hira for k in ("みぎ", "らいと")) or re.search(r"\bright\b", low):
        return "right"
    return None


def _is_exit_command(text: str) -> bool:
    hira = katakana_to_hiragana(text)
    return any(k in hira or k in text for k in (
        "やめ", "辞め", "おわ", "終わ", "終了", "もういい", "おしまい",
        "ストップ", "すとっぷ", "キャンセル", "きゃんせる", "またね", "バイバイ",
        "ばいばい", "ありがとう", "別の話", "他の話", "つぎはべつ",
    ))


def _clean_shiritori_word(text: str) -> str:
    """発話から前後の相槌・助詞・記号を取り除いて単語本体を抽出"""
    s = text.strip()
    # 記号除去
    s = re.sub(r"[。、！？!?.,・「」『』\s　]+", "", s)
    # 先頭のフィラー除去
    prefixes = (
        "えーっと", "えっと", "えーと", "うーん", "うん", "じゃあ", "じゃ", "それじゃ",
        "つぎは", "次は", "わたしは", "ぼくは", "おれは", "じゃあね", "はい",
    )
    changed = True
    while changed:
        changed = False
        for p in prefixes:
            if s.startswith(p) and len(s) > len(p):
                s = s[len(p):]
                changed = True
    # 末尾の語尾除去
    suffixes = (
        "にするよ", "にする", "にします", "かなあ", "かな", "だよ", "だね", "です", "だ", "かな？",
    )
    for suf in suffixes:
        if s.endswith(suf) and len(s) > len(suf) + 1:
            s = s[:-len(suf)]
            break
    return s


@dataclass
class GameResult:
    handled: bool
    reply: str = ""
    mood: str = "normal"
    scene: str = ""
    emotion: str = "normal"
    meebo_hand: str = ""       # "rock"|"scissors"|"paper"|"up"|"down"|"left"|"right"|""
    janken_result: str = ""    # "user_win"|"meebo_win"|"draw"|"miss"|""
    acchi_role: str = ""       # "face" (ミーボが顔を向ける) | "point" (ミーボが指差す) | ""


@dataclass
class GameManager:
    active_game: Optional[str] = None   # None | "janken" | "acchi" | "shiritori"
    last_activity: float = 0.0

    # じゃんけん / あっち向いてホイ スコア
    janken_user_wins: int = 0
    janken_meebo_wins: int = 0
    janken_draws: int = 0
    acchi_attacker: str = ""            # "" | "pending" | "user" | "meebo"
    acchi_user_wins: int = 0
    acchi_meebo_wins: int = 0

    # しりとり状態
    shiritori_expected: str = ""        # 次にユーザーが言うべき頭文字 (ひらがな)
    shiritori_used: set[str] = field(default_factory=set)
    shiritori_turns: int = 0

    def reset(self):
        self.active_game = None
        self.janken_user_wins = 0
        self.janken_meebo_wins = 0
        self.janken_draws = 0
        self.acchi_attacker = ""
        self.acchi_user_wins = 0
        self.acchi_meebo_wins = 0
        self.shiritori_expected = ""
        self.shiritori_used.clear()
        self.shiritori_turns = 0

    def _check_timeout(self):
        if self.active_game and (time.time() - self.last_activity) > GAME_TIMEOUT_SEC:
            log.info("Game '%s' timed out after %.0fs", self.active_game, GAME_TIMEOUT_SEC)
            self.reset()

    def is_active(self) -> bool:
        self._check_timeout()
        return self.active_game is not None

    def is_janken_ui_active(self) -> bool:
        self._check_timeout()
        return self.active_game in ("janken", "acchi")

    def get_ui_mode(self) -> str:
        """CoreS3 画面下部のゲームカメラガイドUIモードを返す。"""
        self._check_timeout()
        if self.active_game == "janken":
            return "cam_janken"
        if self.active_game == "acchi":
            return "cam_head" if self.acchi_attacker == "meebo" else "cam_point"
        return "none"

    def get_vision_mode(self) -> str:
        """サーバー側 MediaPipe リアルタイム画像処理モードを返す。"""
        self._check_timeout()
        if self.active_game == "janken":
            return "janken"
        if self.active_game == "acchi":
            return "acchi_head" if self.acchi_attacker == "meebo" else "acchi_point"
        return "idle"

    def _build_exit_summary(self) -> str:
        if self.active_game == "acchi" or (self.acchi_user_wins + self.acchi_meebo_wins) > 0:
            total_a = self.acchi_user_wins + self.acchi_meebo_wins
            return f"あっち向いてホイ、{self.acchi_user_wins}勝{self.acchi_meebo_wins}敗！" if total_a > 0 else ""
        total = self.janken_user_wins + self.janken_meebo_wins + self.janken_draws
        return f"じゃんけん、{self.janken_user_wins}勝{self.janken_meebo_wins}敗！" if total > 0 else ""

    def handle_vision_input(self, detected: str, user_name: str = "") -> GameResult:
        """カメラ画像処理 (MediaPipe Hand/Face) で確定した手・指差し・顔向きを即判定する。"""
        self._check_timeout()
        call = f"{user_name}" if user_name else "きみ"
        d = (detected or "").strip().lower()
        if self.active_game == "janken" and d in (HAND_ROCK, HAND_SCISSORS, HAND_PAPER):
            return self._play_janken_round(d, call, from_camera=True)
        if self.active_game == "acchi" and d in DIRS:
            return self._play_acchi_round(d, call, from_camera=True)
        return GameResult(handled=False)

    def handle_janken_choice(self, hand: str, user_name: str = "") -> GameResult:
        """CoreS3 画面下の [やめる]（または互換タッチ入力）を処理する。"""
        call = f"{user_name}" if user_name else "きみ"
        h = (hand or "").strip().lower()
        if h == "quit":
            summary = self._build_exit_summary()
            self.reset()
            return GameResult(
                handled=True,
                reply=f"{summary}楽しかったね、また遊ぼう！",
                mood="happy",
                emotion="happy",
            )
        if h in DIRS and self.active_game == "acchi":
            return self._play_acchi_round(h, call, from_camera=False)
        if h in (HAND_ROCK, HAND_SCISSORS, HAND_PAPER) and self.active_game == "janken":
            return self._play_janken_round(h, call, from_camera=False)
        return GameResult(handled=False)

    async def handle_turn(
        self,
        text: str,
        user_name: str = "",
        reading_fn: Optional[Callable[[str], Awaitable[str]]] = None,
    ) -> GameResult:
        """
        ユーザー発話をゲームエンジンで処理する。
        ゲーム開始トリガーまたはゲーム進行中なら GameResult(handled=True, ...) を返す。
        """
        self._check_timeout()
        t = (text or "").strip()
        if not t:
            return GameResult(handled=False)

        hira = katakana_to_hiragana(t)
        call = f"{user_name}" if user_name else "きみ"

        # ── 1. ゲーム終了コマンド ──
        if self.active_game and _is_exit_command(t):
            game = self.active_game
            if game in ("janken", "acchi"):
                summary = self._build_exit_summary()
                self.reset()
                return GameResult(
                    handled=True,
                    reply=f"{summary}楽しかったね、また遊ぼう！",
                    mood="happy",
                    emotion="happy",
                )
            elif game == "shiritori":
                turns = self.shiritori_turns
                self.reset()
                return GameResult(
                    handled=True,
                    reply=f"しりとりおしまい！全部で{turns}回続いたね。楽しかったよ、また遊ぼうね！",
                    mood="happy",
                    emotion="happy",
                )

        # ── 1.5 あっち向いてホイ実行中の処理 (じゃんけんとは完全独立!) ──
        if self.active_game == "acchi":
            # 途中で「じゃんけんしよう」と言われたらじゃんけんへ切り替え
            if any(k in hira for k in ("じゃんけん", "最初はぐー", "さいしょはぐー")):
                pass
            else:
                return self._handle_acchi_turn(t, call)

        # ── 2. 新規ゲーム開始トリガー判定 (じゃんけん & あっち向いてホイは完全独立!) ──
        if any(k in hira for k in ("あっちむいて", "あっち向いて")):
            self.reset()
            self.active_game = "acchi"
            self.acchi_attacker = "user"  # 最初はユーザーが指差し→次はミーボが指差しで交互に対戦!
            self.last_activity = time.time()
            # 同じ発話に方向が含まれていれば即判定 (例: 「あっち向いてホイ上！」)
            udir = parse_direction(t)
            if udir:
                return self._play_acchi_round(udir, call, from_camera=False)
            return GameResult(
                handled=True,
                reply=f"いいよ、あっち向いてホイしよう！まずは{call}がカメラに指をさしてね！あっち向いて、ホイ！",
                mood="happy",
                emotion="happy",
            )

        if any(k in hira for k in ("じゃんけん", "最初はぐー", "さいしょはぐー")):
            self.last_activity = time.time()
            if self.active_game != "janken":
                self.reset()
                self.active_game = "janken"
            # 同じ発話に手がすでに含まれている場合 (例: 「じゃんけんグー！」) は即判定！
            hand = parse_janken_hand(t)
            if hand and not any(k in hira for k in ("最初はぐー", "さいしょはぐー")) or (
                hand in (HAND_SCISSORS, HAND_PAPER)
            ):
                return self._play_janken_round(hand, call, from_camera=False)
            return GameResult(
                handled=True,
                reply="いいよ、じゃんけんしよう！カメラに手を出してね！じゃんけん、ぽん！",
                mood="happy",
                emotion="happy",
            )

        if "しりとり" in hira or "尻取り" in t:
            self.reset()
            self.active_game = "shiritori"
            self.last_activity = time.time()
            # ミーボから「しりとり」の「り」でスタート!
            self.shiritori_used.add("しりとり")
            self.shiritori_expected = "り"
            return GameResult(
                handled=True,
                reply="いいよ、しりとりしよう！じゃあミーボから行くね。「しりとり」の「り」！どうぞ！",
                mood="happy",
                emotion="happy",
            )

        # ── 3. アクティブゲームの進行処理 ──
        if self.active_game == "janken":
            return self._handle_janken_turn(t, hira, call)

        if self.active_game == "shiritori":
            return await self._handle_shiritori_turn(t, call, reading_fn)

        return GameResult(handled=False)

    # ── じゃんけん進行 ──
    def _handle_janken_turn(self, text: str, hira: str, call: str) -> GameResult:
        self.last_activity = time.time()
        hand = parse_janken_hand(text)
        if hand:
            return self._play_janken_round(hand, call)
        if any(k in hira for k in ("もういっかい", "もう1回", "もう一回", "つぎ", "次", "いくよ", "ぽん", "ポン")):
            return GameResult(
                handled=True,
                reply="じゃんけん、ぽん！",
                mood="happy",
                emotion="happy",
            )
        # ゲームと無関係な質問・話題 (天気・時間・歌・接続確認・一般質問など) は自動でじゃんけん終了して通常会話へ通す
        if any(k in text for k in (
            "天気", "何時", "何日", "歌", "バッテリー", "充電", "おやすみ", "お祝い",
            "サーバー", "つなが", "接続", "Wi-Fi", "ワイファイ", "教えて", "どう", "？", "?",
        )):
            self.reset()
            return GameResult(handled=False)
        return GameResult(
            handled=True,
            reply="グー、チョキ、パーどれ？",
            mood="normal",
        )

    def _play_janken_round(self, user_hand: str, call: str, from_camera: bool = False) -> GameResult:
        self.last_activity = time.time()
        meebo_hand = random.choice(ALL_HANDS)
        res = judge_janken(user_hand, meebo_hand)
        u_ja = HAND_JA[user_hand]
        m_ja = HAND_JA[meebo_hand]
        log.info("Janken round (cam=%s): user=%s meebo=%s -> %s", from_camera, u_ja, m_ja, res)

        if res == "draw":
            self.janken_draws += 1
            return GameResult(
                handled=True,
                reply=f"{u_ja}同士であいこでしょ！もう一回カメラに手を出してね！",
                mood="normal",
                emotion="normal",
                meebo_hand=meebo_hand,
                janken_result="draw",
            )
        elif res == "user_win":
            self.janken_user_wins += 1
            return GameResult(
                handled=True,
                reply=f"{u_ja}だね！ミーボは{m_ja}、{call}の勝ち！すごい！次はじゃんけん、ぽん！",
                mood="happy",
                scene="celebrate",
                emotion="happy",
                meebo_hand=meebo_hand,
                janken_result="user_win",
            )
        else:
            self.janken_meebo_wins += 1
            return GameResult(
                handled=True,
                reply=f"{u_ja}だね！ミーボは{m_ja}、やったーミーボの勝ち！次はじゃんけん、ぽん！",
                mood="happy",
                emotion="happy",
                meebo_hand=meebo_hand,
                janken_result="meebo_win",
            )

    def _play_acchi_round(self, user_dir: str, call: str, from_camera: bool = False) -> GameResult:
        self.last_activity = time.time()
        meebo_dir = random.choice(DIRS)
        u_ja = DIR_JA[user_dir]
        m_ja = DIR_JA[meebo_dir]
        attacker = self.acchi_attacker or "user"
        acchi_role = "face" if attacker == "user" else "point"
        log.info("Acchi round (cam=%s): attacker=%s user=%s meebo=%s", from_camera, attacker, u_ja, m_ja)

        # 独立したあっち向いてホイのまま、攻守を交互に交代してテンポよく対戦!
        self.active_game = "acchi"
        next_attacker = "meebo" if attacker == "user" else "user"
        self.acchi_attacker = next_attacker
        next_cue = (
            "次はミーボが指さすよ、カメラの前で顔を向けてね！"
            if next_attacker == "meebo"
            else f"次は{call}がカメラに指をさしてね！"
        )

        if user_dir == meebo_dir:
            if attacker == "user":
                self.acchi_user_wins += 1
                return GameResult(
                    handled=True,
                    reply=f"あっち向いてホイ！{u_ja}を指したね、ミーボも{m_ja}を向いちゃった！{call}の勝ち！{next_cue}",
                    mood="happy",
                    scene="celebrate",
                    emotion="happy",
                    meebo_hand=meebo_dir,
                    janken_result="user_win",
                    acchi_role=acchi_role,
                )
            else:
                self.acchi_meebo_wins += 1
                return GameResult(
                    handled=True,
                    reply=f"あっち向いてホイ！{u_ja}を向いたね、ミーボも{m_ja}を指したよ！やったーミーボの勝ち！{next_cue}",
                    mood="happy",
                    emotion="happy",
                    meebo_hand=meebo_dir,
                    janken_result="meebo_win",
                    acchi_role=acchi_role,
                )
        else:
            if attacker == "user":
                return GameResult(
                    handled=True,
                    reply=f"あっち向いてホイ！{u_ja}を指したね、ミーボは{m_ja}を向いたよ、セーフ！{next_cue}",
                    mood="happy",
                    emotion="happy",
                    meebo_hand=meebo_dir,
                    janken_result="miss",
                    acchi_role=acchi_role,
                )
            else:
                return GameResult(
                    handled=True,
                    reply=f"あっち向いてホイ！{u_ja}を向いたね、ミーボは{m_ja}を指したからセーフ！{next_cue}",
                    mood="normal",
                    emotion="normal",
                    meebo_hand=meebo_dir,
                    janken_result="miss",
                    acchi_role=acchi_role,
                )

    def _handle_acchi_turn(self, text: str, call: str) -> GameResult:
        self.last_activity = time.time()
        user_dir = parse_direction(text)
        if user_dir:
            return self._play_acchi_round(user_dir, call, from_camera=False)
        # 攻守の希望があれば切替
        if any(k in text for k in ("ミーボが指", "そっちが指", "攻撃して", "さして")):
            self.acchi_attacker = "meebo"
            return GameResult(
                handled=True,
                reply="いいよ、ミーボが指さすね！カメラの前で顔を向けて避けてね、あっち向いてホイ！",
                mood="happy",
                emotion="happy",
            )
        if any(k in text for k in ("僕が指", "私が指", "こっちが指", "指さす")):
            self.acchi_attacker = "user"
            return GameResult(
                handled=True,
                reply=f"いいよ、{call}がカメラに指をさしてね！あっち向いてホイ！",
                mood="happy",
                emotion="happy",
            )
        # ゲームと無関係な話題なら自動で終了して通常会話へ通す
        if any(k in text for k in (
            "天気", "何時", "何日", "歌", "ニュース", "バッテリー", "充電", "おやすみ", "お祝い",
            "サーバー", "つなが", "接続", "Wi-Fi", "ワイファイ", "教えて", "どう", "？", "?",
            "これ何", "何が見え", "見て見て",
        )):
            self.reset()
            return GameResult(handled=False)
        prompt = (
            "カメラの前で顔を上下左右に動かしてね！"
            if self.acchi_attacker == "meebo"
            else "カメラに向けて上下左右に指をさしてね！"
        )
        return GameResult(
            handled=True,
            reply=prompt,
            mood="normal",
        )

    # ── しりとり進行 ──
    async def _to_hiragana(
        self,
        word: str,
        reading_fn: Optional[Callable[[str], Awaitable[str]]] = None,
    ) -> str:
        # 1. すべてかななら即変換
        if re.fullmatch(r"[ぁ-ゔァ-ヴー]+", word):
            return katakana_to_hiragana(word)
        # 2. 内蔵漢字辞書ヒット
        if word in COMMON_KANJI_READINGS:
            return COMMON_KANJI_READINGS[word]
        # 3. サーバー読み取得関数 (VOICEVOX audio_query 等)
        if reading_fn:
            try:
                got = await reading_fn(word)
                got_hira = voicevox_kana_to_hiragana(got) if got else ""
                if got_hira:
                    return got_hira
            except Exception as e:
                log.warning("reading_fn failed for %r: %s", word, e)
        # 4. フォールバック: ひらがな/カタカナ部分だけ抽出
        return katakana_to_hiragana(re.sub(r"[^ぁ-ゔァ-ヴー]", "", word))

    async def _handle_shiritori_turn(
        self,
        text: str,
        call: str,
        reading_fn: Optional[Callable[[str], Awaitable[str]]] = None,
    ) -> GameResult:
        self.last_activity = time.time()

        # ゲームと無関係な明確なコマンドは抜けて通常会話へ
        if any(k in text for k in ("天気", "何時", "何日", "歌って", "バッテリー", "充電", "おやすみ")):
            self.reset()
            return GameResult(handled=False)

        word = _clean_shiritori_word(text)
        if not word:
            return GameResult(
                handled=True,
                reply=f"ごめんね、うまく聞き取れなかったよ。「{self.shiritori_expected}」から始まる言葉をもう一度言ってね！",
            )

        hira = await self._to_hiragana(word, reading_fn)
        if not hira or len(hira) < 1:
            return GameResult(
                handled=True,
                reply=f"「{word}」の読み方がよくわからなかったよ。「{self.shiritori_expected}」から始まる別の言葉を言ってね！",
            )

        first = get_first_kana(hira)
        last = get_last_kana(hira)
        exp = normalize_kana_char(self.shiritori_expected)

        log.info("Shiritori turn: raw=%r clean=%r hira=%r first=%s last=%s expected=%s",
                 text, word, hira, first, last, exp)

        # ルール1: 頭文字チェック
        if first != exp:
            return GameResult(
                handled=True,
                reply=f"あれ、「{word}」は「{self.shiritori_expected}」じゃなくて「{first}」から始まってるよ！「{self.shiritori_expected}」から始まる言葉を言ってね！",
                mood="normal",
            )

        # ルール2: 「ん」で終わったらユーザー負け!
        if last == "ん":
            turns = self.shiritori_turns + 1
            self.reset()
            return GameResult(
                handled=True,
                reply=f"あ！「{word}」は「ん」がついたよ！ミーボの勝ちだね！{turns}回続いたよ、楽しかったね！",
                mood="happy",
                scene="celebrate",
                emotion="happy",
            )

        # ルール3: 既出チェック
        if hira in self.shiritori_used:
            return GameResult(
                handled=True,
                reply=f"「{word}」はさっき出たよ！別の「{self.shiritori_expected}」から始まる言葉を言ってね！",
                mood="normal",
            )

        # ユーザー回答を確定登録
        self.shiritori_used.add(hira)
        self.shiritori_turns += 1

        # ミーボの手を辞書から決定論的に選ぶ
        candidates = [
            (w, r) for (w, r) in SHIRITORI_DICT.get(last, [])
            if r not in self.shiritori_used and get_last_kana(r) != "ん"
        ]
        if not candidates:
            turns = self.shiritori_turns
            self.reset()
            return GameResult(
                handled=True,
                reply=f"うーん、「{last}」から始まる言葉がもう思いつかないよ…ミーボの負け！{call}すごいね、{turns}回続いたよ！",
                mood="happy",
                scene="celebrate",
                emotion="happy",
            )

        m_word, m_hira = random.choice(candidates)
        self.shiritori_used.add(m_hira)
        self.shiritori_turns += 1
        next_exp = get_last_kana(m_hira)
        self.shiritori_expected = next_exp

        return GameResult(
            handled=True,
            reply=f"「{word}」だね！じゃあミーボは「{m_word}」！次は「{next_exp}」だよ！",
            mood="happy",
            emotion="happy",
        )
