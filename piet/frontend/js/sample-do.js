// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// The bundled sample do-file behind File ▾ > Open sample do-file (editor.js).
// It runs on the bundled `sysuse fatalities` data, and it was run through the
// engine end to end with no error. Change the commands only together with a
// new engine run and the DOM runner's checksum of this text.

export const SAMPLE_DO_TEXT = `* PIET sample do-file: beer taxes and traffic fatalities
* Press Run to execute the whole file, or highlight a few lines and
* press Run selection. Lines that start with * are comments.

clear all
sysuse fatalities, clear

* 1. Look at the data
describe
summarize fatal beertax unemp income

* 2. Build the outcome: traffic deaths per 10,000 residents
generate frate = fatal / pop * 10000
label variable frate "Traffic deaths per 10,000 residents"
summarize frate, detail
tabulate year

* 3. Pooled OLS, then with heteroskedasticity-robust standard errors
regress frate beertax
regress frate beertax unemp, vce(robust)

* 4. State fixed effects: compare each state with itself over time
egen statenum = group(state)
xtset statenum year
xtreg frate beertax unemp, fe vce(cluster statenum)

* 5. A picture (it also lands in the Graphics tab)
scatter frate beertax
`;
