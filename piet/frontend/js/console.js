// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// console.js — append-only results console
// Text formatting lives in estimation-format.js (the critical path, formatEstimation()) and table-format.js.

import { fmtObs, escHtml } from './util.js';
import { renderGraph, renderEventStudyBlock } from './graph.js';
import { getCachedPietVersion } from './api.js';
import { cacheSummarizeStats } from './varstats.js';
import { setMemoryBudgetMb, consoleCaps, estimateBlockBytes } from './console-budget.js';
import { registerGraph } from './graphics-gallery-store.js';
import { noviceErrorHint } from './error-hints.js';
import { formatEstimation } from './estimation-format.js';
import { formatCorrelate, formatSummarize, formatTabulate, formatDescribe, formatEstimatesTable, formatMiImpute } from './table-format.js';
import { formatListing } from './list-format.js';

// Compatibility re-exports: the DOM runner and the browser test pages import these names from console.js.
export { DEFAULT_MEMORY_BUDGET_MB, setMemoryBudgetMb } from './console-budget.js';
export { setGraphSpillMaxBytes, setGraphSpill, registerGraph, getGraphs, getGraphEntries, getGraphById,
         getResidentGraph, getGraphsAsync, getGraphSpilledCount, flushGraphSpill, getGraphDroppedCount,
         getGraphGalleryElidedCount, clearGraphGallery } from './graphics-gallery-store.js';
export { noviceErrorHint } from './error-hints.js';
export { formatEstimation } from './estimation-format.js';
export { formatCorrelate, formatSummarize, formatTabulate, formatDescribe } from './table-format.js';

// ─── DOM refs (set by init) ───────────────────────────────────────────────────
let _bodyEl  = null;   // #console-body — where blocks are appended
let _wrapEl  = null;   // #console-wrap — the scrollable container (parent of _bodyEl)
let _emptyEl = null;   // the empty-state SVG overlay (z-index 1)

// Scroll state
let _userScrolledUp = false;
let _jumpPill = null;

// Live blocks currently held in the DOM, oldest-first (mirrors _bodyEl's
// children minus the elision marker, which is tracked separately below).
let _liveBlocks  = [];     // [{ el, bytes }]
let _liveBytes   = 0;
let _elisionEl   = null;   // the single "…older output trimmed" marker node
let _elidedCount = 0;      // cumulative blocks dropped this session

// C4 (P8-S9): live-coding anchor — the single most-recent ESTIMATION block,
// tracked so the NEXT one can strip .block-active off it before handing the
// class to itself. Only ONE block ever carries .block-active at a time (the
// "say it, point at it" target during a lecture — mockup §2 `.blk.active`,
// state grammar §4 "active (tab/latest block/Run)"). Not reset by the P7 cap
// eviction above — a block only loses .block-active when a NEWER estimation
// block supersedes it, never by aging out of the byte/count budget (an
// evicted-while-still-active node is simply detached; classList ops on a
// detached node are harmless no-ops, and the next estimation block corrects
// the reference regardless).
let _activeBlockEl = null;

// BUG-1473: `display ... _continue` leaves its line open (a display block
// flagged `continue`), and the next display's text goes on that line -- the
// join doexec.cpp's pushBlock makes in the stored transcript. A command echo
// between them closes the line, as in Stata's log. A streaming do-run has already shown the first block when
// the next one comes (streamed, not stored), so it is joined here. Any other
// block closes the line, and so does the start of a run (endDisplayLine, from
// app.js's setBusy): the transcript joins within one run only.
let _openDisplayEl = null;
/** Close an open `_continue` display line (a new run starts on its own line). */
export function endDisplayLine() { _openDisplayEl = null; }

// T3 (P8.1): output fold/unfold ("안2-lite"). An `echo` block (the
// `. <command>` line) is a fold head; its group is every flat sibling that
// follows it up to (not including) the next fold head — computed
// POSITIONALLY at fold-time by _setFold() below, not stored on the
// blocks (see the deviation note at its call site in appendBlock). Zero DOM
// structure change either way (constraint (a)): every block stays a flat
// sibling of #console-body, so the P7 cap eviction, Save Results' direct-
// children walk, and the elision marker all keep working unmodified. Blocks
// appended before the FIRST echo of a session (e.g. a boot-time note) have
// no fold head to their left and are simply never foldable.
//
// Bookkeeping lives in JS properties on the head element (never attributes),
// so a block's outerHTML stays what it was at append time:
//   head._foldHasOutput — set when the first block lands after it (a head with
//                         no output folds nothing; the CSS chevron uses :has()
//                         for the same test);
//   head._foldStats     — while closed, what the fold hides (summary text).
// _lastHeadEl is the head new blocks join (a do-file still streaming into a
// group the user has closed joins the fold). The two counters drive the
// Results header's Fold all / Unfold all button without rescanning the log.
let _lastHeadEl = null;
let _foldableCount = 0;   // heads with output
let _closedCount = 0;     // of those, folded
let _foldAllBtn = null;   // #btn-fold-all, if the page has one

