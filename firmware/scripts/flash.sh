#!/bin/bash
# flash.sh — ミーボ ファームウェア ビルド & 書き込み & モニタ
# 使い方:
#   ./flash.sh          ビルド + 書き込み + モニタ
#   ./flash.sh build    ビルドのみ
#   ./flash.sh monitor  モニタのみ
#   ./flash.sh clean    フルクリーン + ビルド + 書き込み

set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
FW_DIR="$SCRIPT_DIR/../firmware"
PORT="${MEEBOT_PORT:-/dev/ttyACM0}"

# ESP-IDF 環境読み込み
if [ -z "$IDF_PATH" ]; then
    echo "🔧 ESP-IDF 環境を読み込み中..."
    source "$HOME/esp/esp-idf/export.sh" > /dev/null 2>&1
fi

# ポートの権限設定
fix_port() {
    if [ -e "$PORT" ] && [ ! -w "$PORT" ]; then
        echo "🔑 $PORT の権限を設定..."
        sudo chmod 666 "$PORT"
    fi
}

cd "$FW_DIR"

case "${1:-flash}" in
    build)
        echo "👉 ソースファイルのタイムスタンプを更新..."
        touch "$FW_DIR"/main/*.c "$FW_DIR"/main/*.h 2>/dev/null || true
        echo "🔨 ビルド中..."
        idf.py build
        echo "✅ ビルド完了"
        ;;
    monitor)
        fix_port
        echo "📺 モニタ起動 (Ctrl+] で終了)"
        idf.py -p "$PORT" monitor
        ;;
    clean)
        echo "🧹 フルクリーン..."
        rm -f sdkconfig
        idf.py fullclean
        idf.py set-target esp32s3
        echo "🔨 ビルド中..."
        idf.py build
        fix_port
        echo "🚀 書き込み + モニタ"
        idf.py -p "$PORT" flash monitor
        ;;
    flash|"")
        echo "👉 ソースファイルのタイムスタンプを更新..."
        touch "$FW_DIR"/main/*.c "$FW_DIR"/main/*.h 2>/dev/null || true
        echo "🔨 ビルド中..."
        idf.py build
        fix_port
        echo "🚀 書き込み + モニタ"
        idf.py -p "$PORT" flash monitor
        ;;
    *)
        echo "使い方: $0 [build|flash|monitor|clean]"
        echo "  環境変数 MEEBOT_PORT でポート変更可 (デフォルト: /dev/ttyACM0)"
        exit 1
        ;;
esac
