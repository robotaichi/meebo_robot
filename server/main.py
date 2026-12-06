import asyncio
import io
import json
import logging
import os
import random
import re
import struct
import time
import wave
from collections import deque
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Optional

from fastapi import FastAPI, UploadFile, File, HTTPException, BackgroundTasks, WebSocket, WebSocketDisconnect, Request
from fastapi.responses import Response, HTMLResponse, JSONResponse
from pydantic import BaseModel

import config
import memory
import stt
import llm
import tts
import singer
import tunnel
from face_rec import FaceRecognizer
from vad_engine import RealtimeSpeechDetector
from sheets_memory import sheets_memory
from context_info import context_info
from voice_id import voice_id, extract_voice_register_name
import voice_memo
from mood_scene import mood_scene, is_sleep_command
from games import GameManager
from scheduler import scheduler, synthesize_chime_pcm16
from security import SecurityGuard, WsFrameLimiter, apply_security_headers, get_client_ip
import web_search
from vision_engine import vision_engine, is_vision_question

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s [%(name)s] %(message)s")
log = logging.getLogger("miibo.server")

# バイナリパケット種別 (CoreS3 <-> Server)
PKT_AUDIO_UP = 0x01      # CoreS3 -> Server: 16kHz 16bit PCM (タップ録音用)
PKT_CAMERA_FRAME = 0x02  # CoreS3 -> Server: JPEG (リアルタイム顔認識＆ゲーム画像処理)
PKT_CAMERA_REG = 0x03    # CoreS3 -> Server: JPEG (顔登録)
PKT_AUDIO_STREAM = 0x04  # CoreS3 -> Server: 16kHz 16bit PCM 常時ストリーム (Silero VAD 自動聞き取り用)
PKT_CAMERA_SNAP = 0x05   # CoreS3 -> Server: JPEG (視覚質問「これ何？」用の即時高画質スナップ)
PKT_AUDIO_DOWN = 0x10    # Server -> CoreS3: 16kHz 16bit PCM (TTS ストリーム)

# PCM ストリーミング送信チャンクサイズ (1024B = 32ms @ 16kHz, 1 TCP パケットに必ず収まるサイズ)
PCM_STREAM_CHUNK = 1024


def _make_silent_pcm(duration_sec: float = 0.5, rate: int = 16000) -> bytes:
    n = int(rate * duration_sec)
    return b"\x00\x00" * n


def _parse_face_reg_trigger(text: str) -> Optional[str]:
    """
    「顔を登録したい」「〇〇の顔を覚えて」などの顔登録開始コマンドを検出し、登録対象名を返す。
    該当しなければ None。
    """
    t = (text or "").strip()
    if not t:
        return None
    if not any(k in t for k in (
        "顔を登録", "顔登録", "かおをとうろく", "かおとうろく",
        "顔を覚え", "顔覚え", "顔を記憶", "顔認識登録", "顔を再登録",
    )):
        return None
    # 「〇〇の顔を登録したい」「〇〇さんの顔を覚えて」から名前を抽出 (該当なければデフォルト USER_NAME)
    m = re.search(r"([^\s、。！？!?「」『』]{1,10}?)(?:さん|くん|ちゃん)?の(?:顔|かお)", t)
    if m:
        cand = m.group(1).strip()
        if cand and cand not in ("私", "わたし", "僕", "ぼく", "俺", "おれ", "自分", "じぶん", "ぼく", "うち", "いま", "今", "この", "その"):
            return cand
    return config.USER_NAME


def _parse_servo_command(text: str, is_locked: bool = False) -> Optional[tuple[str, str, float, bool]]:
    """
    動き・首振りに関する自然発話コマンドを (action, reply_text, auto_return_sec, lock_pose) に変換する。
    ・auto_return_sec > 0: 指定秒後に自動でデフォルト正面位置へ復帰
    ・lock_pose == True: 解除・元に戻って指示までその姿勢を維持（自動復帰・顔追尾を停止）
    ・action == "lock_current": 現在姿勢のまま固定
    """
    t = (text or "").strip()
    if not t or len(t) > 44:
        return None

    # 解除 / 元に戻って / 正面復帰
    if any(k in t for k in (
        "元に戻って", "もとに戻って", "もとにもどって", "元に戻して", "もとに戻して", "もとにもどして",
        "元の位置", "もとの位置", "デフォルトの位置", "通常の位置", "通常に戻", "普通に戻",
        "正面を向", "正面見", "正面む", "まっすぐ向", "真っ直ぐ向", "こっち向いて", "こっち見て",
        "前を向いて", "前向いて", "真ん中に戻", "固定解除", "固定を解除", "解除して",
    )):
        msg = "はーい、解除して元の位置に戻ったよ！" if is_locked else "はーい、元の位置に戻ったよ！"
        return ("center", msg, 0.0, False)

    # 姿勢固定中のみ、短い「解除」「戻って」「戻して」「もういいよ」「やめて」でも安全に解除＆正面復帰
    if is_locked and any(k in t for k in ("解除", "かいじょ", "戻って", "もどって", "戻して", "もどして", "もういい", "やめて", "終わり", "おわり")):
        return ("center", "はーい、解除して元の位置に戻ったよ！", 0.0, False)

    # 「戻って」「戻して」単体も正面復帰として受ける (他話題と誤爆しない短文)
    if len(t) <= 10 and any(k in t for k in ("戻って", "もどって", "戻して", "もどして")):
        return ("center", "はーい、元の位置に戻ったよ！", 0.0, False)

    # あたり見渡し / キョロキョロ (シーケンス終了時に自動で正面へ戻る)
    if any(k in t for k in (
        "見渡して", "みわたして", "見回して", "みまわして", "あたりを見て", "あたり見て",
        "周りを見て", "まわりを見て", "周り見て", "キョロキョロ", "きょろきょろ", "辺りを見て", "辺り見て",
    )):
        return ("look_around", "了解！あたりを見渡してみるね〜！", 0.0, False)

    # うなずく / 首を横に振る (モーション終了時に正面へ戻る)
    if any(k in t for k in ("うなずいて", "頷いて", "うなづいて", "首を縦に振")):
        return ("nod", "うんうん！わかったよ！", 0.0, False)
    if any(k in t for k in ("首を横に振", "首を振って", "首振って", "いやいやして", "イヤイヤして")):
        return ("shake", "ふるふる〜！首を振ってみたよ！", 0.0, False)

    # 継続・固定キーワード判定 (「ずっと〜」「〜見続けて」「〜向いたまま」等)
    want_lock = any(k in t for k in (
        "ずっと", "見続け", "み続け", "見つづけ", "向き続け", "むき続け", "むきつづけ",
        "向いたまま", "むいたまま", "見たまま", "みたまま", "そのまま", "固定", "キープ", "続けて", "つづけて", "いたまま",
    ))

    # 上下左右の向き指示 (動き・視線・継続動詞を含む場合のみ発火させて誤爆を防ぐ)
    has_move_verb = want_lock or any(k in t for k in (
        "向いて", "むいて", "見て", "みて", "動いて", "うごいて", "動かして", "向けて", "見上げて", "うつむいて",
    ))
    if not has_move_verb:
        return None

    dir_map = [
        (("上", "うえ", "天井", "見上げて"), "up", "上"),
        (("下", "した", "足元", "うつむいて"), "down", "下"),
        (("左", "ひだり"), "left", "左"),
        (("右", "みぎ"), "right", "右"),
    ]
    for keys, act, label in dir_map:
        if any(k in t for k in keys):
            if want_lock:
                return (
                    act,
                    f"わかったよ！ずっと{label}を向いてるね！元に戻したいときは「元に戻って」か「解除」って言ってね！",
                    0.0,
                    True,
                )
            return (act, f"はーい、{label}を向くよ！", 5.5, False)

    # 方向指定なしの「そのままにして」「そこで止まって」→ 現在位置で固定
    if any(k in t for k in ("そのままにして", "そのまま止まって", "動かさないで", "そこに固定")):
        return ("lock_current", "わかったよ！このままの向きでじっとしてるね！戻したいときは「元に戻って」か「解除」って言ってね！", 0.0, True)

    return None


