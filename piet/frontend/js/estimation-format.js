// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// estimation-format.js — EstimationResult block -> Stata-style monospace text (coefficient table, header stats, footers).
// formatEstimation() is the critical path — verified against piet/fixtures/golden/*.json.

import { fmtG, fmtT, fmtP, fmtObs, padL, padR } from './util.js';

// ─── THE CRITICAL PATH: formatEstimation() ───────────────────────────────────
// Verified against piet/fixtures/golden/{feols_plain,feols_robust,feols_cluster,
//                                         feols_factor,feols_fe,feols_multi}.json

/**
 * Given an EstimationResult (CONTRACT.md shape), return a multi-line monospace
 * string that looks like Stata's regress/feols output.
 */
export function formatEstimation(block) {
  const { estimator, outcomes } = block;

  // BUG-015: `test` (post-estimation Wald) has NO coeftable — render the
  // constraint list + test statistic straight from the block fields, before
  // the coeftable path turns it into "(no results)".
  if (estimator === 'test') {
    return formatTestBlock(block);
  }

  // BS-026 (BETA Phase C batch C1 estimation_m4.cpp:161-179): `tabstat` has NO
  // coeftable — it carries `vars`/`stats`/`total` (+ optional `by`) instead.
  // Render straight from those fields, before the coeftable path turns it
  // into "(no results)".
  if (estimator === 'tabstat') {
    return formatTabstatBlock(block);
  }

  // A19: `estat vif`/`estat hettest`/`estat ovtest` have NO Coefficient/Std.
  // err./t/P>|t| coeftable in the Stata sense — vif's coeftable rows carry
  // `b` only (se/t/p/ci null), and hettest/ovtest carry no coeftable at all.
  // Render each from its own dedicated fields before the coeftable path
  // below turns them into a mislabeled shell or "(no results)".
  if (estimator === 'vif') {
    return formatVifBlock(block);
  }
  if (estimator === 'hettest') {
    return formatHettestBlock(block);
  }
  if (estimator === 'ovtest') {
    return formatOvtestBlock(block);
  }
  // vs-stata stage 4: hausman in Stata's own layout (column titles from the
  // stored names or tconsistent()/tefficient(), the fits' commands in the
  // footer). Blocks without the titles keep the generic table.
  if (estimator === 'hausman' && block.b_title !== undefined) {
    return formatHausmanBlock(block);
  }
  // vs-stata stage 4: ttesti in Stata's own one-/two-sample table.
  if (estimator === 'ttest' && block.ttest_table) {
    return formatTtestTable(block.ttest_table);
  }

  // teffects ra: the outcome-model equations (OME<level>) are printed only under
  // aequations (StataBE 19.5, vs-stata bank 2b9789b5); the block carries every column
  if (estimator === 'teffects' && block.subcmd === 'ra' && !block.aequations && Array.isArray(block.coeftable)) {
    return formatOneTable({ ...block, coeftable: block.coeftable.filter(r => !String(r.name).startsWith('OME')) });
  }

  // oaxaca: the decomposition's header, definitions, equation-sectioned table
  if (estimator === 'oaxaca') {
    return formatOaxacaBlock(block);
  }

  // mi estimate: Stata's two-column MI header above the coefficient table;
  // mi test: the tested constraints and the F test
  if (estimator === 'mi_estimate' && block.mi) {
    return formatMiEstimateBlock(block);
  }
  if (estimator === 'mi_test') {
    return formatMiTestBlock(block);
  }

  // ivreg2 / xtivreg2: ivreg2's own layout (its header, the supplementary first-stage
  // and reduced-form tables, its footers), every number from the fit's `ivreg2` fields
  if (block.ivreg2 && typeof block.ivreg2 === 'object' && Array.isArray(block.coeftable)) {
    return formatIvreg2Block(block);
  }
  // xtivreg (official): its header, model test, sigma rows and instrument lines
  if (block.xtivreg && typeof block.xtivreg === 'object' && Array.isArray(block.coeftable)) {
    return formatXtivregBlock(block);
  }

  // Multi-equation: render each outcome sub-table
  if (outcomes && outcomes.length > 0) {
    const tables = outcomes.map((oc, i) => {
      const sub = {
        estimator,
        depvar:     oc.depvar,
        n_obs:      oc.n_obs    || block.n_obs,
        coeftable:  oc.coeftable,
        r2:         oc.r2,
        r2_within:  oc.r2_within,
        vcov_type:  oc.vcov_type || block.vcov_type,
        n_clusters: oc.n_clusters != null ? oc.n_clusters : block.n_clusters,
        dof_resid:  oc.dof_resid,
        absorbed:   {},
        sigma2:     oc.sigma2,
      };
      const label = `── ${oc.depvar} `;
      return label + '\n' + formatOneTable(sub);
    }).join('\n\n');
    // constraints(): the constraint lines Stata prints above the table
    // (`( 1)  [Black]o.age = 0`, mlogit ..., constraints(1)).
    const cns = Array.isArray(block.constraint_lines) ? block.constraint_lines : [];
    return cns.length ? cns.map(l => ' ' + l).join('\n') + '\n\n' + tables : tables;
  }

  if (!block.coeftable || !block.coeftable.length) return formatGenericBlock(block);
  return formatOneTable(block);
}

/**
 * BUG-015: render a `test` (post-estimation Wald) block. It carries no
 * coeftable — only the joint-restriction fields. Mirrors Stata's `test`:
 *   ( 1)  mpg = 0
 *   ( 2)  weight = 0
 *
 *        F(  2,    71) =   14.74
 *             Prob > F =   0.0000
 * iid vcov → F form (F / Prob > F); robust/cluster vcov → chi2 form
 * (chi2 / Prob > chi2) — same OLS-vs-chi2 split used for the model-fit header.
 */
function formatTestBlock(block) {
  const lines = [];

  const restrictions = block.restrictions || [];
  restrictions.forEach((r, i) => {
    lines.push(`( ${padL(String(i + 1), 1)})  ${r}`);
  });

  // test, notest: the constraints alone, nothing tested (StataBE 19.5, bank 37fd4049).
  if (block.notest) return lines.join('\n');

  if (restrictions.length) lines.push('');

  // BUG-1057: a statistic the engine could not form (R V R' exactly 0 after an
  // exact fit) arrives null, which Stata prints as `.` (StataBE 19.5 `test x` after
  // `regress y2 x` on y2 = 3 + 2*x: `F(  1,    48) =       .`, `Prob > F =
  // .`); Number(null) printed 0.00 and fmtP(null) nothing.
  const missing = (x) => x == null || !Number.isFinite(Number(x));
  const stat = (x) => (missing(x) ? '.' : Number(x).toFixed(2));
  const prob = (x) => (missing(x) ? '.' : fmtP(Number(x)));

  // test, mtest(bonferroni|holm|sidak): Stata's table of each constraint
  // tested alone (its adjusted p starred) above the joint test (StataBE 19.5,
  // vs-stata bank 336b8488):
  //   --------------------------------------
  //          |    F(df,70)     df      p > F
  //   -------+------------------------------
  //      (1) |        0.09      1     1.0000*
  //   -------+------------------------------
  //      All |       34.77      2     0.0000
  //   --------------------------------------
  //   * Bonferroni-adjusted p-values
  if (Array.isArray(block.mtest) && block.mtest.length) {
    const p4 = (x) => (missing(x) ? '.' : Number(x).toFixed(4));
    const rule = '-'.repeat(38);
    const mid = '-------+------------------------------';
    lines.push(rule);
    lines.push('       |' + padL(`F(df,${Math.round(block.df2)})`, 12) + padL('df', 7) + padL('p > F', 11));
    lines.push(mid);
    block.mtest.forEach((row, i) => {
      lines.push(padL(`(${i + 1})`, 6) + ' |' + padL(stat(row.F), 12) + padL(String(Math.round(row.df)), 7) +
                 padL(p4(row.adjustp), 11) + '*');
    });
    lines.push(mid);
    lines.push('   All |' + padL(stat(block.F), 12) + padL(String(block.df1), 7) + padL(p4(block.p_F), 11));
    lines.push(rule);
    const method = { bonferroni: 'Bonferroni', holm: 'Holm', sidak: 'Sidak' }[block.mtmethod] || block.mtmethod;
    lines.push(`* ${method}-adjusted p-values`);
    return lines.join('\n');
  }

  // iid → F statistic; robust/cluster → Wald chi2 (matches buildStats footer).
  // test/testparm df(#) replaces the chi2 by F(q, #) after any fit (the block
  // then carries F, df2 and p_F and no chi2; bank 3b1dd274 after logit: r(F)
  // 8.890745, r(df_r) 30), so the chi2 form is drawn only when a chi2 is there.
  if (block.vcov_type !== 'iid' && Object.prototype.hasOwnProperty.call(block, 'chi2')) {
    lines.push(`chi2(${block.df1}) = ${stat(block.chi2)}`);
    lines.push(`Prob > chi2 = ${prob(block.p_chi2)}`);
  } else {
    lines.push(`F(${block.df1}, ${Math.round(block.df2)}) = ${stat(block.F)}`);
    lines.push(`Prob > F = ${prob(block.p_F)}`);
  }

  return lines.join('\n');
}

/**
 * BS-026 (BETA Phase C batch C1): render a `tabstat` block — one row per
 * `vars[]` entry, one column per `stats[]` entry, values from `total`
 * (`{var:{stat:value}}`). Mirrors formatSummarize()'s stub+data-column layout.
 * Numbers go through fmtG (the same %9.0g-ish general formatter every other
 * table in this file uses) so tabstat reads consistently with summarize/
 * regress output.
 *
 * `by(...)` support: the engine currently echoes back the by-var name but
 * does NOT (yet) compute per-group breakdowns — `total` is always the
 * grand-total table regardless of `by`. Rather than silently drop the
 * by() request or fabricate group rows, render the honest total table plus
 * a note that per-group rows are pending engine support.
 */
function formatTabstatBlock(block) {
  const { vars, stats, total, by } = block;
  if (!vars || !vars.length || !stats || !stats.length || !total) return '(no results)';

  const stubHdr = 'Variable';
  const dataHdrs = stats;

  const dataRows = vars.map(v => {
    const row = total[v] || {};
    return stats.map(s => fmtG(row[s]) ?? '');
  });

  const stubW = Math.max(stubHdr.length, ...vars.map(v => v.length));
  const dataW = dataHdrs.map((h, i) =>
    Math.max(h.length, ...dataRows.map(r => r[i].length))
  );

  const hdr = padL(stubHdr, stubW) + ' │' +
    dataHdrs.map((h, i) => padL(h, dataW[i] + 3)).join('');
  const dataRegionW = dataW.reduce((a, w) => a + w + 3, 0);
  const rule = '─'.repeat(stubW + 1) + '┼' + '─'.repeat(dataRegionW);

  const lines = [hdr, rule];
  for (let r = 0; r < vars.length; r++) {
    lines.push(padL(vars[r], stubW) + ' │' +
      dataRows[r].map((v, i) => padL(v, dataW[i] + 3)).join(''));
  }

  // `total` never carries by-group rows today (see doc comment above) — the
  // check is written against that fact rather than assuming it forever, so
  // a future engine change that adds real per-group data isn't silently
  // masked by this note.
  const hasPerGroupData = by && Array.isArray(block.by_groups) && block.by_groups.length > 0;
  if (by && !hasPerGroupData) {
    lines.push('');
    lines.push(`(per-group breakdown by ${by} is engine-pending — showing overall totals only)`);
  }

  return lines.join('\n');
}

/**
 * A19: render `estat vif` as its own Variable/VIF/1-over-VIF table — NOT
 * the Coefficient/Std.err./t/P>|t| coeftable shell (vif's coeftable rows
 * carry `b` only; se/t/p/ci are null, which is what produced the
 * mislabeled empty-column render this fixes). Diagnosed native shape
 * (piet_native --do, 2026-07-16): the block carries VIF values twice — once
 * folded into `coeftable[].b`/`.name` (compat shape shared with other
 * estimators) and once in a clean `coefs: [{name, b}]` array. We read
 * `coefs` first and fall back to `coeftable` so either shape renders.
 * No native `tol` (1/VIF) field is emitted — computed client-side from `b`.
 * Row order is left exactly as the native block emits it (no client-side
 * re-sort) rather than guessing at a descending-VIF convention.
 */
function formatVifBlock(block) {
  const rows = (block.coefs || block.coeftable || [])
    .map(r => ({ name: r.name, vif: r.b }))
    .filter(r => r.vif != null);
  if (!rows.length) return '(no results)';

  const stubHdr = 'Variable', vifHdr = 'VIF', invHdr = '1/VIF';
  const fVif = rows.map(r => r.vif.toFixed(2));
  const fInv = rows.map(r => (1 / r.vif).toFixed(6));

  const stubW = Math.max(stubHdr.length, ...rows.map(r => r.name.length));
  const vifW  = Math.max(vifHdr.length, ...fVif.map(s => s.length));
  const invW  = Math.max(invHdr.length, ...fInv.map(s => s.length));

  const hdr  = padL(stubHdr, stubW) + ' │' + padL(vifHdr, vifW + 3) + padL(invHdr, invW + 3);
  const rule = '─'.repeat(stubW + 1) + '┼' + '─'.repeat(vifW + 3 + invW + 3);

  const lines = [hdr, rule];
  rows.forEach((r, i) => {
    lines.push(padL(r.name, stubW) + ' │' + padL(fVif[i], vifW + 3) + padL(fInv[i], invW + 3));
  });

  const meanVif = rows.reduce((a, r) => a + r.vif, 0) / rows.length;
  lines.push(rule);
  lines.push(padL('Mean VIF', stubW) + ' │' + padL(meanVif.toFixed(2), vifW + 3));

  return lines.join('\n');
}

/**
 * A19: `estat hettest` (Breusch-Pagan / Cook-Weisberg) has NO coeftable —
 * diagnosed native shape carries `chi2`/`df`/`p` (plus an unused `F`/`p_F`
 * pair the native block also emits; Stata's default hettest report is the
 * single chi2(df) statistic, so only that pair is surfaced here) straight
 * on the estimation block, same no-coeftable family as `test`
 * (formatTestBlock above).
 */
