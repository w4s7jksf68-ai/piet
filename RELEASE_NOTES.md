# PIET A.4.1 / CoBrA 2.0.0 — Engle–Granger cointegration and desktop workflow updates

## Engle–Granger cointegration

After declaring the time variable with `tsset`, run `egranger y x, lags(2) trend` for the augmented Engle–Granger test or `egranger y x, lags(2) ecm regress` for the two-step error-correction model and its regression tables. The command supports linear and quadratic trends and saves the first-step residuals in `_egresid`. The cointegration test reports 1%, 5% and 10% critical values from MacKinnon's response surfaces.

The implementation was checked against independent calculations on the author's examples. This release adds the command without a new Stata comparison.

## Desktop workflow

- Save do-files from the editor, work across do-file tabs, and see a warning before quitting with unsaved edits.
- Undo Data Editor changes, sort the grid, copy selections, and jump to a row or variable.
- On macOS, use the native menu bar and folder pickers. Zoom, status messages, and shortcut help are available in the desktop app.

The downloads are built from the `A.4.1` source tag. Each download has a SHA-256 checksum. CoBrA remains at `2.0.0`.

# PIET A.4.0 / CoBrA 2.0.0 — a working Data Editor, foldable results, a reorganised Settings panel and a new De Stijl look

The app reports PIET `A.4.0`, the engine CoBrA `2.0.0`. This release changes the app's interface and adds
one command, `edit`. The engine contract stays at 2.0.0 and the app contract at 2.13.0. The engine and
its comparison results against Stata are unchanged from A.3.0: the 35,680 matching cells and the
categories of differing cells reported in the A.3.0 section below still stand. Corresponding source:
this repository at tag `A.4.0`.