function updateElisionMarker() {
  if (!_elisionEl) {
    _elisionEl = document.createElement('div');
    _elisionEl.className = 'block block-elision block-echo';
    _bodyEl.insertBefore(_elisionEl, _bodyEl.firstChild);   // stays at the oldest position
  }
  _elisionEl.textContent = `…older output trimmed (${_elidedCount} blocks)`;
}

// Drop the OLDEST live blocks until both the byte and block-count budgets
// are satisfied again. Only ever removes whole blocks already in the DOM —
// never touches the content of a block that survives, so anything below the
// cap renders byte-identically to an uncapped session.
function enforceConsoleCap() {
  const { byteBudget, blockCount } = consoleCaps();
  let trimmed = 0;
  while (_liveBlocks.length > 0 &&
         (_liveBlocks.length > blockCount || _liveBytes > byteBudget)) {
    const oldest = _liveBlocks.shift();
    _forgetFoldHead(oldest.el);
    oldest.el.remove();
    _liveBytes -= oldest.bytes;
    trimmed++;
  }
  if (trimmed > 0) {
    _elidedCount += trimmed;
    updateElisionMarker();
    _syncFoldAllButton();
  }
}

// A head about to be evicted by the cap: its hidden followers survive it, so
// show them again (nothing would be left to reopen them), and drop it from the
// fold counters.
function _forgetFoldHead(el) {
  if (el === _lastHeadEl) _lastHeadEl = null;
  if (!el._foldHasOutput) return;
  if (el.classList.contains('fold-closed')) {
    for (let node = el.nextElementSibling;
         node && !node.classList.contains('block-fold-head');
         node = node.nextElementSibling) {
      node.classList.remove('block-folded');
    }
    _closedCount--;
  }
  _foldableCount--;
}

export function initConsole(consoleEl, emptyEl, jumpPill, memoryBudgetMb) {
  _bodyEl  = consoleEl;
  _wrapEl  = consoleEl.parentElement;  // #console-wrap is the overflow:auto element
  _emptyEl = emptyEl;
  _jumpPill = jumpPill;
  if (memoryBudgetMb != null) setMemoryBudgetMb(memoryBudgetMb);
  _lastHeadEl = null;
  _foldableCount = 0;
  _closedCount = 0;
  _foldAllBtn = document.getElementById('btn-fold-all');
  // The same function object each time, so a second initConsole() on the same
  // page does not add a second listener.
  if (_foldAllBtn) _foldAllBtn.addEventListener('click', _onFoldAllClick);
  _syncFoldAllButton();

  _wrapEl.addEventListener('scroll', () => {
    const atBottom =
      _wrapEl.scrollHeight - _wrapEl.scrollTop - _wrapEl.clientHeight < 4;
    _userScrolledUp = !atBottom;
    if (_jumpPill) _jumpPill.hidden = atBottom;
  });
}

// ─── Public API ───────────────────────────────────────────────────────────────

// BUG-150: `exit` is not an error — it is the executor's HALT SENTINEL, and
// its sentinel happens to be an untagged error block whose message is exactly
// "exit" or "exit <n>" (dispatcher.cpp's exit arm; the CommandErrorResult
// `code` enum is frozen, so the intended "program_exit" is coerced to
// engine_error at construction and cannot be used to tell the two apart —
// recognising the message SHAPE is the established mechanism, doexec.cpp's
// parseCleanExitMessage, BUG-139).
//
// Headless already reinterprets it twice: --do returns the requested rc, and
// handleUncapturedError() ERASES the sentinel from the stored block list. The
// GUI still painted it red because the live {kind:"block"} stream (N6) pushes
// each block as it completes — BEFORE that erase — so a clean run's last card
// was an alarming engine_error even though the batch response no longer
// carried it. Recognising it here, at the ONE append point both the streamed
// and the batch path go through, makes the two transports agree: the sentinel
// renders nothing at all, and applyDoResult() prints the single neutral
// "do-file ended" line instead (app.js).
const CLEAN_EXIT_RE = /^exit(\s+-?\d+)?$/;
export function isCleanExitSentinel(block) {
  return !!block && block.type === 'error' && !block.captured &&
         CLEAN_EXIT_RE.test(String(block.message ?? '').trim());
}

