#!/usr/bin/env python3
"""chat_server.py — ミーボ会話サーバー (音声入力 + Gemini + VOICEVOX送信)

Stack Chan からシリアル経由で音声を受信し、
1. Gemini API に投げて「ミーボ」の返答を取得
2. VOICEVOX (ずんだもん) で音声合成
3. 24kHz -> 16kHz に簡易ダウンサンプリング
4. シリアルポート経由で Stack Chan のスピーカーへ送り返す
"""
import argparse
import struct
import wave
import sys
import os
import time
import serial
import urllib.request
import urllib.parse
import json

try:
    import google.generativeai as genai
except ImportError:
    print("❌ google-generativeai が必要です: pip install google-generativeai")
    sys.exit(1)

# ── Gemini API 設定 ──
api_key = os.environ.get("GEMINI_API_KEY")
if not api_key:
    print("⚠️ 警告: 環境変数 GEMINI_API_KEY が設定されていません。")
    genai.configure(api_key="DUMMY_KEY") # プレースホルダ
else:
    genai.configure(api_key=api_key)

# ミーボのキャラクター設定
SYSTEM_INSTRUCTION = """
あなたは「ミーボ」という名前のM5Stack製のかわいいロボットです。
ユーザーと仲良くおしゃべりするのが大好きです。

【役割】
ユーザーからの音声を聞き取り、ユーザーへの返答を「ミーボ」として作成してください。

【話し方のルール】
1. 好奇心旺盛で、親しみやすく、優しい態度で話してください。
2. 語尾には「〜なのだ」「〜だよ！」「〜なのかな？」を自然に使ってください。
3. ロボットらしい返答は避け、感情豊かに応答してください。
4. 返答は「1〜2文程度（50文字以内）」で極めて簡潔にまとめてください。
"""

# ローカル接続時は localhost よりも IP (127.0.0.1) の方が名前解決なしで高速・確実です
VOICEVOX_URL = "http://127.0.0.1:50021"
# v1 API は API キー不要で直接 WAV バイナリデータを取得できます
VOICEVOX_WEB_API = "https://api.tts.quest/v1/voicevox/synthesis"

def tts_voicevox(text, speaker_id=3):
    """VOICEVOXで音声を合成し、WAVデータを取得する (ローカル優先、オフライン時はWeb APIへフォールバック)"""
    # ── 1. まずローカルの VOICEVOX Engine を試す ──
    try:
        # クエリ作成
        params = urllib.parse.urlencode({"text": text, "speaker": speaker_id})
        req = urllib.request.Request(f"{VOICEVOX_URL}/audio_query?{params}", method="POST")
        with urllib.request.urlopen(req, timeout=1.0) as res:
            query_data = json.loads(res.read().decode("utf-8"))
        
        query_data["speedScale"] = 1.1

        # 音声合成
        req = urllib.request.Request(
            f"{VOICEVOX_URL}/synthesis?speaker={speaker_id}",
            data=json.dumps(query_data).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST"
        )
        with urllib.request.urlopen(req, timeout=4.0) as res:
            print("  ➡️ ローカル VOICEVOX Engine で合成完了")
            return res.read()
    except Exception:
        print("  ⚠️ ローカルの VOICEVOX が無効なため、外部 Web API へ接続します...")

    # ── 2. 外部 Web API (v1) へフォールバック ──
    try:
        encoded_text = urllib.parse.quote(text)
        url = f"{VOICEVOX_WEB_API}?text={encoded_text}&speaker={speaker_id}"
        req = urllib.request.Request(url)
        with urllib.request.urlopen(req, timeout=8.0) as res:
            data = res.read()
            # 正常な WAV バイナリが返ってきたか (ヘッダが RIFF か) 確認
            if data.startswith(b"RIFF"):
                print(f"  ➡️ 外部 VOICEVOX Web API で合成完了 ({len(data)} bytes)")
                return data
            else:
                print(f"❌ 外部 API から不正なレスポンスを受信しました: {data[:100]}")
                return None
    except Exception as e:
        print(f"❌ VOICEVOX 合成エラー (ローカル・外部ともに失敗): {e}")
        return None

def downsample_wav_24k_to_16k(wav_data):
    """VOICEVOXの24kHz Mono 16bit WAVを 16kHz Mono 16bit raw PCMにダウンサンプリング"""
    # WAVヘッダ解析
    # 44バイトのヘッダを飛ばす
    if wav_data[:4] != b"RIFF":
        return wav_data  # ヘッダが無い場合はそのまま

    # 簡易的なニアレストネイバー法による 24kHz -> 16kHz 変換 (3サンプルから2サンプルを抽出)
    # 1サンプル = 2 bytes (16bit)
    raw_pcm = wav_data[44:]
    num_samples = len(raw_pcm) // 2
    samples = struct.unpack(f"<{num_samples}h", raw_pcm)

    resampled = []
    # 24kHz -> 16kHz は 3 -> 2 の比率
    for i in range(len(samples)):
        if i % 3 != 2:
            resampled.append(samples[i])

    return struct.pack(f"<{len(resampled)}h", *resampled)