Downloads are available for macOS arm64, Windows x64 and Ubuntu 24.04+ x86-64. The release workflow
builds each file from this repository at tag `A.4.0`. SHA-256 files are provided alongside the
downloads. If macOS or Windows shows a security warning the first time you open PIET, the illustrated
First launch guides walk through it step by step:
[English](https://w4s7jksf68-ai.github.io/piet/PIET_FIRST_LAUNCH_EN.html) and
[Korean](https://w4s7jksf68-ai.github.io/piet/PIET_FIRST_LAUNCH_KO.html).

**Data Editor**

- Data ▾ > Data Editor, or the `edit` command (abbreviations `ed` and `edi`), now opens the grid for
  editing. Before this release `edit` answered that the command was not supported. `edit` takes the same
  variable list, `if`, `in` and `nolabel` as `browse`, so `edit fatal beertax`, `edit if year == 1988` and
  `edit in 10/20` open an editable selection. `browse` and `list` stay read-only.
- Click a cell, type, and press Enter. The edit is run as an ordinary command,
  `replace var = value in N`, so it appears in Results and in History, and you can copy it into a
  do-file. The edit is therefore as reproducible as anything else you type.
- Enter moves down to the next cell, Tab to the next one on the right, Shift+Tab to the one on the
  left; Escape cancels the edit. Leaving a cell by clicking elsewhere also commits it. A cell you did not
  change issues no command.
- Numeric cells take a number, `.` or an extended missing value `.a` to `.z`; an empty cell is `.`.
  A cell with a value label takes the label's text or its code. String cells take any text that can be
  written as one Stata string.
- Input that is not valid for the variable is refused with a message in the status bar and the cell
  keeps its old value; so is a `replace` the engine refuses ("Not changed — …").
- The grid bar has a BROWSE / EDIT switch, so you can open the Data Browser, turn editing on to fix a
  value, and turn it off again.
- Editing needs to know which observation each row is. A selection from `in` or `if` says so; if a
  selection ever does not, it is shown read-only with a note.

**Results: folding command output**

- Every command line that has output now shows a fold chevron, always visible. Click it, or press Enter
  or Space on the focused command line, to hide that command's output and keep the line.
- A folded command shows what it hides: for example `⋯ 14 lines · 1 graph`, and a red `error` marker
  when the hidden output contains an error, so a folded failure is not missed.
- A Fold all / Unfold all button in the Results header folds or unfolds every command at once. It is
  hidden until some command has output.
- ← and → on a focused command line fold and unfold it. ⌥← and ⌥→ fold and unfold the command that the
  ⌥↑ and ⌥↓ group navigation has selected (they do nothing while you are typing in a text field).
- Output that keeps arriving for a command you have folded, such as a do-file still running, stays
  folded, and its summary keeps counting.
- Find (⌘F) opens a folded command when the current match is inside it.

**Settings**

- The Settings panel is organised into four categories: Engine, Paths, Display and Features. Each says
  whether its changes apply at once or when you press Apply; a few paths take effect after a restart,
  and the field says so.
- Apply is marked ("Apply •") while there are unsaved changes in Engine, Paths or Features.
- Style (Boring or De Stijl) and Theme (Light or Dark) can now be chosen in Display, as well as with the
  toolbar buttons; the two stay in step.

**Do-file Editor**

- File ▾ > Open sample do-file loads a short commented do-file into the Do-file Editor without running
  it. It works on the bundled `fatalities` data: describing the data, building a rate, pooled and robust
  regressions, a state fixed-effects fit and a scatter plot. Press Run to execute it. Like Open do-file,
  it replaces what is in the editor.
- Fixed: the line numbers beside the editor did not update when a file was opened (or when Clear was
  pressed) until you typed something. They now refresh at once.

**De Stijl style (light theme)**

The light De Stijl look now follows its original design: a wordmark drawn in orthogonal letterforms,
blue planes for the active view tabs and the Results header, heavier black rules between panes, a yellow
strip while a command is running, and a square status indicator (filled blue when the engine is ready,
hollow red when it cannot be reached). The Boring style and the dark De Stijl look are unchanged.

**Known gaps**

- An edit in the Data Editor cannot be undone with ⌘Z. To go back, run another `replace` with the old
  value.
- Extended missing values `.a` to `.z` can be typed into a cell and are stored, but the grid displays
  every missing value as `.`.
- Text that cannot be written safely as a Stata string, such as line breaks or a backslash in front of
  a backtick or `$`, is refused in a string cell.
- The Do-file Editor still has no Save. Open do-file and Run work, but changes made in the editor
  cannot be written back from it.
- The engine's known gaps are those of A.3.0, listed in its section below.

**Checks on this tree:** before publication, the full internal gate on the code of this release
(the application self-test, the ten wave answer books, 365 frozen
outputs, 112 engine unit tests, 148 correctness gates, 1,404 interface checks, the native interface
smoke journey of 25 steps, registry, transport and probe checks) passed. In GitHub Actions, as before:
the build and tests on macOS, Windows and Ubuntu, and the downloads built from the commit at this tag
by `.github/workflows/release.yml`.

# PIET A.3.0 / CoBrA 2.0.0 — 35,680 of 39,290 recorded Stata 19.5 cells match; IV, quantile and nonlinear fits reworked

The app reports PIET `A.3.0`, the engine CoBrA `2.0.0`. The engine contract moves from 1.28.0 to
**2.0.0**, a major step, because one engine reply (`cobra nl`) changed incompatibly (see "If you call
CoBrA directly" below); the app contract moves from 2.12.0 to 2.13.0, additive. Corresponding source:
this repository at tag `A.3.0`.

Downloads are available for macOS arm64, Windows x64 and Ubuntu 24.04+ x86-64. The release workflow
builds each file from this repository at tag `A.3.0`. SHA-256 files are provided alongside the
downloads. If macOS or Windows shows a security warning the first time you open PIET, the illustrated
First launch guides walk through it step by step:
[English](https://w4s7jksf68-ai.github.io/piet/PIET_FIRST_LAUNCH_EN.html) and
[Korean](https://w4s7jksf68-ai.github.io/piet/PIET_FIRST_LAUNCH_KO.html).

**What this release is.** The 39,290 small do-files recorded from StataBE 19.5 (described under A.1.0
below) remain the yardstick. A.3.0 matches 35,680 of them; A.2.0 matched 34,888. The comparison rules
are those of the [compatibility policy](https://github.com/w4s7jksf68-ai/piet/blob/A.3.0/docs/piet/COMPATIBILITY-POLICY.md)
plus one added since A.2.0: `e(basis)` after `qreg` and `qreg2` is no longer compared, because it lists
the observations in the final basis of Stata's built-in solver, an undocumented path that another exact
solver need not repeat. 76 of the new matches come from that rule, not from a code change. The recorded
Stata comparisons omit graph internals, timestamps, elapsed times and serialization-dependent archive
sizes as the policy describes.

Three groups of commands were taken through every recorded cell that concerns them: data management
(374 cells, 329 match), quantile, nonlinear and GMM fits (186 cells, 125 match) and instrumental-variable
fits (275 cells, 234 match). The cells that still differ are named under "Known gaps" or "Where PIET's
last digits differ from Stata's on purpose". In the whole-record rerun that closed each of the three
groups, no cell that had matched stopped matching.

| cells | A.3.0 |
|---|---|
| match Stata | **35,680** |
| Stata runs it, PIET answers "not implemented in this version" | 2,104 |
| a command PIET does not have | 464 |
| Stata refuses it, PIET runs it | 285 |
| whole-do-file replays whose printed output differs | 217 |
| a stored number differs | 202 |
| a stored name or text differs | 155 |
| both refuse, with another return code | 122 |
| a stored result is missing | 31 |
| a display-only cell prints something else | 24 |
| no usable Stata record | 6 |

327 of the 39,290 cells are not counted as targets: their Stata record is an artifact of the recording
session or a limit only Stata/BE has.

**If you call CoBrA directly.** `cobra nl` changed its JSON reply, which is why CoBrA is now 2.0.0:
`ms_r`, `ms_m` and `ms_t` are no longer emitted (`nl.msr` and `nl.mms` carry the first two); `vce`
reads `gnr` where it read `iid` (`iid` is still accepted as input); `n_obs` is the number of
observations N, which under frequency or importance weights is the weight sum (rounded for
importance weights); `r2`, `r2_adj` and `mss` can be `null`; and an unknown `--wtype` or `--vce` is
`bad_input` where it was `unsupported`. PIET itself reads none of the removed fields. Scripts that
parse `cobra nl` output need updating.

**Estimation: instrumental variables**

- `ivreg2` and `xtivreg2` are now computed by PIET itself and post ivreg2's whole `e()`: LIML, k-class
  and CUE, kernel and two-way-cluster variances, `partial()`, `bw(auto)`, weights, factor variables,
  `by:`, the `orthog()`, `endog()` and `redundant()` tests, `saverf`, `savefirst` (also under frequency
  and importance weights) and `xtivreg2, fd`. The display is ivreg2's own: the reduced-form and
  first-stage tables, the first-stage summary with the Stock-Yogo critical values, the identification
  statistics and the variable-list footers. Where ivreg2's own fit cannot be computed, PIET now refuses
  instead of showing the engine's two-stage least-squares estimate. The error messages of this family
  are PIET's own wording; the return codes are ivreg2's.
- `ivreghdfe` runs on that fit with the absorbed effects partialled out of every column. It reads
  `absorb()` as `reghdfe` does (`i.a`, `a#b`, `name=a`, `savefe`, `replace`, any number of terms,
  unique prefixes of variable names) and serves `savefirst`, `residuals()`, `by:`, `noconstant`,
  `small`, `in`, `title()`, `eform()` and the display options. It draws the absorbed degrees-of-freedom
  table and reghdfe's singleton warning.
- Stored first stages, reduced forms and systems of the `ivreg2` family are kept as postings no refit
  can reproduce: after `estimates use`, `test`, `lincom`, `nlcom` and `testparm` read their `e(b)`,
  `e(V)` and `e(df_r)`, while `predict` and `margins` on such a stage are refused by name.
- `ivregress`: `absorb()` terms (`i.var`, `a#b`, slope terms, `dfabsorb`, weights), `liml` with every
  weight type, frequency and importance weights as weights (`e(N)` is the rounded weight sum), `in`
  ranges and `by:`, `vce(jackknife)` and `vce(bootstrap)` through the prefix commands, GMM `wmatrix()`,
  `igmm` and `vce(unadjusted)`, HAC with a Bartlett kernel, and `e(J)`, `e(W)` and `e(S)`. Collinear
  regressors and instruments are omitted as Stata omits them, and the specifications Stata refuses
  (an endogenous regressor among the excluded instruments without `perfect`, a variable both exogenous
  and endogenous, the dependent variable among the regressors) are refused with Stata's return codes.
- The official `xtivreg` is computed in PIET: fixed-effects, between-effects, random-effects (G2SLS and
  EC2SLS) and first-differences estimators, with their `e()`, first stages and display.
- `ivprobit` and `ivtobit` take frequency, importance and probability weights and post Stata's stored
  results, including `r(table)`. `ivtobit` gains its two-step form, `first`, `iterate()`, `in` and
  `by:`. A separated or non-concave fit now runs to its limit and ends r(430), as Stata's does.
- The `jackknife` prefix defaults to the command's `_b`, takes `cluster()`, `mse`, `double`, `eclass`,
  `rclass` and `n()`, and deletes from an r-class command's own `if` and `in` rows.

**Estimation: quantile, nonlinear and GMM**

- `qreg` computes every variance estimator natively: the density methods (fitted, residual, kernel),
  the bandwidth rules (`hsheather`, `bofinger`, `chamberlain`) and the kernels, for `vce(iid)` and
  `vce(robust)`, with frequency, importance and probability weights, `in` and `by:`. On problems whose
  optimum is not unique it now lands on the vertex Stata's simplex ends on and prints Stata's
  "alternate solutions" note under the same conditions. `margins, dydx()` after `qreg` is answered.
  Its side fits run concurrently within the thread budget.
- `nl` follows Stata's iteration: its derivative step, its iteration count and convergence rule
  (`e(ic)`, `e(converged)`), the variance family `gnr`, `robust`, `cluster`, `hc2` and `hc3`, all four
  weight types, `lnlsq()`, `variables()`, `iterate()`, `noconstant`, `hasconstant()`, `in`, `by:`,
  `vce(bootstrap)`, Stata's shipped substitutable-expression programs, Stata's `e()` and `r(table)`.
  The option checks and return codes are Stata's.
- `gmm`: `vce(bootstrap)` runs through the bootstrap prefix and takes `level()`, `nodots` and the `bs`
  spellings; `by:` and `bysort:` are served; `e(seed)` and `e(scoreby)` stay hidden as in Stata.

**Stored results, confidence levels and estimates**

- `estimates save` and `estimates use` now carry the whole `e()` as Stata's file does: the fit's stored
  results and the names posted over them are written with the model and put back on `use`. `regress`
  now keeps `e(title)`, `e(model)` and `e(ll)` through a round trip. Older saved files still read.
- `set level` is honoured. It was ignored by `regress`, `logit`, `probit`, `xtreg` and 22 more fits
  that take `level()`, which printed 95% limits; with `level(90)` typed, most headed their 90% limits
  "[95% conf. interval]". Every coefficient table now states the level it was built at. `margins`
  builds its intervals at `level()` (default `set level`) and `r(level)` and `r(table)` carry it;
  `stcox` passes `level()` on; `prais`, `reg3`, `xtlogit, fe` and `ppmlhdfe` take `level(#)`.
  `permute` and `jackknife ..., level(90):` no longer overwrite the session's level.
- `poisson` and `ppmlhdfe` now build their p-values and limits on the normal distribution, as Stata
  does (they used t(N - k) under the headings `z` and `P>|z|`).
- `ppmlhdfe` posts what the package posts beside its coefficients (`e(df)`, `e(df_a)`, `e(N_hdfe)`,
  `e(num_singletons)`, `e(ic)`, `e(rss)`, `e(absvars)`, `e(separation)` and others), keeps `_cons` when
  an absorbed variable spans a regressor, refuses unknown options with r(3498) and runs the extra
  iterations the package's stopping rule asks for. `newey` and `prais` take `in` ranges and `newey`
  takes `noconstant`.
- `boottest` posts `r(seed)` when no `seed()` is given; the `ivreghdfe` constant is kept in its WRE
  bootstrap and its confidence set is posted by test inversion.

**Data management and files**

- `mi` is rebuilt: the data styles and subcommands, `mi estimate` with Rubin's rules (unrestricted-FMI
  test, every equation's model test, the estimation-sample check), `mi impute regress`, `pmm`, `logit`,
  `ologit`, `chained` and `mvn`, `mi xeq`, `mi passive`, `mi describe, detail` and `mi test`. Counts,
  `r(rngstate)`, EM results and iteration counts are Stata's; see "Known gaps" for the imputed values.
- gtools: `gstats` `hdfe` (gtools' conjugate gradient, its stopping rule and `r(iter)`), `summarize`,
  `tabstat`, `transform`, `moving`, `range` and `winsor`; `gcollapse` and `fcollapse` options (`merge`,
  `freq`, `double`, `sumcheck`, `pool`, `rawstat()`); `greshape gather` and `spread`; `glevelsof` with
  `gen()` and its unsorted order; the Gini coefficient; weights in `gegen`; `fasterxtile`.
- `geonear` runs its own region search and posts what it leaves in `r()`; `spshape2dta` reads point
  shapefiles and the `spset` query is answered.
- File formats: `export` and `import sasxport5` and `sasxport8` (on the recorded examples PIET's files
  match Stata's byte for byte apart from time stamps), `import dbase` and `export dbase`'s limits,
  `xmlsave` and `xmluse`, `frames save` and `frames use` as a `.dtas` frameset, `export excel` with
  `cell()`, `locale()`, `keepcellfmt` and a `sheetmodify` that keeps every cell outside the exported
  range, `save, all` and `save, emptyok`, `filefilter` EBCDIC; `odbc` answers r(680).
- `reshape` remembers its definitions and takes `i`, `j`, `xij`, `xi`, `query` and `error` and `@`
  stubs. New or extended: `egen ma()`, `egen group, truncate()`, `missings table`, `misstable nested`,
  `mkspline` cubic splines, `splitsample, balance()`. `by:` prefixes now run `centile`, `distinct`,
  `mdesc`, `missings`, `assert` and `sample` per group. `if` and `in` are served by `decode`, `encode`,
  `sort`, `strdist`, `_pctile` and `sctorezone`.

**Data Browser, console and speed**

- `browse ... if` shows every selected row with its observation number, up to a 2,000,000-cell budget.
  `browse idx if idx > 100` on 750 rows used to show the first 50 of the 650 matching rows, numbered
  1 to 50. Also fixed in the grid: a slow or finished earlier browse could overwrite the current table,
  a selection longer than one page was treated as paged, a string label that looks like a number ("0")
  was looked up as a code, an empty selection kept the old cells, and horizontal scrolling redrew every
  row. A filtered result is not editable.
- `mi set` no longer shows a raw JSON line, and the `mi` subcommands that print nothing in Stata leave
  no output block.
- A do-file run no longer waits up to 100 ms after it has finished.
- Weighted percentiles share one forward pass and `xtile` assigns groups by binary search beyond 8 cut
  points: a weighted `xtile, nq(512)` went from 347 ms to 97 ms with the same results.
  `import delimited` of a 160,000-row file peaks at about 95 MB of memory where it peaked at about
  140 MB.
- The macOS disk image no longer carries the frontend's test files (15 MB), as the Linux package does.

**Changes that can move results you already have**

- `poisson` and `ppmlhdfe`: tables built on the normal distribution. On `auto.dta`,
  `poisson rep78 mpg weight` printed `_cons` p = 0.099 with limits [-.2451478, 2.792309]; it now prints
  0.094 and [-.2173069, 2.764468], which is what Stata prints.
- `set level`: tables of the fits listed above that you ran after `set level` now show that level.
- `ivreghdfe`: `e(rmse)` is `sqrt(rss/df_r)` as Stata posts it, not `sqrt(rss/N)`. In one of PIET's own
  reference runs it moves from 22.3955 to 23.9911 (`df_r` 820). `ivreg2` and `xtivreg2` are refit in
  PIET; on the same reference runs their coefficients, standard errors, intervals and statistics move
  by at most 7.5e-13 relative.
- `ivreg2` and `xtivreg`: base and omitted terms are posted with `b` and `se` 0, so `_b[]` and
  `_se[]` read 0 for them, as in Stata.
- `ivregress` and `ivreg` with frequency or importance weights are fitted as weights: `e(N)` is the
  (rounded) weight sum, non-integer importance weights are accepted, and negative or non-integer
  frequency weights are refused.
- `predict` after a stored first stage of `ivreg2`, `xtivreg2` or `ivreghdfe` now refuses by name. It
  worked in some plain `ivreg2` cases and gave a silently wrong answer in others.
- `nl` polishes its estimate to the least-squares minimum after Stata's iteration has converged, and
  builds the `gnr` variance on Stata's numerical derivative. On a linear model in PIET's own
  reference run the new coefficients equal the exact least-squares solution to the last bit; the old
  ones were 6.7e-14 and 1.86e-12 relative away. `e(ic)` and `e(converged)` still follow Stata's rule. A fit whose minimum cannot be
  resolved to full precision ends with a note and the best point reached.
- `qreg`: on designs with several optimal solutions the coefficients can move to the vertex Stata's
  simplex ends on.
- `ppmlhdfe` with weights runs the iterations the package's stopping rule asks for: in a recorded
  example `_cons` moves from .17564524769 to .17564528851, where Stata prints .1756453.
- A number stored as macro text rounds an exact decimal tie away from zero, as Stata does
  (1768.0289306640625 was held as ...062, Stata holds ...063).
- Seeded random draws: `sample` is drawn from Stata's stream and `rbinomial()` by Stata's inversion draw
  where the recorded Stata output identifies it (larger means are refused by name); `splitsample` takes
  a negative seed by its magnitude. A seeded run can select different observations than under A.2.0.
- `merge` leaves `r(N)` alone in `r()`, so other `r()` names read missing after it.
- `mi set M` refuses a resulting M below 0 or above 1000 (r(198)) instead of clamping it, and says when
  M is unchanged; `mi unregister` prints Stata's single note.
- `save` and `saveold` refuse a read-only existing file with r(608) and a folder that takes no new
  file with r(603), as Stata does.
- `gstats winsor` on an integer variable promotes the type (byte or int to float on a fraction, long to
  double) instead of refusing.

**Where PIET's last digits differ from Stata's on purpose.** When an exact (rational) computation of
Stata's own definition shows that PIET's stored number is closer to the exact answer than Stata's is,
PIET keeps its number and the cell is recorded as a named numeric difference; PIET is not made to copy
Stata's rounding and no tolerance is widened (rule 7 of `tests/eval/TOLERANCE.md`). Cases so far:
`ivregress gmm` on the `auto` data, where PIET is about 1e-13 from the exact answer and Stata's own
error is 2e-9 to 5e-9, `ivreg2`'s `e(F)` and two CUE fits; and `gmm`'s `e(V)`, which differs from
Stata's by 2e-7 to 3e-7 of the matrix maximum because Stata's `e(G)` is a finite-difference derivative
and PIET's is exact. In `nl` the stricter fit also keeps `e(b)` up to 1.9e-6 relative away from the
point where Stata's default stopping rule ends. Where Stata's optimizer stops early, PIET targets the
optimum, as the policy says.

**Known gaps**: 2,104 cells are still answered "not implemented" and 464 use commands PIET does not
have; the largest remaining refusal counts are in `regress` options (98 cells), `margins` (79),
`table` (69) and `codebook` (63). The register of differences found and not yet fixed lists 379
entries: 154 wrong answers, 69 wrong return codes or error texts, 74 refusals, 55 message differences
and 4 crashes, besides a handful of performance and tooling entries. Examples that matter to results:

- `predict` after `qreg`, `qreg2` and `nl`, and `predict`, `margins` and `estat` after several of the
  new IV commands, are incomplete.
- `gmm` and `nl` fail when the model equation comes from a macro (``gmm `e', instruments(x z)``); the
  same line typed out runs.
- `bootstrap _b, ...: gmm ...` (the prefix form) leaves `r(table)` with standard errors that are not
  the bootstrap's, with return code 0. `gmm, vce(bootstrap)` is correct.
- `heckman ..., noconstant`, and `zinb` with `exposure()`, `vce(cluster)` or an `if`, run all 300
  iterations and report no convergence although the fit has converged. This has been so since A.2.0.
- `mi impute` draws its values from PIET's own generator, so imputed values differ from Stata's even
  where the counts, `r(rngstate)` and the EM results agree.
- `nl`'s polish stops short of the minimum on a few fits (with a note), and silently 1.5e-7 to 9.8e-7
  off on fits that apply `float()` to a parameter.
- Writers other than `save` (`copy`, `outfile`, `filefilter`, `export delimited`, `export excel`,
  `zipfile`, `zipsave`) replace a read-only existing file where Stata refuses with r(608).
- `ivprobit` and `ivtobit` two-step forms refuse a regressor collinear with another (r(1)).
- After `ppmlhdfe` drops an absorbed category with no positive outcome, `e(sample)` is refused.
- `compress` with no data in memory answers r(3) "no dataset in use". The bundled
  `pangram_tour.do` runs it that way near its top, so that demo script shows one error block; the
  three `fatalities_tour` scripts run clean. This has been so since A.1.0.
- A perfectly separated `ivprobit` that runs to its iteration limit ends r(430) with Stata's log
  likelihood on every platform, but where it stalls is decided by rounding: an x86-64 build can keep
  the endogenous regressor's coefficient that Stata and the Apple-silicon build drop (`e(rank)` 6
  instead of 5, a very large standard error instead of a blank).

Stata's own example datasets (`sysuse auto` and others) are not bundled; PIET's own `fatalities` is.
Some Stata commands and options remain unsupported, and the policy lists its own follow-ups.

**Checks on this tree:** before publication, the full internal gate on the code of this release
(the application self-test, the ten wave answer books, 364 frozen
outputs, 112 engine unit tests, 148 correctness gates, 1,228 interface checks, registry, transport and
probe checks) passed. In GitHub Actions, as before: the build and tests on macOS, Windows and Ubuntu,
and the downloads built from the commit at this tag by `.github/workflows/release.yml`.

# PIET A.2.0 / CoBrA 1.2.0 — Stata command compatibility update

PIET expands support for GMM, frame management, postestimation, result tables,
and command options. Long `display` output now wraps in the console and in
plain-text logs. Stata's example datasets are permanently unavailable through
PIET's `sysuse`. `require` returns r(601) for unavailable packages.

The recorded Stata comparisons omit graph internals, timestamps, elapsed
times and serialization-dependent archive sizes as described in the
[compatibility policy](https://github.com/w4s7jksf68-ai/piet/blob/A.2.0/docs/piet/COMPATIBILITY-POLICY.md).
Some Stata commands and options remain unsupported. The policy also lists
follow-ups for eigenvector signs, temporary names, graph schemes, signed ranks,
table abbreviations and checksums.

Downloads are available for macOS arm64, Windows x64 and Ubuntu 24.04+ x86-64.
The release workflow builds each file from this repository at tag `A.2.0`.
SHA-256 files are provided alongside the downloads.

# PIET A.1.1 / CoBrA 1.1.0 — Linux desktop release

PIET A.1.1 adds Linux downloads alongside macOS and Windows. The computation
engine remains CoBrA 1.1.0; contracts A 1.27.0 and B 2.11.0 are unchanged.
Corresponding source: this repository at tag `A.1.1`.

**Linux downloads**

- Ubuntu 24.04 LTS or newer, x86-64 with SSE4.2 (roughly 2009 onward).
- `PIET-A.1.1-linux-x64.deb`: install with
  `sudo apt install ./PIET-A.1.1-linux-x64.deb`, then launch PIET from the
  application menu or run `piet`.
- `PIET-A.1.1-linux-x64.tar.xz`: extract the entire folder and run `./PIET`.
  Install its dependencies first with
  `sudo apt install libwebkit2gtk-4.1-0 libgtk-3-0 libopenblas0 liblapacke`.
- Both include the engine, frontend, sample dataset, teaching examples and
  licence notices. Each download has a SHA-256 file beside it.

The GTK desktop backend now opens and saves files through native dialogs,
loads the bundled interface's JavaScript modules and resolves its resources
from the executable's location. The x86-64 engine launcher selects OpenBLAS's
fixed Nehalem arithmetic path so CPU dispatch does not change the last step of
a nearly converged probit. Package dependencies enforce the tested Ubuntu
24.04 runtime floor; Ubuntu 22.04 is not supported.

Statistical algorithms, reference values and test tolerances are unchanged
from A.1.0. Its capabilities and known gaps remain as documented below.

**Validation of the Linux port:** 67 self-contained engine tests passed;
45 tests requiring unshipped private fixtures were skipped. The public smoke
test checked OLS against an independent solve, a .dta roundtrip and Hangul
paths/text. Native file-picker checks passed, and both extracted and installed
packages passed all 25 GUI-journey steps. macOS and Windows CI also passed.
The release workflow rebuilds the downloads from this tag and checks them
before publishing.

# PIET A.1.0 / CoBrA 1.1.0 — checked against 39,290 Stata 19.5 cells: 32,148 now match

The app reports PIET `A.1.0`, the engine CoBrA `1.1.0`; the engine contract moves to 1.27.0 and the
app contract to 2.11.0, both additive (nothing renamed or removed). Corresponding source: this
repository at tag `A.1.0`.

**What this release is.** On 2026-11-10 StataBE 19.5 ran 39,290 small do-files ("cells") covering
319 commands with their options, abbreviations, error cases and stored results, and everything it
printed and stored was kept. A.1.0 is the result of running PIET against every one of those cells and
repairing what differed. A cell matches when the return code, every stored result in `r()`, `e()`
and `s()` (within the tolerances of `tests/eval/TOLERANCE.md`) and, for display cells, the printed
text all agree with Stata's.

| cells | A.0.2 code | A.1.0 |
|---|---|---|
| match Stata | 18,526 | **32,148** |
| Stata runs it, PIET answers "not implemented in this version" | 8,699 | 3,872 |
| a stored number differs | 1,315 | 141 |
| Stata refuses it, PIET runs it | 2,469 | 301 |
| both refuse, with another return code | 1,785 | 240 |
| a stored result is missing, or a stored name or text differs | 3,830 | 741 |
| a command PIET does not have | 2,384 | 1,596 |

Both columns come from the same harness; two rules added during the work (values Stata itself cannot
reproduce, such as its internal data checksum and the addresses of graph objects, are not compared)
account for 122 of the new matches. 327 cells are not counted as targets: their Stata record is an artifact of the recording session
(state left by an earlier cell, a package that failed to install there) or a limit only Stata/BE has.
Outside them 32,114 of 38,963 cells match (82.4%).

**Estimation**

- `ivreg2`, `xtivreg2` and `ivreghdfe` post their whole set of stored results (fit statistics, F,
  Sargan/Hansen J, under- and weak-identification statistics, first-stage results). `reghdfe` posts
  `e(ic)` with two or more absorbed factors; `prais`, `xtreg, be`, `sureg` and `reg3` post what Stata
  posts.
- New: the random-effects `xtpoisson` model (gamma effects, Stata's default) with `vce(robust)`;
  `heckman` by full maximum likelihood (Stata's default) with `select(varlist)`, `predict`,
  `mills()` and `nshazard()`; `tobit, vce(cluster)` and `predict` after `tobit`.
- `ologit`, `oprobit` and `mlogit` take weights and `offset()`, and `predict` after them gives `xb`,
  `stdp` and `pr`. `mean` and `proportion` post their full results and take `over()`,
  `vce(cluster)`, standardization and `citype()`. `pca` and `sktest` take weights.
- `logit`, `probit` and the other maximum-likelihood fits publish `e(gradient)`, `e(ilog)` and ml's
  settings, and `tobit` follows Stata's ml iteration.
- `test`, `lincom` and `nlcom` now answer after fits the engine cannot re-fit (qreg, glm, ivregress
  GMM/LIML, xtreg re, sureg, the ml fits above), from the posted `e(b)` and `e(V)`.
- `level()` is honoured when abbreviated, down to `l(90)`.

**Tables and Settings**

- New setting, **Table size limits**: the largest one-way and two-way tables `tabulate` draws and the
  cells of `tabulate, summarize()`. Empty means Stata's limit, that of Stata/SE and MP (12,000 rows;
  1,200 x 80; 375 cells); type a larger number to raise one. No table may exceed 1,000,000 cells
  (200,000 with `summarize()`), which bounds memory.
- Large tables are built in linear time: a one-way table of 100,000 rows took 19 s and now takes 0.2 s.
- `table` and `tabstat` follow Stata in more forms (pages for a third dimension, `tabstat` options).

**Data, language, files, graphs**

- Many data-management commands now leave Stata's `r()` results (`egen`, `isid`, `ipolate`,
  `duplicates`, `contract`, `gsort`, `collapse`, `append`, the gtools family and others); new `char`
  command; `findname` selects as Stata does.
- `#delimit ;`, `set varabbrev off`, more extended macro functions, SMCL in `display`, the detail codes
  of `%t` display formats, more matrix functions, and a second `program define` of a standing
  program is refused (r(110)).
- `infile`, `infix` and `input` read lines as Stata does; `import delimited` reports the encoding Stata
  reports and posts its `r()`; `zipfile` and `zipsave` compress as zlib does.
- More options of `twoway`, `binscatter`, `coefplot` and `event_plot` are supported, and `by()` graphs
  draw one panel per group; `esttab` writes HTML and Markdown; `estimates table` takes its whole
  option set.
- Thousands of refusals now carry Stata's own return code and message, including the option
  abbreviations Stata accepts and refuses (measured from 13,520 cells).

**Changes that can move results you already have**

- `import delimited` stores a non-integer numeric column as `float`, as Stata does, unless you give
  `asdouble`.
- `heckman ..., twostep`: an observation that is selected but has a missing outcome now leaves the
  estimation sample, as Stata's `heckman` marks it out. Estimates on such data change.
- `table`: a Total margin is computed over the table's own rows (those with every dimension present).
- `frames reset` clears the data in memory.
- Where Stata/BE and Stata/SE-MP differ, PIET follows SE/MP: `set maxvar` is accepted and the
  `tabulate` limits are SE/MP's (adjustable in Settings).
- An option whose only effect is output the app cannot draw yet stays a named "not implemented"
  refusal instead of being accepted and silently ignored.

**Known gaps**: 3,872 cells are still answered "not implemented" and 1,596 use commands PIET does not
have. The differences found and not yet fixed are registered as defects, for example the order in
which `label list` lists value labels after `reshape wide`, and `tabulate a b, summarize(x)`, which
is computed but not drawn. Stata's own example datasets (`sysuse auto` and others) are not bundled;
PIET's own `fatalities` is.

**Code adopted from other projects** (listed in `THIRD_PARTY_NOTICES.txt`): zlib's deflate algorithm
(Zlib licence), so that `zipfile` / `zipsave` report the sizes Stata reports; ICU's charset-detection
tables (Unicode License v3), for `import delimited`'s encoding guess.

**Checks on this tree:** before publication, the full internal gate (application self-test, the ten
wave answer books, 339 frozen outputs, 112 engine unit tests, 148 correctness gates, registry,
transport and probe checks) passed. In GitHub Actions, as before: engine unit tests,
`tests/public_smoke.py` and the real-window `--ui-smoke` journey on macOS and Windows, and the
downloads built from the commit at this tag by `.github/workflows/release.yml`.

# PIET A.0.2 / CoBrA 1.0.2 — first Windows build; do-files open in their own folder

The app reports PIET `A.0.2`, the engine CoBrA `1.0.2`; contracts unchanged at
1.26.0 / 2.10.0. Corresponding source: this repository at tag `A.0.2`.

**New on every platform: do-files open in their own folder, unless you chose a
directory yourself.** PIET still starts in Documents. Choosing a do-file with Run .do
or Open do-file, dropping one on the window, or reopening one from Recent now moves
the working directory to that file's folder, and the Results pane says so, so a
relative `use "mydata.dta"` finds the data beside the do-file. Once you have run `cd`,
or if you set a default working directory in Settings, opening a do-file leaves the
directory alone, so a project that runs `code/analysis.do` from its root behaves as
in Stata. A `do FILE` you type or call from a script never moves it. To match Stata
fully, turn off **Open do-files in their own folder** in Settings.

**New: Windows 10/11 x64.** `PIET-A.0.2-setup.exe` installs the app and, if the machine
needs it, Microsoft's WebView2 Runtime. `PIET-A.0.2-windows-x64-portable.zip` runs
from any folder on a machine that already has WebView2, as Windows 11 does. Neither
is code-signed, so SmartScreen warns on first launch: see the README's "Download
for Windows".

The Windows build gives the same numbers on every CPU. Its linear algebra uses one
fixed set of OpenBLAS kernels (SSE4.2) rather than choosing by processor, because
choosing changed results on nearly separated logit and probit samples at about 1e-8.
The cost is speed on very large matrix work, compared with kernels tuned to a newer CPU.

Known differences from the macOS build, both named rather than hidden:

- `ustrregexra()` and `ustrregexm()` refuse a character above U+FFFF, such as an emoji,
  with r(199). Windows matches text in 16-bit units, so `.` would otherwise match half
  of such a character. Hangul and all other text through U+FFFF behave as on macOS.
- `sdid, vce(bootstrap)` standard errors can differ from the macOS build's in about the
  fourth significant digit for the same seed; the point estimate does not. A few
  resampled panels are near-degenerate, which makes those replicates sensitive to
  whether the CPU fuses `a*b + c` into one rounding step. The macOS build does and the
  Windows build, which targets CPUs without that instruction, does not.

Also fixed: a built tree on Windows now finds its own engine, and the engine's
x86-64 baseline is now applied on native Windows builds.

**Checks on this tree:** engine unit tests and `tests/public_smoke.py` (now including
Hangul folder and file names) on both macOS and Windows in GitHub Actions, where the
same 45 of 112 engine tests are skipped on both for lack of private fixtures; the
app's real-window `--ui-smoke` journey on both, now covering the do-file folder
behaviour through the drop path.

**Build provenance:** `.github/workflows/release.yml` built every download from the
commit at this tag: `scripts/build-macos.sh` with `scripts/package-macos-dmg.sh`, and
`scripts/build-windows.sh` with `scripts/package-windows.sh`. Verify downloads with the
attached `.sha256` files.

# PIET A.0.1 / CoBrA 1.0.1 — patch stamp of 2026-11-06 (tag `A.0.1`)

Patch cut of the official line: the same tree as the 2026-11-06 macOS build
below, now carrying the version strings that identify it (the app reports
PIET `A.0.1`, the engine CoBrA `1.0.1`; contracts unchanged at 1.26.0 / 2.10.0).
What changed since A.0.0 / 1.0.0: BUG-1939 (dev-tree paths resolve from the
executable; `sysuse` and the frontend were lost under a `-ffile-prefix-map`
build), BUG-1940 (`hausman` when V_b-V_B is not positive definite answered
chi2 ~ 1e16 or refused; now Stata's generalized-inverse rule with its note),
adoption declarations and SPDX headers across the tree, the demo tour
corrections, and the public packaging scripts. The `.dmg` on the release page
is rebuilt from this tag. Corresponding source: this repository at tag `A.0.1`.

# PIET A.0.0 / CoBrA 1.0.0 — macOS build of 2026-11-06 (tag `A.0.0-public-20261106`)

First downloadable build from the public tree: `PIET-A.0.0-20261106-macos-arm64.dmg`
on the release page, built with `scripts/build-macos.sh` + `scripts/package-macos-dmg.sh`
from the tagged commit on an Apple Silicon Mac (macOS 26.6, Xcode command-line
tools), ad-hoc signed, not notarized (see README, "Download for macOS").
The app reports PIET `A.0.0` and CoBrA `1.0.0`; the tree it was built from
includes the fixes landed after those version stamps (BUG-1939 dev-tree path
resolution, BUG-1940 `hausman` on a difference matrix that is not positive
definite, demo tour corrections), so the tag and commit on the release page,
not the version string alone, identify the build. Corresponding source: this
repository at the tag.

# PIET A.0.0 / CoBrA 1.0.0 — public source cut of 2026-11-06

This cut replaces the experimental 2026-10 source beta with the full current
source tree of PIET A.0.0 and CoBrA 1.0.0 (the compiled version strings), as
prepared for public distribution on 2026-11-06. The whole tree is replaced in
one commit on top of the beta's own public history; no private development
history, private oracle logs, licensed reference datasets, or internal
automation is included.

- Every statistical routine ships as the project's own implementation. Code
  adapted from GPL-compatible open-source projects is declared in
  `THIRD_PARTY_NOTICES.txt` and in a header comment of the file that carries it.
- Tests and self-test arms that depend on private oracle fixtures report
  themselves as declared skips in a public clone; the fixtures they name are
  not required to build or use the software.
- Corresponding source for any binary published on the release page is this
  repository at the release tag.

# PIET 1.0 Beta 1 — v1.0.0-beta.1 (historical)

The first public source snapshot (2026-10-12) with an Apple Silicon DMG. It
used a different version naming scheme and withheld several functions pending
provenance review; those functions are present in the current tree as the
project's own implementations.