class MeeboHub:
    """現在接続中の CoreS3 と会話ログ・応答タスクを管理するハブ。"""

    def __init__(self):
        self.ws: Optional[WebSocket] = None
        self.ws_lock = asyncio.Lock()
        self.speaking_task: Optional[asyncio.Task] = None
        self.is_busy: bool = False
        self.last_speak_end_ts: float = 0.0
        self.connected_at: float = 0.0
        self.history: deque[dict] = deque(maxlen=40)
        self.face_rec = FaceRecognizer()
        self.vad = RealtimeSpeechDetector()
        self.games = GameManager()
        self.auto_repair_stt: bool = True
        self.sleeping: bool = False
        self._vision_mode_cur: str = "idle"
        self._cam_fast_sent: bool = False
        self._snap_event: Optional[asyncio.Event] = None
        self._snap_jpeg: Optional[bytes] = None
        # 対話型「顔登録モード」状態
        self.face_reg_active: bool = False
        self.face_reg_name: str = config.USER_NAME
        self._face_reg_last_ui: tuple[bool, str] = (False, "")
        self._face_reg_last_ui_ts: float = 0.0
        # サーボ手動指示ホールド・姿勢固定・自動復帰＆自然な顔追尾状態
        self._servo_manual_until: float = 0.0
        self._servo_pose_locked: bool = False
        self._servo_return_task: Optional[asyncio.Task] = None
        self._track_last_ts: float = 0.0
        self._last_face_seen_ts: float = 0.0
        self._track_centered: bool = True

    def cancel_servo_auto_return(self):
        if self._servo_return_task and not self._servo_return_task.done():
            self._servo_return_task.cancel()
        self._servo_return_task = None

    def schedule_servo_auto_return(self, delay_sec: float):
        """一時的な向き指示のあと、指定秒数キープしてから通常の正面位置へ滑らかに戻す。"""
        self.cancel_servo_auto_return()
        if delay_sec <= 0:
            return

        async def _worker():
            try:
                await asyncio.sleep(delay_sec)
                # 返答の発話中なら話し終わってから少し余韻を置いて戻る
                while self.is_busy:
                    await asyncio.sleep(0.4)
                if (
                    self._servo_pose_locked
                    or self.sleeping
                    or self.games.is_active()
                    or self.face_reg_active
                    or self.ws is None
                ):
                    return
                await self.send_json({"type": "servo_cmd", "action": "center", "ms": 480})
                self._track_centered = True
                self._servo_manual_until = time.time() + 1.5
                log.info("Servo auto-returned to default CENTER after %.1fs", delay_sec)
            except asyncio.CancelledError:
                return

        self._servo_return_task = asyncio.create_task(_worker())

    async def sync_camera_mode(self):
        """ゲーム状態・顔登録モードに応じて MediaPipe 解析モード & CoreS3 高速カメラストリームを切り替える。"""
        vmode = self.games.get_vision_mode()
        if vmode != self._vision_mode_cur:
            self._vision_mode_cur = vmode
            vision_engine.set_game_mode(vmode)
        want_fast = (vmode != "idle") or self.face_reg_active
        if want_fast != self._cam_fast_sent:
            self._cam_fast_sent = want_fast
            await self.send_json({"type": "camera_mode", "mode": "fast" if want_fast else "idle"})

    async def request_fresh_camera_jpeg(self, timeout: float = 0.90) -> Optional[bytes]:
        """CoreS3 に最新カメラ静止画を即時要求し、取得できなければ直近フレームを返す。"""
        ev = asyncio.Event()
        self._snap_event = ev
        self._snap_jpeg = None
        await self.send_json({"type": "camera_snap"})
        try:
            await asyncio.wait_for(ev.wait(), timeout=timeout)
            if self._snap_jpeg:
                return self._snap_jpeg
        except asyncio.TimeoutError:
            pass
        finally:
            self._snap_event = None
        # 直近 4 秒以内のカメラフレームがあればフォールバック利用
        if self.face_rec.latest_raw_jpeg and (time.time() - self.face_rec.latest_raw_ts) <= 4.0:
            return self.face_rec.latest_raw_jpeg
        return self.face_rec.latest_raw_jpeg

    def add_log(self, role: str, text: str, metrics: dict | None = None):
        self.history.append({
            "time": time.strftime("%H:%M:%S"),
            "role": role,
            "text": text,
            "metrics": metrics or {},
        })

    async def send_json(self, data: dict):
        if not self.ws:
            return
        async with self.ws_lock:
            if self.ws:
                await self.ws.send_text(json.dumps(data, ensure_ascii=False))

    async def send_pcm_stream(self, pcm: bytes):
        """PCM を小チャンクに分割して WebSocket でストリーミング配信する。
        先頭 16KB (0.33秒分) のみ 6ms/chunk で素早くプリバッファを満たし、その後は 14ms/chunk (~73KB/s) で
        穏やかにペーシングすることで、曲頭（「はしれそりよ」等）のTCP/PSRAM/LCD競合による固まりを防止しつつ
        長時間の歌でもリングバッファ溢れ・途切れゼロを両立する。
        """
        if not self.ws or not pcm:
            return
        bps = config.TTS_SAMPLE_RATE * 2
        burst_limit = 16384  # 16KB (~0.33s @ 24kHz) — CoreS3 LAN prebuf(4KB)を即満たしつつ過負荷ゼロ
        log.info(f"Streaming {len(pcm)}B PCM ({len(pcm)/bps:.2f}s @ {config.TTS_SAMPLE_RATE}Hz) in {PCM_STREAM_CHUNK}B chunks")
        for offset in range(0, len(pcm), PCM_STREAM_CHUNK):
            chunk = pcm[offset : offset + PCM_STREAM_CHUNK]
            async with self.ws_lock:
                if not self.ws:
                    return
                await self.ws.send_bytes(bytes([PKT_AUDIO_DOWN]) + chunk)
            await asyncio.sleep(0.006 if offset < burst_limit else 0.014)

    async def cancel_speaking(self):
        if self.speaking_task and not self.speaking_task.done():
            self.speaking_task.cancel()
            try:
                await self.speaking_task
            except asyncio.CancelledError:
                pass
        self.speaking_task = None
        self.is_busy = False

    async def speak_text(self, text: str, emotion: str = "normal", role: str = "assistant",
                         mood: Optional[str] = None, scene: Optional[str] = None):
        """任意のテキストを TTS 合成して CoreS3 へプッシュ発話させる。"""
        if not self.ws or not text.strip():
            return False
        await self.cancel_speaking()

        async def _run():
            self.is_busy = True
            try:
                t0 = time.perf_counter()
                pcm = await asyncio.to_thread(tts.synthesize_pcm16, text)
                tts_ms = int((time.perf_counter() - t0) * 1000)
                if not pcm:
                    return
                dur_ms = int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                payload = {
                    "type": "speech_start",
                    "text": text,
                    "emotion": emotion,
                    "sample_rate": config.TTS_SAMPLE_RATE,
                    "duration_ms": dur_ms,
                }
                if mood:
                    payload["mood"] = mood
                if scene:
                    payload["scene"] = scene
                await self.send_json(payload)
                await self.send_pcm_stream(pcm)
                await self.send_json({"type": "speech_end"})
                self.add_log(role, text, {"tts_ms": tts_ms})
            except asyncio.CancelledError:
                await self.send_json({"type": "speech_end"})
                raise
            except Exception as e:
                log.error(f"speak_text error: {e}")
            finally:
                self.is_busy = False
                self.last_speak_end_ts = time.time()
                self.vad.reset()

        self.speaking_task = asyncio.create_task(_run())
        return True

    async def push_schedule_sync(self):
        """現在の予定・ストップウォッチ・時報設定を CoreS3 の内蔵 NVS へ即時同期する。"""
        if not self.ws:
            return
        try:
            await self.send_json(scheduler.get_sync_payload())
        except Exception as e:
            log.warning(f"push_schedule_sync failed: {e}")

    async def deliver_scheduled_announcement(
        self, text: str, chime_kind: str = "alarm", job_id: Optional[int] = None
    ) -> bool:
        """
        タイマー・アラーム・リマインダー・時報をチャイム音＋ずんだもん音声で確実に配信する。
        - 発話中なら最大 10 秒待ってから再生（割り込み衝突や欠落を防止）
        - WebSocket 送信が最後まで成功した場合のみ True を返す（未配信のまま消えるのを完全防止）
        """
        if not self.ws:
            return False
        waited = 0.0
        while self.is_busy and waited < 10.0:
            if not self.ws:
                return False
            await asyncio.sleep(0.25)
            waited += 0.25
        if not self.ws:
            return False

        self.is_busy = True
        delivered = False
        try:
            chime_pcm = await asyncio.to_thread(synthesize_chime_pcm16, chime_kind, config.TTS_SAMPLE_RATE)
            voice_pcm = b""
            try:
                voice_pcm = await asyncio.to_thread(tts.synthesize_pcm16, text, False)
            except Exception as e:
                log.warning(f"Scheduler TTS fallback to chime-only: {e}")
            full_pcm = chime_pcm + (voice_pcm or b"")
            if not full_pcm or not self.ws:
                return False
            dur_ms = int(len(full_pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
            payload = {
                "type": "speech_start",
                "text": text,
                "emotion": "happy",
                "mood": "happy",
                "sample_rate": config.TTS_SAMPLE_RATE,
                "duration_ms": dur_ms,
            }
            if chime_kind != "hourly":
                payload["scene"] = "celebrate"
            await self.send_json(payload)
            await self.send_pcm_stream(full_pcm)
            if not self.ws:
                return False
            await self.send_json({"type": "speech_end"})
            if job_id is not None:
                await self.send_json({"type": "schedule_ack", "id": int(job_id)})
            self.add_log("system", f"⏰ {text}", {"scheduler": chime_kind, "job_id": job_id})
            delivered = True
        except Exception as e:
            log.warning(f"deliver_scheduled_announcement failed: {e}")
            delivered = False
        finally:
            self.is_busy = False
            self.last_speak_end_ts = time.time()
            self.vad.reset()
        return delivered

    async def play_whistle(self, reason: str = "whistle"):
        """ごきげん口笛メロディを CoreS3 で再生し、口笛アニメーションを表示する。"""
        if not self.ws:
            return False
        await self.cancel_speaking()

        async def _run():
            self.is_busy = True
            try:
                pcm = await asyncio.to_thread(singer.synthesize_whistle_pcm16)
                await self.send_json({
                    "type": "speech_start",
                    "text": "♪ふぃーふぃー♪",
                    "emotion": "happy",
                    "mood": "whistle",
                    "sample_rate": config.TTS_SAMPLE_RATE,
                    "duration_ms": int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                })
                await self.send_pcm_stream(pcm)
                await self.send_json({"type": "speech_end"})
                self.add_log("assistant", "♪（ごきげんに口笛を吹いた）♪", {"mood": "whistle"})
            except asyncio.CancelledError:
                await self.send_json({"type": "speech_end"})
                raise
            except Exception as e:
                log.error(f"play_whistle error: {e}")
            finally:
                self.is_busy = False
                self.last_speak_end_ts = time.time()
                self.vad.reset()

        self.speaking_task = asyncio.create_task(_run())
        return True

    async def handle_user_audio(self, pcm_bytes: bytes, db, session_id: int):
        """ユーザーの発話 PCM を STT -> LLM(ストリーミング) -> TTS(並列パイプライン) -> CoreS3配信。"""
        await self.cancel_speaking()

        async def _pipeline():
            self.is_busy = True
            t_start = time.perf_counter()
            try:
                await self.send_json({"type": "status", "state": "thinking", "text": "考え中..."})
                t0 = time.perf_counter()
                # STT と声紋話者識別 (CAM++) を完全並列実行 → 遅延ゼロ！
                transcript, vid_res = await asyncio.gather(
                    asyncio.to_thread(stt.transcribe_pcm16, pcm_bytes, 16000),
                    asyncio.to_thread(voice_id.identify, pcm_bytes, 16000),
                )
                stt_ms = int((time.perf_counter() - t0) * 1000)
                active_user = vid_res.get("speaker") or self.face_rec.get_active_face_name() or config.USER_NAME
                log.info(f"WS STT ({stt_ms}ms) [{active_user} score={vid_res.get('score',0)}]: {transcript!r}")

                if not transcript:
                    await self.send_json({"type": "status", "state": "idle", "text": ""})
                    return

                # 認識できた内容を即座に青字で吹き出しへ表示（短い発話でも遅延ゼロで表示！）
                await self.send_json({
                    "type": "status",
                    "state": "thinking",
                    "text": transcript,
                    "is_transcript": True,
                })

                # 聞き間違い・言い間違い・言いよどみの自動補完＆修正 (内部処理のみ・画面の無理やりな再書き換えはしない)
                if self.auto_repair_stt:
                    recent_hint = memory.get_recent(db, session_id, n=4)
                    repaired = await asyncio.to_thread(
                        llm.repair_transcript, transcript, recent_hint, active_user
                    )
                    if repaired and repaired != transcript:
                        log.info(f"Transcript repaired: {transcript!r} -> {repaired!r}")
                        transcript = repaired

                self.add_log("user", transcript, {"stt_ms": stt_ms, "speaker": active_user})

                # 1. おやすみモード音声コマンド（「おやすみモード」「仕事するから静かにして」等）
                if is_sleep_command(transcript):
                    msg = f"おやすみ、{active_user}！起きるときは画面を長押ししてね！"
                    pcm = await asyncio.to_thread(tts.synthesize_pcm16, msg)
                    await self.send_json({
                        "type": "speech_start",
                        "text": msg,
                        "emotion": "normal",
                        "mood": "normal",
                        "sample_rate": config.TTS_SAMPLE_RATE,
                        "duration_ms": int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                    })
                    await self.send_pcm_stream(pcm)
                    await self.send_json({"type": "speech_end"})
                    self.sleeping = True
                    await self.send_json({"type": "sleep", "sleeping": True})
                    self.add_log("assistant", msg, {"stt_ms": stt_ms, "sleep": True})
                    asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, msg, active_user))
                    return

                # 2. 「あなたは誰？」に対する返答 → 名前を抽出して自動記憶＆2サンプル声紋登録！
                if voice_id.is_awaiting_name():
                    replied_name = extract_voice_register_name(transcript) or await asyncio.to_thread(
                        llm.extract_person_name, transcript
                    )
                    if replied_name:
                        vreg = await asyncio.to_thread(voice_id.register_pending_speaker, replied_name, pcm_bytes, 16000)
                        if vreg.get("ok"):
                            msg = f"{replied_name}なんだね！声、しっかり覚えたよ！よろしくね、{replied_name}！"
                            pcm = await asyncio.to_thread(tts.synthesize_pcm16, msg)
                            await self.send_json({
                                "type": "speech_start",
                                "text": msg,
                                "emotion": "happy",
                                "mood": "happy",
                                "sample_rate": config.TTS_SAMPLE_RATE,
                                "duration_ms": int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                            })
                            await self.send_pcm_stream(pcm)
                            await self.send_json({"type": "speech_end"})
                            self.add_log("assistant", msg, {"stt_ms": stt_ms, "voice_registered": replied_name})
                            asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, msg, replied_name))
                            return
                    voice_id.cancel_awaiting_name()

                # 3. 明示的な音声コマンドによる声紋・呼び名登録 (例:「私はお母さんだよ」「〇〇って呼んで」「〇〇の声を覚えて」)
                reg_voice_name = extract_voice_register_name(transcript)
                if reg_voice_name:
                    vreg = await asyncio.to_thread(voice_id.register_speaker, reg_voice_name, pcm_bytes, 16000)
                    if vreg.get("ok"):
                        msg = f"{reg_voice_name}の声、覚えたよ！これからは{reg_voice_name}って呼ぶね！"
                        mood_scene.set_manual(mood="happy")
                        pcm = await asyncio.to_thread(tts.synthesize_pcm16, msg)
                        await self.send_json({
                            "type": "speech_start",
                            "text": msg,
                            "emotion": "happy",
                            "mood": "happy",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                        })
                        await self.send_pcm_stream(pcm)
                        await self.send_json({"type": "speech_end"})
                        self.add_log("assistant", msg, {"stt_ms": stt_ms, "total_ms": int((time.perf_counter() - t_start) * 1000)})
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, msg, reg_voice_name))
                        return

                # 4. 登録済みと違う声だと判断した場合 → 「あなたは誰？」と尋ねて自動登録フローへ！
                if vid_res.get("is_unknown") and voice_id.can_ask_unknown_now():
                    voice_id.begin_ask_unknown_name()
                    ask_msg = "あれ、はじめましての声だね！あなたは誰？お名前教えて！"
                    pcm = await asyncio.to_thread(tts.synthesize_pcm16, ask_msg)
                    await self.send_json({
                        "type": "speech_start",
                        "text": ask_msg,
                        "emotion": "normal",
                        "mood": "normal",
                        "sample_rate": config.TTS_SAMPLE_RATE,
                        "duration_ms": int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                    })
                    await self.send_pcm_stream(pcm)
                    await self.send_json({"type": "speech_end"})
                    self.add_log("assistant", ask_msg, {"stt_ms": stt_ms, "ask_unknown": True})
                    asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, ask_msg, "はじめまして"))
                    return

                # 音声コマンドによる顔登録
                if llm.is_face_register_command(transcript):
                    reg = await asyncio.to_thread(self.face_rec.register_face, None, active_user)
                    if reg.get("ok"):
                        msg = f"{active_user}の顔、覚えたよ！"
                        emotion = "happy"
                    else:
                        msg = "カメラの方を見て、もう一回言ってね！"
                        emotion = "normal"
                    pcm = await asyncio.to_thread(tts.synthesize_pcm16, msg)
                    await self.send_json({
                        "type": "speech_start",
                        "text": msg,
                        "emotion": emotion,
                        "mood": "happy" if emotion == "happy" else "normal",
                        "sample_rate": config.TTS_SAMPLE_RATE,
                    })
                    await self.send_pcm_stream(pcm)
                    await self.send_json({"type": "speech_end"})
                    self.add_log("assistant", msg, {"stt_ms": stt_ms, "total_ms": int((time.perf_counter() - t_start) * 1000)})
                    return

                # 対話型「顔登録モード」中の音声キャンセル / 新規開始トリガー
                if self.face_reg_active and any(k in transcript for k in ("やめ", "キャンセル", "中止", "おわり", "終了", "閉じる")):
                    self.face_reg_active = False
                    await self.sync_camera_mode()
                    await self.send_json({"type": "face_reg_ui", "active": False, "face_ok": False, "text": ""})
                    cmsg = "顔登録をやめたよ！またいつでも言ってね！"
                    cpcm = await asyncio.to_thread(tts.synthesize_pcm16, cmsg, False)
                    if cpcm:
                        await self.send_json({
                            "type": "speech_start", "text": cmsg, "emotion": "normal", "mood": "normal",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": int(len(cpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                        })
                        await self.send_pcm_stream(cpcm)
                        await self.send_json({"type": "speech_end"})
                    return

                reg_target = _parse_face_reg_trigger(transcript)
                if reg_target:
                    if self.games.is_active():
                        self.games.reset()
                        await self.send_json({"type": "janken_ui", "active": False, "ui_mode": "none", "meebo_hand": "", "acchi_role": "", "result": ""})
                    self.face_reg_active = True
                    self.face_reg_name = reg_target
                    self._face_reg_last_ui = (False, "顔を枠にうつしてね")
                    self._face_reg_last_ui_ts = time.time()
                    await self.send_json({"type": "servo_cmd", "action": "center", "ms": 380})
                    await self.sync_camera_mode()
                    await self.send_json({
                        "type": "face_reg_ui",
                        "active": True,
                        "face_ok": False,
                        "text": f"{reg_target}の顔登録",
                    })
                    rmsg = f"いいよ！{reg_target}の顔を登録するね。画面のプレビューを見ながら、顔が映ったら「とうろく」ボタンを押してね！"
                    rpcm = await asyncio.to_thread(tts.synthesize_pcm16, rmsg, False)
                    if rpcm:
                        await self.send_json({
                            "type": "speech_start", "text": rmsg, "emotion": "happy", "mood": "happy",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": int(len(rpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                        })
                        await self.send_pcm_stream(rpcm)
                        await self.send_json({"type": "speech_end"})
                    self.add_log("assistant", rmsg, {"stt_ms": stt_ms, "face_reg_mode": reg_target})
                    return

                # 動き・首振りコマンド (「上に動いて」「上を見続けて」「元に戻って」「解除」「あたり見渡して」等)
                servo_cmd = (
                    None
                    if self.games.active_game == "acchi"
                    else _parse_servo_command(transcript, is_locked=self._servo_pose_locked)
                )
                if servo_cmd:
                    s_act, s_reply, s_auto_ret, s_lock = servo_cmd
                    self.cancel_servo_auto_return()
                    self._servo_pose_locked = s_lock
                    if s_act == "lock_current":
                        self._servo_manual_until = time.time() + 1.0
                    else:
                        hold_sec = 7.0 if s_act == "look_around" else (s_auto_ret + 2.0 if s_auto_ret > 0 else 5.0)
                        self._servo_manual_until = time.time() + hold_sec
                        self._track_centered = (s_act in ("center", "look_around", "nod", "shake"))
                        await self.send_json({"type": "servo_cmd", "action": s_act})
                    if s_auto_ret > 0 and not s_lock:
                        self.schedule_servo_auto_return(s_auto_ret)
                    spcm = await asyncio.to_thread(tts.synthesize_pcm16, s_reply, False)
                    if spcm:
                        await self.send_json({
                            "type": "speech_start", "text": s_reply, "emotion": "happy", "mood": "happy",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": int(len(spcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                        })
                        await self.send_pcm_stream(spcm)
                        await self.send_json({"type": "speech_end"})
                    total_ms = int((time.perf_counter() - t_start) * 1000)
                    self.add_log(
                        "assistant",
                        s_reply,
                        {"stt_ms": stt_ms, "total_ms": total_ms, "servo_action": s_act, "servo_locked": s_lock},
                    )
                    asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                    asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", s_reply))
                    return

                # リアルタイム視覚質問 (「これ何？」「今何が見える？」「見て見て」等)
                # mood_scene (gemma3:12b) より先に実行して VRAM 追い出しによる 34秒遅延を完全回避!
                # さらに VLM 推論中は 4秒おきに thinking キープアライブを送り、ノーマル顔へ戻ってから急に喋り出す現象を根絶!
                if is_vision_question(transcript):
                    if self.games.is_active():
                        self.games.reset()
                        await self.sync_camera_mode()
                        await self.send_json({"type": "janken_ui", "active": False, "ui_mode": "none", "meebo_hand": "", "acchi_role": "", "result": ""})
                    vis_cue_pcm = await asyncio.to_thread(tts.synthesize_pcm16, "カメラで見て考えてるよ！", True)
                    vis_cue_dur = (len(vis_cue_pcm) / (config.TTS_SAMPLE_RATE * 2)) if vis_cue_pcm else 0.0
                    await self.send_json({
                        "type": "status",
                        "state": "thinking",
                        "text": "カメラで見てるよ...",
                    })
                    snap_jpg = await self.request_fresh_camera_jpeg(timeout=0.95)
                    face_sum = self.face_rec.get_visual_face_summary()
                    vis_task = asyncio.create_task(asyncio.to_thread(
                        vision_engine.describe_camera_view,
                        snap_jpg or b"",
                        transcript,
                        active_user,
                        face_sum,
                    ))
                    vis_cue_t0 = time.perf_counter()
                    if vis_cue_pcm:
                        await self.send_json({
                            "type": "status",
                            "state": "thinking",
                            "text": "カメラで見てるよ...",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                        })
                        await self.send_pcm_stream(vis_cue_pcm)
                        await self.send_json({"type": "web_search_audio_end"})
                    try:
                        while not vis_task.done():
                            done, _ = await asyncio.wait({vis_task}, timeout=4.0)
                            if not done:
                                await self.send_json({"type": "status", "state": "thinking", "text": "カメラで見てるよ..."})
                        vis_reply = vis_task.result()
                    except asyncio.CancelledError:
                        vis_task.cancel()
                        raise
                    rem_vcue = (vis_cue_dur + 0.10) - (time.perf_counter() - vis_cue_t0)
                    if rem_vcue > 0.05:
                        await asyncio.sleep(min(rem_vcue, 1.8))
                    vpcm = await asyncio.to_thread(tts.synthesize_pcm16, vis_reply, False)
                    if vpcm:
                        vdur_ms = int(len(vpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        await self.send_json({
                            "type": "speech_start",
                            "text": vis_reply,
                            "emotion": "happy",
                            "mood": "happy",
                            "scene": "none",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": vdur_ms,
                        })
                        await self.send_pcm_stream(vpcm)
                        await self.send_json({"type": "speech_end"})
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", vis_reply, {"stt_ms": stt_ms, "total_ms": total_ms, "vision": True})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", vis_reply))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, vis_reply, active_user))
                        return

                # 会話内容から気分(Mood)を更新し、文脈に応じたイベント・天気・時間帯演出(Scene)を判定
                # (明日・明後日や特定都市の天気を聞かれた場合も、その予報天気のアニメーションを正確に連動!)
                query_weather = await asyncio.to_thread(context_info.get_weather_for_query, transcript)
                ms_res = mood_scene.analyze_user_turn(transcript, current_weather=query_weather)
                cur_mood = ms_res["mood"]
                display_mood = ms_res.get("display_mood", "normal")
                cur_scene = ms_res["scene"]
                should_whistle = ms_res["should_whistle"]

                # 「口笛吹いて！」リクエスト → 本物口笛メロディ＋口笛アニメーション
                if singer.is_whistle_request(transcript):
                    wpcm = await asyncio.to_thread(singer.synthesize_whistle_pcm16)
                    await self.send_json({
                        "type": "speech_start",
                        "text": "♪ふぃーふぃー♪",
                        "emotion": "happy",
                        "mood": "whistle",
                        "scene": cur_scene,
                        "sample_rate": config.TTS_SAMPLE_RATE,
                        "duration_ms": int(len(wpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000),
                    })
                    await self.send_pcm_stream(wpcm)
                    await self.send_json({"type": "speech_end"})
                    self.add_log("assistant", "♪ふぃーふぃー♪", {"stt_ms": stt_ms, "mood": "whistle"})
                    return

                # 「歌って！」無茶ぶり → VOICEVOX 厳密ビート＆音階歌唱モード（本家童謡 + SixTONES等全アーティスト対応）
                if singer.is_sing_request(transcript):
                    self.games.reset()
                    await self.send_json({"type": "status", "state": "thinking", "text": "うたうよ!"})
                    song_text, song_pcm = await asyncio.to_thread(
                        singer.sing, transcript, llm.compose_song_score, active_user
                    )
                    if song_pcm:
                        song_dur_ms = int(len(song_pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        if singer.is_last_song_christmas():
                            song_scene = "christmas"
                        elif singer.is_last_song_birthday():
                            song_scene = "birthday"
                        else:
                            song_scene = cur_scene
                        await self.send_json({
                            "type": "speech_start",
                            "text": song_text,
                            "emotion": "happy",
                            "mood": "happy",
                            "scene": song_scene,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": song_dur_ms,
                        })
                        await self.send_pcm_stream(song_pcm)
                        await self.send_json({"type": "speech_end"})
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", song_text, {"stt_ms": stt_ms, "total_ms": total_ms})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", song_text))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, song_text, active_user))
                        return

                # 確定判定ミニゲーム (じゃんけん / あっち向いてホイ / しりとり)
                async def _kana_lookup(word: str) -> str:
                    return await asyncio.to_thread(tts.get_kana, word)

                was_janken_ui = self.games.is_janken_ui_active()
                was_ui_mode = self.games.get_ui_mode()
                game_res = await self.games.handle_turn(transcript, user_name=active_user, reading_fn=_kana_lookup)
                now_janken_ui = self.games.is_janken_ui_active()
                now_ui_mode = self.games.get_ui_mode()
                if now_janken_ui and not was_janken_ui:
                    # じゃんけん・あっち向いてホイ開始時は姿勢固定を解除しホームポジションへ戻す
                    self._servo_pose_locked = False
                    if self._servo_return_task and not self._servo_return_task.done():
                        self._servo_return_task.cancel()
                        self._servo_return_task = None
                await self.sync_camera_mode()
                if now_janken_ui != was_janken_ui or now_ui_mode != was_ui_mode or game_res.meebo_hand:
                    await self.send_json({
                        "type": "janken_ui",
                        "active": now_janken_ui,
                        "ui_mode": now_ui_mode,
                        "meebo_hand": game_res.meebo_hand,
                        "acchi_role": game_res.acchi_role,
                        "result": game_res.janken_result,
                    })
                if game_res.handled:
                    gpcm = await asyncio.to_thread(tts.synthesize_pcm16, game_res.reply, False)
                    if gpcm:
                        gdur_ms = int(len(gpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        gpayload = {
                            "type": "speech_start",
                            "text": game_res.reply,
                            "emotion": game_res.emotion,
                            "mood": game_res.mood,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": gdur_ms,
                        }
                        if game_res.scene:
                            gpayload["scene"] = game_res.scene
                        elif cur_scene != "none":
                            gpayload["scene"] = cur_scene
                        await self.send_json(gpayload)
                        await self.send_pcm_stream(gpcm)
                        await self.send_json({"type": "speech_end"})
                        vision_engine.reset_round_cooldown()
                        if now_janken_ui:
                            await self.send_json({
                                "type": "janken_ui",
                                "active": True,
                                "ui_mode": now_ui_mode,
                                "meebo_hand": "",
                                "acchi_role": "",
                                "result": "",
                            })
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", game_res.reply, {"stt_ms": stt_ms, "total_ms": total_ms, "game": self.games.active_game or "done"})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", game_res.reply))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, game_res.reply, active_user))
                        return

                # 高堅牢タイマー・ストップウォッチ・時報・アラーム・ボイスリマインダー (0ms確定実行＋SQLite WAL＋CoreS3 NVS同期)
                sched_res = await asyncio.to_thread(
                    scheduler.handle_voice_command, transcript, active_user
                )
                if sched_res.handled:
                    if sched_res.sync_needed:
                        await self.push_schedule_sync()
                    spcm = await asyncio.to_thread(tts.synthesize_pcm16, sched_res.reply, False)
                    if spcm:
                        sdur_ms = int(len(spcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        await self.send_json({
                            "type": "speech_start",
                            "text": sched_res.reply,
                            "emotion": sched_res.mood,
                            "mood": sched_res.mood,
                            "scene": sched_res.scene if sched_res.scene != "none" else cur_scene,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": sdur_ms,
                        })
                        await self.send_pcm_stream(spcm)
                        await self.send_json({"type": "speech_end"})
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", sched_res.reply, {"stt_ms": stt_ms, "total_ms": total_ms, "scheduler": sched_res.action})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", sched_res.reply))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, sched_res.reply, active_user))
                        return

                # 音声指示による「覚えておくべき記憶（スプレッドシート 記憶メモ）」の追加・修正・削除
                memo_res = await asyncio.to_thread(
                    voice_memo.handle_voice_memo, transcript, sheets_memory, active_user
                )
                if memo_res.handled:
                    mpcm = await asyncio.to_thread(tts.synthesize_pcm16, memo_res.reply, False)
                    if mpcm:
                        mdur_ms = int(len(mpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        await self.send_json({
                            "type": "speech_start",
                            "text": memo_res.reply,
                            "emotion": memo_res.mood,
                            "mood": memo_res.mood,
                            "scene": cur_scene,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": mdur_ms,
                        })
                        await self.send_pcm_stream(mpcm)
                        await self.send_json({"type": "speech_end"})
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", memo_res.reply, {"stt_ms": stt_ms, "total_ms": total_ms, "memo_op": memo_res.op})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", memo_res.reply))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, memo_res.reply, active_user))
                        return

                # 直接的な日時・曜日質問（「明日の曜日は？」「今日何日？」「今何時？」等）は 0ms・曜日計算ミスゼロで確定応答
                direct_dt = context_info.build_direct_datetime_reply(transcript)
                if direct_dt:
                    dpcm = await asyncio.to_thread(tts.synthesize_pcm16, direct_dt, False)
                    if dpcm:
                        ddur_ms = int(len(dpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        await self.send_json({
                            "type": "speech_start",
                            "text": direct_dt,
                            "emotion": "normal",
                            "mood": display_mood,
                            "scene": cur_scene,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": ddur_ms,
                        })
                        await self.send_pcm_stream(dpcm)
                        await self.send_json({"type": "speech_end"})
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", direct_dt, {"stt_ms": stt_ms, "total_ms": total_ms, "direct_datetime": True})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", direct_dt))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, direct_dt, active_user))
                        return

                # 直接的な天気質問（「明日の天気は？」「今の天気は？」等）は Open-Meteo 実データから 0ms・誤読ゼロで回答
                # （今日と明日の取り違えを完全に防ぎ、アニメーションとも100%一致させる）
                direct_weather = context_info.build_direct_weather_reply(transcript, query_weather)
                if direct_weather:
                    wpcm = await asyncio.to_thread(tts.synthesize_pcm16, direct_weather, False)
                    if wpcm:
                        wdur_ms = int(len(wpcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)
                        await self.send_json({
                            "type": "speech_start",
                            "text": direct_weather,
                            "emotion": "normal",
                            "mood": display_mood,
                            "scene": cur_scene,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": wdur_ms,
                        })
                        await self.send_pcm_stream(wpcm)
                        await self.send_json({"type": "speech_end"})
                        total_ms = int((time.perf_counter() - t_start) * 1000)
                        self.add_log("assistant", direct_weather, {"stt_ms": stt_ms, "total_ms": total_ms, "direct_weather": True})
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                        asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", direct_weather))
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, direct_weather, active_user))
                        return

                await self.send_json({"type": "status", "state": "thinking", "text": "考え中..."})

                # 記憶・名前・誕生日・記念日の質問時はスプレッドシート最新編集を即時反映 (3秒以上経過時のみ同期)
                if sheets_memory.webapp_url and any(
                    k in transcript for k in ("名前", "なまえ", "誕生日", "記念日", "弟", "彼女", "彼氏", "家族", "覚えて", "誰", "いつ")
                ):
                    if (time.time() - sheets_memory.last_sync_ts) >= 3.0:
                        await asyncio.to_thread(sheets_memory.sync_from_sheet)

                # 短期記憶 + スプレッドシート確定記憶メモを明確分離 (最新記憶メモと矛盾する古い履歴は自動除外)
                recent = sheets_memory.filter_stale_messages(memory.get_recent(db, session_id, n=6))
                pinned_memos, sheet_past, sheet_recent = sheets_memory.build_split_context(
                    transcript, max_recent=8, max_related=4
                )
                past = list(sheet_past)
                if sheet_recent and len(recent) < 4:
                    # セッション起動直後でもスプレッドシートの直近会話を文脈として引き継ぐ
                    recent = sheet_recent[-6:] + recent
                if config.LONG_TERM_MEMORY_ENABLED:
                    try:
                        chroma_past = await asyncio.wait_for(
                            asyncio.to_thread(memory.search_memory, transcript, 3),
                            timeout=0.35,
                        )
                        for p in sheets_memory.filter_stale_texts(chroma_past):
                            if p not in past:
                                past.append(p)
                    except asyncio.TimeoutError:
                        log.debug("ChromaDB search timed out (>350ms), skipped for low latency")

                # リアルタイム情報（現在日時・天気・バッテリー・Wi-Fi SSID・気分 等）を構築
                live_ctx = (
                    await asyncio.to_thread(context_info.build_live_context_prompt, transcript)
                    + "\n"
                    + mood_scene.build_mood_prompt()
                )

                # 知らない情報・映画公開情報・最新ニュースなどは「インターネットで調べてみるね！」と一言伝えて
                # 専用アニメーションを表示しつつ、裏で並列ネット検索を実行してコンテキストに注入する
                ws_mode = web_search.should_search(transcript, recent)
                if ws_mode:
                    search_task = asyncio.create_task(
                        asyncio.to_thread(web_search.search_for_context, transcript, recent)
                    )
                    cue_text = (
                        "インターネットで詳しく調べてみるね！"
                        if ws_mode == "news_detail"
                        else "インターネットで調べてみるね！"
                    )
                    cue_pcm = await asyncio.to_thread(tts.synthesize_pcm16, cue_text, True)
                    cue_t0 = time.perf_counter()
                    cue_dur_s = (len(cue_pcm) / (config.TTS_SAMPLE_RATE * 2)) if cue_pcm else 0.0
                    ws_label = (
                        "ニュース調査中..."
                        if ws_mode == "news_detail"
                        else ("おすすめ検索中..." if ws_mode == "recommend" else "ネットで検索中...")
                    )
                    await self.send_json({
                        "type": "web_search",
                        "text": ws_label,
                        "sample_rate": config.TTS_SAMPLE_RATE,
                    })
                    if cue_pcm:
                        await self.send_pcm_stream(cue_pcm)
                        await self.send_json({"type": "web_search_audio_end"})
                    try:
                        web_ctx = await asyncio.wait_for(
                            search_task,
                            timeout=5.2 if ws_mode == "news_detail" else 3.8,
                        )
                        if web_ctx:
                            live_ctx = live_ctx + "\n\n" + web_ctx
                    except asyncio.TimeoutError:
                        log.warning("Web search timed out, proceeding with local context")
                    except Exception as e:
                        log.warning(f"Web search failed: {e}")
                    # キャッシュヒット等で検索が超高速完了しても「調べてみるね！」が途中で切れないよう保護
                    rem_cue = (cue_dur_s + 0.12) - (time.perf_counter() - cue_t0)
                    if rem_cue > 0.05:
                        await asyncio.sleep(min(rem_cue, 2.2))

                # LLM ストリーミング + 文ごとの即 TTS 合成パイプライン
                t_llm = time.perf_counter()
                sentence_q: asyncio.Queue[Optional[str]] = asyncio.Queue()
                loop = asyncio.get_running_loop()

                def _llm_producer():
                    try:
                        for sent in llm.generate_stream(
                            transcript,
                            past,
                            recent,
                            live_context=live_ctx,
                            user_name=active_user,
                            pinned_memos=pinned_memos,
                        ):
                            loop.call_soon_threadsafe(sentence_q.put_nowait, sent)
                    except Exception as e:
                        log.error(f"LLM stream error: {e}")
                    finally:
                        loop.call_soon_threadsafe(sentence_q.put_nowait, None)

                llm_task = asyncio.create_task(asyncio.to_thread(_llm_producer))

                # 聞き終わった後、通常 LLM 思考中に「うーん、ちょっと考えてるよ！」等の短い相槌ボイスを並列再生
                # (Web検索時は既に「インターネットで調べてみるね！」を再生済みなのでスキップ)
                think_cue_t0: Optional[float] = None
                think_cue_dur: float = 0.0
                if not ws_mode:
                    tcue_text = random.choice(tts.THINKING_CUES)
                    tcue_pcm = await asyncio.to_thread(tts.synthesize_pcm16, tcue_text, True)
                    if tcue_pcm:
                        think_cue_t0 = time.perf_counter()
                        think_cue_dur = len(tcue_pcm) / (config.TTS_SAMPLE_RATE * 2)
                        await self.send_json({
                            "type": "status",
                            "state": "thinking",
                            "text": "考え中...",
                            "sample_rate": config.TTS_SAMPLE_RATE,
                        })
                        await self.send_pcm_stream(tcue_pcm)
                        await self.send_json({"type": "web_search_audio_end"})

                full_reply_parts: list[str] = []
                first_audio_ms: Optional[int] = None
                tts_total_ms = 0
                audio_total_ms = 0
                started_speech = False

                while True:
                    sent = await sentence_q.get()
                    if sent is None:
                        break
                    full_reply_parts.append(sent)
                    t_tts = time.perf_counter()
                    pcm = await asyncio.to_thread(tts.synthesize_pcm16, sent, False)
                    tts_total_ms += int((time.perf_counter() - t_tts) * 1000)

                    if not pcm:
                        continue
                    audio_total_ms += int(len(pcm) / (config.TTS_SAMPLE_RATE * 2) * 1000)

                    if not started_speech:
                        # 思考中ボイスが途中でブツ切りにならないよう残り時間だけ待ってから本回答へ移行
                        if think_cue_t0 is not None:
                            rem_tcue = (think_cue_dur + 0.12) - (time.perf_counter() - think_cue_t0)
                            if rem_tcue > 0.05:
                                await asyncio.sleep(min(rem_tcue, 2.0))
                            think_cue_t0 = None
                        started_speech = True
                        first_audio_ms = int((time.perf_counter() - t_start) * 1000)
                        if cur_scene == "none":
                            cur_scene = mood_scene.detect_scene(sent, current_weather=query_weather)
                        emotion = "happy" if (display_mood == "happy" or "おかえり" in sent or "うれし" in sent or "ありがと" in sent) else "normal"
                        await self.send_json({
                            "type": "speech_start",
                            "text": sent,
                            "emotion": emotion,
                            "mood": display_mood,
                            "scene": cur_scene,
                            "sample_rate": config.TTS_SAMPLE_RATE,
                            "duration_ms": audio_total_ms,
                        })
                    else:
                        # 2文目以降のテキスト＆累積再生時間を吹き出しへ同期更新
                        await self.send_json({
                            "type": "speech_text",
                            "text": "".join(full_reply_parts),
                            "duration_ms": audio_total_ms,
                        })

                    await self.send_pcm_stream(pcm)

                await llm_task
                full_reply = "".join(full_reply_parts).strip()

                if started_speech:
                    # 超ごきげん時は会話の後にルンルン口笛を吹く！
                    if should_whistle and cur_mood == "happy":
                        wpcm = await asyncio.to_thread(singer.synthesize_whistle_pcm16)
                        await self.send_json({"type": "expression", "mood": "whistle", "duration_ms": 2000})
                        await self.send_pcm_stream(b"\x00\x00" * int(config.TTS_SAMPLE_RATE * 0.12) + wpcm)
                    await self.send_json({"type": "speech_end"})
                else:
                    await self.send_json({"type": "status", "state": "idle", "text": ""})

                total_ms = int((time.perf_counter() - t_start) * 1000)
                llm_ms = int((time.perf_counter() - t_llm) * 1000) - tts_total_ms
                log.info(
                    f"Reply: {full_reply!r} | stt={stt_ms}ms first_audio={first_audio_ms}ms "
                    f"tts={tts_total_ms}ms total={total_ms}ms"
                )
                if full_reply:
                    self.add_log("assistant", full_reply, {
                        "stt_ms": stt_ms,
                        "first_audio_ms": first_audio_ms,
                        "tts_ms": tts_total_ms,
                        "total_ms": total_ms,
                    })
                    # 記憶保存は完全に非同期バックグラウンドで実行 (SQLite + ChromaDB + Googleスプレッドシート)
                    asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "user", transcript))
                    asyncio.create_task(asyncio.to_thread(memory.save_message, db, session_id, "assistant", full_reply))
                    asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, transcript, full_reply, active_user))

            except asyncio.CancelledError:
                log.info("Pipeline cancelled (barge-in)")
                await self.send_json({"type": "speech_end"})
                raise
            except Exception as e:
                log.exception(f"Pipeline error: {e}")
                await self.send_json({"type": "error", "message": "サーバーエラーだよ"})
            finally:
                self.is_busy = False
                self.last_speak_end_ts = time.time()
                self.vad.reset()

        self.speaking_task = asyncio.create_task(_pipeline())


