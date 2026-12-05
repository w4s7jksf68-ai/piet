// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Do-file editor: tabs, unsaved state, Save / Save As, line edits, the tabs
// kept for the next launch, and editor-run interaction.

import { normalizeSmartQuotes } from './input-text.js';
import { setGutterErrorLine, clearGutterErrorLine, refreshGutter, isGutterOn, setGutterOn } from './gutter.js';
import { SAMPLE_DO_TEXT } from './sample-do.js';
import { registerAction, registerUnsavedCheck } from './actions.js';
import { attachHighlighter } from './editor-highlight.js';
import { replaceRange, transformSelectedLines, toggleComment, indentLines, outdentLines } from './editor-lines.js';
import { showDialog } from './dialog.js';
import { readSession, writeSession } from './editor-session.js';
import { setWindowTitleEdited } from './window-title.js';

const SAMPLE_LABEL = 'sample';
const PERSIST_DELAY_MS = 800;
const baseName = p => p.split('/').pop().split('\\').pop();

/** Asked before unsaved do-file text would be thrown away: 'save',
 *  'discard' or 'cancel' (Escape and the backdrop are Cancel). */
async function askSaveChanges(name) {
  const answer = await showDialog({
    title: 'Save changes?',
    body: `Save the changes to “${name}”? Your changes are lost if you don't save them.`,
    buttons: [
      { id: 'discard', label: "Don't save" },
      { id: 'cancel', label: 'Cancel' },
      { id: 'save', label: 'Save', primary: true },
    ],
    focus: 'save',
  });
  return answer || 'cancel';
}