/** Append a ResultBlock (dispatch on .type). */
export function appendBlock(block) {
  if (!_bodyEl) return;
  if (isCleanExitSentinel(block)) return;   // BUG-150 — see above
  hideEmpty();

  // BUG-1473: a display continuing an open `_continue` line joins it.
  if (block.type === 'display' && _openDisplayEl && _openDisplayEl.isConnected) {
    _openDisplayEl.displayText += block.text ?? '';
    _openDisplayEl.displayWidth ??= block.linesize;
    _openDisplayEl.textContent = wrapDisplayText(_openDisplayEl.displayText, _openDisplayEl.displayWidth);
    const live = _liveBlocks.find(b => b.el === _openDisplayEl);
    const bytes = estimateBlockBytes(block);
    if (live) { live.bytes += bytes; _liveBytes += bytes; }
    // Folded with its group: the closed head's line count follows the text.
    if (_openDisplayEl.classList.contains('block-folded') && _lastHeadEl) _summarizeFold(_lastHeadEl);
    if (!block.continue) _openDisplayEl = null;
    enforceConsoleCap();
    if (!_userScrolledUp) _wrapEl.scrollTop = _wrapEl.scrollHeight;
    return;
  }
  // A command echo takes the rest of an open `_continue` line (Stata's log):
  // what comes after it starts a new line.
  _openDisplayEl = null;

  let el;
  switch (block.type) {
    case 'echo':             el = renderEcho(block);           break;
    case 'display':          el = renderDisplay(block);        break;
    // B9 (P8-S7): synthetic, client-only block — app.js's runCommand()
    // intercepts `note <text>` / `* <text>` before it ever reaches
    // client.command(), so this block type never crosses the wire.
    case 'note':              el = renderNote(block);           break;
    case 'estimation':       el = renderEstimation(block);     break;
    case 'summarize':
      el = renderSummarize(block);
      cacheSummarizeStats(block);   // B14(a): passive per-var stats cache for panels.js's detail card
      break;
    case 'tabulate':         el = renderTabulate(block);       break;
    case 'describe':         el = renderDescribe(block);       break;
    // `mi impute`'s accounting table (table-format.js formatMiImpute)
    case 'mi':
      el = block.subcommand === 'impute' ? renderMiImpute(block)
                                         : renderEcho({ type: 'echo', text: JSON.stringify(block) });
      break;
    case 'data_mutation':    el = renderMutation(block);       break;
    case 'graph':
      registerGraph(block);            // gallery always collects (even suppressed)
      if (block.suppressed) return;     // set graphics off → skip live console append
      el = renderGraph(block);
      break;
    case 'error':            el = renderError(block);          break;
    case 'estimates_table':  el = renderEstimatesTable(block); break;
    // `list` / `duplicates list`: Stata's listing, drawn from the block's
    // `listing` object (list-format.js). A browse block without one is the
    // data browser's (execution.js opens the grid for it).
    case 'browse':
      el = block.listing ? renderListing(block)
                         : renderEcho({ type: 'echo', text: JSON.stringify(block) });
      break;
    default:
      el = renderEcho({ type: 'echo', text: JSON.stringify(block) });
  }

  // T3 (P8.1): fold-group tagging — an echo block becomes a clickable fold
  // head; every following flat sibling up to (not including) the next
  // .block-fold-head is that group's membership, determined POSITIONALLY at
  // fold-time (_toggleFold below) rather than stamped into the DOM here.
  //
  // Deviation from the original brief (which specified a module-level
  // counter written to el.dataset.group at append time): that shape leaks
  // append-call-count into a block's own outerHTML, which broke the P7 cap
  // suite's byte-identical guarantee ("P7: console cap (block-count-bound)…"
  // dom_runner.mjs:730) — its two comparison legs re-render the SAME block
  // fresh (no clearConsole reset, no replay of prior siblings) and diff
  // outerHTML against the capped survivor; a counter value baked into the
  // survivor (e.g. group="200" after 200 prior echoes) can never match the
  // fresh single-append render (group="1"). Positional grouping needs no
  // value stored on the block at all, so byte-identity holds unconditionally
  // — and it's semantically equivalent (DOM order already IS the grouping
  // signal; appendBlock never reorders blocks). See report "T3 deviation".
  if (block.type === 'echo') {
    el.classList.add('block-fold-head');
    el.tabIndex = 0;
    el.setAttribute('role', 'button');
    el.setAttribute('aria-expanded', 'true');
    el.addEventListener('click', () => _toggleFold(el));
    el.addEventListener('keydown', (e) => {
      if (!el._foldHasOutput) return;
      if (e.key === 'Enter' || e.key === ' ') {
        e.preventDefault();
        _toggleFold(el);
      } else if (e.key === 'ArrowLeft' || e.key === 'ArrowRight') {
        if (e.altKey || e.metaKey || e.ctrlKey || e.shiftKey) return;   // ⌥←/→ is app-navigation's
        e.preventDefault();
        _setFold(el, e.key === 'ArrowLeft');
      }
    });
  } else if (_lastHeadEl && _lastHeadEl.isConnected) {
    // Output joining the newest command's group. The first block makes the
    // head foldable; into a group the user has already closed (a do-file
    // still streaming) it arrives folded and the summary counts it.
    if (!_lastHeadEl._foldHasOutput) {
      _lastHeadEl._foldHasOutput = true;
      _foldableCount++;
    }
    if (_lastHeadEl.classList.contains('fold-closed')) {
      el.classList.add('block-folded');
      _addFoldStats(_lastHeadEl._foldStats, el);
      _renderFoldSummary(_lastHeadEl);
    }
  }

  // A10 (P8.1): generalize esttab's "Copy table" affordance (:1447-1464
  // below) to every coeftable-bearing block type — hover-revealed action bar
  // that copies the PRE's own textContent. Scoped by block.type rather than
  // a post-hoc querySelector so a block that merely happens to contain a
  // <pre class="coeftable"> for unrelated reasons never picks this up.
  if (block.type === 'estimation' || block.type === 'summarize' ||
      block.type === 'tabulate'   || block.type === 'describe' ||
      (block.type === 'browse' && block.listing)) {
    _addCopyBar(el);
  }

  _bodyEl.appendChild(el);
  if (block.type === 'display' && block.continue) _openDisplayEl = el;   // BUG-1473
  if (block.type === 'echo') _lastHeadEl = el;

  // C4 (P8-S9): live-coding anchor — hand .block-active to this block if
  // it's an estimation result (the mockup's demoed case: `regress` sits
  // active while the `summarize` above it stays plain), stripping it from
  // whichever block held it before. Scoped to 'estimation' only — echo/
  // display/mutation/etc. aren't "results" in the pointing-target sense.
  if (block.type === 'estimation') {
    if (_activeBlockEl) _activeBlockEl.classList.remove('block-active');
    el.classList.add('block-active');
    _activeBlockEl = el;
  }

  // P7: track this block against the byte/block-count cap and drop the
  // oldest live blocks if either budget is now exceeded. Pure bookkeeping —
  // the block just appended (and every surviving one) is never mutated.
  const bytes = estimateBlockBytes(block);
  _liveBlocks.push({ el, bytes });
  _liveBytes += bytes;
  enforceConsoleCap();
  _syncFoldAllButton();

  if (!_userScrolledUp) {
    _wrapEl.scrollTop = _wrapEl.scrollHeight;
  }
}

