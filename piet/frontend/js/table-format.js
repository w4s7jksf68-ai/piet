// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// table-format.js — correlate/summarize/tabulate/describe/esttab blocks -> monospace text tables.

import { fmtG, fmtP, fmtObs, padL, padR } from './util.js';

// ─── Correlation matrix (correlate / pwcorr) ───────────────────────────────────
// Stata BE 19.5 lower-triangular layout. The block (estimator==='corr') carries
// the full matrix forwarded by the dispatcher: r (2D), variables (names),
// and — for pwcorr,sig — p (2D p-values) and nobs (2D per-pair N).
// covariance_display carries the preformatted lower triangle for correlate, covariance.
export function formatCorrelate(block) {
  const names = block.variables || [];
  const covariance = block.covariance_display;
  const matrix = covariance ?? block.r ?? [];
  if (!names.length || !matrix.length) return '(no correlation matrix)';

  const isPwcorr = block.method === 'pwcorr' || block.pairwise === true;
  const showSig  = block.sig === true && Array.isArray(block.p);
  // BS-028 companion (BETA C2+C3): `pwcorr ..., obs` — real Stata prints the
  // per-pair N beneath each coefficient (verified against a live
  // `StataBE -b do` run of `pwcorr income beertax spirits, obs` on the same
  // fatalities data this arm's other fixtures use). Gated on block.obs===true
  // (only pwcorr sets this; correlate,obs is rejected upstream by the
  // dispatcher) rather than mere nobs presence — nobs already flows on every
  // pairwise corr block regardless of the obs flag (dispatcher.cpp:2863-2867),
  // so keying off nobs alone would turn the row on unrequested.
  const showObs  = block.obs === true && Array.isArray(block.nobs);

  const fmt4 = (x) => (x === null || x === undefined || Number.isNaN(x))
    ? '' : Number(x).toFixed(4);
  const fmtNobs = (x) => (x === null || x === undefined || Number.isNaN(x))
    ? '' : String(Math.round(Number(x)));

  const COL = 9;                                  // each numeric column is %9.4f wide
  const stubW = Math.max(12, ...names.map(n => n.length));
  const ncol = names.length;

  // pwcorr's star(#) and print(#) (levels as fractions; pwcorr.ado): a pair's
  // coefficient is starred when its p-value is at or below star, and a pair whose
  // p-value is above print is left blank, its sig and obs cells too. The p-values
  // are the block's p (adjusted under bonferroni/sidak), present with star/print
  // whether or not `sig` was asked for.
  const pOf = (i, j) => {
    const v = Array.isArray(block.p) && Array.isArray(block.p[i]) ? block.p[i][j] : null;
    return v === null || v === undefined || Number.isNaN(Number(v)) ? Infinity : Number(v);
  };
  const printLvl = isPwcorr && typeof block.print === 'number' ? block.print : -1;
  const starLvl = isPwcorr && typeof block.star === 'number' ? block.star : -1;
  const shown = (i, j) => printLvl < 0 || i === j || pOf(i, j) <= printLvl;

  const lines = [];
  // correlate (listwise) prints "(obs=N)"; pwcorr does not.
  if (!isPwcorr) {
    const nObs = block.n_obs ?? block.nobs ?? '';
    lines.push(`(obs=${nObs})`);
    lines.push('');
  }
  // correlate's `means`: a table of each variable's mean, standard deviation,
  // minimum and maximum over the sample, before the matrix (Stata: a 12-wide stub,
  // four 13-wide columns, then two blank lines). Numbers in the general format.
  if (!isPwcorr && Array.isArray(block.means) && block.means.length) {
    const W = 13;
    const g = (x) => (x === null || x === undefined || Number.isNaN(Number(x))) ? '.' : (fmtG(Number(x)) ?? '.');
    lines.push(padL('Variable', 12) + ' │' + ['Mean', 'Std. dev.', 'Min', 'Max'].map(h => padL(h, W)).join(''));
    lines.push('─'.repeat(13) + '┼' + '─'.repeat(W * 4));
    for (const m of block.means) {
      lines.push(padL(String(m.name ?? ''), 12) + ' │' + [m.mean, m.sd, m.min, m.max].map(x => padL(g(x), W)).join(''));
    }
    lines.push('');
    lines.push('');
  }

  // Header: blank stub + ' │' + each var name right-aligned in COL.
  lines.push(' '.repeat(stubW) + ' │' + names.map(n => padL(n, COL)).join(''));
  // Rule: stubW+1 dashes + ┼ + COL*ncol dashes.
  lines.push('─'.repeat(stubW + 1) + '┼' + '─'.repeat(COL * ncol));

  for (let i = 0; i < ncol; i++) {
    // Coefficient row: lower-triangular (cols 0..i).
    if (isPwcorr) {
      // pwcorr.ado prints each cell as " " %7.4f then "*" or " ": the mark sits
      // right after the number (the last cell's mark is the row's trailing blank).
      let row = ' ';
      for (let j = 0; j <= i; j++) {
        if (!shown(i, j)) { row += ' '.repeat(COL); continue; }
        const star = i !== j && starLvl >= 0 && pOf(i, j) <= starLvl ? '*' : ' ';
        row += padL(fmt4(matrix[i][j]), COL - 1) + star;
      }
      lines.push(padL(names[i], stubW) + ' │' + row);
    } else {
      const coefCells = [];
      for (let j = 0; j <= i; j++) {
        coefCells.push(padL(covariance ? matrix[i][j] : fmt4(matrix[i][j]), COL));
      }
      lines.push(padL(names[i], stubW) + ' │' + coefCells.join(''));
    }

    if (showSig) {
      // Significance row: p-values for strictly-lower cells (cols 0..i-1);
      // the diagonal/self cell is blank.
      const sigCells = [];
      for (let j = 0; j < i; j++) sigCells.push(shown(i, j) ? padL(fmt4(block.p[i][j]), COL) : ' '.repeat(COL));
      lines.push(' '.repeat(stubW) + ' │' + sigCells.join(''));
    }

    if (showObs) {
      // pwcorr,obs: per-pair N beneath the coefficient row, cols 0..i
      // INCLUDING the diagonal (nobs[i][i] is var i's own N — unlike the sig
      // row above, a pair's own obs count is well-defined, so real Stata
      // prints it; verified: the "income" row of a live `pwcorr ..., obs`
      // run shows a lone "336" under its single 1.0000 diagonal cell).
      const obsCells = [];
      for (let j = 0; j <= i; j++) obsCells.push(shown(i, j) ? padL(fmtNobs(block.nobs[i][j]), COL) : ' '.repeat(COL));
      lines.push(' '.repeat(stubW) + ' │' + obsCells.join(''));
    }

    if (showSig || showObs) {
      // Blank spacer row (just the stub pipe) before the next var's row.
      lines.push(' '.repeat(stubW) + ' │');
    }
  }
  return lines.join('\n');
}

