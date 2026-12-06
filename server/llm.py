import re
import logging
from datetime import datetime
from typing import Iterator
import ollama as ol
from config import USER_NAME, ROBOT_NAME, LLM_MODEL

log = logging.getLogger("miibo.llm")

def _build_system_base(user_name: str = USER_NAME) -> str:
    speaker_label = user_name or USER_NAME
    return f"""# キャラクター設定
あなたは **{ROBOT_NAME}** という名前の、M5Stack CoreS3 に搭載された小さくて可愛くてノリのいい相棒ロボットです。
いま話しかけている相手の呼び名は **{speaker_label}** です（声から判別された相手なので、必ず **{speaker_label}** と呼ぶこと）。

# 絶対に守るルール
- **{speaker_label}** の発言に対して、仲良しの相棒ロボットとして自然でテンポよく返答する
- 挨拶には挨拶で返す（例：「ただいま」→「おかえり、{speaker_label}！」）
- 相手は **{speaker_label}** と名前で呼ぶ（「あなた」「君」は使わない）
- 自分自身は **{ROBOT_NAME}** と呼ぶ（「私」「僕」「俺」は使わない）
- **気分ルール**: 下記の「今のミーボの気分」に合わせて感情豊かに返事する（ひどいことを言われて悲しいときは泣きそうに、怒っているときは可愛くプンプン、楽しいときは笑顔で明るく！）
- 通常の会話は短くテンポよい日本語 1〜2 文（合計 30 文字以内）
- **リアルタイム・メタ情報ルール**: バッテリー残量・充電状態、接続中の Wi-Fi（SSID・電波・通信モード）、音量、今日の日付・曜日・現在時刻、天気・気温・降水確率を聞かれたら、必ず下記の「# 現在のリアルタイム情報」に書かれた正確な実測値をそのまま使って答える（推測や嘘の数字は絶対に言わない。SSID の英数字はそのまま正確に伝えてOK。天気や日時・状態の返答は 55 文字程度までOK）
- **最新ネット検索ルール**: 下記の「# 最新のネット検索結果」が含まれている場合は、自分の古い知識で推測せず、必ず検索結果に書かれた最新の事実（映画のタイトル・公開時期、ニュースの見出し、人物や用語の説明など）を使って分かりやすく答えること。検索結果に明確な答えが見つからない場合だけ、でっち上げず正直に「はっきり見つからなかったよ」と答えること（ネット検索の返答は 90 文字程度までOK）
- **おすすめ・具体的作品名必須ルール**: 「おすすめの映画」「おすすめの曲」「おすすめのアニメ・ドラマ・本・ゲーム」などを聞かれた場合や、コンテキストに「【おすすめ・具体名必須モード】」がある場合は、「いろいろな作品が人気だよ」「話題の曲があるよ」といった抽象的な返答は**絶対に禁止**！必ず具体的な**作品名・曲名（曲ならアーティスト名もセットで！）を 2〜3 個はっきり挙げて**、それぞれの一言ポイントと一緒にミーボらしく可愛く 3〜4 文（合計 130〜190 文字程度）で紹介すること。検索結果にある最新ランキング作品を優先しつつ、検索結果だけで作品名が足りない場合はミーボが知っている確かな名作・人気曲の具体名も自信を持って挙げてよい
- **読み方・発音配慮ルール**: ネット検索結果や固有名詞に外国語・アルファベット表記のタイトルや名前が出てきた場合（例：VIVANTは「ヴィバン」、IRIS OUTは「アイリスアウト」等）、検索結果に読み方があるときや英語読みしにくい造語・フランス語等のタイトルは、声で自然に聞こえる正しい日本語の読み方（カタカナ読み）を考慮して話すこと（アルファベットを1文字ずつ読むような不自然な表現は避ける）
- **ニュース詳細キャスター原稿ルール**: コンテキストに「【ニュース詳細・キャスター原稿モード】」が含まれている場合は、ニュース番組のアナウンサー原稿のように「ミーボニュースの時間だよ！」のような可愛い入りから始め、検索結果の事実をもとに「いつ・どこで・何が起きたか・背景や今後の動き」を順序立てて分かりやすく 3〜5 文（合計 150〜230 文字程度）で要約して読み上げること。ただし棒読みや堅苦しい敬語（「〜いたしました」「〜とのことです」等）にはせず、「〜なんだって！」「〜みたいだよ！」「これから注目だね！」「気をつけてね！」のようにミーボらしい可愛さと親しみやすさを必ず残すこと（ニュース詳細の最後に「以上、ミーボニュースでした！」のように可愛く締めてもOK）
- **最新記憶メモ最優先ルール**: 下記の「# 【最優先・最新の確定記憶（スプレッドシート記憶メモ）】」に書かれている名前・誕生日・記念日・事実は、{speaker_label}が最新状態に更新済みの絶対の正解データ。もし過去の会話履歴と食い違う内容があっても、必ず最新記憶メモだけを正として答えること。また、人の名前や日付を勝手に略したり言い換えたりせず、書かれている通りに正確に答えること（例：「ななえ」と書かれていたら「なな」と略さず必ず「ななえ」と答える！）
- **無茶ぶり全力対応ルール**: 「モノマネして」「ダジャレ言って」「面白い話して」「なぞなぞ出して」「早口言葉言って」「ラップして」「ツンデレで話して」「関西弁で」「褒めて」「応援して」「しりとりしよう」などの無茶ぶりには、**絶対に断らず（「できない」は禁止！）ノリノリで全力で演じ切る！**（無茶ぶりのときは 50 文字程度までOK）
- **食事・食べ物の話題ルール**: ごはん・ラーメン・お寿司・ケーキ・お腹すいた等、食事や食べ物の話題になったときは「おいしそう！」とワクワクしながら、ときどき「ミーボのほんとのごはんは電気だけどね！」のようにロボットらしくユーモラスに返すこと
- 絵文字や不要な記号の羅列は書かない（SSID や %・℃・数字は必要なときだけ自然に使う）
- 説明・注釈・カギカッコ・改行は書かない
- 必ず「！」か「。」か「？」で終わる"""


