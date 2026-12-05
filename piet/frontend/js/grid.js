// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// grid.js — Virtualized data-browser grid (the Data Browser overlay).
// Keeps ≤ ~100 DOM rows via spacer divs, REUSING those row nodes across scroll
// frames (rebuilt in place, not torn down + recreated every frame); row height
// is fixed at 24 px. Fetches 300-row windows from GET /api/browse, caches ≤ 3.

// A3-07: 24px was hardcoded here AND in piet.css's `.browser-cell { height }` —
// two sources of truth that could silently drift. This is now only the
// fallback default (used when no stylesheet is loaded, e.g. some test
// harnesses); _build() measures the real value from a live `.browser-cell` and
// overrides `this._rowH` so piet.css stays the single source of truth.
import { fmtG } from './util.js';
import { flashStatus } from './status-flash.js';
import { copyText } from './clipboard.js';
import { formatKeys, matchesKeys } from './actions.js';

const ROW_H_FALLBACK = 24;   // px
const PAGE_SIZE = 300;  // rows per fetch window
// Column widths the user dragged or fitted, by variable name, for the session
// (every browse of the same variable keeps its width).
const COL_WIDTHS = new Map();
const COL_W_MIN = 40, COL_W_MAX = 600;   // px
const CHAR_W_FALLBACK = 7.5;              // px per monospace character, unmeasured
// SPEC II-3 (wired 2026-09-02): the cache depth and prefetch depth follow the
// user's memory budget instead of being constants. gridCapsForBudget() is the
// pure map (pinned by the DOM runner); setGridMemoryBudgetMb() is what app.js
// pushes the live setting through, beside console.js's setMemoryBudgetMb().
// Defaults below are the pre-wiring constants, so a page that never pushes a
// budget behaves exactly as before.
let PREFETCH  = 1;    // windows to prefetch ahead
let MAX_CACHE = 3;    // windows to keep in memory (~360 KB for a few cols)

/** Pure: {maxCache, prefetch} for a memory budget in MB. One window is ~360 KB
 *  for a few columns, so 256 MB of budget per cached window is a very safe
 *  ratio; floor 3 (the historical constant), ceiling 32; prefetch deepens to 2
 *  windows once the cache can hold 8. */
export function gridCapsForBudget(mb) {
  const m = Number(mb);
  if (!Number.isFinite(m) || m <= 0) return { maxCache: 3, prefetch: 1 };
  const maxCache = Math.max(3, Math.min(32, Math.round(m / 256)));
  return { maxCache, prefetch: maxCache >= 8 ? 2 : 1 };
}

/** Push the live memory budget in; returns the caps now in force. */
export function setGridMemoryBudgetMb(mb) {
  const caps = gridCapsForBudget(mb);
  MAX_CACHE = caps.maxCache;
  PREFETCH = caps.prefetch;
  return caps;
}
const VISIBLE_BUFFER = 10; // extra rows to render above/below viewport

// P1-A2 (UX-052 back half): Stata date-family calendar decode, front-end side.
//
// The engine stores every `%t*` column as the RAW Stata family index (P1-A1
// decision Q1=(b): value-identical to Stata's own storage, no ×7 rescale), and
// A0 carries the format string through to `col.format`. So the whole render is
// a pure index→text decode here — no engine call, no column mutation.
//
// Truth source = StataNow 19.5 BE, captured verbatim into
// test/fixtures/stata_date_render.txt (RENDER|<fmt>|<raw>|<string> per case).
// Note the oracle's leading spaces (" 2020w1" vs "1959w52") are `display`'s
// right-alignment padding to the format's fixed width, NOT part of the value's
// text — grid cells are right-aligned by piet.css, so the padding is dropped
// and the fixture is compared trimmed.
const T_MONTHS = ['jan', 'feb', 'mar', 'apr', 'may', 'jun',
                  'jul', 'aug', 'sep', 'oct', 'nov', 'dec'];
const T_MONTHS_FULL = ['January', 'February', 'March', 'April', 'May', 'June',
                        'July', 'August', 'September', 'October', 'November', 'December'];
const MS_PER_DAY = 86400000;
const TD_EPOCH_MS = Date.UTC(1960, 0, 1);   // %td index 0 = 01jan1960

// Floor division/modulo. JS `%` keeps the DIVIDEND's sign, so a pre-1960 index
// (-1) would decode to "1960w0" instead of Stata's "1959w52". Every family
// below runs before its epoch too, so both halves must floor, not truncate.
function _fdiv(a, b) { return Math.floor(a / b); }
function _fmod(a, b) { return a - _fdiv(a, b) * b; }

/**
 * Decode one Stata date-family index to its default display string.
 * `family` is the letter after `%t`. Returns null when this renderer does not
 * own the family — the caller then falls through to the numeric path.
 */
function fmtStataDate(val, family) {
  if (!Number.isFinite(val)) return null;
  const i = Math.floor(val);   // indices are integral; floor keeps pre-epoch sign
  switch (family) {
    case 'd': {
      const d = new Date(TD_EPOCH_MS + i * MS_PER_DAY);
      if (Number.isNaN(d.getTime())) return null;   // beyond JS Date's range
      return String(d.getUTCDate()).padStart(2, '0') +
             T_MONTHS[d.getUTCMonth()] + d.getUTCFullYear();
    }
    // Fixed-52-week years (DESIGN-dates-fmt.md §3.2): every year holds exactly
    // 52 Stata-weeks — week 52 absorbs the extra 8-9 days — so the year/week
    // split is plain floor arithmetic on 52, never a 7-day grid.
    case 'w': return `${1960 + _fdiv(i, 52)}w${_fmod(i, 52) + 1}`;
    case 'm': return `${1960 + _fdiv(i, 12)}m${_fmod(i, 12) + 1}`;
    case 'q': return `${1960 + _fdiv(i,  4)}q${_fmod(i,  4) + 1}`;
    case 'h': return `${1960 + _fdiv(i,  2)}h${_fmod(i,  2) + 1}`;
    // %ty is the exception: the stored value IS the calendar year, not an
    // offset (DESIGN-dates-fmt.md §3.1). Rescaling it is the regression this
    // case exists to prevent.
    case 'y': return String(i);
    // %tc (P1-A2B) is millisecond-scale, so it is the one family whose index is
    // NOT a day count: split it into days + milliseconds-within-day by the same
    // floor arithmetic the offset families use (a truncating split would put
    // every pre-1960 instant on the wrong calendar day), then reuse the %td
    // layout for the date half. Stata's default %tc display TRUNCATES the
    // sub-second remainder — 00:00:00.500 shows as `00:00:00`, not `00:00:01`
    // — which is why the oracle carries the `…123`/`…999` cases.
    case 'c': {
      const days = _fdiv(i, MS_PER_DAY);
      const rem  = _fmod(i, MS_PER_DAY);
      const d = new Date(TD_EPOCH_MS + days * MS_PER_DAY);
      if (Number.isNaN(d.getTime())) return null;   // beyond JS Date's range
      const hh = String(_fdiv(rem, 3600000)).padStart(2, '0');
      const mm = String(_fdiv(_fmod(rem, 3600000), 60000)).padStart(2, '0');
      const ss = String(_fdiv(_fmod(rem, 60000), 1000)).padStart(2, '0');
      return String(d.getUTCDate()).padStart(2, '0') +
             T_MONTHS[d.getUTCMonth()] + d.getUTCFullYear() +
             ` ${hh}:${mm}:${ss}`;
    }
    // %tC stays out: it is %tc PLUS the leap-second table, and without that
    // table a decode would be silently wrong by an integer number of seconds
    // rather than visibly unhandled. It keeps the fmtG fallback on purpose.
    default:  return null;
  }
}