hub = MeeboHub()
db = memory.init_db()
session_id = memory.new_session(db)
log.info(f"Started session_id={session_id}")


def _apply_sheets_settings(settings: dict):
    """スプレッドシート「設定」シートの値をライブ反映する。"""
    if not settings:
        return
    try:
        if "デフォルト呼び名" in settings and str(settings["デフォルト呼び名"]).strip():
            config.USER_NAME = str(settings["デフォルト呼び名"]).strip()
        if "ロボット名" in settings and str(settings["ロボット名"]).strip():
            config.ROBOT_NAME = str(settings["ロボット名"]).strip()
        if "VAD_人声確率閾値" in settings and settings["VAD_人声確率閾値"] != "":
            hub.vad.prob_start = max(0.30, min(0.90, float(settings["VAD_人声確率閾値"])))
        if "VAD_最小音量RMS" in settings and settings["VAD_最小音量RMS"] != "":
            hub.vad.min_speech_rms = max(0.004, min(0.10, float(settings["VAD_最小音量RMS"])))
        if "顔認識_類似度閾値" in settings and settings["顔認識_類似度閾値"] != "":
            hub.face_rec.threshold = max(0.20, min(0.80, float(settings["顔認識_類似度閾値"])))
        if "顔認識_不在判定秒" in settings and settings["顔認識_不在判定秒"] != "":
            hub.face_rec.absence_sec = max(5.0, min(3600.0, float(settings["顔認識_不在判定秒"])))
        if "顔認識_連続確定フレーム" in settings and settings["顔認識_連続確定フレーム"] != "":
            hub.face_rec.confirm_frames = max(1, min(5, int(float(settings["顔認識_連続確定フレーム"]))))
        if "声紋識別_類似度閾値" in settings and settings["声紋識別_類似度閾値"] != "":
            voice_id.threshold = max(0.35, min(0.85, float(settings["声紋識別_類似度閾値"])))
        if "音声認識_自動補完修正" in settings:
            v = str(settings["音声認識_自動補完修正"]).strip().upper()
            hub.auto_repair_stt = v not in ("OFF", "FALSE", "0", "無効")
        if "天気_都市名" in settings:
            context_info.set_city_override(str(settings["天気_都市名"] or ""))
    except Exception as e:
        log.warning(f"Failed applying sheet settings: {e}")


