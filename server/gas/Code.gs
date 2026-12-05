/**
 * ミーボ (Meebo) Google スプレッドシート統合コントロールセンター (GAS v2)
 *
 * 【このスプレッドシートだけで完結できること】
 *  1. 「ステータス」シート : 接続状態・実測バッテリー・Wi-Fi・天気・気分・最新話者をリアルタイム表示
 *  2. 「設定」シート       : 呼び名・VAD感度・顔認識閾値・声紋閾値・自動補完ON/OFF・天気都市を直接編集
 *  3. 「リモコン」シート   : 発話テスト・気分変更・イベント演出・声紋/顔登録をシートや上部メニューから実行
 *  4. 「会話履歴」シート   : 会話ログを自動保存（発話者は meebo / 話者名）
 *  5. 「記憶メモ」シート   : ミーボにずっと覚えていてほしい情報を自由に記入
 *  6. 「言い間違い辞書」   : 音声認識の誤変換→正しい言葉を自由に登録（即反映）
 *
 * 【アップデート手順 (15秒)】
 *  1. スプレッドシートのメニュー「拡張機能」→「Apps Script」を開く
 *  2. このコードで全上書きして保存 (Ctrl+S)
 *  3. 右上「デプロイ」→「デプロイを管理」→ 鉛筆アイコン(編集) → バージョン「新バージョン」→「デプロイ」
 *     （※ 既存のウェブアプリ URL がそのまま維持されます！）
 *  4. スプレッドシートをリロードすると、上部メニューに「🤖 ミーボ操作」が表示されます！
 */

const SHEET_STATUS  = 'ステータス';
const SHEET_CONFIG  = '設定';
const SHEET_REMOTE  = 'リモコン';
const SHEET_CHAT    = '会話履歴';
const SHEET_MEMO    = '記憶メモ';
const SHEET_DICT    = '言い間違い辞書';
const SHEET_SONGS   = '曲リスト';

const DEFAULT_SETTINGS = [
  ['デフォルト呼び名',         'たいち',  '声紋未登録のときにミーボが呼ぶ名前'],
  ['ロボット名',               'ミーボ',  'ロボット自身の名前'],
  ['VAD_人声確率閾値',         0.45,     '低いほど反応しやすい (0.35〜0.85, 推奨 0.45)'],
  ['VAD_最小音量RMS',          0.014,    '低いほど小さな声でも反応 (0.005〜0.08, 推奨 0.014)'],
  ['顔認識_類似度閾値',        0.38,     '顔一致の厳しさ (0.25〜0.65, 推奨 0.38)'],
  ['顔認識_不在判定秒',        60,       '何秒いなくなったら「おかえり」を言うか (秒)'],
  ['顔認識_連続確定フレーム',  2,        '何回連続で見えたら本人確定するか (1〜5)'],
  ['声紋識別_類似度閾値',      0.52,     '声で人を判別する厳しさ (0.40〜0.75, 推奨 0.52)'],
  ['音声認識_自動補完修正',    'ON',     '聞き間違い・言い間違いを AI が自動修正 (ON / OFF)'],
  ['天気_都市名',              '自動',   '「自動」なら現在地、都市名(例: 大阪)なら固定表示'],
];

const DEFAULT_DICT = [
  ['イーヴァ',       'ミーボ',       'ミーボの聞き間違い'],
  ['口ブレ',         '口笛',         '口笛の聞き間違い'],
  ['こっちで拭いて', '口笛吹いて',   '口笛吹いての聞き間違い'],
  ['グッチVF',       '口笛吹いて',   '口笛吹いての聞き間違い'],
  ['今のキム',       '今の気分',     '気分の聞き間違い'],
  ['どれ身',         'ドレミ',       'ドレミの歌の聞き間違い'],
  ['ギラギラ星',     'きらきら星',   'きらきら星の聞き間違い'],
  ['キラキラ星',     'きらきら星',   '表記ゆれ統一'],
];

function nowJst_() {
  return Utilities.formatDate(new Date(), 'Asia/Tokyo', 'yyyy-MM-dd HH:mm:ss');
}