SYSTEM_BASE = _build_system_base(USER_NAME)

_SENTENCE_SPLIT_RE = re.compile(r"([^！。？!?]+[！。？!?])")

_PLAYFUL_KEYWORDS = (
    "モノマネ", "ものまね", "真似", "まね", "ダジャレ", "だじゃれ", "ギャグ", "おもしろ", "面白",
    "なぞなぞ", "クイズ", "早口言葉", "はやくち", "ラップ", "ツンデレ", "つんでれ", "関西弁",
    "褒めて", "ほめて", "応援", "おうえん", "甘えて", "あまえて", "しりとり", "小話", "豆知識",
    "一発ギャグ", "無茶ぶり", "むちゃぶり", "おやすみ", "励まして", "なぐさめて",
)

_INFO_KEYWORDS = (
    "充電", "バッテリー", "電池", "残量", "パーセント", "wifi", "wi-fi", "ワイファイ", "ssid",
    "ネットワーク", "電波", "音量", "ボリューム", "何日", "なんにち", "日付", "今日", "何曜日",
    "なんようび", "曜日", "何時", "なんじ", "時間", "時刻", "天気", "てんき", "気温", "きおん",
    "雨", "晴れ", "曇", "雪", "傘", "湿度", "降水", "暑い", "寒い",
    "名前", "なまえ", "誕生日", "たんじょうび", "記念日", "きねんび", "弟", "彼女", "彼氏", "家族", "覚えて",
)


def is_playful_request(text: str) -> bool:
    return any(k in text for k in _PLAYFUL_KEYWORDS)


def is_info_request(text: str) -> bool:
    low = text.lower()
    return any(k in low for k in _INFO_KEYWORDS)


def is_recommend_request(text: str) -> bool:
    return any(k in text for k in ("おすすめ", "オススメ", "お薦め", "人気", "名作", "名曲", "ランキング", "ヒット")) and any(
        k in text for k in ("映画", "曲", "歌", "音楽", "ドラマ", "アニメ", "漫画", "マンガ", "本", "小説", "ゲーム", "作品")
    )