def _build_sheets_status_rows() -> list[tuple[str, str]]:
    """スプレッドシート「ステータス」シートへ書き出す一覧を生成する。"""
    tel = context_info.get_telemetry()
    w = context_info.get_weather()
    ms = mood_scene.get_status()
    vid = voice_id.get_status()
    fr = hub.face_rec.latest_result or {}

    if tel and tel.get("battery_present") and tel.get("battery_pct") is not None and tel.get("battery_pct") >= 0:
        st = "充電中" if tel.get("charging") else ("満充電" if tel.get("charge_done") and tel.get("vbus") else ("USB接続" if tel.get("vbus") else "駆動中"))
        bat_str = f"{tel['battery_pct']}% ({st} / {tel.get('battery_mv', 0)/1000:.2f}V)"
    elif tel and tel.get("vbus"):
        bat_str = "USB給電中 (バッテリー未検出)"
    else:
        bat_str = "未接続"

    wifi_str = (
        f"{tel.get('ssid', '未接続')} (電波 {tel.get('rssi', 0)}dBm / {tel.get('mode', 'LAN')} / IP {tel.get('ip', '-')})"
        if tel else "未接続"
    )
    vol_str = f"音量 {tel.get('volume', '-')}% / 自動聞き取り {'ON' if tel.get('handsfree') else 'OFF'}" if tel else "-"

    if w and w.get("place"):
        td = w.get("today") or {}
        w_str = f"{w['place']}: {w.get('current_weather')} {w.get('temp_c')}℃ (最高{td.get('temp_max')}℃/最低{td.get('temp_min')}℃ 降水{td.get('precip_prob')}%)"
    else:
        w_str = "取得中..."

    v_profs = ", ".join(f"{k}({n})" for k, n in (vid.get("profiles") or {}).items()) or "未登録"
    f_profs = ", ".join(f"{k}({n})" for k, n in hub.face_rec.list_registered().items()) or "未登録"
    lr = vid.get("last_result") or {}
    speaker_str = f"{lr.get('speaker', config.USER_NAME)} (score: {lr.get('score', 0)})"

    return [
        ("CoreS3 接続状態", ("おやすみ中 💤" if hub.sleeping else "接続中") if hub.ws is not None else "未接続"),
        ("バッテリー残量", bat_str),
        ("Wi-Fi 接続", wifi_str),
        ("本体設定", vol_str),
        ("現在の天気", w_str),
        ("現在の気分", f"{ms['mood']} (スコア {ms['score']} / {ms['reason']})"),
        ("イベント演出シーン", ms["scene"]),
        ("最新の話者 (声紋)", speaker_str),
        ("登録済み声紋", v_profs),
        ("顔認識状態", f"{fr.get('recognized_name') or 'なし'} / {'在席中' if fr.get('present') else '不在'} (登録: {f_profs})"),
        ("VAD 感度 / 音声補完", f"人声確率 {hub.vad.prob_start} / 最小RMS {hub.vad.min_speech_rms} / 自動補完 {'ON' if hub.auto_repair_stt else 'OFF'}"),
        ("STT / LLM / TTS", f"{stt.get_status()['engine']} / {config.LLM_MODEL} / {tts.get_active_voicevox_url()}"),
        ("お出かけ管理URL", tunnel.get_remote_dashboard_url() or "待機中"),
    ]


