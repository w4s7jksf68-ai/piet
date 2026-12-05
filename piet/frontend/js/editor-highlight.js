// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Stata syntax colouring for the do-file editor. A highlighted <pre> sits
// behind the transparent textarea with the same font metrics, so typing, IME,
// undo and selection stay the textarea's own. Only the lines in view are
// drawn; the carried state (open block comment, /// continuation) is a cheap
// scan over the whole text.

// A modest list of command words, coloured when they start a command.
const COMMANDS = new Set(`
  about adopt append args assert bootstrap browse by bysort bys capture cap cd char clear
  cls collapse compress confirm constraint continue contract copy correlate corr count
  cross decode describe des destring di display do drop duplicates edit egen else encode
  end erase estat estimates est eststo esttab exit export file fillin foreach format
  forvalues forv gen generate global graph gsort help histogram if import include
  insheet ivregress keep label levelsof lincom list li local log logit macro margins
  marginsplot mark markout marksample mata matrix merge mkdir nlcom noisily noi
  order outsheet pctile poisson post postfile predict preserve probit program pwcorr
  qui quietly recode reg reg3 regress reghdfe rename replace reshape restore return
  ereturn run save scalar scatter search set sort sum summarize su svy syntax sysuse
  tab tab1 tab2 tabstat table tabulate tempfile tempname tempvar test tobit tokenize
  tostring tsset twoway use version webuse while xi xtile xtreg xtset`.trim().split(/\s+/));

// Prefixes after which the next word is a command too.
const PREFIXES = new Set(['capture', 'cap', 'quietly', 'qui', 'noisily', 'noi']);

// Line-start states.
const S_CODE = 0;        // a new command starts here
const S_BLOCK = 1;       // inside /* … */
const S_CONT = 2;        // the previous line ended with ///
const S_STAR_CONT = 3;   // a * comment line ended with ///, so this line is comment too

