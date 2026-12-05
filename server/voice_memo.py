"""
voice_memo.py — 音声指示による「覚えておくべき記憶（Googleスプレッドシート 記憶メモ）」の
自動追加・修正・忘却（削除）コマンド解析＆実行エンジン。
"""
from __future__ import annotations

import json
import logging
import re
from dataclasses import dataclass
from typing import Optional

import ollama as ol
from config import LLM_MODEL, USER_NAME

log = logging.getLogger("miibo.voice_memo")

# 顔・声紋登録コマンドは記憶メモではなく専用ハンドラへ譲る
_FACE_VOICE_RE = re.compile(r"(?:顔|かお|声|こえ|声紋).{0,4}(?:覚えて|おぼえて|登録|とうろく)")

# 追加トリガー (「覚えておいて」「記憶して」「メモして」「忘れないで」等)
_ADD_RE = re.compile(
    r"(?:覚えておいて|おぼえておいて|覚えといて|おぼえといて|覚えてて|覚えてね|覚えてくれ|覚えてください|"
    r"記憶して|きおくして|記憶しておいて|メモして|めもして|メモしておいて|記録して|忘れないで|わすれないで|"
    r"(?:って|と|を)覚えて(?:ほしい|ください|ね|よ)?$)"
)

# 修正トリガー (「修正して」「変更して」「書き換えて」「直して」「訂正して」等)
_UPDATE_WORD_RE = re.compile(r"(?:修正|訂正|変更|書き換|書き直|直して|なおして|更新して|やり直)")
_UPDATE_CTX_RE = re.compile(
    r"(?:記憶|きおく|メモ|めも|覚えて|おぼえて|名前|誕生日|記念日|予定|好み|"
    r"弟|兄|姉|妹|母|父|家族|友達|彼女|彼氏|さっき|じゃなくて|ではなく|ではなくて|じゃなく)"
)

# 削除（忘却）トリガー (「〜忘れて」「記憶を消して」「メモ削除して」—「忘れちゃった/忘れた/忘れてきた」は除外!)
_DELETE_FORGET_RE = re.compile(r"(?:忘れて|わすれて)(?:ね|よ|くれ|ください|ほしい|おいて|ちょうだい)?[。！!？?]*$")
_DELETE_ERASE_RE = re.compile(r"(?:記憶|きおく|メモ|めも|覚えてる|覚えた).{0,10}(?:消して|けして|削除|さくじょ|忘れて|わすれて)")
_DELETE_DIRECT_RE = re.compile(r"(?:のこと|の件|の記憶|のメモ|の名前|の誕生日|の記念日).{0,4}(?:忘れて|わすれて|消して|けして|削除)")
_NOT_DELETE_RE = re.compile(r"(?:忘れないで|わすれないで|忘れちゃ|忘れてき|忘れた|忘れてた|忘れてい|忘れ物)")


@dataclass
class MemoActionResult:
    handled: bool = False
    op: str = "none"          # add | update | delete | none
    reply: str = ""
    mood: str = "happy"
    category: str = ""
    content: str = ""


def _quick_intent_hint(text: str) -> Optional[str]:
    """音声テキストが記憶操作コマンドの可能性があるか 0ms で高速判定する。"""
    t = (text or "").strip()
    if len(t) < 4 or _FACE_VOICE_RE.search(t):
        return None

    # 質問文 (「覚えてる？」「忘れてない？」等) は通常の会話応答へ流す
    if re.search(r"(?:覚えてる|覚えてます|覚えている|忘れてない|忘れてる)[？?か]?$", t):
        return None

    # 1. 修正意図 (「じゃなくて〜に修正して」「記憶を変更して」など)
    if _UPDATE_WORD_RE.search(t) and _UPDATE_CTX_RE.search(t):
        return "update"
    if re.search(r"(?:じゃなくて|ではなくて?).{1,24}(?:覚えて|おぼえて|記憶して|直して|修正|変更)", t):
        return "update"

    # 2. 削除（忘却）意図
    if not _NOT_DELETE_RE.search(t):
        if _DELETE_ERASE_RE.search(t) or _DELETE_DIRECT_RE.search(t) or _DELETE_FORGET_RE.search(t):
            return "delete"

    # 3. 追加意図
    if _ADD_RE.search(t):
        return "add"

    return None