// T3 (P8.1): click/Enter/Space on an echo (fold head) toggles its group.
// Guard: an in-progress text selection means this click was a copy-drag
// over the echo text (e.g. ⌘C-by-drag of the command line), not a fold
// request — bail without touching anything.
function _toggleFold(headEl) {
  if (window.getSelection().toString() !== '') return;
  _setFold(headEl, !headEl.classList.contains('fold-closed'));
}

/** Fold (closed=true) or unfold one command group: every flat sibling
 *  FOLLOWING the head, up to (not including) the next .block-fold-head,
 *  gets or loses `.block-folded` (display:none). Positional, not a stored-id
 *  lookup — see the deviation note where the head's class is assigned in
 *  appendBlock. The head itself never hides: it flips `.fold-closed` and,
 *  while closed, carries `data-fold-summary` (what is hidden, drawn by a
 *  pseudo-element so the head's textContent never changes). A head with no
 *  output folds nothing. */
export function setFold(headEl, closed) {
  if (!headEl || !headEl._foldHasOutput) return;
  _setFold(headEl, closed);
}

function _setFold(headEl, closed) {
  if (!headEl._foldHasOutput || headEl.classList.contains('fold-closed') === closed) return;
  const stats = { lines: 0, graphs: 0, error: false, blocks: 0 };
  for (let node = headEl.nextElementSibling;
       node && !node.classList.contains('block-fold-head');
       node = node.nextElementSibling) {
    node.classList.toggle('block-folded', closed);
    if (closed) _addFoldStats(stats, node);
  }
  headEl.classList.toggle('fold-closed', closed);
  headEl.setAttribute('aria-expanded', String(!closed));
  if (closed) {
    headEl._foldStats = stats;
    _renderFoldSummary(headEl);
    _closedCount++;
  } else {
    headEl._foldStats = null;
    delete headEl.dataset.foldSummary;
    headEl.classList.remove('fold-has-error');
    _closedCount--;
  }
  _syncFoldAllButton();
}