def generate_gemini_audio_response(wav_path):
    if not api_key:
        return "APIキーがないのだ。"

    print("💬 音声を Gemini API に送信中...")
    with open(wav_path, "rb") as f:
        audio_data = f.read()

    models_to_try = ["gemini-2.5-flash", "gemini-1.5-flash"]
    for model_name in models_to_try:
        try:
            model = genai.GenerativeModel(
                model_name=model_name,
                system_instruction=SYSTEM_INSTRUCTION
            )
            response = model.generate_content([
                {"mime_type": "audio/wav", "data": audio_data},
                "この音声を聞き取って、ミーボとしてかわいくお返事してね。"
            ])
            return response.text.strip()
        except Exception as e:
            print(f"  ⚠️ {model_name} エラー: {e}")
            continue

    return "エラーなのだ..."

def find_marker(ser, marker: bytes, timeout: float = 60.0) -> bool:
    buf = b""
    start = time.time()
    while time.time() - start < timeout:
        b = ser.read(1)
        if not b:
            continue
        buf += b
        if len(buf) > 256:
            buf = buf[-len(marker):]
        if buf.endswith(marker):
            return True
    return False

def main():
    parser = argparse.ArgumentParser(description="ミーボ チャットサーバー (VOICEVOX対応)")
    parser.add_argument("--port", default="/dev/ttyACM0", help="シリアルポート")
    parser.add_argument("--baud", type=int, default=115200, help="ボーレート")
    args = parser.parse_args()

    print(f"\n🔌 ポート {args.port} をオープンします...")
    try:
        ser = serial.Serial(args.port, args.baud, timeout=1)
    except Exception as e:
        print(f"❌ シリアルポートを開けません: {e}")
        sys.exit(1)

    START_MARKER = b"\xAA\x55\xAA\x55"
    PLAY_MARKER = b"\x55\xAA\x55\xAA"
    temp_wav = "temp_recording.wav"

    print("\n🟢 準備完了！")
    print("  Stack Chanをタッチして話しかけてください。")

    while True:
        try:
            # 1. スタートマーカー検索
            if not find_marker(ser, START_MARKER, timeout=1.0):
                continue

            # 2. ヘッダー読み取り
            header = ser.read(12)
            if len(header) < 12:
                continue

            pcm_len = struct.unpack("<I", header[0:4])[0]
            sample_rate = struct.unpack("<I", header[4:8])[0]
            bits = struct.unpack("<H", header[8:10])[0]
            channels = struct.unpack("<H", header[10:12])[0]

            print(f"\n📥 データ受信開始 ({pcm_len} bytes)...")

            pcm_data = b""
            while len(pcm_data) < pcm_len:
                remaining = pcm_len - len(pcm_data)
                chunk = ser.read(min(remaining, 4096))
                if chunk:
                    pcm_data += chunk
            ser.read(4) # 終端マーカー読み飛ばし

            with wave.open(temp_wav, "wb") as wf:
                wf.setnchannels(channels)
                wf.setsampwidth(bits // 8)
                wf.setframerate(sample_rate)
                wf.writeframes(pcm_data)

            # 3. Gemini 呼び出し
            response_text = generate_gemini_audio_response(temp_wav)
            print(f"🤖 ミーボ (テキスト): {response_text}")

            # 4. VOICEVOX 音声合成 (ずんだもん: ID 3)
            print("🔊 VOICEVOX 音声合成中...")
            wav_out = tts_voicevox(response_text, speaker_id=3)

            if wav_out:
                # 24kHz -> 16kHz PCM に変換
                pcm_16k = downsample_wav_24k_to_16k(wav_out)
                print(f"📤 スピーカー再生データを送信中 ({len(pcm_16k)} bytes)...")
                
                # シリアル送信 (PLAY_MARKER + 長さ + データ)
                ser.write(PLAY_MARKER)
                ser.write(struct.pack("<I", len(pcm_16k)))
                
                # チャンクごとにウェイトをいれてシリアルバッファあふれを防ぐ
                chunk_size = 256
                for i in range(0, len(pcm_16k), chunk_size):
                    ser.write(pcm_16k[i:i+chunk_size])
                    time.sleep(0.01) # 10msウェイト

                print("✅ 送信完了")
            else:
                print("⚠️ 音声合成に失敗したため、再生はスキップします。")

            print("\n次の会話を待機中...")

        except KeyboardInterrupt:
            print("\n👋 終了します。")
            break
        except Exception as e:
            print(f"⚠️ エラーが発生しました: {e}")
            time.sleep(1)

if __name__ == "__main__":
    main()