def _parse_json_object(raw: str) -> Optional[dict]:
    s = (raw or "").strip()
    m = re.search(r"\{[\s\S]*\}", s)
    if not m:
        return None
    try:
        obj = json.loads(m.group(0))
        return obj if isinstance(obj, dict) else None
    except Exception:
        return None


def _fallback_extract_add(text: str) -> tuple[str, str]:
    """LLM 解析失敗時のフォールバック抽出。"""
    s = re.sub(
        r"[、,\s]*(?:って|と)?(?:覚えておいて|おぼえておいて|覚えといて|おぼえといて|覚えてて|覚えてね|覚えてください|"
        r"覚えて|記憶して|きおくして|メモして|めもして|記録して|忘れないで|わすれないで)(?:ね|よ|ください)?[。！!]*$",
        "",
        text.strip(),
    ).strip("、,。 ")
    cat = "メモ"
    if any(k in s for k in ("記念日", "誕生日", "たんじょうび", "結婚", "命日")):
        cat = "記念日"
    elif any(k in s for k in ("名前", "弟", "兄", "姉", "妹", "母", "父", "友達", "彼女", "彼氏", "さん", "くん", "ちゃん")):
        cat = "人物"
    elif any(k in s for k in ("好き", "嫌い", "苦手", "趣味", "推し")):
        cat = "好み"
    elif any(k in s for k in ("予定", "旅行", "予約", "仕事", "試験")):
        cat = "予定"
    return cat, s or text.strip()


def _find_best_memo_index(text: str, memos: list[dict]) -> int:
    """フォールバック用: 発話と最もキーワード一致度が高い既存メモの index を返す。"""
    if not memos:
        return -1
    if any(k in text for k in ("さっき", "今", "いま", "最後", "直前")):
        return len(memos) - 1
    tokens = [w for w in re.findall(r"[一-龯ァ-ヾA-Za-z0-9]{2,}|[ぁ-ん]{2,}", text) if w not in ("覚えて", "記憶", "メモ", "忘れ", "消し", "削除", "修正", "変更", "名前")]
    best_i, best_score = -1, 0
    for i, m in enumerate(memos):
        c = str(m.get("content", ""))
        score = sum(len(tok) for tok in tokens if tok in c)
        if score > best_score:
            best_score = score
            best_i = i
    return best_i


