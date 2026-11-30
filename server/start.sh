#!/bin/bash
# ミーボ リアルタイムサーバー起動スクリプト
# GPU VOICEVOX + Cloudflare Quick Tunnel (お出かけ用 WSS) + FastAPI を自動起動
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

# ── お出かけ用 Cloudflare Quick Tunnel 自動起動 ──
CLOUDFLARED_BIN="${CLOUDFLARED_BIN:-$HOME/.local/bin/cloudflared}"
if [ -z "${MEEBO_REMOTE_URL:-}" ] && [ -x "$CLOUDFLARED_BIN" ]; then
    # 既存トンネルが生きていて URL も有効なら再利用、なければ新規起動
    EXISTING_URL=""
    if pgrep -f "cloudflared tunnel --url http://127.0.0.1:8000" >/dev/null 2>&1 && [ -f .tunnel_url ]; then
        EXISTING_URL="$(cat .tunnel_url)"
        echo "Cloudflare Tunnel already running: ${EXISTING_URL}"
    else
        pkill -f "cloudflared tunnel --url http://127.0.0.1:8000" 2>/dev/null || true
        rm -f .tunnel_url /tmp/cloudflared_meebo.log
        echo "Starting Cloudflare Quick Tunnel..."
        nohup "$CLOUDFLARED_BIN" tunnel --url http://127.0.0.1:8000 --no-autoupdate --protocol http2 > /tmp/cloudflared_meebo.log 2>&1 &
        for i in $(seq 1 20); do
            TUN_URL=$(grep -oE 'https://[a-zA-Z0-9-]+\.trycloudflare\.com' /tmp/cloudflared_meebo.log | grep -v 'api\.trycloudflare\.com' | head -n 1 || true)
            if [ -n "$TUN_URL" ]; then
                echo "$TUN_URL" > .tunnel_url
                echo "Cloudflare Tunnel ready: ${TUN_URL}"
                break
            fi
            if grep -q "failed to request quick Tunnel" /tmp/cloudflared_meebo.log 2>/dev/null; then
                echo "WARN: Cloudflare Quick Tunnel blocked by local DNS (trycloudflare.com). Set MEEBO_REMOTE_URL or allow trycloudflare.com in AdGuard."
                break
            fi
            sleep 0.5
        done
    fi
fi

source venv/bin/activate
exec uvicorn main:app --host 0.0.0.0 --port 8000
