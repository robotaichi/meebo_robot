#!/usr/bin/env python3
"""receive_audio.py — Stack Chan (ミーボ) からシリアル経由で録音データを受信して WAV 保存

使い方:
  python3 receive_audio.py [--port /dev/ttyACM0] [--output recording.wav]

Stack Chan のタッチで録音→離すと自動送信される PCM データを受信し、WAV ファイルに保存する。
"""
import argparse
import struct
import wave
import sys
import time

def find_marker(ser, marker: bytes, timeout: float = 60.0) -> bool:
    """シリアルからマーカーバイト列を検索"""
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
    parser = argparse.ArgumentParser(description="ミーボ録音データ受信")
    parser.add_argument("--port", default="/dev/ttyACM0", help="シリアルポート")
    parser.add_argument("--baud", type=int, default=115200, help="ボーレート")
    parser.add_argument("--output", default="recording.wav", help="出力WAVファイル")
    args = parser.parse_args()

    try:
        import serial
    except ImportError:
        print("pyserial が必要です: pip install pyserial")
        sys.exit(1)

    print(f"ポート {args.port} で待機中... (Stack Chan をタッチして録音してください)")
    ser = serial.Serial(args.port, args.baud, timeout=1)

    START_MARKER = b"\xAA\x55\xAA\x55"
    END_MARKER = b"\x55\xAA\x55\xAA"

    count = 0
    while True:
        # スタートマーカー検索
        if not find_marker(ser, START_MARKER):
            continue

        # ヘッダー読み取り (12 bytes: length + sample_rate + bits + channels)
        header = ser.read(12)
        if len(header) < 12:
            print("ヘッダー不完全、スキップ")
            continue

        pcm_len = struct.unpack("<I", header[0:4])[0]
        sample_rate = struct.unpack("<I", header[4:8])[0]
        bits = struct.unpack("<H", header[8:10])[0]
        channels = struct.unpack("<H", header[10:12])[0]

        print(f"受信開始: {pcm_len} bytes, {sample_rate}Hz, {bits}bit, {channels}ch")

        # PCM データ受信
        pcm_data = b""
        while len(pcm_data) < pcm_len:
            remaining = pcm_len - len(pcm_data)
            chunk = ser.read(min(remaining, 4096))
            if chunk:
                pcm_data += chunk
                pct = len(pcm_data) * 100 // pcm_len
                print(f"\r  受信中: {pct}%", end="", flush=True)

        print(f"\r  受信完了: {len(pcm_data)} bytes")

        # 終端マーカー確認
        end = ser.read(4)
        if end == END_MARKER:
            print("  終端マーカー OK")
        else:
            print(f"  終端マーカー不一致: {end.hex()} (データは保存します)")

        # WAV 保存
        count += 1
        filename = args.output if count == 1 else f"recording_{count}.wav"
        with wave.open(filename, "wb") as wf:
            wf.setnchannels(channels)
            wf.setsampwidth(bits // 8)
            wf.setframerate(sample_rate)
            wf.writeframes(pcm_data)

        duration = len(pcm_data) / (sample_rate * channels * (bits // 8))
        print(f"  ✅ 保存: {filename} ({duration:.1f}秒)")
        print(f"\n次の録音を待機中... (Ctrl+C で終了)")

if __name__ == "__main__":
    main()