def handle_voice_memo(text: str, sheets_memory, user_name: str = USER_NAME) -> MemoActionResult:
    """
    発話が記憶の追加・修正・削除指示であれば即座に解析＆DB/スプレッドシートへ反映し、
    ミーボの確認セリフを返す。該当しなければ handled=False を返す。
    """
    hint = _quick_intent_hint(text)
    if not hint:
        return MemoActionResult(handled=False)

    memos = sheets_memory.get_memos()
    memo_lines = "\n".join(
        f"{i}: [{m.get('category', 'メモ')}] {m.get('content', '')}"
        for i, m in enumerate(memos)
    ) or "(まだ記憶メモはありません)"

    sys_prompt = (
        "あなたはロボット「ミーボ」の記憶管理パーサーです。\n"
        "ユーザーの発話と現在の記憶メモ一覧を見て、記憶メモに対する操作を JSON 1オブジェクトのみで出力してください。\n"
        "操作種別 (op):\n"
        '- "add": 新しく覚えておくべき事実（人物の名前・関係・誕生日・記念日・好み・予定など）を追加する\n'
        '- "update": 既存の記憶メモを修正・訂正する（target_index に該当する既存メモ番号を指定）\n'
        '- "delete": 既存の記憶メモを忘れる・削除する（target_index に該当する既存メモ番号を指定）\n'
        '- "none": 単なる雑談（例: 鍵を忘れちゃった、財布忘れた）で記憶操作ではない\n'
        "ルール:\n"
        '- category は "人物" / "記念日" / "好み" / "予定" / "メモ" のいずれか1つ\n'
        '- content は「覚えておいて」「記憶して」「僕の」等の指示語を除き、簡潔でわかりやすい事実文に整える\n'
        '  例: 「僕の弟の名前しゅんたっていうんだけど覚えておいて」 -> {"op":"add","category":"人物","content":"弟の名前はしゅんた"}\n'
        '  例: 「5月10日は記念日だから記憶して」 -> {"op":"add","category":"記念日","content":"5月10日は記念日"}\n'
        '  例: 「弟の名前しゅんたろうに修正して」 -> {"op":"update","target_index":0,"category":"人物","content":"弟の名前はしゅんたろう"}\n'
        '  例: 「弟のしゅんたのこと忘れて」 -> {"op":"delete","target_index":0}\n'
        "- JSON 以外の文章・マークダウンは一切出力しない"
    )
    user_prompt = f"現在の記憶メモ一覧:\n{memo_lines}\n\nユーザー({user_name})の発話: {text}\n推定意図ヒント: {hint}\nJSON:"

    parsed: Optional[dict] = None
    try:
        resp = ol.chat(
            model=LLM_MODEL,
            messages=[
                {"role": "system", "content": sys_prompt},
                {"role": "user", "content": user_prompt},
            ],
            options={"num_ctx": 1536, "num_predict": 140, "temperature": 0.0},
            keep_alive=-1,
        )
        parsed = _parse_json_object(resp["message"]["content"])
    except Exception as e:
        log.warning(f"Voice memo LLM parse failed: {e}")

    op = str((parsed or {}).get("op") or "").strip().lower()
    if op == "none":
        return MemoActionResult(handled=False)

    # LLM パース失敗時はヒントに従ってフォールバック
    if op not in ("add", "update", "delete"):
        op = hint

    if op == "add":
        cat = str((parsed or {}).get("category") or "").strip()
        content = str((parsed or {}).get("content") or "").strip()
        if not content:
            cat, content = _fallback_extract_add(text)
        if not cat:
            cat = "メモ"
        sheets_memory.add_memo(cat, content)
        log.info(f"Voice memo ADD: [{cat}] {content!r}")
        return MemoActionResult(
            handled=True,
            op="add",
            category=cat,
            content=content,
            mood="happy",
            reply=f"わかったよ、{user_name}！「{content}」をしっかり覚えたよ！",
        )

    if op == "update":
        idx = (parsed or {}).get("target_index")
        if not isinstance(idx, int) or idx < 0 or idx >= len(memos):
            idx = _find_best_memo_index(text, memos)
        new_cat = str((parsed or {}).get("category") or "").strip()
        new_content = str((parsed or {}).get("content") or "").strip()
        if not new_content:
            _, new_content = _fallback_extract_add(text)
        if 0 <= idx < len(memos):
            old_m = memos[idx]
            old_content = str(old_m.get("content", ""))
            cat = new_cat or str(old_m.get("category", "メモ"))
            sheets_memory.update_memo(old_content, cat, new_content)
            log.info(f"Voice memo UPDATE: {old_content!r} -> [{cat}] {new_content!r}")
            return MemoActionResult(
                handled=True,
                op="update",
                category=cat,
                content=new_content,
                mood="happy",
                reply=f"オッケー！「{new_content}」に修正して覚え直したよ！",
            )
        # 該当する既存メモが無かった場合は新規追加
        cat = new_cat or "メモ"
        sheets_memory.add_memo(cat, new_content)
        log.info(f"Voice memo UPDATE->ADD (no match): [{cat}] {new_content!r}")
        return MemoActionResult(
            handled=True,
            op="add",
            category=cat,
            content=new_content,
            mood="happy",
            reply=f"わかったよ！「{new_content}」として新しく覚えておいたよ！",
        )

    if op == "delete":
        idx = (parsed or {}).get("target_index")
        if not isinstance(idx, int) or idx < 0 or idx >= len(memos):
            idx = _find_best_memo_index(text, memos)
        if 0 <= idx < len(memos):
            target = str(memos[idx].get("content", ""))
            sheets_memory.delete_memo(target)
            log.info(f"Voice memo DELETE: {target!r}")
            return MemoActionResult(
                handled=True,
                op="delete",
                content=target,
                mood="normal",
                reply=f"わかったよ、「{target}」の記憶はきれいに忘れたよ！",
            )
        return MemoActionResult(
            handled=True,
            op="delete",
            mood="normal",
            reply="うーん、それに当てはまる記憶メモは見つからなかったよ！",
        )

    return MemoActionResult(handled=False)