// ─── Summary stats ────────────────────────────────────────────────────────────

export function formatSummarize(block) {
  if (block.gtools && typeof block.gtools === 'object') return formatGtoolsSummarize(block.gtools);
  const { stats } = block;
  if (!stats) return '(no summary)';
  if (Array.isArray(block.fvrows)) return formatSummarizeFv(block);

  const vars    = Object.keys(stats);
  // Stata BE 19.5 summarize: stub column ` |`-separated, then Obs/Mean/Std. dev./Min/Max.
  const stubHdr = 'Variable';
  const dataHdrs = ['Obs', 'Mean', 'Std. dev.', 'Min', 'Max'];

  // Pre-format the 5 data columns so widths can be computed dynamically.
  // summarize, format: the native side sends each statistic already in the
  // variable's display format (block.formatted); otherwise the default %9.0g.
  const dataRows = vars.map(v => {
    const s = stats[v];
    const f = (block.formatted && block.formatted[v]) || {};
    return [
      fmtObs(s.N),
      f.mean ?? fmtG(s.mean) ?? '',
      f.sd   ?? fmtG(s.sd)   ?? '',
      f.min  ?? fmtG(s.min)  ?? '',
      f.max  ?? fmtG(s.max)  ?? '',
    ];
  });

  // Stub width = max(var-name length, "Variable"); data widths = max(header, values).
  const stubW = Math.max(stubHdr.length, ...vars.map(v => v.length));
  const dataW = dataHdrs.map((h, i) =>
    Math.max(h.length, ...dataRows.map(r => r[i].length))
  );

  // Header: right-aligned stub, ` │`, then each data header right-aligned (3-space sep).
  const hdr  = padL(stubHdr, stubW) + ' │' +
    dataHdrs.map((h, i) => padL(h, dataW[i] + 3)).join('');
  // Rule: stubW+1 dashes (align ┼ with the │ after the 1-space gap) + ┼ + data region.
  const dataRegionW = dataW.reduce((a, w) => a + w + 3, 0);
  const rule = '─'.repeat(stubW + 1) + '┼' + '─'.repeat(dataRegionW);

  const lines = [hdr, rule];
  // BUG-333: `summarize, separator(#)` draws a rule every # variables. The key is
  // present only when the user asked for it, so the default rendering is
  // untouched; Stata's default is 5 and 0 means "no rules at all".
  const sep = (block.separator === undefined || block.separator === null)
    ? 5 : Number(block.separator);
  for (let r = 0; r < vars.length; r++) {
    if (sep > 0 && r > 0 && r % sep === 0) lines.push(rule);
    const row = padL(vars[r], stubW) + ' │' +
      dataRows[r].map((v, i) => padL(v, dataW[i] + 3)).join('');
    lines.push(row);
  }
  return lines.join('\n');
}

// gtools' gstats summarize / gstats tabstat (the native side, gstats_compute.cpp, keys the block
// on its `gtools` object and sends every cell as the text gtools' sprintf makes of it; this lays
// the cells out the way gtools prints them, ASCII `|` and `+` included):
//   detail  a 61-column panel per variable, the title centred (a label longer than 50 broken at
//           a blank), a rule, then 12 rows -- 14 with weights, "(weighted)" over the Smallest and
//           Largest columns (vs-stata bank 7f3c1b6a6a0bb9b4, 26c680b8d972df2e);
//   normal  Variable | Obs Mean Std. Dev. Min Max, a rule every `separator` rows;
//   table   by() columns, the stub column, the value columns, each as wide as its widest cell
//           plus one; a rule after the header and after each group, a short one (without the stub
//           column) where only the header and the end get one (928d089a9811ed74,
//           1b66187bb94bf186). A rule wider than 255 is printed as Stata printed it in
//           928d089a9811ed74: the literal `{hline N}`.
function gtHline(n) { return n > 255 ? `{hline ${n}}` : '─'.repeat(Math.max(0, n)); }

function gtCentre(s, w) {
  const extra = Math.max(0, w - s.length);
  const left = Math.floor(extra / 2);
  return ' '.repeat(left) + s + ' '.repeat(extra - left);
}

function gtSplit(txt, maxl) {
  if (txt.length <= maxl) return [txt];
  const out = [];
  let rest = txt;
  while (rest !== '') {
    let cut = 0;
    if (rest.length > maxl) {
      for (let k = maxl; k >= 0; k--) if (rest[k] === ' ') { cut = k; break; }
    }
    if (rest.length > maxl && cut > 0) {
      out.push(rest.slice(0, cut));
      rest = rest.slice(cut + 1);
    } else {
      out.push(rest.slice(0, maxl));
      rest = rest.slice(maxl);
    }
  }
  return out;
}