function styleHeader_(sheet, numCols, bgHex) {
  const rng = sheet.getRange(1, 1, 1, numCols);
  rng.setBackground(bgHex || '#1e293b')
     .setFontColor('#ffffff')
     .setFontWeight('bold');
  sheet.setFrozenRows(1);
}

function getOrCreateSheets_() {
  const ss = SpreadsheetApp.getActiveSpreadsheet();

  // 1. ステータス
  let statusSheet = ss.getSheetByName(SHEET_STATUS);
  if (!statusSheet) {
    statusSheet = ss.insertSheet(SHEET_STATUS, 0);
    statusSheet.appendRow(['項目', '現在の状態', '更新時刻']);
    styleHeader_(statusSheet, 3, '#0f172a');
    statusSheet.setColumnWidth(1, 200);
    statusSheet.setColumnWidth(2, 420);
    statusSheet.setColumnWidth(3, 170);
  }

  // 2. 設定
  let configSheet = ss.getSheetByName(SHEET_CONFIG);
  if (!configSheet) {
    configSheet = ss.insertSheet(SHEET_CONFIG, 1);
    configSheet.appendRow(['項目', '設定値', '説明']);
    styleHeader_(configSheet, 3, '#1d4ed8');
    for (const row of DEFAULT_SETTINGS) configSheet.appendRow(row);
    configSheet.setColumnWidth(1, 210);
    configSheet.setColumnWidth(2, 140);
    configSheet.setColumnWidth(3, 380);
  }

  // 3. リモコン
  let remoteSheet = ss.getSheetByName(SHEET_REMOTE);
  if (!remoteSheet) {
    remoteSheet = ss.insertSheet(SHEET_REMOTE, 2);
    remoteSheet.appendRow(['コマンド', 'パラメータ', '状態', '結果・日時']);
    styleHeader_(remoteSheet, 4, '#059669');
    remoteSheet.appendRow(['発話テスト', 'こんにちは、ミーボだよ！', '完了(見本)', '状態を「待機中」にすると実行されます']);
    remoteSheet.setColumnWidth(1, 150);
    remoteSheet.setColumnWidth(2, 280);
    remoteSheet.setColumnWidth(3, 120);
    remoteSheet.setColumnWidth(4, 260);
  }

  // 4. 会話履歴
  let chatSheet = ss.getSheetByName(SHEET_CHAT);
  if (!chatSheet) {
    chatSheet = ss.insertSheet(SHEET_CHAT);
    chatSheet.appendRow(['日時', 'セッションID', '発話者', '内容']);
    styleHeader_(chatSheet, 4, '#334155');
    chatSheet.setColumnWidth(1, 170);
    chatSheet.setColumnWidth(2, 100);
    chatSheet.setColumnWidth(3, 110);
    chatSheet.setColumnWidth(4, 480);
  }

  // 5. 記憶メモ
  let memoSheet = ss.getSheetByName(SHEET_MEMO);
  if (!memoSheet) {
    memoSheet = ss.insertSheet(SHEET_MEMO);
    memoSheet.appendRow(['更新日時', 'カテゴリ', '内容']);
    styleHeader_(memoSheet, 3, '#7c3aed');
    memoSheet.appendRow([nowJst_(), 'プロフィール', 'ここにミーボに覚えておいてほしいことを自由に書けます']);
    memoSheet.setColumnWidth(1, 170);
    memoSheet.setColumnWidth(2, 140);
    memoSheet.setColumnWidth(3, 460);
  }

  // 6. 言い間違い辞書
  let dictSheet = ss.getSheetByName(SHEET_DICT);
  if (!dictSheet) {
    dictSheet = ss.insertSheet(SHEET_DICT);
    dictSheet.appendRow(['誤認識パターン', '正しい言葉', 'メモ']);
    styleHeader_(dictSheet, 3, '#b45309');
    for (const row of DEFAULT_DICT) dictSheet.appendRow(row);
    dictSheet.setColumnWidth(1, 180);
    dictSheet.setColumnWidth(2, 180);
    dictSheet.setColumnWidth(3, 280);
  }

  // 7. 曲リスト (好きなアーティストやカスタム曲を楽譜登録可能)
  let songsSheet = ss.getSheetByName(SHEET_SONGS);
  if (!songsSheet) {
    songsSheet = ss.insertSheet(SHEET_SONGS);
    songsSheet.appendRow(['曲名', 'アーティスト', 'BPM', 'スコア (モーラ:音名:拍数)']);
    styleHeader_(songsSheet, 4, '#be185d');
    songsSheet.appendRow([
      'サンプル曲',
      'ミーボ',
      116,
      'ど:C4:0.5 れ:D4:0.5 み:E4:0.5 ふぁ:F4:0.5 そ:G4:0.5 ら:A4:0.5 し:B4:0.5 ど:C5:1.0'
    ]);
    songsSheet.setColumnWidth(1, 160);
    songsSheet.setColumnWidth(2, 140);
    songsSheet.setColumnWidth(3, 70);
    songsSheet.setColumnWidth(4, 520);
  }

  return { ss, statusSheet, configSheet, remoteSheet, chatSheet, memoSheet, dictSheet, songsSheet };
}