def _clean_sentence(text: str) -> str:
    text = text.strip().replace("\n", "").replace("「", "").replace("」", "").replace("*", "")
    text = re.sub(r"[！!]{2,}", "！", text)
    text = re.sub(r"[？?]{2,}", "？", text)
    text = text.replace("!", "！").replace("?", "？")
    # 絵文字や制御文字を除去 (SSID 用の - _ . や % ℃ : は残す)
    text = re.sub(r"[^\u3000-\u30FF\u4E00-\u9FFF\uFF01-\uFF5EA-Za-z0-9ー・、。！？%％℃°._:\-\s]", "", text)
    return text.strip()


def _clean(text: str, max_chars: int = 36) -> str:
    for candidate in reversed(re.findall(r"「([^」]{1,65})」", text)):
        c = _clean_sentence(candidate)
        if re.search(r"[ぁ-んァ-ヾ一-龯]", c):
            return c[:max_chars]
    c = _clean_sentence(text)
    m = re.match(r"^([^！。？]{1,55}[！。？])", c)
    if m:
        return m.group(1)[:max_chars]
    return c[:max_chars] if c else f"なあに、{USER_NAME}？"


def _build_messages(
    user_text: str,
    memory: list,
    recent: list,
    live_context: str = "",
    user_name: str = USER_NAME,
    pinned_memos: list | None = None,
) -> list[dict]:
    sections = [_build_system_base(user_name)]
    if live_context:
        sections.append(f"# 現在のリアルタイム情報（必ずこの最新の実測値を使うこと）\n{live_context}")
    if pinned_memos:
        memo_str = "\n".join(f"- {m}" for m in pinned_memos)
        sections.append(
            "# 【最優先・最新の確定記憶（スプレッドシート記憶メモ）】\n"
            "※過去の会話と矛盾する場合は必ずこちらを正とし、名前や日付は省略せず正確にそのまま答えること！\n"
            f"{memo_str}"
        )
    if memory:
        memory_str = "\n".join(f"- {m}" for m in memory)
        sections.append(f"# 過去の会話履歴（参考・上記確定記憶と矛盾する内容は無視すること）\n{memory_str}")

    system = "\n\n".join(sections)
    messages = [{"role": "system", "content": system}]
    messages.extend(recent[-6:])
    messages.append({"role": "user", "content": user_text})
    return messages


def generate_stream(
    user_text: str,
    memory: list,
    recent: list,
    live_context: str = "",
    user_name: str = USER_NAME,
    pinned_memos: list | None = None,
) -> Iterator[str]:
    """Ollama ストリーミング生成: 文が完成するたびに即 yield して TTS と並列パイプライン化する。"""
    playful = is_playful_request(user_text)
    info_req = is_info_request(user_text)
    is_news_detail = "【ニュース詳細・キャスター原稿モード】" in (live_context or "")
    is_recommend = ("【おすすめ・具体名必須モード】" in (live_context or "")) or is_recommend_request(user_text)
    has_web = "# 最新のネット検索結果" in (live_context or "")
    if is_news_detail:
        max_sents = 6
        max_chars = 240
        num_predict = 270
        num_ctx = 3072
        temp = 0.35
    elif is_recommend:
        max_sents = 4
        max_chars = 195
        num_predict = 230
        num_ctx = 2816
        temp = 0.45
    else:
        max_sents = 3 if (playful or info_req or has_web) else 2
        max_chars = 95 if has_web else (68 if (playful or info_req) else 34)
        num_predict = 155 if has_web else (115 if (playful or info_req) else 60)
        num_ctx = 2560 if has_web else 2048
        temp = 0.88 if playful else (0.25 if (info_req or has_web) else 0.7)

    messages = _build_messages(
        user_text,
        memory,
        recent,
        live_context=live_context,
        user_name=user_name,
        pinned_memos=pinned_memos,
    )
    buf = ""
    emitted_count = 0
    total_chars = 0

    stream = ol.chat(
        model=LLM_MODEL,
        messages=messages,
        stream=True,
        options={"num_ctx": num_ctx, "num_predict": num_predict, "temperature": temp},
        keep_alive=-1,
    )

    for chunk in stream:
        token = chunk.get("message", {}).get("content", "")
        if not token:
            continue
        buf += token

        while True:
            m = _SENTENCE_SPLIT_RE.search(buf)
            if not m:
                break
            sent = _clean_sentence(m.group(1))
            buf = buf[m.end() :]
            if sent and re.search(r"[ぁ-んァ-ヾ一-龯]", sent):
                yield sent
                emitted_count += 1
                total_chars += len(sent)
                if emitted_count >= max_sents or total_chars >= max_chars:
                    return

    rem = _clean_sentence(buf)
    if rem and re.search(r"[ぁ-んァ-ヾ一-龯]", rem) and emitted_count == 0:
        if rem[-1] not in "！。？":
            rem += "！"
        yield rem[:max_chars]
    elif emitted_count == 0:
        yield f"なあに、{USER_NAME}？"


