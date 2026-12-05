// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// The native window title, composed from the parts two features own: the open
// dataset ("PIET — auto.dta", set by the execution controller) and whether a
// do-file has unsaved changes (a leading "● ", set by the editor).

let _getClient = () => null;
let _base = 'PIET';
let _edited = false;
let _shown = null;

export function initWindowTitle(getClient) {
  _getClient = getClient;
}

export function setWindowTitleBase(text) {
  _base = text;
  push();
}

export function setWindowTitleEdited(edited) {
  _edited = !!edited;
  push();
}

// No bridge, no window chrome to retitle; a failed retitle is cosmetic only.
function push() {
  const client = _getClient();
  if (!client || !client.native) return;
  const title = (_edited ? '● ' : '') + _base;
  if (title === _shown) return;
  _shown = title;
  client.setWindowTitle(title).catch(() => { /* cosmetic only */ });
}