// Text lines and graphs one hidden block holds. Blocks drawn as <pre> count
// the <pre> lines (not a copy bar's button text, not a graph's tick labels).
function _addFoldStats(stats, el) {
  stats.blocks++;
  if (el.classList.contains('block-error')) stats.error = true;
  if (el.classList.contains('block-graph')) { stats.graphs++; return; }
  stats.graphs += el.querySelectorAll('.block-graph').length;
  const pres = el.querySelectorAll('pre');
  const texts = pres.length ? Array.from(pres, (p) => p.textContent) : [el.textContent];
  for (const t of texts) {
    const body = t.replace(/\n+$/, '');
    if (body) stats.lines += body.split('\n').length;
  }
}

// Recount a closed group from the DOM (a `_continue` line grew in place).
function _summarizeFold(headEl) {
  if (!headEl.classList.contains('fold-closed')) return;
  const stats = { lines: 0, graphs: 0, error: false, blocks: 0 };
  for (let node = headEl.nextElementSibling;
       node && !node.classList.contains('block-fold-head');
       node = node.nextElementSibling) {
    _addFoldStats(stats, node);
  }
  headEl._foldStats = stats;
  _renderFoldSummary(headEl);
}

// "⋯ 14 lines · 1 graph", with "· error" when the fold hides a failure, so a
// folded error is never silent (the head also turns the error colour).
function _renderFoldSummary(headEl) {
  const { lines, graphs, error, blocks } = headEl._foldStats;
  const parts = [];
  if (lines)  parts.push(`${lines} line${lines === 1 ? '' : 's'}`);
  if (graphs) parts.push(`${graphs} graph${graphs === 1 ? '' : 's'}`);
  if (!parts.length) parts.push(`${blocks} block${blocks === 1 ? '' : 's'}`);
  if (error)  parts.push('error');
  headEl.dataset.foldSummary = `⋯ ${parts.join(' · ')}`;
  headEl.classList.toggle('fold-has-error', error);
}

/** Fold (closed=true) or unfold every command group that has output. */
export function setAllFolds(closed) {
  if (!_bodyEl) return;
  for (const head of _bodyEl.querySelectorAll('.block-fold-head')) _setFold(head, closed);
}

/** Unfold the group that hides `node` (a find match inside a folded block). */
export function unfoldContaining(node) {
  if (!_bodyEl) return;
  let block = node && node.nodeType === 1 ? node : node?.parentElement;
  while (block && block.parentElement !== _bodyEl) block = block.parentElement;
  if (!block || !block.classList.contains('block-folded')) return;
  let head = block.previousElementSibling;
  while (head && !head.classList.contains('block-fold-head')) head = head.previousElementSibling;
  if (head) _setFold(head, false);
}

function _onFoldAllClick() {
  setAllFolds(_closedCount < _foldableCount);
}

// Fold all while anything is open, Unfold all once everything is folded,
// hidden when no command has output to fold.
function _syncFoldAllButton() {
  if (!_foldAllBtn) return;
  _foldAllBtn.hidden = _foldableCount === 0;
  const allClosed = _foldableCount > 0 && _closedCount === _foldableCount;
  _foldAllBtn.textContent = allClosed ? 'Unfold all' : 'Fold all';
  _foldAllBtn.title = allClosed ? 'Show the output of every command' : 'Hide the output of every command, keeping the command lines';
}

// A10 (P8.1): shared "Copy table" action bar — same clipboard idiom as the
// esttab actions bar below (:1447-1464 pre-T3 line numbers), generalized to
// any block whose rendered <pre class="coeftable"> should be copyable.
// Appended INSIDE the block, AFTER the <pre> (design constraint (b): never
// touches textContent; buttons live in their own action-bar div so a later
// integration step can strip `.console-action` nodes from saved logs).
function _addCopyBar(el) {
  const pre = el.querySelector('pre.coeftable');
  if (!pre) return;

  const bar = document.createElement('div');
  bar.className = 'esttab-actions block-copy-bar console-action';

  const copyBtn = document.createElement('button');
  copyBtn.textContent = 'Copy table';
  copyBtn.className = 'esttab-btn';
  copyBtn.addEventListener('click', () => {
    const text = pre.textContent;
    navigator.clipboard.writeText(text).catch(() => {
      // Fallback for environments without Clipboard API
      const ta = document.createElement('textarea');
      ta.value = text;
      document.body.appendChild(ta);
      ta.select();
      document.execCommand('copy');
      document.body.removeChild(ta);
    });
    copyBtn.textContent = 'Copied!';
    setTimeout(() => { copyBtn.textContent = 'Copy table'; }, 1500);
  });
  bar.appendChild(copyBtn);

  el.appendChild(bar);
}