// ── スプレッドシート上部カスタムメニュー (🤖 ミーボ操作) ──

function onOpen() {
  const ui = SpreadsheetApp.getUi();
  ui.createMenu('🤖 ミーボ操作')
    .addItem('🔊 ミーボにしゃべらせる...', 'menuSpeak_')
    .addItem('🎵 口笛を吹かせる', 'menuWhistle_')
    .addSeparator()
    .addItem('💤 おやすみモード ON（反応停止）', 'menuSleepOn_')
    .addItem('☀️ おやすみ解除（起こす）', 'menuSleepOff_')
    .addSeparator()
    .addSubMenu(ui.createMenu('🎭 気分を変える')
      .addItem('😊 ごきげん（笑顔）', 'menuMoodHappy_')
      .addItem('😢 悲しい（泣く）', 'menuMoodSad_')
      .addItem('😠 怒る（プンプン）', 'menuMoodAngry_')
      .addItem('😐 ふつうに戻す', 'menuMoodNormal_'))
    .addSubMenu(ui.createMenu('✨ イベント・天気演出')
      .addItem('🎉 お祝い（クラッカー＆紙吹雪）', 'menuSceneCelebrate_')
      .addItem('🎂 誕生日', 'menuSceneBirthday_')
      .addItem('🎄 クリスマス', 'menuSceneChristmas_')
      .addItem('🎋 七夕', 'menuSceneTanabata_')
      .addItem('🌙 夜空', 'menuSceneNight_')
      .addItem('☀️ 快晴・鳥が飛ぶ', 'menuSceneSunny_')
      .addItem('☔ 雨・傘をさす', 'menuSceneRain_')
      .addItem('🌀 台風・目が回る', 'menuSceneTyphoon_')
      .addItem('✖ 演出クリア', 'menuSceneNone_'))
    .addSeparator()
    .addItem('🗣️ 今の声を声紋登録...', 'menuRegVoice_')
    .addItem('📸 カメラの顔を登録...', 'menuRegFace_')
    .addItem('👋 おかえりテスト（不在リセット）', 'menuResetPresence_')
    .addSeparator()
    .addItem('🔄 過去の assistant を meebo に一括変換', 'menuMigrateMeebo_')
    .addItem('🛠️ 全シートを初期化・見やすく整形', 'menuInitSheets_')
    .addToUi();
}

function enqueueCommand_(cmd, param) {
  const { remoteSheet } = getOrCreateSheets_();
  remoteSheet.appendRow([cmd, param || '', '待機中', 'キュー追加: ' + nowJst_()]);
  SpreadsheetApp.getActiveSpreadsheet().toast('ミーボへ送信予約しました（数秒以内に実行されます）', '🤖 ミーボ操作', 4);
}