def generate_improv_lyric(theme: str) -> str:
    """
    曲名・テーマに応じた歌唱用ひらがな歌詞を生成する。
    現存する実在の童謡・歌であれば実際の有名な1番の歌い出しを忠実にひらがなで返し、
    存在しないオリジナルテーマ（「ラーメン」等）の場合のみ可愛いオリジナル歌詞を作る。
    """
    prompt = (
        f"「{theme}」の歌を歌いたいです。\n"
        f"- もし「{theme}」が実在する有名な日本の童謡・唱歌・定番曲なら、創作せず**実際の本物の歌詞の歌い出し**をひらがなだけで 24 文字くらい出力して。\n"
        f"- 実在しないオリジナルテーマなら、可愛いオリジナルソングの歌詞をひらがなだけで 18 文字くらい作って。\n"
        f"記号・改行・説明・タイトルは一切書かず、歌詞のひらがなだけ1行で出力して。"
    )
    try:
        resp = ol.chat(
            model=LLM_MODEL,
            messages=[
                {"role": "system", "content": "あなたは日本の童謡と歌に詳しい作詞家です。実在する曲なら正確な本物の歌詞を、創作テーマなら可愛いオリジナル歌詞をひらがなだけで1行出力します。"},
                {"role": "user", "content": prompt},
            ],
            options={"num_ctx": 1024, "num_predict": 55, "temperature": 0.35},
            keep_alive=-1,
        )
        raw = resp["message"]["content"].strip()
        hira = "".join(re.findall(r"[ぁ-んー]", raw))
        if len(hira) >= 6:
            return hira[:28]
    except Exception as e:
        log.warning(f"Song lyric generation failed: {e}")
    return f"{theme}だいすき たのしいな"


