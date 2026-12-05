// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Unsaved data: the menus, recent files and file drops that replace the data
// in memory ask first when it has changed since it was last saved. Typed
// commands are left to the engine, which refuses `use` over changed data
// without `clear`, as Stata does. Also the "Reopen the last data file at
// startup" setting.
import { registerUnsavedCheck } from './actions.js';
import { showDialog } from './dialog.js';
import { RECENT_KEY } from './recent-files.js';

export const REOPEN_KEY = 'piet-reopen-last-data';
const DATA_FILE = /\.(dta|csv|hbin)$/i;
// Menu items that run a command which replaces the data in memory.
const DATA_COMMAND = /^\s*(use|sysuse|webuse)\b/i;

export function isDataFile(path) {
  return DATA_FILE.test(String(path));
}

/** getSessionState() -> the status bar's last session.state reply (or null:
 *  then nothing is known to be unsaved and nothing is asked).
 *  markUiStateDirty() mirrors the reopen setting into the app's ui_state. */
export function createDataGuard({ getSessionState, openDataFile, markUiStateDirty }) {
  let letThrough = false;   // a confirmed menu click being replayed
  let installed = false;    // the document-level hooks, once per page

  function changedName() {
    const s = getSessionState();
    return s?.changed ? (s.data_name || 'The data in memory') : null;
  }

  /** Resolves true when the data may be replaced: nothing unsaved, or the
   *  user chose Continue. */
  async function confirmReplace() {
    const name = changedName();
    if (!name) return true;
    const answer = await showDialog({
      title: 'Replace changed data?',
      body: `${name} has changed since it was last saved. Opening other data discards those changes.`,
      buttons: [{ id: 'cancel', label: 'Cancel' }, { id: 'continue', label: 'Continue', primary: true }],
      focus: 'cancel',
      className: 'data-replace-dialog',
    });
    return answer === 'continue';
  }

  /** Run `open` once the replacement is confirmed. */
  async function guard(open) {
    if (await confirmReplace()) open();
  }

  function bind() {
    const box = document.getElementById('set-reopen-data');
    if (box) {
      box.checked = localStorage.getItem(REOPEN_KEY) === '1';
      box.addEventListener('change', () => {
        localStorage.setItem(REOPEN_KEY, box.checked ? '1' : '0');
        markUiStateDirty();
      });
    }
    if (installed) return;
    installed = true;
    registerUnsavedCheck(() => {
      const name = changedName();
      return name ? `${name} (changed, not saved)` : null;
    });
    // File ▸ Open Data… and the sample-dataset item are wired by their own
    // modules; this listener sees their click first (capture phase), holds it
    // while asking, and replays it once confirmed.
    document.addEventListener('click', e => {
      if (letThrough) return;
      const item = e.target.closest?.('[data-action="open"], [data-run]');
      if (!item || (item.dataset.run && !DATA_COMMAND.test(item.dataset.run))) return;
      if (!changedName()) return;
      e.preventDefault();
      e.stopPropagation();
      document.querySelectorAll('.menu-dropdown.open').forEach(d => d.classList.remove('open'));
      confirmReplace().then(ok => {
        if (!ok) return;
        letThrough = true;
        try { item.click(); } finally { letThrough = false; }
      });
    }, true);
  }

  /** The most recently opened data file, from the File ▸ Recent list. */
  function lastDataFile() {
    try {
      const list = JSON.parse(localStorage.getItem(RECENT_KEY) || '[]');
      return (Array.isArray(list) ? list : []).find(f => f && f.kind === 'data' && f.path)?.path ?? null;
    } catch { return null; }
  }

  /** At startup: open the last data file when the setting is on. */
  async function reopenLastData() {
    if (localStorage.getItem(REOPEN_KEY) !== '1') return null;
    const path = lastDataFile();
    if (path) await openDataFile(path);
    return path;
  }

  return { bind, confirmReplace, guard, reopenLastData };
}
