// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// DOM suites for the data side of the window: the Variables and History
// panes, the Data Editor (undo, sort, column widths, copy, go to), the view
// tabs while Settings or About is open, the unsaved-data question, the
// keyboard shortcuts list, the status bar facts and the global chords.
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';

const HERE = dirname(fileURLToPath(import.meta.url));
const FE = resolve(HERE, '../..');

export default async function register({ suite, check, JS, dom }) {
  const doc = dom.window.document;
  const settle = (ms = 10) => new Promise(r => setTimeout(r, ms));
  const A = await import(JS('actions.js'));
  const mod = A.IS_MAC ? { metaKey: true } : { ctrlKey: true };
  const key = (init) => new dom.window.KeyboardEvent('keydown', { bubbles: true, cancelable: true, ...init });
  const click = (el, init = {}) => el.dispatchEvent(new dom.window.MouseEvent('click', { bubbles: true, cancelable: true, ...init }));

  // ── Data grid on its own: a recording commit and a page reader ────────────
  const { VirtualizedGrid, cellEditLiteral } = await import(JS('grid.js'));
  const COLS = [
    { name: 'x',   dtype: 'float64', format: '%9.0g' },
    { name: 's',   dtype: 'factor' },
    { name: 'lab', dtype: 'float64', format: '%9.0g', value_labels: { 1: 'low', 2: 'high' } },
  ];
  const ROWS = () => [[1, 'alphabetical', 'low'], [null, 'b', 'high'], [3, 'c', 'low']];
  const browse = (extra = {}) => ({ n_rows_total: 3, columns: COLS, rows: ROWS(), editable: true, ...extra });

  const gridObs = await (async () => {
    const o = {};
    doc.body.innerHTML = '<span id="status-flash" hidden></span><div id="g1"></div><div id="g2"></div>';
    const flash = () => doc.getElementById('status-flash').textContent;
    const cmds = [];
    let fetches = 0;
    const grid = new VirtualizedGrid(doc.getElementById('g1'),
      async () => { fetches++; return { columns: COLS, rows: ROWS() }; },
      async (cmd) => {
        cmds.push(cmd);
        // The app refreshes the Variables pane after a data change, as here.
        doc.dispatchEvent(new dom.window.CustomEvent('piet:vars-updated'));
        return { ok: true };
      });
    await grid.load(browse());
    grid.show();
    const cell = (r, c) => doc.querySelector(`#g1 .browser-cell[data-row="${r}"][data-col="${c}"]`);
    const undoBtn = doc.querySelector('#g1 .browser-undo');
    async function edit(r, c, text) {
      click(cell(r, c));
      const input = cell(r, c).querySelector('input');
      const shown = input.value;
      input.value = text;
      input.dispatchEvent(new dom.window.Event('blur'));
      await settle();
      return shown;
    }

    // Item 6: undo
    o.undoDisabledAtStart = undoBtn.disabled;
    o.editShown = await edit(0, 0, '5');
    o.undoEnabledAfterEdit = !undoBtn.disabled;
    o.undoTitle = undoBtn.title;
    await grid.undoLastEdit(); await settle();
    o.numUndo = cmds.slice(-2);
    o.undoDisabledAfterUndo = undoBtn.disabled;

    await edit(0, 1, 'zz');
    await grid.undoLastEdit(); await settle();
    o.strUndo = cmds.slice(-2);
    o.strLiteral = cellEditLiteral({ dtype: 'factor' }, 'alphabetical').literal;

    o.labelShown = await edit(0, 2, '2');
    await grid.undoLastEdit(); await settle();
    o.labelUndo = cmds.slice(-2);

    await edit(1, 0, '7');
    const nBefore = cmds.length;
    await grid.undoLastEdit(); await settle();
    o.missingNoCommand = cmds.length === nBefore;
    o.missingFlash = flash();
    o.missingPopped = undoBtn.disabled;

    await edit(2, 0, '.a');
    await edit(2, 0, '9');
    await grid.undoLastEdit(); await settle();
    o.ownMissingUndo = cmds.at(-1);
    o.ownMissingLeft = !undoBtn.disabled;   // the .a edit itself is still there
    doc.dispatchEvent(new dom.window.CustomEvent('piet:vars-updated'));
    o.clearedByOtherChange = undoBtn.disabled;

    // Item 7: sort from the header menu
    await edit(0, 0, '4');
    const head0 = doc.querySelector('#g1 .browser-header-cell[data-col="0"]');
    click(head0);
    const menu = doc.querySelector('#g1 .browser-sort-menu');
    o.menuOpen = !menu.hidden;
    o.menuItems = [...menu.querySelectorAll('button')].map(b => `${b.textContent}|${b.title}|${b.disabled}`);
    const fetchesBefore = fetches;
    click(menu.querySelectorAll('button')[1]);
    await settle();
    o.sortCmd = cmds.at(-1);
    o.menuClosed = menu.hidden;
    o.sortMark = head0.querySelector('.browser-sort-mark').textContent;
    o.sortedClass = head0.classList.contains('col-sorted');
    o.sortClearedUndo = undoBtn.disabled;
    o.sortRefetched = fetches > fetchesBefore;
    doc.dispatchEvent(new dom.window.CustomEvent('piet:vars-updated'));
    doc.dispatchEvent(new dom.window.CustomEvent('piet:session-state', { detail: { sortedby: ['x', 's'] } }));
    o.sessionMarks = [0, 1, 2].map(c => doc.querySelector(`#g1 .browser-header-cell[data-col="${c}"] .browser-sort-mark`).textContent);

    // Item 7: column widths
    const handle = head0.querySelector('.browser-col-resize');
    handle.dispatchEvent(new dom.window.MouseEvent('pointerdown', { bubbles: true, cancelable: true, clientX: 100 }));
    handle.dispatchEvent(new dom.window.MouseEvent('pointermove', { bubbles: true, clientX: 150 }));
    handle.dispatchEvent(new dom.window.MouseEvent('pointerup', { bubbles: true, clientX: 150 }));
    handle.dispatchEvent(new dom.window.MouseEvent('pointermove', { bubbles: true, clientX: 400 }));
    o.dragHead = head0.style.minWidth;
    o.dragCell = cell(0, 0).style.minWidth;
    o.dragNoMenu = menu.hidden;
    const head1 = doc.querySelector('#g1 .browser-header-cell[data-col="1"]');
    head1.querySelector('.browser-col-resize').dispatchEvent(new dom.window.MouseEvent('dblclick', { bubbles: true }));
    o.fitWidth = parseFloat(head1.style.minWidth);
    const other = new VirtualizedGrid(doc.getElementById('g2'), async () => ({ columns: COLS, rows: ROWS() }), async () => ({ ok: true }));
    await other.load(browse());
    o.rememberedWidth = doc.querySelector('#g2 .browser-header-cell[data-col="0"]').style.minWidth;

    // Item 7: selection and copy
    await grid.load(browse({ editable: false }));   // a fresh result: nothing selected
    let copied = null;
    const realExec = doc.execCommand;
    doc.execCommand = () => { copied = doc.activeElement?.value ?? null; return true; };
    o.copyNothing = grid.copySelection();
    click(cell(0, 0));
    o.copyOne = grid.copySelection();
    await settle();
    o.copyOneFlash = flash();
    click(cell(1, 1), { shiftKey: true });
    o.copyRange = grid.copySelection();
    await settle();
    o.clipboardGot = copied;
    o.copyRangeFlash = flash();
    doc.querySelector('#g1 .browser-body').dispatchEvent(key({ key: 'ArrowRight', shiftKey: true }));
    o.copyWider = grid.copySelection();
    o.selectedCells = doc.querySelectorAll('#g1 .cell-selected').length;
    doc.execCommand = realExec;

    // Item 7: go to
    o.gotoOk = grid.gotoObservation(3);
    o.gotoActive = doc.querySelector('#g1 .cell-active')?.dataset.row;
    o.gotoBad = grid.gotoObservation(9);
    o.gotoBadFlash = flash();
    const field = doc.querySelector('#g1 .browser-goto input');
    field.value = '2';
    field.dispatchEvent(key({ key: 'Enter' }));
    o.gotoFieldRow = doc.querySelector('#g1 .cell-active')?.dataset.row;
    o.gotoFieldCleared = field.value === '';
    field.value = '12';
    field.dispatchEvent(key({ key: 'Escape' }));
    o.gotoEscCleared = field.value === '' && !doc.getElementById('g1').hidden;

    // A selection made with `if`: rows name their observations.
    await grid.load(browse({ windowed: true, obs: [2, 5, 9], editable: false }));
    o.ifGoto5 = grid.gotoObservation(5) && doc.querySelector('#g1 .cell-active')?.dataset.row === '1';
    o.ifGoto3 = grid.gotoObservation(3);
    click(doc.querySelector('#g1 .browser-header-cell[data-col="0"]'));
    o.windowedSortDisabled = [...doc.querySelectorAll('#g1 .browser-sort-menu button')].every(b => b.disabled);

    doc.body.innerHTML = '';
    return o;
  })();

  suite('c-data: Data Editor undo writes the old value back with replace … in N', (ctx) => {
    const g = gridObs;
    check(ctx, g.undoDisabledAtStart, 'Undo is disabled before any edit');
    check(ctx, g.undoEnabledAfterEdit && /Undo the edit of x in observation 1/.test(g.undoTitle), `Undo is enabled and says what it undoes (${g.undoTitle})`);
    check(ctx, JSON.stringify(g.numUndo) === JSON.stringify(['replace x = 5 in 1', 'replace x = 1 in 1']), `number: ${JSON.stringify(g.numUndo)}`);
    check(ctx, g.undoDisabledAfterUndo, 'the stack is empty again after one undo');
    check(ctx, JSON.stringify(g.strUndo) === JSON.stringify(['replace s = "zz" in 1', `replace s = ${g.strLiteral} in 1`]), `string: ${JSON.stringify(g.strUndo)}`);
    check(ctx, g.labelShown === '1' && JSON.stringify(g.labelUndo) === JSON.stringify(['replace lab = 2 in 1', 'replace lab = 1 in 1']),
      `value label: the edit starts from the code and undo writes the code back (${JSON.stringify(g.labelUndo)})`);
    check(ctx, g.missingNoCommand && g.missingPopped && /^Cannot undo exactly — x in observation 2/.test(g.missingFlash),
      `a missing old value is not guessed: no command, a plain message (${g.missingFlash})`);
    check(ctx, g.ownMissingUndo === 'replace x = .a in 3' && g.ownMissingLeft,
      `a value this grid wrote (.a) is known exactly (${g.ownMissingUndo})`);
    check(ctx, g.clearedByOtherChange, 'any other change to the data clears the undo list');
  });

  suite('c-data: column sort from the header menu runs sort / gsort and marks the column', (ctx) => {
    const g = gridObs;
    check(ctx, g.menuOpen && JSON.stringify(g.menuItems) === JSON.stringify(['Sort ascending|Runs sort x|false', 'Sort descending|Runs gsort -x|false']),
      `the menu offers both sorts (${JSON.stringify(g.menuItems)})`);
    check(ctx, g.sortCmd === 'gsort -x' && g.menuClosed, `descending runs gsort -x (${g.sortCmd})`);
    check(ctx, g.sortMark === '▼' && g.sortedClass, `the head shows ▼ (${g.sortMark})`);
    check(ctx, g.sortClearedUndo, 'sorting clears the undo list (observations moved)');
    check(ctx, g.sortRefetched, 'the pages are read again after the sort');
    check(ctx, JSON.stringify(g.sessionMarks) === JSON.stringify(['▲1', '▲2', '']), `the session's sort keys are marked in order (${JSON.stringify(g.sessionMarks)})`);
    check(ctx, g.windowedSortDisabled, 'a selection made with if/in cannot be sorted from the header');
  });

  suite('c-data: column widths — drag, double-click to fit, remembered by variable name', (ctx) => {
    const g = gridObs;
    check(ctx, g.dragHead === '150px' && g.dragCell === '150px', `dragging the edge 50px widens head and cells (${g.dragHead}, ${g.dragCell})`);
    check(ctx, g.dragNoMenu, 'dragging the edge does not open the sort menu');
    check(ctx, g.fitWidth >= 100 && g.fitWidth <= 140, `double-click fits the widest text (${g.fitWidth}px for 12 characters)`);
    check(ctx, g.rememberedWidth === '150px', `a new grid with the same variable keeps the width (${g.rememberedWidth})`);
  });

  suite('c-data: selection copies displayed values as tab-separated text', (ctx) => {
    const g = gridObs;
    check(ctx, g.copyNothing === null, 'nothing selected: nothing copied');
    check(ctx, g.copyOne === '1' && g.copyOneFlash === 'Copied 1 cell', `one cell (${JSON.stringify(g.copyOne)}, ${g.copyOneFlash})`);
    check(ctx, g.copyRange === '1\talphabetical\n.\tb' && g.clipboardGot === g.copyRange, `⇧-click range, missing shown as . (${JSON.stringify(g.copyRange)})`);
    check(ctx, g.copyRangeFlash === 'Copied 2 × 2 cells', g.copyRangeFlash);
    check(ctx, g.copyWider === '1\talphabetical\tlow\n.\tb\thigh' && g.selectedCells === 6,
      `⇧→ extends to the value-labelled column, copied as its label (${JSON.stringify(g.copyWider)})`);
  });

  suite('c-data: go to an observation (function, field, and an if selection)', (ctx) => {
    const g = gridObs;
    check(ctx, g.gotoOk && g.gotoActive === '2', 'observation 3 is row 3');
    check(ctx, g.gotoBad === false && /There is no observation 9 here — try 1 to 3/.test(g.gotoBadFlash), g.gotoBadFlash);
    check(ctx, g.gotoFieldRow === '1' && g.gotoFieldCleared, 'Enter in the Go to field moves and clears it');
    check(ctx, g.gotoEscCleared, 'Escape in the field clears it and leaves the grid open');
    check(ctx, g.ifGoto5 && g.ifGoto3 === false, 'in an if selection, observation numbers map to their rows');
  });

  // ── The app on the real index.html with a recording bridge ────────────────
  const html = readFileSync(resolve(FE, 'index.html'), 'utf8');
  const bodyHtml = html.slice(html.indexOf('>', html.indexOf('<body')) + 1, html.lastIndexOf('</body>'))
    .replace(/<script\b[\s\S]*?<\/script>/g, '');
  const cssText = readFileSync(resolve(FE, 'css/data.css'), 'utf8');

  const appObs = await (async () => {
    const o = {};
    const calls = [];
    const session = {
      cwd: '/Users/someone/projects/a-rather-long-study-name/data/2026/final', data_name: 'auto.dta',
      n_obs: 74, n_vars: 2, changed: false, sortedby: ['id', 'year'], xtset: { panelvar: 'id', timevar: 'year' },
    };
    let sessionRoute = true;
    const VARS = [
      { name: 'price', label: 'Price in US dollars', dtype: 'int', format: '%8.0gc' },
      { name: 'make', label: 'Make and model', dtype: 'factor', format: '%-18s' },
    ];
    dom.window.pietNative = {
      request: async (k, body) => {
        calls.push({ k, body });
        switch (k) {
          case 'varlist':       return { varlist: VARS, n_rows: 74, n_cols: 2 };
          case 'history':       return { history: [] };
          case 'version':       return { piet_version: '0.0.0-test', cobra_version: '0.0.0-test' };
          case 'session.state':
            if (!sessionRoute) throw { code: 'unknown_route', message: 'no such route' };
            return { ...session };
          case 'dialog.open':   return { path: null };
          case 'open':          return { action: 'open', varlist_after: VARS, n_rows_after: 74 };
          case 'command':       return { blocks: [{ type: 'echo', text: '. ' + body.cmd }] };
          case 'run_progress':  return { running: false, current_line: 0, total_lines: 0, current_cmd: '', elapsed_ms: 0 };
          default:              return {};
        }
      },
    };
    const count = (k, pred = () => true) => calls.filter(c => c.k === k && pred(c.body)).length;
    const isData = b => b?.exts === 'dta,csv,hbin';
    const $ = id => doc.getElementById(id);
    localStorage.removeItem('piet-reopen-last-data');
    localStorage.removeItem('piet-recent-files');
    localStorage.removeItem('piet-split');   // start from the single-view layout
    localStorage.setItem('piet-col-vars', '300px');
    doc.body.innerHTML = bodyHtml;
    const { init } = await import(JS('app.js'));
    await init();
    await settle();

    // Item 5: pane widths, tooltips, full History text
    o.savedWidth = $('app').style.getPropertyValue('--col-vars');
    o.cssDefaults = /--col-vars:\s*240px/.test(cssText) && /--col-history:\s*220px/.test(cssText);
    const links = [...html.matchAll(/<link rel="stylesheet" href="([^"]+)">/g)].map(m => m[1]);
    o.cssLinkedAfterPiet = links.indexOf('css/data.css') > links.indexOf('css/piet.css') && links.includes('css/piet.css');
    // The pane is filled by the app after a data change; this is that call.
    (await import(JS('panels.js'))).updateVariables(VARS);
    o.nameTip = doc.querySelector('#var-list-wrap td.vg-name')?.title;
    o.labelTip = doc.querySelector('#var-list-wrap td.vg-label')?.title;

    // Item 14: status bar facts
    o.cwdText = $('status-cwd').textContent;
    o.cwdTitle = $('status-cwd').title;
    o.cwdHidden = $('status-cwd').hidden;
    o.sortText = $('status-sort').textContent;
    o.xtText = $('status-xtset').textContent;
    o.changedHidden = $('status-changed').hidden;
    let copiedCwd = null;
    const realExec = doc.execCommand;
    doc.execCommand = () => { copiedCwd = doc.activeElement?.value ?? null; return true; };
    click($('status-cwd'));
    await settle();
    doc.execCommand = realExec;
    o.cwdCopied = copiedCwd;
    o.cwdFlash = $('status-flash').textContent;

    // A command refreshes it.
    const longCmd = 'regress price mpg weight length turn displacement gear_ratio foreign headroom trunk, vce(robust)';
    session.changed = true;
    session.sortedby = [];
    session.xtset = null;
    const stateBefore = count('session.state');
    $('cmd-input').value = longCmd;
    $('btn-run').click();
    await settle(30);
    o.refreshedAfterCommand = count('session.state') > stateBefore;
    o.changedShown = !$('status-changed').hidden;
    o.sortHiddenNow = $('status-sort').hidden && $('status-xtset').hidden;
    const histRow = [...doc.querySelectorAll('#hist-list .hist-cmd')].find(e => e.textContent.includes('regress'));
    o.histFull = histRow?.textContent === longCmd && histRow?.title === longCmd;

    // Item 12: replacing changed data asks first (menus, ⌘O); typed commands do not.
    o.unsaved = A.unsavedWork();
    const openItem = doc.querySelector('[data-action="open"]');
    const dataOpens = () => count('dialog.open', isData);
    const n0 = dataOpens();
    click(openItem);
    await settle();
    o.askedOnMenu = !!doc.querySelector('.data-replace-dialog') && dataOpens() === n0;
    o.dialogText = doc.querySelector('.data-replace-dialog')?.textContent ?? '';
    o.cancelFocused = doc.activeElement?.dataset?.answer === 'cancel';
    click(doc.querySelector('.data-replace-dialog [data-answer="cancel"]'));
    await settle();
    o.cancelKept = !doc.querySelector('.data-replace-dialog') && dataOpens() === n0;
    click(openItem);
    await settle();
    click(doc.querySelector('.data-replace-dialog [data-answer="continue"]'));
    await settle();
    o.continueOpened = !doc.querySelector('.data-replace-dialog') && dataOpens() === n0 + 1;
    doc.body.dispatchEvent(key({ key: 'o', ...mod }));
    await settle();
    o.chordAsks = !!doc.querySelector('.data-replace-dialog');
    doc.querySelector('.data-replace-dialog').dispatchEvent(key({ key: 'Escape' }));
    await settle();
    o.escapeCancels = !doc.querySelector('.data-replace-dialog') && dataOpens() === n0 + 1;
    const sysuse = doc.querySelector('[data-run^="sysuse"]');
    o.sysuseItem = !!sysuse;
    if (sysuse) {
      const cmdsBefore = count('command');
      click(sysuse);
      await settle();
      o.sysuseAsks = !!doc.querySelector('.data-replace-dialog') && count('command') === cmdsBefore;
      click(doc.querySelector('.data-replace-dialog [data-answer="cancel"]'));
      await settle();
    }
    const typedBefore = count('command');
    $('cmd-input').value = 'use other';
    $('btn-run').click();
    await settle(30);
    o.typedNotAsked = !doc.querySelector('.data-replace-dialog') && count('command') === typedBefore + 1;
    session.changed = false;
    $('cmd-input').value = 'describe';
    $('btn-run').click();
    await settle(30);
    o.unsavedClean = !A.unsavedWork().some(w => /changed, not saved/.test(w));
    click(openItem);
    await settle();
    o.cleanOpensDirectly = !doc.querySelector('.data-replace-dialog') && dataOpens() === n0 + 2;

    // Moved chords: ⌘O opens data, ⌘⇧O does not; ⌘L focuses the command line; ⌘K clears Results.
    const d0 = dataOpens();
    doc.body.dispatchEvent(key({ key: 'o', ...mod }));
    await settle();
    o.cmdO = dataOpens() === d0 + 1;
    doc.body.dispatchEvent(key({ key: 'O', shiftKey: true, ...mod }));
    await settle();
    o.cmdShiftONotData = dataOpens() === d0 + 1;
    doc.body.focus();
    doc.body.dispatchEvent(key({ key: 'l', ...mod }));
    o.cmdL = doc.activeElement === $('cmd-input');
    o.blocksBeforeClear = doc.querySelectorAll('#console-body .block').length;
    doc.body.dispatchEvent(key({ key: 'k', ...mod }));
    o.blocksAfterClear = doc.querySelectorAll('#console-body .block').length;

    // Item 13: keyboard shortcuts list (⌘?, File ▾, About).
    doc.body.dispatchEvent(key({ key: '?', code: 'Slash', shiftKey: true, ...mod }));
    await settle();
    const help = doc.querySelector('.shortcuts-dialog');
    o.helpOpen = !!help;
    o.helpGroups = [...(help?.querySelectorAll('.shortcuts-h') ?? [])].map(h => h.textContent);
    o.helpHasUndo = !!help && [...help.querySelectorAll('tr')].some(tr =>
      tr.querySelector('kbd')?.textContent === A.formatKeys('Mod+Z') && /undo/i.test(tr.textContent));
    o.helpHasEnter = !!help && /Save the value and go down/.test(help.textContent);
    help?.dispatchEvent(key({ key: 'Escape' }));
    await settle();
    o.helpClosed = !doc.querySelector('.shortcuts-dialog');
    const menuItems = [...doc.querySelectorAll('[data-action="shortcuts-help"]')];
    o.helpLinks = menuItems.length;
    if (menuItems[0]) { click(menuItems[0]); await settle(); }
    o.helpFromMenu = !!doc.querySelector('.shortcuts-dialog');
    doc.querySelector('.shortcuts-dialog [data-answer="close"]')?.click();
    await settle();

    // Item 12: the reopen setting's checkbox.
    const box = $('set-reopen-data');
    o.reopenOffByDefault = box && !box.checked;
    box.checked = true;
    box.dispatchEvent(new dom.window.Event('change'));
    o.reopenStored = localStorage.getItem('piet-reopen-last-data');

    // Item 11: view tabs while Settings is open, and what comes back.
    const tabs = () => [...doc.querySelectorAll('.view-tab')].filter(t => t.classList.contains('active')).map(t => t.dataset.view).join(',');
    // The layout keeps its split state across boots in one page: toggle until it is off.
    click($('split-toggle'));
    if ($('split-toggle').getAttribute('aria-pressed') === 'true') click($('split-toggle'));
    click(doc.querySelector('[data-action="doedit"]'));
    o.t11doedit = tabs();
    click(doc.querySelector('[data-action="settings"]'));
    await settle();
    o.t11settings = tabs();
    click($('settings-close'));
    await settle();
    o.t11back = tabs();
    o.t11editorOpen = $('doedit-overlay').classList.contains('open');
    click(doc.querySelector('[data-action="about"]'));
    await settle();
    o.t11about = tabs();
    click($('about-close'));
    await settle();
    o.t11aboutBack = tabs();
    click($('split-toggle'));
    o.t11splitDocked = $('doedit-overlay').classList.contains('docked');
    click(doc.querySelector('[data-action="settings"]'));
    await settle();
    click($('settings-close'));
    await settle();
    o.t11splitBack = $('doedit-overlay').classList.contains('docked') && $('doedit-overlay').classList.contains('open');
    o.t11splitTabs = tabs();
    click($('split-toggle'));
    click(doc.querySelector('.view-tab[data-view="results"]'));
    await settle();

    // Item 5: variable search by name or label; Escape clears.
    const search = doc.querySelector('#var-list-wrap .var-search');
    o.searchPlaceholder = search?.placeholder;
    search.value = 'MODEL';
    search.dispatchEvent(new dom.window.Event('input'));
    o.searchByLabel = [...doc.querySelectorAll('#var-list-wrap td.vg-name')].map(td => td.textContent.trim()).join(',');
    let escapedOut = false;
    const outer = () => { escapedOut = true; };
    doc.addEventListener('keydown', outer);
    search.dispatchEvent(key({ key: 'Escape' }));
    doc.removeEventListener('keydown', outer);
    o.searchCleared = search.value === '' && doc.querySelectorAll('#var-list-wrap td.vg-name').length === 2 && !escapedOut;

    // Item 14: an app without the session.state route hides the facts quietly.
    sessionRoute = false;
    localStorage.removeItem('piet-reopen-last-data');
    localStorage.removeItem('piet-col-vars');
    doc.body.innerHTML = bodyHtml;
    let threw = null;
    try { await init(); await settle(); } catch (err) { threw = String(err); }
    o.noRouteNoThrow = threw === null;
    o.noRouteHidden = ['status-cwd', 'status-sort', 'status-xtset', 'status-changed'].every(id => $(id).hidden);
    const asked = count('session.state');
    $('cmd-input').value = 'describe';
    $('btn-run').click();
    await settle(30);
    o.noRouteAskedOnce = count('session.state') === asked;
    o.noRouteDefaultWidth = $('app').style.getPropertyValue('--col-vars') === '';

    // Item 12: reopen the last data file at startup (on), with a recent data file.
    sessionRoute = true;
    localStorage.setItem('piet-reopen-last-data', '1');
    localStorage.setItem('piet-recent-files', JSON.stringify([
      { path: '/fake/a.do', kind: 'do' }, { path: '/fake/last.dta', kind: 'data' }]));
    doc.body.innerHTML = bodyHtml;
    const opensBefore = count('open');
    await init();
    await settle();
    o.reopened = calls.filter(c => c.k === 'open').slice(opensBefore).map(c => c.body?.filepath);
    o.reopenBoxChecked = $('set-reopen-data').checked;

    localStorage.removeItem('piet-reopen-last-data');
    localStorage.removeItem('piet-recent-files');
    localStorage.removeItem('piet-split');
    doc.body.innerHTML = '';
    delete dom.window.pietNative;
    return o;
  })();

  suite('c-data: Variables and History panes — widths, one-line tooltips, full commands, search', (ctx) => {
    const a = appObs;
    check(ctx, a.cssDefaults && a.cssLinkedAfterPiet, 'data.css sets the default widths and is linked after piet.css');
    check(ctx, a.savedWidth === '300px', `a saved width wins over the default (${a.savedWidth})`);
    check(ctx, a.noRouteDefaultWidth, 'with no saved width, nothing is set inline (the default applies)');
    check(ctx, a.nameTip === 'price\nPrice in US dollars\nint · %8.0gc\nClick to rename', `name tooltip: ${JSON.stringify(a.nameTip)}`);
    check(ctx, a.labelTip?.startsWith('price\nPrice in US dollars\n'), 'label tooltip carries name, label and type');
    check(ctx, a.histFull, 'History shows the whole command, with it as the tooltip');
    check(ctx, a.searchPlaceholder === 'search name or label…', a.searchPlaceholder);
    check(ctx, a.searchByLabel === 'make', `search matches labels, case-insensitively (${a.searchByLabel})`);
    check(ctx, a.searchCleared, 'Escape clears the search and goes no further');
  });

  suite('c-data: status bar shows working directory, sort, xtset and changed from session.state', (ctx) => {
    const a = appObs;
    check(ctx, !a.cwdHidden && a.cwdText.startsWith('…/') && a.cwdText.length <= 48 && a.cwdText.endsWith('/2026/final'),
      `the directory is shortened from the left (${a.cwdText})`);
    check(ctx, a.cwdTitle.startsWith('/Users/someone/projects/a-rather-long-study-name/data/2026/final\n'), 'the tooltip has the full path');
    check(ctx, a.cwdCopied === '/Users/someone/projects/a-rather-long-study-name/data/2026/final' && a.cwdFlash === 'Copied the working directory',
      'clicking it copies the full path');
    check(ctx, a.sortText === 'sorted by: id year' && a.xtText === 'xtset id year' && a.changedHidden, `${a.sortText} · ${a.xtText}`);
    check(ctx, a.refreshedAfterCommand && a.changedShown && a.sortHiddenNow, 'a command refreshes the facts');
    check(ctx, a.noRouteNoThrow && a.noRouteHidden && a.noRouteAskedOnce, 'an app without the route hides the facts and stops asking');
  });

  suite('c-data: replacing changed data asks first; typed commands are not stopped', (ctx) => {
    const a = appObs;
    // (Other parts of the window add their own entries, e.g. unsaved do-files.)
    check(ctx, a.unsaved.filter(w => /changed, not saved/.test(w)).join('|') === 'auto.dta (changed, not saved)', `quit check: ${JSON.stringify(a.unsaved)}`);
    check(ctx, a.askedOnMenu && /auto\.dta has changed since it was last saved/.test(a.dialogText), 'File ▸ Open Data asks before the file picker');
    check(ctx, a.cancelFocused, 'Cancel has the focus');
    check(ctx, a.cancelKept, 'Cancel opens nothing');
    check(ctx, a.continueOpened, 'Continue goes on to the file picker');
    check(ctx, a.chordAsks && a.escapeCancels, '⌘O asks too; Escape cancels');
    check(ctx, a.sysuseItem && a.sysuseAsks, 'a sample-dataset menu item asks before running sysuse');
    check(ctx, a.typedNotAsked, 'a typed use command runs without the question');
    check(ctx, a.unsavedClean && a.cleanOpensDirectly, 'unchanged data: nothing to report, nothing asked');
    check(ctx, a.reopenOffByDefault && a.reopenStored === '1', 'the reopen setting is off by default and stored when ticked');
    check(ctx, JSON.stringify(a.reopened) === JSON.stringify(['/fake/last.dta']) && a.reopenBoxChecked,
      `with it on, startup opens the last data file (${JSON.stringify(a.reopened)})`);
  });

  suite('c-data: global chords moved into the action table', (ctx) => {
    const a = appObs;
    check(ctx, a.cmdO, `${A.formatKeys('Mod+O')} opens data`);
    check(ctx, a.cmdShiftONotData, `${A.formatKeys('Mod+Shift+O')} no longer opens data`);
    check(ctx, a.cmdL, `${A.formatKeys('Mod+L')} focuses the command line`);
    check(ctx, a.blocksBeforeClear > 0 && a.blocksAfterClear === 0, `${A.formatKeys('Mod+K')} clears Results (${a.blocksBeforeClear} → ${a.blocksAfterClear})`);
  });

  suite('c-data: keyboard shortcuts list', (ctx) => {
    const a = appObs;
    check(ctx, a.helpOpen, `${A.formatKeys('Mod+Shift+/')} opens the list`);
    check(ctx, a.helpGroups.includes('Data Editor cell') && a.helpGroups.length >= 5, `grouped (${a.helpGroups.join(', ')})`);
    check(ctx, a.helpHasUndo && a.helpHasEnter, 'it lists table chords with their keys and the context keys');
    check(ctx, a.helpClosed, 'Escape closes it');
    check(ctx, a.helpLinks === 2 && a.helpFromMenu, `File ▾ and About both link to it (${a.helpLinks})`);
  });

  suite('c-data: view tabs while Settings or About is open, and the view that comes back', (ctx) => {
    const a = appObs;
    check(ctx, a.t11doedit === 'doedit', `the editor tab is lit (${a.t11doedit})`);
    check(ctx, a.t11settings === '' && a.t11about === '', 'no view tab is lit while Settings or About covers the views');
    check(ctx, a.t11back === 'doedit' && a.t11editorOpen, `closing Settings brings the editor back (${a.t11back})`);
    check(ctx, a.t11aboutBack === 'doedit', `closing About brings it back too (${a.t11aboutBack})`);
    check(ctx, a.t11splitDocked && a.t11splitBack && a.t11splitTabs.split(',').includes('doedit'),
      `in split view the docked editor comes back docked (${a.t11splitTabs})`);
  });

  // ── Data Editor undo in the real app, around commands it did not issue ────
  // The fake engine answers `xtset id t` as the real one does: it sorts the
  // data and reports no data change (no data_mutation, no varlist_after), so
  // no piet:vars-updated reaches the grid. Observation 1 is another row after
  // it, so an undo recorded before must not be written.
  const undoAppObs = await (async () => {
    const o = {};
    const sent = [];
    const VARS = [{ name: 'id', dtype: 'float64', format: '%9.0g' }, { name: 'v', dtype: 'float64', format: '%9.0g' }];
    const columns = VARS.map((v, index) => ({ ...v, index }));
    const rows = [[3, 1], [2, 2], [1, 3]];
    const page = () => ({ type: 'browse', offset: 0, n_rows_total: 3, columns, rows: rows.map(r => [...r]) });
    let hold = null;   // while set, a replace waits for it
    dom.window.pietNative = {
      request: async (k, body) => {
        switch (k) {
          case 'varlist':      return { varlist: VARS, n_rows: 3, n_cols: 2 };
          case 'history':      return { history: [] };
          case 'browse':       return page();
          case 'run_progress': return { running: false, current_line: 0, total_lines: 0, current_cmd: '', elapsed_ms: 0 };
          case 'do_string':    sent.push(`do: ${body.source}`); return { blocks: [{ type: 'echo', text: '. ' + body.source }] };
          case 'command': {
            sent.push(body.cmd);
            const echo = { type: 'echo', text: '. ' + body.cmd };
            if (body.cmd === 'edit') return { blocks: [echo, { ...page(), limit: 3, editable: true }] };
            if (body.cmd === 'xtset id t') { rows.sort((a, b) => a[0] - b[0]); return { blocks: [echo] }; }
            const m = /^replace v = (\S+) in (\d+)$/.exec(body.cmd);
            if (m) {
              if (hold) await hold;
              rows[Number(m[2]) - 1][1] = Number(m[1]);
              return { blocks: [echo, { type: 'data_mutation', action: 'replace', varlist_after: VARS, n_rows_after: 3 }],
                       varlist_after: VARS };
            }
            return { blocks: [echo] };
          }
          default: return {};
        }
      },
    };
    localStorage.removeItem('piet-split');
    doc.body.innerHTML = bodyHtml;
    const { init } = await import(JS('app.js'));
    await init();
    await settle();
    const $ = id => doc.getElementById(id);
    const ov = $('browser-overlay');
    const cell = (r, c) => ov.querySelector(`.browser-cell[data-row="${r}"][data-col="${c}"]`);
    const undoBtn = () => ov.querySelector('.browser-undo');
    const flash = () => $('status-flash').textContent;
    const typed = async cmd => { $('cmd-input').value = cmd; $('btn-run').click(); await settle(30); };
    const openEdit = async () => { await typed('edit'); await settle(30); };
    const type = (r, c, v) => { click(cell(r, c)); const i = ov.querySelector('.cell-input'); i.value = v; return i; };
    const enter = async (r, c, v) => { type(r, c, v).dispatchEvent(key({ key: 'Enter' })); await settle(30); };
    const blur = async (r, c, v) => { type(r, c, v).dispatchEvent(new dom.window.Event('blur')); await settle(30); };
    const escapeEditor = () => ov.querySelector('.cell-input')?.dispatchEvent(key({ key: 'Escape' }));
    const since = n => sent.slice(n);

    await openEdit();
    o.opened = !ov.hidden && ov.querySelector('.browser-mode')?.textContent === 'EDIT';

    // ⌘Z in the editor Enter opened (nothing typed yet) undoes the committed edit.
    let n = sent.length;
    await enter(0, 1, '99');
    const next = ov.querySelector('.cell-input');
    o.nextEditorOpen = !!next && doc.activeElement === next;
    next.dispatchEvent(key({ key: 'z', code: 'KeyZ', ...mod }));
    await settle(30);
    o.enterUndo = since(n);
    o.enterUndoClosed = !ov.querySelector('.cell-input');
    // Once something is typed, ⌘Z is the field's own text undo.
    const typing = type(1, 1, '42');
    const z = key({ key: 'z', code: 'KeyZ', ...mod });
    n = sent.length;
    typing.dispatchEvent(z);
    await settle(30);
    o.typedZNative = !z.defaultPrevented && since(n).length === 0 && !!ov.querySelector('.cell-input');
    escapeEditor();

    // A typed command that reorders without a data change.
    await blur(0, 1, '99');
    o.undoBeforeXtset = !undoBtn().disabled;
    await typed('xtset id t');
    o.undoAfterXtset = undoBtn().disabled;
    n = sent.length;
    dom.window.pietRunAction('data-undo-edit');
    await settle(30);
    o.xtsetUndoSent = since(n);
    o.xtsetFlash = flash();

    // A menu command and a do-file editor run clear it as well.
    await openEdit();
    await blur(0, 1, '8');
    dom.window.pietRunAction('data-describe');
    await settle(30);
    o.menuCleared = undoBtn().disabled;
    await openEdit();
    await blur(0, 1, '9');
    $('doedit-text').value = 'isid id, sort';
    dom.window.pietRunAction('do-run');
    await settle(30);
    o.doRan = sent.includes('do: isid id, sort');
    o.doCleared = undoBtn().disabled;

    // ⌘Z and sort while an edit is still running are refused and lose nothing.
    await openEdit();
    await blur(0, 1, '7');                   // the first edit: v in 1, 9 -> 7
    let release;
    hold = new Promise(r => { release = r; });
    type(1, 1, '6').dispatchEvent(new dom.window.Event('blur'));   // the second, held
    await settle(10);
    o.busyHeld = sent.at(-1);
    n = sent.length;
    dom.window.pietRunAction('data-undo-edit');
    await settle(10);
    o.busyUndoFlash = flash();
    click(ov.querySelector('.browser-header-cell[data-col="1"]'));
    click(ov.querySelectorAll('.browser-sort-menu button')[0]);
    await settle(10);
    o.busySortFlash = flash();
    o.busySent = since(n);
    hold = null;
    release();
    await settle(30);
    n = sent.length;
    dom.window.pietRunAction('data-undo-edit');
    await settle(30);
    dom.window.pietRunAction('data-undo-edit');
    await settle(30);
    o.afterBusyUndo = since(n);

    doc.body.innerHTML = '';
    delete dom.window.pietNative;
    return o;
  })();

  suite('c-data: commands the grid did not issue clear its undo list (xtset reports no data change)', (ctx) => {
    const u = undoAppObs;
    check(ctx, u.opened, 'Data > Data Editor opened in EDIT');
    check(ctx, u.undoBeforeXtset && u.undoAfterXtset, 'a typed xtset id t clears the undo list though it sends no data change');
    check(ctx, u.xtsetUndoSent.length === 0 && u.xtsetFlash === 'No cell edit to undo',
      `undo after it writes nothing (${JSON.stringify(u.xtsetUndoSent)}, ${u.xtsetFlash})`);
    check(ctx, u.menuCleared, 'a menu command (Describe Data) clears it');
    check(ctx, u.doRan && u.doCleared, 'a do-file editor run clears it');
  });

  suite('c-data: ⌘Z in a cell editor opened by Enter undoes the edit just committed', (ctx) => {
    const u = undoAppObs;
    check(ctx, u.nextEditorOpen, 'Enter opened the cell below');
    check(ctx, JSON.stringify(u.enterUndo) === JSON.stringify(['replace v = 99 in 1', 'replace v = 1 in 1']) && u.enterUndoClosed,
      `nothing typed: the editor closes and the edit is undone (${JSON.stringify(u.enterUndo)})`);
    check(ctx, u.typedZNative, 'after typing, ⌘Z stays the field\'s own undo');
  });

  suite('c-data: undo and sort are refused while a grid edit is still running', (ctx) => {
    const u = undoAppObs;
    check(ctx, /^Not undone — another command is still running/.test(u.busyUndoFlash), u.busyUndoFlash);
    check(ctx, /^Not sorted — another command is still running/.test(u.busySortFlash), u.busySortFlash);
    check(ctx, u.busyHeld === 'replace v = 6 in 2' && u.busySent.length === 0,
      `only the running edit was sent (${u.busyHeld}; then ${JSON.stringify(u.busySent)})`);
    check(ctx, JSON.stringify(u.afterBusyUndo) === JSON.stringify(['replace v = 2 in 2', 'replace v = 9 in 1']),
      `both edits are still undoable afterwards (${JSON.stringify(u.afterBusyUndo)})`);
  });

  // A value label that reads as a number: undo writes the code, or refuses.
  const labelObs = await (async () => {
    const o = {};
    doc.body.innerHTML = '<span id="status-flash" hidden></span><div id="g3"></div>';
    const cols = [
      { name: 'one', dtype: 'float64', format: '%9.0g', value_labels: { 1: '5', 5: 'five' } },
      { name: 'two', dtype: 'float64', format: '%9.0g', value_labels: { 1: '5', 2: '5' } },
    ];
    const cmds = [];
    const grid = new VirtualizedGrid(doc.getElementById('g3'), async () => ({ columns: cols, rows: [['5', '5']] }),
      async cmd => { cmds.push(cmd); return { ok: true }; });
    await grid.load({ n_rows_total: 1, columns: cols, rows: [['5', '5']], editable: true });
    grid.show();
    const cell = c => doc.querySelector(`#g3 .browser-cell[data-row="0"][data-col="${c}"]`);
    for (const c of [0, 1]) {
      click(cell(c));
      const i = cell(c).querySelector('input');
      i.value = '7';
      i.dispatchEvent(new dom.window.Event('blur'));
      await settle();
      await grid.undoLastEdit();
      await settle();
    }
    o.cmds = cmds;
    o.flash = doc.getElementById('status-flash').textContent;
    doc.body.innerHTML = '';
    return o;
  })();

  suite('c-data: undo of a value-labelled cell whose label reads as a number', (ctx) => {
    const l = labelObs;
    check(ctx, JSON.stringify(l.cmds) === JSON.stringify(['replace one = 7 in 1', 'replace one = 1 in 1', 'replace two = 7 in 1']),
      `label "5" on code 1 writes 1 back; a label two codes share writes nothing (${JSON.stringify(l.cmds)})`);
    check(ctx, /^Cannot undo exactly — two in observation 1: its value label does not name exactly one code/.test(l.flash), l.flash);
  });
}