function formatHettestBlock(block) {
  const { chi2, df, p } = block;
  // hettest, fstat: the auxiliary regression's F (block F / df_m / df_r).
  if (chi2 == null && block.F != null) {
    return [
      'Breusch-Pagan / Cook-Weisberg test for heteroskedasticity',
      ...(block.assumption ? [`Assumption: ${block.assumption}`] : []),
      '    Ho: Constant variance',
      '',
      `F(${block.df_m}, ${Math.round(block.df_r)}) = ${Number(block.F).toFixed(2)}`,
      `Prob > F = ${Number(p).toFixed(4)}`,
    ].join('\n');
  }
  if (chi2 == null) return '(no results)';
  return [
    'Breusch-Pagan / Cook-Weisberg test for heteroskedasticity',
    ...(block.assumption ? [`Assumption: ${block.assumption}`] : []),
    '    Ho: Constant variance',
    '',
    `    chi2(${df}) = ${Number(chi2).toFixed(2)}`,
    `    Prob > chi2 = ${fmtP(p)}`,
  ].join('\n');
}

/**
 * A19: `estat ovtest` (Ramsey RESET) has NO coeftable — diagnosed native
 * shape carries `F`/`df_m`/`df_r`/`p` straight on the estimation block,
 * same no-coeftable family as `test`/`hettest`.
 */
function formatOvtestBlock(block) {
  const { F, df_m, df_r, p } = block;
  if (F == null) return '(no results)';
  return [
    'Ramsey RESET test using powers of the fitted values',
    '    Ho: model has no omitted variables',
    '',
    `    F(${df_m}, ${Math.round(df_r)}) = ${Number(F).toFixed(2)}`,
    `    Prob > F = ${fmtP(p)}`,
  ].join('\n');
}

/**
 * hausman: the coefficient-difference table and the chi2 test, laid out on
 * Stata's columns (titles centred in 12 at columns 17 and 30, values %9.0g at
 * columns 18, 31, 47 and 63, the footer right-aligned in 78).
 */
function formatHausmanBlock(block) {
  const at = (line, col, text) => {
    const s = line.length < col - 1 ? line + ' '.repeat(col - 1 - line.length) : line;
    return s + text;
  };
  const abbrev12 = (t) => {
    const s = String(t ?? '');
    if (s === '') return '.';
    return s.length <= 12 ? s : s.slice(0, 10) + '~' + s.slice(-1);
  };
  const centre12 = (t) => {
    const s = abbrev12(t);
    const left = Math.floor((12 - s.length) / 2);
    return ' '.repeat(Math.max(0, left)) + s + ' '.repeat(Math.max(0, 12 - s.length - left));
  };
  // %9.0g: below 1 in magnitude Stata keeps at most seven decimals (bank
  // 30280271c2143616: .060326952 prints .060327, .00078846 prints .0007885).
  const g9 = (x) => {
    if (x === null || x === undefined || !Number.isFinite(x)) return '.'.padStart(9);
    let s = fmtG(x) ?? '.';
    const dot = s.indexOf('.');
    if (Math.abs(x) < 1 && !s.includes('e') && dot >= 0 && s.length - dot - 1 > 7) {
      s = x.toFixed(7).replace(/0+$/, '').replace(/\.$/, '').replace(/^(-?)0\./, '$1.');
    }
    return s.padStart(9);
  };
  const ralign78 = (t) => t.padStart(78);
  const lines = [''];
  lines.push(at('', 18, '---- Coefficients ----'));
  let h = at('', 14, '|');
  h = at(h, 21, '(b)'); h = at(h, 34, '(B)'); h = at(h, 49, '(b-B)');
  lines.push(at(h, 59, 'sqrt(diag(V_b-V_B))'));
  let t = at('', 14, '|');
  t = at(t, 17, centre12(block.b_title)); t = at(t, 30, centre12(block.B_title));
  t = at(t, 46, 'Difference');
  lines.push(at(t, 63, 'Std. err.'));
  const rule = '-'.repeat(13) + '+' + '-'.repeat(64);
  lines.push(rule);
  let eqNow;
  (block.coefs || []).forEach((c, i) => {
    if (c.eq !== undefined && c.eq !== eqNow) {
      if (i > 0) lines.push(rule);
      lines.push(at(abbrev12(c.eq), 14, '|'));
      eqNow = c.eq;
    }
    let r = abbrev12(c.name).padStart(12) + ' |';
    r = at(r, 18, g9(c.b_fe)); r = at(r, 31, g9(c.b_re));
    r = at(r, 47, g9(c.diff));
    lines.push(at(r, 63, g9(c.se_diff)));
  });
  lines.push('-'.repeat(78));
  lines.push(ralign78(`b = Consistent under H0 and Ha; obtained from ${block.b_cmd ?? ''}.`));
  lines.push(ralign78(`B = Inconsistent under Ha, efficient under H0; obtained from ${block.B_cmd ?? ''}.`));
  lines.push('');
  lines.push('Test of H0: Difference in coefficients not systematic');
  lines.push('');
  const df = block.dof;
  const dfText = Number.isInteger(df) ? String(df) : (fmtG(df) ?? String(df));
  const chiLabel = `chi2(${dfText})`;
  const chi2 = Number(block.chi2);
  if (chi2 >= 0) {
    const len = Math.max(11, chiLabel.length);
    const a = chi2.toFixed(2);
    const b = block.p === null || block.p === undefined || !Number.isFinite(Number(block.p))
      ? '.' : Number(block.p).toFixed(4);
    const w = Math.max(a.length, b.length);
    lines.push(chiLabel.padStart(len) + " = (b-B)'[(V_b-V_B)^(-1)](b-B)");
    lines.push(''.padStart(len) + ' = ' + a.padStart(w));
    lines.push('Prob > chi2'.padStart(len) + ' = ' + b.padStart(w));
  } else {
    const len = chiLabel.length;
    lines.push(chiLabel.padStart(len) + " = (b-B)'[(V_b-V_B)^(-1)](b-B)");
    lines.push(' '.repeat(len) + ' = ' + chi2.toFixed(2));
  }
  for (const n of block.notes || []) lines.push(n);
  return lines.join('\n');
}

// Stata's %w.0g: width-2 significant digits in the fixed form when its integer
// part fits in width-2 digits and the value is at least 1e-5, the field budget
// width-1 characters (the sign not counted), decimals shed until it fits; a
// leading zero dropped; otherwise d.ddde+XX (piet::fmt::general, the native
// twin). Missing is `.`.
function stataGeneral(x, width) {
  if (x === null || x === undefined || Number.isNaN(Number(x))) return '.';
  const v = Number(x);
  if (v === 0) return '0';
  const sig = Math.max(1, width - 2);
  const budget = width - 1 + (v < 0 ? 1 : 0);
  const a = Math.abs(v);  // its magnitude decides the fixed form
  const trim = (t) => {
    let u = t;
    if (u.includes('.')) u = u.replace(/0+$/, '').replace(/\.$/, '');
    return u.replace(/^(-?)0\./, '$1.');
  };
  if (Number.isFinite(v)) {
    const e10 = Math.floor(Math.log10(a));
    const intDigits = e10 >= 0 ? e10 + 1 : 0;
    if (intDigits <= Math.max(1, width - 2) && a >= 1e-5) {
      let decimals = Math.max(0, e10 >= 0 ? sig - intDigits : sig + (-e10 - 1));
      for (; decimals >= 0; --decimals) {
        const t = trim(v.toFixed(decimals));
        if (t === '0' || t === '-0') break;
        if (t.length <= budget) return t;
      }
    }
  }
  if (!Number.isFinite(v)) return v > 0 ? '+Inf' : '-Inf';
  // d.ddde+XX with min(sig-1, width-7) decimals, shed until it fits
  let out = '';
  for (let edec = Math.max(0, Math.min(sig - 1, width - 7)); edec >= 0; --edec) {
    const [mant, ex] = v.toExponential(edec).split('e');
    const e = parseInt(ex, 10);
    out = mant + 'e' + (e >= 0 ? '+' : '-') + String(Math.abs(e)).padStart(2, '0');
    if (out.length <= budget) break;
  }
  return out;
}

/**
 * ttesti: Stata's one- and two-sample t-test table (the immediate form's
 * display), from the block's `ttest_table` (descriptive_statistics.cpp
 * runTtesti). Layout as StataBE 19.5 prints it (bank 3a8d742de94ef851
 * one-sample, 5ae23a055c3c4d91 unequal, 19147700e0806102 welch):
 *
 *   One-sample t test
 *   ------------------------------------------------------------------------------
 *            |     Obs        Mean    Std. err.   Std. dev.   [95% conf. interval]
 *   ---------+--------------------------------------------------------------------
 *          x |      24        62.6    3.225161        15.8    55.92825    69.27175
 *   ------------------------------------------------------------------------------
 *       mean = mean(x)                                                t =  -3.8448
 *   H0: mean = 75                                    Degrees of freedom =       23
 *
 *       Ha: mean < 75               Ha: mean != 75                 Ha: mean > 75
 *    Pr(T < t) = 0.0004         Pr(|T| > |t|) = 0.0008          Pr(T > t) = 0.9996
 *
 * Each row: the name in %8s (abbreviated to 8 with ~), Obs %7.0fc at column
 * 12, Mean / Std. err. / Std. dev. / the bounds %9.0g at columns 22, 34, 46,
 * 58, 70; the diff row has no Obs and no Std. dev. The alternatives are
 * centred about columns 11, 40 and 70 (79 - half its length when the third,
 * markers counted, is longer than 20).
 */
function formatTtestTable(tt) {
  const at = (line, col, text) => {
    const s = line.length < col - 1 ? line + ' '.repeat(col - 1 - line.length) : line;
    return s + text;
  };
  const abbrev = (t, n) => {
    const s = String(t ?? '');
    return s.length <= n ? s : s.slice(0, n - 2) + '~' + s.slice(-1);
  };
  const g = (x, w) => stataGeneral(x, w).padStart(w);
  const missing = (x) => x === null || x === undefined || !Number.isFinite(Number(x));
  const f = (x, w, d) => (missing(x) ? '.' : Number(x).toFixed(d)).padStart(w);
  const obs = (n) => (missing(n) ? '.' : Math.round(Number(n)).toLocaleString('en-US')).padStart(7);
  const rowLine = (r, withObs) => {
    let l = abbrev(r.name, 8).padStart(8) + ' |';
    if (withObs) l = at(l, 12, obs(r.n));
    l = at(l, 22, g(r.mean, 9));
    l = at(l, 34, g(r.se, 9));
    if (withObs) l = at(l, 46, g(r.sd, 9));
    l = at(l, 58, g(r.lb, 9));
    return at(l, 70, g(r.ub, 9));
  };
  // Three strings centred about three columns, as Stata places them.
  const centre3 = (a, b, c) => {
    let line = '';
    let last = 0;
    const put = (str, center) => {
      const skip = Math.max(last !== 0 ? 1 : 0, center - Math.floor(str.length / 2) - 1 - last);
      line += ' '.repeat(skip) + str;
      last += skip + str.length;
    };
    put(a, 11);
    put(b, 40);
    // the third column's width test counts the two colour markers around its value
    put(c.text, c.markedLength > 20 ? 79 - Math.floor(c.markedLength / 2) : 70);
    return line;
  };
  const third = (text, hasValue) => ({ text, markedLength: text.length + (hasValue ? 2 : 0) });

  const lines = ['', tt.title];
  const levelText = String(tt.level);
  const cil = levelText.length;
  const ciLabel = `[${levelText}% ${cil === 5 ? 'conf.interval' : 'conf. interval'}]`;
  lines.push('-'.repeat(78));
  let h = at(tt.col1 || '', 10, '|');
  h = at(h, 16, 'Obs'); h = at(h, 27, 'Mean'); h = at(h, 35, 'Std. err.'); h = at(h, 47, 'Std. dev.');
  lines.push(at(h, 61 - cil + (cil === 5 ? 1 : 0), ciLabel));
  const divline = '-'.repeat(9) + '+' + '-'.repeat(68);
  lines.push(divline);
  for (const r of tt.rows || []) lines.push(rowLine(r, true));
  if (tt.form === 'two') {
    lines.push(divline);
    lines.push(rowLine(tt.combined, true));
    lines.push(divline);
    lines.push(rowLine(tt.diff, false));
  }
  lines.push('-'.repeat(78));
  const p1 = f(tt.p_l, 6, 4), p2 = f(tt.p, 6, 4), p3 = f(tt.p_u, 6, 4);
  if (tt.form === 'two') {
    const dfText = { welch: "Welch's degrees of freedom = ",
                     satterthwaite: "Satterthwaite's degrees of freedom = " }[tt.df_kind] ||
                   'Degrees of freedom = ';
    const dfCol = { welch: 42, satterthwaite: 34 }[tt.df_kind] || 50;
    lines.push(at(`    diff = mean(${abbrev(tt.xname, 16)}) - mean(${abbrev(tt.yname, 16)})`, 67,
                  't = ' + f(tt.t, 8, 4)));
    lines.push(at('H0: diff = 0', dfCol, dfText + g(tt.df, 8)));
    lines.push('');
    lines.push(centre3('Ha: diff < 0', 'Ha: diff != 0', third('Ha: diff > 0', false)));
  } else {
    // H0's value as typed; a typed value longer than 8 characters in %8.0g.
    let m0 = String(tt.h0_text ?? '');
    if (m0.length > 8) m0 = stataGeneral(tt.h0, 8);
    lines.push(at(`    mean = mean(${tt.xname})`, 67, 't = ' + f(tt.t, 8, 4)));
    lines.push(at(`H0: mean = ${m0}`, 50, 'Degrees of freedom = ' + f(tt.df, 8, 0)));
    lines.push('');
    lines.push(centre3(`Ha: mean < ${m0}`, `Ha: mean != ${m0}`, third(`Ha: mean > ${m0}`, true)));
  }
  lines.push(centre3(`Pr(T < t) = ${p1}`, `Pr(|T| > |t|) = ${p2}`, third(`Pr(T > t) = ${p3}`, true)));
  return lines.join('\n');
}

