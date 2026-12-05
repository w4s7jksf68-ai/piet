// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// The open do-file tabs, kept for the next launch.
//
// Two localStorage keys:
//   'piet-editor-tabs'  the tab list (path or name, unsaved flag, active tab)
//                       and the text of untitled/unsaved tabs while it fits a
//                       budget. Mirrored into the native ui_state, whose whole
//                       blob is capped at 64 KB, so the texts there are optional.
//   'piet-editor-texts' the full text of every tab, on this machine only. It
//                       also lets a file that has since disappeared reopen as
//                       unsaved text instead of vanishing.

export const TABS_KEY = 'piet-editor-tabs';
const TEXTS_KEY = 'piet-editor-texts';
// Bytes the texts may take in the ui_state blob, well inside its 64 KB. The
// blob holds this key's JSON as a JSON string, so a text is encoded twice
// there (a quote becomes \", then \\\"; Hangul is 3 bytes in UTF-8).
const MIRRORED_TEXT_BUDGET = 24 * 1024;
const mirroredBytes = text => new TextEncoder().encode(JSON.stringify(JSON.stringify(text))).length;

/** `tabs`: [{ path, label, dirty, text }]. */
export function writeSession(tabs, active) {
  let budget = MIRRORED_TEXT_BUDGET;
  const list = tabs.map(t => {
    const entry = t.path ? { path: t.path } : { label: t.label };
    if (t.dirty) entry.dirty = true;
    const bytes = !t.path || t.dirty ? mirroredBytes(t.text) : Infinity;
    if (bytes <= budget) {
      entry.text = t.text;
      budget -= bytes;
    }
    return entry;
  });
  try { localStorage.setItem(TABS_KEY, JSON.stringify({ active, tabs: list })); } catch { /* storage full or denied */ }
  try { localStorage.setItem(TEXTS_KEY, JSON.stringify(tabs.map(t => [t.path || t.label, t.text]))); } catch { /* storage full or denied */ }
}

/** The stored 'piet-editor-tabs' value with the texts taken out, for a
 *  ui_state blob that would not fit with them. */
export function withoutTexts(stored) {
  try {
    const saved = JSON.parse(stored);
    for (const t of saved.tabs) delete t.text;
    return JSON.stringify(saved);
  } catch {
    return null;
  }
}

/** { active, tabs: [{ path, label, dirty, text }] } or null. `text` is the
 *  best copy kept (null if none). */
export function readSession() {
  let saved = null, texts = null;
  try { saved = JSON.parse(localStorage.getItem(TABS_KEY) || 'null'); } catch { saved = null; }
  if (!saved || !Array.isArray(saved.tabs) || !saved.tabs.length) return null;
  try { texts = JSON.parse(localStorage.getItem(TEXTS_KEY) || 'null'); } catch { texts = null; }
  if (!Array.isArray(texts)) texts = [];
  const tabs = saved.tabs.map((t, i) => {
    if (!t || typeof t !== 'object') return null;
    const path = typeof t.path === 'string' && t.path ? t.path : null;
    const label = typeof t.label === 'string' ? t.label : null;
    // A local text belongs to this tab only if it was kept for the same file or name.
    const local = Array.isArray(texts[i]) && texts[i][0] === (path || label) && typeof texts[i][1] === 'string'
      ? texts[i][1] : null;
    return { path, label, dirty: t.dirty === true, text: local ?? (typeof t.text === 'string' ? t.text : null) };
  }).filter(Boolean);
  const active = Number.isInteger(saved.active) ? Math.max(0, Math.min(tabs.length - 1, saved.active)) : 0;
  return tabs.length ? { active, tabs } : null;
}