async def _execute_sheets_commands(commands: list[dict]):
    """スプレッドシート「リモコン」シートの待機中コマンドを順番に実行して結果を書き戻す。"""
    if not commands:
        return
    results = []
    for c in commands:
        row = c.get("row")
        cmd = str(c.get("command") or "").strip()
        param = str(c.get("param") or "").strip()
        ok = True
        msg = "実行完了"
        try:
            if cmd in ("発話テスト", "speak"):
                if hub.ws and param:
                    await hub.speak_text(param, emotion="happy", mood="happy", role="system")
                    msg = f"発話: {param[:20]}"
                else:
                    ok, msg = False, "CoreS3 未接続または空文字"
            elif cmd in ("気分変更", "mood"):
                if param == "whistle":
                    if hub.ws:
                        await hub.play_whistle("sheets")
                        msg = "口笛再生"
                    else:
                        ok, msg = False, "CoreS3 未接続"
                else:
                    mood_scene.set_manual(mood=param)
                    if hub.ws:
                        await hub.send_json({"type": "expression", "mood": param, "duration_ms": 20000})
                    msg = f"気分={param}"
            elif cmd in ("イベント演出", "scene"):
                mood_scene.set_manual(scene=param)
                if hub.ws:
                    await hub.send_json({"type": "expression", "scene": param, "duration_ms": 13000})
                msg = f"演出={param}"
            elif cmd in ("声紋登録", "register_voice"):
                res = await asyncio.to_thread(voice_id.register_speaker, param or config.USER_NAME)
                ok = bool(res.get("ok"))
                msg = f"登録({res.get('name')} {res.get('count')}件)" if ok else str(res.get("error"))
                if ok and hub.ws:
                    await hub.speak_text(f"{res['name']}の声、覚えたよ！", emotion="happy", mood="happy", role="system")
            elif cmd in ("顔登録", "register_face"):
                res = await asyncio.to_thread(hub.face_rec.register_face, None, param or config.USER_NAME)
                ok = bool(res.get("ok"))
                msg = f"顔登録({res.get('count')}枚)" if ok else str(res.get("error"))
                if ok and hub.ws:
                    await hub.speak_text(f"{param or config.USER_NAME}の顔、覚えたよ！", emotion="happy", mood="happy", role="system")
            elif cmd in ("おやすみモード", "sleep"):
                want_sleep = param.upper() in ("ON", "TRUE", "1", "有効", "開始", "")
                hub.sleeping = want_sleep
                if hub.ws:
                    await hub.send_json({"type": "sleep", "sleeping": want_sleep})
                    if not want_sleep:
                        await hub.speak_text("ふぁ〜、よく寝たよ！おはよう！", emotion="happy", mood="happy", role="system")
                msg = "おやすみON" if want_sleep else "おやすみ解除"
            elif cmd in ("おかえりテスト", "reset_presence"):
                hub.face_rec.reset_presence()
                msg = "不在状態にリセット"
            else:
                ok, msg = False, f"不明なコマンド: {cmd}"
        except Exception as e:
            ok, msg = False, str(e)
        log.info(f"Sheets remote command row={row} {cmd}({param}) -> ok={ok} ({msg})")
        results.append({"row": row, "ok": ok, "message": msg})
    await asyncio.to_thread(sheets_memory.ack_commands, results)


@asynccontextmanager
async def lifespan(app):
    log.info(f"Initializing STT: {stt.get_status()['engine']} (offline_fallback={config.STT_FALLBACK_WHISPER})...")
    stt.transcribe_pcm16(_make_silent_pcm(1.0), 16000)
    log.info(f"Warming up LLM ({config.LLM_MODEL})...")
    try:
        llm.generate("テスト", [], [])
    except Exception as e:
        log.warning(f"LLM warmup warning: {e}")
    vision_engine.warmup_vlm_async()
    log.info("Warming up VOICEVOX...")
    tts.warmup()
    log.info("Fetching initial weather...")
    await asyncio.to_thread(context_info.refresh_weather)
    if sheets_memory.webapp_url:
        log.info("Syncing Google Sheets control center...")
        res = await asyncio.to_thread(sheets_memory.sync_from_sheet)
        if res.get("ok"):
            _apply_sheets_settings(sheets_memory.get_settings())
            stt.set_dynamic_corrections(sheets_memory.get_corrections())
            singer.set_custom_songs(sheets_memory.get_songs())
            await asyncio.to_thread(sheets_memory.push_status, _build_sheets_status_rows(), True)

    async def _periodic_sheets_sync():
        while True:
            await asyncio.sleep(10)
            if sheets_memory.webapp_url and not hub.is_busy:
                res = await asyncio.to_thread(sheets_memory.sync_from_sheet)
                if res.get("ok"):
                    _apply_sheets_settings(sheets_memory.get_settings())
                    stt.set_dynamic_corrections(sheets_memory.get_corrections())
                    singer.set_custom_songs(sheets_memory.get_songs())
                    cmds = sheets_memory.pop_pending_commands()
                    if cmds:
                        await _execute_sheets_commands(cmds)
                    await asyncio.to_thread(sheets_memory.push_status, _build_sheets_status_rows(), False)

    async def _periodic_weather_sync():
        while True:
            await asyncio.sleep(900)
            await asyncio.to_thread(context_info.refresh_weather, True)

    async def _scheduler_loop():
        """0.5秒周期の独立スケジューラ監視ループ（例外隔離・未配信リトライ・時報対応）。"""
        while True:
            try:
                await asyncio.sleep(0.5)
                if not hub.ws:
                    continue
                now_ts = int(time.time())
                due_jobs = await asyncio.to_thread(scheduler.get_due_jobs, now_ts)
                for job in due_jobs:
                    if not hub.ws:
                        break
                    who = (voice_id.last_result or {}).get("speaker") or config.USER_NAME
                    msg = scheduler.build_announcement_text(job, user_name=who)
                    ok = await hub.deliver_scheduled_announcement(
                        msg, chime_kind=job.get("kind", "alarm"), job_id=int(job["id"])
                    )
                    if ok:
                        await asyncio.to_thread(scheduler.mark_job_delivered, int(job["id"]), int(time.time()))
                        await hub.push_schedule_sync()
                    else:
                        # 送信失敗・切断時は pending のまま残して再接続時に確実にキャッチアップ
                        break

                hourly = await asyncio.to_thread(scheduler.check_hourly_chime, now_ts, hub.sleeping)
                if hourly and hub.ws:
                    chime_key, chime_msg = hourly
                    ok = await hub.deliver_scheduled_announcement(chime_msg, chime_kind="hourly")
                    if ok:
                        await asyncio.to_thread(scheduler.mark_hourly_chime_delivered, chime_key)
            except asyncio.CancelledError:
                raise
            except Exception as e:
                log.exception(f"Scheduler loop error (isolated & continuing): {e}")
                await asyncio.sleep(1.0)

    sync_task = asyncio.create_task(_periodic_sheets_sync())
    weather_task = asyncio.create_task(_periodic_weather_sync())
    sched_task = asyncio.create_task(_scheduler_loop())
    log.info("Warmup complete — Meebo Realtime Server Ready!")
    yield
    sync_task.cancel()
    weather_task.cancel()
    sched_task.cancel()


app = FastAPI(lifespan=lifespan)
sec_guard = SecurityGuard()


def _get_cloud_ws_url() -> str:
    """24時間稼働クラウドサーバーの WSS URL (環境変数または .cloud_ws_url から取得)"""
    env_url = os.environ.get("MEEBO_CLOUD_WS_URL", "").strip()
    if env_url.startswith("wss://"):
        return env_url
    p = Path(__file__).parent / ".cloud_ws_url"
    if p.exists():
        val = p.read_text(encoding="utf-8").strip()
        if val.startswith("wss://"):
            return val
    return ""


@app.middleware("http")
async def remote_auth_middleware(request: Request, call_next):
    """自宅 LAN は許可し、外部アクセスには DDoS レート制限・ブルートフォース自動BAN・トークン認証・セキュリティヘッダーを適用する。"""
    client_host = request.client.host if request.client else None
    is_local = tunnel.is_local_request(request.headers, client_host)
    if is_local:
        resp = await call_next(request)
        apply_security_headers(resp.headers, is_https=False)
        return resp

    client_ip = get_client_ip(request.headers, client_host)
    allowed, reason = sec_guard.check_http_rate(client_ip)
    if not allowed:
        resp = JSONResponse({"detail": reason}, status_code=429)
        apply_security_headers(resp.headers, is_https=True)
        return resp

    q_tok = request.query_params.get("token")
    c_tok = request.cookies.get("meebo_token")
    h_tok = request.headers.get("x-meebo-token")
    if tunnel.verify_token(q_tok) or tunnel.verify_token(c_tok) or tunnel.verify_token(h_tok):
        sec_guard.record_auth_success(client_ip)
        resp = await call_next(request)
        apply_security_headers(resp.headers, is_https=True)
        if q_tok and tunnel.verify_token(q_tok):
            resp.set_cookie("meebo_token", q_tok, httponly=True, secure=True, samesite="lax", max_age=86400 * 7)
        return resp

    banned = sec_guard.record_auth_failure(client_ip)
    status_code = 429 if banned else 403
    resp = JSONResponse(
        {"detail": "Too many failed auth attempts (IP temporarily banned)" if banned else "Unauthorized (remote token required)"},
        status_code=status_code,
    )
    apply_security_headers(resp.headers, is_https=True)
    return resp


@app.get("/health")
def health():
    return {
        "status": "ok",
        "session_id": session_id,
        "core_s3_connected": hub.ws is not None,
        "voicevox_url": tts.get_active_voicevox_url(),
        "stt_engine": stt.get_status()["engine"],
        "llm_model": config.LLM_MODEL,
        "remote_base_url": tunnel.get_remote_base_url(),
        "cloud_ws_configured": bool(_get_cloud_ws_url()),
        "registered_faces": hub.face_rec.list_registered(),
        "security": sec_guard.get_stats(),
    }