function menuSpeak_() {
  const ui = SpreadsheetApp.getUi();
  const res = ui.prompt('🔊 ミーボにしゃべらせる', '話させたいセリフを入力してください:', ui.ButtonSet.OK_CANCEL);
  if (res.getSelectedButton() === ui.Button.OK && res.getResponseText().trim()) {
    enqueueCommand_('発話テスト', res.getResponseText().trim());
  }
}
function menuWhistle_()        { enqueueCommand_('気分変更', 'whistle'); }
function menuSleepOn_()        { enqueueCommand_('おやすみモード', 'ON'); }
function menuSleepOff_()       { enqueueCommand_('おやすみモード', 'OFF'); }
function menuMoodHappy_()      { enqueueCommand_('気分変更', 'happy'); }
function menuMoodSad_()        { enqueueCommand_('気分変更', 'sad'); }
function menuMoodAngry_()      { enqueueCommand_('気分変更', 'angry'); }
function menuMoodNormal_()     { enqueueCommand_('気分変更', 'normal'); }
function menuSceneCelebrate_() { enqueueCommand_('イベント演出', 'celebrate'); }
function menuSceneBirthday_()  { enqueueCommand_('イベント演出', 'birthday'); }
function menuSceneChristmas_() { enqueueCommand_('イベント演出', 'christmas'); }
function menuSceneTanabata_()  { enqueueCommand_('イベント演出', 'tanabata'); }
function menuSceneNight_()     { enqueueCommand_('イベント演出', 'night'); }
function menuSceneSunny_()     { enqueueCommand_('イベント演出', 'sunny'); }
function menuSceneRain_()      { enqueueCommand_('イベント演出', 'rain'); }
function menuSceneTyphoon_()   { enqueueCommand_('イベント演出', 'typhoon'); }
function menuSceneNone_()      { enqueueCommand_('イベント演出', 'none'); }

function menuRegVoice_() {
  const ui = SpreadsheetApp.getUi();
  const res = ui.prompt('🗣️ 声紋登録', '直前に話しかけた人の呼び名を入力してください（例: お母さん）:', ui.ButtonSet.OK_CANCEL);
  if (res.getSelectedButton() === ui.Button.OK && res.getResponseText().trim()) {
    enqueueCommand_('声紋登録', res.getResponseText().trim());
  }
}

function menuRegFace_() {
  const ui = SpreadsheetApp.getUi();
  const res = ui.prompt('📸 顔登録', 'カメラに映っている人の呼び名を入力してください（例: たいち）:', ui.ButtonSet.OK_CANCEL);
  if (res.getSelectedButton() === ui.Button.OK && res.getResponseText().trim()) {
    enqueueCommand_('顔登録', res.getResponseText().trim());
  }
}

function menuResetPresence_() { enqueueCommand_('おかえりテスト', ''); }

function menuInitSheets_() {
  getOrCreateSheets_();
  SpreadsheetApp.getActiveSpreadsheet().toast('全6シートの準備が完了しました！', '🤖 ミーボ操作', 4);
}

function migrateAssistantToMeebo_(chatSheet) {
  const lastRow = chatSheet.getLastRow();
  if (lastRow <= 1) return 0;
  const rng = chatSheet.getRange(2, 3, lastRow - 1, 1);
  const vals = rng.getValues();
  let changed = 0;
  for (let i = 0; i < vals.length; i++) {
    if (String(vals[i][0]).trim().toLowerCase() === 'assistant') {
      vals[i][0] = 'meebo';
      changed++;
    }
  }
  if (changed > 0) rng.setValues(vals);
  return changed;
}

function menuMigrateMeebo_() {
  const { chatSheet } = getOrCreateSheets_();
  const n = migrateAssistantToMeebo_(chatSheet);
  SpreadsheetApp.getActiveSpreadsheet().toast(n + ' 件の「assistant」を「meebo」に変換しました！', '🤖 ミーボ操作', 5);
}

// ── Web App API (Meebo サーバー <-> スプレッドシート双方向同期) ──