const isIdStart = c => (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c === '_';
const isIdChar = c => isIdStart(c) || (c >= '0' && c <= '9');
const isDigit = c => c >= '0' && c <= '9';
const isBlank = c => c === ' ' || c === '\t';

/** Split one line into [class, text] pieces (class null = plain) and return
 *  them with the state the next line starts in. `emit` false skips building
 *  the pieces, for the state-only scan. */
export function tokenizeLine(line, state = S_CODE, emit = true) {
  const out = [];
  const push = (cls, text) => {
    if (!emit || !text) return;
    const last = out[out.length - 1];
    if (last && last[0] === cls) last[1] += text; else out.push([cls, text]);
  };
  const n = line.length;
  let i = 0;
  // The next word may be a command word: at a line start, or after a block
  // comment that opened on an earlier line.
  let atCommand = state === S_CODE || state === S_BLOCK;
  let inBlock = state === S_BLOCK;

  if (state === S_STAR_CONT) {
    push('hl-com', line);
    return { tokens: out, state: /\s\/\/\/\s*$/.test(' ' + line) ? S_STAR_CONT : S_CODE };
  }
  if (!inBlock && state === S_CODE) {
    const lead = line.match(/^\s*/)[0];
    if (line[lead.length] === '*') {
      push(null, lead);
      push('hl-com', line.slice(lead.length));
      return { tokens: out, state: /\s\/\/\/\s*$/.test(line) ? S_STAR_CONT : S_CODE };
    }
  }

  while (i < n) {
    if (inBlock) {
      const close = line.indexOf('*/', i);
      const stop = close === -1 ? n : close + 2;
      push('hl-com', line.slice(i, stop));
      i = stop;
      if (close !== -1) inBlock = false;
      continue;
    }
    const c = line[i];
    const prevBlank = i === 0 || isBlank(line[i - 1]);
    if (c === '/' && line[i + 1] === '*') { inBlock = true; continue; }
    if (c === '/' && line[i + 1] === '/' && prevBlank) {
      push('hl-com', line.slice(i));
      const cont = line.startsWith('///', i);
      return { tokens: out, state: cont ? S_CONT : S_CODE };
    }
    if (c === '"') {
      const end = line.indexOf('"', i + 1);
      const stop = end === -1 ? n : end + 1;
      push('hl-str', line.slice(i, stop));
      i = stop; atCommand = false;
      continue;
    }
    if (c === '`' && line[i + 1] === '"') {   // compound string `"…"', may nest
      let depth = 0, j = i;
      while (j < n) {
        if (line[j] === '`' && line[j + 1] === '"') { depth++; j += 2; continue; }
        if (line[j] === '"' && line[j + 1] === "'") { depth--; j += 2; if (depth === 0) break; continue; }
        j++;
      }
      push('hl-str', line.slice(i, j));
      i = j; atCommand = false;
      continue;
    }
    if (c === '`') {                          // local macro `name', may nest
      let depth = 0, j = i;
      while (j < n) {
        if (line[j] === '`') depth++;
        else if (line[j] === "'") { depth--; if (depth === 0) { j++; break; } }
        j++;
      }
      push('hl-mac', line.slice(i, j));
      i = j; atCommand = false;
      continue;
    }
    if (c === '$' && (line[i + 1] === '{' || isIdStart(line[i + 1] || ''))) {   // global macro
      let j = i + 1;
      if (line[j] === '{') { const e = line.indexOf('}', j); j = e === -1 ? n : e + 1; }
      else while (j < n && isIdChar(line[j])) j++;
      push('hl-mac', line.slice(i, j));
      i = j; atCommand = false;
      continue;
    }
    if (isIdStart(c)) {
      let j = i + 1;
      while (j < n && isIdChar(line[j])) j++;
      const word = line.slice(i, j);
      const isCmd = atCommand && COMMANDS.has(word);
      push(isCmd ? 'hl-kw' : null, word);
      atCommand = isCmd && PREFIXES.has(word);
      i = j;
      continue;
    }
    if (isDigit(c) || (c === '.' && isDigit(line[i + 1] || ''))) {
      const m = line.slice(i).match(/^(\d*\.?\d+|\d+\.)([eE][+-]?\d+)?/);
      push('hl-num', m[0]);
      i += m[0].length; atCommand = false;
      continue;
    }
    if (!isBlank(c)) atCommand = false;
    push(null, c);
    i++;
  }
  return { tokens: out, state: inBlock ? S_BLOCK : S_CODE };
}

/** Pieces for every line of `text` (tests and small texts). */
export function tokenize(text) {
  let state = S_CODE;
  return text.split('\n').map(line => {
    const r = tokenizeLine(line, state);
    state = r.state;
    return r.tokens;
  });
}

const escapeHtml = s => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');

function lineHtml(tokens) {
  let html = '';
  for (const [cls, text] of tokens) html += cls ? `<span class="${cls}">${escapeHtml(text)}</span>` : escapeHtml(text);
  return html;
}

const MARGIN_LINES = 20;   // drawn above and below the visible area

/** Wrap `ta` in #doedit-code with the highlight layer behind it. Returns
 *  { refresh } — call it after the text changes from code; typing and
 *  scrolling refresh by themselves. */
export function attachHighlighter(ta) {
  let wrap = ta.parentElement && ta.parentElement.id === 'doedit-code' ? ta.parentElement : null;
  if (!wrap) {
    wrap = document.createElement('div');
    wrap.id = 'doedit-code';
    ta.parentElement.insertBefore(wrap, ta);
    const pre = document.createElement('pre');
    pre.id = 'doedit-hl';
    pre.setAttribute('aria-hidden', 'true');
    pre.appendChild(document.createElement('code'));
    wrap.appendChild(pre);
    wrap.appendChild(ta);
  }
  const code = wrap.querySelector('#doedit-hl > code');
  ta.setAttribute('wrap', 'off');

  let lines = [''];
  let states = [S_CODE];
  let textSeen = null;
  let frame = 0;

  function scan(text) {
    if (text === textSeen) return;
    textSeen = text;
    lines = text.split('\n');
    states = new Array(lines.length);
    let s = S_CODE;
    for (let i = 0; i < lines.length; i++) {
      states[i] = s;
      s = tokenizeLine(lines[i], s, false).state;
    }
  }

  function draw() {
    frame = 0;
    scan(ta.value);
    const lh = parseFloat(getComputedStyle(ta).lineHeight) || 16;
    const first = Math.max(0, Math.floor(ta.scrollTop / lh) - MARGIN_LINES);
    const last = Math.min(lines.length, first + Math.ceil(ta.clientHeight / lh) + 2 * MARGIN_LINES);
    let html = '';
    for (let i = first; i < last; i++) html += lineHtml(tokenizeLine(lines[i], states[i]).tokens) + '\n';
    code.innerHTML = html;
    code.style.transform = `translate(${-ta.scrollLeft}px, ${first * lh - ta.scrollTop}px)`;
  }

  function refresh() {
    if (frame) return;
    frame = typeof requestAnimationFrame === 'function' ? requestAnimationFrame(draw) : (setTimeout(draw, 0), 1);
  }

  ta.addEventListener('input', refresh);
  ta.addEventListener('scroll', refresh);
  draw();
  return { refresh, draw };
}