/** Render estimation payloads that have useful scalars/rows but no coeftable. */
function formatGenericBlock(block) {
  const mappedTitle = estimatorTitle(block.estimator, []);
  const title = mappedTitle === 'Estimation' && block.estimator
    ? String(block.estimator)
    : mappedTitle;
  const lines = [title];
  const skip = new Set(['type', 'estimator', 'captured', 'coeftable']);

  const valueText = (value) => {
    if (typeof value === 'number') return fmtG(value) ?? String(value);
    if (typeof value === 'string' || typeof value === 'boolean') return String(value);
    if (value === null || value === undefined) return '';
    try { return JSON.stringify(value); }
    catch (_) { return String(value); }
  };

  const scalars = Object.entries(block).filter(([key, value]) => {
    if (skip.has(key) || (key === 'depvar' && !value)) return false;
    return ['number', 'string', 'boolean'].includes(typeof value);
  });
  if (scalars.length) {
    const nameW = Math.max(...scalars.map(([key]) => key.length));
    lines.push('');
    for (const [key, value] of scalars) {
      lines.push(`${padL(key, nameW)} = ${valueText(value)}`);
    }
  }

  for (const [name, rows] of Object.entries(block)) {
    if (!Array.isArray(rows) || rows.length === 0 || skip.has(name)) continue;
    const objectRows = rows.every(row => row && typeof row === 'object' && !Array.isArray(row));
    if (!objectRows) {
      lines.push('', `${name} = ${valueText(rows)}`);
      continue;
    }

    const keys = [];
    for (const row of rows) {
      for (const key of Object.keys(row)) {
        if (!keys.includes(key)) keys.push(key);
      }
    }
    if (!keys.length) continue;
    const cells = rows.map(row => keys.map(key => valueText(row[key])));
    const widths = keys.map((key, i) => Math.max(key.length, ...cells.map(row => row[i].length)));
    lines.push('', `${name}:`);
    lines.push(keys.map((key, i) => padR(key, widths[i])).join('   '));
    lines.push(widths.map(width => '─'.repeat(width)).join('───'));
    for (const row of cells) {
      lines.push(row.map((cell, i) => padR(cell, widths[i])).join('   '));
    }
  }

  return lines.join('\n');
}

