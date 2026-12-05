// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// gutter.js — Do-file Editor line-number gutter (T4, P8.1).
// Self-contained ES module; the gutter DOM is built here at init time, same
// panes.js-style JS-injection idiom (panes.js builds the pane-resizer handles
// the same way). The editor bar's Line numbers switch turns it on and off.

const STORAGE_KEY = 'piet-editor-gutter';

let _ta       = null;   // #doedit-text
let _gutterEl = null;   // #doedit-gutter — the injected line-number column
let _lineEls  = [];     // one <span> per rendered line number, in order
let _errLine  = null;   // 1-based line number currently highlighted, or null

function _enabled() {
  // Absent = ON; only an explicit '0' turns it off.
  return localStorage.getItem(STORAGE_KEY) !== '0';
}

function _lineCount() {
  if (!_ta) return 1;
  const m = _ta.value.match(/\n/g);
  return (m ? m.length : 0) + 1;
}

function _renderLines() {
  if (!_gutterEl || !_ta) return;
  const n = _lineCount();
  if (_lineEls.length === n) return;   // cheap common case: line count unchanged mid-edit

  _gutterEl.textContent = '';
  _lineEls = [];
  const frag = document.createDocumentFragment();
  for (let i = 1; i <= n; i++) {
    const span = document.createElement('span');
    span.className = 'gutter-line';
    span.textContent = String(i);
    frag.appendChild(span);
    _lineEls.push(span);
  }
  _gutterEl.appendChild(frag);

  // A rebuild just wiped whatever span carried the error highlight — re-apply
  // it against the fresh set of spans if one was active.
  if (_errLine != null) setGutterErrorLine(_errLine);
}

/**
 * Build and wire the gutter beside #doedit-text. A second call on the same
 * textarea only shows the gutter again (after the switch hid it); a new
 * textarea (a fresh page) gets a fresh gutter. Does nothing if the editor
 * textarea isn't in the DOM yet or if the user has the feature off.
 *
 * DOM approach (per the brief's own uncertainty about wrappers): #doedit-
 * overlay is `display:flex; flex-direction:column` (piet.css) with
 * #doedit-text the sole flex:1 content row — there is no existing flex-ROW
 * ancestor to lay a gutter beside the textarea. Rather than touch piet.css
 * (out of Lane β's file ownership) or editing index.html (also out of
 * scope — DOM must be built here), this wraps gutter+textarea in ONE new
 * flex-row container (#doedit-editor-row), MOVING the existing #doedit-text
 * node inside it (insertBefore + appendChild on the same node — the
 * textarea keeps its identity, value, listeners, everything; it is not
 * cloned or recreated). This is the do-file editor surface, not
 * #console-body, so the "no wrapper divs" rule (constraint (a), which is
 * scoped specifically to console.js's block bookkeeping / Save Results /
 * elision marker) does not apply here.
 */
export function initGutter() {
  if (!_enabled()) return;             // '0' in localStorage → true no-op, nothing built, nothing to hide
  const ta = document.getElementById('doedit-text');
  if (!ta) return;
  if (_gutterEl && _ta === ta) { _gutterEl.hidden = false; return; }   // already built on this editor
  // The syntax highlighter wraps the textarea in #doedit-code; the gutter
  // goes beside that wrapper, not inside it.
  const body = ta.parentElement && ta.parentElement.id === 'doedit-code' ? ta.parentElement : ta;
  const parent = body.parentElement;
  if (!parent) return;

  let row = document.getElementById('doedit-editor-row');
  let gutter = document.getElementById('doedit-gutter');
  if (!row || !row.contains(ta)) {
    row = document.createElement('div');
    row.id = 'doedit-editor-row';
    gutter = document.createElement('div');
    gutter.id = 'doedit-gutter';
    gutter.setAttribute('aria-hidden', 'true');
    parent.insertBefore(row, body);
    row.appendChild(gutter);
    row.appendChild(body);   // moves the existing node — same element, same value/listeners
  }
  gutter.hidden = false;

  _ta = ta;
  _gutterEl = gutter;
  _lineEls = [];
  gutter.textContent = '';

  _ta.addEventListener('input', _renderLines);
  _ta.addEventListener('scroll', () => {
    if (_ta === ta && _gutterEl) _gutterEl.scrollTop = ta.scrollTop;
  });

  _renderLines();
}

export function isGutterOn() {
  return _enabled();
}

/** The editor bar's Line numbers switch: takes effect at once and is kept in
 *  'piet-editor-gutter' ('0' = off, absent = on). */
export function setGutterOn(on) {
  if (on) localStorage.removeItem(STORAGE_KEY);
  else localStorage.setItem(STORAGE_KEY, '0');
  if (on) {
    initGutter();
  } else if (_gutterEl) {
    _gutterEl.hidden = true;
  }
}

/** Re-count the lines after the textarea's text was set from code (a file
 *  load, Clear): that fires no `input` event, so the gutter would otherwise
 *  keep the old count until the user types. No-op when the gutter is off. */
export function refreshGutter() {
  _renderLines();
}

/** Highlight line `n` (1-based) in the gutter, clearing any previous
 *  highlight. No-op if the gutter isn't initialized (feature off, or
 *  initGutter() hasn't run/found the textarea yet). */
export function setGutterErrorLine(n) {
  _errLine = n;
  if (!_gutterEl) return;
  for (const span of _lineEls) span.classList.remove('gutter-err-line');
  const idx = n - 1;
  if (idx >= 0 && idx < _lineEls.length) {
    _lineEls[idx].classList.add('gutter-err-line');
  }
}

/** Clear the error-line highlight (e.g. once the user fixes/re-runs). */
export function clearGutterErrorLine() {
  _errLine = null;
  if (!_gutterEl) return;
  for (const span of _lineEls) span.classList.remove('gutter-err-line');
}