function formatGtoolsDetail(g) {
  const out = [];
  const wc = g.weighted ? 2 : 0, w1 = g.weighted ? 1 : 0;
  (g.panels || []).forEach((p, i) => {
    const rows = Array.from({ length: 12 + wc }, () => [' ', ' ', ' ', ' ', ' ']);
    const at = (r, c, v) => { rows[r - 1][c - 1] = v ?? ' '; };
    at(1, 2, 'Percentiles'); at(1, 3, 'Smallest'); at(8 + w1, 3, 'Largest');
    at(4 + w1, 4, 'Obs'); at(5 + w1, 4, 'Sum of Wgt.'); at(7 + w1, 4, 'Mean');
    at(8 + w1, 4, 'Std. Dev.'); at(10 + wc, 4, 'Variance'); at(11 + wc, 4, 'Skewness');
    at(12 + wc, 4, 'Kurtosis');
    ['1%', '5%', '10%', '25%'].forEach((t, l) => at(2 + l + w1, 1, t));
    at(7 + w1, 1, '50%');
    ['75%', '90%', '95%', '99%'].forEach((t, l) => at(9 + l + wc, 1, t));
    if (g.weighted) { at(2, 3, '(weighted)'); at(10, 3, '(weighted)'); }
    const pct = p.pct || [], sm = p.smallest || [], lg = p.largest || [];
    for (let l = 1; l <= 4; l++) at(1 + l + w1, 2, pct[l - 1]);
    at(7 + w1, 2, pct[4]);
    for (let l = 1; l <= 4; l++) at(8 + l + wc, 2, pct[4 + l]);
    at(2 + w1, 3, sm[0]);
    at(12 + wc, 3, lg[0]);
    for (let l = 1; l <= 3; l++) at(2 + l + w1, 3, sm[l]);
    for (let l = 1; l <= 3; l++) at(8 + l + wc, 3, lg[4 - l]);
    at(4 + w1, 5, p.obs); at(5 + w1, 5, p.sum_w); at(7 + w1, 5, p.mean); at(8 + w1, 5, p.sd);
    at(10 + wc, 5, p.var); at(11 + wc, 5, p.skewness); at(12 + wc, 5, p.kurtosis);
    if (i > 0) out.push('');
    gtSplit(String(p.title ?? ''), 50).forEach(t => out.push(gtCentre(t, 61)));
    out.push(gtHline(61));
    rows.forEach(r => out.push(padL(r[0], 4) + ' ' + padL(r[1], 12) + '  ' + padL(r[2], 12) +
      '      ' + padR(r[3], 12) + padL(r[4], 12)));
  });
  return out.join('\n');
}

function formatGtoolsNormal(g) {
  const rows = g.rows || [];
  const l = Math.max(12, ...rows.map(r => String(r.name).length));
  const out = [padL('Variable', l) + ' | ' + padL('Obs', 12) + ' ' + padL('Mean', 11) +
    padL(' Std. Dev.', 11) + padL('Min', 11) + padL('Max', 11)];
  out.push('─'.repeat(l + 1) + '+' + '─'.repeat(58));
  const sep = Number(g.separator ?? 5);
  rows.forEach((r, k) => {
    out.push(padL(r.name, l) + ' | ' + r.obs + ' ' + padL(r.mean, 11) + padL(r.sd, 11) +
      padL(r.min, 11) + padL(r.max, 11));
    if (sep > 0 && (k + 1) % sep === 0) out.push(gtHline(58 + 1 + l + 1));
  });
  return out.join('\n');
}

function formatGtoolsTable(g) {
  const head = g.head || [], rows = g.rows || [];
  const kby = Number(g.kby || 0), per = Math.max(1, Number(g.per || 1));
  const all = [head, ...rows];
  const ncol = head.length;
  const width = Array.from({ length: ncol }, (_, c) =>
    Math.max(...all.map(r => String(r[c] ?? '').length)) + 1);
  const nvals = ncol - kby - 1;
  const widthrow = width.reduce((a, b) => a + b, 0) + 3 + (g.show_stub ? 2 : 0) + nvals;
  const extrasep = g.extrasep || [];
  const out = [];
  all.forEach((r, sel) => {
    if (extrasep[sel] && !g.nosep) out.push(gtHline(widthrow - width[kby]));
    let line = '';
    for (let l = 0; l < kby; l++) line += padL(r[l], width[l]);
    if (g.show_stub) line += '  ' + padL(r[kby], width[kby]);
    line += ' | ';
    for (let c = kby + 1; c < ncol; c++) line += ' ' + padL(r[c], width[c]);
    out.push(line);
    if ((g.show_stub || kby === 0) && !g.nosep) {
      if (sel % per === 0) out.push(gtHline(widthrow));
    } else if ((sel === 0 || sel === all.length - 1) && !g.nosep) {
      out.push(gtHline(widthrow - width[kby]));
    }
  });
  return out.join('\n');
}

export function formatGtoolsSummarize(g) {
  if (g.layout === 'detail') return formatGtoolsDetail(g);
  if (g.layout === 'normal') return formatGtoolsNormal(g);
  if (g.layout === 'table') return formatGtoolsTable(g);
  return '';
}

// summarize with factor variables / time-series operators: the native side sends
// `fvrows`, Stata's stub in order -- a term's header line (`foreign`, `race#union`,
// `price`), its level or operator rows (`Domestic`, `L1.`, `--.`), blank rows between
// terms -- each data row naming its statistics by `key`; an all-zero indicator is
// "(empty)". StataBE 19.5 draws this table at fixed widths (vs-stata bank a44ddebb8a4abeae,
// 0e775ed86a0a27d0, 2d3b2c4f3cbea0e6, 09bd852f8a330971): a 12-column stub, Obs in 11
// columns, Mean and Std. dev. in 12, Min and Max in 11, every statistic in %9.0g.
//   header  `foreign#rep78` longer than 12 breaks after each `#`: `     foreign#|`, then
//           `       rep78 |` (the last piece carries the row's statistics, if any);
//   level   right-aligned in 11 columns then `  |`; an interaction label longer than 11
//           breaks at each `#` as `      White #|` / `   Nonunion  |`; a single label longer
//           than 11 is cut to 11: the first 9 characters and `..` when it holds a space,
//           else the first 9, `~` and its last character (`Ag/Forest~s`).
export function fmtSumG(x) {
  // %9.0g: at most 8 characters besides the sign, as many significant digits as fit.
  if (x === null || x === undefined) return '';
  if (!Number.isFinite(x) || x === 0 || Math.abs(x) < 1e-4) return fmtG(x) ?? '';
  const neg = x < 0, ax = Math.abs(x);
  for (let sf = 8; sf >= 1; sf--) {
    let t = ax.toPrecision(sf);
    if (t.includes('e')) break;
    if (t.includes('.')) t = t.replace(/0+$/, '').replace(/\.$/, '');
    t = t.replace(/^0\./, '.');
    if (t.length <= 8) return (neg ? '-' : '') + t;
  }
  return fmtG(x) ?? '';
}

function fvCutLabel(lab) {
  if (lab.length <= 11) return lab;
  return lab.includes(' ') ? lab.slice(0, 9) + '..' : lab.slice(0, 9) + '~' + lab.slice(-1);
}

