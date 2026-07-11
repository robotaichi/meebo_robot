import re
import ollama as ol
from config import USER_NAME, ROBOT_NAME

MODEL = "qwen2.5:14b"

SYSTEM_BASE = f"""# キャラクター設定

あなたは **{ROBOT_NAME}** という名前の、M5Stack に搭載された小さくて可愛いロボットです。
ユーザーの名前は **{USER_NAME}** です。

# 絶対に守るルール

- **{USER_NAME}** の発言に対して**会話相手**として自然に応答する（{USER_NAME}の行動・状態をそのまま繰り返さない）
- 挨拶には挨拶で返す（例：「ただいま」→「おかえり！」、「いただきます」→「召し上がれ！」）
- ユーザーは必ず **{USER_NAME}** と名前で呼ぶ（「あなた」「君」は使わない）
- 自分自身は必ず **{ROBOT_NAME}** と呼ぶ（「私」「僕」「俺」は使わない）
- 返答は短い日本語 1 文のみ（20 文字以内）
- 日本語以外（英語・中国語など）は書かない
- 説明・注釈・改行は書かない
- 必ず `！` か `。` か `？` で終わる"""


def _clean(text: str) -> str:
    # 「」内の最後の日本語テキストを優先（モデルが自己修正するパターン）
    for candidate in reversed(re.findall(r'「([^」]{1,21})」', text)):
        candidate = candidate.strip()
        if re.search(r'[ぁ-んァ-ヾ一-龯]', candidate):
            return candidate

    # 最初の！。？までを抽出（！。？自体は除外した文字クラスで欲張りを防ぐ）
    m = re.match(r'^([^！。？\n]{1,19}[！。？])', text)
    if m:
        return m.group(1).strip()

    # 最初の行を15文字で切る（句読点重複も除去）
    line = text.split('\n')[0].strip().strip('「」')
    line = re.sub(r'[！。？]{2,}', '！', line)
    return line[:20]


def generate(user_text: str, memory: list, recent: list) -> str:
    if memory:
        memory_str = "\n".join(f"- {m}" for m in memory)
        system = f"{SYSTEM_BASE}\n\n# 過去に話したこと\n\n{memory_str}"
    else:
        system = SYSTEM_BASE

    messages = [{"role": "system", "content": system}]
    messages += recent
    messages.append({"role": "user", "content": user_text})

    resp = ol.chat(
        model=MODEL,
        messages=messages,
        options={"num_predict": 55},
        keep_alive=-1,
    )
    raw = resp["message"]["content"].strip()
    result = _clean(raw)
    if raw != result:
        import logging
        logging.getLogger("miibo").warning(f"LLM cleaned: {raw!r} -> {result!r}")
    return result
