#!/bin/bash
set -e

echo "=== [1/4] Docker グループに追加 ==="
sudo usermod -aG docker "$USER"

echo "=== [2/4] NVIDIA Container Toolkit インストール ==="
curl -fsSL https://nvidia.github.io/libnvidia-container/gpgkey \
  | sudo gpg --dearmor -o /usr/share/keyrings/nvidia-ct-keyring.gpg

curl -sL https://nvidia.github.io/libnvidia-container/stable/deb/nvidia-container-toolkit.list \
  | sed 's#deb https://#deb [signed-by=/usr/share/keyrings/nvidia-ct-keyring.gpg] https://#g' \
  | sudo tee /etc/apt/sources.list.d/nvidia-ct.list > /dev/null

sudo apt-get update -qq
sudo apt-get install -y nvidia-container-toolkit

echo "=== [3/4] Docker NVIDIA ランタイム設定 ==="
sudo nvidia-ctk runtime configure --runtime=docker
sudo systemctl restart docker

echo "=== [4/4] VOICEVOX 起動 ==="
# docker グループが有効になるまで sg で実行
sg docker -c "docker run -d --name voicevox --restart unless-stopped \
  -p 50021:50021 voicevox/voicevox_engine:cpu-ubuntu20.04-latest"

echo "=== VOICEVOX 起動待機（30秒）==="
sleep 30
curl -s http://localhost:50021/version && echo "" && echo "=== 全完了！==="