function formatSummarizeFv(block) {
  const { stats, fvrows } = block;
  const cells = (key, empty) => {
    const s = stats[key] || {};
    const obs = padL(fmtObs(s.N), 11);
    if (empty) return obs + '   (empty)';
    return obs + padL(fmtSumG(s.mean), 12) + padL(fmtSumG(s.sd), 12) +
      padL(fmtSumG(s.min), 11) + padL(fmtSumG(s.max), 11);
  };
  const rule = '─'.repeat(13) + '┼' + '─'.repeat(57);
  const out = ['    Variable │        Obs        Mean    Std. dev.       Min        Max', rule];
  const sep = (block.separator === undefined || block.separator === null) ? 5 : Number(block.separator);
  let nData = 0;
  const emit = (stubLines, data) => {
    // stubLines: the stub's lines, each already 13 wide (its `|` follows)
    if (data !== null && sep > 0 && nData > 0 && nData % sep === 0) out.push(rule);
    for (let i = 0; i < stubLines.length; i++) {
      const last = i === stubLines.length - 1;
      out.push(stubLines[i] + '│' + (last && data !== null ? data : ''));
    }
    if (data !== null) nData++;
  };
  const headLines = (name) => {
    if (name.length <= 12) return [padL(name, 12) + ' '];
    const parts = name.split('#');
    return parts.map((p, i) => i < parts.length - 1 ? padL(p + '#', 13) : padL(p, 12) + ' ');
  };
  const levelLines = (lab) => {
    if (lab.length <= 11) return [padL(lab, 11) + '  '];
    const parts = lab.split('#');
    if (parts.length === 1) return [padL(fvCutLabel(lab), 11) + '  '];
    return parts.map((p, i) => padL(fvCutLabel(p), 11) + (i < parts.length - 1 ? ' #' : '  '));
  };
  for (const r of fvrows) {
    if (r.blank) out.push(' '.repeat(13) + '│');
    else if (r.header !== undefined) emit(headLines(r.header), r.key ? cells(r.key, false) : null);
    else if (r.plain) emit(headLines(r.stub), cells(r.key, false));
    else if (/\.$/.test(r.stub)) emit([padL(r.stub, 12) + ' '], cells(r.key, false));
    else emit(levelLines(r.stub), cells(r.key, r.empty));
  }
  return out.join('\n');
}

// ─── Tabulate ────────────────────────────────────────────────────────────────

/** Format a one-way frequency table block (vars.length === 1). */
function formatTabulateOneway(vars, table, chi2, block = {}) {
  const lines = [];
  const [v] = vars;
  const values = table.values;
  const total = table.margins?.total ?? Object.values(values).reduce((a, b) => a + b, 0);
  const keys = Object.keys(values);
  // `stub_lines`: a heading the handler wrapped for the stub (missings table's
  // "# of" / "missing" / "values"), each line right-aligned as Stata prints a
  // variable label there; the last line carries the column titles.
  const stub = Array.isArray(block.stub_lines) && block.stub_lines.length ? block.stub_lines : null;
  const keyW = Math.max(...(stub ?? [v]).map(s => s.length), ...keys.map(k => k.length));
  const numW = Math.max(5, String(total).length);
  const headStub = () => {
    if (!stub) return padR(v, keyW);
    for (const s of stub.slice(0, -1)) lines.push(padL(s, keyW) + ' │');
    return padL(stub[stub.length - 1], keyW);
  };

  // `plot`: Stata replaces Percent and Cum. by a bar of asterisks, one per observation while the
  // largest frequency fits the line (80 columns less the stub and frequency columns), otherwise
  // scaled so that the largest fills it, each bar rounded (bank 54f73a3b: frequencies 2,000 ..
  // 30,000 draw 4 .. 53 stars). The Total line shows the frequency alone.
  if (block.plot) {
    const barW = Math.max(10, 79 - (keyW + 3) - (numW + 3));
    const maxN = Math.max(0, ...keys.map(k => values[k]));
    const scale = maxN > barW ? barW / maxN : 1;
    lines.push(headStub() + ' │ ' + padL('Freq.', numW) + ' │');
    const rule = '─'.repeat(keyW) + '─┼─' + '─'.repeat(numW) + '─┼' + '─'.repeat(barW);
    lines.push(rule);
    for (const k of keys) {
      const n = values[k];
      lines.push(padL(k, keyW) + ' │ ' + padL(String(n), numW) + ' │' + '*'.repeat(Math.round(n * scale)));
    }
    lines.push(rule);
    lines.push(padL('Total', keyW) + ' │ ' + padL(String(total), numW));
    return lines.join('\n');
  }

  lines.push(headStub() + ' │ ' + padL('Freq.', numW) + '   Percent   Cum.');
  lines.push('─'.repeat(keyW) + '─┼─' + '─'.repeat(numW + 22));

  let cum = 0;
  for (const k of keys) {
    const n = values[k];
    const pct = total > 0 ? (n / total * 100) : 0;
    cum += pct;
    lines.push(
      padL(k, keyW) + ' │ ' +
      padL(String(n), numW) + '   ' +
      padL(pct.toFixed(2), 7) + '   ' +
      padL(cum.toFixed(2), 7)
    );
  }
  lines.push('─'.repeat(keyW) + '─┼─' + '─'.repeat(numW + 22));
  lines.push(padL('Total', keyW) + ' │ ' + padL(String(total), numW) + '   100.00');

  if (chi2) {
    lines.push(`χ²(${chi2.df}) = ${fmtG(chi2.statistic) ?? '?'}   Pr = ${fmtP(chi2.p_value)}`);
  }
  return lines.join('\n');
}

/**
 * BUG-1514: the statistic lines Stata prints under a two-way table, in its layout
 * (StataBE 19.5, `tabulate c d, chi2 lrchi2 V gamma taub`): a blank line, then the
 * label right-aligned in 25 columns, ` = `, the statistic as %8.4f, and `   Pr = `
 * or `  ASE = ` with %5.3f; Fisher's exact p (2 x 2 tables) ends in the Pr column.
 *           Pearson chi2(6) =   1.4977   Pr = 0.960
 *  Likelihood-ratio chi2(6) =   1.5348   Pr = 0.957
 *                Cramér's V =   0.1117
 *                     gamma =  -0.0311  ASE = 0.175
 *           Kendall's tau-b =  -0.0208  ASE = 0.117
 *            Fisher's exact =                 0.800
 *    1-sided Fisher's exact =                 0.486
 */