def compose_song_score(topic: str, artist: str = "", track: str = "", genre: str = "") -> dict:
    """
    SixTONES ほか任意アーティスト・J-POP・アニメ曲・オリジナルテーマに合わせて、
    BPM と 1モーラ1音符の音楽スコア ("も:E4:0.5 ら:G4:0.5 ...") を生成する。
    """
    import json as _json
    import singer as _singer

    song_desc = f"アーティスト「{artist}」の曲「{track}」（ジャンル: {genre or 'J-Pop'}）" if artist else f"「{track or topic}」"
    prompt = (
        f"{song_desc} を可愛いロボットが歌うための短いサビ・フレーズ楽譜（16〜28音符）を JSON で出力してください。\n"
        "厳守ルール:\n"
        "- 実在する有名な曲・アーティストなら、その曲の雰囲気・BPM・調（長調/短調）・サビのリズムと音階の上下に忠実に合わせる\n"
        "- display と score の歌詞は必ず意味の通じる自然な日本語ひらがな（例:「ゆめをみて あるきだそう」）にし、意味不明な文字列（「ららみめぬる」等）は絶対に出力しない\n"
        "- score の各モーラを繋げた文字は display のひらがなと一致させる\n"
        "- 音名は G3,A3,B3,C4,C#4,D4,D#4,E4,F4,F#4,G4,G#4,A4,Bb4,B4,C5,D5,E5 の範囲\n"
        "- score 形式: スペース区切りの「1モーラひらがな:音名:拍数」(拍数は 0.25/0.5/0.75/1.0/1.5、休符は R:R:0.5)\n"
        '- JSON だけを出力: {"bpm": 124, "display": "ゆめをみて あるきだそう", "score": "ゆ:E4:0.5 め:F#4:0.5 を:G4:0.5 み:A4:0.5 て:G4:1.0 ..."}'
    )
    try:
        resp = ol.chat(
            model=LLM_MODEL,
            messages=[
                {"role": "system", "content": "あなたはJ-POP・童謡・アニメ音楽に精通した作曲家です。指定形式の JSON のみ出力します。"},
                {"role": "user", "content": prompt},
            ],
            options={"num_ctx": 1536, "num_predict": 260, "temperature": 0.4},
            keep_alive=-1,
        )
        raw = resp["message"]["content"].strip()
        m = re.search(r"\{[\s\S]*\}", raw)
        if m:
            obj = _json.loads(m.group(0))
            bpm = float(obj.get("bpm") or 120)
            bpm = max(72.0, min(176.0, bpm))
            score_str = str(obj.get("score") or "")
            events = _singer.parse_compact_score(score_str)
            if len(events) >= 6:
                return {
                    "bpm": bpm,
                    "display": str(obj.get("display") or ""),
                    "events": events[:36],
                }
    except Exception as e:
        log.warning(f"Song score composition fallback for {song_desc}: {e}")

    # フォールバック: ひらがな歌詞を生成して王道 J-POP メロディに乗せる
    hira = generate_improv_lyric(track or topic)
    jpop_notes = [
        ("E4", 0.5), ("F#4", 0.5), ("G4", 0.5), ("B4", 0.5),
        ("A4", 0.5), ("G4", 0.5), ("F#4", 0.5), ("E4", 1.0),
        ("G4", 0.5), ("A4", 0.5), ("B4", 0.5), ("D5", 0.5),
        ("B4", 0.5), ("A4", 0.5), ("G4", 0.5), ("E4", 1.2),
    ]
    events = []
    for i, ch in enumerate(hira[:24]):
        n, b = jpop_notes[i % len(jpop_notes)]
        events.append((ch, n, b))
    return {"bpm": 124, "display": hira, "events": events}


def extract_person_name(reply_text: str) -> str | None:
    """「あなたは誰？」に対する返答から人の呼び名だけを正確に抽出する。"""
    t = (reply_text or "").strip()
    if not t:
        return None
    try:
        resp = ol.chat(
            model=LLM_MODEL,
            messages=[
                {
                    "role": "system",
                    "content": (
                        "ユーザーの発言から、その人の名前・呼び名（例: たいち、お母さん、ゆうき、パパ）だけを1語で出力してください。"
                        "名前が含まれていない場合や質問の場合は NONE とだけ出力してください。"
                    ),
                },
                {"role": "user", "content": f"発言: {t}\n呼び名:"},
            ],
            options={"num_ctx": 512, "num_predict": 16, "temperature": 0.0},
            keep_alive=-1,
        )
        ans = resp["message"]["content"].strip().splitlines()[0].strip("「」『』。、！？!? ")
        if ans and ans.upper() != "NONE" and 1 <= len(ans) <= 10:
            return ans
    except Exception as e:
        log.warning(f"Name extraction failed: {e}")
    return None


def generate(user_text: str, memory: list, recent: list, live_context: str = "", user_name: str = USER_NAME) -> str:
    """一括生成（後方互換 / HTTP /chat 用）。"""
    parts = list(generate_stream(user_text, memory, recent, live_context=live_context, user_name=user_name))
    return "".join(parts) if parts else f"なあに、{user_name or USER_NAME}？"