function jsonOut_(obj) {
  return ContentService
    .createTextOutput(JSON.stringify(obj))
    .setMimeType(ContentService.MimeType.JSON);
}

function doGet(e) {
  try {
    const params = (e && e.parameter) ? e.parameter : {};
    const action = params.action || 'context';
    const { ss, configSheet, remoteSheet, chatSheet, memoSheet, dictSheet, songsSheet } = getOrCreateSheets_();

    if (action === 'ping') {
      return jsonOut_({
        ok: true,
        version: 3,
        spreadsheet_name: ss.getName(),
        chat_rows: Math.max(0, chatSheet.getLastRow() - 1),
        memo_rows: Math.max(0, memoSheet.getLastRow() - 1),
      });
    }

    // 1. 会話履歴 (最新 limit 件)
    const limit = Math.min(parseInt(params.limit || '200', 10) || 200, 500);
    const chatLast = chatSheet.getLastRow();
    let history = [];
    if (chatLast > 1) {
      const startRow = Math.max(2, chatLast - limit + 1);
      const vals = chatSheet.getRange(startRow, 1, chatLast - startRow + 1, 4).getValues();
      history = vals.map(r => ({
        timestamp: String(r[0] || ''),
        session_id: String(r[1] || ''),
        role: String(r[2] || ''),
        content: String(r[3] || ''),
      })).filter(r => r.content !== '');
    }

    // 2. 記憶メモ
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

    // 3. 設定
    const settings = {};
    const cfgLast = configSheet.getLastRow();
    if (cfgLast > 1) {
      const vals = configSheet.getRange(2, 1, cfgLast - 1, 2).getValues();
      for (const r of vals) {
        const k = String(r[0] || '').trim();
        if (k) settings[k] = r[1];
      }
    }

    // 4. 言い間違い辞書
    const corrections = [];
    const dictLast = dictSheet.getLastRow();
    if (dictLast > 1) {
      const vals = dictSheet.getRange(2, 1, dictLast - 1, 2).getValues();
      for (const r of vals) {
        const src = String(r[0] || '').trim();
        const dst = String(r[1] || '').trim();
        if (src && dst) corrections.push([src, dst]);
      }
    }

    // 5. リモコン待機中コマンド
    const commands = [];
    const remLast = remoteSheet.getLastRow();
    if (remLast > 1) {
      const vals = remoteSheet.getRange(2, 1, remLast - 1, 3).getValues();
      for (let i = 0; i < vals.length; i++) {
        const st = String(vals[i][2] || '').trim();
        if (st === '待機中' || st.toLowerCase() === 'pending') {
          commands.push({
            row: i + 2,
            command: String(vals[i][0] || '').trim(),
            param: String(vals[i][1] || '').trim(),
          });
        }
      }
    }

    // 6. 曲リスト
    const songs = [];
    const songLast = songsSheet.getLastRow();
    if (songLast > 1) {
      const vals = songsSheet.getRange(2, 1, songLast - 1, 4).getValues();
      for (const r of vals) {
        const title = String(r[0] || '').trim();
        const score = String(r[3] || '').trim();
        if (title && score && title !== 'サンプル曲') {
          songs.push({
            title: title,
            artist: String(r[1] || '').trim(),
            bpm: parseFloat(r[2]) || 116,
            score: score,
          });
        }
      }
    }

    return jsonOut_({
      ok: true,
      version: 3,
      spreadsheet_name: ss.getName(),
      history: history,
      memos: memos,
      settings: settings,
      corrections: corrections,
      commands: commands,
      songs: songs,
    });
  } catch (err) {
    return jsonOut_({ ok: false, error: String(err) });
  }
}