// ── ivreg2 / xtivreg2 ─────────────────────────────────────────────────────────
// ivreg2's display (ivreg2 4.1.12, its DispMain / DispSFirst / DispFirst / DispFFirst
// layouts): the supplementary tables (rf, first, sfirst), the first-stage summary,
// then the title, the variance subtitles, the kernel and cluster lines, the two-column
// fit statistics, the coefficient table, the identification and overidentification
// tests and the variable lists. Numbers come from the block's `ivreg2` fields.
function ivCol(line, col, text) {
  // place `text` starting at 1-based column `col`
  const s = line.length < col - 1 ? line + ' '.repeat(col - 1 - line.length) : line;
  return s + text;
}
function ivNum(x) { return x == null ? '.' : String(x); }
// reghdfe's "Absorbed degrees of freedom" table (ivreghdfe prints it under ivreg2's
// output): one row per absorbed variable, categories - redundant = coefficients, `*`
// for a variable nested in a cluster variable, `?` for an inexact redundant count, and
// the footnotes those marks call for. `t` = {rows: [{name, categories, redundant,
// coefs, mark}], notes: [...]}. Kept apart so reghdfe's own block can draw it too.
export function formatAbsorbedDofTable(t) {
  const rows = t && Array.isArray(t.rows) ? t.rows : [];
  if (!rows.length) return [];
  const nameW = Math.max(11, ...rows.map(r => String(r.name).length)) + 1;
  const num = (x, w) => padL(x == null ? '.' : String(Math.round(Number(x))), w);
  const out = ['', 'Absorbed degrees of freedom:', '-'.repeat(nameW + 41) + '+',
               padL('Absorbed FE', nameW) + ' | Categories  - Redundant  = Num. Coefs |',
               '-'.repeat(nameW + 1) + '+' + '-'.repeat(39) + '|'];
  for (const r of rows) {
    const mark = r.mark === '*' || r.mark === '?' ? r.mark : ' ';
    out.push(padL(String(r.name), nameW) + ' |' + num(r.categories, 10) + num(r.redundant, 12) +
             num(r.coefs, 12) + '    ' + mark + '|');
  }
  out.push('-'.repeat(nameW + 41) + '+');
  for (const n of Array.isArray(t.notes) ? t.notes : []) out.push(String(n));
  return out;
}
// a base or omitted term carries b = se = 0 (its e(b) / e(V) values) and `omitted`;
// the table draws it as `(omitted)`
function ivDrawnRows(ct) {
  return Array.isArray(ct) ? ct.map(r => (r && r.omitted === true ? { ...r, b: null, se: null } : r)) : ct;
}
function ivVcvLines(iv, withObs) {
  const out = [];
  if (iv.hac_v) out.push('', iv.hac_v);
  if (iv.hac_v2) out.push(iv.hac_v2);
  if (withObs) out.push(ivCol('Number of obs = ', 31, fmtFixed(iv.N, 0, 8)));
  if (iv.kernel) {
    out.push(`  kernel=${iv.kernel}; bandwidth=${stataGeneral(iv.bw, 9)}`);
    if (iv.bwchoice) out.push(`  ${iv.bwchoice}`);
    out.push(`  time variable (t):  ${iv.tvar}`);
    if (iv.ivar) out.push(`  group variable (i): ${iv.ivar}`);
  }
  return out;
}
function ivClusterLines(iv) {
  const out = [];
  const cl = Array.isArray(iv.clusters) ? iv.clusters : [];
  if (cl.length) out.push(ivCol(`Number of clusters (${cl[0].var}) = `, 33, fmtFixed(cl[0].n, 0, 6)));
  if (cl.length > 1) out.push(ivCol(`Number of clusters (${cl[1].var}) = `, 33, fmtFixed(cl[1].n, 0, 6)));
  return out;
}
function ivTestLines(label, stat, df, p, statCol = 71, width = 8, dec = 3) {
  return [ivCol(label, statCol, fmtFixed(stat, dec, width)),
          ivCol(ivCol('', 52, `Chi-sq(${ivNum(df)}) P-val =  `), 73, fmtFixed(p, 4, 6))];
}
function ivList(label, names, col = 23) {
  // the name list after its label from column `col`, wrapped at 78 characters
  if (!Array.isArray(names) || !names.length) return [];
  const out = [];
  let line = padR(label, col - 1);
  let used = 0;
  for (const n of names) {
    if (used && line.length + 1 + n.length > 78) {
      out.push(line);
      line = ' '.repeat(col - 1);
      used = 0;
    }
    line += (used ? ' ' : '') + n;
    used += 1;
  }
  out.push(line);
  return out;
}
// ivreg2's first-stage summary below the first-stage table (first / ffirst / sfirst):
// the Stock-Yogo values for one endogenous regressor, the underidentification and weak
// identification tests, the Stock-Yogo values for (K1, L1), the weak-instrument-robust
// tests and the counts
function ivFfirstSummary(iv, ff, rtype) {
  const out = [];
  const robustish = iv.robust || iv.has_kernel;
  const left = (x, dec, w) => (x == null || !Number.isFinite(Number(x)) ? '.' : Number(x).toFixed(dec)).padEnd(w);
  const syLines = (rows) => {
    rows.forEach(r => out.push(ivCol(ivCol('', 36, r.label), 67, fmtFixed(r.cv, 2, 6))));
    if (iv.model === 'liml' && iv.fuller > 0) out.push('NB: Critical values based on Fuller parameter=1');
  };
  const src = 'Source: Stock-Yogo (2005).  Reproduced by permission.';
  out.push('Stock-Yogo weak ID F test critical values for single endogenous regressor:');
  syLines(ff.stock_yogo_1);
  if (!ff.stock_yogo_1.length) {
    out.push(ivCol('', 64, '<not available>'));
  } else {
    out.push(src, iv.model === 'iv' && !robustish ? 'NB: Critical values are for Sanderson-Windmeijer F statistic.'
                                                  : 'NB: Critical values are for i.i.d. errors only.', '');
  }
  if (ff.iddf == null || ff.iddf !== ff.SWFdf1)
    out.push('Warning: Error in calculating first-stage id statistics above;',
             `         dof of SW statistics is ${ivNum(ff.SWFdf1)}, should be L-(K-1)=${ff.iddf == null ? '' : ivNum(ff.iddf)}.`);
  out.push('Underidentification test',
           'Ho: matrix of reduced form coefficients has rank=K1-1 (underidentified)',
           'Ha: matrix has rank=K1 (identified)');
  let l = ivCol(robustish ? 'Kleibergen-Paap rk LM statistic' : 'Anderson canon. corr. LM statistic', 42,
                `Chi-sq(${ivNum(ff.iddf)})=${left(ff.idstat, 2, 7)}`);
  out.push(ivCol(l, 61, `P-val=${fmtFixed(ff.idp, 4, 6)}`), '');
  out.push('Weak identification test', 'Ho: equation is weakly identified',
           ivCol('Cragg-Donald Wald F statistic', 65, fmtFixed(ff.cdf, 2, 8)));
  if (robustish) out.push(ivCol('Kleibergen-Paap Wald rk F statistic', 65, fmtFixed(ff.rkf, 2, 8)));
  out.push('', `Stock-Yogo weak ID test critical values for K1=${ivNum(ff.endog_ct)} and L1=${ivNum(ff.exexog_ct)}:`);
  syLines(ff.stock_yogo_k);
  if (!ff.stock_yogo_k.length) {
    out.push(ivCol('', 64, '<not available>'));
  } else {
    out.push(src);
    if (robustish) out.push('NB: Critical values are for Cragg-Donald F statistic and i.i.d. errors.');
  }
  out.push('', 'Weak-instrument-robust inference',
           'Tests of joint significance of endogenous regressors B1 in main equation',
           'Ho: B1=0 and orthogonality conditions are valid');
  const ar = (label, head, stat, p) =>
    out.push(ivCol(ivCol(ivCol(label, 36, head), 49, fmtFixed(stat, 2, 7)), 61, `P-val=${fmtFixed(p, 4, 6)}`));
  ar('Anderson-Rubin Wald test', `F(${ivNum(ff.ardf)},${ivNum(ff.ardf_r)})=`, ff.arf, ff.arfp);
  ar('Anderson-Rubin Wald test', `Chi-sq(${ivNum(ff.ardf)})=`, ff.archi2, ff.archi2p);
  ar('Stock-Wright LM S statistic', `Chi-sq(${ivNum(ff.sstatdf)})=`, ff.sstat, ff.sstatp);
  out.push('');
  if (rtype)
    out.push('NB: Underidentification, weak identification and weak-identification-robust',
             `    test statistics ${rtype}`, '');
  const cl = Array.isArray(iv.clusters) ? iv.clusters : [];
  if (cl.length === 1) out.push(`Number of clusters             N_clust  = ${fmtFixed(cl[0].n, 0, 10)}`);
  if (cl.length > 1)
    out.push(`Number of clusters (1)         N_clust1 = ${fmtFixed(cl[0].n, 0, 10)}`,
             `Number of clusters (2)         N_clust2 = ${fmtFixed(cl[1].n, 0, 10)}`);
  out.push(`Number of observations               N  = ${fmtFixed(ff.N, 0, 10)}`,
           `Number of regressors                 K  = ${fmtFixed(ff.rankxx, 0, 10)}`,
           `Number of endogenous regressors      K1 = ${fmtFixed(ff.endog_ct, 0, 10)}`,
           `Number of instruments                L  = ${fmtFixed(ff.rankzz, 0, 10)}`,
           `Number of excluded instruments       L1 = ${fmtFixed(ff.ardf, 0, 10)}`);
  if (ff.partial_ct != null)
    out.push(`Number of partialled-out regressors/IVs = ${fmtFixed(ff.partial_ct, 0, 10)}`,
             'NB: K & L do not included partialled-out variables');
  return out;
}
function formatIvreg2Block(block) {
  const iv = block.ivreg2;
  const level = typeof block.level === 'number' ? block.level : undefined;
  const out = [];
  const hline = n => '─'.repeat(n);
  // ivreghdfe, absorb() keepsingletons: reghdfe's warning, printed as it reads the option
  if (iv.singleton_warning === true)
    out.push('WARNING: Singleton observations not dropped; statistical significance is biased (link)');
  // a weighted fit first notes the sum of the weights (ivreg2's %14.4e)
  if (typeof iv.sum_w === 'number') {
    const e = iv.sum_w.toExponential(4).replace(/e([+-])(\d)$/, 'e$10$2');
    out.push(`(sum of wgt is ${padL(e, 14)})`);
  }
  // the duplicate and collinearity warnings ivreg2 prints before its output
  {
    const xtLines = [];
    if (iv.xt && typeof iv.xt === 'object') {
      // xtivreg2's own header above ivreg2's display
      const xh = iv.xt.model === 'fd' ? 'FIRST DIFFERENCES ESTIMATION' : 'FIXED EFFECTS ESTIMATION';
      xtLines.push('', xh, hline(xh.length));
      let l = `Number of groups = ${padL(stataGeneral(iv.xt.N_g, 9), 9)}`;
      l = ivCol(ivCol(ivCol(l, 49, 'Obs per group: min'), 68, '='), 70, padL(stataGeneral(iv.xt.g_min, 9), 9));
      xtLines.push(l);
      xtLines.push(ivCol(ivCol(ivCol('', 64, 'avg'), 68, '='), 70, fmtFixed(iv.xt.g_avg, 1, 9)));
      xtLines.push(ivCol(ivCol(ivCol('', 64, 'max'), 68, '='), 70, padL(stataGeneral(iv.xt.g_max, 9), 9)));
    }
    const l0 = iv.lists || {};
    // xtivreg2, fe: the singleton panels it leaves out
    if (iv.xt && iv.xt.singleton > 0)
      out.push(`Warning - singleton groups detected.  ${iv.xt.singleton} observation(s) not used.`);
    if (Array.isArray(l0.dups) && l0.dups.length)
      out.push('Warning - duplicate variables detected', ...ivList('Duplicates:', l0.dups, 21));
    if (Array.isArray(l0.ecollin) && l0.ecollin.length)
      out.push('Warning - endogenous variable(s) collinear with instruments',
               ...ivList('Vars now exogenous:', l0.ecollin, 21));
    if (Array.isArray(l0.collin) && l0.collin.length)
      out.push('Warning - collinearities detected', ...ivList('Vars dropped:', l0.collin, 21));
    // (the estimation's warnings come first, then xtivreg2's header)
    if (xtLines.length) out.push(...xtLines);
    // ivreghdfe: reghdfe's note on partialling out the absorbed effects
    if (iv.absorbed && typeof iv.absorbed.iterations === 'number')
      out.push(`(MWFE estimator converged in ${iv.absorbed.iterations} iterations)`);
  }
  // ivreghdfe's nooutput: the notes and warnings above are printed as the fit runs; the
  // display itself is not
  if (iv.nooutput === true) return out.join('\n');
  let firstTitle = false;
  for (const t of Array.isArray(iv.pre) ? iv.pre : []) {
    out.push('');
    if (t.kind === 'first') {
      if (!firstTitle) out.push('First-stage regressions', hline(23), '');
      firstTitle = true;
    } else if (t.kind === 'rf') {
      out.push(`Reduced-form regression: ${t.depvar}`, hline(t.depvar.length + 25));
    } else {
      out.push('System of first-stage/reduced-form regressions:', hline(47));
    }
    if (t.kind !== 'first') out.push(...ivVcvLines(iv, true), ...ivClusterLines(iv), '');
    out.push(formatOneTable({
      estimator: 'ereturn_display', depvar: t.kind === 'sfirst' ? '' : t.depvar,
      coeftable: ivDrawnRows(t.coeftable), df_r: t.df_r, level, noheader: true,
    }));
    if (t.kind === 'first') {
      out.push('F test of excluded instruments:',
        `  F(${fmtFixed(t.df, 0, 3)},${fmtFixed(t.dfr, 0, 6)}) = ${fmtFixed(t.F, 2, 8)}`,
        `  Prob > F      = ${fmtFixed(t.pvalue, 4, 8)}`,
        'Sanderson-Windmeijer multivariate F test of excluded instruments:',
        `  F(${fmtFixed(t.SWFdf1, 0, 3)},${fmtFixed(t.SWFdf2, 0, 6)}) = ${fmtFixed(t.SWF, 2, 8)}`,
        `  Prob > F      = ${fmtFixed(t.SWFp, 4, 8)}`, '');
    }
  }
  if (iv.ffirst && iv.ffirst.missing) {
    out.push('', 'Unable to display summary of first-stage estimates; macro e(first) is missing');
  }
  if (iv.ffirst && Array.isArray(iv.ffirst.rows)) {
    const ff = iv.ffirst;
    out.push('', '', 'Summary results for first-stage regressions', hline(43), '');
    out.push(ivCol(ivCol('', 44, '(Underid)'), 65, '(Weak id)'));
    let h = 'Variable     |';
    h = ivCol(h, 16, `F(${fmtFixed(ff.df, 0, 3)},${fmtFixed(ff.df_r, 0, 6)})  P-val`);
    h = ivCol(h, 37, '|');
    h = ivCol(h, 39, `SW Chi-sq(${fmtFixed(ff.SWFdf1, 0, 3)}) P-val`);
    h = ivCol(h, 60, '|');
    h = ivCol(h, 62, `SW F(${fmtFixed(ff.SWFdf1, 0, 3)},${fmtFixed(ff.SWFdf2, 0, 6)})`);
    out.push(h);
    for (const r of ff.rows) {
      let l = padR(String(r.var).slice(0, 12), 12);
      l = ivCol(l, 14, '|');
      l = ivCol(l, 18, fmtFixed(r.F, 2, 8));
      l = ivCol(l, 28, fmtFixed(r.pvalue, 4, 8));
      l = ivCol(l, 37, '|');
      l = ivCol(l, 42, fmtFixed(r.SWchi2, 2, 8));
      l = ivCol(l, 51, fmtFixed(r.SWchi2p, 4, 8));
      l = ivCol(l, 60, '|');
      l = ivCol(l, 65, fmtFixed(r.SWF, 2, 8));
      out.push(l);
    }
    out.push('');
    const cl = Array.isArray(iv.clusters) && iv.clusters.length;
    const rtype = cl ? 'cluster-robust'
      : iv.robust ? (iv.has_kernel ? 'heteroskedasticity and autocorrelation-robust' : 'heteroskedasticity-robust')
      : iv.has_kernel ? 'autocorrelation-robust' : '';
    if (rtype) out.push(`NB: first-stage test statistics ${rtype}`, '');
    if (Array.isArray(ff.stock_yogo_1)) out.push(...ivFfirstSummary(iv, ff, rtype));
  }
  // DispMain's header (ivreghdfe's noheader leaves it out, its blank lines included)
  const cl = Array.isArray(iv.clusters) ? iv.clusters : [];
  if (iv.noheader !== true) {
  out.push('');
  if (iv.title) out.push(iv.title, hline(iv.title.length));
  if (iv.subtitle) out.push(iv.subtitle);
  if (iv.model === 'liml' || iv.model === 'kclass') out.push(`k               =${fmtFixed(iv.kclass, 5, 7)}`);
  if (iv.model === 'liml') out.push(`lambda          =${fmtFixed(iv.lambda, 5, 7)}`);
  if (iv.fuller > 0) out.push(`Fuller parameter=${String(Math.round(iv.fuller)).padEnd(5)}`);
  if (iv.hac_b) out.push('', iv.hac_b);
  if (iv.hac_v) out.push(iv.hac_v);
  if (iv.hac_v2) out.push(iv.hac_v2);
  out.push(...ivVcvLines({ ...iv, hac_v: '', hac_v2: '' }, false), '');
  const clLine = c => ivCol(`Number of clusters (${c.var}) = `, 33, fmtFixed(c.n, 0, 6));
  out.push(ivCol(cl.length ? clLine(cl[0]) : '', 55, `Number of obs = ${fmtFixed(iv.N, 0, 8)}`));
  const Fv = iv.F == null ? padL('.', 8) : iv.F < 99999 ? fmtFixed(iv.F, 2, 8) : padL(Number(iv.F).toExponential(2), 8);
  out.push(ivCol(cl.length > 1 ? clLine(cl[1]) : '', 55,
    `F(${fmtFixed(iv.Fdf1, 0, 3)},${fmtFixed(iv.Fdf2, 0, 6)}) = ${Fv}`));
  out.push(ivCol('', 55, `Prob > F      = ${fmtFixed(iv.Fp, 4, 8)}`));
  out.push(ivCol(`Total (centered) SS     = ${padL(stataGeneral(iv.yyc, 12), 12)}`, 55,
    `Centered R2   = ${fmtFixed(iv.r2c, 4, 8)}`));
  out.push(ivCol(`Total (uncentered) SS   = ${padL(stataGeneral(iv.yy, 12), 12)}`, 55,
    `Uncentered R2 = ${fmtFixed(iv.r2u, 4, 8)}`));
  out.push(ivCol(`Residual SS             = ${padL(stataGeneral(iv.rss, 12), 12)}`, 55,
    `Root MSE      = ${stataGd(iv.rmse, 8, 4)}`));  // ivreg2's %8.4g
  out.push('');
  }
  // a robust or cluster-robust variance is named above the std. err. column
  // (ivreg2's table: "Robust", bank 6e1240e2 `ivreghdfe ... cluster(rep78)`)
  const robustBanner = (iv.robust || (Array.isArray(iv.clusters) && iv.clusters.length > 0))
    ? { vcetype: 'Robust', vcetype_banner: true } : {};
  // ivreghdfe's table options: noomitted leaves omitted terms out; eform(label) shows
  // exp(b), exp(b)*se and the exponentiated interval under `label`
  let drawn = ivDrawnRows(block.coeftable);
  if (iv.noomitted === true) drawn = drawn.filter(r => !(r && r.omitted === true));
  const eformLabel = typeof iv.eform === 'string' && iv.eform ? iv.eform : '';
  if (eformLabel) {
    // a value past double range is missing (`.`), as Stata shows it
    const fin = x => (typeof x === 'number' && Number.isFinite(x) ? x : null);
    const ex = x => (typeof x === 'number' && Number.isFinite(x) ? fin(Math.exp(x)) : x);
    drawn = drawn.map(r => (r && typeof r.b === 'number' && Number.isFinite(r.b)
      ? { ...r, b: ex(r.b), se: typeof r.se === 'number' ? fin(Math.exp(r.b) * r.se) : r.se,
          ci_lo: ex(r.ci_lo), ci_hi: ex(r.ci_hi) }
      : r));
  }
  let tableText = formatOneTable({ ...block, ...robustBanner, coeftable: drawn, noheader: true,
                                   ...(eformLabel ? { eform_label: eformLabel } : {}) });
  // ivreghdfe's plus: the table is left open at the bottom (its last rule a ┼ junction)
  if (iv.plus === true) {
    const tl = tableText.split('\n');
    for (let i = tl.length - 1; i >= 0; i--) {
      if (tl[i].includes('┴')) { tl[i] = tl[i].replace('┴', '┼'); break; }
    }
    tableText = tl.join('\n');
  }
  out.push(tableText);
  // ivreghdfe's nofooter: neither the test footer nor the variable lists (nor reghdfe's
  // absorbed-dof table, which ivreghdfe prints within the second footer)
  if (iv.nofooter === true) return out.join('\n');
  // the identification and overidentification tests (not for a plain OLS fit with
  // no overidentifying restriction)
  const lists = iv.lists || {};
  const rule = hline(78);
  if (!(iv.model === 'ols' && (iv.j === 0 || iv.j == null))) {
    const robustish = iv.robust || iv.has_kernel;
    if (iv.endog_ct > 0 && iv.idstat !== undefined) {
      out.push(...ivTestLines(robustish ? 'Underidentification test (Kleibergen-Paap rk LM statistic):'
                                        : 'Underidentification test (Anderson canon. corr. LM statistic):',
                              iv.idstat, iv.iddf, iv.idp));
      if (Array.isArray(iv.redlist) && iv.redlist.length) {
        out.push('-redundant- option:');
        out.push(...ivTestLines('IV redundancy test (LM test of redundancy of specified instruments):',
                                iv.redstat, iv.reddf, iv.redp));
        out.push(...ivList('Instruments tested:', iv.redlist));
      }
      out.push(rule);
      out.push(ivCol('Weak identification test (Cragg-Donald Wald F statistic):', 71, fmtFixed(iv.cdf, 3, 8)));
      if (robustish)
        out.push(ivCol('                         (Kleibergen-Paap rk Wald F statistic):', 71,
                       fmtFixed(iv.widstat, 3, 8)));
      // the Stock-Yogo critical values (ivreg2's Disp_cdsy, col1 42 / col2 73)
      if (Array.isArray(iv.stock_yogo)) {
        const head = 'Stock-Yogo weak ID test critical values:';
        if (!iv.stock_yogo.length) {
          out.push(ivCol(head, 64, '<not available>'));
        } else {
          iv.stock_yogo.forEach((r, i) =>
            out.push(ivCol(ivCol(i === 0 ? head : '', 42, r.label), 73, fmtFixed(r.cv, 2, 6))));
          if (iv.model === 'liml' && iv.fuller > 0) out.push('NB: Critical values based on Fuller parameter=1');
          out.push('Source: Stock-Yogo (2005).  Reproduced by permission.');
          if (robustish) out.push('NB: Critical values are for Cragg-Donald F statistic and i.i.d. errors.');
        }
      }
      out.push(rule);
    }
    if (iv.j != null) {
      const hj = iv.robust ? 'Hansen J statistic' : 'Sargan statistic';
      const what = iv.endog_ct > 0 ? ' (overidentification test of all instruments):'
                                   : ' (Lagrange multiplier test of excluded instruments):';
      out.push(ivCol(hj + what, 71, fmtFixed(iv.j, 3, 8)));
      out.push(iv.jdf ? ivCol(ivCol('', 52, `Chi-sq(${ivNum(iv.jdf)}) P-val =  `), 73, fmtFixed(iv.jp, 4, 6))
                      : ivCol('', 50, '(equation exactly identified)'));
      if (iv.cstat != null && iv.cstat > 0) {
        out.push('-orthog- option:');
        out.push(...ivTestLines(iv.robust ? 'Hansen J statistic (eqn. excluding suspect orthog. conditions): '
                                          : 'Sargan statistic (eqn. excluding suspect orthogonality conditions):',
                                iv.j - iv.cstat, iv.jdf - iv.cstatdf, iv.cjp));
        out.push(...ivTestLines('C statistic (exogeneity/orthogonality of suspect instruments): ',
                                iv.cstat, iv.cstatdf, iv.cstatp));
        out.push(...ivList('Instruments tested:', iv.clist));
      } else if (iv.cstat === 0) {
        out.push('', 'Collinearity/identification problems in eqn. excl. suspect orthog. conditions:',
                 '  C statistic not calculated for -orthog- option');
      }
    } else {
      out.push('Warning: estimated covariance matrix of moment conditions not of full rank.',
               '         overidentification statistic not reported, and standard errors and',
               '         model tests should be interpreted with caution.', 'Possible causes:');
      if (iv.nocollin) out.push('         collinearities in regressors or instruments (with -nocollin- option)');
      if (cl.length) out.push('         number of clusters insufficient to calculate robust covariance matrix');
      if (iv.has_kernel) out.push('         covariance matrix of moment conditions not positive definite',
                                  '         covariance matrix uses too many lags');
      out.push('         singleton dummy variable (dummy with one 1 and N-1 0s or vice versa)',
               'partial option may address problem.');
    }
    if (iv.estat != null && iv.estat > 0) {
      out.push('-endog- option:');
      out.push(...ivTestLines('Endogeneity test of endogenous regressors: ', iv.estat, iv.estatdf, iv.estatp));
      out.push(...ivList('Regressors tested:', iv.elist));
    } else if (iv.estat === 0) {
      out.push('', 'Collinearity/identification problems in restricted equation:',
               '  Endogeneity test statistic not calculated for -endog- option');
    }
    out.push(rule);
    if (iv.arubin != null) {
      out.push(ivCol(iv.endog_ct > 0 ? 'Anderson-Rubin statistic (overidentification test of all instruments):'
                                     : 'Anderson-Rubin statistic (LR test of excluded instruments):',
                     72, fmtFixed(iv.arubin, 3, 7)));
      out.push(iv.arubindf ? ivCol(ivCol('', 52, `Chi-sq(${ivNum(iv.arubindf)}) P-val =  `), 73, fmtFixed(iv.arubinp, 4, 6))
                           : ivCol('', 50, '(equation exactly identified)'));
      out.push(rule);
    }
  }
  out.push(...ivList('Instrumented:', lists.instd), ...ivList('Included instruments:', lists.inexog),
           ...ivList('Excluded instruments:', lists.exexog), ...ivList('Partialled-out:', lists.partial));
  if (Array.isArray(lists.partial) && lists.partial.length) {
    // ivreghdfe's nopartialsmall: the adjustments leave the partialled-out count out of K
    if (iv.nopartialsmall === true)
      out.push(ivCol('', 23, 'nb: total SS, model F and R2s are after partialling-out;'),
               ivCol('', 23, '    any small-sample adjustments do not include'),
               ivCol('', 23, '    partialled-out variables in regressor count K'));
    else
      out.push(ivCol('', 23, 'nb: total SS, model F and R2s are after partialling-out;'),
               ivCol('', 23, '    any small-sample adjustments include partialled-out'),
               ivCol('', 23, '    variables in regressor count K'));
  }
  out.push(...ivList('Duplicates:', lists.dups), ...ivList('Dropped collinear:', lists.collin),
           ...ivList('Reclassified as exog:', lists.ecollin), rule);
  // ivreghdfe with absorb(): reghdfe's table of the absorbed degrees of freedom
  if (iv.absorbed) out.push(...formatAbsorbedDofTable(iv.absorbed));
  return out.join('\n');
}

