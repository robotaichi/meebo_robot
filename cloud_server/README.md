---
title: Meebo Cloud Server
emoji: 🤖
colorFrom: blue
colorTo: indigo
sdk: docker
app_port: 8080
pinned: false
---

# ミーボ (Meebo) 24時間稼働クラウドサーバー (PC電源OFF対応)

自宅PCの電源がOFFでも、ミーボが **24時間いつでもクラウド経由 (TLS/WSS暗号化)** で会話・じゃんけん・しりとり・天気・時刻・バッテリー確認・Googleスプレッドシート記録を行える軽量サーバーです。

自宅PCの電源がONのときは **自宅LAN (GPU)** を自動優先し、PCがOFFになると **6秒で自動的にクラウドへ切り替え** ます（CoreS3 画面右上のサーバーアイコンが 緑=自宅LAN / 水色=クラウドWSS で表示されます）。

---

## 実装済みセキュリティ対策

| 対策 | 内容 |
|---|---|
| **暗号化通信 (TLS 1.3 / WSS)** | Render / Cloud Run / Cloudflare の HTTPS・WSS を必須化 (`ENFORCE_HTTPS=1`)、HSTS付与 |
| **定数時間トークン認証** | `MEEBO_AUTH_TOKEN` 未設定時はフェイルクローズで全接続拒否、`hmac.compare_digest` 照合 |
| **DDoS / フラッド対策** | 実IP (`CF-Connecting-IP` / `X-Forwarded-For`) 単位のスライディングウィンドウ制限 (`90 HTTP/min`, `12 WS/min`) |
| **ブルートフォース自動BAN** | 5回連続認証失敗で該当IPを **15分間自動ブロック (`HTTP 429` / `WS 4429`)** |
| **ペイロード・接続枯渇防御** | WS 同時接続1台制限、テキスト上限 8KB / バイナリ上限 160KB / 120フレーム毎秒上限 |
| **コンテナ最小権限** | 非 root ユーザー (`meebo`) 実行、Swagger UI (`/docs`) 無効化、セキュリティヘッダー完備 |

---

## 3分でできる無料デプロイ手順 (Render 無料枠 + Cloudflare 保護)

### ステップ 1: Render へ無料デプロイ
1. [Render](https://render.com/) に GitHub アカウントでログイン
2. **New + → Blueprint** を選び、リポジトリ `robotaichi/meebo_robot` を選択（`cloud_server/render.yaml` が自動認識されます）
3. 環境変数を入力してデプロイ：
   - `GEMINI_API_KEY`: Google AI Studio の無料 API キー
   - `MEEBO_AUTH_TOKEN`: 自動生成された長いランダム文字列（メモしておく！）
   - `SHEETS_WEBAPP_URL` *(任意)*: 既存の Google スプレッドシート GAS URL（入れるとPC OFF時も同じスプレッドシートに会話が記録されます）
4. デプロイ完了後、URL（例: `https://meebo-cloud-server.onrender.com`）が発行されます。

### ステップ 2: CoreS3 へクラウドURLを自動同期 (どちらか一方だけでOK！)
- **方法A（おすすめ・再ビルド不要）**: 自宅PCで以下を1回実行し、ミーボが自宅LANに繋がると自動で NVS に永続保存されます！
  ```bash
  echo "wss://あなたのRenderURL/ws/meebo?token=あなたのMEEBO_AUTH_TOKEN" > /home/taichi/meebo-robot/server/.cloud_ws_url
  ```
- **方法B（ファームウェア固定）**: `firmware/main/meebo_config.h` に以下を追記してフラッシュ：
  ```c
  #define MEEBO_CLOUD_WS_URL "wss://あなたのRenderURL/ws/meebo?token=あなたのMEEBO_AUTH_TOKEN"
  ```

### ステップ 3: (推奨) Cloudflare でさらに強固な DDoS / WAF 防御を追加
独自ドメインを Cloudflare DNS (Proxy ON = オレンジ雲) で Render / Cloud Run に向けると、エッジ層で **L3/L4/L7 DDoS 自動緩和 + Bot Fight Mode + WAF レート制限** が無料で有効になります。

---

## ローカル Docker 動作確認コマンド
```bash
docker build -t meebo-cloud ./cloud_server
docker run --rm -p 8080:8080 \
  -e MEEBO_AUTH_TOKEN="test-secret-token" \
  -e GEMINI_API_KEY="YOUR_KEY" \
  -e ENFORCE_HTTPS="0" \
  meebo-cloud
```
