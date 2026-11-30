# 変更履歴・ロールバック記録 (CHANGELOG)

このファイルは「ミーボ (Meebo)」のすべての変更履歴と、任意の時点へ安全にロールバックするための手順を記録します。

## ロールバック手順（共通）

特定のタグまたはコミットへ戻す場合：

```bash
# 変更履歴のタグ一覧を確認
git tag -l

# 指定したタグの状態へ戻す（作業ツリーを完全復元）
git checkout <タグ名>
# または main ブランチを指定コミットまで巻き戻す場合:
# git reset --hard <コミットハッシュまたはタグ名>

# もし firmware/main/meebo_config.h がプレースホルダーに戻った場合は、
# ローカル環境に合わせて WiFi SSID/PASS とサーバーIPを設定してください。
```

---

## 履歴一覧

### [Baseline] 2026-11-30 22:57 — リアルタイム化・顔認識実装前のバックアップ
- **Git タグ**: `backup/pre-realtime-v2` (コミット `23a1fd8`)
- **内容**:
  - `main` ブランチの最新コミット (`23a1fd8`: ローカルサーバー HTTP POST 版) にロールバック用タグ `backup/pre-realtime-v2` を付与。
  - 作業開始時にワークスペース上に存在していた未コミット差分（Gemini API 直結の試験実装）を [docs/rollback_patches/2026-11-30_pre_v2_gemini_direct_wip.patch](docs/rollback_patches/2026-11-30_pre_v2_gemini_direct_wip.patch) に退避（`meebo_config.h` の機密情報は除外）。
- **ロールバック方法**:
  - HTTPローカルサーバー版 (`23a1fd8`) へ戻す: `git reset --hard backup/pre-realtime-v2`
  - 直前の Gemini 直結 WIP 版へ戻す: `git reset --hard backup/pre-realtime-v2 && git apply docs/rollback_patches/2026-11-30_pre_v2_gemini_direct_wip.patch`