export function createEditorController({ layout, isBusy, setBusy, runDoSourceCore, flashStatus, getClient, markUiStateDirty }) {
  const { dockSurface, closeAllOverlays, syncViewTabs, _isOverlayOpen, isSplitOn, onViewTabClick } = layout;

  // A tab: { id, path, label, saved, text, selStart, selEnd, scrollTop,
  // scrollLeft, missing }. The active tab's live text is the textarea's;
  // `text` holds it only while the tab is in the background. `saved` is the
  // text last opened or saved (null: nothing on disk matches, always unsaved).
  let tabs = [];
  let active = null;
  let nextId = 1;
  let highlighter = null;
  let persistTimer = null;
  let restored = false;

  const ta = () => document.getElementById('doedit-text');
  const textOf = tab => (tab === active && ta() ? ta().value : tab.text);
  const isDirty = tab => tab.saved === null || textOf(tab) !== tab.saved;
  // Unsaved text worth asking about: an emptied buffer has nothing to lose.
  const wouldLose = tab => isDirty(tab) && textOf(tab).trim() !== '';
  const isUntitled = tab => !tab.path && tab.label !== SAMPLE_LABEL;
  const nameOf = tab => (tab.path ? baseName(tab.path) : tab.label);

  function untitledLabel() {
    const used = new Set(tabs.map(t => t.label));
    for (let n = 1; ; n++) {
      const label = n === 1 ? 'Untitled' : `Untitled ${n}`;
      if (!used.has(label)) return label;
    }
  }

  function makeTab(fields) {
    const tab = { id: nextId++, path: null, label: null, saved: '', text: '', selStart: 0, selEnd: 0,
      scrollTop: 0, scrollLeft: 0, missing: false, ...fields };
    if (!tab.path && !tab.label) tab.label = untitledLabel();
    // Quitting asks about every tab with unsaved text (actions.js).
    registerUnsavedCheck(() => (tabs.includes(tab) && wouldLose(tab) ? `${nameOf(tab)} (unsaved)` : null));
    return tab;
  }

  // ── tab switching ──────────────────────────────────────────────────────────

  function activate(tab) {
    const t = ta();
    if (tab !== active) {
      if (active && t) {
        active.text = t.value;
        active.selStart = t.selectionStart ?? 0;
        active.selEnd = t.selectionEnd ?? 0;
        active.scrollTop = t.scrollTop;
        active.scrollLeft = t.scrollLeft;
      }
      active = tab;
      if (t) {
        t.value = tab.text;
        t.setSelectionRange(tab.selStart, tab.selEnd);
        t.scrollTop = tab.scrollTop;
        t.scrollLeft = tab.scrollLeft;
      }
      clearGutterErrorLine();   // the highlighted error line belonged to the other tab
    }
    render();
    schedulePersist();
  }

  function setTabText(tab, text) {
    if (tab === active && ta()) ta().value = text;
    else tab.text = text;
  }

  /** Put a new tab after the active one — or in its place when the active
   *  tab is an untitled, empty buffer — and switch to it. */
  function placeTab(tab) {
    const i = tabs.indexOf(active);
    if (active && isUntitled(active) && textOf(active).trim() === '') tabs[i] = tab;
    else tabs.splice(i + 1, 0, tab);
    activate(tab);
  }

  function cycleTab(step) {
    if (tabs.length < 2) return;
    activate(tabs[(tabs.indexOf(active) + step + tabs.length) % tabs.length]);
    ta()?.focus();
  }

  // ── opening, new, close ────────────────────────────────────────────────────

  /** Show a do-file's source: its own tab, or the tab it is already open in.
   *  A tab with unsaved text keeps it (nothing is discarded); a clean one is
   *  refreshed from the file. */
  function openDoSource(source, path) {
    const existing = path ? tabs.find(t => t.path === path) : null;
    if (existing) {
      if (wouldLose(existing)) {
        flashStatus(`${nameOf(existing)} is already open with unsaved changes — kept them`, 5000);
      } else {
        existing.saved = source;
        existing.missing = false;
        setTabText(existing, source);
      }
      activate(existing);
      return;
    }
    placeTab(makeTab({ path: path || null, saved: source, text: source }));
  }

  function newTab() {
    // An empty Untitled tab is already a new do-file.
    if (!active || !(isUntitled(active) && textOf(active) === '')) placeTab(makeTab({}));
    openDoEditor();
  }

  // File ▾ > Open sample do-file: load the bundled sample WITHOUT running it,
  // in its own tab. Not a file, so no path and no Recent entry. Reloading it
  // over edited sample text asks first.
  async function openSampleDoFile() {
    openDoEditor();
    let tab = tabs.find(t => !t.path && t.label === SAMPLE_LABEL);
    if (tab && wouldLose(tab)) {
      activate(tab);
      const choice = await askSaveChanges(nameOf(tab));
      if (choice === 'cancel') return;
      // Saved under a name of the user's choosing; the sample opens beside it.
      if (choice === 'save') { if (!(await saveTab(tab))) return; tab = null; }
    }
    if (tab) {
      tab.saved = SAMPLE_DO_TEXT;
      setTabText(tab, SAMPLE_DO_TEXT);
      activate(tab);
    } else {
      placeTab(makeTab({ label: SAMPLE_LABEL, saved: SAMPLE_DO_TEXT, text: SAMPLE_DO_TEXT }));
    }
    ta()?.focus();
    flashStatus('Sample do-file loaded — press ▶ Run to execute it', 4000);
  }

  /** Close `tab`, asking first when it holds unsaved text. Resolves true when
   *  the tab was closed. The last tab closed leaves an empty Untitled one. */
  async function closeTab(tab = active) {
    if (wouldLose(tab)) {
      activate(tab);
      const choice = await askSaveChanges(nameOf(tab));
      if (choice === 'cancel') return false;
      if (choice === 'save' && !(await saveTab(tab))) return false;
    }
    const i = tabs.indexOf(tab);
    if (i === -1) return false;
    tabs.splice(i, 1);
    if (!tabs.length) tabs.push(makeTab({}));
    if (tab === active) {
      active = null;
      activate(tabs[Math.min(i, tabs.length - 1)]);
    } else {
      render();
      schedulePersist();
    }
    return true;
  }

  // ── saving ─────────────────────────────────────────────────────────────────

  /** Save `tab` to its file, or through the save panel (Save As, or a tab
   *  with no file yet). Resolves true when written. A failure says so in the
   *  status bar and the tab stays unsaved. */
  async function saveTab(tab = active, saveAs = false) {
    const text = textOf(tab);
    const payload = {
      suggested_name: tab.path ? baseName(tab.path) : `${isUntitled(tab) ? 'untitled' : tab.label}.do`,
      kind: 'do',
      text,
    };
    if (tab.path && !saveAs) payload.path = tab.path;
    let res;
    try {
      res = await getClient().saveFile(payload);
    } catch (err) {
      res = { message: err && err.message ? err.message : String(err) };
    }
    if (res && res.ok) {
      tab.path = res.path || payload.path;
      tab.saved = text;   // text typed while the save ran stays unsaved
      tab.missing = false;
      render();
      schedulePersist();
      flashStatus(`Saved ${tab.path}`);
      return true;
    }
    if (res && res.cancelled) return false;   // the save panel was dismissed
    flashStatus(`Could not save ${nameOf(tab)}: ${(res && res.message) || 'the file was not written'}`, 6000);
    return false;
  }

  // ── drawing ────────────────────────────────────────────────────────────────

  function render() {
    const strip = document.getElementById('doedit-tabs');
    if (strip) {
      const els = tabs.map(tab => {
        const el = document.createElement('div');
        const dirty = isDirty(tab);
        el.className = 'doedit-tab' + (tab === active ? ' active' : '') + (dirty ? ' dirty' : '');
        el.setAttribute('role', 'tab');
        el.setAttribute('aria-selected', String(tab === active));
        el.dataset.tabId = String(tab.id);
        if (tab.path) el.title = tab.missing ? `Not found on disk: ${tab.path}` : tab.path;
        const name = document.createElement('span');
        name.className = 'doedit-tab-name';
        name.textContent = nameOf(tab);
        el.appendChild(name);
        if (dirty) {
          const mark = document.createElement('span');
          mark.className = 'doedit-tab-dirty';
          mark.textContent = '●';
          mark.title = 'Unsaved changes';
          el.appendChild(mark);
        }
        const close = document.createElement('button');
        close.type = 'button';
        close.className = 'doedit-tab-close';
        close.textContent = '×';
        close.title = 'Close';
        close.setAttribute('aria-label', `Close ${nameOf(tab)}`);
        el.appendChild(close);
        tab.shownDirty = dirty;
        return el;
      });
      const add = document.createElement('button');
      add.type = 'button';
      add.className = 'doedit-tab-new';
      add.textContent = '+';
      add.title = 'New do-file';
      add.setAttribute('aria-label', 'New do-file');
      strip.replaceChildren(...els, add);
    }
    renderTitle();
    setWindowTitleEdited(tabs.some(isDirty));
  }

  function renderTitle() {
    const el = document.getElementById('doedit-title');
    if (!el || !active) return;
    const mark = isDirty(active) ? ' ●' : '';
    el.textContent = isUntitled(active) ? `Do-file Editor${mark}` : `Do-file Editor — ${nameOf(active)}${mark}`;
    if (active.path) el.title = active.path;
    else el.removeAttribute('title');
  }

  /** After any change to the active text — typed, or set from code. */
  function onTextChanged() {
    if (!active) return;
    highlighter?.refresh();
    refreshGutter();
    if (isDirty(active) !== active.shownDirty) render();
    schedulePersist();
  }

  // Other features write the editor's text from code — paste routing, Find &
  // Replace, variable-name insert, History's "send to do-file" — and such a
  // write fires no 'input' event. Watching the textarea's own value setter
  // and setRangeText keeps the colouring, the line numbers and the unsaved
  // mark in step with every one of them.
  function watchProgrammaticEdits(t) {
    const value = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(t), 'value');
    Object.defineProperty(t, 'value', {
      configurable: true,
      get() { return value.get.call(this); },
      set(v) { value.set.call(this, v); onTextChanged(); },
    });
    const setRangeText = t.setRangeText;
    t.setRangeText = function (...args) { setRangeText.apply(this, args); onTextChanged(); };
  }

  // ── keeping the tabs for the next launch ───────────────────────────────────

  function schedulePersist() {
    clearTimeout(persistTimer);
    persistTimer = setTimeout(persistNow, PERSIST_DELAY_MS);
  }

  function persistNow() {
    clearTimeout(persistTimer);
    persistTimer = null;
    if (!tabs.length) return;
    writeSession(tabs.map(t => ({ path: t.path, label: t.label, dirty: isDirty(t), text: textOf(t) })), tabs.indexOf(active));
    markUiStateDirty();
  }

  /** Reopen the tabs of the last session (once, at launch). A file is read
   *  again from disk unless its tab had unsaved text; a file that can no
   *  longer be read reopens as unsaved text, with a note. */
  async function restoreTabs() {
    if (restored) return;
    restored = true;
    const session = readSession();
    if (!session || !active || tabs.length !== 1 || textOf(active) !== '') return;
    const back = [];
    const missing = [];
    for (const e of session.tabs) {
      if (!e.path) {
        back.push(makeTab({ label: e.label, saved: e.label === SAMPLE_LABEL ? SAMPLE_DO_TEXT : '', text: e.text ?? '' }));
        continue;
      }
      let disk = null, path = e.path;
      try {
        const r = await getClient().readDoFile(e.path);
        if (typeof r.source === 'string') { disk = r.source; path = r.resolved_path || e.path; }
      } catch { /* gone or unreadable */ }
      if (disk === null) {
        missing.push(baseName(e.path));
        back.push(makeTab({ path: e.path, saved: null, text: e.text ?? '', missing: true }));
      } else {
        back.push(makeTab({ path, saved: disk, text: e.dirty && e.text !== null ? e.text : disk }));
      }
    }
    tabs = back;
    active = null;
    activate(tabs[session.active] || tabs[0]);
    if (missing.length) {
      flashStatus(`${missing.join(', ')} could not be found — reopened from the last session as unsaved text`, 8000);
    }
  }

  // ── running ────────────────────────────────────────────────────────────────

  function selectEditorLine(lineNum) {
    const t = ta();
    if (!t || lineNum == null) return;
    const lines = t.value.split('\n');
    const idx = Math.max(0, Math.min(lineNum - 1, lines.length - 1));
    let start = 0;
    for (let i = 0; i < idx; i++) start += lines[i].length + 1;   // +1 for the '\n'
    const end = start + lines[idx].length;
    t.focus();
    t.setSelectionRange(start, end);
    // textarea has no native "scroll to selection" API — approximate from line
    // height, with a little context above the target line.
    const lineHeight = parseFloat(getComputedStyle(t).lineHeight) || 16;
    t.scrollTop = Math.max(0, (idx - 3) * lineHeight);
  }

  function openDoEditor() {
    const ov = document.getElementById('doedit-overlay');
    if (!ov) return;
    // 2.2.0 item C: in split-view the editor is a docked column beside Results
    // (coexists with the other surfaces) — don't close anything, just dock it.
    if (isSplitOn()) { dockSurface('doedit-overlay', true); ta()?.focus(); return; }
    // Mission 1: close whichever other overlay shares the console area first
    // (registry-driven — replaces the old ad hoc per-function close subset).
    closeAllOverlays('doedit-overlay');
    ov.classList.add('open');
    ta()?.focus();
    syncViewTabs();   // UX-047: Do-file tab active
  }

  function closeDoEditor() {
    // 2.2.0 item C: in split-view "close" = undock the editor column.
    if (isSplitOn()) { dockSurface('doedit-overlay', false); return; }
    const ov = document.getElementById('doedit-overlay');
    if (ov) ov.classList.remove('open');
    document.getElementById('cmd-input')?.focus();
    syncViewTabs();   // UX-047: Results tab active again (if nothing else is open)
  }

  async function runDoEditor() {
    const t = ta();
    if (!t) return;
    await _runEditorBuffer(t.value, 'do (editor)');
  }

  async function runDoEditorSelection() {
    const t = ta();
    if (!t) return;
    const start = t.selectionStart ?? 0;
    const end   = t.selectionEnd ?? 0;
    const hasSel = end > start;
    const source = hasSel ? t.value.slice(start, end) : t.value;
    // U6: a selection-run's stopped_at_line is relative to the SUBMITTED
    // source, not the whole buffer — count the newlines before the selection
    // start so runDoSourceCore can point the editor at the right absolute line.
    const lineOffset = hasSel ? (t.value.slice(0, start).match(/\n/g) ?? []).length : 0;
    await _runEditorBuffer(source, hasSel ? 'do (selection)' : 'do (editor)', lineOffset);
  }

  async function _runEditorBuffer(source, label, lineOffset = 0) {
    if (!source.trim() || isBusy()) return;
    setBusy(true);
    const runBtn = document.getElementById('doedit-run');
    if (runBtn) runBtn.disabled = true;
    // A6 (P8.1-T2): the Run-selection button shares the same busy-guard as
    // ▶ Run — both funnel through this one shared core.
    const runSelBtn = document.getElementById('doedit-run-selection');
    if (runSelBtn) runSelBtn.disabled = true;
    try {
      // Single-view: hide the editor so results are visible in the console
      // (runDoSourceCore re-opens it iff the run stops on an error). Split-view:
      // Results is already a column beside the editor — leave the editor docked.
      if (!isSplitOn()) closeDoEditor();
      await runDoSourceCore(source, label, lineOffset);
    } finally {
      setBusy(false);
      if (runBtn) runBtn.disabled = false;
      if (runSelBtn) runSelBtn.disabled = false;
      // Don't steal focus from the editor if runDoSourceCore just re-opened it
      // (single-view stop-on-error) or it's a docked column (split).
      if (!_isOverlayOpen('doedit-overlay')) document.getElementById('cmd-input')?.focus();
    }
  }

  // ── wiring ─────────────────────────────────────────────────────────────────

  function editLines(transform) {
    const t = ta();
    if (t) transformSelectedLines(t, transform);
  }

  function bindControls() {
    // Bound to the editor in the page now: one Untitled tab holding whatever
    // the textarea starts with (the launch restore may replace it).
    const t = ta();
    tabs = [];
    active = null;
    if (t) {
      watchProgrammaticEdits(t);
      highlighter = attachHighlighter(t);
      const first = makeTab({ text: t.value });
      tabs = [first];
      active = first;
    }

    registerAction('do-new', newTab);
    registerAction('do-save', () => { if (active) saveTab(active); });
    registerAction('do-save-as', () => { if (active) saveTab(active, true); });
    registerAction('do-close-tab', () => { if (active && _isOverlayOpen('doedit-overlay')) closeTab(active); });
    registerAction('do-next-tab', () => cycleTab(1));
    registerAction('do-prev-tab', () => cycleTab(-1));
    registerAction('do-run', runDoEditor);
    registerAction('do-run-selection', runDoEditorSelection);
    registerAction('do-toggle-comment', () => editLines(toggleComment));
    registerAction('do-indent', () => editLines(indentLines));
    registerAction('do-outdent', () => editLines(outdentLines));

    // Do-file editor (in-app) — 2.2.0 item C: the view tab toggles the docked
    // column in split-view, opens the exclusive overlay in single-view.
    const doEditLink = document.querySelector('[data-action="doedit"]');
    if (doEditLink) doEditLink.addEventListener('click', e => { e.preventDefault(); onViewTabClick('doedit-overlay', openDoEditor, closeDoEditor); });
    // File ▾ > Open sample do-file (the menu closes itself on any item click —
    // app-navigation.js).
    const sampleLink = document.querySelector('[data-action="do-sample"]');
    if (sampleLink) sampleLink.addEventListener('click', e => { e.preventDefault(); openSampleDoFile(); });

    const strip = document.getElementById('doedit-tabs');
    if (strip) strip.addEventListener('click', e => {
      if (e.target.closest('.doedit-tab-new')) { newTab(); return; }
      const el = e.target.closest('.doedit-tab');
      const tab = el && tabs.find(x => String(x.id) === el.dataset.tabId);
      if (!tab) return;
      if (e.target.closest('.doedit-tab-close')) closeTab(tab);
      else { activate(tab); ta()?.focus(); }
    });

    // The bar's less-used controls fold into the ⋯ menu when the editor is
    // narrow (css/editor.css); the button only shows then.
    const more = document.getElementById('doedit-more');
    const extra = document.getElementById('doedit-extra');
    if (more && extra) {
      more.addEventListener('click', e => {
        e.stopPropagation();
        const open = !extra.classList.contains('open');
        extra.classList.toggle('open', open);
        more.setAttribute('aria-expanded', String(open));
      });
      document.addEventListener('click', e => {
        if (!extra.classList.contains('open') || (e.target.closest('#doedit-extra') && !e.target.closest('button'))) return;
        extra.classList.remove('open');
        more.setAttribute('aria-expanded', 'false');
      });
    }

    const gutterToggle = document.getElementById('doedit-gutter-toggle');
    if (gutterToggle) {
      gutterToggle.checked = isGutterOn();
      gutterToggle.addEventListener('change', () => { setGutterOn(gutterToggle.checked); markUiStateDirty(); });
    }

    // UX-047: #doedit-close (the "← Back to Results" button) was removed from
    // index.html — Escape + the Results view tab generalize it (III-6).
    const doEditClear = document.getElementById('doedit-clear');
    if (doEditClear) doEditClear.addEventListener('click', () => {
      const x = ta();
      if (x) replaceRange(x, 0, x.value.length, '');   // undoable with ⌘Z
    });
    const doEditSave = document.getElementById('doedit-save');
    if (doEditSave) doEditSave.addEventListener('click', () => { if (active) saveTab(active); });
    const doEditRun = document.getElementById('doedit-run');
    if (doEditRun) doEditRun.addEventListener('click', runDoEditor);
    // A6 (P8.1-T2): explicit Run-selection button — same runDoEditorSelection()
    // path as ⇧⌘D. Its twin in the ⋯ menu stands in when the bar is very narrow.
    for (const id of ['doedit-run-selection', 'doedit-run-selection-menu']) {
      document.getElementById(id)?.addEventListener('click', runDoEditorSelection);
    }

    if (t) {
      // ⌘↩ / ⇧⌘D / ⌘/ / ⌘] / ⌘[ are rows of the shortcut table (actions.js).
      // Tab and ⇧Tab stay here: they are plain keys, not chords.
      t.addEventListener('keydown', e => {
        if (e.key !== 'Tab' || e.metaKey || e.ctrlKey || e.altKey) return;
        e.preventDefault();
        const multiLine = t.value.slice(t.selectionStart, t.selectionEnd).includes('\n');
        if (e.shiftKey) editLines(outdentLines);
        else if (multiLine) editLines(indentLines);
        else replaceRange(t, t.selectionStart, t.selectionEnd, '    ');
      });
      // A11 (P8.1-T5): same smart-quote normalization as #cmd-input's paste
      // handler — the do-editor is exactly where a pasted `use "curly file"`
      // do-block would otherwise carry the un-normalized quotes straight in.
      t.addEventListener('paste', e => {
        const raw = e.clipboardData?.getData('text');
        if (!raw) return;
        const normalized = normalizeSmartQuotes(raw);
        if (normalized === raw) return;   // nothing to convert: native insert, untouched
        e.preventDefault();
        const start = t.selectionStart ?? t.value.length;
        const end   = t.selectionEnd ?? t.value.length;
        replaceRange(t, start, end, normalized);
        flashStatus('Smart quotes converted to straight quotes');
      });
      t.addEventListener('input', onTextChanged);
    }
    if (typeof window !== 'undefined') window.addEventListener('pagehide', persistNow);
    render();
  }

  function bindNavigationEvents() {
    // B6 (P8-S7): History row's second verb (panels.js's hover-revealed "Send
    // to Do-file Editor" button) — panels.js has no app.js import (it already
    // dispatches piet:var-edit for the same reason), so this mirrors that
    // CustomEvent idiom rather than introducing a new cross-module call.
    document.addEventListener('piet:hist-send-doedit', e => {
      const sendCmd = e.detail?.cmd;
      if (!sendCmd) return;
      const t = ta();
      if (t) t.value = t.value ? `${t.value}\n${sendCmd}` : sendCmd;
      openDoEditor();
    });

    // T4 (P8.1): error-block click → jump to the failing line in the Do-file
    // Editor (console.js's renderError dispatches this when the block carries
    // line_number — same CustomEvent idiom as piet:hist-send-doedit above).
    document.addEventListener('piet:error-line-click', e => {
      const line = e.detail?.line;
      if (line == null) return;
      openDoEditor();
      selectEditorLine(line);
      setGutterErrorLine(line);
    });
  }

  return { openDoSource, openSampleDoFile, newTab, closeTab, saveTab, restoreTabs, persistNow, selectEditorLine,
    openDoEditor, closeDoEditor, runDoEditor, runDoEditorSelection, _runEditorBuffer, bindControls, bindNavigationEvents };
}
