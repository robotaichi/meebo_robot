# ミーボ (Meebo) 24時間稼働クラウドサーバー (Render / Google Cloud Run / Docker 共通)
# 自宅 GPU サーバーと完全同一の VOICEVOX ずんだもん (speaker=3, 24kHz) を 512MB 枠内で自前稼働
FROM python:3.11-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    PORT=8080 \
    MALLOC_ARENA_MAX=2 \
    OMP_NUM_THREADS=2 \
    VOICEVOX_THREADS=2 \
    VOICEVOX_DIR=/opt/voicevox

# curl (VOICEVOX アセット取得) + ffmpeg (フォールバック TTS 用)
RUN apt-get update && apt-get install -y --no-install-recommends curl ffmpeg ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# VOICEVOX Core 0.17.1 (CPU / ONNX Runtime 1.17.3 + OpenJTalk 辞書 + ずんだもん 0.vvm のみ最小導入)
RUN mkdir -p ${VOICEVOX_DIR}/ort ${VOICEVOX_DIR}/dict ${VOICEVOX_DIR}/models \
    && curl -fsSL https://github.com/VOICEVOX/onnxruntime-builder/releases/download/voicevox_onnxruntime-1.17.3/voicevox_onnxruntime-linux-x64-1.17.3.tgz \
       | tar -xz -C ${VOICEVOX_DIR}/ort --strip-components=1 \
    && curl -fsSL https://downloads.sourceforge.net/open-jtalk/open_jtalk_dic_utf_8-1.11.tar.gz \
       | tar -xz -C ${VOICEVOX_DIR}/dict \
    && curl -fsSL -o ${VOICEVOX_DIR}/models/0.vvm \
       https://github.com/VOICEVOX/voicevox_vvm/raw/main/vvms/0.vvm \
    && pip install --no-cache-dir \
       https://github.com/VOICEVOX/voicevox_core/releases/download/0.17.1/voicevox_core-0.17.1-cp310-abi3-manylinux_2_34_x86_64.whl

# 非 root ユーザー (UID 1000: Hugging Face Spaces 準拠) で実行
RUN useradd --create-home -u 1000 --shell /bin/bash meebo
WORKDIR /app

COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY security.py games.py scheduler.py app.py ./
RUN chown -R meebo:meebo /app ${VOICEVOX_DIR}

USER meebo
EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --start-period=15s --retries=3 \
    CMD python -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/healthz', timeout=3)"

CMD ["sh", "-c", "uvicorn app:app --host 0.0.0.0 --port ${PORT:-8080} --proxy-headers --forwarded-allow-ips='*' --ws-max-size 262144"]
