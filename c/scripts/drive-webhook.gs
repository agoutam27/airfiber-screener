/**
 * Optional Google Apps Script webhook for storing call JSON, mu-law WAV, and logs
 * directly to a Google Drive folder from the OpenWrt C binary.
 *
 * Deploy as Web App:
 *   1. Go to https://script.google.com -> New Project -> paste this code.
 *   2. Set FOLDER_ID below (or leave empty to save in Drive root).
 *   3. Deploy -> New deployment -> Web app -> Execute as: Me -> Anyone can access.
 *   4. Paste the Web App URL into DRIVE_WEBHOOK_URL in screener.conf.
 */

const FOLDER_ID = '';

function sanitizePart(val, fallback) {
  return String(val || fallback).replace(/[^A-Za-z0-9_+.-]/g, '_').slice(0, 48);
}

function doPost(e) {
  if (!e || !e.postData || !e.postData.contents) {
    return ContentService
      .createTextOutput(JSON.stringify({ ok: false, error: 'missing body' }))
      .setMimeType(ContentService.MimeType.JSON);
  }
  const data = JSON.parse(e.postData.contents);
  const folder = FOLDER_ID ? DriveApp.getFolderById(FOLDER_ID) : DriveApp.getRootFolder();
  const stamp = new Date().toISOString().replace(/[:.]/g, '-');
  const base = `${stamp}_${sanitizePart(data.caller, 'unknown')}_${sanitizePart(data.category, 'call')}`;

  const jsonCopy = Object.assign({}, data);
  delete jsonCopy.audio_wav_b64;
  folder.createFile(`${base}.json`, JSON.stringify(jsonCopy, null, 2), MimeType.PLAIN_TEXT);

  if (data.audio_wav_b64) {
    const bytes = Utilities.base64Decode(data.audio_wav_b64);
    const blob = Utilities.newBlob(bytes, 'audio/wav', `${base}.wav`);
    folder.createFile(blob);
  }

  if (data.logs) {
    folder.createFile(`${base}.log`, data.logs, MimeType.PLAIN_TEXT);
  }

  return ContentService
    .createTextOutput(JSON.stringify({ ok: true, id: base }))
    .setMimeType(ContentService.MimeType.JSON);
}
