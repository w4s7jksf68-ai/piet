// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// The native menu bar and the actions it adds. The menus are laid out here and
// sent to the app (`app.menu`) with the labels and shortcuts of the shortcut
// table (actions.js), so a menu item and its shortcut always agree. This module
// also registers the actions only the menus (and their shortcuts) run — the
// view tabs, the Data menu, About, Open do-file, the sample do-file, split
// view — and is the page's half of quitting with unsaved work.
import { SHORTCUTS, registerAction, unsavedWork } from './actions.js';
import { showDialog, isDialogOpen } from './dialog.js';

/** Menu layout: action names in order, '-' a separator. The app adds the
 *  application menu (About, Settings, Quit) and Edit's standard items. */
export const MENUS = [
  { title: 'File', items: ['do-new', 'data-open', 'do-open', 'do-sample', '-',
    'do-save', 'do-save-as', 'do-close-tab', '-', 'settings'] },
  { title: 'Edit', items: ['find', 'focus-command', 'clear-results'] },
  { title: 'View', items: ['view-results', 'view-editor', 'view-data', 'view-graphs', '-',
    'zoom-in', 'zoom-out', 'zoom-reset', '-', 'toggle-split'] },
  { title: 'Data', items: ['data-edit', 'data-browse', 'data-describe', '-', 'data-undo-edit'] },
  { title: 'Help', items: ['shortcuts-help', 'about'] },
];

// A menu's own wording where it differs from the shortcut table's, and the
// labels of the items that have no shortcut.
const MENU_LABELS = {
  'do-new': 'New Do-file', 'data-open': 'Open Data…', 'do-open': 'Open Do-file…',
  'do-sample': 'Open Sample Do-file', 'do-save': 'Save', 'do-save-as': 'Save As…',
  'do-close-tab': 'Close Tab', 'settings': 'Settings…', 'find': 'Find…',
  'focus-command': 'Go to Command Line', 'clear-results': 'Clear Results',
  'zoom-in': 'Larger Text', 'zoom-out': 'Smaller Text', 'zoom-reset': 'Actual Size',
  'toggle-split': 'Split View', 'data-edit': 'Data Editor (edit)',
  'data-browse': 'Data Browser (browse)', 'data-describe': 'Describe Data (describe)',
  'data-undo-edit': 'Undo Cell Edit', 'shortcuts-help': 'Keyboard Shortcuts',
  'about': 'About PIET',
};

// A macOS key equivalent spells ⇧ with punctuation as the shifted character.
const SHIFTED = { '/': '?', '[': '{', ']': '}', '=': '+' };

/** Pure: a shortcut-table chord as a key equivalent {key, shift, alt} with ⌘
 *  implied, or null when it has none (no Mod, or a named key like Enter). */
export function menuKey(keys) {
  const parts = keys.split('+');
  const key = parts.pop();
  if (!parts.includes('Mod') || key.length !== 1) return null;
  const shift = parts.includes('Shift');
  const alt = parts.includes('Alt');
  if (shift && !/[a-z]/i.test(key)) return SHIFTED[key] ? { key: SHIFTED[key], shift: false, alt } : null;
  return { key: key.toLowerCase(), shift, alt };
}

/** Pure: `menus` as the `app.menu` request. Only a global chord becomes a key
 *  equivalent: one that works only in the editor or the grid (⌘Z there is
 *  Undo Cell Edit) would otherwise fire from anywhere through the menu. */
export function menuBarSpec(menus = MENUS, shortcuts = SHORTCUTS) {
  return menus.map(m => ({
    title: m.title,
    items: m.items.map(action => {
      if (action === '-') return { separator: true };
      const row = shortcuts.find(s => s.action === action);
      const item = { action, label: MENU_LABELS[action] ?? row?.label };
      const key = row && !row.scope ? menuKey(row.keys) : null;
      return key ? { ...item, ...key } : item;
    }),
  }));
}

export function createMenuActions({ getClient, getGrid, layout, execution, editor, about }) {
  // A view tab's own click, so split view and covering panels behave as they
  // do for the tab; a tab already showing stays as it is.
  function showView(view, overlayId) {
    if (overlayId && layout._isOverlayOpen(overlayId)) return;
    document.querySelector(`.view-tab[data-view="${view}"]`)?.click();
  }

  /** The app asks before it quits (menu Quit, ⌘Q, the close button). */
  async function quitRequested() {
    const client = getClient();
    const lost = unsavedWork();
    if (!lost.length) { client.quitApp(true); return; }
    client.quitApp(false);   // answered: the app waits for the user
    // A question already on screen (this one, or another) is answered first.
    if (isDialogOpen()) return;
    const body = document.createElement('div');
    const p = document.createElement('p');
    p.textContent = 'This work has not been saved and will be lost:';
    const list = document.createElement('ul');
    for (const what of lost) {
      const li = document.createElement('li');
      li.textContent = what;
      list.appendChild(li);
    }
    body.append(p, list);
    const answer = await showDialog({
      title: 'Quit PIET?',
      body,
      buttons: [{ id: 'cancel', label: 'Cancel' }, { id: 'quit', label: 'Quit anyway', primary: true }],
      focus: 'cancel',
      className: 'quit-dialog',
    });
    if (answer === 'quit') client.quitApp(true);
  }

  function bind() {
    registerAction('view-results', () => showView('results'));
    registerAction('view-editor', () => showView('doedit', 'doedit-overlay'));
    registerAction('view-graphs', () => showView('graphics', 'graphics-overlay'));
    registerAction('view-data', () => {
      const g = getGrid();
      if (!g || g._container.hidden) execution.runCommand('browse');
    });
    registerAction('data-browse', () => execution.runCommand('browse'));
    registerAction('data-edit', () => execution.runCommand('edit'));
    registerAction('data-describe', () => execution.runCommand('describe'));
    registerAction('do-open', () => execution.onOpenDoFile());
    registerAction('do-sample', () => editor.openSampleDoFile());
    registerAction('toggle-split', () => { layout.setSplit(!layout.isSplitOn()); layout.persistSplit(); });
    registerAction('about', () => { if (!layout._isOverlayOpen('about-overlay')) about.openAbout(); });
    window.pietQuitRequested = quitRequested;
    getClient()?.setMenuBar(menuBarSpec()).catch(() => { /* no menu bar: the keys still work */ });
  }

  return { bind, quitRequested };
}
