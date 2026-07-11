import logging
import struct
import wave
import io
from contextlib import asynccontextmanager
from fastapi import FastAPI, UploadFile, File, HTTPException, BackgroundTasks
from fastapi.responses import Response
import memory, stt, llm, tts

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
log = logging.getLogger("miibo")

def _make_silent_wav(duration_sec=1, rate=16000) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, 'w') as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(struct.pack('<' + 'h' * (rate * duration_sec), *([0] * rate * duration_sec)))
    return buf.getvalue()

@asynccontextmanager
async def lifespan(app):
    # 起動時に Whisper と LLM を暖機して初回リクエストを高速化
    log.info("Warming up Whisper (CUDA init)...")
    stt.transcribe(_make_silent_wav())
    log.info("Warming up LLM...")
    llm.generate("テスト", [], [])
    log.info("Warming up VOICEVOX...")
    tts.synthesize("テスト")
    log.info("Warmup complete — ready!")
    yield

app = FastAPI(lifespan=lifespan)
db = memory.init_db()
session_id = memory.new_session(db)
log.info(f"Started session_id={session_id}")

@app.get("/health")
def health():
    return {"status": "ok", "session_id": session_id}

@app.post("/chat")
async def chat(audio: UploadFile = File(...), background_tasks: BackgroundTasks = None):
    wav_bytes = await audio.read()
    if len(wav_bytes) < 44:
        raise HTTPException(status_code=400, detail="empty audio")

    log.info(f"recv {len(wav_bytes)} bytes audio")

    transcript = stt.transcribe(wav_bytes)
    log.info(f"STT: {transcript!r}")
    if not transcript:
        raise HTTPException(status_code=422, detail="could not transcribe audio")

    past   = memory.search_memory(transcript)
    recent = memory.get_recent(db, session_id)
    log.info(f"memory: past={len(past)} recent={len(recent)}")

    reply = llm.generate(transcript, past, recent)
    log.info(f"LLM: {reply!r}")

    wav_out = tts.synthesize(reply)
    log.info(f"TTS: {len(wav_out)} bytes")

    # 記憶保存はレスポンス送信後にバックグラウンドで実行 (~3.3s を削減)
    background_tasks.add_task(memory.save_message, db, session_id, "user",      transcript)
    background_tasks.add_task(memory.save_message, db, session_id, "assistant", reply)

    # レスポンス形式: [2バイト LE: テキスト長][UTF-8テキスト][WAVバイト列]
    # M5Stack 側でテキストを先に読み出してから WAV を再生する
    reply_bytes = reply.encode("utf-8")
    text_len = len(reply_bytes).to_bytes(2, "little")
    return Response(
        content=text_len + reply_bytes + wav_out,
        media_type="application/octet-stream"
    )