function formatTabulateStats(block) {
  const lab = s => s.padStart(25);
  const f4 = x => Number(x).toFixed(4).padStart(8);
  const f3 = x => Number(x).toFixed(3);
  const lines = [];
  const { chi2, lrchi2, cramers_v: v, gamma, taub } = block;
  if (chi2) lines.push(`${lab(`Pearson chi2(${chi2.df})`)} = ${f4(chi2.statistic)}   Pr = ${f3(chi2.p_value)}`);
  if (lrchi2) lines.push(`${lab(`Likelihood-ratio chi2(${lrchi2.df})`)} = ${f4(lrchi2.statistic)}   Pr = ${f3(lrchi2.p_value)}`);
  if (v != null) lines.push(`${lab('Cramér\'s V')} = ${f4(v)}`);
  if (gamma) lines.push(`${lab('gamma')} = ${f4(gamma.value)}  ASE = ${f3(gamma.ase)}`);
  if (taub) lines.push(`${lab('Kendall\'s tau-b')} = ${f4(taub.value)}  ASE = ${f3(taub.ase)}`);
  if (block.exact) {
    lines.push(`${lab('Fisher\'s exact')} = ${' '.repeat(16)}${f3(block.exact.p)}`);
    if (block.exact.p1 != null) lines.push(`${lab('1-sided Fisher\'s exact')} = ${' '.repeat(16)}${f3(block.exact.p1)}`);
  }
  return lines.length ? ['', ...lines] : [];
}

/** Format a two-way contingency table block (vars.length === 2). */
function formatTabulateTwoway(vars, table, block) {
  const lines = [];
  const [rowVar, colVar] = vars;
  const { rows, cols, values, margins } = table;
  const grandTotal = margins?.total ?? 0;
  const cellLines = block.cell_lines ?? ['frequency'];
  if (!cellLines.length) return formatTabulateStats(block).slice(1).join('\n');
  const labels = {
    frequency: 'frequency', expected: 'expected frequency', cchi2: 'chi2 contribution',
    clrchi2: 'LR chi2 contribution', row: 'row percentage',
    col: 'column percentage', cell: 'cell percentage',
  };
  const showPercents = cellLines.some(line => line !== 'frequency');
  // Stata prints the key and the rules between rows only when a cell holds more than one line
  // (`tabulate c d, row nofreq` and `, expected nofreq` draw neither).
  const stacked = cellLines.length > 1;
  if (stacked && !block.no_key) lines.push('Key', ...cellLines.map(line => labels[line]), '');
  const minCellWidth = showPercents ? 6 : 5;

  // Compute column widths: each col cell is max(colLabel.length, max count width, total width)
  const colLabelW = cols.map(c => String(c).length);
  // An expected frequency or a contribution is a count's digits plus a decimal place.
  const decimals = cellLines.some(line => line === 'expected' || line === 'cchi2' || line === 'clrchi2') ? 2 : 0;
  const colCountW = cols.map((c, ci) => {
    const maxCount = Math.max(
      ...rows.map(r => String(values[r]?.[c] ?? 0).length),
      String(margins?.col?.[c] ?? 0).length
    ) + decimals;
    return Math.max(minCellWidth, maxCount, colLabelW[ci]);
  });
  const totalColW = Math.max(minCellWidth, String(grandTotal).length + decimals, 'Total'.length);

  // Row stub width: max of rowVar name and row labels
  const stubW = Math.max(
    rowVar.length,
    ...rows.map(r => String(r).length),
    'Total'.length
  );

  // Banner line: colVar name centered above the column block
  const colBlockW = colCountW.reduce((a, w) => a + w, 0) + (colCountW.length - 1) * 3;
  const totalBlockW = colBlockW + 3 + totalColW;
  const bannerPad = Math.max(0, Math.floor((totalBlockW - colVar.length) / 2));
  lines.push(' '.repeat(stubW + 3) + ' '.repeat(bannerPad) + colVar);

  // Header row: stub col | col1   col2   ...   Total
  const hdrCells = cols.map((c, ci) => padL(String(c), colCountW[ci]));
  hdrCells.push(padL('Total', totalColW));
  lines.push(padR(rowVar, stubW) + ' │ ' + hdrCells.join('   '));

  // Separator rule
  const ruleRight = colCountW.map(w => '─'.repeat(w)).join('───') + '───' + '─'.repeat(totalColW);
  const rule = '─'.repeat(stubW) + '─┼─' + ruleRight;
  lines.push(rule);
  const colTotals = cols.map(c => margins?.col?.[c] ?? 0).concat(grandTotal);
  const widths = colCountW.concat(totalColW);
  // expected = row total x column total / N; the chi2 contribution (f - e)^2 / e and the LR chi2
  // contribution 2 f ln(f / e) (0 for an empty cell) are summed over the cells a margin covers, so
  // the corner holds Pearson's and the likelihood-ratio chi2. Expected and contributions print with
  // one decimal, percentages with two.
  const rowTotals = rows.map(r => margins?.row?.[r] ?? 0);
  const count = (ri, ci) => values[rows[ri]]?.[cols[ci]] ?? 0;
  const expected = (ri, ci) => (grandTotal > 0 ? rowTotals[ri] * colTotals[ci] / grandTotal : 0);
  const contribution = (line, ri, ci) => {
    const f = count(ri, ci), e = expected(ri, ci);
    if (!(e > 0)) return 0;
    if (line === 'cchi2') return (f - e) * (f - e) / e;
    return f > 0 ? 2 * f * Math.log(f / e) : 0;
  };
  const sumOver = (line, ri, ci) => {
    let total = 0;
    for (let r = 0; r < rows.length; r++) {
      if (ri >= 0 && r !== ri) continue;
      for (let c = 0; c < cols.length; c++) if (ci < 0 || c === ci) total += contribution(line, r, c);
    }
    return total;
  };
  // ri / ci index a row / column of the table; -1 is its Total.
  const drawRow = (label, ri) => {
    const rowTotal = ri >= 0 ? rowTotals[ri] : grandTotal;
    for (const [i, line] of cellLines.entries()) {
      const cells = widths.map((w, wi) => {
        const ci = wi < cols.length ? wi : -1;
        const freq = ri >= 0 ? (ci >= 0 ? count(ri, ci) : rowTotal) : colTotals[wi];
        if (line === 'frequency') return padL(String(freq), w);
        if (line === 'expected') {
          const e = ri >= 0 && ci >= 0 ? expected(ri, ci) : freq;
          return padL(e.toFixed(1), w);
        }
        if (line === 'cchi2' || line === 'clrchi2') return padL(sumOver(line, ri, ci).toFixed(1), w);
        const denom = line === 'row' ? rowTotal : line === 'col' ? colTotals[wi] : grandTotal;
        return padL(denom > 0 ? (100 * (freq / denom)).toFixed(2) : '.', w);
      });
      lines.push(padL(i === 0 ? String(label) : '', stubW) + ' │ ' + cells.join('   '));
    }
  };
  for (const [i, row] of rows.entries()) {
    if (stacked && i > 0) lines.push(rule);
    drawRow(row, i);
  }
  lines.push(rule);
  drawRow('Total', -1);

  lines.push(...formatTabulateStats(block));
  return lines.join('\n');
}

