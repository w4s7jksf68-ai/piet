// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Keyboard shortcuts help: the shortcut table from actions.js, grouped as the
// menus are, plus the keys that only mean something in one place.
import { SHORTCUTS, formatKeys, registerAction } from './actions.js';
import { showDialog } from './dialog.js';

// Keys handled where they are typed, so not in the shortcut table.
export const CONTEXT_KEYS = [
  { group: 'Data Editor cell', keys: 'Enter',     label: 'Save the value and go down' },
  { group: 'Data Editor cell', keys: 'Tab',       label: 'Save the value and go right' },
  { group: 'Data Editor cell', keys: 'Shift+Tab', label: 'Save the value and go left' },
  { group: 'Data Editor cell', keys: 'Esc',       label: 'Cancel the edit' },
  { group: 'Data grid',        keys: 'Shift+↓',   label: 'Extend the selection (also ⇧-click)' },
  { group: 'Results',          keys: 'Alt+↑',     label: 'Previous command' },
  { group: 'Results',          keys: 'Alt+↓',     label: 'Next command' },
  { group: 'Results',          keys: 'Alt+←',     label: 'Fold the command' },
  { group: 'Results',          keys: 'Alt+→',     label: 'Unfold the command' },
  { group: 'Command line',     keys: '↑',         label: 'Previous command from History' },
  { group: 'Command line',     keys: '↓',         label: 'Next command from History' },
];

/** Pure: rows grouped in first-seen order -> [[group, rows], …]. */
export function groupRows(rows) {
  const groups = new Map();
  for (const r of rows) {
    if (!groups.has(r.group)) groups.set(r.group, []);
    groups.get(r.group).push(r);
  }
  return [...groups];
}

function buildBody() {
  const body = document.createElement('div');
  body.className = 'shortcuts-help';
  for (const [title, rows] of [...groupRows(SHORTCUTS), ...groupRows(CONTEXT_KEYS)]) {
    const section = document.createElement('section');
    const h = document.createElement('h3');
    h.className = 'shortcuts-h';
    h.textContent = title;
    const table = document.createElement('table');
    table.className = 'shortcuts-table';
    for (const r of rows) {
      const tr = document.createElement('tr');
      const k = document.createElement('td');
      k.className = 'shortcuts-keys';
      const kbd = document.createElement('kbd');
      kbd.textContent = formatKeys(r.keys);
      k.appendChild(kbd);
      const l = document.createElement('td');
      l.textContent = r.label;
      tr.append(k, l);
      table.appendChild(tr);
    }
    section.append(h, table);
    body.appendChild(section);
  }
  return body;
}

export function createShortcutsHelp() {
  let open = false;

  async function show() {
    if (open) return;
    open = true;
    await showDialog({
      title: 'Keyboard shortcuts',
      body: buildBody(),
      buttons: [{ id: 'close', label: 'Close' }],
      className: 'shortcuts-dialog',
    });
    open = false;
  }

  function bind() {
    registerAction('shortcuts-help', show);
    document.querySelectorAll('[data-action="shortcuts-help"]').forEach(el => {
      el.addEventListener('click', e => { e.preventDefault(); show(); });
    });
  }

  return { bind, show };
}
