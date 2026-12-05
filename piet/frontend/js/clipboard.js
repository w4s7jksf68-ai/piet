// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Put plain text on the system clipboard from a click or key handler.

/** Copy `text`. The selected-textarea route runs first because it works
 *  inside the key or click handler that asked for it in the app's web view;
 *  navigator.clipboard is the fallback. Returns true when one of them took it.
 *  Focus goes back to wherever it was. */
export async function copyText(text) {
  const before = document.activeElement;
  const ta = document.createElement('textarea');
  ta.value = text;
  ta.setAttribute('readonly', '');
  ta.style.position = 'fixed';
  ta.style.opacity = '0';
  document.body.appendChild(ta);
  ta.focus();
  ta.select();
  let ok = false;
  try { ok = document.execCommand('copy'); } catch { ok = false; }
  ta.remove();
  before?.focus?.({ preventScroll: true });
  if (ok) return true;
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch {
    return false;
  }
}
