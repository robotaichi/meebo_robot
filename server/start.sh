#!/bin/bash
# ミーボ リアルタイムサーバー起動スクリプト (GPU VOICEVOX 自動起動付き)
set -e
cd "$(dirname "$0")"

GPU_VV_BIN="${MEEBO_GPU_VOICEVOX_BIN:-/home/taichi/voicevox_engine-linux-nvidia-0.14.4.7z/linux-nvidia/run}"
GPU_VV_PORT=50022

if [ -x "$GPU_VV_BIN" ]; then
    if ! curl -sf "http://127.0.0.1:${GPU_VV_PORT}/version" >/dev/null 2>&1; then
        echo "Starting GPU VOICEVOX on port ${GPU_VV_PORT}..."
        nohup "$GPU_VV_BIN" --use_gpu --host 127.0.0.1 --port "${GPU_VV_PORT}" > /tmp/voicevox_gpu.log 2>&1 &
        for i in $(seq 1 30); do
            if curl -sf "http://127.0.0.1:${GPU_VV_PORT}/version" >/dev/null 2>&1; then
                echo "GPU VOICEVOX ready!"
                break
            fi
            sleep 0.5
        done
    else
        echo "GPU VOICEVOX already running on port ${GPU_VV_PORT}"
    fi
fi

source venv/bin/activate
exec uvicorn main:app --host 0.0.0.0 --port 8000