// Stata's %w.dg (d > 0): about d significant digits, the integer part kept whole
// while it fits ([U] 12.5.1: 31415.9265 in %9.4g is 31416)
function stataGd(x, w, d) {
  if (x == null || !Number.isFinite(Number(x))) return padL('.', w);
  const v = Number(x);
  if (v === 0) return padL('0', w);
  let s;
  if (Math.abs(v) >= Math.pow(10, d)) {
    s = String(Math.round(v));
    if (s.length > w) s = v.toExponential(Math.max(0, d - 1)).replace(/e([+-])(\d)$/, 'e$10$2');
  } else {
    s = String(Number(v.toPrecision(d)));
    if (/e/.test(s)) s = v.toExponential(Math.max(0, d - 1)).replace(/e([+-])(\d)$/, 'e$10$2');
    s = s.replace(/^(-?)0\./, '$1.');
  }
  return padL(s, w);
}
// a number as `display` prints an unformatted expression
function stataPlain(x) {
  return x == null || !Number.isFinite(Number(x)) ? '.' : stataGeneral(x, 10);
}
// SMCL {p 0 12 2}: words wrapped at 78 columns, continuation lines indented 12
function xtivPara(first, words) {
  const out = [];
  let line = first;
  let has = false;
  for (const w of words) {
    if (has && line.length + 1 + w.length > 78) {
      out.push(line);
      line = ' '.repeat(12) + w;
      continue;
    }
    line += (has ? ' ' : '') + w;
    has = true;
  }
  out.push(line);
  return out;
}

/**
 * xtivreg (official): the layout of xtivreg's DispFE / DispBE / DispRE / DispFD and
 * DispI, every number from the fit's `xtivreg` fields:
 *   <title>                                         Number of obs     =        336
 *   Group variable: sid                             Number of groups  =         48
 *
 *   R-squared:                                      Obs per group:
 *        Within  = 0.0015                                         min =          7
 *        ...
 *                                                   Wald chi2(2)      =       0.87
 *   corr(u_i, X) = 0 (assumed)                      Prob > chi2       =     0.6480
 * then the coefficient table (fe/re/fd: sigma_u, sigma_e and rho below it), fe's F test
 * that all u_i = 0, and the Endogenous/Exogenous lines; the first-stage regressions
 * (first) above all of it.
 */
function formatXtivregBlock(block) {
  const xt = block.xtivreg;
  const out = [];
  const level = typeof block.level === 'number' ? block.level : undefined;
  const rowR = (left, label, valCol, val) => ivCol(ivCol(ivCol(left, 49, label), 67, '='), valCol, val);
  for (const w of Array.isArray(xt.warnings) ? xt.warnings : []) out.push(w);
  // the first-stage regressions
  for (const f of Array.isArray(xt.first) ? xt.first : []) {
    out.push('', f.title || '');
    if (f.block && typeof f.block === 'object') {
      out.push(formatEstimation(f.block));
      continue;
    }
    const g = f.g2sls;
    if (!g) continue;
    out.push(ivCol(ivCol(ivCol('', 50, 'Number of obs'), 67, '='), 69, fmtFixed(g.N, 0, 10, true)));
    if (g.F != null) {
      out.push(ivCol(ivCol(ivCol('', 50, `F(${stataPlain(g.F_df1)},${stataPlain(g.F_df2)})`), 67, '='), 70,
                     fmtFixed(g.F, 2, 9)));
      out.push(ivCol(ivCol(ivCol('', 49, 'Prob > F'), 67, '='), 73, fmtFixed(g.F_p, 4, 6)), '');
    } else {
      out.push(ivCol(ivCol(ivCol('', 50, `Wald chi(${stataPlain(g.chi2_df)})`), 67, '='), 71,
                     stataGd(g.chi2, 8, 2)));
      out.push(ivCol(ivCol(ivCol('', 50, 'Prob > chi2'), 67, '='), 73, fmtFixed(g.chi2_p, 4, 6)), '');
    }
    out.push(xtivTable({ depvar: g.depvar, coeftable: g.coeftable, df_r: g.df_r, level,
                         vcetype: g.vcetype, clustvar: g.clustvar, N_clust: g.N_clust,
                         diopts: block.diopts }, false));
  }
  // the header
  const m = xt.model;
  out.push('');
  const gv = 'Group variable: ' + String(xt.ivar || '').slice(0, 12);
  if (m === 'fd') {
    out.push(xt.title);
    out.push(rowR(gv, 'Number of obs', 69, fmtFixed(xt.N, 0, 10, true)));
    out.push(rowR('Time variable: ' + String(xt.tvar || '').slice(0, 12), 'Number of groups', 69,
                  fmtFixed(xt.N_g, 0, 10, true)), '');
  } else {
    out.push(rowR(xt.title, 'Number of obs', 69, fmtFixed(xt.N, 0, 10, true)));
    out.push(rowR(gv, 'Number of groups', 69, fmtFixed(xt.N_g, 0, 10, true)), '');
  }
  out.push(ivCol('R-squared:', 49, 'Obs per group:'));
  const rr = (lab, r2, stat, val) =>
    ivCol(ivCol(ivCol(`     ${lab} = ${fmtFixed(r2, 4, 6)}`, 63, stat), 67, '='), 69, val);
  out.push(rr('Within ', xt.r2_w, 'min', fmtFixed(xt.g_min, 0, 10, true)));
  out.push(rr('Between', xt.r2_b, 'avg', fmtFixed(xt.g_avg, 1, 10, true)));
  out.push(rr('Overall', xt.r2_o, 'max', fmtFixed(xt.g_max, 0, 10, true)), '');
  // the model test
  const robust = !!xt.vcetype;
  const hasDfr = xt.df_r != null;
  const vcol = m === 'fe' ? 69 : 70;
  let leftLine;
  if (m === 'fe' || m === 'fd') leftLine = `corr(u_i, Xb) = ${fmtFixed(xt.corr, 4, 6)}`;
  else if (m === 'be') leftLine = `sd(u_i + avg(e_i.)) = ${padR(stataGeneral(xt.rmse, 9), 9)}`;
  else leftLine = 'corr(u_i, X) = 0' + (robust || !xt.small ? ' (assumed)' : '');
  const pLine = (label, p) => ivCol(ivCol(ivCol(leftLine, 49, label), 67, '='), 73, fmtFixed(p, 4, 6));
  if (robust) {
    out.push('');
    if (hasDfr) {
      out.push(ivCol(ivCol(ivCol('', 49, `F(${fmtFixed(xt.df_m, 0, 4)},${fmtFixed(xt.df_r, 0, 7)})`), 67, '='),
                     vcol, fmtFixed(Math.abs(xt.F), 2, 9)));
      out.push(pLine('Prob > F', xt.p_shown));
    } else {
      const df = m === 'fe' ? xt.df_b : xt.df_m;
      out.push(ivCol(ivCol(ivCol('', 49, `Wald chi2(${stataPlain(df)})`), 67, '='), 70,
                     fmtFixed(Math.abs(xt.chi2), 2, 9)));
      out.push(pLine('Prob > chi2', xt.p_shown));
    }
    if (m === 'fe' || m === 'be' || m === 'fd') out.push('');
  } else if (m === 'fe') {
    if (!xt.small) {
      out.push(ivCol(ivCol(ivCol('', 49, `Wald chi2(${stataPlain(xt.df_b)})`), 67, '='), 70, fmtFixed(xt.chi2, 2, 9)));
      out.push(pLine('Prob > chi2', xt.p_shown), '');
    } else {
      out.push(ivCol(ivCol(ivCol('', 49, `F(${stataPlain(xt.df_m)},${stataPlain(xt.df_r)})`), 67, '='), 69,
                     fmtFixed(xt.F, 2, 9)));
      out.push(pLine('Prob > F', xt.p_shown), '');
    }
  } else if (m === 'be' || m === 'fd') {
    const d1 = m === 'be' ? xt.df_m : xt.df_b;
    if (xt.small) {
      out.push(ivCol(ivCol(ivCol('', 49, `F(${stataPlain(d1)},${stataPlain(xt.df_rz)})`), 67, '='), 70,
                     fmtFixed(xt.F, 2, 9)));
      out.push(pLine('Prob > F', xt.p_shown), '');
    } else {
      out.push(ivCol(ivCol(ivCol('', 49, `Wald chi2(${stataPlain(d1)})`), 67, '='), 70, fmtFixed(xt.chi2, 2, 9)));
      out.push(pLine('Prob > chi2', xt.p_shown), '');
    }
  } else if (xt.small) {
    out.push(ivCol(ivCol(ivCol('', 49, `F(${stataPlain(xt.df_m)},${stataPlain(xt.df_r)})`), 67, '='), 70,
                   fmtFixed(xt.F, 2, 9)));
    out.push(pLine('Prob > F', xt.p_shown));
  } else {
    out.push(ivCol(ivCol(ivCol('', 49, `Wald chi2(${stataPlain(xt.df_m)})`), 67, '='), 70, fmtFixed(xt.chi2, 2, 9)));
    out.push(pLine('Prob > chi2', xt.p_shown));
  }
  if (m === 'g2sls' || m === 'ec2sls') {
    if (xt.theta_shown) {
      if (xt.Tcon) out.push(ivCol('theta', 14, '= ' + stataPlain(xt.theta)));
      else out.push('', '─'.repeat(19) + ' theta ' + '─'.repeat(20),
                    '  min      5%       median        95%      max',
                    fmtFixed(xt.thta_min, 4, 6) + fmtFixed(xt.thta_5, 4, 9) + fmtFixed(xt.thta_50, 4, 11) +
                    fmtFixed(xt.thta_95, 4, 11) + fmtFixed(xt.thta_max, 4, 9));
    }
    out.push('');
  }
  // the table: fe/re/fd add sigma_u, sigma_e and rho below a `+` rule
  const plus = m !== 'be';
  out.push(xtivTable({ depvar: block.depvar, coeftable: block.coeftable, df_r: block.df_r, level,
                       vcetype: xt.vcetype, clustvar: xt.clustvar, N_clust: xt.N_clust,
                       diopts: block.diopts, coeftable_base: block.coeftable_base },
                     plus ? [['sigma_u', xt.sigma_u], ['sigma_e', xt.sigma_e], ['rho', xt.rho]] : null));
  if (m === 'fe' && !xt.cluster) {
    out.push(ivCol(ivCol(` F test that all u_i=0: F(${stataPlain(xt.df_a)},${stataPlain(xt.df_rz)})`, 34,
                         ' = ' + fmtFixed(xt.F_f, 2, 8)), 59, 'Prob > F    = ' + fmtFixed(xt.F_fp, 4, 6)));
    if (xt.lm) out.push(ivCol(ivCol(`LM test that all u_i=0: chi2(${stataPlain(xt.df_a)})`, 35, '= ' +
                                    fmtFixed(xt.lm_u, 2, 8)), 59, 'Prob > chi2 = ' + fmtFixed(xt.lm_up, 4, 6)));
    out.push('─'.repeat(78));
  }
  out.push(...xtivPara('Endogenous: ', Array.isArray(xt.endog) ? xt.endog : []));
  out.push(...xtivPara('Exogenous:  ', Array.isArray(xt.exog) ? xt.exog : []));
  return out.join('\n');
}
// xtivreg's coefficient table: `Robust` over the std. err. and the cluster note when
// the fit names a vcetype; `extra` rows (name, value) below a `+` rule
function xtivTable(t, extra) {
  // display options: baselevels / allbaselevels draw the factors' base levels (0 and
  // `(base)`), noomitted leaves the omitted terms out
  const dio = t.diopts && typeof t.diopts === 'object' ? t.diopts : {};
  let ct = (dio.baselevels || dio.allbaselevels) && Array.isArray(t.coeftable_base) ? t.coeftable_base : t.coeftable;
  ct = ivDrawnRows(ct).map(r => (r && r.base === true ? { ...r, b: 0, se: 0, constrained: true } : r));
  if (dio.noomitted) ct = ct.filter(r => !(r && r.omitted === true && r.base !== true));
  const txt = formatOneTable({
    estimator: 'ereturn_display', depvar: t.depvar, coeftable: ct, df_r: t.df_r,
    level: t.level, noheader: true, vcetype: t.vcetype || '', vcetype_banner: !!t.vcetype, diopts: dio,
  });
  const lines = txt.split('\n');
  const width = lines.length ? lines[lines.length - 1].length : 78;
  const pre = [];
  if (t.clustvar && t.N_clust != null)
    pre.push(padL(`(Std. err. adjusted for ${fmtFixed(t.N_clust, 0, 1, true).trim()} clusters in ${t.clustvar})`, width));
  if (extra && lines.length) {
    const last = lines.pop();
    const k = last.indexOf('┴');
    lines.push(last.replace('┴', '┼'));
    for (const [nm, v] of extra) {
      let l = padL(nm, k - 1) + ' │ ' + padL(stataGeneral(v, 10), 10);
      if (nm === 'rho') l += '   (fraction of variance due to u_i)';
      lines.push(l);
    }
    lines.push(last);
  }
  return [...pre, ...lines].join('\n');
}

