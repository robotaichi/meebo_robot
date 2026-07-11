import httpx

VOICEVOX_URL = "http://localhost:50021"
SPEAKER_ID   = 3  # ずんだもん（ノーマル）

def synthesize(text: str) -> bytes:
    q = httpx.post(
        f"{VOICEVOX_URL}/audio_query",
        params={"text": text, "speaker": SPEAKER_ID},
        timeout=10
    ).json()
    # speedScale=0.85: ゆっくりめの自然な速さ
    # outputSamplingRate=16000: WAVを24kHzの2/3サイズに削減
    #   24kHz時: 20文字×~8300bytes≈166KB → 144KBバッファを超過 (ぶつ切り)
    #   16kHz時: 20文字×~5500bytes≈110KB → 144KB以内でぶつ切りなし
    #   ファームは wav_sr から upsample=3(16kHz→48kHz) を自動計算するので変更不要
    q["speedScale"] = 0.85
    q["outputSamplingRate"] = 16000
    q["prePhonemeLength"] = 0.0
    q["postPhonemeLength"] = 0.05
    wav = httpx.post(
        f"{VOICEVOX_URL}/synthesis",
        params={"speaker": SPEAKER_ID},
        json=q,
        timeout=30
    ).content
    return wav