@app.websocket("/ws/meebo")
async def ws_meebo(websocket: WebSocket):
    client_host = websocket.client.host if websocket.client else None
    is_local = tunnel.is_local_request(websocket.headers, client_host)
    client_ip = get_client_ip(websocket.headers, client_host)
    if not is_local:
        allowed, reason = sec_guard.check_ws_rate(client_ip)
        if not allowed:
            log.warning(f"Rate-limited/banned remote WebSocket from {client_ip}: {reason}")
            await websocket.close(code=4429)
            return
        tok = websocket.query_params.get("token") or websocket.headers.get("x-meebo-token")
        if not tunnel.verify_token(tok):
            sec_guard.record_auth_failure(client_ip)
            log.warning(f"Rejected unauthorized remote WebSocket from {client_ip}")
            await websocket.close(code=4403)
            return
        sec_guard.record_auth_success(client_ip)

    await websocket.accept()
    via = "LAN" if is_local else "REMOTE(WSS)"
    log.info(f"CoreS3 WebSocket connected via {via} from {client_ip}")
    hub.ws = websocket
    hub.connected_at = time.time()
    frame_limiter = WsFrameLimiter()
    audio_buf = bytearray()
    receiving_audio = False
    partial_task: asyncio.Task | None = None

    def stop_partial_stt():
        nonlocal partial_task
        if partial_task and not partial_task.done():
            partial_task.cancel()
        partial_task = None

    def start_partial_stt(get_pcm_fn):
        nonlocal partial_task
        stop_partial_stt()

        async def _loop():
            last_len = 0
            last_sent = ""
            try:
                # プリロール0.51秒分が既にあるため無駄な初期待機はせず即監視開始
                while True:
                    pcm_snap = get_pcm_fn()
                    if not pcm_snap:
                        break
                    # 0.75秒以上の音声が溜まり、前回から0.35秒以上の新規音声が増えたら即部分認識
                    if len(pcm_snap) >= 24000 and (len(pcm_snap) - last_len) >= 11200:
                        last_len = len(pcm_snap)
                        partial = await asyncio.to_thread(stt.transcribe_pcm16_partial, pcm_snap, 16000)
                        if not get_pcm_fn():
                            break
                        # 語が伸びていく自然な更新のみ送信（ノイズで短く後退するちらつきを防止）
                        if partial and partial != last_sent and len(partial) >= len(last_sent):
                            last_sent = partial
                            log.info(f"WS STT partial: {partial!r}")
                            await hub.send_json({
                                "type": "status",
                                "state": "listening",
                                "text": partial,
                                "partial": True,
                            })
                    await asyncio.sleep(0.15)
            except asyncio.CancelledError:
                pass
            except Exception as e:
                log.debug(f"Partial STT loop ended: {e}")

        partial_task = asyncio.create_task(_loop())

    try:
        welcome_msg = {
            "type": "welcome",
            "robot_name": config.ROBOT_NAME,
            "user_name": config.USER_NAME,
            "via": via,
            "unix_ts": int(time.time()),
            "registered_faces": sum(hub.face_rec.list_registered().values()),
        }
        remote_ws = tunnel.get_remote_ws_url()
        if remote_ws:
            welcome_msg["remote_ws_url"] = remote_ws
        cloud_ws = _get_cloud_ws_url()
        if cloud_ws:
            welcome_msg["cloud_ws_url"] = cloud_ws
        await hub.send_json(welcome_msg)
        # 接続・再接続時に最新のタイマー/アラーム/リマインダー/時報を CoreS3 NVS へ即時同期
        await hub.push_schedule_sync()

        while True:
            msg = await websocket.receive()
            if msg["type"] == "websocket.disconnect":
                break

            if "text" in msg and msg["text"] is not None:
                ok_f, f_err = frame_limiter.allow_frame(len(msg["text"].encode("utf-8")), is_binary=False)
                if not ok_f:
                    log.warning(f"WS text guard triggered ({client_ip}): {f_err}")
                    await websocket.close(code=1009)
                    break
                try:
                    data = json.loads(msg["text"])
                except Exception:
                    continue
                mtype = data.get("type")

                if mtype == "speech_start":
                    audio_buf.clear()
                    receiving_audio = True
                    await hub.cancel_speaking()
                    start_partial_stt(lambda: bytes(audio_buf) if receiving_audio else b"")

                elif mtype == "speech_end":
                    receiving_audio = False
                    stop_partial_stt()
                    pcm = bytes(audio_buf)
                    audio_buf.clear()
                    log.info(f"WS speech_end: {len(pcm)} bytes ({len(pcm)/32000:.2f}s)")
                    if len(pcm) >= 6400:  # 0.2s 以上
                        await hub.handle_user_audio(pcm, db, session_id)
                    else:
                        await hub.send_json({"type": "status", "state": "idle", "text": ""})

                elif mtype == "barge_in":
                    receiving_audio = False
                    stop_partial_stt()
                    audio_buf.clear()
                    await hub.cancel_speaking()
                    await hub.send_json({"type": "status", "state": "idle", "text": ""})

                elif mtype == "register_face":
                    name = data.get("name") or config.USER_NAME
                    reg = await asyncio.to_thread(hub.face_rec.register_face, None, name)
                    if reg.get("ok"):
                        reply = f"{name}の顔、覚えたよ！"
                        await hub.speak_text(reply, emotion="happy")
                    else:
                        await hub.speak_text("顔が見えなかったよ、もう一回試してね！", emotion="normal")

                elif mtype == "telemetry":
                    context_info.update_telemetry(data)
                    if "sleeping" in data:
                        hub.sleeping = bool(data.get("sleeping"))

                elif mtype == "schedule_offline_fired":
                    # CoreS3 がオフライン中にフェイルセーフ発火済みのジョブを重複発火しないよう確定
                    jid = data.get("id")
                    if isinstance(jid, int) and jid > 0:
                        await asyncio.to_thread(scheduler.mark_job_delivered, jid, int(time.time()))
                        log.info(f"Marked job #{jid} delivered (fired offline by CoreS3 edge failsafe)")
                        await hub.push_schedule_sync()

                elif mtype == "sleep":
                    was_sleeping = hub.sleeping
                    hub.sleeping = bool(data.get("sleeping"))
                    log.info(f"CoreS3 sleep state changed: {was_sleeping} -> {hub.sleeping}")
                    if was_sleeping and not hub.sleeping and not hub.is_busy:
                        await hub.speak_text("ふぁ〜、よく寝たよ！おはよう！", emotion="happy", mood="happy", role="system")

                elif mtype == "petted":
                    if not hub.sleeping and not hub.is_busy:
                        mood_scene.on_petted()
                        who = (voice_id.last_result or {}).get("speaker") or config.USER_NAME
                        pet_lines = [
                            f"えへへ、なでなで気持ちいいよ、{who}！",
                            f"わぁい、なでてくれてありがとう、{who}！",
                            "くすぐったいよ〜、えへへ！",
                            f"なでなで大好きだよ、{who}！",
                        ]
                        await hub.speak_text(random.choice(pet_lines), emotion="happy", mood="happy", role="assistant")

                elif mtype == "janken_choice":
                    hand = str(data.get("hand") or "").strip().lower()
                    who = (voice_id.last_result or {}).get("speaker") or hub.face_rec.get_active_face_name() or config.USER_NAME
                    gres = hub.games.handle_janken_choice(hand, user_name=who)
                    now_janken_ui = hub.games.is_janken_ui_active()
                    now_ui_mode = hub.games.get_ui_mode()
                    await hub.sync_camera_mode()
                    await hub.send_json({
                        "type": "janken_ui",
                        "active": now_janken_ui,
                        "ui_mode": now_ui_mode,
                        "meebo_hand": gres.meebo_hand,
                        "acchi_role": gres.acchi_role,
                        "result": gres.janken_result,
                    })
                    if gres.handled:
                        label_map = {
                            "rock": "グー(タッチ)",
                            "scissors": "チョキ(タッチ)",
                            "paper": "パー(タッチ)",
                            "up": "上(タッチ)",
                            "down": "下(タッチ)",
                            "left": "左(タッチ)",
                            "right": "右(タッチ)",
                            "quit": "やめる(タッチ)",
                        }
                        u_txt = label_map.get(hand, hand)
                        hub.add_log("user", u_txt, {"touch": True})
                        await hub.speak_text(
                            gres.reply,
                            emotion=gres.emotion,
                            role="assistant",
                            mood=gres.mood,
                            scene=gres.scene or None,
                        )
                        vision_engine.reset_round_cooldown()
                        if now_janken_ui:
                            await hub.send_json({
                                "type": "janken_ui",
                                "active": True,
                                "ui_mode": now_ui_mode,
                                "meebo_hand": "",
                                "acchi_role": "",
                                "result": "",
                            })
                        asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, u_txt, gres.reply, who))

                elif mtype == "face_reg_action":
                    act = str(data.get("action") or "").strip().lower()
                    if act == "cancel" and hub.face_reg_active:
                        hub.face_reg_active = False
                        await hub.sync_camera_mode()
                        await hub.send_json({"type": "face_reg_ui", "active": False, "face_ok": False, "text": ""})
                        await hub.speak_text("顔登録をやめたよ！またいつでも言ってね！", emotion="normal", role="system")

                elif mtype == "ping":
                    await hub.send_json({"type": "pong"})

            elif "bytes" in msg and msg["bytes"] is not None:
                raw = msg["bytes"]
                ok_f, f_err = frame_limiter.allow_frame(len(raw), is_binary=True)
                if not ok_f:
                    log.warning(f"WS binary guard triggered ({client_ip}): {f_err}")
                    await websocket.close(code=1009)
                    break
                if len(raw) < 2:
                    continue
                pkt_type = raw[0]
                payload = raw[1:]

                if pkt_type == PKT_AUDIO_UP:
                    if receiving_audio and len(audio_buf) < 16000 * 2 * 10:  # 最大10秒
                        audio_buf.extend(payload)

                elif pkt_type == PKT_AUDIO_STREAM:
                    # おやすみモード中は声に一切反応しない！
                    if hub.sleeping or hub.is_busy or receiving_audio or (time.time() - hub.last_speak_end_ts) < 0.75:
                        continue
                    vad_events = hub.vad.process_pcm16(payload)
                    for ev_name, ev_pcm in vad_events:
                        if ev_name == "speech_start":
                            await hub.send_json({"type": "status", "state": "listening", "text": "きいてるよ..."})
                            start_partial_stt(hub.vad.get_current_speech_pcm)
                        elif ev_name == "speech_cancel":
                            stop_partial_stt()
                            await hub.send_json({"type": "status", "state": "idle", "text": ""})
                        elif ev_name == "speech_end" and ev_pcm:
                            stop_partial_stt()
                            await hub.handle_user_audio(ev_pcm, db, session_id)
                            break

                elif pkt_type == PKT_CAMERA_SNAP:
                    hub.face_rec.latest_raw_jpeg = payload
                    hub.face_rec.latest_raw_ts = time.time()
                    if hub._snap_event is not None:
                        hub._snap_jpeg = payload
                        hub._snap_event.set()

                elif pkt_type == PKT_CAMERA_FRAME:
                    if hub.sleeping:
                        continue
                    if hub._snap_event is not None and hub._snap_jpeg is None:
                        hub._snap_jpeg = payload
                        hub._snap_event.set()

                    # ゲーム中かつ発話後の安定区間なら MediaPipe リアルタイム手/顔向き解析を同時実行!
                    can_game_vision = (
                        not hub.is_busy
                        and not receiving_audio
                        and (time.time() - hub.last_speak_end_ts) >= 0.45
                    )
                    vmode = hub.games.get_vision_mode() if can_game_vision else "idle"
                    res = await asyncio.to_thread(
                        hub.face_rec.process_frame,
                        payload,
                        vmode,
                        vision_engine,
                    )

                    # カメラ画像処理でじゃんけんの手 / あっち向いてホイの指差し・顔向きが確定!
                    vres = res.get("vision")
                    if vres is not None and vres.confirmed and can_game_vision:
                        who = (
                            hub.face_rec.get_active_face_name()
                            or (voice_id.last_result or {}).get("speaker")
                            or config.USER_NAME
                        )
                        gres = hub.games.handle_vision_input(vres.confirmed, user_name=who)
                        if gres.handled:
                            now_janken_ui = hub.games.is_janken_ui_active()
                            now_ui_mode = hub.games.get_ui_mode()
                            await hub.sync_camera_mode()
                            await hub.send_json({
                                "type": "janken_ui",
                                "active": now_janken_ui,
                                "ui_mode": now_ui_mode,
                                "meebo_hand": gres.meebo_hand,
                                "acchi_role": gres.acchi_role,
                                "result": gres.janken_result,
                            })
                            u_txt = f"カメラ認識:{vres.confirmed}"
                            hub.add_log("user", u_txt, {"vision_game": vmode, "hint": vres.hint})
                            await hub.speak_text(
                                gres.reply,
                                emotion=gres.emotion,
                                role="assistant",
                                mood=gres.mood,
                                scene=gres.scene or None,
                            )
                            vision_engine.reset_round_cooldown()
                            if now_janken_ui:
                                await hub.send_json({
                                    "type": "janken_ui",
                                    "active": True,
                                    "ui_mode": now_ui_mode,
                                    "meebo_hand": "",
                                    "acchi_role": "",
                                    "result": "",
                                })
                            asyncio.create_task(asyncio.to_thread(sheets_memory.append_turn, session_id, u_txt, gres.reply, who))
                            continue

                    # 顔登録モード中: リアルタイム品質判定 (緑枠OK / 調整ヒント) を CoreS3 へフィードバック!
                    if hub.face_reg_active:
                        rq = res.get("reg_quality") or {}
                        fok = bool(rq.get("ok"))
                        fhint = str(rq.get("hint") or ("OK! とうろくしてね" if fok else "顔を枠にうつしてね"))
                        now_ts = time.time()
                        if (fok, fhint) != hub._face_reg_last_ui and (now_ts - hub._face_reg_last_ui_ts) >= 0.30:
                            hub._face_reg_last_ui = (fok, fhint)
                            hub._face_reg_last_ui_ts = now_ts
                            await hub.send_json({
                                "type": "face_reg_ui",
                                "active": True,
                                "face_ok": fok,
                                "text": fhint,
                            })
                        continue

                    # 自然な人顔追尾 (通常待機時のみ: 姿勢固定中・手動ホールド中は一切動かさない)
                    now_ts = time.time()
                    if (
                        not hub.is_busy
                        and not receiving_audio
                        and not hub.games.is_active()
                        and not hub.face_reg_active
                        and not hub._servo_pose_locked
                        and now_ts >= hub._servo_manual_until
                        and (now_ts - hub.last_speak_end_ts) >= 0.8
                    ):
                        faces_det = res.get("faces") or []
                        if faces_det:
                            hub._last_face_seen_ts = now_ts
                            hub._track_centered = False
                            if (now_ts - hub._track_last_ts) >= 0.45:
                                best_f = max(faces_det, key=lambda f: f["box"][2] * f["box"][3])
                                bx, by, bw, bh = best_f["box"]
                                fw = float(res.get("frame_w") or 320)
                                fh = float(res.get("frame_h") or 240)
                                ex = ((bx + bw * 0.5) / fw) - 0.50
                                ey = ((by + bh * 0.5) / fh) - 0.48
                                dp = 0
                                dt = 0
                                if abs(ex) >= 0.085:
                                    # hmirror=0: 画像右(ex>0)=ミーボから見て右(+pan)、画像左(ex<0)=ミーボから見て左(-pan)
                                    dp = max(-38, min(38, int(ex * 105)))
                                if abs(ey) >= 0.095:
                                    dt = max(-28, min(28, int(-ey * 90)))
                                if dp != 0 or dt != 0:
                                    hub._track_last_ts = now_ts
                                    await hub.send_json({
                                        "type": "servo_cmd",
                                        "action": "track",
                                        "dp": dp,
                                        "dt": dt,
                                        "ms": 340,
                                    })
                        elif (
                            hub._last_face_seen_ts > 0
                            and not hub._track_centered
                            and (now_ts - hub._last_face_seen_ts) >= 8.5
                        ):
                            hub._track_centered = True
                            hub._track_last_ts = now_ts
                            await hub.send_json({"type": "servo_cmd", "action": "center", "ms": 550})

                    if res.get("should_greet") and not hub.is_busy and not receiving_audio and not hub.games.is_active() and not hub.face_reg_active:
                        greet_who = res.get("greet_name") or config.USER_NAME
                        greeting = await asyncio.to_thread(
                            llm.generate_face_greeting,
                            greet_who,
                            res.get("last_seen_ago"),
                        )
                        log.info(f"Face recognized ({greet_who})! Greeting: {greeting!r}")
                        await hub.speak_text(greeting, emotion="happy", role="face_greeting")

                elif pkt_type == PKT_CAMERA_REG:
                    # CoreS3 顔登録モードまたは設定パネルの「とうろく」ボタンから送信された静止画で品質検証＆登録
                    in_reg_mode = hub.face_reg_active
                    target_name = hub.face_reg_name if in_reg_mode else config.USER_NAME
                    reg = await asyncio.to_thread(
                        hub.face_rec.register_face,
                        payload,
                        target_name,
                        strict_quality=True,
                    )
                    await asyncio.to_thread(hub.face_rec.process_frame, payload)
                    if reg.get("ok"):
                        if in_reg_mode:
                            hub.face_reg_active = False
                            await hub.sync_camera_mode()
                            await hub.send_json({"type": "face_reg_ui", "active": False, "face_ok": True, "text": ""})
                        msg_txt = f"バッチリ綺麗に撮れたよ！{target_name}の顔、覚えたよ！"
                        await hub.send_json({"type": "face_registered", "ok": True, "count": reg["count"], "message": msg_txt})
                        await hub.speak_text(msg_txt, emotion="happy", role="system")
                    else:
                        err_txt = reg.get("error") or "顔がうまく映らなかったよ！正面を見て、もう一度「とうろく」ボタンを押してね！"
                        retry_hint = reg.get("hint") or "もういちど正面を見て"
                        if in_reg_mode:
                            hub._face_reg_last_ui = (False, retry_hint)
                            hub._face_reg_last_ui_ts = time.time()
                            await hub.send_json({
                                "type": "face_reg_ui",
                                "active": True,
                                "face_ok": False,
                                "text": retry_hint,
                            })
                        await hub.send_json({"type": "face_registered", "ok": False, "message": err_txt})
                        await hub.speak_text(err_txt, emotion="normal", role="system")

    except WebSocketDisconnect:
        log.info("CoreS3 WebSocket disconnected")
    except Exception as e:
        log.warning(f"CoreS3 WebSocket error: {e}")
    finally:
        stop_partial_stt()
        if hub.ws is websocket:
            hub.ws = None
            hub._cam_fast_sent = False
            hub._vision_mode_cur = "idle"
            hub.face_reg_active = False
            hub._servo_pose_locked = False
            hub.cancel_servo_auto_return()
            vision_engine.set_game_mode("idle")
            context_info.clear_telemetry()
        await hub.cancel_speaking()


# ── 管理 API & Web ダッシュボード ──