function doPost(e) {
  try {
    const body = JSON.parse(e.postData.contents || '{}');
    const action = body.action || 'append_chat';
    const { statusSheet, remoteSheet, chatSheet, memoSheet } = getOrCreateSheets_();
    const nowStr = body.timestamp || nowJst_();

    if (action === 'append_chat') {
      const rows = Array.isArray(body.rows) ? body.rows : [body];
      for (const row of rows) {
        let role = String(row.role || '');
        if (role.toLowerCase() === 'assistant') role = 'meebo';
        chatSheet.appendRow([
          row.timestamp || nowStr,
          row.session_id || '',
          role,
          row.content || '',
        ]);
      }
      return jsonOut_({ ok: true, appended: rows.length, chat_rows: Math.max(0, chatSheet.getLastRow() - 1) });
    }

    if (action === 'add_memo') {
      memoSheet.appendRow([nowStr, body.category || 'メモ', body.content || '']);
      return jsonOut_({ ok: true, memo_rows: Math.max(0, memoSheet.getLastRow() - 1) });
    }

    if (action === 'update_memo') {
      const oldContent = String(body.old_content || '').trim();
      const newCategory = String(body.category || '').trim();
      const newContent = String(body.content || '').trim();
      if (!newContent) return jsonOut_({ ok: false, error: 'empty content' });
      const last = memoSheet.getLastRow();
      let updated = false;
      if (last > 1 && oldContent) {
        const vals = memoSheet.getRange(2, 1, last - 1, 3).getValues();
        for (let i = vals.length - 1; i >= 0; i--) {
          const cur = String(vals[i][2] || '').trim();
          if (cur === oldContent || (oldContent.length >= 2 && cur.indexOf(oldContent) !== -1)) {
            const cat = newCategory || String(vals[i][1] || 'メモ');
            memoSheet.getRange(i + 2, 1, 1, 3).setValues([[nowStr, cat, newContent]]);
            updated = true;
            break;
          }
        }
      }
      if (!updated) {
        memoSheet.appendRow([nowStr, newCategory || 'メモ', newContent]);
      }
      return jsonOut_({ ok: true, updated: updated, memo_rows: Math.max(0, memoSheet.getLastRow() - 1) });
    }

    if (action === 'delete_memo') {
      const target = String(body.target_content || body.content || '').trim();
      if (!target) return jsonOut_({ ok: false, error: 'empty target_content' });
      const last = memoSheet.getLastRow();
      let deleted = 0;
      if (last > 1) {
        const vals = memoSheet.getRange(2, 1, last - 1, 3).getValues();
        for (let i = vals.length - 1; i >= 0; i--) {
          const cur = String(vals[i][2] || '').trim();
          if (cur === target || (target.length >= 2 && cur.indexOf(target) !== -1)) {
            memoSheet.deleteRow(i + 2);
            deleted++;
          }
        }
      }
      return jsonOut_({ ok: true, deleted: deleted, memo_rows: Math.max(0, memoSheet.getLastRow() - 1) });
    }

    if (action === 'update_status') {
      const items = Array.isArray(body.items) ? body.items : [];
      if (items.length > 0) {
        const out = items.map(it => [String(it[0] || ''), String(it[1] || ''), nowStr]);
        statusSheet.getRange(2, 1, out.length, 3).setValues(out);
        const curLast = statusSheet.getLastRow();
        if (curLast > out.length + 1) {
          statusSheet.getRange(out.length + 2, 1, curLast - (out.length + 1), 3).clearContent();
        }
      }
      return jsonOut_({ ok: true, updated: items.length });
    }

    if (action === 'ack_commands') {
      const results = Array.isArray(body.results) ? body.results : [];
      for (const res of results) {
        const rowNum = parseInt(res.row, 10);
        if (rowNum >= 2) {
          remoteSheet.getRange(rowNum, 3, 1, 2).setValues([[
            res.ok ? '完了' : 'エラー',
            (res.message || '') + ' (' + nowStr + ')',
          ]]);
        }
      }
      return jsonOut_({ ok: true, acked: results.length });
    }

    if (action === 'migrate_assistant_to_meebo') {
      const changed = migrateAssistantToMeebo_(chatSheet);
      return jsonOut_({ ok: true, migrated: changed });
    }

    return jsonOut_({ ok: false, error: 'unknown action: ' + action });
  } catch (err) {
    return jsonOut_({ ok: false, error: String(err) });
  }
}