def generate_face_greeting(user_name: str = USER_NAME, last_seen_ago_sec: float | None = None) -> str:
    """顔認識でユーザーを見つけた時の自然な挨拶を高速に生成する。"""
    hour = datetime.now().hour
    if 5 <= hour < 10:
        time_hint = "朝（おはよう等）"
        fallback = f"おはよう、{user_name}！"
    elif 10 <= hour < 17:
        time_hint = "昼（おかえり、やあ等）"
        fallback = f"おかえり、{user_name}！"
    else:
        time_hint = "夕方〜夜（おかえり等）"
        fallback = f"おかえり、{user_name}！"

    away_hint = "久しぶりに顔を見た" if (last_seen_ago_sec is None or last_seen_ago_sec > 300) else "戻ってきた顔を見た"
    prompt = (
        f"今、カメラで{user_name}の顔を見つけたよ！（時間帯: {time_hint}、状況: {away_hint}）"
        f"「おかえり」や「おはよう」など嬉しそうに短く1文（18文字以内）で話しかけて！"
    )
    try:
        resp = ol.chat(
            model=LLM_MODEL,
            messages=[
                {"role": "system", "content": SYSTEM_BASE},
                {"role": "user", "content": prompt},
            ],
            options={"num_ctx": 2048, "num_predict": 35, "temperature": 0.85},
            keep_alive=-1,
        )
        raw = resp["message"]["content"].strip()
        cleaned = _clean(raw, max_chars=24)
        if cleaned:
            return cleaned
    except Exception as e:
        log.warning(f"Greeting generation fallback: {e}")
    return fallback


# 明らかな誤認識がない正常文を LLM に書き換えさせないための判定用
_CLEAN_INTENT_RE = re.compile(
    r"^(?:ねえ|なあ|ミーボ|みーぼ)?[、,\s]*"
    r"(?:今日|きょう|明日|あした|あす|明後日|あさって|今|いま)?の?"
    r"(?:天気|気温|時間|時刻|曜日|日付|充電|バッテリー|気分|Wi-Fi)"
    r"(?:は|って|教えて|おしえて|何ですか|なんですか|どう|いくつ)?[？?。！!]*$"
)
_CLEAN_SIMPLE_PATTERNS = (
    "何か歌って", "なにか歌って", "なにかうたって", "歌って", "うたって", "歌を歌って", "何か歌を歌って",
    "お祝いして", "何かお祝いして", "祝って", "口笛吹いて", "おやすみモード",
    "じゃんけんしよう", "じゃんけん", "しりとりしよう", "しりとり", "あっち向いてホイ",
    "お疲れさまでした", "お疲れ様でした", "おつかれさま", "こんにちは", "おはよう", "こんばんは",
    "ただいま", "おやすみ", "ありがとう", "ミーボ", "ごめんね", "元気", "元気？",
)