@app.get("/api/status")
def api_status():
    return {
        "connected": hub.ws is not None,
        "is_busy": hub.is_busy,
        "sleeping": hub.sleeping,
        "voicevox_url": tts.get_active_voicevox_url(),
        "stt_engine": stt.get_status()["engine"],
        "llm_model": config.LLM_MODEL,
        "user_name": config.USER_NAME,
        "robot_name": config.ROBOT_NAME,
        "remote_base_url": tunnel.get_remote_base_url(),
        "remote_dashboard_url": tunnel.get_remote_dashboard_url(),
        "registered_faces": hub.face_rec.list_registered(),
        "face_result": hub.face_rec.latest_result,
        "face_config": {
            "threshold": hub.face_rec.threshold,
            "absence_sec": hub.face_rec.absence_sec,
            "confirm_frames": hub.face_rec.confirm_frames,
        },
        "vad": {
            "last_prob": round(hub.vad.last_prob, 3),
            "last_rms": round(hub.vad.last_rms, 4),
            "prob_start": hub.vad.prob_start,
            "min_speech_rms": hub.vad.min_speech_rms,
        },
        "sheets": sheets_memory.get_status(),
        "telemetry": context_info.get_telemetry(),
        "weather": context_info.get_weather(),
        "voice_id": voice_id.get_status(),
        "mood_scene": mood_scene.get_status(),
        "history": list(hub.history),
    }


@app.get("/api/camera/latest.jpg")
def api_camera_latest():
    jpg = hub.face_rec.latest_annotated_jpeg or hub.face_rec.latest_raw_jpeg
    if not jpg:
        raise HTTPException(status_code=404, detail="no camera frame yet")
    return Response(content=jpg, media_type="image/jpeg", headers={"Cache-Control": "no-store"})


class FaceRegisterReq(BaseModel):
    name: str = config.USER_NAME


class ServoCmdReq(BaseModel):
    action: str = "center"
    dp: int = 0
    dt: int = 0
    ms: int = 360


@app.post("/api/servo")
async def api_servo_cmd(req: ServoCmdReq):
    if hub.ws is None:
        raise HTTPException(status_code=503, detail="CoreS3 not connected")
    act = (req.action or "center").strip().lower()
    hub._servo_manual_until = time.time() + 8.0
    await hub.send_json({"type": "servo_cmd", "action": act, "dp": req.dp, "dt": req.dt, "ms": req.ms})
    return {"ok": True, "action": act}


@app.post("/api/face/register")
async def api_face_register(req: FaceRegisterReq = FaceRegisterReq()):
    res = await asyncio.to_thread(hub.face_rec.register_face, None, req.name)
    if res.get("ok") and hub.ws:
        await hub.speak_text(f"{req.name}の顔、覚えたよ！", emotion="happy", role="system")
    return JSONResponse(content=res, status_code=200 if res.get("ok") else 400)


@app.delete("/api/face/register")
def api_face_delete(name: Optional[str] = None):
    hub.face_rec.clear_registered(name)
    return {"ok": True, "registered_faces": hub.face_rec.list_registered()}


@app.post("/api/face/reset_presence")
def api_face_reset_presence():
    hub.face_rec.reset_presence()
    return {"ok": True}


class FaceConfigReq(BaseModel):
    threshold: Optional[float] = None
    absence_sec: Optional[float] = None
    confirm_frames: Optional[int] = None


@app.post("/api/face/config")
def api_face_config(req: FaceConfigReq):
    if req.threshold is not None:
        hub.face_rec.threshold = max(0.2, min(0.8, req.threshold))
    if req.absence_sec is not None:
        hub.face_rec.absence_sec = max(5.0, min(3600.0, req.absence_sec))
    if req.confirm_frames is not None:
        hub.face_rec.confirm_frames = max(1, min(5, req.confirm_frames))
    return {
        "ok": True,
        "threshold": hub.face_rec.threshold,
        "absence_sec": hub.face_rec.absence_sec,
        "confirm_frames": hub.face_rec.confirm_frames,
    }


class SpeakReq(BaseModel):
    text: str
    emotion: str = "happy"


@app.post("/api/speak")
async def api_speak(req: SpeakReq):
    if not hub.ws:
        raise HTTPException(status_code=503, detail="CoreS3 not connected")
    await hub.speak_text(req.text, emotion=req.emotion)
    return {"ok": True}


class SheetsConfigReq(BaseModel):
    webapp_url: str


@app.post("/api/sheets/config")
async def api_sheets_config(req: SheetsConfigReq):
    res = await asyncio.to_thread(sheets_memory.set_webapp_url, req.webapp_url)
    # 初回接続時にシートが空で、ローカルに直近の会話があれば自動バックフィル
    if res.get("ok") and res.get("history_count", 0) == 0 and len(hub.history) > 0:
        rows = []
        for h in hub.history:
            if h["role"] in ("user", "assistant"):
                rows.append({"role": h["role"], "content": h["text"]})
        if rows:
            for i in range(0, len(rows) - 1, 2):
                if rows[i]["role"] == "user" and rows[i + 1]["role"] == "assistant":
                    await asyncio.to_thread(
                        sheets_memory.append_turn, session_id, rows[i]["content"], rows[i + 1]["content"]
                    )
            res = await asyncio.to_thread(sheets_memory.sync_from_sheet)
    return JSONResponse(content=res, status_code=200 if res.get("ok") else 400)


@app.post("/api/sheets/sync")
async def api_sheets_sync():
    res = await asyncio.to_thread(sheets_memory.sync_from_sheet)
    if res.get("ok"):
        _apply_sheets_settings(sheets_memory.get_settings())
        stt.set_dynamic_corrections(sheets_memory.get_corrections())
        cmds = sheets_memory.pop_pending_commands()
        if cmds:
            await _execute_sheets_commands(cmds)
        await asyncio.to_thread(sheets_memory.push_status, _build_sheets_status_rows(), True)
    return JSONResponse(content=res, status_code=200 if res.get("ok") else 400)


@app.get("/api/sheets/gas_code")
def api_sheets_gas_code():
    return Response(content=sheets_memory.get_gas_code(), media_type="text/plain; charset=utf-8")


class VadConfigReq(BaseModel):
    prob_start: Optional[float] = None
    min_speech_rms: Optional[float] = None


@app.post("/api/vad/config")
def api_vad_config(req: VadConfigReq):
    if req.prob_start is not None:
        hub.vad.prob_start = max(0.35, min(0.95, req.prob_start))
    if req.min_speech_rms is not None:
        hub.vad.min_speech_rms = max(0.002, min(0.10, req.min_speech_rms))
    return {"ok": True, "prob_start": hub.vad.prob_start, "min_speech_rms": hub.vad.min_speech_rms}


class VoiceRegisterReq(BaseModel):
    name: str = config.USER_NAME


@app.post("/api/voice/register")
async def api_voice_register(req: VoiceRegisterReq):
    res = await asyncio.to_thread(voice_id.register_speaker, req.name)
    if res.get("ok") and hub.ws:
        await hub.speak_text(f"{req.name}の声、覚えたよ！", emotion="happy", mood="happy", role="system")
    return JSONResponse(content=res, status_code=200 if res.get("ok") else 400)


@app.delete("/api/voice/register")
def api_voice_delete(name: Optional[str] = None):
    voice_id.delete_speaker(name)
    return {"ok": True, "profiles": voice_id.list_profiles()}


class SleepReq(BaseModel):
    sleeping: bool


@app.post("/api/sleep")
async def api_sleep(req: SleepReq):
    hub.sleeping = req.sleeping
    if hub.ws:
        await hub.send_json({"type": "sleep", "sleeping": req.sleeping})
        if not req.sleeping:
            await hub.speak_text("ふぁ〜、よく寝たよ！おはよう！", emotion="happy", mood="happy", role="system")
    return {"ok": True, "sleeping": hub.sleeping}


@app.get("/api/schedules")
def api_get_schedules():
    return {
        "ok": True,
        "hourly_chime": scheduler.is_hourly_chime_enabled(),
        "stopwatch": scheduler.get_stopwatch(),
        "jobs": scheduler.list_pending(),
    }


@app.delete("/api/schedules/{job_id}")
async def api_delete_schedule(job_id: int):
    ok = scheduler.cancel_job(job_id)
    if ok:
        await hub.push_schedule_sync()
    return {"ok": ok, "jobs": scheduler.list_pending()}


class HourlyChimeReq(BaseModel):
    enabled: bool


@app.post("/api/schedules/hourly")
async def api_set_hourly(req: HourlyChimeReq):
    scheduler.set_hourly_chime(req.enabled)
    await hub.push_schedule_sync()
    return {"ok": True, "hourly_chime": scheduler.is_hourly_chime_enabled()}


class ExpressionReq(BaseModel):
    mood: Optional[str] = None
    scene: Optional[str] = None
    whistle: bool = False
    duration_ms: int = 13000


@app.post("/api/expression")
async def api_expression(req: ExpressionReq):
    mood_scene.set_manual(mood=req.mood, scene=req.scene)
    if req.whistle:
        if hub.ws:
            await hub.play_whistle("dashboard")
        return {"ok": True, "whistle": True}
    if hub.ws:
        payload: dict = {"type": "expression", "duration_ms": req.duration_ms}
        if req.mood is not None:
            payload["mood"] = req.mood
        if req.scene is not None:
            payload["scene"] = req.scene
        await hub.send_json(payload)
    return {"ok": True, "status": mood_scene.get_status()}


# 後方互換 HTTP エンドポイント
@app.post("/chat")
async def chat(audio: UploadFile = File(...), background_tasks: BackgroundTasks = None):
    wav_bytes = await audio.read()
    if len(wav_bytes) < 44:
        raise HTTPException(status_code=400, detail="empty audio")
    transcript = stt.transcribe(wav_bytes)
    if not transcript:
        raise HTTPException(status_code=422, detail="could not transcribe audio")
    past = memory.search_memory(transcript)
    recent = memory.get_recent(db, session_id)
    live_ctx = context_info.build_live_context_prompt(transcript)
    reply = llm.generate(transcript, past, recent, live_context=live_ctx)
    wav_out = tts.synthesize(reply)
    if background_tasks:
        background_tasks.add_task(memory.save_message, db, session_id, "user", transcript)
        background_tasks.add_task(memory.save_message, db, session_id, "assistant", reply)
    reply_bytes = reply.encode("utf-8")
    text_len = len(reply_bytes).to_bytes(2, "little")
    return Response(content=text_len + reply_bytes + wav_out, media_type="application/octet-stream")