function formatOneTable(block) {
  const {
    depvar, n_obs, coeftable, r2, r2_within, sigma2,
    vcov_type, n_clusters, absorbed, dof_resid,
    first_stage_F, kp_wald_F, hansen_j, hansen_j_p,
    // MI-081 / Contract B v1.8.0 model-fit scalars (all optional):
    adj_r2, F, p_F, rmse, mss, rss, df_m, df_r,          // OLS family
    df_b,                                                  // xtreg FE header numerator
    ll, ll_0, r2_pseudo, chi2, df_chi2, p_chi2,           // logit/probit / xtreg RE
    r2_between, r2_overall,                                // xtreg RE
  } = block;

  if (!coeftable || coeftable.length === 0) return '(no results)';

  // `ereturn display` (results/ereturn_commands.cpp runDisplay): e(b)'s columns in
  // e(b)'s order, an `eq:name` column shown as `name` under a line naming its
  // equation (StataBE 19.5 bank 88509ffa: `foreign      |` above mpg, weight, _cons).
  const eretDisplay = block.estimator === 'ereturn_display';
  // mi estimate keeps e(b_mi)'s order and equations the same way
  const miEst = block.estimator === 'mi_estimate';
  const eqOf = r => {
    const c = (eretDisplay || miEst) && typeof r.name === 'string' ? r.name.indexOf(':') : -1;
    return c > 0 ? r.name.slice(0, c) : null;
  };

  // Rename (intercept) → _cons (Stata convention)
  const renamedRows = coeftable.map(r => ({
    ...r,
    displayName: r.name === '(intercept)' ? '_cons'
      : eqOf(r) !== null ? r.name.slice(eqOf(r).length + 1)
      : (r.stub || r.name),  // BUG-397: value-label display rides on `stub`; `name` stays the e(b) colname
  }));

  // A14: Stata renders the intercept/_cons row LAST, but the engine emits it
  // FIRST. Display-layer-only reorder: stable move-intercept-to-end.
  const isIntercept = r => r.name === '(intercept)' || r.name === '_cons';
  const rows = (eretDisplay || miEst) ? renamedRows : [
    ...renamedRows.filter(r => !isIntercept(r)),
    ...renamedRows.filter(r => isIntercept(r)),
  ];

  // ── Format all cell values ──────────────────────────────────────────────────
  // proportion, percent: estimate, std. err. and limits in percent, %9.2f (bank cdcb1db2)
  const pct = block.estimator === 'proportion' && block.percent === true;
  const fPct = x => (x == null || !isFinite(x)) ? '' : (100 * x).toFixed(2);
  // `se_missing`: an estimate whose variance a generalized inverse dropped (an ML fit
  // that ended non-concave) prints `.` for se, test and interval; `no_test` keeps the
  // test cells of a transformed parameter blank (bank 2eb95e73: `weight | .0084858
  // .  .  .  .  .`, `corr(...) | -.9998783  .  .  .`).
  const dotSe = r => r.se_missing === true;
  const dotTest = r => r.se_missing === true && r.no_test !== true;
  // `diopts` (xtivreg's display options): cformat()/sformat()/pformat() text the
  // handler formatted (b_txt, se_txt, ci_lo_txt, ci_hi_txt, t_txt, p_txt), noci,
  // nopvalues, coeflegend, selegend
  const dio = block.diopts && typeof block.diopts === 'object' ? block.diopts : {};
  const txt = (r, k) => (typeof r[k + '_txt'] === 'string' ? r[k + '_txt'] : null);
  const fB   = rows.map(r => r.b  === null ? '(omitted)' : txt(r, 'b') ?? (pct ? fPct(r.b) : (fmtG(r.b)  ?? '')));
  const fSE  = rows.map(r => dotSe(r) ? '.' : r.se === null ? ''           : txt(r, 'se') ?? (pct ? fPct(r.se) : (fmtG(r.se) ?? '')));
  const fT   = rows.map(r => dotTest(r) ? '.' : r.t  === null ? ''           : txt(r, 't') ?? fmtT(r.t));
  const fPv  = rows.map(r => dotTest(r) ? '.' : r.p  === null ? ''           : txt(r, 'p') ?? fmtP(r.p));
  const fCLo = rows.map(r => dotSe(r) ? '.' : r.ci_lo === null ? '' : txt(r, 'ci_lo') ?? (pct ? fPct(r.ci_lo) : (fmtG(r.ci_lo) ?? '')));
  const fCHi = rows.map(r => dotSe(r) ? '.' : r.ci_hi === null ? '' : txt(r, 'ci_hi') ?? (pct ? fPct(r.ci_hi) : (fmtG(r.ci_hi) ?? '')));

  // ── Column widths = max(header, all formatted values) ──────────────────────
  const nameW = Math.max(
    depvar ? depvar.length : 0,
    ...rows.map(r => r.displayName.length),
    ...rows.map(r => (eqOf(r) || '').length),
    4
  );
  const bW   = Math.max(11, ...fB.map(s => s.length));   // "Coefficient"
  const seW  = Math.max(9,  ...fSE.map(s => s.length));  // "Std. err."
  const tW   = Math.max(6,  ...fT.map(s => s.length));   // "t" → 6 for spacing
  const pW   = Math.max(5,  ...fPv.map(s => s.length));  // "P>|t|"
  const cLoW = Math.max(9,  ...fCLo.map(s => s.length));
  const cHiW = Math.max(9,  ...fCHi.map(s => s.length));

  // The column data region (after the ` │`; note rule uses nameW+1 to align ┬ with │)
  const dataRegionW = 1 + bW + 3 + seW + 3 + tW + 3 + pW + 5 + cLoW + 3 + cHiW;

  // ── Header section ─────────────────────────────────────────────────────────
  const absKeys = absorbed ? Object.keys(absorbed) : [];
  let title = estimatorTitle(block.estimator, absKeys);

  // BUG-017: MLE estimators (logit/probit/poisson/nbreg/...) report z / P>|z|;
  // OLS-family estimators report t / P>|t|. estimator is on the block (Boundary B).
  // BUG-205(1): `lincom`'s own estimator label never changes with what it was
  // computed FROM — pass vcov_type too so statLetter can key `lincom` on the
  // fit (oim -> z) rather than on the verb (which would always say t).
  // ereturn display: t(e(df_r)) when the posting has a residual dof, z otherwise.
  // mi estimate: each coefficient carries its own MI df; Student's t when any is
  // finite (small- or large-sample df alike, [MI] mi estimate), the normal's z
  // only when every df is missing (help mi_missingdf).
  // ivreg2's table: t under `small` (the block carries df_r), z otherwise
  const sl   = (eretDisplay || block.ivreg2) ? (typeof df_r === 'number' && df_r > 0 ? 't' : 'z')
             : miEst ? (coeftable.some(r => typeof r.df === 'number' && Number.isFinite(r.df)) ? 't' : 'z')
                           : statLetter(block.estimator, vcov_type, block.df);
  const tHdr = sl;                 // 't' or 'z'
  const pHdr = 'P>|' + sl + '|';   // 'P>|t|' or 'P>|z|'

  const statsArr = buildStats({
    n_obs, r2, r2_within, sigma2, dof_resid, absKeys, chi2type: block.chi2type,
    // MI-081 new scalars
    adj_r2, F, p_F, rmse, mss, rss, df_m, df_r, df_b,
    ll, ll_0, r2_pseudo, chi2, df_chi2, p_chi2,
    r2_between, r2_overall,
  });
  const statLines = formatStatLines(title, statsArr, nameW + 1 + dataRegionW);
  // xtreg, re theta: the header's last line (Stata 19.5 "theta        = .86060683")
  if (block.estimator === 'xtreg_re' && typeof block.theta === 'number')
    statLines.push(`theta        = ${fmtG(block.theta)}`);
  // ivregress gmm: the weight matrix, the header's last line (bank a9d50251
  // "GMM weight matrix: Robust", 7683a729 "GMM weight matrix: Cluster (rep78)")
  if (typeof block.gmm_wmatrix_label === 'string' && block.gmm_wmatrix_label)
    statLines.push(`GMM weight matrix: ${block.gmm_wmatrix_label}`);

  // ── Rules ──────────────────────────────────────────────────────────────────
  // nameW+1 so that ┬/┼/┴ aligns with the │ that follows the 1-char space after name
  const ruleN  = '─'.repeat(nameW + 1);
  const ruleD  = '─'.repeat(dataRegionW);

  // ── Column header row ──────────────────────────────────────────────────────
  // "[95% Conf. Interval]" spans both CI columns (cLoW + 3 sep + cHiW wide)
  const ciLevel = typeof block.level === 'number' ? block.level : 95;
  const ciLabel  = `[${ciLevel}% conf. interval]`;
  const ciTotalW = cLoW + 3 + cHiW;
  // regress `beta`: the standardized coefficients take the interval's place, right-
  // aligned, `.` on _cons (Stata 19.5 `regress price mpg weight, beta`)
  const showBeta = block.beta === true;
  const ciHeaderSection = showBeta ? padL('Beta', ciTotalW)
                                   : padR(ciLabel, ciTotalW); // left-align within CI region

  // WS1 #1: Stata flips the SE label to lowercase under a non-iid VCE.
  //   iid → "Std. err." ; robust/hc1/cluster(...) → "std. err."
  const _vc = (vcov_type || '').toLowerCase();
  // nl names its VCE above the column (e(vcetype): Robust, Robust HC2, Robust HC3)
  // and lowercases the label under it (StataBE 19.5, vs-stata bank f940e7c9
  // `nl (...), robust`, 811cc8c8 `vce(hc3)`).
  // xtivreg's tables name theirs the same way (vcetype_banner);
  // ivregress vce(hac ...) likewise: "HAC" above "std. err." (bank 27a82094)
  const nlVcetype = (block.estimator === 'nl' || block.vcetype_banner === true ||
                     (block.estimator === 'ivregress 2sls' && block.vcetype === 'HAC')) &&
    typeof block.vcetype === 'string' ? block.vcetype : '';
  const seLabel = (_vc === 'robust' || _vc === 'hc1' || _vc.startsWith('cluster(') || nlVcetype)
    ? 'std. err.' : 'Std. err.';
  // WS1 #2: margins reports marginal effects → the coef column header is "dy/dx".
  // BS-022 companion (BETA Phase C batch C1 dispatcher.cpp:2706): `logistic`
  // exponentiates the coeftable's b/se/ci to odds ratios (log-odds for `logit`
  // is untouched) — the coef column header must say so, or the values read as
  // a mislabeled "Coefficient" column.
  // eform_label: an exponentiated table's column title (suest's eform(OR)).
  const bLabel = block.estimator === 'margins' ? 'dy/dx'
    : typeof block.eform_label === 'string' && block.eform_label ? block.eform_label
    : block.estimator === 'logistic' ? 'Odds ratio'
    : pct ? 'Percent'
    : 'Coefficient';

  // coeflegend / selegend: the estimate (or its standard error) and its _b[] / _se[]
  // name (StataBE 19.5 bank a143d48a `| Coefficient  Legend`, d9ece554 `|  Std. err.   Legend`)
  const legend = dio.coeflegend === true ? 'b' : dio.selegend === true ? 'se' : '';
  const headerRow = legend === 'b'
    ? [padL(depvar || '', nameW), ' │', padL(bLabel, bW + 2), '  Legend'].join('')
    : legend === 'se'
    ? [padL(depvar || '', nameW), ' │', padL(seLabel, bW + 1), '   Legend'].join('')
    : [
    padL(depvar || '', nameW), ' │',
    padL(bLabel,   bW  + 1),   // 1 leading space + bW ("Coefficient" / "dy/dx")
    padL(seLabel,  seW + 3),   // 3 leading spaces + seW ("Std. err." / "std. err.")
    dio.nopvalues === true ? '' : padL(tHdr,        tW  + 3),   // 3 leading spaces + tW ('t' or 'z')
    dio.nopvalues === true ? '' : padL(pHdr,        pW  + 3),   // 3 leading spaces + pW ('P>|t|' or 'P>|z|')
    dio.noci === true ? '' : '     ',                       // 5-char gap before CI columns
    dio.noci === true ? '' : ciHeaderSection,
  ].join('');

  // WS1 #3: margins prepends a "Delta-method" banner line above the column names,
  //   right-aligned over the SE column (Stata layout).
  const marginsBanner = block.estimator === 'margins'
    ? [padL('', nameW), ' │',
       padL('', bW + 1),
       padL('Delta-method', seW + 3)].join('')
    : null;

  // proportion names the interval's type above it (Logit by default, or citype()'s), and
  // mean / proportion under vce(cluster) put "Robust" above the std. err. column
  // (StataBE 19.5, vs-stata bank 0c939704 citype(wilson), 33bdd87d vce(cluster rep78)).
  const ciTypeLabel = block.estimator === 'proportion' && block.citype
    ? ({ logit: 'Logit', normal: 'Normal', wilson: 'Wilson', exact: 'Exact',
         jeffreys: 'Jeffreys', agresti: 'Agresti-Coull' }[block.citype] || '')
    : '';
  const robustLabel = (block.estimator === 'mean' || block.estimator === 'proportion') &&
    _vc.startsWith('cluster(') ? 'Robust' : nlVcetype;
  const ciTypeBanner = (ciTypeLabel || robustLabel)
    ? [padL('', nameW), ' │',
       padL('', bW + 1),
       padL(robustLabel, seW + 3),
       padL('', tW + 3),
       padL('', pW + 3),
       '     ',
       padL(ciTypeLabel, ciTotalW)].join('').replace(/\s+$/, '')
    : null;

  // ── Data rows ──────────────────────────────────────────────────────────────
  const dataRowsFlat = rows.map((r, i) => {
    const omitted = r.b === null;
    if (legend) {
      const v = legend === 'b' ? (omitted ? '0' : fB[i]) : (fSE[i] || '0');
      const nm = r.name === '(intercept)' ? '_cons' : r.name;
      return [padL(r.displayName, nameW), ' │', padL(v, bW + 1), `  _${legend}[${nm}]`].join('');
    }
    // constraints(): a coefficient the constraints fix shows its value and
    // `(constrained)` in place of the rest (bank eae58c67 `mpg |  -.1  (constrained)`).
    // A factor's base level drawn under baselevels shows 0 and `(base)`.
    if (r.constrained === true && !omitted) {
      const note = r.base === true ? '  (base)' : r.b === 0 ? '  (omitted)' : '  (constrained)';
      return [padL(r.displayName, nameW), ' │', padL(fB[i], bW + 1), note].join('');
    }
    // A regressor the fit omitted as collinear and posted as b 0 (ivregress: bank
    // 18eb9e3d `weight |          0  (omitted)`).
    if (r.omitted === true && !omitted) {
      return [padL(r.displayName, nameW), ' │', padL(fB[i], bW + 1), '  (omitted)'].join('');
    }
    if (showBeta) {
      const bs = isIntercept(r) ? '.' : (typeof r.beta === 'number' ? (fmtG(r.beta) ?? '') : '');
      return [
        padL(r.displayName, nameW), ' │',
        padL(fB[i],                  bW  + 1),
        padL(omitted ? '' : fSE[i],  seW + 3),
        padL(omitted ? '' : fT[i],   tW  + 3),
        padL(omitted ? '' : fPv[i],  pW  + 3),
        '     ',
        padL(omitted ? '' : bs, ciTotalW),
      ].join('');
    }
    const line = [
      padL(r.displayName, nameW), ' │',
      padL(fB[i],                  bW  + 1),
      padL(omitted ? '' : fSE[i],  seW + 3),
      dio.nopvalues === true ? '' : padL(omitted ? '' : fT[i],   tW  + 3),
      dio.nopvalues === true ? '' : padL(omitted ? '' : fPv[i],  pW  + 3),
      dio.noci === true ? '' : '     ',                                          // 5-char gap
      dio.noci === true ? '' : padL(omitted ? '' : fCLo[i], cLoW),              // CI lo right-aligned
      dio.noci === true ? '' : '   ',                                            // 3-char separator
      dio.noci === true ? '' : padL(omitted ? '' : fCHi[i], cHiW),              // CI hi right-aligned
    ].join('');
    return dio.noci === true || dio.nopvalues === true ? line.replace(/\s+$/, '') : line;
  });

  // ereturn display: each equation's name on its own line ahead of its rows.
  // mi estimate names its equations only when there is more than one (logit's
  // single `foreign:` equation is not drawn), and an equation whose terms are all
  // omitted is mlogit's base outcome, drawn as one `(base outcome)` line.
  const eqNames = [...new Set(rows.map(eqOf).filter(e => e !== null))];
  const drawEq = !miEst || eqNames.length > 1;
  const baseEq = new Set(miEst ? eqNames.filter(e =>
    rows.filter(r => eqOf(r) === e).every(r => r.se === null && (r.b === 0 || r.b === null))) : []);
  const dataRows = [];
  let lastEq = null;
  rows.forEach((r, i) => {
    const eq = eqOf(r);
    if (drawEq && eq !== null && eq !== lastEq)
      dataRows.push(padR(eq, nameW) + ' │' + (baseEq.has(eq) ? '  (base outcome)' : ''));
    lastEq = eq;
    if (baseEq.has(eq)) return;
    dataRows.push(dataRowsFlat[i]);
  });

  // ── Footers ────────────────────────────────────────────────────────────────
  const footerLines = (eretDisplay || block.ivreg2) ? [] : buildFooter({
    vcov_type, n_clusters, absKeys, absorbed,
    first_stage_F, kp_wald_F, hansen_j, hansen_j_p,
  });

  // ── Assemble ───────────────────────────────────────────────────────────────
  // mean / proportion `noheader`: no title, no Number of obs line
  // regress / areg `notable`: the header alone, no coefficient table
  if (block.notable) return block.noheader ? '' : statLines.join('\n');
  const lines = [
    ...(block.noheader ? [] : [...statLines,
      // mean / proportion stdize(): the number of standard strata (bank 56f2dacb)
      ...(block.n_stdize != null ? [`N. of std strata = ${block.n_stdize}`] : []), '']),
    // constraints(): ` ( 1)  [rep78]mpg = -.1` between the header and the table
    ...(Array.isArray(block.constraint_lines) ? block.constraint_lines.map(l => ' ' + l) : []),
    ruleN + '┬' + ruleD,
    ...(marginsBanner ? [marginsBanner] : []),   // WS1 #3: Delta-method banner (margins only)
    ...(ciTypeBanner ? [ciTypeBanner] : []),     // proportion's CI type / mean, proportion's Robust
    headerRow,
    ruleN + '┼' + ruleD,
    ...dataRows,
    ruleN + '┴' + ruleD,
    ...footerLines,
    // proportion citype(agresti): an upper limit past 1 is cut to 1, and said so
    ...(block.estimator === 'proportion' && block.agresti_truncated
      ? ['Note: The Agresti\u2013Coull CI was truncated at 1 at the upper endpoint.'] : []),
  ];

  return lines.join('\n');
}

