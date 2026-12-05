// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Named app actions, shared by keyboard shortcuts, the in-window menus and the
// native menu bar. A feature registers what an action does; this module owns
// only the name -> function table, the shortcut table and the unsaved-work checks.
import { isDialogOpen } from './dialog.js';

const actions = new Map();          // name -> run(...args)
const unsavedChecks = [];           // fn() -> string | null (what would be lost)

/** Register (or replace) what `name` does. */
export function registerAction(name, run) {
  actions.set(name, run);
}

export function hasAction(name) {
  return actions.has(name);
}

/** Run `name` if a feature registered it. Returns true when it ran. Nothing
 *  runs while a dialog is open: it is answered first. */
export function runAction(name, ...args) {
  const run = actions.get(name);
  if (!run || isDialogOpen()) return false;
  run(...args);
  return true;
}

/** A feature that can hold unsaved work registers a check: it returns a short
 *  description of what would be lost ("analysis.do (unsaved)") or null. */
export function registerUnsavedCheck(fn) {
  unsavedChecks.push(fn);
}

/** Descriptions of all unsaved work, in registration order. */
export function unsavedWork() {
  const out = [];
  for (const fn of unsavedChecks) {
    try {
      const what = fn();
      if (what) out.push(what);
    } catch { /* a broken check must not block quitting */ }
  }
  return out;
}

// The shortcut table. `keys` uses "Mod" for ⌘ on macOS and Ctrl elsewhere.
// `scope`: "global" fires anywhere; "editor" only while the do-file editor's
// text has focus; "grid" only while the data grid has focus and no cell is
// being edited. The keyboard help screen and the native menu bar read this
// table, so a shortcut is added here, never only in a feature's own handler.
export const SHORTCUTS = [
  // File
  { group: 'File', action: 'do-new',        keys: 'Mod+N',       label: 'New do-file' },
  { group: 'File', action: 'data-open',     keys: 'Mod+O',       label: 'Open data…' },
  { group: 'File', action: 'do-open',       keys: 'Mod+Shift+O', label: 'Open do-file…' },
  { group: 'File', action: 'do-save',       keys: 'Mod+S',       label: 'Save do-file' },
  { group: 'File', action: 'do-save-as',    keys: 'Mod+Shift+S', label: 'Save do-file as…' },
  { group: 'File', action: 'do-close-tab',  keys: 'Mod+W',       label: 'Close do-file tab' },
  { group: 'File', action: 'settings',      keys: 'Mod+,',       label: 'Settings' },
  // Edit
  { group: 'Edit', action: 'find',          keys: 'Mod+F',       label: 'Find' },
  { group: 'Edit', action: 'focus-command', keys: 'Mod+L',       label: 'Go to the command line' },
  { group: 'Edit', action: 'clear-results', keys: 'Mod+K',       label: 'Clear Results' },
  // Do-file editor
  { group: 'Do-file Editor', action: 'do-run',            keys: 'Mod+Enter',   label: 'Run the whole file', scope: 'editor' },
  { group: 'Do-file Editor', action: 'do-run-selection',  keys: 'Mod+Shift+D', label: 'Run the selection (or the whole file)', scope: 'editor' },
  { group: 'Do-file Editor', action: 'do-toggle-comment', keys: 'Mod+/',       label: 'Comment or uncomment lines', scope: 'editor' },
  { group: 'Do-file Editor', action: 'do-indent',         keys: 'Mod+]',       label: 'Indent lines', scope: 'editor' },
  { group: 'Do-file Editor', action: 'do-outdent',        keys: 'Mod+[',       label: 'Outdent lines', scope: 'editor' },
  { group: 'Do-file Editor', action: 'do-next-tab',       keys: 'Mod+Shift+]', label: 'Next do-file tab', scope: 'editor' },
  { group: 'Do-file Editor', action: 'do-prev-tab',       keys: 'Mod+Shift+[', label: 'Previous do-file tab', scope: 'editor' },
  // Data
  { group: 'Data', action: 'data-undo-edit', keys: 'Mod+Z',      label: 'Undo the last cell edit', scope: 'grid' },
  { group: 'Data', action: 'data-copy',      keys: 'Mod+C',      label: 'Copy the selected cells', scope: 'grid' },
  { group: 'Data', action: 'data-goto',      keys: 'Mod+G',      label: 'Go to observation…', scope: 'grid' },
  // View
  { group: 'View', action: 'view-results',   keys: 'Mod+1',      label: 'Results' },
  { group: 'View', action: 'view-editor',    keys: 'Mod+2',      label: 'Do-file Editor' },
  { group: 'View', action: 'view-data',      keys: 'Mod+3',      label: 'Data Editor' },
  { group: 'View', action: 'view-graphs',    keys: 'Mod+4',      label: 'Graphics' },
  { group: 'View', action: 'zoom-in',        keys: 'Mod+=',      label: 'Larger text' },
  { group: 'View', action: 'zoom-in',        keys: 'Mod+Shift+=', label: 'Larger text (the + key)' },
  { group: 'View', action: 'zoom-out',       keys: 'Mod+-',      label: 'Smaller text' },
  { group: 'View', action: 'zoom-reset',     keys: 'Mod+0',      label: 'Actual size' },
  { group: 'View', action: 'toggle-split',   keys: 'Mod+\\',     label: 'Split view on or off' },
  { group: 'View', action: 'results-end',    keys: 'Mod+End',    label: 'Scroll Results to the end' },
  // Help
  { group: 'Help', action: 'shortcuts-help', keys: 'Mod+Shift+/', label: 'Keyboard shortcuts' },
];