DASHBOARD_HTML = """<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ミーボ リアルタイム管理コンソール</title>
<style>
  body { font-family: system-ui, -apple-system, sans-serif; background:#0f172a; color:#e2e8f0; margin:0; padding:16px; }
  .wrap { max-width:980px; margin:0 auto; display:grid; grid-template-columns: 360px 1fr; gap:16px; }
  @media (max-width:800px){ .wrap { grid-template-columns: 1fr; } }
  .card { background:#1e293b; border-radius:12px; padding:16px; border:1px solid #334155; }
  h1 { margin:0 0 12px; font-size:20px; display:flex; align-items:center; gap:10px; }
  h2 { margin:0 0 10px; font-size:15px; color:#94a3b8; }
  .badge { padding:3px 10px; border-radius:999px; font-size:12px; font-weight:600; }
  .ok { background:#065f46; color:#6ee7b7; }
  .ng { background:#7f1d1d; color:#fca5a5; }
  #cam { width:100%; border-radius:8px; background:#020617; aspect-ratio:4/3; object-fit:contain; }
  .btn-row { display:flex; flex-wrap:wrap; gap:8px; margin-top:10px; }
  button { background:#3b82f6; color:#fff; border:none; border-radius:8px; padding:8px 12px; cursor:pointer; font-weight:600; font-size:13px; }
  button:hover { background:#2563eb; }
  button.sec { background:#475569; }
  button.danger { background:#dc2626; }
  button.okbtn { background:#10b981; }
  input { background:#0f172a; color:#fff; border:1px solid #475569; border-radius:6px; padding:6px 8px; }
  .log { max-height:420px; overflow-y:auto; display:flex; flex-direction:column; gap:8px; }
  .msg { padding:8px 10px; border-radius:8px; font-size:14px; }
  .msg.user { background:#1d4ed8; align-self:flex-end; max-width:85%; }
  .msg.assistant, .msg.face_greeting, .msg.system { background:#334155; align-self:flex-start; max-width:85%; }
  .msg.face_greeting { border-left:4px solid #10b981; }
  .meta { font-size:11px; color:#cbd5e1; margin-top:3px; opacity:0.8; }
  .stat { font-size:13px; line-height:1.7; }
</style>
</head>
<body>
<div style="max-width:980px;margin:0 auto 12px;display:flex;justify-content:space-between;align-items:center;">
  <h1>🤖 ミーボ (Meebo) リアルタイム管理画面 <span id="conn" class="badge ng">未接続</span></h1>
  <div id="sysinfo" style="font-size:12px;color:#94a3b8;"></div>
</div>
<div id="remoteBar" style="max-width:980px;margin:0 auto 12px;font-size:12px;background:#1e293b;border:1px solid #334155;border-radius:8px;padding:8px 12px;display:none;">
  🌐 <b>お出かけトンネル有効:</b> <a id="remoteLink" href="#" target="_blank" style="color:#38bdf8;word-break:break-all;"></a>
  <span style="color:#94a3b8;margin-left:8px;">(自宅Wi-Fi接続時にCoreS3へ自動同期済み)</span>
</div>
<div id="metaBar" style="max-width:980px;margin:0 auto 12px;font-size:13px;background:#1e293b;border:1px solid #334155;border-radius:8px;padding:8px 12px;display:flex;flex-wrap:wrap;gap:16px;align-items:center;">
  <span id="metaBat">🔋 バッテリー: 待機中</span>
  <span id="metaWifi">📶 Wi-Fi: 待機中</span>
  <span id="metaWeather">🌤 天気: 取得中...</span>
</div>
<div class="wrap">
  <div class="card">
    <h2>📷 CoreS3 内蔵カメラ & 顔認識</h2>
    <img id="cam" alt="カメラ待機中...">
    <div id="facestat" class="stat" style="margin-top:8px;">待機中...</div>
    <div class="btn-row">
      <button class="okbtn" onclick="regFace()">📸 たいちの顔を登録</button>
      <button class="sec" onclick="resetPresence()">👋 おかえりテスト</button>
      <button class="danger" onclick="clearFaces()">🗑 登録削除</button>
    </div>
    <div style="margin-top:12px;font-size:13px;display:flex;gap:8px;align-items:center;flex-wrap:wrap;">
      不在判定(秒): <input id="absence" type="number" value="60" style="width:65px;">
      閾値: <input id="thresh" type="number" step="0.02" value="0.38" style="width:65px;">
      <button class="sec" onclick="saveCfg()">設定反映</button>
    </div>
    <div id="toast" style="margin-top:8px;font-size:13px;color:#38bdf8;min-height:18px;"></div>
  </div>
  <div class="card">
    <h2>💬 リアルタイム会話ログ & 発話テスト</h2>
    <div style="display:flex;gap:8px;margin-bottom:12px;">
      <input id="speakText" placeholder="ミーボにしゃべらせる言葉 (例: おかえり、たいち！)" style="flex:1;">
      <button onclick="sendSpeak()">🔊 話す</button>
    </div>
    <div id="logs" class="log"></div>
  </div>
</div>
<div class="wrap" style="margin-top:16px;">
  <div class="card">
    <h2>🎙 自動聞き取り (Silero VAD 騒音除外)</h2>
    <div id="vadstat" class="stat">待機中...</div>
    <div style="margin-top:8px;font-size:13px;display:flex;gap:8px;align-items:center;flex-wrap:wrap;">
      人声確率閾値: <input id="vadProb" type="number" step="0.05" value="0.50" style="width:65px;">
      最小音量: <input id="vadRms" type="number" step="0.002" value="0.018" style="width:70px;">
      <button class="sec" onclick="saveVad()">反映</button>
    </div>
  </div>
  <div class="card">
    <h2>📊 Google スプレッドシート会話記憶連携</h2>
    <div id="sheetstat" class="stat">未設定</div>
    <div style="display:flex;gap:8px;margin-top:8px;">
      <input id="sheetUrl" placeholder="Apps Script ウェブアプリ URL (https://script.google.com/macros/s/.../exec)" style="flex:1;">
      <button class="okbtn" onclick="saveSheet()">保存&amp;同期</button>
    </div>
    <div class="btn-row">
      <a id="openSheet" href="#" target="_blank" style="color:#38bdf8;font-size:13px;align-self:center;">📄 スプレッドシートを開く</a>
      <button class="sec" onclick="copyGas()">📋 Code.gs をコピー</button>
      <button class="sec" onclick="syncSheet()">🔄 今すぐ同期</button>
    </div>
    <div id="sheetToast" style="margin-top:6px;font-size:12px;color:#38bdf8;min-height:16px;"></div>
  </div>
</div>
<div class="wrap" style="margin-top:16px;">
  <div class="card">
    <h2>🗣️ 声紋による話者識別（呼び名自動切替）</h2>
    <div id="voicestat" class="stat">待機中...</div>
    <div style="display:flex;gap:8px;margin-top:8px;">
      <input id="voiceName" placeholder="呼び名 (例: たいち / お母さん)" style="flex:1;">
      <button class="okbtn" onclick="regVoice()">🎙 今の声を登録</button>
      <button class="danger" onclick="clearVoice()">🗑 全削除</button>
    </div>
    <div style="font-size:12px;color:#94a3b8;margin-top:6px;">※「私は〇〇だよ」「〇〇って呼んで」「〇〇の声を覚えて」と話しかけても登録できます</div>
  </div>
  <div class="card">
    <h2>🎭 気分 &amp; イベント演出アニメーション</h2>
    <div id="moodstat" class="stat">待機中...</div>
    <div class="btn-row">
      <button class="okbtn" onclick="sendExpr({mood:'happy'})">😊 笑顔</button>
      <button class="sec" onclick="sendExpr({mood:'sad'})">😢 泣く</button>
      <button class="danger" onclick="sendExpr({mood:'angry'})">😠 怒る</button>
      <button onclick="sendExpr({whistle:true})">🎵 口笛</button>
      <button class="sec" onclick="setSleep(true)">💤 おやすみ</button>
      <button class="okbtn" onclick="setSleep(false)">☀️ 起こす</button>
      <button class="sec" onclick="sendExpr({mood:'normal',scene:'none'})">✖ リセット</button>
    </div>
    <div class="btn-row">
      <button class="okbtn" onclick="sendExpr({mood:'happy',scene:'celebrate'})">🎉 お祝い</button>
      <button class="sec" onclick="sendExpr({mood:'happy',scene:'eating_electric'})">⚡ 電気もぐもぐ</button>
      <button class="sec" onclick="sendExpr({mood:'happy',scene:'eating_ramen'})">🍜 ラーメン</button>
      <button class="sec" onclick="sendExpr({mood:'happy',scene:'eating_onigiri'})">🍙 おにぎり</button>
      <button class="sec" onclick="sendExpr({scene:'birthday'})">🎂 誕生日</button>
      <button class="sec" onclick="sendExpr({scene:'christmas'})">🎄 クリスマス</button>
      <button class="sec" onclick="sendExpr({scene:'tanabata'})">🎋 七夕</button>
      <button class="sec" onclick="sendExpr({scene:'night'})">🌙 夜空</button>
      <button class="sec" onclick="sendExpr({scene:'sunny'})">☀️ 快晴・鳥</button>
      <button class="sec" onclick="sendExpr({scene:'rain'})">☔ 雨・傘</button>
      <button class="sec" onclick="sendExpr({scene:'typhoon'})">🌀 台風</button>
    </div>
  </div>
</div>
<script>
const toast = (m) => { document.getElementById('toast').textContent = m; };
async function regFace() {
  const r = await fetch('/api/face/register', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({})});
  const j = await r.json();
  toast(j.ok ? `登録成功！（合計 ${j.count} 枚）` : `失敗: ${j.error}`);
}
async function clearFaces() {
  if (!confirm('登録済みの顔データを削除しますか？')) return;
  await fetch('/api/face/register', {method:'DELETE'});
  toast('登録データを削除しました');
}
async function resetPresence() {
  await fetch('/api/face/reset_presence', {method:'POST'});
  toast('不在状態にリセットしました！カメラに映ると「おかえり」します');
}
async function saveCfg() {
  const absence_sec = parseFloat(document.getElementById('absence').value);
  const threshold = parseFloat(document.getElementById('thresh').value);
  await fetch('/api/face/config', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({absence_sec, threshold})});
  toast('設定を更新しました');
}
async function sendSpeak() {
  const el = document.getElementById('speakText');
  if (!el.value.trim()) return;
  const r = await fetch('/api/speak', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({text: el.value.trim(), emotion:'happy'})});
  if (r.ok) { el.value = ''; toast('発話リクエストを送信しました'); } else { toast('CoreS3 が未接続です'); }
}
async function saveVad() {
  const prob_start = parseFloat(document.getElementById('vadProb').value);
  const min_speech_rms = parseFloat(document.getElementById('vadRms').value);
  await fetch('/api/vad/config', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({prob_start, min_speech_rms})});
  toast('VAD感度設定を更新しました');
}
async function regVoice() {
  const name = document.getElementById('voiceName').value.trim();
  if (!name) { toast('登録する呼び名を入力してください'); return; }
  const r = await fetch('/api/voice/register', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({name})});
  const j = await r.json();
  toast(j.ok ? `${j.name} の声紋を登録しました（${j.count}サンプル）` : `登録失敗: ${j.error}`);
}
async function clearVoice() {
  if (!confirm('登録済みの声紋データをすべて削除しますか？')) return;
  await fetch('/api/voice/register', {method:'DELETE'});
  toast('声紋データを削除しました');
}
async function sendExpr(body) {
  await fetch('/api/expression', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify(body)});
  toast('アニメーション演出を送信しました');
}
async function setSleep(sleeping) {
  await fetch('/api/sleep', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({sleeping})});
  toast(sleeping ? 'おやすみモードにしました 💤' : 'ミーボを起こしました ☀️');
}
async function saveSheet() {
  const webapp_url = document.getElementById('sheetUrl').value.trim();
  const r = await fetch('/api/sheets/config', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({webapp_url})});
  const j = await r.json();
  document.getElementById('sheetToast').textContent = j.ok ? `連携成功！(${j.spreadsheet_name || ''} / 履歴${j.history_count||0}件・メモ${j.memo_count||0}件)` : `エラー: ${j.error}`;
}
async function syncSheet() {
  const r = await fetch('/api/sheets/sync', {method:'POST'});
  const j = await r.json();
  document.getElementById('sheetToast').textContent = j.ok ? `同期完了 (履歴${j.history_count}件・メモ${j.memo_count}件)` : `失敗: ${j.error}`;
}
async function copyGas() {
  const r = await fetch('/api/sheets/gas_code');
  const txt = await r.text();
  try {
    if (navigator.clipboard && window.isSecureContext) {
      await navigator.clipboard.writeText(txt);
    } else {
      const ta = document.createElement('textarea');
      ta.value = txt;
      ta.style.position = 'fixed';
      ta.style.opacity = '0';
      document.body.appendChild(ta);
      ta.select();
      document.execCommand('copy');
      document.body.removeChild(ta);
    }
    document.getElementById('sheetToast').textContent = 'Code.gs をコピーしました！スプレッドシートの「拡張機能 → Apps Script」に貼り付けてデプロイしてください';
  } catch (e) {
    window.open('/api/sheets/gas_code', '_blank');
    document.getElementById('sheetToast').textContent = '別タブで Code.gs を開きました。全選択してコピーしてください';
  }
}
let cfgInit = false;
async function poll() {
  try {
    const r = await fetch('/api/status');
    const s = await r.json();
    const c = document.getElementById('conn');
    c.textContent = s.connected ? 'CoreS3 接続中' : '未接続';
    c.className = 'badge ' + (s.connected ? 'ok' : 'ng');
    document.getElementById('sysinfo').textContent = `LLM: ${s.llm_model} | TTS: ${s.voicevox_url}`;
    if (s.remote_dashboard_url) {
      document.getElementById('remoteBar').style.display = 'block';
      const rl = document.getElementById('remoteLink');
      rl.href = s.remote_dashboard_url;
      rl.textContent = s.remote_dashboard_url;
    }
    if (!cfgInit) {
      document.getElementById('absence').value = s.face_config.absence_sec;
      document.getElementById('thresh').value = s.face_config.threshold;
      if (s.vad) {
        document.getElementById('vadProb').value = s.vad.prob_start;
        document.getElementById('vadRms').value = s.vad.min_speech_rms;
      }
      cfgInit = true;
    }
    if (s.vad) {
      document.getElementById('vadstat').innerHTML =
        `最新の人声確率: <b>${(s.vad.last_prob*100).toFixed(0)}%</b> / 音声帯域RMS: <b>${s.vad.last_rms}</b>`;
    }
    if (s.telemetry && s.telemetry.updated_at) {
      const t = s.telemetry;
      let bTxt = 'USB給電中 (バッテリー未検出)';
      if (t.battery_present && t.battery_pct >= 0) {
        const st = t.charging ? '充電中' : (t.charge_done && t.vbus ? '満充電' : (t.vbus ? 'USB接続' : '駆動中'));
        const v = t.battery_mv ? ` ${(t.battery_mv/1000).toFixed(2)}V` : '';
        bTxt = `<b>${t.battery_pct}%</b> (${st}${v})`;
      }
      document.getElementById('metaBat').innerHTML = `🔋 バッテリー: ${bTxt}`;
      document.getElementById('metaWifi').innerHTML =
        `📶 Wi-Fi: <b>${t.ssid || '未接続'}</b> (${t.rssi || 0}dBm / ${t.mode || 'LAN'} / 音量${t.volume ?? '-'}%)`;
    } else {
      document.getElementById('metaBat').textContent = '🔋 バッテリー: 未接続';
      document.getElementById('metaWifi').textContent = '📶 Wi-Fi: 未接続';
    }
    if (s.weather && s.weather.place) {
      const w = s.weather;
      const td = w.today ? ` (最高${w.today.temp_max}℃/最低${w.today.temp_min}℃ 降水${w.today.precip_prob}%)` : '';
      document.getElementById('metaWeather').innerHTML =
        `🌤 ${w.place}: <b>${w.current_weather} ${w.temp_c}℃</b>${td}`;
    }
    if (s.voice_id) {
      const v = s.voice_id;
      const lr = v.last_result || {};
      const profs = Object.entries(v.profiles || {}).map(([k,n]) => `${k}(${n})`).join(', ') || '未登録';
      document.getElementById('voicestat').innerHTML =
        `最新の話者: <b>${lr.speaker || '-'}</b> (score: ${lr.score || 0})<br>登録済み声紋: <b>${profs}</b>`;
    }
    if (s.mood_scene) {
      const m = s.mood_scene;
      document.getElementById('moodstat').innerHTML =
        `現在の気分: <b>${m.mood}</b> (スコア: ${m.score} / ${m.reason})<br>演出シーン: <b>${m.scene}</b>`;
    }
    if (s.sheets) {
      document.getElementById('openSheet').href = s.sheets.spreadsheet_url;
      document.getElementById('sheetstat').innerHTML = s.sheets.connected
        ? `状態: <b style="color:#6ee7b7;">連携中 (${s.sheets.spreadsheet_name})</b> / 履歴: <b>${s.sheets.history_count}件</b> / 記憶メモ: <b>${s.sheets.memo_count}件</b>`
        : `状態: <b>${s.sheets.configured ? '接続エラー: ' + s.sheets.last_error : '未設定 (Code.gsをデプロイしてURLを入力)'}</b>`;
    }
    const fr = s.face_result || {};
    const reg = Object.entries(s.registered_faces || {}).map(([k,v]) => `${k}(${v}枚)`).join(', ') || '未登録';
    document.getElementById('facestat').innerHTML =
      `登録済み: <b>${reg}</b><br>` +
      `検出顔: ${(fr.faces||[]).length}人 / 認識: <b>${fr.recognized_name || 'なし'}</b> (score: ${fr.best_score || 0})<br>` +
      `在席状態: <b>${fr.present ? '在席中' : '不在 (挨拶待機)'}</b>`;

    const logs = document.getElementById('logs');
    logs.innerHTML = (s.history || []).map(h => {
      const ms = Object.entries(h.metrics || {}).map(([k,v]) => `${k}=${v}ms`).join(' ');
      return `<div class="msg ${h.role}"><div>${h.text}</div><div class="meta">${h.time} [${h.role}] ${ms}</div></div>`;
    }).join('');
    logs.scrollTop = logs.scrollHeight;
  } catch (e) {}
  document.getElementById('cam').src = '/api/camera/latest.jpg?t=' + Date.now();
}
setInterval(poll, 1200);
setInterval(() => {
  const c = document.getElementById('cam');
  if (c) c.src = '/api/camera/latest.jpg?t=' + Date.now();
}, 250);
poll();
</script>
</body>
</html>
"""


@app.get("/", response_class=HTMLResponse)
def dashboard():
    return DASHBOARD_HTML