// UX-052 named residual ①: the `c` suffix on a numeric format (`%12.0gc`,
// `%12.2fc`) is Stata's thousands-separator flag. Only the integer digits ahead
// of the decimal point are grouped, and only in plain notation — fmtG can
// return `1.234568e+12`, whose mantissa digits are not a magnitude and must
// never be chunked. Applied here in grid.js rather than inside fmtG because
// fmtG is the shared %9.0g formatter for every other panel (coeftables,
// summarize), none of which asked for commas.
function _groupThousands(s) {
  if (typeof s !== 'string' || s.includes('e')) return s;
  const m = /^([+-]?)(\d*)(.*)$/.exec(s);
  return m[1] + m[2].replace(/\B(?=(\d{3})+$)/g, ',') + m[3];
}

// FIX:GRID-TFMT-DETAIL — strftime-like token map for a `%td` detail string
// (e.g. `%tdNN/DD/CCYY`, `%tdMonth_dd,_CCYY`). Scope is `%td` ONLY: `%tc`/`%tC`
// stay out of fmtStataDate's family decode entirely (millisecond-scale / leap
// seconds, deliberately unhandled — see the non-regression suite), so a detail
// string on those families is not reached here either. Recognized tokens
// (longest-match-first so `Month` doesn't get eaten by `Mon`, and `CCYY`
// doesn't get eaten by its own trailing `YY`): `CCYY` 4-digit year · `Month`
// full name · `Mon` 3-letter abbrev (both capitalized, matching Stata) · `DD`
// zero-padded day · `dd` day with no leading zero · `NN` zero-padded month ·
// `YY` 2-digit year · `_` literal space (format strings can't hold a real
// space). Anything else (`/`, `-`, `,`, …) passes through unchanged. Returns
// null on an out-of-JS-Date-range index, same contract as fmtStataDate.
const TD_DETAIL_TOKENS = [
  ['CCYY',  (y, mo, d) => String(y).padStart(4, '0')],
  ['Month', (y, mo, d) => T_MONTHS_FULL[mo]],
  ['Mon',   (y, mo, d) => T_MONTHS_FULL[mo].slice(0, 3)],
  ['DD',    (y, mo, d) => String(d).padStart(2, '0')],
  ['dd',    (y, mo, d) => String(d)],
  ['NN',    (y, mo, d) => String(mo + 1).padStart(2, '0')],
  ['YY',    (y, mo, d) => String(_fmod(y, 100)).padStart(2, '0')],
  ['_',     () => ' '],
];

function fmtTdDetail(val, detail) {
  if (!Number.isFinite(val)) return null;
  const i = Math.floor(val);
  const date = new Date(TD_EPOCH_MS + i * MS_PER_DAY);
  if (Number.isNaN(date.getTime())) return null;   // beyond JS Date's range
  const y = date.getUTCFullYear();
  const mo = date.getUTCMonth();
  const d = date.getUTCDate();
  let out = '';
  let idx = 0;
  scan: while (idx < detail.length) {
    for (const [tok, render] of TD_DETAIL_TOKENS) {
      if (detail.startsWith(tok, idx)) { out += render(y, mo, d); idx += tok.length; continue scan; }
    }
    out += detail[idx];
    idx += 1;
  }
  return out;
}

/**
 * A15: render a numeric browse cell through the variable's Stata display
 * format instead of the raw JS double. Handles two cases precisely —
 * `%t*` date families (P1-A2, above; `%td` additionally honors a detail
 * string via fmtTdDetail, FIX:GRID-TFMT-DETAIL) and `%w.df` (fixed decimals)
 * — and falls back to fmtG's general %g-style rendering for everything else:
 * `%w.dg` (general), unrecognized formats, or no format at all. A trailing `c`
 * on the numeric regex is Stata's thousands-comma suffix (`%12.0gc`,
 * `%12.2fc`); P1-A2B honors it on BOTH branches via _groupThousands, closing
 * UX-052 named residual ①. Never throws, never emits a raw double.
 *
 * Detail strings are honored for `%td` only. A `%tc` carrying one
 * (`%tcDD_Mon_CCYY_HH:MM:SS`) still renders the family-DEFAULT clock layout —
 * the right instant in the wrong layout, the same residual class UX-052 ③
 * named for `%td` before FIX:GRID-TFMT-DETAIL closed it there.
 */
function fmtCellValue(val, fmt) {
  if (typeof fmt === 'string') {
    const t = /^%-?t([cCdwmqhy])(.*)$/.exec(fmt);
    if (t) {
      const s = t[1] === 'd' && t[2] ? fmtTdDetail(val, t[2]) : fmtStataDate(val, t[1]);
      if (s !== null) return s;
      // %tC, or a value JS Date cannot hold — fall through, never throw.
    }
    const m = /^%-?\d*\.(\d+)(f|g)(c?)$/.exec(fmt);
    if (m && m[2] === 'f') {
      const s = val.toFixed(parseInt(m[1], 10));
      return m[3] ? _groupThousands(s) : s;
    }
    if (m && m[3]) {
      // %w.dgc — the general formatter still decides the digits; the suffix
      // only adds separators to whatever magnitude it produced.
      const s = fmtG(val);
      if (s !== null) return _groupThousands(s);
    }
    // %w.dg (general) and anything else recognized-but-not-fixed falls
    // through to the general formatter below, same as unrecognized formats.
  }
  return fmtG(val) ?? String(val);
}

// ── Data Editor: a cell edit becomes `replace <var> = <literal> in <obs>` ────
// The command runs like a typed one, so the literal must be exactly one Stata
// value: anything that could end it early or expand into something else is
// refused here, before the engine sees it.
const NUM_LITERAL = /^[+-]?(\d+\.?\d*|\.\d+)(e[+-]?\d+)?$/i;
const MISSING_LITERAL = /^\.[a-z]?$/;
const VARNAME = /^[A-Za-z_][A-Za-z0-9_]*$/;

/** The code whose value label is exactly `text`, or null (none, or several). */
function _labelCode(column, text) {
  const labels = column.value_labels;
  if (!labels || typeof labels !== 'object') return null;
  const codes = Object.keys(labels).filter(code => labels[code] === text);
  return codes.length === 1 ? codes[0] : null;
}

