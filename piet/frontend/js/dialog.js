// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// A small modal dialog: a title, a body and a row of buttons. Used for the
// question asked before data in memory is replaced and for the keyboard help.

/** True while a dialog is on screen. */
export function isDialogOpen() {
  return document.querySelector('.piet-dialog-backdrop') !== null;
}

/**
 * Show a dialog and resolve to the id of the button pressed, or null when it
 * is dismissed (Escape, or the backdrop). `body` is a string or a node.
 * `buttons`: [{ id, label, primary? }] in display order; `focus` names the
 * button that starts focused (the first one otherwise).
 */
export function showDialog({ title, body, buttons, focus, className = '' }) {
  return new Promise(resolve => {
    const before = document.activeElement;
    const backdrop = document.createElement('div');
    backdrop.className = 'piet-dialog-backdrop';
    const box = document.createElement('div');
    box.className = `piet-dialog ${className}`.trim();
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-modal', 'true');
    box.setAttribute('aria-label', title);

    const bar = document.createElement('div');
    bar.className = 'piet-dialog-bar';
    bar.textContent = title;
    const main = document.createElement('div');
    main.className = 'piet-dialog-body';
    if (typeof body === 'string') main.textContent = body; else main.appendChild(body);
    const actions = document.createElement('div');
    actions.className = 'piet-dialog-actions';

    const close = answer => {
      backdrop.remove();
      before?.focus?.({ preventScroll: true });
      resolve(answer);
    };
    for (const b of buttons) {
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = b.primary ? 'doedit-btn doedit-run' : 'doedit-btn';
      btn.dataset.answer = b.id;
      btn.textContent = b.label;
      btn.addEventListener('click', () => close(b.id));
      actions.appendChild(btn);
    }

    // Keys stay inside the dialog: Escape answers null here instead of
    // reaching the app's own Escape handling (which closes panels), and a ⌘
    // chord other than Copy reaches neither the app's shortcuts nor the
    // native menu bar's key equivalents.
    backdrop.addEventListener('keydown', e => {
      e.stopPropagation();
      if (e.key === 'Escape') { e.preventDefault(); close(null); }
      else if ((e.metaKey || e.ctrlKey) && (e.key || '').toLowerCase() !== 'c') e.preventDefault();
    });
    backdrop.addEventListener('click', e => { if (e.target === backdrop) close(null); });

    box.append(bar, main, actions);
    backdrop.appendChild(box);
    document.body.appendChild(backdrop);
    (actions.querySelector(`[data-answer="${focus}"]`) || actions.firstElementChild)?.focus();
  });
}