// WS1 #5: Stata's `tabulate, sum()` mean/sd cells use ~8 significant digits
// (%10.0g) — fmtG's 7-sig-fig cap drops the 8th digit. Local %.8g formatter.
function fmtG8(x) {
  if (x === null || x === undefined || !Number.isFinite(x)) return '';
  if (x === 0) return '0';
  let s = Number(x).toPrecision(8);
  if (s.includes('.')) s = s.replace(/0+$/, '').replace(/\.$/, '');
  return s.replace(/^(-?)0\./, '$1.');   // Stata: drop leading zero (.5 not 0.5)
}

/** Format a tabulate VAR, sum(SUMVAR) block (mode:"summarize"). The block's `columns` (present when an
 *  option or a weight changes the default) names which of means / standard / freq / obs are shown, in
 *  Stata's order; without it Mean, Std. dev. and Freq. are drawn. A weight's Freq. is the sum of the
 *  weights (not always whole); Obs is the row count (the same as Freq. when the block does not carry it). */
function formatTabulateSummarize(block) {
  const { var: v, sumvar: s, rows, overall } = block;
  const lines = [];

  const shown = Array.isArray(block.columns) ? block.columns : ['means', 'standard', 'freq'];
  const num = x => (Number.isInteger(x) ? String(x) : fmtG8(x));
  const COL = {
    means:    { hdr: 'Mean',      cell: r => fmtG8(r.mean) },
    standard: { hdr: 'Std. dev.', cell: r => fmtG8(r.sd) },
    freq:     { hdr: 'Freq.',     cell: r => num(r.N) },
    obs:      { hdr: 'Obs',       cell: r => String(r.obs ?? r.N) },
  };
  const picked = ['means', 'standard', 'freq', 'obs'].filter(k => shown.includes(k));

  const colHdrs = [v ?? 'Category', ...picked.map(k => COL[k].hdr)];
  const fmtRows = (rows ?? []).map(r => [String(r.level), ...picked.map(k => COL[k].cell(r))]);
  if (overall) {
    fmtRows.push(['Total', ...picked.map(k => COL[k].cell(overall))]);
  }

  const widths = colHdrs.map((h, i) =>
    Math.max(h.length, ...fmtRows.map(r => r[i].length))
  );

  const hdr  = colHdrs.map((h, i) => (i === 0 ? padR(h, widths[i]) : padL(h, widths[i]))).join('   ');
  const rule = widths.map(w => '─'.repeat(w)).join('───');

  lines.push(hdr, rule);
  for (let i = 0; i < fmtRows.length; i++) {
    const row = fmtRows[i];
    // Insert rule before the Total row
    if (overall && i === fmtRows.length - 1) lines.push(rule);
    lines.push(row.map((v, ci) => (ci === 0 ? padR(v, widths[ci]) : padL(v, widths[ci]))).join('   '));
  }
  lines.push(rule);
  return lines.join('\n');
}

// `tabulate r c, summarize(v)`: every cell stacks the mean, standard deviation and frequency of v
// (and, under a weight, the number of observations), in that order, for the lines `columns`
// keeps (means / standard / freq / obs and their no- forms); a title names the lines shown, as
// Stata's "Means, Standard Deviations and Frequencies of Price" does (bank 4ecda085, 82d7a614,
// 16ba2aac). An empty cell shows `.` for its statistics and 0 for its counts.
function formatTabulateSummarizeTwoway(block) {
  const [rowVar, colVar] = block.vars ?? ['', ''];
  const rows = block.rows ?? [], cols = block.cols ?? [];
  const shown = Array.isArray(block.columns) ? block.columns : ['means', 'standard', 'freq'];
  const LINES = {
    means:    { title: 'Means', cell: c => (c?.mean == null ? '.' : fmtG8(c.mean)) },
    standard: { title: 'Standard Deviations', cell: c => (c?.sd == null ? '.' : fmtG8(c.sd)) },
    freq:     { title: 'Frequencies', cell: c => { const n = c?.N ?? 0; return Number.isInteger(n) ? String(n) : fmtG8(n); } },
    obs:      { title: 'Number of observations', cell: c => String(c?.obs ?? c?.N ?? 0) },
  };
  const picked = ['means', 'standard', 'freq', 'obs'].filter(k => shown.includes(k));
  if (!picked.length) return '';
  const titles = picked.map(k => LINES[k].title);
  const title = (titles.length > 1 ? titles.slice(0, -1).join(', ') + ' and ' + titles.at(-1) : titles[0]) +
    ' of ' + (block.sumvar ?? '');
  const grid = rows.map(r => cols.map(c => block.cells?.[r]?.[c]).concat([block.row_margins?.[r]]));
  grid.push(cols.map(c => block.col_margins?.[c]).concat([block.grand]));
  const text = grid.map(line => line.map(cell => picked.map(k => LINES[k].cell(cell))));
  const widths = cols.map(String).concat(['Total']).map((h, ci) =>
    Math.max(h.length, ...text.map(line => Math.max(...line[ci].map(t => t.length)))));
  const stubW = Math.max(rowVar.length, 'Total'.length, ...rows.map(r => String(r).length));
  const lines = [];
  const totalW = widths.reduce((a, w) => a + w, 0) + (widths.length - 1) * 3;
  lines.push(' '.repeat(stubW + 3 + Math.max(0, Math.floor((totalW - title.length) / 2))) + title);
  lines.push(' '.repeat(stubW + 3 + Math.max(0, Math.floor((totalW - colVar.length) / 2))) + colVar);
  lines.push(padR(rowVar, stubW) + ' │ ' + cols.map(String).concat(['Total']).map((h, ci) => padL(h, widths[ci])).join('   '));
  const rule = '─'.repeat(stubW) + '─┼─' + widths.map(w => '─'.repeat(w)).join('───');
  lines.push(rule);
  const stacked = picked.length > 1;
  text.forEach((line, ri) => {
    const isTotal = ri === rows.length;
    if (isTotal || (stacked && ri > 0)) lines.push(rule);
    picked.forEach((_, li) => {
      const label = li === 0 ? (isTotal ? 'Total' : String(rows[ri])) : '';
      lines.push(padL(label, stubW) + ' │ ' + line.map((cell, ci) => padL(cell[li], widths[ci])).join('   '));
    });
  });
  return lines.join('\n');
}