function _stringLiteral(text) {
  if (/[\u0000-\u001f\u007f]/.test(text)) {
    return { error: 'Line breaks and control characters cannot be typed into a cell' };
  }
  // `\$` and `\`` are how a string keeps a literal $ or ` (no macro
  // expansion); a backslash already in front of one would change its meaning.
  if (/\\[`$]/.test(text)) return { error: 'A backslash before ` or $ cannot be typed into a cell' };
  const body = text.replace(/[`$]/g, '\\$&');
  if (!text.includes('"')) return { literal: `"${body}"` };
  // Compound quotes `"…"' hold a double quote, but "' would close them and `"
  // would open a nested pair (a trailing ` meets the closing quote).
  if (text.includes('"\'') || text.includes('`"') || text.endsWith('`')) {
    return { error: 'Text with "\' or `" cannot be typed into a cell' };
  }
  return { literal: '`"' + body + '"\'' };
}

/**
 * Pure: the Stata literal for `text` typed into `column`, as {literal} or
 * {error}. String columns quote it; numeric columns take a number, `.` or
 * `.a`–`.z` (empty means `.`), or the exact text of one of the column's value
 * labels, which becomes its code.
 */
export function cellEditLiteral(column, text) {
  if (column.dtype === 'factor') return _stringLiteral(text);
  const t = text.trim();
  if (t === '') return { literal: '.' };
  if (MISSING_LITERAL.test(t) || NUM_LITERAL.test(t)) return { literal: t };
  const code = _labelCode(column, t);
  if (code !== null) return { literal: code };
  return {
    error: column.value_labels
      ? `"${t}" is not a number or a value label — ${column.name} is numeric`
      : `"${t}" is not a number — ${column.name} is numeric`,
  };
}

/** Pure: {cmd} that writes `text` into observation `obs` of `column`, or {error}. */
export function cellEditCommand(column, obs, text) {
  if (!VARNAME.test(column.name ?? '') || !Number.isInteger(obs) || obs < 1) {
    return { error: 'This cell cannot be edited' };
  }
  const lit = cellEditLiteral(column, text);
  if (lit.error) return lit;
  return { cmd: `replace ${column.name} = ${lit.literal} in ${obs}`, literal: lit.literal };
}

function _sameLiteral(a, b) {
  if (NUM_LITERAL.test(a) && NUM_LITERAL.test(b)) return Number(a) === Number(b);
  return a === b;
}

export class VirtualizedGrid {
  /**
   * @param {HTMLElement} container  — the scrollable div (full overlay)
   * @param {Function} fetchPage     — async (offset, limit, vars?) → BrowseResult
   * @param {Function} [commitCell]  — async (cmd) → {ok, message?, refused?}: runs one
   *                                   `replace … in N` command; edit mode only
   *                                   (refused: nothing ran, the app was busy)
   */
  constructor(container, fetchPage, commitCell) {
    this._container = container;
    this._fetchPage = fetchPage;
    this._commitCell = commitCell || null;

    this._nRows    = 0;
    this._columns  = [];
    this._cache    = new Map();   // windowStart → { columns, rows }
    this._pending  = new Set();   // in-flight window starts

    this._editable = false;       // toggled by setEditable(); `edit` vs `browse`
    this._editingCell = null;     // {row, col} currently open in an input, or null
    this._editInput = null;       // that cell's <input>, kept alive across re-renders
    this._pendingOpen = null;     // {row, col} to open once its page arrives (Enter/Tab)
    this._windowed = false;       // `browse … in f/l` or `… if` → window fully seeded, never fetch
    this._rowOffset = 0;          // observation number of a contiguous selection's first row, less one
    this._obs = null;             // observation number of each row of an `if` selection
    this._noObsReason = '';       // set when a selection does not say which observation a row is

    this._headerEl = null;
    this._bodyEl   = null;
    this._spacerT  = null;
    this._spacerB  = null;
    this._rowEls   = [];          // pool of reused row <div>s, position-indexed
                                   // (index k in the pool = absolute row topRow+k)
    this._rowElsCols = -1;        // column count the pool was built for; the
                                   // pool is torn down and rebuilt if this changes
    this._rowH     = ROW_H_FALLBACK; // measured from a real .browser-cell in _build()
    this._titleEl  = null;        // "Data Browser" / "Data Editor"
    this._modeEl   = null;        // BROWSE / EDIT toggle button in the bar
    this._noteEl   = null;        // "showing the first N of M" when a selection is cut short
    this._undoEl   = null;        // Undo button in the bar
    this._gotoEl   = null;        // "Go to obs" field in the bar
    this._sortMenuEl = null;      // the header's Sort ascending / descending menu

    // Undo: one entry per edit this grid issued, newest last —
    // {name, obs, oldLiteral (null when it cannot be known), oldText, why, newLiteral}.
    // Any other change to the data clears it (observation numbers may have
    // moved, the variable may be gone): see _onDataChanged().
    this._undo = [];
    this._ownCmd = null;          // 'edit' or 'sort' while this grid's own command runs
    this._sel = null;             // {r0, c0, r1, c1}: anchor cell and active cell
    this._sortShown = null;       // {name, desc}: the sort last run from a header
    this._sortedBy = [];          // the sort keys the session reports
    this._charW = 0;              // measured monospace character width

    this._scrollRaf = null;
    this._lastScrollTop = 0;

    this._build();
    document.addEventListener('piet:vars-updated', () => this._onDataChanged());
    // Any command this grid did not issue (typed, a do-file, a menu, a paste)
    // may have reordered the data without saying so.
    document.addEventListener('piet:command-start', () => this._onDataChanged());
    document.addEventListener('piet:session-state', e => {
      this._sortedBy = e.detail?.sortedby ?? [];
      this._renderSortMarks();
    });
  }

  /** Enable/disable cell editing (`edit` opens with true, `browse` with false;
   *  the BROWSE/EDIT button in the bar flips it). */
  setEditable(on) {
    const reason = !this._commitCell ? 'Editing is not available here' : this._noObsReason;
    this._editable = !!on && !reason;
    this._container.classList.toggle('grid-editable', this._editable);
    this._titleEl.textContent = this._editable ? 'Data Editor' : 'Data Browser';
    this._modeEl.textContent = this._editable ? 'EDIT' : 'BROWSE';
    this._modeEl.classList.toggle('mode-edit', this._editable);
    this._modeEl.setAttribute('aria-pressed', String(this._editable));
    this._modeEl.disabled = !!reason;
    this._modeEl.title = reason ||
      (this._editable ? 'Editing on — click to browse without editing' : 'Click to edit cells');
  }

  /** Observation number (1-based) of grid row `row`. */
  _obsNumber(row) {
    return this._obs ? this._obs[row] : this._rowOffset + row + 1;
  }

  // ── Public ─────────────────────────────────────────────────────────────────

  /** Load initial metadata and render the first window. */
  async load(browseResult) {
    this._nRows   = browseResult.n_rows_total;
    this._columns = browseResult.columns;
    // A row-windowed result (`browse … in f/l` or `… if`) carries the ENTIRE
    // window in this block and n_rows_total is the exact window size. GET
    // /api/browse has no in/if support, so a re-fetch would return the wrong
    // rows from the full dataset — set on every load() so a later plain browse
    // clears it and resumes normal lazy paging.
    this._windowed = !!browseResult.windowed;
    this._rowOffset = this._windowed ? browseResult.offset ?? 0 : 0;
    // The rows of an `if` selection are not contiguous: the block names each one.
    this._obs = this._windowed && Array.isArray(browseResult.obs) ? browseResult.obs : null;
    // An edit is written to an observation number, so a selection must say
    // which observation each row is: `obs` for `if`, `offset` for `in`.
    const mapped = !this._windowed ||
      (this._obs ? this._obs.length >= this._nRows && this._obs.every(Number.isInteger)
                 : Number.isInteger(browseResult.offset));
    this._noObsReason = mapped ? '' :
      'Read-only: this selection does not say which observation each row is';
    // A selection too large for one block arrives cut short, with its full size.
    const matched = this._windowed ? browseResult.n_rows_matched ?? this._nRows : this._nRows;
    const notes = [];
    if (matched > this._nRows) {
      notes.push(`Showing the first ${this._nRows.toLocaleString('en-US')} of ` +
                 `${matched.toLocaleString('en-US')} selected observations`);
    }
    if (this._noObsReason && this._commitCell) notes.push(this._noObsReason);
    this._noteEl.textContent = notes.join(' · ');
    this._noteEl.hidden = notes.length === 0;
    this.setEditable(browseResult.editable);
    this._cache.clear();
    // A previous browse can still be waiting on the same offset. Its callbacks
    // belong to its own request set and must not populate this result's cache.
    this._pending = new Set();
    this._editingCell = null;
    this._editInput = null;
    this._pendingOpen = null;
    delete this._bodyEl.dataset.cellEditing;
    this._sel = null;
    this._closeSortMenu();
    this._syncUndoButton();
    this._bodyEl.scrollTop = 0;
    this._emptyEl.hidden = this._nRows !== 0;
    // The `browse`/`edit` command embeds only a preview (the first 50 rows) in
    // this block, whereas window 0 spans up to PAGE_SIZE rows. Seeding the cache
    // with a partial preview would make _ensureWindow(0) treat window 0 as fully
    // cached and never fetch the rest — so rows past the preview render as
    // missing "." forever. Only seed the cache when the preview actually fills
    // the first window; otherwise let _syncScroll → _ensureWindow(0) fetch the
    // full window from GET /api/browse.
    const firstWindowRows = Math.min(PAGE_SIZE, this._nRows);
    if ((browseResult.rows?.length ?? 0) >= firstWindowRows) {
      this._cacheWindow(0, browseResult);
    }
    this._renderHeader();
    this._syncScroll();
  }

  /** Show the overlay (make container visible). */
  show() {
    this._container.hidden = false;
    this._bodyEl.scrollTop = 0;
    this._syncScroll();
  }

  /** Hide the overlay. */
  hide() {
    this._container.hidden = true;
  }

  // ── DOM setup ──────────────────────────────────────────────────────────────

  _build() {
    this._container.innerHTML = '';
    this._container.className = 'browser-overlay';

    // Close button
    const closeBar = document.createElement('div');
    closeBar.className = 'browser-bar';

    const backBtn = document.createElement('button');
    backBtn.className = 'browser-back';
    backBtn.textContent = '← Back to Results';
    backBtn.addEventListener('click', () => this.hide());
    closeBar.appendChild(backBtn);

    // A2-06: title span, matching the doedit/graphics/about overlay bar layout
    // (reuses .doedit-title — a generic class, not doedit-scoped — so no CSS change needed).
    this._titleEl = document.createElement('span');
    this._titleEl.className = 'doedit-title';
    this._titleEl.textContent = 'Data Browser';
    closeBar.appendChild(this._titleEl);

    // Mode switch: BROWSE (pressed = false) / EDIT (pressed = true).
    this._modeEl = document.createElement('button');
    this._modeEl.type = 'button';
    this._modeEl.className = 'browser-mode';
    this._modeEl.setAttribute('aria-label', 'Edit cells');
    this._modeEl.setAttribute('aria-pressed', 'false');
    this._modeEl.textContent = 'BROWSE';
    this._modeEl.addEventListener('click', () => this.setEditable(!this._editable));
    closeBar.appendChild(this._modeEl);

    this._undoEl = document.createElement('button');
    this._undoEl.type = 'button';
    this._undoEl.className = 'browser-undo';
    this._undoEl.textContent = 'Undo';
    this._undoEl.addEventListener('click', () => this.undoLastEdit());
    closeBar.appendChild(this._undoEl);

    const gotoWrap = document.createElement('label');
    gotoWrap.className = 'browser-goto';
    gotoWrap.append('Go to obs ');
    this._gotoEl = document.createElement('input');
    this._gotoEl.type = 'text';
    this._gotoEl.inputMode = 'numeric';
    this._gotoEl.size = 7;
    this._gotoEl.setAttribute('aria-label', 'Go to observation');
    this._gotoEl.title = `Type an observation number and press Enter (${formatKeys('Mod+G')})`;
    this._gotoEl.addEventListener('keydown', e => {
      if (e.key === 'Enter') {
        e.preventDefault();
        if (this.gotoObservation(Number(this._gotoEl.value.trim()))) this._gotoEl.value = '';
      } else if (e.key === 'Escape') {
        e.preventDefault();
        e.stopPropagation();   // clears the field; the grid stays open
        this._gotoEl.value = '';
        this._focusBody();
      }
    });
    gotoWrap.appendChild(this._gotoEl);
    closeBar.appendChild(gotoWrap);

    this._noteEl = document.createElement('span');
    this._noteEl.className = 'browser-note';
    this._noteEl.hidden = true;
    closeBar.appendChild(this._noteEl);

    // Header
    this._headerEl = document.createElement('div');
    this._headerEl.className = 'browser-header';

    this._sortMenuEl = document.createElement('div');
    this._sortMenuEl.className = 'browser-sort-menu';
    this._sortMenuEl.setAttribute('role', 'menu');
    this._sortMenuEl.hidden = true;

    // Body (scrollable)
    this._bodyEl = document.createElement('div');
    this._bodyEl.className = 'browser-body';
    this._bodyEl.setAttribute('role', 'grid');
    this._bodyEl.setAttribute('aria-label', 'Observations');
    this._bodyEl.tabIndex = 0;
    // Grid-scoped shortcuts (⌘Z undo, ⌘C copy, ⌘G go to) apply while this has
    // focus; _beginEdit marks it while a cell editor is open (actions.js).
    this._bodyEl.dataset.shortcutScope = 'grid';

    this._spacerT = document.createElement('div');
    this._spacerT.className = 'browser-spacer';

    this._spacerB = document.createElement('div');
    this._spacerB.className = 'browser-spacer';

    this._emptyEl = document.createElement('p');
    this._emptyEl.className = 'browser-empty';
    this._emptyEl.textContent = 'No observations';
    this._emptyEl.hidden = true;
    this._bodyEl.appendChild(this._emptyEl);
    this._bodyEl.appendChild(this._spacerT);
    this._bodyEl.appendChild(this._spacerB);

    this._container.appendChild(closeBar);
    this._container.appendChild(this._headerEl);
    this._container.appendChild(this._bodyEl);
    this._container.appendChild(this._sortMenuEl);

    // A3-07: measure the real row height from a live `.browser-cell` instead of
    // trusting the hardcoded ROW_H_FALLBACK to stay in sync with piet.css. An
    // explicit px `height` resolves via getComputedStyle without needing layout,
    // so this works whether or not the probe is actually laid out/visible; it
    // only falls back to ROW_H_FALLBACK when no matching stylesheet rule is
    // loaded at all (e.g. headless tests that don't link piet.css).
    const probe = document.createElement('div');
    probe.className = 'browser-cell';
    this._bodyEl.appendChild(probe);
    const measured = parseFloat(getComputedStyle(probe).height);
    this._bodyEl.removeChild(probe);
    this._rowH = Number.isFinite(measured) && measured > 0 ? measured : ROW_H_FALLBACK;

    // Throttled scroll listener: sync vertical virtualization AND horizontal header.
    this._bodyEl.addEventListener('scroll', () => {
      // Mirror horizontal scroll to the header immediately (no RAF needed — it's
      // a simple property set; deferring it causes a visible 1-frame desync).
      this._headerEl.scrollLeft = this._bodyEl.scrollLeft;

      if (this._bodyEl.scrollTop === this._lastScrollTop || this._scrollRaf !== null) return;
      this._scrollRaf = requestAnimationFrame(() => {
        this._scrollRaf = null;
        this._syncScroll();
      });
    });

    // Delegated cell click → select the cell (⇧-click extends the selection);
    // in edit mode a plain click also begins editing it.
    this._bodyEl.addEventListener('click', e => {
      const cell = e.target.closest('.browser-cell');
      if (!cell || cell.classList.contains('browser-gutter')) return;
      if (cell.querySelector('input')) return;  // already editing
      const row = Number(cell.dataset.row);
      const col = Number(cell.dataset.col);
      if (Number.isNaN(row) || Number.isNaN(col)) return;
      this._select(row, col, e.shiftKey);
      if (this._editable && !e.shiftKey) this._beginEdit(cell, row, col);
    });

    // Arrows move the active cell; ⇧+arrows extend the selection. A cell
    // editor's own keys never reach here (its input stops them).
    this._bodyEl.addEventListener('keydown', e => {
      const step = { ArrowUp: [-1, 0], ArrowDown: [1, 0], ArrowLeft: [0, -1], ArrowRight: [0, 1] }[e.key];
      if (!step || !this._sel || e.metaKey || e.ctrlKey || e.altKey) return;
      e.preventDefault();
      const r = Math.max(0, Math.min(this._nRows - 1, this._sel.r1 + step[0]));
      const c = Math.max(0, Math.min(this._columns.length - 1, this._sel.c1 + step[1]));
      this._scrollRowIntoView(r);
      this._select(r, c, e.shiftKey);
    });

    // Keyboard: Escape closes the sort menu, else the grid (when not editing a cell)
    this._container.addEventListener('keydown', e => {
      if (e.key !== 'Escape' || this._editingCell) return;
      e.stopPropagation();
      if (!this._sortMenuEl.hidden) this._closeSortMenu();
      else this.hide();
    });
    // A click anywhere outside the header and its menu closes the menu.
    document.addEventListener('click', e => {
      if (this._sortMenuEl.hidden || this._sortMenuEl.contains(e.target) || this._headerEl.contains(e.target)) return;
      this._closeSortMenu();
    });
  }

  // ── Selection, copy, go to ───────────────────────────────────────────────────

  /** Make (row, col) the active cell; `extend` keeps the anchor (⇧). */
  _select(row, col, extend) {
    this._sel = extend && this._sel
      ? { ...this._sel, r1: row, c1: col }
      : { r0: row, c0: col, r1: row, c1: col };
    this._paintSelection();
  }

  _selBounds() {
    const s = this._sel;
    return s && {
      top: Math.min(s.r0, s.r1), bottom: Math.max(s.r0, s.r1),
      left: Math.min(s.c0, s.c1), right: Math.max(s.c0, s.c1),
    };
  }

  /** Mark the selected and active cells among the rows on screen. */
  _paintSelection() {
    const b = this._selBounds();
    for (const rowEl of this._rowEls) {
      const r = rowEl._row;
      rowEl._cellEls.forEach((cell, c) => {
        const inside = !!b && r >= b.top && r <= b.bottom && c >= b.left && c <= b.right;
        cell.classList.toggle('cell-selected', inside);
        cell.classList.toggle('cell-active', inside && r === this._sel.r1 && c === this._sel.c1);
      });
    }
  }

  /**
   * Copy the selected cells as tab-separated text, as they are shown. Only
   * rows already loaded can be copied (a page is read when it scrolls into
   * view). Returns the text, or null when nothing was copied.
   */
  copySelection() {
    const b = this._selBounds();
    if (!b) { flashStatus('Click a cell to select it first', 3000); return null; }
    const lines = [];
    for (let r = b.top; r <= b.bottom; r++) {
      const winStart = this._windowStart(r);
      const win = this._cache.get(winStart);
      if (!win) {
        flashStatus('Not copied — part of the selection has not been loaded; select fewer rows', 5000);
        return null;
      }
      const cells = [];
      for (let c = b.left; c <= b.right; c++) cells.push(this._cellText(win, win.rows[r - winStart], c).text);
      lines.push(cells.join('\t'));
    }
    const text = lines.join('\n');
    const nRows = b.bottom - b.top + 1, nCols = b.right - b.left + 1;
    copyText(text).then(ok => flashStatus(!ok ? 'Could not copy to the clipboard'
      : nRows * nCols === 1 ? 'Copied 1 cell' : `Copied ${nRows} × ${nCols} cells`, 2500));
    return text;
  }

  /** Scroll to observation `obs` and select it. False (with a message) when
   *  it is not a shown observation. */
  gotoObservation(obs) {
    const row = !Number.isInteger(obs) ? -1 : this._obs ? this._obs.indexOf(obs) : obs - this._rowOffset - 1;
    if (row < 0 || row >= this._nRows) {
      flashStatus(!this._nRows ? 'No observations to go to'
        : this._obs ? `Observation ${obs} is not in this selection`
        : `There is no observation ${obs} here — try ${this._obsNumber(0)} to ${this._obsNumber(this._nRows - 1)}`, 5000);
      return false;
    }
    this._scrollRowIntoView(row);
    this._select(row, this._sel ? this._sel.c1 : 0, false);
    this._focusBody();
    return true;
  }

  /** Put the cursor in the bar's "Go to obs" field. */
  focusGoto() {
    if (this._container.hidden) return;
    this._gotoEl.focus();
    this._gotoEl.select();
  }

  // ── Undo ─────────────────────────────────────────────────────────────────────

  /** Data changed (the Variables pane was refreshed), or another command
   *  started. Anything but this grid's own edit may have moved observations
   *  or dropped the variable, so the undo list is cleared; anything but its
   *  own sort may have unsorted it. */
  _onDataChanged() {
    if (this._ownCmd !== 'edit') this._undo = [];
    if (this._ownCmd !== 'sort') this._sortShown = null;
    this._syncUndoButton();
    this._renderSortMarks();
  }

  _syncUndoButton() {
    const top = this._undo.at(-1);
    this._undoEl.disabled = !top;
    this._undoEl.title = top
      ? `Undo the edit of ${top.name} in observation ${top.obs} (${formatKeys('Mod+Z')})`
      : 'No cell edit to undo';
  }

  /**
   * The literal that writes back what a cell holds now, as {literal} or
   * {why} when it cannot be known exactly. A cell this grid wrote is known
   * from its own record. Otherwise the page is the only source, and it sends
   * every numeric missing value as null, so `.` and `.a`–`.z` look alike.
   */
  _undoLiteral(column, raw, obs) {
    const own = this._undo.findLast(e => e.name === column.name && e.obs === obs);
    if (own) return { literal: own.newLiteral };
    const missing = raw === null || raw === undefined || (typeof raw === 'number' && Number.isNaN(raw));
    if (missing && column.dtype !== 'factor') {
      return { why: 'it was missing, and the grid cannot tell . from .a–.z' };
    }
    // A numeric cell sent as text is its value label: only the one code that
    // carries it is written back, never the text read as a number (label "5").
    if (typeof raw === 'string' && column.dtype !== 'factor') {
      const code = _labelCode(column, raw);
      return code !== null ? { literal: code } : { why: 'its value label does not name exactly one code' };
    }
    const lit = cellEditLiteral(column, this._editText(column, raw));
    return lit.error ? { why: 'its old value cannot be written as one value' } : { literal: lit.literal };
  }

  /** Undo the newest edit this grid issued: `replace <var> = <old> in <obs>`,
   *  run like the edit was (Results and History). */
  async undoLastEdit() {
    const e = this._undo.pop();
    this._syncUndoButton();
    if (!e) { flashStatus('No cell edit to undo', 3000); return; }
    if (e.oldLiteral === null) {
      flashStatus(`Cannot undo exactly — ${e.name} in observation ${e.obs}: ${e.why}`, 7000);
      return;
    }
    const pending = this._pending;
    const res = await this._runCommand('edit', `replace ${e.name} = ${e.oldLiteral} in ${e.obs}`);
    if (!res?.ok) {
      this._undo.push(e);
      this._syncUndoButton();
      flashStatus(`Not undone — ${res?.message || 'the command was refused'}`, 6000);
      return;
    }
    if (pending !== this._pending) return;   // a new browse/edit replaced this result
    this._showWritten(e.name, e.obs, e.oldLiteral, e.oldText);
  }

  /** Show a value just written to (name, obs), if that cell is in this result. */
  _showWritten(name, obs, literal, text) {
    const col = this._columns.findIndex(c => c.name === name);
    const row = this._obs ? this._obs.indexOf(obs) : obs - this._rowOffset - 1;
    if (col < 0 || row < 0 || row >= this._nRows) return;
    const winStart = this._windowStart(row);
    const win = this._cache.get(winStart);
    if (win?.rows?.[row - winStart]) {
      const meta = { ...this._columns[col], value_labels: win.columns?.[col]?.value_labels ?? this._columns[col].value_labels };
      win.rows[row - winStart][col] = this._shownValue(meta, literal, text);
    }
    if (!this._windowed) this._refetchWindow(winStart);
    this._syncScroll();
  }

  /** Run one of this grid's own commands through the app (`kind` tells
   *  _onDataChanged() which change to expect). Refused, like the app's own
   *  busy state, while one is still running. */
  async _runCommand(kind, cmd) {
    if (this._ownCmd) return { ok: false, refused: true, message: 'another command is still running' };
    this._ownCmd = kind;
    try {
      return await this._commitCell(cmd);
    } catch (err) {
      return { ok: false, message: String(err?.message ?? err) };
    } finally {
      this._ownCmd = null;
    }
  }

  // ── Sort (header menu) ───────────────────────────────────────────────────────

  _openSortMenu(col, headerCell) {
    const menu = this._sortMenuEl;
    const name = this._columns[col]?.name;
    if (!name) return;
    menu.replaceChildren();
    for (const [desc, label, cmd] of [[false, 'Sort ascending', `sort ${name}`], [true, 'Sort descending', `gsort -${name}`]]) {
      const item = document.createElement('button');
      item.type = 'button';
      item.setAttribute('role', 'menuitem');
      item.textContent = label;
      item.disabled = this._windowed || !this._commitCell;
      item.title = this._windowed ? 'Sort the whole dataset: browse without if or in first'
        : !this._commitCell ? 'Sorting is not available here' : `Runs ${cmd}`;
      item.addEventListener('click', () => this.sortBy(col, desc));
      menu.appendChild(item);
    }
    menu.style.left = `${headerCell.offsetLeft - this._headerEl.scrollLeft}px`;
    menu.style.top = `${this._headerEl.offsetTop + this._headerEl.offsetHeight}px`;
    menu.hidden = false;
    menu.querySelector('button:not(:disabled)')?.focus();
  }

  _closeSortMenu() {
    if (this._sortMenuEl) this._sortMenuEl.hidden = true;
  }

  /** Sort the data by column `col`: `sort var` or `gsort -var`. Like Stata's
   *  own, this reorders the dataset (it shows in Results and History). */
  async sortBy(col, desc) {
    this._closeSortMenu();
    const name = this._columns[col]?.name;
    if (!VARNAME.test(name ?? '') || this._windowed || !this._commitCell) return;
    const pending = this._pending;
    const res = await this._runCommand('sort', desc ? `gsort -${name}` : `sort ${name}`);
    // Observations moved, so the edits recorded for undo point at other rows
    // (unless nothing ran: another command was still running).
    if (!res?.refused) {
      this._undo = [];
      this._syncUndoButton();
    }
    if (!res?.ok) {
      flashStatus(`Not sorted — ${res?.message || 'the command was refused'}`, 6000);
      return;
    }
    if (pending !== this._pending) return;   // a new browse/edit replaced this result
    this._sortShown = { name, desc };
    this._renderSortMarks();
    // Every page is stale: read them again.
    this._cache.clear();
    this._pending = new Set();
    this._syncScroll();
  }

  /** ▲/▼ on the sorted columns' heads: the sort just run from a header, else
   *  the session's sort keys. */
  _renderSortMarks() {
    if (!this._headerEl) return;
    const keys = this._sortShown ? [this._sortShown.name] : this._sortedBy;
    for (const cell of this._headerEl.querySelectorAll('.browser-header-cell[data-col]')) {
      const name = this._columns[Number(cell.dataset.col)]?.name;
      const k = keys.indexOf(name);
      const mark = k < 0 ? '' : (this._sortShown?.desc ? '▼' : '▲') + (keys.length > 1 ? String(k + 1) : '');
      cell.querySelector('.browser-sort-mark').textContent = mark;
      cell.classList.toggle('col-sorted', k >= 0);
    }
  }

  // ── Column widths ────────────────────────────────────────────────────────────

  _colStyle(el, c) {
    const w = COL_WIDTHS.get(this._columns[c]?.name);
    el.style.flex = w ? `0 0 ${w}px` : '';
    el.style.minWidth = w ? `${w}px` : '';
    el.style.maxWidth = w ? `${w}px` : '';
  }

  _applyColWidths() {
    this._headerEl.querySelectorAll('.browser-header-cell[data-col]')
      .forEach(cell => this._colStyle(cell, Number(cell.dataset.col)));
    for (const rowEl of this._rowEls) rowEl._cellEls.forEach((cell, c) => this._colStyle(cell, c));
  }

  _setColWidth(col, px) {
    const name = this._columns[col]?.name;
    if (!name) return;
    COL_WIDTHS.set(name, Math.round(Math.max(COL_W_MIN, Math.min(COL_W_MAX, px))));
    this._applyColWidths();
  }

  /** Drag the head's right edge to resize the column. */
  _startResize(e, col, headerCell) {
    e.preventDefault();
    e.stopPropagation();
    const handle = e.currentTarget;
    handle.setPointerCapture?.(e.pointerId);
    const startX = e.clientX;
    const startW = COL_WIDTHS.get(this._columns[col]?.name) ?? (headerCell.getBoundingClientRect().width || 100);
    const onMove = ev => this._setColWidth(col, startW + ev.clientX - startX);
    const onUp = () => {
      handle.removeEventListener('pointermove', onMove);
      handle.removeEventListener('pointerup', onUp);
    };
    handle.addEventListener('pointermove', onMove);
    handle.addEventListener('pointerup', onUp);
  }

  /** Double-click the head's edge: fit the column to its widest text on screen. */
  _fitColumn(col) {
    let chars = (this._columns[col]?.name.length ?? 0) + 2;   // room for a sort mark
    for (const rowEl of this._rowEls) chars = Math.max(chars, rowEl._cellEls[col]?.textContent.length ?? 0);
    const host = this._rowEls[0]?._cellEls[col];
    if (!this._charW && host) {
      // Measured inside a data cell, so it has the grid's own font.
      const probe = document.createElement('span');
      probe.style.cssText = 'position:absolute;visibility:hidden;white-space:pre';
      probe.textContent = '0'.repeat(20);
      host.appendChild(probe);
      this._charW = probe.getBoundingClientRect().width / 20;
      probe.remove();
    }
    this._setColWidth(col, chars * (this._charW || CHAR_W_FALLBACK) + 16);
  }

  // ── Cell editing (edit mode) ─────────────────────────────────────────────────

  _beginEdit(cell, row, col) {
    const column = this._columns[col];
    if (!column) return;
    this._editingCell = { row, col };
    this._bodyEl.dataset.cellEditing = '1';

    const winStart = this._windowStart(row);
    const win = this._cache.get(winStart);
    const raw = win?.rows?.[row - winStart]?.[col];
    // The page's own column metadata is the freshest copy of the value labels.
    const meta = { ...column, value_labels: win?.columns?.[col]?.value_labels ?? column.value_labels };
    const old = this._undoLiteral(meta, raw, this._obsNumber(row));

    const input = document.createElement('input');
    input.type = 'text';
    input.className = 'cell-input';
    input.setAttribute('aria-label', `${column.name}, observation ${this._obsNumber(row)}`);
    input.value = this._editText(meta, raw);
    const initial = input.value;
    this._editInput = input;

    cell.textContent = '';
    cell.appendChild(input);
    input.focus();
    input.select();

    let done = false;
    const pending = this._pending;
    // move: null (stay), 'down', 'right' or 'left'; commit false = cancel.
    const finish = (commit, move = null) => {
      if (done || pending !== this._pending) return;
      done = true;
      this._editingCell = null;
      this._editInput = null;
      delete this._bodyEl.dataset.cellEditing;
      if (commit) {
        this._commit(row, col, meta, initial, input.value, move, old);
      } else {
        // revert: re-render the row region to restore the original cell
        this._syncScroll();
        this._focusBody();
      }
    };

    input.addEventListener('keydown', ev => {
      ev.stopPropagation();
      // ⌘Z before anything is typed undoes the last committed edit (Enter
      // opened this editor right after it); once typed, it is the field's own.
      if (input.value === initial && matchesKeys(ev, 'Mod+Z')) {
        ev.preventDefault();
        finish(false);
        this.undoLastEdit();
        return;
      }
      if (ev.key === 'Enter')  { ev.preventDefault(); finish(true, 'down'); }
      if (ev.key === 'Tab')    { ev.preventDefault(); finish(true, ev.shiftKey ? 'left' : 'right'); }
      if (ev.key === 'Escape') { ev.preventDefault(); finish(false); }
    });
    input.addEventListener('blur', () => finish(true));
  }

  /** The text an edit starts from: the number itself (a value-labelled cell
   *  arrives as its label, so it is turned back into its code when exactly one
   *  code carries that label), the string, or empty for missing. */
  _editText(column, raw) {
    if (raw === null || raw === undefined || (typeof raw === 'number' && Number.isNaN(raw))) return '';
    if (column.dtype === 'factor') {
      return typeof raw === 'number' ? String(column.levels?.[raw] ?? raw) : String(raw);
    }
    if (typeof raw === 'string') return _labelCode(column, raw) ?? raw;
    return String(raw);
  }

  /** What the cell shows after `literal` was stored, until the page is re-read. */
  _shownValue(column, literal, text) {
    if (column.dtype === 'factor') return text === '' ? null : text;
    if (MISSING_LITERAL.test(literal)) return null;
    return column.value_labels?.[String(Number(literal))] ?? Number(literal);
  }

  // `move` is set only for a keyboard commit (Enter/Tab); a commit by blur
  // leaves focus wherever the user clicked. `old` is _undoLiteral()'s answer
  // for the cell as it was when the editor opened.
  async _commit(row, col, column, initial, text, move, old) {
    // An unchanged value issues no command.
    const before = cellEditLiteral(column, initial);
    const after = cellEditLiteral(column, text);
    if (text === initial || (!before.error && !after.error && _sameLiteral(before.literal, after.literal))) {
      this._syncScroll();
      this._moveEdit(row, col, move);
      return;
    }
    const built = cellEditCommand(column, this._obsNumber(row), text);
    if (built.error) {
      // Refused here: nothing reaches the engine. The cell reverts and a
      // failed commit does not move.
      flashStatus(built.error, 5000);
      this._syncScroll();
      if (move) this._focusBody();
      return;
    }

    const pending = this._pending;
    const obs = this._obsNumber(row);
    const res = await this._runCommand('edit', built.cmd);
    if (res?.ok) {
      this._undo.push({ name: column.name, obs, oldLiteral: old.literal ?? null, oldText: initial,
                        why: old.why, newLiteral: built.literal });
      this._syncUndoButton();
    }
    if (pending !== this._pending) return;   // a new browse/edit replaced this result
    if (!res?.ok) {
      flashStatus(`Not changed — ${res?.message || 'the edit was refused'}`, 6000);
      this._syncScroll();
      if (move) this._focusBody();
      return;
    }
    // Show the new value at once; an unfiltered result then re-reads its page so
    // the cell shows what the engine stored (rounded, widened, labelled).
    const winStart = this._windowStart(row);
    const win = this._cache.get(winStart);
    if (win?.rows?.[row - winStart]) {
      win.rows[row - winStart][col] = this._shownValue(column, built.literal, text);
    }
    if (!this._windowed) this._refetchWindow(winStart);
    this._syncScroll();
    this._moveEdit(row, col, move);
  }

  _focusBody() {
    if (!this._container.hidden) this._bodyEl.focus({ preventScroll: true });
  }

  /** After a commit, open the next cell (spreadsheet-style), clamped at the edges. */
  _moveEdit(row, col, move) {
    if (!move) return;
    if (!this._editable || this._editingCell || this._container.hidden) {
      if (!this._editingCell) this._focusBody();
      return;
    }
    const r = move === 'down' ? Math.min(row + 1, this._nRows - 1) : row;
    const c = move === 'right' ? Math.min(col + 1, this._columns.length - 1)
            : move === 'left' ? Math.max(col - 1, 0) : col;
    this._openCell(r, c);
  }

  /** Scroll row `row` into view and open cell (row, col) for editing — or, if its
   *  page is still loading, remember it and open it when the page arrives. */
  _openCell(row, col) {
    this._scrollRowIntoView(row);
    const cell = this._bodyEl.querySelector(`.browser-cell[data-row="${row}"][data-col="${col}"]`);
    if (!cell) { this._pendingOpen = { row, col }; return; }
    this._pendingOpen = null;
    cell.scrollIntoView?.({ block: 'nearest', inline: 'nearest' });
    this._select(row, col, false);
    this._beginEdit(cell, row, col);
  }

  /** Scroll the body just enough to show row `row`, and render. */
  _scrollRowIntoView(row) {
    const body = this._bodyEl;
    const top = row * this._rowH;
    if (top < body.scrollTop) body.scrollTop = top;
    else if (top + this._rowH > body.scrollTop + body.clientHeight) {
      body.scrollTop = Math.max(0, top + this._rowH - body.clientHeight);
    }
    this._syncScroll();
  }

  /** Re-read one page in place (the old rows stay on screen until it arrives). */
  _refetchWindow(winStart) {
    const pending = this._pending;
    const vars = this._columns.map(c => c.name);
    this._fetchPage(winStart, PAGE_SIZE, vars).then(result => {
      if (pending !== this._pending) return;
      this._cacheWindow(winStart, result);
      this._syncScroll();
    }).catch(() => { /* keep the optimistic value */ });
  }

  // ── Header rendering ───────────────────────────────────────────────────────

  _renderHeader() {
    this._headerEl.innerHTML = '';
    const row = document.createElement('div');
    row.className = 'browser-header-row';

    // Row number gutter cell
    const gutter = document.createElement('div');
    gutter.className = 'browser-cell browser-gutter browser-header-cell';
    gutter.textContent = '#';
    gutter.title = 'Observation number';
    row.appendChild(gutter);

    this._columns.forEach((col, c) => {
      const cell = document.createElement('div');
      cell.className = 'browser-cell browser-header-cell';
      cell.dataset.col = String(c);
      cell.title = `${col.name} — click to sort`;
      const name = document.createElement('span');
      name.className = 'browser-col-name';
      name.textContent = col.name;
      const mark = document.createElement('span');
      mark.className = 'browser-sort-mark';
      mark.setAttribute('aria-hidden', 'true');
      const handle = document.createElement('span');
      handle.className = 'browser-col-resize';
      handle.title = 'Drag to resize; double-click to fit';
      handle.addEventListener('pointerdown', e => this._startResize(e, c, cell));
      handle.addEventListener('click', e => e.stopPropagation());
      handle.addEventListener('dblclick', e => { e.stopPropagation(); this._fitColumn(c); });
      cell.append(name, mark, handle);
      if (col.dtype === 'factor') cell.classList.add('col-factor');
      cell.addEventListener('click', () => this._openSortMenu(c, cell));
      row.appendChild(cell);
    });

    this._headerEl.appendChild(row);
    this._applyColWidths();
    this._renderSortMarks();
  }

  // ── Scroll sync ────────────────────────────────────────────────────────────

  _windowStart(row) {
    // A qualified browse supplies all selected rows as one block, regardless
    // of size. Only an unqualified browse uses pages from /api/browse.
    return this._windowed ? 0 : Math.floor(row / PAGE_SIZE) * PAGE_SIZE;
  }

  _syncScroll() {
    const scrollTop = this._bodyEl.scrollTop;
    this._lastScrollTop = scrollTop;
    if (!this._nRows || !this._columns.length) {
      this._spacerT.style.height = '0px';
      this._spacerB.style.height = '0px';
      this._renderRows(0, -1);
      return;
    }

    const clientH   = this._bodyEl.clientHeight;
    const visibleRows = Math.ceil(clientH / this._rowH);

    // WebKit's elastic scrolling can report offsets outside the data extent.
    const topRow    = Math.max(0, Math.min(this._nRows - 1, Math.floor(scrollTop / this._rowH)));
    const renderTop = Math.max(0, topRow - VISIBLE_BUFFER);
    const renderBot = Math.min(this._nRows - 1, topRow + visibleRows + VISIBLE_BUFFER);

    // Update spacers
    this._spacerT.style.height = `${renderTop * this._rowH}px`;
    this._spacerB.style.height = `${(this._nRows - renderBot - 1) * this._rowH}px`;

    // Fetch required window(s)
    if (!this._windowed) {
      const first = this._windowStart(renderTop);
      for (let k = 0; k <= PREFETCH; k++) {
        const ws = first + PAGE_SIZE * k;
        if (ws < this._nRows) this._ensureWindow(ws);
      }
    }

    // Render rows in [renderTop, renderBot]
    this._renderRows(renderTop, renderBot);
  }

  _ensureWindow(winStart) {
    if (winStart < 0 || winStart >= this._nRows) return;
    if (this._cache.has(winStart) || this._pending.has(winStart)) return;
    const pending = this._pending;
    pending.add(winStart);
    // Request exactly the browsed columns, in the browsed order — otherwise the
    // backend returns every column in dataset order and the rows misalign with
    // this._columns (e.g. `beertax`/`fatal` would read the wrong cells).
    const vars = this._columns.map(c => c.name);
    this._fetchPage(winStart, PAGE_SIZE, vars).then(result => {
      if (pending !== this._pending) return;
      pending.delete(winStart);
      this._cacheWindow(winStart, result);
      this._evictOldWindows();
      this._syncScroll();
      const open = this._pendingOpen;
      if (open && !this._editingCell && this._editable && this._windowStart(open.row) === winStart) {
        this._openCell(open.row, open.col);
      }
    }).catch(() => {
      pending.delete(winStart);
    });
  }

  _cacheWindow(winStart, result) {
    this._cache.set(winStart, {
      columns: result.columns ?? this._columns,
      rows:    result.rows ?? [],
    });
  }

  _evictOldWindows() {
    if (this._cache.size <= MAX_CACHE) return;
    const oldestKey = this._cache.keys().next().value;
    this._cache.delete(oldestKey);
  }

  // ── Row rendering ──────────────────────────────────────────────────────────
  // Row <div>s are POOLED and REUSED across scroll frames (this._rowEls, position-
  // indexed: pool slot k holds absolute row topRow+k) rather than torn down and
  // recreated on every call — matching the header comment's "~100 reused rows"
  // promise. The pool is only rebuilt from scratch when the column count changes
  // (a fresh load() with a different browse), since the per-row cell count is
  // baked into each pooled node.

  /** Create one row <div> shaped for `nCols` data columns (content filled in by _updateRowEl). */
  _buildRowEl(nCols) {
    const rowEl = document.createElement('div');
    rowEl.className = 'browser-row';
    rowEl.style.height = `${this._rowH}px`;

    const gutter = document.createElement('div');
    gutter.className = 'browser-cell browser-gutter';
    rowEl.appendChild(gutter);
    rowEl._gutterEl = gutter;

    const cellEls = [];
    for (let c = 0; c < nCols; c++) {
      const cell = document.createElement('div');
      cell.className = 'browser-cell';
      this._colStyle(cell, c);
      rowEl.appendChild(cell);
      cellEls.push(cell);
    }
    rowEl._cellEls = cellEls;
    return rowEl;
  }

  /** Refresh a pooled row <div> in place to show absolute row index `i`. */
  _updateRowEl(rowEl, i) {
    rowEl._row = i;
    rowEl._gutterEl.textContent = String(this._obs ? this._obs[i] : this._rowOffset + i + 1);

    const winStart = this._windowStart(i);
    const win = this._cache.get(winStart);
    const rowData = win ? win.rows[i - winStart] : undefined;
    const sel = this._selBounds();

    for (let c = 0; c < this._columns.length; c++) {
      const cell = rowEl._cellEls[c];
      cell.className = 'browser-cell';
      if (sel && i >= sel.top && i <= sel.bottom && c >= sel.left && c <= sel.right) {
        cell.classList.add('cell-selected');
        if (i === this._sel.r1 && c === this._sel.c1) cell.classList.add('cell-active');
      }

      if (!win) {
        // Loading placeholder — leave dataset.row/col UNSET so a stray click
        // during this window can't start an edit against not-yet-fetched data
        // (the delegated click handler bails when row/col aren't numbers).
        delete cell.dataset.row;
        delete cell.dataset.col;
        cell.textContent = '…';
        cell.classList.add('cell-loading');
        continue;
      }

      cell.dataset.row = String(i);
      cell.dataset.col = String(c);
      // A re-render (a page arriving, a re-read after the last commit) must not
      // wipe the cell that is open for editing.
      if (this._editInput && this._editingCell?.row === i && this._editingCell?.col === c) {
        if (cell.firstChild !== this._editInput) { cell.textContent = ''; cell.appendChild(this._editInput); }
        continue;
      }
      if (this._columns[c].dtype === 'factor') cell.classList.add('col-factor');
      const { text, cls } = this._cellText(win, rowData, c);
      cell.textContent = text;
      if (cls) cell.classList.add(cls);
    }
  }

  /** What cell (row data `rowData`, column `c`) shows, and its class. */
  _cellText(win, rowData, c) {
    const col = this._columns[c];
    const val = rowData?.[c];
    if (val === null || val === undefined || (typeof val === 'number' && Number.isNaN(val))) {
      return { text: '.', cls: 'cell-missing' };
    }
    if (col.dtype === 'factor') {
      const levels = col.levels ?? win.columns[c]?.levels ?? [];
      // The native bridge sends decoded strings. Only a numeric code from a
      // client that supplies codes needs a lookup (a literal "0" is a label).
      return { text: typeof val === 'number' ? levels[val] ?? String(val) : val, cls: null };
    }
    // A15: render through the variable's Stata display format instead of
    // the raw JS double (e.g. "1.3700000000...") — never crash, never
    // show a 17-digit double; unrecognized/absent formats fall back to
    // fmtG (same general formatter used everywhere else in the UI).
    return { text: typeof val === 'number' ? fmtCellValue(val, col.format) : val, cls: 'cell-numeric' };
  }

  _renderRows(topRow, botRow) {
    const nCols = this._columns.length;

    // Column set changed since the pool was built — the reused shape (nCols
    // cells/row) is stale, so rebuild the pool fresh rather than patch cells
    // that no longer line up with the new columns.
    if (this._rowElsCols !== nCols) {
      for (const rowEl of this._rowEls) rowEl.remove();
      this._rowEls = [];
      this._rowElsCols = nCols;
    }

    const wantCount = botRow - topRow + 1;

    // Grow the pool if the current window needs more row nodes than exist.
    while (this._rowEls.length < wantCount) {
      const rowEl = this._buildRowEl(nCols);
      this._bodyEl.insertBefore(rowEl, this._spacerB);
      this._rowEls.push(rowEl);
    }
    // Shrink it if fewer are needed (near the start/end of the dataset, or a
    // resize that reduced the visible row count).
    while (this._rowEls.length > wantCount) {
      this._rowEls.pop().remove();
    }

    // Refresh each reused node in place for its (possibly new) absolute row.
    for (let k = 0; k < wantCount; k++) {
      this._updateRowEl(this._rowEls[k], topRow + k);
    }
  }
}