export const IS_MAC = typeof navigator !== 'undefined' && /Mac|iPhone|iPad/.test(navigator.platform || '');

/** "Mod+Shift+S" -> "⌘⇧S" on macOS, "Ctrl+Shift+S" elsewhere. */
export function formatKeys(keys, mac = IS_MAC) {
  const parts = keys.split('+').filter(Boolean);
  const names = mac
    ? { Mod: '⌘', Shift: '⇧', Alt: '⌥', Enter: '↩', End: 'End' }
    : { Mod: 'Ctrl', Shift: 'Shift', Alt: 'Alt', Enter: 'Enter', End: 'End' };
  const shown = parts.map(p => names[p] || (p.length === 1 ? p.toUpperCase() : p));
  return mac ? shown.join('') : shown.join('+');
}

// Where each punctuation key of the table sits on a US keyboard (see matchesKeys).
const CODE_FOR = { '/': 'Slash', ']': 'BracketRight', '[': 'BracketLeft', '\\': 'Backslash',
  '=': 'Equal', '-': 'Minus', ',': 'Comma', '0': 'Digit0' };

function parseKeys(keys) {
  const parts = keys.split('+');
  const key = parts.pop();
  return { mod: parts.includes('Mod'), shift: parts.includes('Shift'), alt: parts.includes('Alt'), key };
}

/** True when the keydown event `e` is the chord `keys`. */
export function matchesKeys(e, keys, mac = IS_MAC) {
  const k = parseKeys(keys);
  const modDown = mac ? e.metaKey : e.ctrlKey;
  if (k.mod !== !!modDown) return false;
  if (k.alt !== !!e.altKey) return false;
  if (mac && e.ctrlKey) return false;          // ⌃ chords are not ours on macOS
  const code = CODE_FOR[k.key];
  if (code) {
    // Punctuation is matched on the character typed, whatever key and Shift
    // made it (a German keyboard types / as ⇧7 and - where US has /). Shift on
    // the chord's own US key is that chord's ⇧ version instead, matched on the
    // key, since Shift changes the character there ("/" -> "?").
    const shiftedHere = !!e.shiftKey && e.code === code;
    return k.shift ? shiftedHere : e.key === k.key && !shiftedHere;
  }
  if (k.shift !== !!e.shiftKey) return false;
  return (e.key || '').toLowerCase() === k.key.toLowerCase();
}

/** Which scope the focused element is in. Features mark their roots with
 *  data-shortcut-scope="editor" or "grid"; the grid sets data-cell-editing="1"
 *  on its root while a cell editor is open (grid shortcuts then stand down). */
function focusScope(target) {
  const el = target && target.closest ? target.closest('[data-shortcut-scope]') : null;
  if (!el) return 'global';
  if (el.dataset.shortcutScope === 'grid' && el.dataset.cellEditing === '1') return 'global';
  return el.dataset.shortcutScope;
}

/** The single keydown listener for the shortcut table. A chord whose action
 *  nobody registered is left alone, so the key keeps its ordinary meaning. */
export function handleShortcutKeydown(e) {
  if (e.defaultPrevented) return;
  const scope = focusScope(e.target);
  for (const s of SHORTCUTS) {
    const want = s.scope || 'global';
    if (want !== 'global' && want !== scope) continue;
    if (!matchesKeys(e, s.keys)) continue;
    if (!hasAction(s.action)) continue;
    e.preventDefault();
    runAction(s.action);
    return;
  }
}

/** Install the keydown listener and the hooks the native menu bar calls. */
export function installActions(doc = document) {
  doc.addEventListener('keydown', handleShortcutKeydown);
  if (typeof window !== 'undefined') {
    // The native menu bar runs `window.pietRunAction("<name>")`.
    window.pietRunAction = name => runAction(name);
    window.pietUnsavedWork = () => unsavedWork();
  }
}