// ── oaxaca ────────────────────────────────────────────────────────────────────
// Ben Jann's oaxaca display (StataBE 19.5, vs-stata bank 0016e9 / 299759b7):
//   Blinder-Oaxaca decomposition                    Number of obs     =      2,229
//                                                   Model             =     linear
//   Group 1: south = 0                              N of obs 1        =      1,294
//   Group 2: south = 1                              N of obs 2        =        935
//
//      endowments: (X1 - X2) * b2          <- the definitions (nodefinitions drops them)
//    coefficients: X2 * (b1 - b2)
//     interaction: (X1 - X2) * (b1 - b2)
//
// then one table, the rows grouped under their equation (overall, endowments, ...),
// `eform` exponentiating b, se and the interval under an "exp(b)" header, the detail()
// legend (nolegend drops it), "(adjusted by ...)", and with `xb` the models'
// coefficients and means under "Coefficients (b) and means (x)". noheader / notable
// drop those parts.
function oaxacaDefinitions(block) {
  const tf = block.tf;
  if (tf === 1 || tf === 2) {
    const rev = tf === 2;
    return [
      `   endowments: (X1 - X2) * ${rev ? 'b1' : 'b2'}`,
      ` coefficients: ${rev ? 'X1' : 'X2'} * (b1 - b2)`,
      `  interaction: (X1 - X2) * (${rev ? 'b2 - b1' : 'b1 - b2'})`,
    ];
  }
  const w = block.weights_macro || '';
  let bref = 'b', xref = '';
  if (w === '1') { bref = 'b1'; xref = 'X2'; }
  else if (w === '0') { bref = 'b2'; xref = 'X1'; }
  const out = [`    explained: (X1 - X2) * ${bref}`];
  if (block.split) {
    out.push(` unexplained1: X1 * (b1 - ${bref})`);
    out.push(` unexplained2: X2 * (${bref} - b2)`);
  } else if (!xref) {
    out.push(`  unexplained: X1 * (b1 - ${bref}) + X2 * (${bref} - b2)`);
  } else {
    out.push(`  unexplained: ${xref} * (b1 - b2)`);
  }
  if (!xref) {
    let bdef;
    if (block.ref === 'pooled') bdef = 'from pooled model (including group dummy)';
    else if (block.ref === 'omega') bdef = 'from pooled model (without group dummy)';
    else if (block.ref === 'reference') bdef = `from model ${block.refname || ''}`;
    else {
      const ws = w.split(/\s+/).filter(Boolean);
      const wd = ws.length === 1 ? ws[0] : 'w';
      bdef = `= ${wd} * b1  + (1 - ${wd}) * b2`;
    }
    out.push(`               with ${bref} ${bdef}`);
  }
  return out;
}

function oaxacaTable(rows, depvar, opts) {
  const eform = !!opts.eform;
  const withSe = opts.se !== false;
  const tr = (x, f) => (x == null || !Number.isFinite(x)) ? null : (eform ? f(x) : x);
  const cells = rows.map(r => {
    const split = String(r.name).lastIndexOf(':');
    const eq = split >= 0 ? r.name.slice(0, split) : '';
    const nm = split >= 0 ? r.name.slice(split + 1) : r.name;
    const omitted = r.b === 0 && r.se === 0;
    const b = tr(r.b, Math.exp);
    const se = withSe && r.se != null && Number.isFinite(r.se) ? (eform ? Math.exp(r.b) * r.se : r.se) : null;
    return {
      eq, nm, omitted,
      b: omitted ? '0' : (b == null ? '.' : fmtG(b)),
      se: omitted ? '(omitted)' : (se == null ? '.' : (se === 0 ? '.' : fmtG(se))),
      t: omitted ? '' : (r.t == null ? '.' : fmtT(r.t)),
      p: omitted ? '' : (r.p == null ? '.' : fmtP(r.p)),
      lo: omitted ? '' : (r.ci_lo == null ? '.' : fmtG(tr(r.ci_lo, Math.exp))),
      hi: omitted ? '' : (r.ci_hi == null ? '.' : fmtG(tr(r.ci_hi, Math.exp))),
    };
  });
  const nameW = Math.max(12, (depvar || '').length, ...cells.map(c => c.nm.length), ...cells.map(c => c.eq.length));
  const bW = 11, seW = 9, tW = 6, pW = 5, cW = 9;
  const dataW = 1 + bW + 3 + seW + 3 + tW + 3 + pW + 5 + cW + 3 + cW;
  const ruleN = '─'.repeat(nameW + 1), ruleD = '─'.repeat(dataW);
  const lvl = typeof opts.level === 'number' ? opts.level : 95;
  const lines = [ruleN + '┬' + ruleD];
  if (opts.vcetype) lines.push(padL('', nameW) + ' │' + padL('', bW + 1) + padL(opts.vcetype, seW + 3));
  lines.push([padL(depvar || '', nameW), ' │', padL(eform ? 'exp(b)' : 'Coefficient', bW + 1),
    padL(withSe ? (opts.vcetype ? 'std. err.' : 'Std. err.') : '', seW + 3), padL('z', tW + 3), padL('P>|z|', pW + 3),
    '     ', padR(`[${lvl}% conf. interval]`, cW + 3 + cW)].join(''));
  let cur = null;
  for (const c of cells) {
    if (c.eq !== cur) {
      lines.push(ruleN + '┼' + ruleD);
      lines.push(padR(c.eq, nameW) + ' │');
      cur = c.eq;
    }
    if (c.omitted) {
      lines.push([padL(c.nm, nameW), ' │', padL(c.b, bW + 1), '  ', c.se].join(''));
      continue;
    }
    lines.push([padL(c.nm, nameW), ' │', padL(c.b, bW + 1), padL(c.se, seW + 3), padL(c.t, tW + 3),
      padL(c.p, pW + 3), '     ', padL(c.lo, cW), '   ', padL(c.hi, cW)].join(''));
  }
  lines.push(ruleN + '┴' + ruleD);
  return lines;
}

function formatOaxacaBlock(block) {
  const lines = [];
  if (block.show_header !== false) {
    const stats = [['Number of obs', fmtObs(block.n_obs)], ['Model', block.model || 'linear'],
      ['N of obs 1', fmtObs(block.N_1)], ['N of obs 2', fmtObs(block.N_2)]];
    const width = 78;
    const lefts = ['Blinder-Oaxaca decomposition', '',
      `Group 1: ${block.by} = ${block.group_1}`, `Group 2: ${block.by} = ${block.group_2}`];
    stats.forEach(([k, v], i) => {
      const right = padR(k, 17) + ' = ' + padL(String(v), 10);
      lines.push(lefts[i] + ' '.repeat(Math.max(2, width - lefts[i].length - right.length)) + right);
    });
    lines.push('');
    if (block.show_definitions !== false) {
      lines.push(...oaxacaDefinitions(block));
      lines.push('');
    }
  }
  if (block.show_table !== false) {
    lines.push(...oaxacaTable(block.coeftable || [], block.depvar,
      { eform: block.eform, se: block.se, level: block.level, vcetype: block.vcetype }));
    if (block.show_legend !== false && block.legend) {
      const groups = String(block.legend).match(/"[^"]*"/g) || [];
      for (const g of groups) lines.push(g.slice(1, -1));
    }
    if (block.adjusted && block.adjust) lines.push(`(adjusted by ${block.adjust})`);
  }
  if (Array.isArray(block.xb) && block.xb.length) {
    lines.push('');
    lines.push('Coefficients (b) and means (x)');
    lines.push(...oaxacaTable(block.xb, '', { se: block.se, level: block.level }));
  }
  return lines.join('\n');
}

// ── mi estimate / mi test ─────────────────────────────────────────────────────
// Stata's %w.df / %w.dfc: fixed decimals, optional thousands commas, right-aligned
// in w; a missing value is `.`.
function fmtFixed(x, dec, w, comma) {
  if (x == null || !Number.isFinite(Number(x))) return padL('.', w);
  let s = Number(x).toFixed(dec);
  if (comma) {
    const neg = s.startsWith('-');
    const [ip, fp] = (neg ? s.slice(1) : s).split('.');
    s = (neg ? '-' : '') + ip.replace(/\B(?=(\d{3})+(?!\d))/g, ',') + (fp !== undefined ? '.' + fp : '');
  }
  return padL(s, w);
}

// The MI header ([MI] mi estimate; StataBE 19.5 bank dc9e76ea): the left column
// holds the titles, the df adjustment, the model test's kind and the within-
// imputation VCE type, each bottom-aligned against the right column's
// "label = value" rows (label at column 49, `=` at column 67, value %10).
function miHeaderLines(h) {
  const LC = 29;
  const left = [];
  const right = [];
  const rrow = (label, value) => padR(label, 18) + '= ' + value;
  const pre = [];
  const title = h.title || '';
  const title2 = h.title2 || '';
  if (title2.length < 47) {
    if (title) left.push(title);
    if (title2) left.push(title2);
  } else {
    if (title) { pre.push(title); left.push(''); }
    if (title2) { pre.push(title2); left.push(''); }
    pre.push('');
  }
  right.push(rrow('Imputations', fmtFixed(h.M, 0, 10, true)));
  if (h.N != null) right.push(rrow('Number of obs', fmtFixed(h.N, 0, 10, true)));
  right.push(rrow('Average RVI', fmtFixed(h.rvi_avg, 4, 10)));
  right.push(rrow('Largest FMI', fmtFixed(h.fmi_max, 4, 10)));
  if (h.df_c != null) right.push(rrow('Complete DF', fmtFixed(h.df_c, 0, 10)));
  right.push(rrow('DF:     min', fmtFixed(h.df_min, 2, 10, true)));
  right.push(rrow('        avg', fmtFixed(h.df_avg, 2, 10, true)));
  right.push(rrow('        max', fmtFixed(h.df_max, 2, 10, true)));
  const showTest = h.modeltest != null && h.df_m != null;
  const hasF = showTest && h.F != null;
  if (showTest) {
    const fl = `F(${fmtFixed(h.df_m, 0, 4)},${fmtFixed(h.df_r, 1, 7)})`;
    right.push(rrow(fl, hasF ? fmtFixed(h.F, 2, 10) : padL('.', 10)));
    right.push(rrow('Prob > F', hasF ? fmtFixed(h.p, 4, 10) : padL('.', 10)));
  }
  for (let i = right.length - left.length - (hasF ? 5 : 3); i > 0; i--) left.push('');
  left.push('DF adjustment:' + padL(' ' + h.dfadjust, LC - 14));
  if (hasF) {
    left.push('', '');
    left.push('Model F test:' + padL(' ' + h.modeltest, LC - 13));
  }
  // within-imputation VCE: e(vcetype), else e(vce) proper-cased (conventional,
  // twostep, unadjusted, robust, analytic) or upper-cased (ols -> OLS, oim -> OIM)
  let vtype = h.vcetype || '';
  if (!vtype && h.vce) {
    const proper = ['conventional', 'twostep', 'unadjusted', 'robust', 'analytic'];
    vtype = proper.includes(h.vce) ? h.vce[0].toUpperCase() + h.vce.slice(1) : h.vce.toUpperCase();
  }
  if (vtype) {
    for (let i = right.length - left.length - 1; i > 0; i--) left.push('');
    left.push('Within VCE type: ' + padL(vtype, LC - 17));
  }
  const lines = [...pre];
  const K = Math.max(left.length, right.length);
  for (let i = 0; i < K; i++) {
    const l = left[i] || '';
    const r = right[i] || '';
    lines.push(r ? (l.length < 48 ? padR(l, 48) : l + ' ') + r : l);
  }
  return lines;
}

function formatMiEstimateBlock(block) {
  return [...miHeaderLines(block.mi), '', formatOneTable({ ...block, noheader: true })].join('\n');
}