/** Append multiple blocks in order, stopping at the first error for .do replay. */
export function appendBlocks(blocks) {
  let stopped = false;
  for (const b of blocks) {
    if (stopped) break;
    appendBlock(b);
    // BUG-150: a clean-exit sentinel is a halt, not a failure — it renders
    // nothing and must not set the "stop the replay" flag either, or a
    // trailing `exit` would suppress blocks the engine did emit after it.
    if (b.type === 'error' && !isCleanExitSentinel(b)) stopped = true;
  }
}

/** Clear console and re-show the empty-state overlay. */
export function clearConsole() {
  if (!_bodyEl) return;
  const blocks = _bodyEl.querySelectorAll('.block');
  blocks.forEach(b => b.remove());
  // U7 (P8 Honest Cockpit): `cls` clears the console TEXT only — the graphics
  // gallery survives (Stata parity: plots die on `graph drop _all`, not on cls).
  // P7: the elision marker (class "block") was just removed above along with
  // everything else — drop the JS-side cap-tracking state to match.
  _liveBlocks = [];
  _liveBytes = 0;
  _elisionEl = null;
  _elidedCount = 0;
  // C4: the active block (if any) was just removed above too — nothing left
  // to strip .block-active from until the next estimation block arrives.
  _activeBlockEl = null;
  _openDisplayEl = null;   // BUG-1473: its line went with the blocks
  // T3: fold membership is positional, and every block it could touch was
  // just removed above — only the head tracker and the counters reset.
  _lastHeadEl = null;
  _foldableCount = 0;
  _closedCount = 0;
  _syncFoldAllButton();
  showEmpty();
}

// ─── Empty-state management ──────────────────────────────────────────────────

function hideEmpty() {
  if (_emptyEl) _emptyEl.classList.add('hidden');
}

function showEmpty() {
  if (_emptyEl) _emptyEl.classList.remove('hidden');
}

// ─── Block renderers ─────────────────────────────────────────────────────────

function renderEcho(block) {
  const div = document.createElement('div');
  div.className = 'block block-echo';
  div.textContent = '. ' + block.text;
  return div;
}

function wrapDisplayText(text, width) {
  if (!Number.isInteger(width) || width < 3 || text.length <= width) return text;
  let result = '';
  let col = 0;
  for (const char of text) {
    if (char === '\n') {
      col = 0;
    } else {
      if (col === width) {
        result += '\n> ';
        col = 2;
      }
      ++col;
    }
    result += char;
  }
  return result;
}

function renderDisplay(block) {
  // `display` output is plain result text, NOT a command echo — no '. ' prefix.
  const div = document.createElement('div');
  div.className = 'block block-display';
  div.displayText = block.text ?? '';
  div.displayWidth = block.linesize;
  div.textContent = wrapDisplayText(div.displayText, div.displayWidth);
  return div;
}

/** B9 (P8-S7): a plain-text annotation — NOT a command, NOT engine output —
 *  rendered italic with NO '. ' prompt (SPEC III-6 label honesty: it visibly
 *  reads as "not a command" at a glance). Extends renderDisplay()'s plain-
 *  text idiom with one added class (.block-note, piet.css) rather than a
 *  second render path. */
function renderNote(block) {
  const div = document.createElement('div');
  div.className = 'block block-display block-note';
  div.textContent = block.text ?? '';
  return div;
}

// The fits Stata's ml estimates and displays (ml display): an unconverged one prints
// "convergence not achieved" above its table and, at rc 0, the warning under it.
const ML_CONVERGENCE_WARNING = new Set([
  'logit', 'probit', 'cloglog', 'logistic', 'ologit', 'oprobit', 'mlogit', 'poisson', 'nbreg',
  'tobit', 'zip', 'zinb', 'fracreg', 'heckman', 'ivprobit', 'ivtobit',
]);

