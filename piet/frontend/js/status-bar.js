// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Session facts in the status bar — working directory, sort order, panel
// setting, unsaved changes — read from the `session.state` route after every
// command that can change them. Until the app answers that route, the fields
// stay hidden and current() is null.
import { copyText } from './clipboard.js';
import { flashStatus } from './status-flash.js';

/** Pure: `path` cut from the left to at most `max` characters, at a folder
 *  boundary when there is one ("…/projects/study/data"). */
export function shortenPath(path, max = 48) {
  if (path.length <= max) return path;
  const tail = path.slice(path.length - (max - 1));
  const cut = tail.search(/[\\/]/);
  return '…' + (cut > 0 && cut < tail.length - 1 ? tail.slice(cut) : tail);
}

/** Pure: the panel setting as the command that makes it, or ''. */
export function xtsetText(xt) {
  if (!xt || (!xt.panelvar && !xt.timevar)) return '';
  return xt.panelvar ? ['xtset', xt.panelvar, xt.timevar].filter(Boolean).join(' ') : `tsset ${xt.timevar}`;
}

export function createStatusBar({ getClient }) {
  let state = null;          // the last session.state reply, or null
  let timer = null;          // a refresh waiting for the current command to finish
  let unsupported = false;   // the app does not answer session.state…
  let askedClient = null;    // …as far as this client is concerned

  const el = id => document.getElementById(id);

  function render() {
    const cwd = el('status-cwd');
    if (cwd) {
      cwd.hidden = !state?.cwd;
      cwd.textContent = state?.cwd ? shortenPath(state.cwd) : '';
      cwd.title = state?.cwd ? `${state.cwd}\nClick to copy the working directory` : '';
    }
    const sort = el('status-sort');
    if (sort) {
      const keys = state?.sortedby ?? [];
      sort.hidden = keys.length === 0;
      sort.textContent = keys.length ? `sorted by: ${keys.join(' ')}` : '';
    }
    const xt = el('status-xtset');
    if (xt) {
      const text = xtsetText(state?.xtset);
      xt.hidden = !text;
      xt.textContent = text;
    }
    const changed = el('status-changed');
    if (changed) changed.hidden = !state?.changed;
  }

  async function refresh() {
    const client = getClient();
    if (client !== askedClient) { askedClient = client; unsupported = false; }
    if (unsupported || !client) return state;
    try {
      state = await client.sessionState();
    } catch (err) {
      state = null;
      if (/\[unknown_route\]/.test(String(err?.message))) unsupported = true;
    }
    render();
    document.dispatchEvent(new window.CustomEvent('piet:session-state', { detail: state }));
    return state;
  }

  /** Coalesce the several signals one command sends into one request. */
  function scheduleRefresh() {
    if (timer) return;
    timer = setTimeout(() => { timer = null; refresh(); }, 0);
  }

  /** `cls` is handled in the window and never reaches the session: nothing to ask. */
  function onHistory(ev) {
    if (!/^\s*cls\s*$/i.test(ev.detail?.cmd ?? '')) scheduleRefresh();
  }

  function bind() {
    // A finished command lands in History; a dataset change (File ▸ Open,
    // the Variables pane, a do-file) refreshes the Variables pane. (The same
    // function twice is one listener, so binding again adds nothing.)
    document.addEventListener('piet:history-appended', onHistory);
    document.addEventListener('piet:vars-updated', scheduleRefresh);
    el('status-cwd')?.addEventListener('click', async () => {
      if (!state?.cwd) return;
      const ok = await copyText(state.cwd);
      flashStatus(ok ? 'Copied the working directory' : 'Could not copy the working directory', 2500);
    });
    render();
  }

  return { bind, refresh, current: () => state };
}
