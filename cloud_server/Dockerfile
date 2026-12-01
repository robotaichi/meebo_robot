# ミーボ (Meebo) 24時間稼働クラウドサーバー (Render / Google Cloud Run / Docker 共通)
FROM python:3.11-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    PORT=8080

# edge-tts / gTTS の MP3 -> 24kHz PCM16 変換用 ffmpeg のみ追加 (最小構成)
RUN apt-get update && apt-get install -y --no-install-recommends ffmpeg ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# 非 root ユーザーで実行 (コンテナ権限最小化)
RUN useradd --create-home --shell /bin/bash meebo
WORKDIR /app

COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY security.py games.py app.py ./
RUN chown -R meebo:meebo /app

USER meebo
EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD python -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/healthz', timeout=3)"

CMD ["sh", "-c", "uvicorn app:app --host 0.0.0.0 --port ${PORT:-8080} --proxy-headers --forwarded-allow-ips='*' --ws-max-size 262144"]