function renderEstimation(block) {
  const div = document.createElement('div');
  div.className = 'block block-estimation';

  // BUG-112(8): non-fatal model-spec notes from the engine, rendered ABOVE the
  // table because that is where Stata prints them. One `note: ` line each, the
  // engine's own wording — this layer does not rephrase what the engine said.
  if (Array.isArray(block.warnings) && block.warnings.length) {
    const notes = document.createElement('pre');
    notes.className = 'coeftable est-notes';
    notes.textContent = block.warnings.map(w => `note: ${w}`).join('\n');
    div.appendChild(notes);
  }
  // Output the command prints above its table in its own words (ivprobit / ivtobit
  // `twostep first`: the first-stage regressions), drawn as given.
  if (Array.isArray(block.preamble) && block.preamble.length) {
    const pre0 = document.createElement('pre');
    pre0.className = 'coeftable est-preamble';
    pre0.textContent = block.preamble.join('\n');
    div.appendChild(pre0);
  }

  // A fit posted unconverged (converged: false). Stata's ml prints "convergence not
  // achieved" where its iteration log ends, above the table, and "Warning: Convergence
  // not achieved." under it when the command ends rc 0 (iterate(#) typed); a fit that
  // ends r(430) (the block's rc) prints the error there instead (vs-stata bank
  // 7156a9c5 `ivprobit ..., iterat(2)`, 00c8e369 `cloglog ..., iterate(2)`, 2eb95e73
  // group rep78 == 5; the same for logit, probit, logistic, ologit, oprobit, mlogit,
  // poisson, tobit, zip, zinb, fracreg). sureg's iterated fit prints the first line
  // only (130a868d `sureg ..., isure iterat(2)`). glm and nl draw their own.
  const unconverged = block.converged === false;
  const mlFit = ML_CONVERGENCE_WARNING.has(block.estimator);
  if (unconverged && (mlFit || block.estimator === 'reg3')) {
    const head = document.createElement('pre');
    head.className = 'coeftable est-convergence';
    head.textContent = 'convergence not achieved';
    div.appendChild(head);
  }

  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  // corr/correlate/pwcorr → dedicated matrix renderer (Stata lower-triangular).
  pre.textContent = block.estimator === 'corr'
    ? formatCorrelate(block)
    : formatEstimation(block);
  div.appendChild(pre);

  if (unconverged && mlFit && !(block.rc > 0)) {
    const foot = document.createElement('pre');
    foot.className = 'coeftable est-convergence';
    foot.textContent = 'Warning: Convergence not achieved.';
    div.appendChild(foot);
  }

  // csdid `estat event`: draw the event-study plot below the coefficient table.
  if (block.estat === 'event' && Array.isArray(block.event_study) && block.event_study.length) {
    div.appendChild(renderEventStudyBlock(block));
  }
  return div;
}

function renderSummarize(block) {
  const div = document.createElement('div');
  div.className = 'block block-table';

  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  pre.textContent = formatSummarize(block);
  div.appendChild(pre);
  return div;
}

function renderListing(block) {
  const div = document.createElement('div');
  div.className = 'block block-table block-listing';

  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  pre.textContent = formatListing(block.listing);
  div.appendChild(pre);
  return div;
}

function renderDescribe(block) {
  const div = document.createElement('div');
  div.className = 'block block-table';

  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  pre.textContent = formatDescribe(block);
  div.appendChild(pre);
  return div;
}

function renderMiImpute(block) {
  const div = document.createElement('div');
  div.className = 'block block-table';
  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  pre.textContent = formatMiImpute(block);
  div.appendChild(pre);
  return div;
}

function renderMutation(block) {
  const div = document.createElement('div');
  div.className = 'block block-mutation';

  const { action, new_vars, dropped_vars, n_rows_after, varlist_after, renamed } = block;
  let msg = '';
  if (action === 'open') {
    const nCols = varlist_after ? varlist_after.length : '?';
    msg = `(${nCols} vars, ${fmtObs(n_rows_after)} obs loaded)`;
  } else if (action === 'gen' || action === 'egen') {
    if (new_vars && new_vars.length) {
      msg = new_vars.map(v => `(variable ${v} created)`).join('\n');
    }
  } else if (action === 'drop') {
    if (dropped_vars && dropped_vars.length) {
      msg = `(${dropped_vars.length} variable${dropped_vars.length > 1 ? 's' : ''} dropped)`;
    } else {
      msg = `(obs dropped, ${fmtObs(n_rows_after)} obs remaining)`;
    }
  } else if (action === 'keep' || action === 'keepif' || action === 'replace') {
    msg = `(${fmtObs(n_rows_after)} obs remaining)`;
  } else if (action === 'rename' && renamed) {
    msg = `(${renamed.from} renamed to ${renamed.to})`;
  } else if (action === 'recode' && new_vars && new_vars.length) {
    msg = `(recode: new variable ${new_vars[0]} created)`;
  } else {
    msg = `(${action} completed)`;
  }
  div.textContent = msg;
  return div;
}