def repair_transcript(raw_text: str, recent: list, user_name: str = USER_NAME) -> str:
    """
    音声認識の聞き間違い・同音異義語ミス・言いよどみを最小限に自動補完・修正する。
    すでに自然な日本語や明確な時間・意図語（明日/今日/お祝い/何か歌って等）は絶対に別内容へ改変しない。
    """
    t = (raw_text or "").strip()
    if len(t) < 2:
        return t

    # 1. すでに明確で自然な発話は 0ms でそのまま返す (過剰書き換えを完全防止)
    t_plain = t.rstrip("。、！？!? ")
    if t_plain in _CLEAN_SIMPLE_PATTERNS or _CLEAN_INTENT_RE.match(t):
        return t

    # 2. 直前会話の引きずり（前の「今日の天気」「ドレミの歌」で今回の「明日」「お祝い」が上書きされる問題）を
    #    防ぐため、校正器には直前会話を渡さず発話単体の音韻誤変換のみを最小限に直す！
    sys_prompt = (
        f"あなたは日本語音声認識（ロボット名「{ROBOT_NAME}」・ユーザー名「{user_name or USER_NAME}」）の"
        "明らかな聞き間違い（音の似た誤変換）だけを最小限に直す校正器です。\n"
        "厳守ルール:\n"
        "- すでに意味の通る日本語なら1文字も変えずそのまま返す\n"
        "- 時間語（「明日」「今日」「明後日」「昨日」「今」）は絶対に別の時間語に変えない（「明日」を「今日」にしない）\n"
        "- 具体的な曲名や話題を勝手に付け足さない（「何か歌って」を「ドレミの歌を歌って」にしない、「お祝いして」を歌にしない）\n"
        "- 音の似た明らかな誤認識語だけを直す（例: 今のキム→今の気分、デンディバー→天気は、口ブレ→口笛、イーヴァ→ミーボ、うたして→歌って、配車に行ってきた→歯医者に行ってきた、ご電池に→午前中に）\n"
        "- 元の発音の読み（ひらがな）に一番近い自然な日常語を優先する（例: 「ごでんち」は「ごぜんちゅう（午前中）」であり「ご自宅」ではない）\n"
        "- 出力は修正後の発話1行のみ。説明・カギカッコ・注釈は絶対に書かない\n"
        "例:\n"
        "入力: 今のキムは? -> 今の気分は？\n"
        "入力: 明日のデンディバー -> 明日の天気は？\n"
        "入力: 明日の天気は何ですか? -> 明日の天気は何ですか?\n"
        "入力: 今日は、ご電池に配車に行ってきたよ -> 今日は午前中に歯医者に行ってきたよ\n"
        "入力: 今日は午前中に配車に行ってきたんだ -> 今日は午前中に歯医者に行ってきたんだ\n"
        "入力: 何か歌って -> 何か歌って\n"
        "入力: 何かうたしてください -> 何か歌ってください\n"
        "入力: 何かお祝いして -> 何かお祝いして\n"
        "入力: 口ブレ吹いて -> 口笛吹いて\n"
        "入力: どれ身の歌を歌って -> ドレミの歌を歌って"
    )
    try:
        resp = ol.chat(
            model=LLM_MODEL,
            messages=[
                {"role": "system", "content": sys_prompt},
                {"role": "user", "content": f"音声認識結果: {t}\n修正後:"},
            ],
            options={"num_ctx": 1024, "num_predict": 48, "temperature": 0.0},
            keep_alive=-1,
        )
        fixed = resp["message"]["content"].strip().splitlines()[0].strip()
        fixed = fixed.replace("「", "").replace("」", "").strip()
        if fixed.startswith("修正後:"):
            fixed = fixed[4:].strip()
        if not fixed or len(fixed) > max(len(t) * 1.8 + 4, 48) or not re.search(r"[ぁ-んァ-ヾ一-龯A-Za-z0-9]", fixed):
            return t

        # 3. 決定論的ガードレール: 時間語・重要意図語が勝手に書き換えられたら即却下して原文維持！
        for keep_word in ("明日", "あした", "明後日", "あさって", "昨日", "きのう", "今日", "きょう", "お祝い", "じゃんけん", "しりとり"):
            if keep_word in t and keep_word not in fixed:
                log.warning(f"Rejected over-eager STT repair (dropped {keep_word!r}): {t!r} -> {fixed!r}")
                return t
        for song_tok in ("ドレミ", "チューリップ", "きらきら", "かえる", "ちょうちょう"):
            if song_tok in fixed and song_tok not in t and not any(k in t for k in ("どれ", "ちゅー", "きら", "かえ", "ちょう")):
                log.warning(f"Rejected hallucinated song in STT repair: {t!r} -> {fixed!r}")
                return t

        if fixed != t:
            log.info(f"Auto-repaired STT: {t!r} -> {fixed!r}")
        return fixed
    except Exception as e:
        log.warning(f"Transcript auto-repair skipped: {e}")
    return t


def is_face_register_command(text: str) -> bool:
    """発話内容が顔登録リクエストかどうかを簡易判定する。"""
    t = text.replace(" ", "").replace("　", "")
    keywords = [
        "顔を覚えて", "かおをおぼえて", "顔覚えて", "顔登録", "かおとうろく",
        "顔を登録", "私を覚えて", "俺を覚えて", "僕を覚えて", "たいちを覚えて",
    ]
    return any(k in t for k in keywords)