export function formatTabulate(block) {
  // A1: summarize mode — tabulate VAR, sum(SUMVAR)
  if (block.mode === 'summarize') {
    return formatTabulateSummarize(block);
  }
  if (block.mode === 'summarize_twoway') return formatTabulateSummarizeTwoway(block);

  // A2: multi-table modes (tab1 / tab2) — delegate to per-subtable formatters
  if (block.mode === 'oneway_multi' || block.mode === 'pairwise') {
    return (block.tables ?? []).map(t => formatTabulate(t)).join('\n\n');
  }

  const { vars, table, chi2 } = block;
  if (!table) return '(no tabulation)';

  if (vars.length === 1) {
    return formatTabulateOneway(vars, table, chi2, block);
  } else {
    // A5: two-way contingency table (was a literal-string stub)
    return formatTabulateTwoway(vars, table, block);
  }
}

// ─── Describe ────────────────────────────────────────────────────────────────

export function formatDescribe(block) {
  const { variables } = block;
  if (!variables || variables.length === 0) return '(no variables)';

  // BUG-371: `codebook, compact`. The block is the same one plain codebook emits
  // (this arm has always carried obs/unique/mean/min/max/label per variable) —
  // `compact` only chooses which of those get printed, which is why it is a flag
  // on the existing block rather than a new type. A consumer that ignores the
  // flag still gets the describe layout, so this is additive.
  if (block.compact) {
    const num = v => (v === undefined || v === null || Number.isNaN(v)) ? '.' : fmtG(v);
    const nameW = Math.max(8, ...variables.map(v => v.name.length));
    const obsW = Math.max(4, ...variables.map(v => String(v.n_obs ?? '').length));
    const uniqW = Math.max(6, ...variables.map(v => String(v.n_unique ?? '').length));
    const meanW = Math.max(8, ...variables.map(v => num(v.mean).length));
    const minW = Math.max(5, ...variables.map(v => num(v.min).length));
    const maxW = Math.max(5, ...variables.map(v => num(v.max).length));
    const sep = '  ';
    const hdr = [padR('Variable', nameW), padL('Obs', obsW), padL('Unique', uniqW),
                 padL('Mean', meanW), padL('Min', minW), padL('Max', maxW)].join(sep)
                + sep + 'Label';
    const rule = '─'.repeat(hdr.length);
    const rows = variables.map(v => [
      padR(v.name, nameW),
      padL(String(v.n_obs ?? ''), obsW),
      padL(String(v.n_unique ?? ''), uniqW),
      padL(num(v.mean), meanW),
      padL(num(v.min), minW),
      padL(num(v.max), maxW),
    ].join(sep) + sep + (v.label || ''));
    return [hdr, rule, ...rows].join('\n');
  }

  // Stata BE 19.5 describe: two-row header.
  //   row 1:  Variable      Storage   Display    Value
  //   row 2:      name         type    format    label      Variable label
  // PIET fields: name, dtype (Storage type), format (Display format),
  //   value label (PIET tracks none → blank), label (Variable label).
  const nameW  = Math.max(13, ...variables.map(v => v.name.length));   // "Variable"/"name" col
  const typeW  = Math.max(7,  'Storage'.length, ...variables.map(v => v.dtype.length));
  const fmtW   = Math.max(7,  'Display'.length, ...variables.map(v => (v.format || '').length));
  const vlblW  = Math.max(5,  'Value'.length);                          // value-label col (blank data)
  const sep    = '   ';

  // Header row 1: top words right-aligned over their columns.
  const hdr1 = [
    padR('Variable', nameW),
    padL('Storage',  typeW),
    padL('Display',  fmtW),
    padL('Value',    vlblW),
  ].join(sep);
  // Header row 2: sub-words ("name" right-aligned under Variable) + the wide Variable-label header.
  const hdr2 = [
    padL('name',  nameW),
    padL('type',  typeW),
    padL('format', fmtW),
    padL('label', vlblW),
  ].join(sep) + sep + 'Variable label';

  const totalW = nameW + typeW + fmtW + vlblW + sep.length * 3 + sep.length + 'Variable label'.length;
  const rule = '─'.repeat(totalW);

  const rows = variables.map(v => [
    padR(v.name,         nameW),
    padL(v.dtype,        typeW),
    padL(v.format || '', fmtW),
    padL('',             vlblW),   // value label (none tracked)
  ].join(sep) + sep + (v.label || ''));

  // `describe, numbers`: each variable's position in the dataset ("1.", "2.",
  // ...) before its name, as Stata prints it (vs-stata bank b9b558d38f02e76a).
  let lines = [hdr1, hdr2, rule, ...rows];
  if (block.numbers) {
    const tags = variables.map(v => (v.number === undefined || v.number === null) ? '' : `${v.number}.`);
    const numW = Math.max(5, ...tags.map(t => t.length));
    const blank = ' '.repeat(numW + 1);
    lines = [blank + hdr1, blank + hdr2, '─'.repeat(totalW + numW + 1),
             ...rows.map((r, i) => padL(tags[i], numW) + ' ' + r)];
  }
  // `describe, detail`: the header's Observations, Variables and Width
  // (r(N), r(k), r(width); vs-stata bank ab0016c3297af6a4).
  if (block.detail && typeof block.detail === 'object') {
    const d = block.detail;
    const val = x => (x === undefined || x === null || Number.isNaN(x)) ? '.' : String(x);
    lines = [
      ' Observations:' + padL(val(d.observations), 14),
      '    Variables:' + padL(val(d.variables), 14),
      '        Width:' + padL(val(d.width), 14),
      ...lines,
    ];
  }
  return lines.join('\n');
}

// ─── Estimates Table (esttab) ─────────────────────────────────────────────────

/**
 * Format an EstimatesTableResult as a monospace multi-column table.
 * Layout:
 *   col 0  = coef name (left-aligned)
 *   col 1…N = model columns (right-aligned within each)
 * Each coef has two lines: coefficient (with stars) and SE/t in parentheses.
 * Footer: N and R² rows.
 */
