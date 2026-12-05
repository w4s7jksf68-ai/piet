// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// DOM suites for the window-level pieces: the native menu bar's description
// and its actions, text size steps, Settings ▸ Paths' Choose… buttons, the
// quit question for unsaved work, and the ui_state keys.
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';
import { JSDOM } from 'jsdom';

const HERE = dirname(fileURLToPath(import.meta.url));
const FE = resolve(HERE, '../..');

export default async function register({ suite, check, JS, dom }) {
  const doc = dom.window.document;
  const settle = (ms = 10) => new Promise(r => setTimeout(r, ms));
  const A = await import(JS('actions.js'));
  const M = await import(JS('menu-actions.js'));
  const S = await import(JS('settings.js'));
  const mod = A.IS_MAC ? { metaKey: true } : { ctrlKey: true };
  const press = (init) => doc.body.dispatchEvent(
    new dom.window.KeyboardEvent('keydown', { bubbles: true, cancelable: true, ...mod, ...init }));

  suite('a-shell: menu key equivalents come from the shortcut table', (ctx) => {
    const k = M.menuKey;
    check(ctx, JSON.stringify(k('Mod+N')) === '{"key":"n","shift":false,"alt":false}', '⌘N');
    check(ctx, JSON.stringify(k('Mod+Shift+S')) === '{"key":"s","shift":true,"alt":false}', '⌘⇧S keeps ⇧ as a modifier');
    check(ctx, JSON.stringify(k('Mod+Shift+/')) === '{"key":"?","shift":false,"alt":false}', '⌘⇧/ is ⌘? (the shifted character)');
    check(ctx, k('Mod+Enter') === null && k('Mod+End') === null && k('Shift+Tab') === null, 'named keys and chords without ⌘ have none');

    const spec = M.menuBarSpec();
    check(ctx, spec.map(m => m.title).join(',') === 'File,Edit,View,Data,Help', `menus in order (${spec.map(m => m.title)})`);
    const items = spec.flatMap(m => m.items).filter(i => !i.separator);
    check(ctx, items.every(i => i.action && i.label), 'every item has an action and a label');
    const keyed = items.filter(i => i.key);
    const wrong = keyed.filter(i => {
      const row = A.SHORTCUTS.find(s => s.action === i.action);
      const want = M.menuKey(row.keys);
      return row.scope || want.key !== i.key || want.shift !== i.shift;
    });
    check(ctx, wrong.length === 0, `every key equivalent is that action's global chord (${wrong.map(i => i.action)})`);
    const undo = items.find(i => i.action === 'data-undo-edit');
    check(ctx, undo && !undo.key, 'Undo Cell Edit carries no key: ⌘Z there works only in the grid');
    const byAction = Object.fromEntries(items.map(i => [i.action, i]));
    check(ctx, byAction['do-save'].key === 's' && byAction['do-save-as'].shift === true &&
      byAction['zoom-in'].key === '=' && byAction['view-graphs'].key === '4' && byAction['shortcuts-help'].key === '?',
      'File / View / Help chords as the table has them');
  });

  suite('a-shell: text size steps and the old small / medium / large values', (ctx) => {
    check(ctx, S.zoomPercent('small') === 90 && S.zoomPercent('medium') === 100 && S.zoomPercent('large') === 120,
      'old words read as 90 / 100 / 120');
    check(ctx, S.zoomPercent('135') === 135 && S.zoomPercent(null) === 100 && S.zoomPercent('133') === 100,
      'a step reads as itself; anything else is 100');
    check(ctx, S.zoomStep('100', 1) === 110 && S.zoomStep('large', 1) === 135 && S.zoomStep('80', -1) === 80 &&
      S.zoomStep('200', 1) === 200, 'one step up or down, held at 80 and 200');
  });

  // ── The app on the real index.html with a recording bridge ────────────────
  const html = readFileSync(resolve(FE, 'index.html'), 'utf8');
  const bodyHtml = html.slice(html.indexOf('>', html.indexOf('<body')) + 1, html.lastIndexOf('</body>'))
    .replace(/<script\b[\s\S]*?<\/script>/g, '');

  const appObs = await (async () => {
    const o = {};
    const calls = [];
    let folder = '/Users/someone/exports';
    dom.window.pietNative = {
      request: async (k, body) => {
        calls.push({ k, body });
        switch (k) {
          case 'varlist':       return { varlist: [], n_rows: 0, n_cols: 0 };
          case 'history':       return { history: [] };
          case 'version':       return { piet_version: '0.0.0-test', cobra_version: '0.0.0-test' };
          case 'settings.get':  return { default_export_dir: '', default_working_dir: '', scratch_path: '' };
          case 'dialog.open':   return body?.dir ? (folder ? { path: folder } : { cancelled: true }) : { cancelled: true };
          case 'command':       return { blocks: [{ type: 'echo', text: '. ' + body.cmd }] };
          case 'app.menu':      return { installed: true };
          case 'run_progress':  return { running: false, current_line: 0, total_lines: 0, current_cmd: '', elapsed_ms: 0 };
          default:              return {};
        }
      },
    };
    const sent = (k, pred = () => true) => calls.filter(c => c.k === k && pred(c.body));
    const $ = id => doc.getElementById(id);
    for (const k of ['piet-split', 'piet-font-size', 'piet-reopen-last-data']) localStorage.removeItem(k);
    doc.body.innerHTML = bodyHtml;
    const { init } = await import(JS('app.js'));
    await init();
    await settle();

    // The menu bar sent to the app, and every action in it registered.
    const menuCalls = sent('app.menu');
    o.menuSent = menuCalls.length;
    o.menuTitles = (menuCalls[0]?.body?.menus ?? []).map(m => m.title).join(',');
    o.unregistered = M.MENUS.flatMap(m => m.items).filter(a => a !== '-' && !A.hasAction(a));

    // Text size: the chords, the menu path and the Settings control move one setting.
    const root = doc.documentElement;
    const zoomState = () => [root.dataset.zoom ?? '', root.style.getPropertyValue('--ui-zoom'),
      localStorage.getItem('piet-font-size'), $('set-fontsize').value].join('|');
    press({ key: '=', code: 'Equal' });
    o.zoomIn = zoomState();
    press({ key: '+', code: 'Equal', shiftKey: true });
    o.zoomPlus = zoomState();
    window.pietRunAction('zoom-in');
    o.zoomMenu = zoomState();
    press({ key: '-', code: 'Minus' });
    o.zoomOut = zoomState();
    press({ key: '0', code: 'Digit0' });
    o.zoomReset = zoomState();
    $('set-fontsize').value = '175';
    $('set-fontsize').dispatchEvent(new dom.window.Event('change', { bubbles: true }));
    o.zoomSelect = zoomState();
    window.pietRunAction('zoom-reset');

    // View tabs (⌘1–⌘4) and the Data menu.
    const lit = () => [...doc.querySelectorAll('.view-tab.active')].map(t => t.dataset.view).join(',');
    press({ key: '2' });
    o.view2 = lit();
    press({ key: '4' });
    o.view4 = lit();
    press({ key: '1' });
    o.view1 = lit();
    const before = sent('command').length;
    press({ key: '3' });
    await settle(30);
    window.pietRunAction('data-describe');
    await settle(30);
    window.pietRunAction('data-edit');
    await settle(30);
    o.dataCmds = sent('command').slice(before).map(c => c.body.cmd).join(',');

    // Settings ▸ Paths: Choose… fills the field and waits for Apply.
    window.pietRunAction('settings');
    await settle(30);
    const btns = [...doc.querySelectorAll('[data-pick-folder]')];
    o.chooseFor = btns.map(b => b.dataset.pickFolder).join(',');
    o.chooseShown = btns.every(b => !b.hidden);
    btns.find(b => b.dataset.pickFolder === 'set-export-dir').click();
    await settle(30);
    o.folderAsked = sent('dialog.open', b => b?.dir === true).length;
    o.folderField = $('set-export-dir').value;
    o.applyMarked = $('settings-apply').textContent;
    folder = null;   // cancelled: the field keeps what it had
    btns.find(b => b.dataset.pickFolder === 'set-workdir').click();
    await settle(30);
    o.cancelKeeps = $('set-workdir').value === '';
    window.pietRunAction('settings');
    await settle(30);

    // The reopen-at-startup box is mirrored into ui_state.
    const box = $('set-reopen-data');
    const setsBefore = sent('settings.set', b => typeof b?.ui_state === 'string').length;
    box.checked = true;
    box.dispatchEvent(new dom.window.Event('change', { bubbles: true }));
    // The flush is debounced, and any other change on the way (the editor
    // keeping its tabs) moves it on: wait for it rather than a fixed time.
    const flushed = () => sent('settings.set', b => typeof b?.ui_state === 'string').length > setsBefore;
    for (let i = 0; i < 40 && !flushed(); i++) await settle(50);
    const lastSet = sent('settings.set', b => typeof b?.ui_state === 'string').pop();    o.uiStateReopen = lastSet ? JSON.parse(lastSet.body.ui_state)['piet-reopen-last-data'] : undefined;
    localStorage.removeItem('piet-reopen-last-data');

    // Quit: nothing unsaved quits at once; unsaved work asks first.
    const quits = () => sent('app.quit').map(c => String(c.body.quit)).join(',');
    let unsaved = false;
    A.registerUnsavedCheck(() => (unsaved ? 'analysis.do (unsaved)' : null));
    const unsavedBefore = A.unsavedWork().length;   // what the session itself holds
    if (unsavedBefore === 0) {
      await window.pietQuitRequested();
      o.quitClean = quits();
    }
    calls.length = 0;
    unsaved = true;
    window.pietQuitRequested();
    window.pietQuitRequested();   // asked again while the question is up
    await settle();
    const dialogs = doc.querySelectorAll('.quit-dialog');
    o.quitDialogs = dialogs.length;
    o.quitLists = [...(dialogs[0]?.querySelectorAll('li') ?? [])].map(li => li.textContent).includes('analysis.do (unsaved)');
    o.quitButtons = [...(dialogs[0]?.querySelectorAll('button') ?? [])].map(b => b.textContent).join(',');
    o.quitFocus = doc.activeElement?.dataset?.answer;
    o.quitAsking = quits();
    dialogs[0]?.querySelector('[data-answer="cancel"]')?.click();
    await settle();
    o.quitCancelled = quits() === 'false,false' && !doc.querySelector('.quit-dialog');
    window.pietQuitRequested();
    await settle();
    doc.querySelector('.quit-dialog [data-answer="quit"]')?.click();
    await settle();
    o.quitAnyway = quits();
    unsaved = false;

    doc.body.innerHTML = '';
    for (const k of ['piet-split', 'piet-font-size']) localStorage.removeItem(k);
    delete dom.window.pietNative;
    return o;
  })();

  suite('a-shell: the menu bar is sent to the app and every item runs something', (ctx) => {
    const a = appObs;
    check(ctx, a.menuSent === 1 && a.menuTitles === 'File,Edit,View,Data,Help', `app.menu sent once (${a.menuSent}: ${a.menuTitles})`);
    check(ctx, a.unregistered.length === 0, `every menu action is registered (missing: ${a.unregistered})`);
  });

  suite('a-shell: text size — chords, the menu and Settings ▸ Display stay in step', (ctx) => {
    const a = appObs;
    check(ctx, a.zoomIn === '110|1.1|110|110', `${A.formatKeys('Mod+=')} one step up (${a.zoomIn})`);
    check(ctx, a.zoomPlus === '120|1.2|120|120', `${A.formatKeys('Mod+Shift+=')} (the + key) too (${a.zoomPlus})`);
    check(ctx, a.zoomMenu === '135|1.35|135|135', `the menu's Larger Text (${a.zoomMenu})`);
    check(ctx, a.zoomOut === '120|1.2|120|120', `${A.formatKeys('Mod+-')} one step down (${a.zoomOut})`);
    check(ctx, a.zoomReset === '||100|100', `${A.formatKeys('Mod+0')} back to 100% with no attribute (${a.zoomReset})`);
    check(ctx, a.zoomSelect === '175|1.75|175|175', `the Settings control sets the same step (${a.zoomSelect})`);
  });

  suite('a-shell: view tabs ⌘1–⌘4 and the Data menu run ordinary commands', (ctx) => {
    const a = appObs;
    check(ctx, a.view2 === 'doedit' && a.view4 === 'graphics' && a.view1 === 'results',
      `⌘2 editor, ⌘4 graphics, ⌘1 results (${a.view2} / ${a.view4} / ${a.view1})`);
    check(ctx, a.dataCmds === 'browse,describe,edit', `⌘3, Describe and Data Editor run browse / describe / edit (${a.dataCmds})`);
  });

  suite('a-shell: Settings ▸ Paths — Choose… opens the folder chooser and fills the field', (ctx) => {
    const a = appObs;
    check(ctx, a.chooseFor === 'set-export-dir,set-workdir,set-scratch-path' && a.chooseShown,
      `a button beside each folder field, shown in the app (${a.chooseFor})`);
    check(ctx, a.folderAsked === 1 && a.folderField === '/Users/someone/exports', `dialog.open {dir:true} fills the field (${a.folderField})`);
    check(ctx, a.applyMarked === 'Apply •', `then waits for Apply (${a.applyMarked})`);
    check(ctx, a.cancelKeeps, 'a cancelled chooser leaves the field alone');
  });

  suite('a-shell: the reopen-at-startup box is kept in ui_state', (ctx) => {
    check(ctx, appObs.uiStateReopen === '1', `ui_state carries piet-reopen-last-data (${appObs.uiStateReopen})`);
  });

  suite('a-shell: quitting with unsaved work asks first', (ctx) => {
    const a = appObs;
    if (a.quitClean !== undefined) check(ctx, a.quitClean === 'true', `nothing unsaved: app.quit {quit:true} at once (${a.quitClean})`);
    check(ctx, a.quitDialogs === 1 && a.quitLists, `one question, listing what would be lost (${a.quitDialogs})`);
    check(ctx, a.quitButtons === 'Cancel,Quit anyway' && a.quitFocus === 'cancel', `Cancel / Quit anyway, Cancel focused (${a.quitButtons})`);
    check(ctx, a.quitAsking === 'false,false', `the app is told the page is asking, each time it asks (${a.quitAsking})`);
    check(ctx, a.quitCancelled, 'Cancel closes the question and does not quit');
    check(ctx, a.quitAnyway === 'false,false,false,true', `Quit anyway quits (${a.quitAnyway})`);
  });

  // ── index.html: the stylesheet and the text size before first paint ──────
  suite('a-shell: shell.css follows piet.css and the stored text size applies before first paint', (ctx) => {
    const links = [...html.matchAll(/<link rel="stylesheet" href="([^"]+)">/g)].map(m => m[1]);
    check(ctx, links.indexOf('css/shell.css') === links.indexOf('css/piet.css') + 1, `linked right after piet.css (${links})`);
    const paint = (stored) => {
      const page = new JSDOM(html.replace(/<script type="module"[\s\S]*?<\/script>/g, ''), {
        url: 'http://localhost/', runScripts: 'dangerously',
        beforeParse(w) { if (stored !== null) w.localStorage.setItem('piet-font-size', stored); },
      });
      const r = page.window.document.documentElement;
      return [r.dataset.zoom ?? '', r.style.getPropertyValue('--ui-zoom')].join('|');
    };
    check(ctx, paint('large') === '120|1.2' && paint('small') === '90|0.9', 'the old words still apply');
    check(ctx, paint('150') === '150|1.5' && paint('medium') === '|' && paint(null) === '|' && paint('999') === '|',
      'a step applies; 100, nothing stored or nonsense leave the base scale');
    const css = readFileSync(resolve(FE, 'css/shell.css'), 'utf8');
    check(ctx, /:root\[data-zoom\]\s*{[^}]*--fs-mono:\s*calc\(11px \* var\(--ui-zoom\)\)/.test(css), 'shell.css scales the type tokens');
  });
}
