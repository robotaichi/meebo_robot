/**
 * ミーボ (Meebo) Google スプレッドシート会話記憶連携 Apps Script
 *
 * 【セットアップ手順 (30秒)】
 * 1. 対象スプレッドシートを開く:
 *    https://docs.google.com/spreadsheets/d/1ssDS12qmJWC34CsJGQSWCH1LSwMWI2H17ieHqJZG0kA/edit
 * 2. メニュー「拡張機能」→「Apps Script」を開く
 * 3. このファイルの中身をすべてコピー＆貼り付けて保存 (Ctrl+S)
 * 4. 右上「デプロイ」→「新しいデプロイ」→ 種類:「ウェブアプリ」
 *    - 次のユーザーとして実行:「自分」
 *    - アクセスできるユーザー:「全員」
 * 5. 発行された「ウェブアプリ URL」をミーボ管理画面 (http://192.168.8.189:8000/) に貼り付けて保存！
 */

const CHAT_SHEET_NAME = '会話履歴';
const MEMO_SHEET_NAME = '記憶メモ';

function getOrCreateSheets_() {
  const ss = SpreadsheetApp.getActiveSpreadsheet();

  let chatSheet = ss.getSheetByName(CHAT_SHEET_NAME);
  if (!chatSheet) {
    chatSheet = ss.insertSheet(CHAT_SHEET_NAME);
    chatSheet.appendRow(['日時', 'セッションID', '発話者', '内容']);
    chatSheet.setFrozenRows(1);
  }

  let memoSheet = ss.getSheetByName(MEMO_SHEET_NAME);
  if (!memoSheet) {
    memoSheet = ss.insertSheet(MEMO_SHEET_NAME);
    memoSheet.appendRow(['更新日時', 'カテゴリ', '内容']);
    memoSheet.setFrozenRows(1);
    memoSheet.appendRow([
      Utilities.formatDate(new Date(), 'Asia/Tokyo', 'yyyy-MM-dd HH:mm:ss'),
      'プロフィール',
      'ここにミーボに覚えておいてほしいことを自由に書けます'
    ]);
  }

  return { ss, chatSheet, memoSheet };
}

function jsonOut_(obj) {
  return ContentService
    .createTextOutput(JSON.stringify(obj))
    .setMimeType(ContentService.MimeType.JSON);
}

function doGet(e) {
  try {
    const params = (e && e.parameter) ? e.parameter : {};
    const action = params.action || 'context';
    const { ss, chatSheet, memoSheet } = getOrCreateSheets_();

    if (action === 'ping') {
      return jsonOut_({
        ok: true,
        spreadsheet_name: ss.getName(),
        chat_rows: Math.max(0, chatSheet.getLastRow() - 1),
        memo_rows: Math.max(0, memoSheet.getLastRow() - 1),
      });
    }

    // 会話履歴（最大最新 200 件）と記憶メモ全件を返却
    const limit = Math.min(parseInt(params.limit || '200', 10) || 200, 500);
    const chatLast = chatSheet.getLastRow();
    let history = [];
    if (chatLast > 1) {
      const startRow = Math.max(2, chatLast - limit + 1);
      const numRows = chatLast - startRow + 1;
      const vals = chatSheet.getRange(startRow, 1, numRows, 4).getValues();
      history = vals.map(r => ({
        timestamp: String(r[0] || ''),
        session_id: String(r[1] || ''),
        role: String(r[2] || ''),
        content: String(r[3] || ''),
      })).filter(r => r.content !== '');
    }

    const memoLast = memoSheet.getLastRow();
    let memos = [];
    if (memoLast > 1) {
      const vals = memoSheet.getRange(2, 1, memoLast - 1, 3).getValues();
      memos = vals.map(r => ({
        updated_at: String(r[0] || ''),
        category: String(r[1] || ''),
        content: String(r[2] || ''),
      })).filter(r => r.content !== '');
    }

    return jsonOut_({
      ok: true,
      spreadsheet_name: ss.getName(),
      history: history,
      memos: memos,
    });
  } catch (err) {
    return jsonOut_({ ok: false, error: String(err) });
  }
}

function doPost(e) {
  try {
    const body = JSON.parse(e.postData.contents || '{}');
    const action = body.action || 'append_chat';
    const { chatSheet, memoSheet } = getOrCreateSheets_();
    const nowStr = body.timestamp || Utilities.formatDate(new Date(), 'Asia/Tokyo', 'yyyy-MM-dd HH:mm:ss');

    if (action === 'append_chat') {
      const rows = Array.isArray(body.rows) ? body.rows : [body];
      for (const row of rows) {
        chatSheet.appendRow([
          row.timestamp || nowStr,
          row.session_id || '',
          row.role || '',
          row.content || '',
        ]);
      }
      return jsonOut_({ ok: true, appended: rows.length, chat_rows: Math.max(0, chatSheet.getLastRow() - 1) });
    }

    if (action === 'add_memo') {
      memoSheet.appendRow([
        nowStr,
        body.category || 'メモ',
        body.content || '',
      ]);
      return jsonOut_({ ok: true, memo_rows: Math.max(0, memoSheet.getLastRow() - 1) });
    }

    return jsonOut_({ ok: false, error: 'unknown action' });
  } catch (err) {
    return jsonOut_({ ok: false, error: String(err) });
  }
}