// mi test (StataBE 19.5 bank 0879c8f7):
//   note: assuming equal fractions of missing information.
//
//    ( 1)  mpg = 0
//    ( 2)  weight = 0
//
//          F(  2,  76.8) =   14.39
//               Prob > F =    0.0000
function formatMiTestBlock(block) {
  const lines = [];
  if (!block.ufmi) lines.push('note: assuming equal fractions of missing information.', '');
  // an equation's coefficient is written [eq]name, as test writes it
  const term = r => { const c = String(r).indexOf(':'); return c > 0 ? `[${r.slice(0, c)}]${r.slice(c + 1)}` : r; };
  (block.restrictions || []).forEach((r, i) => lines.push(` (${padL(String(i + 1), 2)})  ${term(r)} = 0`));
  lines.push('');
  lines.push(`       F(${fmtFixed(block.df1, 0, 3)},${fmtFixed(block.df2, 1, 6)}) =${fmtFixed(block.F, 2, 8)}`);
  lines.push(`            Prob > F =${fmtFixed(block.p_F, 4, 10)}`);
  return lines.join('\n');
}

// ── Helpers ───────────────────────────────────────────────────────────────────

// BUG-017: test-statistic letter is z (P>|z|) for large-sample-normal estimators
// — MLE, GMM-2SLS, SUR/3SLS, GLS random-effects, and TS-ML — and t (P>|t|) only
// for least-squares / small-sample-normal estimators. We invert to a small OLS_T
// allow-list and DEFAULT everything else to z, so a newly-supported estimator
// (which is almost always large-sample) is never silently mislabeled t.
//
// t / P>|t| — least-squares family (must list every OLS-ish estimatorTitle key):
//   feols, feols_multi, ols, reg, r, regress, areg, reghdfe, xtreg_fe, xtreg_be,
//   newey, prais, qreg, sqreg, iqreg.
// z / P>|z| — EVERYTHING ELSE estimatorTitle knows, i.e. the MLE / 2SLS / SUR /
//   RE-GLS / TS-ML estimators: logit, logistic, probit, cloglog, poisson, fepois,
//   ppmlhdfe, nbreg, tobit, heckman, glm, mlogit, ologit, oprobit, truncreg,
//   xtlogit, xtprobit, xtpoisson, xtnbreg, xtreg / xtreg_re, iv, iv2sls,
//   iv2sls_multi, ivregress, reg3, sureg, arima, arch, var, vec.
const OLS_T_ESTIMATORS = new Set([
  'feols','feols_multi','ols','reg','r','regress','areg',
  // BS-026 companion: `reghdfe` IS feols --fe under the hood (cobra has no
  // separate reghdfe estimator — handlers.cpp:1022 label-only override), so
  // it belongs in the same least-squares t-stat class as feols/areg.
  'reghdfe',
  'xtreg_fe','xtreg_be','newey','prais','qreg','sqreg','iqreg',
  // nl: nonlinear least squares, t on e(df_r) (StataBE 19.5, vs-stata bank c8889a7a)
  'nl',
  // NOTE: 'lincom' deliberately does NOT live in this allow-list (BUG-205(1)
  // reverted WS1 #10's addition of it) — `lincom`'s own estimator label never
  // changes with what it was computed FROM, so keying off the VERB always
  // said `t` even after logit/probit/poisson. See the `lincom` branch below,
  // which keys off the fit instead.
]);
// BUG-205(1): `lincom` is the one estimator whose OWN label ('lincom') tells
// you nothing about the model that produced it — Stata prints `z` for
// `lincom` after logit/probit/poisson and `t` after `regress`. The engine
// already carries the discriminator on the wire: `vcov_type` is `oim` on the
// ML (post-estimation covariance) refit and `iid`/`cluster(...)`/robust/... on
// the least-squares one (cmds_postest.cpp `cmd_lincom`). `nlcom` needs no such
// branch — it is already outside OLS_T_ESTIMATORS, i.e. always `z`, which is
// correct for BOTH its OLS and ML paths (Stata's nlcom is always a delta-
// method z, even after `regress`).
// lincom ..., df(#) puts a t(#) reference on any fit, an ML one too, and the
// block's df says which reference the statistics were computed from: a
// positive df is t, a null one the normal (the same rule that posts r(t) or
// r(z), route_postestimation.cpp). Blocks without df keep the vcov_type rule.
function statLetter(est, vcov_type, df) {
  if (est === 'lincom') {
    if (df === null) return 'z';
    if (typeof df === 'number') return df > 0 ? 't' : 'z';
    return vcov_type === 'oim' ? 'z' : 't';
  }
  return OLS_T_ESTIMATORS.has(est) ? 't' : 'z';
}

function estimatorTitle(est, absKeys) {
  const base = {
    feols:        'Linear regression',
    feols_multi:  'Linear regression (multiple outcomes)',
    ols:          'Linear regression',
    reg:          'Linear regression',
    // BS-026 companion: `reghdfe` IS feols --fe under the hood (see
    // OLS_T_ESTIMATORS comment above) — same title family as feols/regress.
    reghdfe:      'Linear regression',
    iv:           'IV (2SLS) regression',
    iv2sls:       'IV (2SLS) regression',
    iv2sls_multi: 'IV (2SLS) regression (multiple outcomes)',
    ivregress:    'IV regression',
    logit:        'Logistic regression',
    logistic:     'Logistic regression',
    probit:       'Probit regression',
    cloglog:      'Complementary log\u2013log regression',
    fepois:       'Poisson regression',
    poisson:      'Poisson regression',
    nbreg:        'Negative binomial regression',
    tobit:        'Tobit regression',
    heckman:      'Heckman selection model',
    xtreg:        'Random-effects GLS regression',
    xtreg_re:     'Random-effects GLS regression',
    xtreg_fe:     'Fixed-effects regression',
    xtreg_be:     'Between-effects GLS regression',
    xtlogit:      'Random-effects logistic regression',
    xtlogit_fe:   'Conditional fixed-effects logistic regression',
    xtprobit:     'Random-effects probit regression',
    xtpoisson:    'Random-effects Poisson regression',
    xtpoisson_fe: 'Conditional fixed-effects Poisson regression',
    qreg:         'Quantile regression',
    sqreg:        'Simultaneous quantile regression',
    iqreg:        'Interquantile range regression',
    reg3:         'Three-stage least squares',
    sureg:        'Seemingly unrelated regression',
    arima:        'ARIMA regression',
    arch:         'ARCH/GARCH regression',
    newey:        'Newey-West regression',
    prais:        'Prais-Winsten AR(1) regression',
    var:          'Vector autoregression (VAR)',
    vec:          'Vector error-correction model',
    margins:      'Average marginal effects',   // WS1 #4
    lincom:       'Linear combination',          // WS1 #10 (companion title)
    nlcom:        'Nonlinear combination',
  }[est] ?? 'Estimation';

  if (absKeys && absKeys.length > 0) {
    return base + ' with absorbed FEs';
  }
  return base;
}

/**
 * Build the right-column stats array for the estimation header.
 * Each element is [label, value_string].
 * Emits Stata-style model-fit rows from Contract B v1.8.0 scalars (all optional).
 *
 * Priority order (mirrors Stata output):
 *   OLS family   : Number of obs / F(df_m,df_r) / Prob>F / R² / Adj R² / Root MSE
 *   logit/probit : Number of obs / LR chi2(df) / Prob>chi2 / Log likelihood / Pseudo R²
 *   xtreg RE     : Number of obs / R-sq within/between/overall / Wald chi2(df) / Prob>chi2
 *   fallback     : Number of obs / R² / Root MSE (legacy path)
 */
function buildStats({
  n_obs, r2, r2_within, sigma2, dof_resid, absKeys, chi2type,
  // OLS family
  adj_r2, F, p_F, rmse, mss, rss, df_m, df_r,
  // BUG-1291: xtreg, fe prints its model F as F(e(df_b), e(df_r))
  // (xtreg,fe's header), not over e(df_m), which counts the panel means
  // (StataBE "F(2, 148) = 1191.52" where e(df_m) is 31). Only that block carries it.
  df_b,
  // logit/probit / xtreg RE
  ll, ll_0, r2_pseudo, chi2, df_chi2, p_chi2,
  // xtreg RE
  r2_between, r2_overall,
}) {
  const stats = [];

  // WS1 #8/#9: model-fit header scalars follow Stata's fixed-decimal conventions
  //   (not fmtG/fmtP): chi2 & F test statistics use %9.2f (keep the leading zero,
  //   e.g. 0.31 not .31); header probabilities (Prob > chi2 / Prob > F) use 4 dp.
  const fmt2f  = (x) => (x == null || !Number.isFinite(x)) ? '?' : Number(x).toFixed(2);
  const fmtP4h = (x) => {
    if (x == null || !Number.isFinite(x)) return '?';
    if (x < 0.00005) return '0.0000';
    if (x > 0.99995) return '1.0000';
    return Number(x).toFixed(4);
  };

  // Always show obs count first.
  if (n_obs != null) stats.push(['Number of obs', fmtObs(n_obs)]);

  const hasAbsorbed = absKeys && absKeys.length > 0;

  // ── Panel R² path (xtreg): has r2_within + r2_between + r2_overall ──────────
  // Covers both xtreg,RE (Wald chi2 test) and xtreg,FE / single-FE feols
  // (F test — cobra 0.15.1 emits F/p_F/df_m/df_r and NO chi2 for the FE route).
  if (r2_between != null || r2_overall != null) {
    // Show whichever of the three R² types are present.
    if (r2_within  != null) stats.push(['R-sq: within',  r2_within.toFixed(4)]);
    if (r2_between != null) stats.push(['R-sq: between', r2_between.toFixed(4)]);
    if (r2_overall != null) stats.push(['R-sq: overall', r2_overall.toFixed(4)]);
    if (chi2 != null) {
      // RE case: Wald chi2 test.
      const dfStr = df_chi2 != null ? `(${df_chi2})` : '';
      stats.push([`Wald chi2${dfStr}`, fmt2f(chi2)]);
      if (p_chi2 != null) stats.push(['Prob > chi2', fmtP4h(p_chi2)]);
    } else if (F != null) {
      // FE case (xtreg,fe / areg / single-FE feols): F test, not Wald chi2.
      const dfNum = df_b != null ? df_b : df_m;
      const dfStr = (dfNum != null && df_r != null) ? `(${dfNum}, ${df_r})` : '';
      stats.push([`F${dfStr}`, fmt2f(F)]);
      if (p_F != null) stats.push(['Prob > F', fmtP4h(p_F)]);
    }
    return stats;
  }

  // ── logit/probit path: has ll or r2_pseudo ───────────────────────────────
  if (ll != null || r2_pseudo != null) {
    if (chi2 != null) {
      const dfStr = df_chi2 != null ? `(${df_chi2})` : '';
      // a constraints() fit's model test is Wald (bank eae58c67 `Wald chi2(1) = 25.02`)
      stats.push([`${chi2type === 'Wald' ? 'Wald' : 'LR'} chi2${dfStr}`, fmt2f(chi2)]);
    }
    if (p_chi2 != null) stats.push(['Prob > chi2', fmtP4h(p_chi2)]);
    if (ll     != null) stats.push(['Log likelihood', fmtG(ll) ?? '?']);
    if (r2_pseudo != null) stats.push(['Pseudo R2', r2_pseudo.toFixed(4)]);
    return stats;
  }

  // ── OLS family path: has F or adj_r2 or rmse ────────────────────────────
  if (F != null || adj_r2 != null || rmse != null) {
    if (F != null) {
      // a weighted xtreg, fe block (no between/overall R-squared) lands here
      const dfNum = df_b != null ? df_b : df_m;
      const dfStr = (dfNum != null && df_r != null) ? `(${dfNum}, ${df_r})` : '';
      stats.push([`F${dfStr}`, fmt2f(F)]);
    }
    if (p_F     != null) stats.push(['Prob > F', fmtP4h(p_F)]);
    if (r2      != null) stats.push(['R-squared', r2.toFixed(4)]);
    if (adj_r2  != null) stats.push(['Adj R-squared', adj_r2.toFixed(4)]);
    if (rmse    != null) stats.push(['Root MSE', fmtG(rmse) ?? '?']);
    return stats;
  }

  // ── Legacy / fallback path ───────────────────────────────────────────────
  if (r2_within != null) {
    stats.push([hasAbsorbed ? 'Within R-sq.' : 'R-squared', r2_within.toFixed(4)]);
  } else if (r2 != null) {
    stats.push(['R-squared', r2.toFixed(4)]);
  }
  if (sigma2 != null && sigma2 > 0) {
    const rootMse = Math.sqrt(sigma2);
    stats.push(['Root MSE', fmtG(rootMse) ?? '?']);
  }
  return stats;
}

function formatStatLines(title, stats, tableWidth) {
  if (stats.length === 0) return [title];

  const maxLabelW = Math.max(...stats.map(([k]) => k.length));
  const maxValW   = Math.max(...stats.map(([, v]) => String(v).length));
  const statLineW = maxLabelW + 3 + maxValW + 2; // "label   =  value"

  const lines = [];
  for (let i = 0; i < Math.max(1, stats.length); i++) {
    const left  = i === 0 ? title : '';
    const right = i < stats.length
      ? padR(stats[i][0], maxLabelW) + '   = ' + padL(String(stats[i][1]), maxValW + 1)
      : '';
    const gap = Math.max(2, tableWidth - left.length - right.length);
    lines.push(left + ' '.repeat(gap) + right);
  }
  return lines;
}

function buildFooter({ vcov_type, n_clusters, absKeys, absorbed,
                        first_stage_F, kp_wald_F, hansen_j, hansen_j_p }) {
  const lines = [];

  if (vcov_type) {
    const lc = vcov_type.toLowerCase();
    if (lc.startsWith('cluster(')) {
      const clusterVar = vcov_type.slice(8, -1);
      const nc = n_clusters ?? '?';
      lines.push(`(Std. err. adjusted for ${nc} clusters in ${clusterVar})`);
    } else if (lc === 'hc1' || lc === 'robust') {
      lines.push('(Std. err. adjusted for heteroskedasticity)');
    }
  }

  if (absKeys && absKeys.length > 0 && absorbed) {
    const feStr = Object.entries(absorbed)
      .map(([k, v]) => `${k} (${fmtObs(v)} levels)`)
      .join(', ');
    lines.push(`Absorbed: ${feStr}`);
  }

  if (first_stage_F) {
    for (const [endog, fval] of Object.entries(first_stage_F)) {
      lines.push(`First-stage F (${endog}): ${fmtG(fval) ?? '?'}`);
    }
  }
  if (kp_wald_F != null) {
    lines.push(`Kleibergen-Paap Wald F: ${fmtG(kp_wald_F) ?? '?'}`);
  }
  if (hansen_j != null) {
    const pStr = hansen_j_p != null ? ` (p = ${fmtP(hansen_j_p)})` : '';
    lines.push(`Hansen J: ${fmtG(hansen_j) ?? '?'}${pStr}`);
  }

  return lines;
}