function formatEstimatesTable(block) {
  const { names = [], coef_rows = [], footers = [], options = {} } = block;
  const b_fmt = options.b_fmt || '%9.3f';
  const show_se = options.se !== false;
  const nostar = !!options.nostar;

  // ── Format a numeric value with Stata-style %fmt ─────────────────────────
  function fmtVal(v, fmt) {
    if (v === null || v === undefined) return '';
    const m = fmt.match(/%[-]?(?:\d+)?\.(\d+)([fg])/);
    if (m) {
      const prec = parseInt(m[1], 10);
      const kind = m[2];
      if (kind === 'f') return v.toFixed(prec);
      if (kind === 'g') return v.toPrecision(prec).replace(/\.?0+$/, '');
    }
    return v.toFixed(3);
  }

  // ── Stars ─────────────────────────────────────────────────────────────────
  function stars(cell) {
    if (nostar || !cell) return '';
    return cell.stars || '';
  }

  // ── Pre-format all cells ──────────────────────────────────────────────────
  // For each coef_row, produce {b_str, paren_str} per model.
  const formatted = coef_rows.map(cr => cr.cells.map(cell => {
    if (!cell) return { b: '', p: '' };
    if (cell.omitted) return { b: '(omitted)', p: '' };
    const bVal = cell.b;
    const parenVal = show_se ? cell.se : cell.t;
    const bStr = bVal !== null ? fmtVal(bVal, b_fmt) + stars(cell) : '';
    const pStr = parenVal !== null ? `(${fmtVal(parenVal, b_fmt)})` : '';
    return { b: bStr, p: pStr };
  }));

  // ── Column widths ─────────────────────────────────────────────────────────
  const nameW = Math.max(8, ...coef_rows.map(cr => cr.name.length));
  const colWs = names.map((name, mi) => {
    let w = name.length;
    for (const row of formatted) {
      w = Math.max(w, row[mi].b.length, row[mi].p.length);
    }
    for (const f of footers) {
      const v = f.values[mi] || '';
      w = Math.max(w, v.length, f.label.length);
    }
    return Math.max(w, 9);
  });

  const sep = '─';

  // ── Header row ────────────────────────────────────────────────────────────
  const hdrCells = names.map((name, i) => padL(name, colWs[i]));
  const hdr = padR('', nameW) + '  ' + hdrCells.join('  ');

  // ── Rules ─────────────────────────────────────────────────────────────────
  const ruleTop = sep.repeat(nameW) + '─┬─' + colWs.map(w => sep.repeat(w)).join('─┬─');
  const ruleBot = sep.repeat(nameW) + '─┴─' + colWs.map(w => sep.repeat(w)).join('─┴─');

  // ── Data rows ─────────────────────────────────────────────────────────────
  const dataLines = [];
  coef_rows.forEach((cr, ri) => {
    // coefficient line
    const bCells = formatted[ri].map((c, mi) => padL(c.b, colWs[mi]));
    dataLines.push(padR(cr.name, nameW) + ' │ ' + bCells.join(' │ '));
    // parenthesised line
    const pCells = formatted[ri].map((c, mi) => padL(c.p, colWs[mi]));
    dataLines.push(padR('', nameW) + ' │ ' + pCells.join(' │ '));
  });

  // ── Footer rows ───────────────────────────────────────────────────────────
  const footLines = footers.map(f => {
    const vals = names.map((_, mi) => padL(f.values[mi] || '', colWs[mi]));
    return padR(f.label, nameW) + '  ' + vals.join('  ');
  });

  const lines = [
    hdr,
    ruleTop,
    ...dataLines,
    ruleBot,
    ...footLines,
  ];
  return lines.join('\n');
}

export { formatEstimatesTable };

// ─── mi impute ────────────────────────────────────────────────────────────────
// The accounting table `mi impute` prints (StataBE 19.5, vs-stata bank
// 0b7660f3 `mi impute regress price = mpg weight, add(2) rseed(1)`): the title
// block with Imputations / added / updated, then Complete / Incomplete / Imputed
// / Total per imputed variable and the legend. The block is the handler's
// (mi_impute_commands.cpp imputeTableBlock): title, title2, imputations, added,
// updated, first_m, last_m, rows[{variable, complete, incomplete, imputed, total}],
// and, by method, header2[{left, label, value}] -- the lines after a blank one
// (pmm: Nearest neighbors; chained: Initialization / Iterations / burn-in; mvn:
// Prior / Iterations / burn-in / between, bank beff5dd8, c0153257, 344c75e2) --
// and legend[] (chained: "price: linear regression") after another blank line.
// Every label ends in column 55, its value right-aligned in the 8 after " = ".
export function formatMiImpute(block) {
  const n = (v) => String(v ?? '');
  const line = (left, label, value) => {
    const l = String(left ?? '');
    return padR(l, Math.max(l.length + 1, 55 - label.length)) + label + ' = ' + padL(n(value), 8);
  };
  const first = block.first_m, last = block.last_m;
  const range = first === last ? `m=${first}` : `m=${first} through m=${last}`;
  const head = [
    line(block.title || '', 'Imputations', block.imputations),
    line(block.title2 || '', 'added', block.added),
    line(`Imputed: ${range}`, 'updated', block.updated),
  ];
  const head2 = (block.header2 || []).map(h => line(h.left, h.label, h.value));
  const legend = block.legend || [];
  const rule = '─'.repeat(19) + '─'.repeat(47);
  const lines = [
    '',
    ...head,
    '',
    ...(head2.length ? [...head2, ''] : []),
    ...(legend.length ? [...legend, ''] : []),
    rule,
    padL('', 19) + '│' + padR(padL('Observations per m', 33), 46),
    padL('', 19) + '├' + '─'.repeat(46),
    padL('Variable', 18) + ' │' + padL('Complete', 11) + padL('Incomplete', 13) + padL('Imputed', 10) +
      ' │' + padL('Total', 10),
    '─'.repeat(19) + '┼' + '─'.repeat(35) + '┼' + '─'.repeat(10),
  ];
  for (const r of block.rows || []) {
    lines.push(padL(r.variable, 18) + ' │' + padL(n(r.complete), 11) + padL(n(r.incomplete), 13) +
      padL(n(r.imputed), 10) + ' │' + padL(n(r.total), 10));
  }
  lines.push(rule);
  lines.push('(Complete + Incomplete = Total; Imputed is the minimum across m');
  lines.push(' of the number of filled-in observations.)');
  return lines.join('\n');
}