function renderError(block) {
  const div = document.createElement('div');
  div.className = 'block block-error';

  const { code, message, token, line_number, context, reason } = block;
  // Show error code + token so users can identify what was rejected
  // (e.g. "unsupported_option: aweights" alongside the human-readable message)
  const codeLabel = token
    ? `${escHtml(code)}: ${escHtml(token)}`
    : escHtml(code);
  let html = `<span class="err-code">${codeLabel}</span>\n<span class="err-msg">${escHtml(message)}</span>`;
  if (line_number !== undefined && context) {
    html += `\n<span class="err-stop">line ${line_number}: ${escHtml(context)}</span>`;
  }

  // Contract B v1.8.0: optional `reason` field with a user-facing hint.
  // Also surface the cached PIET version (fetched from GET /api/version on connect).
  if (reason) {
    const pietVer = getCachedPietVersion();
    const verStr  = pietVer ? `PIET ${escHtml(pietVer)}` : 'PIET';
    let hint = '';
    if (reason === 'piet_gap') {
      hint = `(not yet wired in ${verStr} — a future update will add it)`;
    } else if (reason === 'engine_gap') {
      hint = '(the cobra engine does not support this yet)';
    }
    if (hint) {
      html += `\n<span class="err-hint">${hint}</span>`;
    }
  }

  // A18/B1: curated plain-language fix line for known novice failures —
  // reuses .err-hint styling (same muted supplementary-note treatment as
  // the reason banner above) rather than adding a new CSS class, since this
  // fix is JS-only scope. Never replaces the real code/message above it.
  const novice = noviceErrorHint(block);
  if (novice) {
    html += `\n<span class="err-hint">${escHtml(novice)}</span>`;
  }

  div.innerHTML = html;

  // T4 (P8.1): error-click hook — a block carrying line_number becomes
  // clickable, dispatching a CustomEvent for the Do-file Editor / gutter to
  // react to (see INTEGRATION in the sprint report for the app.js listener
  // that calls openDoEditor()/selectEditorLine()/setGutterErrorLine()). No
  // app.js import here — mirrors panels.js's own cross-module CustomEvent
  // idiom ('piet:var-edit', 'piet:hist-send-doedit'). textContent is
  // untouched (constraint (b)) — only a class, a title, and a listener.
  if (line_number !== undefined) {
    div.classList.add('err-jump');
    div.title = `Click to jump to line ${line_number} in the Do-file Editor`;
    div.addEventListener('click', () => {
      document.dispatchEvent(new CustomEvent('piet:error-line-click', {
        detail: { line: line_number },
      }));
    });
  }

  return div;
}

function renderTabulate(block) {
  const div = document.createElement('div');
  div.className = 'block block-table';

  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  pre.textContent = formatTabulate(block);
  div.appendChild(pre);
  return div;
}

// ─── Estimates Table (esttab) ─────────────────────────────────────────────────

/**
 * Render an EstimatesTableResult block as a multi-column regression table.
 * Mirrors the 1.4.0 two-way tab render pattern: <pre> inside a .block-table,
 * with Copy and Export-CSV buttons.
 */
function renderEstimatesTable(block) {
  const div = document.createElement('div');
  div.className = 'block block-table block-estimates-table';

  // ── Formatted text rendering ──────────────────────────────────────────────
  const pre = document.createElement('pre');
  pre.className = 'coeftable';
  pre.textContent = formatEstimatesTable(block);
  div.appendChild(pre);

  // ── Action bar: Copy + Export CSV ─────────────────────────────────────────
  // A10 (P8.1): + console-action so the save-log strip (a later integration
  // step) covers this bar the same way it covers the T3 generalized one.
  const bar = document.createElement('div');
  bar.className = 'esttab-actions console-action';

  const copyBtn = document.createElement('button');
  copyBtn.textContent = 'Copy table';
  copyBtn.className = 'esttab-btn';
  copyBtn.addEventListener('click', () => {
    const text = pre.textContent;
    navigator.clipboard.writeText(text).catch(() => {
      // Fallback for environments without Clipboard API
      const ta = document.createElement('textarea');
      ta.value = text;
      document.body.appendChild(ta);
      ta.select();
      document.execCommand('copy');
      document.body.removeChild(ta);
    });
    copyBtn.textContent = 'Copied!';
    setTimeout(() => { copyBtn.textContent = 'Copy table'; }, 1500);
  });
  bar.appendChild(copyBtn);

  const csvBtn = document.createElement('button');
  csvBtn.textContent = 'Export CSV';
  csvBtn.className = 'esttab-btn';
  csvBtn.addEventListener('click', () => {
    const csv = block.csv || '';
    const blob = new Blob([csv], { type: 'text/csv' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = 'esttab.csv';
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    URL.revokeObjectURL(url);
  });
  bar.appendChild(csvBtn);

  div.appendChild(bar);
  return div;
}
