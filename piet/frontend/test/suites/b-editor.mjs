// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// DOM suites for the do-file editor: Stata colouring, line edits, tabs,
// Save / unsaved state / the save-changes question, the reopened session,
// the line-number switch and the editor shortcuts.

import { readFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { JSDOM } from 'jsdom';

const __dirname = dirname(fileURLToPath(import.meta.url));

export default async function register({ suite, check, JS, dom }) {
  const H = await import(JS('editor-highlight.js'));
  const L = await import(JS('editor-lines.js'));
  const A = await import(JS('actions.js'));
  const { createEditorController } = await import(JS('editor.js'));
  const { initGutter } = await import(JS('gutter.js'));
  const { initWindowTitle, setWindowTitleBase } = await import(JS('window-title.js'));
  const { HTTPClient } = await import(JS('api.js'));
  const { SAMPLE_DO_TEXT } = await import(JS('sample-do.js'));
  const doc = dom.window.document;
  const settle = (ms = 15) => new Promise(r => setTimeout(r, ms));
  const noop = () => {};
  const mod = A.IS_MAC ? { metaKey: true } : { ctrlKey: true };

  // The editor markup is taken from the real index.html, so the ids and
  // controls tested here are the shipped ones.
  const shipped = new JSDOM(readFileSync(resolve(__dirname, '../../index.html'), 'utf8')).window.document;
  const editorMarkup = shipped.getElementById('doedit-overlay').outerHTML;

  // A fresh editor on a fresh DOM, with a recording client.
  function makeEditor({ client: clientOver = {}, overlayOpen = true } = {}) {
    doc.body.innerHTML = editorMarkup + '<span id="status-flash" hidden></span>';
    if (overlayOpen) doc.getElementById('doedit-overlay').classList.add('open');
    const rec = { saves: [], titles: [], flashes: [], runs: [], reads: [] };
    const client = {
      native: {},
      saveFile: async p => { rec.saves.push(p); return { ok: true, path: p.path || '/picked/chosen.do' }; },
      readDoFile: async path => { rec.reads.push(path); return { source: `* ${path}\n`, resolved_path: path }; },
      setWindowTitle: async t => { rec.titles.push(t); return { ok: true }; },
      ...clientOver,
    };
    initWindowTitle(() => client);
    setWindowTitleBase('PIET');   // no dataset in these fixtures
    initGutter();
    const layout = { dockSurface: noop, closeAllOverlays: noop, syncViewTabs: noop,
      _isOverlayOpen: () => overlayOpen, isSplitOn: () => true, onViewTabClick: noop };
    const ed = createEditorController({
      layout, isBusy: () => false, setBusy: noop,
      runDoSourceCore: async (src, label) => { rec.runs.push([src, label]); },
      flashStatus: m => rec.flashes.push(m), getClient: () => client, markUiStateDirty: noop,
    });
    ed.bindControls();
    const ta = doc.getElementById('doedit-text');
    const tabNames = () => [...doc.querySelectorAll('#doedit-tabs .doedit-tab')].map(t =>
      t.querySelector('.doedit-tab-name').textContent + (t.querySelector('.doedit-tab-dirty') ? ' ●' : '') +
      (t.classList.contains('active') ? ' [active]' : ''));
    const type = text => { ta.value = text; ta.dispatchEvent(new dom.window.Event('input', { bubbles: true })); };
    const answer = id => doc.querySelector(`.piet-dialog [data-answer="${id}"]`)?.click();
    return { ed, ta, rec, client, tabNames, type, answer };
  }

  // ── Stata colouring ──────────────────────────────────────────────────────
  const tok = text => H.tokenize(text).map(line => line.filter(([cls]) => cls).map(([cls, t]) => `${cls}:${t}`));
  suite('b-editor: Stata colouring marks comments, strings, macros, numbers and command words', (ctx) => {
    const t = tok([
      '* a star comment',
      'regress price mpg // why',
      'gen x1 = 1.5e3 + .5',
      'display "a // b" `"say "hi""\' `x\' ${g} $y',
      'quietly summarize price',
      'scalar u = x//y',
      '/* open',
      '   still */ summarize',
      'gen z = 1 ///',
      '    + 2 // regress',
      '* note ///',
      'still comment',
      'list',
    ].join('\n'));
    check(ctx, JSON.stringify(t[0]) === '["hl-com:* a star comment"]', `* at line start is a comment (${JSON.stringify(t[0])})`);
    check(ctx, JSON.stringify(t[1]) === '["hl-kw:regress","hl-com:// why"]', `command word and // comment (${JSON.stringify(t[1])})`);
    check(ctx, JSON.stringify(t[2]) === '["hl-kw:gen","hl-num:1.5e3","hl-num:.5"]', `numbers, not the digit in x1 (${JSON.stringify(t[2])})`);
    check(ctx, JSON.stringify(t[3]) === JSON.stringify(['hl-kw:display', 'hl-str:"a // b"', 'hl-str:`"say "hi""\'', "hl-mac:`x'", 'hl-mac:${g}', 'hl-mac:$y']),
      `strings (plain and compound) and local/global macros (${JSON.stringify(t[3])})`);
    check(ctx, JSON.stringify(t[4]) === '["hl-kw:quietly","hl-kw:summarize"]', `a prefix and the command after it (${JSON.stringify(t[4])})`);
    check(ctx, JSON.stringify(t[5]) === '["hl-kw:scalar"]', `// with no blank before it is not a comment (${JSON.stringify(t[5])})`);
    check(ctx, JSON.stringify(t[6]) === '["hl-com:/* open"]' && JSON.stringify(t[7]) === '["hl-com:   still */","hl-kw:summarize"]',
      `a block comment spans lines; the command after it is coloured (${JSON.stringify([t[6], t[7]])})`);
    check(ctx, JSON.stringify(t[9]) === '["hl-num:2","hl-com:// regress"]', `a /// continuation line is not a command start (${JSON.stringify(t[9])})`);
    check(ctx, JSON.stringify(t[11]) === '["hl-com:still comment"]' && JSON.stringify(t[12]) === '["hl-kw:list"]',
      `a * comment ending in /// carries on to the next line only (${JSON.stringify([t[11], t[12]])})`);
  });

  // The layer itself: built behind the textarea, escaped, and only the lines
  // around the view are drawn (fast on a long file).
  const hlObs = await (async () => {
    const { ta, type } = makeEditor();
    const o = {};
    o.wrapped = ta.parentElement.id === 'doedit-code' && !!doc.querySelector('#doedit-code > #doedit-hl > code');
    o.wrapOff = ta.getAttribute('wrap') === 'off';
    type('regress y x <b>\n');
    await settle();
    o.html = doc.querySelector('#doedit-hl code').innerHTML;
    const long = Array.from({ length: 5000 }, (_, i) => `gen v${i} = ${i} // line ${i}`).join('\n');
    const t0 = Date.now();
    type(long);
    await settle();
    o.ms = Date.now() - t0;
    o.drawnLines = doc.querySelector('#doedit-hl code').textContent.split('\n').length - 1;
    return o;
  })();
  suite('b-editor: the colour layer sits behind the textarea and draws only the lines in view', (ctx) => {
    check(ctx, hlObs.wrapped && hlObs.wrapOff, 'the textarea is wrapped in #doedit-code with #doedit-hl, and does not soft-wrap');
    check(ctx, hlObs.html.startsWith('<span class="hl-kw">regress</span> y x &lt;b&gt;'), `typed text is coloured and escaped (${hlObs.html.slice(0, 80)})`);
    check(ctx, hlObs.drawnLines > 0 && hlObs.drawnLines < 100, `a 5000-line file draws only a window of lines (${hlObs.drawnLines})`);
    check(ctx, hlObs.ms < 1000, `and settles quickly (${hlObs.ms} ms)`);
  });

  // ── Line edits ───────────────────────────────────────────────────────────
  suite('b-editor: comment toggle, indent and outdent work on whole lines', (ctx) => {
    check(ctx, L.toggleComment('a\n\n  b') === '// a\n\n//   b', 'comment every non-blank line');
    check(ctx, L.toggleComment('// a\n\n  // b') === 'a\n\n  b', 'uncomment when all are commented');
    check(ctx, L.toggleComment('// a\nb') === '// // a\n// b', 'a mixed block is commented');
    check(ctx, L.indentLines('a\n\nb') === '    a\n\n    b', 'indent skips blank lines');
    check(ctx, L.outdentLines('      a\n\tb\nc') === '  a\nb\nc', 'outdent removes up to four spaces or one tab');
    const s = 'one\ntwo\nthree';
    check(ctx, JSON.stringify(L.lineSpan(s, 5, 6)) === '{"start":4,"end":7}', 'a selection inside a line takes the whole line');
    check(ctx, JSON.stringify(L.lineSpan(s, 0, 4)) === '{"start":0,"end":3}', 'a selection ending at a line start does not take that line');
  });

  const lineObs = await (async () => {
    const { ta, type } = makeEditor();
    const o = {};
    const fire = init => A.handleShortcutKeydown({ ...init, target: ta, defaultPrevented: false, preventDefault() {} });
    type('use auto\nsummarize price\nlist');
    ta.setSelectionRange(2, 12);                       // lines 1-2
    fire({ key: '/', code: 'Slash', ...mod });
    o.commented = ta.value;
    o.selection = [ta.selectionStart, ta.selectionEnd];
    fire({ key: '/', code: 'Slash', ...mod });
    o.uncommented = ta.value;
    ta.setSelectionRange(ta.value.length - 1, ta.value.length - 1);   // caret on "list"
    fire({ key: '/', code: 'Slash', ...mod });
    o.caretLine = ta.value.split('\n')[2];
    o.caretAt = ta.selectionStart === ta.value.length - 1;
    ta.setSelectionRange(0, ta.value.length);
    fire({ key: ']', code: 'BracketRight', ...mod });
    o.indented = ta.value;
    fire({ key: '[', code: 'BracketLeft', ...mod });
    o.outdented = ta.value;
    ta.setSelectionRange(0, 0);
    ta.dispatchEvent(new dom.window.KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true }));
    o.tab = ta.value.split('\n')[0];
    ta.dispatchEvent(new dom.window.KeyboardEvent('keydown', { key: 'Tab', shiftKey: true, bubbles: true, cancelable: true }));
    o.shiftTab = ta.value.split('\n')[0];
    o.dirtyTitle = doc.getElementById('doedit-title').textContent;
    return o;
  })();
  suite('b-editor: ⌘/ ⌘] ⌘[ Tab and ⇧Tab edit the selected lines from the shortcut table', (ctx) => {
    check(ctx, lineObs.commented === '// use auto\n// summarize price\nlist', `⌘/ comments the selected lines (${JSON.stringify(lineObs.commented)})`);
    check(ctx, JSON.stringify(lineObs.selection) === '[0,30]', `the changed lines stay selected (${lineObs.selection})`);
    check(ctx, lineObs.uncommented === 'use auto\nsummarize price\nlist', '⌘/ again uncomments');
    check(ctx, lineObs.caretLine === '// list' && lineObs.caretAt, 'no selection: the caret line, caret kept in place');
    check(ctx, lineObs.indented === '    use auto\n    summarize price\n    // list', `⌘] indents (${JSON.stringify(lineObs.indented)})`);
    check(ctx, lineObs.outdented === 'use auto\nsummarize price\n// list', '⌘[ outdents');
    check(ctx, lineObs.tab === '    use auto' && lineObs.shiftTab === 'use auto', `Tab inserts four spaces, ⇧Tab outdents (${JSON.stringify([lineObs.tab, lineObs.shiftTab])})`);
    check(ctx, lineObs.dirtyTitle === 'Do-file Editor ●', `edits from code mark the tab unsaved (${lineObs.dirtyTitle})`);
  });

  // ── Tabs ─────────────────────────────────────────────────────────────────
  const tabObs = await (async () => {
    const { ed, ta, type, tabNames } = makeEditor();
    const o = {};
    ed.openDoSource('use a', '/d/a.do');               // replaces the empty Untitled tab
    o.first = tabNames();
    ed.openDoSource('use b', '/d/b.do');
    type('use b, clear');
    ta.setSelectionRange(3, 4);
    o.two = tabNames();
    o.title = doc.getElementById('doedit-title').textContent;
    doc.querySelector('#doedit-tabs .doedit-tab').click();   // back to a.do
    o.switched = [ta.value, tabNames()];
    ed.openDoSource('use b (disk)', '/d/b.do');         // already open, unsaved: kept
    o.reopenKeeps = [ta.value, ta.selectionStart, ta.selectionEnd];
    ed.openDoSource('use a (disk)', '/d/a.do');         // clean: refreshed from disk
    o.reopenRefresh = ta.value;
    A.runAction('do-next-tab');
    o.next = ta.value;
    A.runAction('do-prev-tab');
    o.prev = ta.value;
    A.runAction('do-new');
    o.afterNew = tabNames();
    A.runAction('do-new');
    o.newTwice = tabNames().length;
    doc.querySelector('#doedit-tabs .doedit-tab.active .doedit-tab-close').click();
    await settle();
    o.afterClose = tabNames();
    return o;
  })();
  suite('b-editor: tabs keep their own text, selection and unsaved state; reopening switches', (ctx) => {
    check(ctx, JSON.stringify(tabObs.first) === '["a.do [active]"]', `the first file takes the empty Untitled tab (${JSON.stringify(tabObs.first)})`);
    check(ctx, JSON.stringify(tabObs.two) === '["a.do","b.do ● [active]"]', `a second file gets its own tab; ● marks unsaved (${JSON.stringify(tabObs.two)})`);
    check(ctx, tabObs.title === 'Do-file Editor — b.do ●', `the editor title carries the name and ● (${tabObs.title})`);
    check(ctx, tabObs.switched[0] === 'use a' && tabObs.switched[1][0] === 'a.do [active]', 'clicking a tab switches the text');
    check(ctx, JSON.stringify(tabObs.reopenKeeps) === '["use b, clear",3,4]', `opening an unsaved open file switches to it and keeps text and selection (${JSON.stringify(tabObs.reopenKeeps)})`);
    check(ctx, tabObs.reopenRefresh === 'use a (disk)', 'opening a clean open file refreshes it');
    check(ctx, tabObs.next === 'use b, clear' && tabObs.prev === 'use a (disk)', 'next / previous tab');
    check(ctx, JSON.stringify(tabObs.afterNew) === '["a.do","Untitled [active]","b.do ●"]' && tabObs.newTwice === 3,
      `⌘N opens one empty Untitled tab after the active one (${JSON.stringify(tabObs.afterNew)})`);
    check(ctx, JSON.stringify(tabObs.afterClose) === '["a.do","b.do ● [active]"]', `× closes an empty tab without asking (${JSON.stringify(tabObs.afterClose)})`);
  });

  // ── Save, unsaved state, the question ────────────────────────────────────
  const saveObs = await (async () => {
    const o = {};
    const { ed, ta, type, rec, answer, tabNames } = makeEditor();
    type('display 1');
    o.windowDirty = rec.titles.at(-1);
    o.unsaved = A.unsavedWork().includes('Untitled (unsaved)');
    A.runAction('do-save');                              // untitled: the save panel
    await settle();
    o.firstSave = rec.saves[0];
    o.afterSave = [tabNames(), doc.getElementById('doedit-title').textContent, rec.titles.at(-1), rec.flashes.at(-1)];
    type('display 2');
    A.runAction('do-save');                              // has a file now: no panel
    await settle();
    o.secondSave = rec.saves[1];
    A.runAction('do-save-as');
    await settle();
    o.saveAs = rec.saves[2];
    // A failed write says so and stays unsaved.
    const failing = makeEditor({ client: { saveFile: async () => ({ type: 'error', message: 'disk full' }) } });
    failing.type('display x');
    failing.ed.saveTab();
    await settle();
    o.failed = [failing.rec.flashes.at(-1), failing.tabNames()];
    // The real mock client (no native shell) refuses honestly.
    const mock = new HTTPClient(true);
    const viaMock = makeEditor({ client: { saveFile: p => mock.saveFile(p), native: null } });
    viaMock.type('display m');
    viaMock.ed.saveTab();
    await settle();
    o.mock = [viaMock.rec.flashes.at(-1), viaMock.tabNames()];
    o.noWindowTitle = viaMock.rec.titles.length === 0;
    // Closing an unsaved tab asks: Cancel keeps it, Save saves then closes,
    // Don't save closes.
    const q = makeEditor();
    q.ed.openDoSource('use q', '/d/q.do');
    q.type('use q, clear');
    let closing = q.ed.closeTab();
    o.asked = !!doc.querySelector('.piet-dialog') && doc.querySelector('.piet-dialog').textContent.includes('“q.do”');
    q.answer('cancel');
    o.cancel = [await closing, q.tabNames()];
    closing = q.ed.closeTab();
    q.answer('save');
    o.save = [await closing, q.rec.saves.at(-1)?.path, q.tabNames()];
    q.ed.openDoSource('use r', '/d/r.do');
    q.type('use r, clear');
    closing = q.ed.closeTab();
    q.answer('discard');
    o.discard = [await closing, q.rec.saves.length, q.tabNames()];
    // ⌘W closes the active tab (through the same question).
    q.type('x');
    A.runAction('do-close-tab');
    o.cmdWAsks = !!doc.querySelector('.piet-dialog');
    q.answer('discard');
    await settle();
    // Open sample over an edited sample asks too; Don't save replaces it.
    const s = makeEditor();
    await s.ed.openSampleDoFile();
    s.type(SAMPLE_DO_TEXT + '\nlist in 1/5');
    o.sampleDirty = doc.getElementById('doedit-title').textContent;
    const again = s.ed.openSampleDoFile();
    o.sampleAsked = !!doc.querySelector('.piet-dialog');
    s.answer('discard');
    await again;
    o.sampleReplaced = [s.ta.value === SAMPLE_DO_TEXT, s.tabNames(), s.rec.flashes.at(-1)];
    return o;
  })();
  suite('b-editor: Save / Save As write through file.save and clear the unsaved mark', (ctx) => {
    check(ctx, saveObs.windowDirty === '● PIET', `an unsaved do-file puts ● in the window title (${saveObs.windowDirty})`);
    check(ctx, saveObs.unsaved, 'quitting would list the tab as unsaved');
    check(ctx, JSON.stringify(saveObs.firstSave) === JSON.stringify({ suggested_name: 'untitled.do', kind: 'do', text: 'display 1' }),
      `⌘S on an untitled tab asks where (no path) (${JSON.stringify(saveObs.firstSave)})`);
    check(ctx, JSON.stringify(saveObs.afterSave) === JSON.stringify([['chosen.do [active]'], 'Do-file Editor — chosen.do', 'PIET', 'Saved /picked/chosen.do']),
      `after saving: named tab, no ●, plain window title, a status note (${JSON.stringify(saveObs.afterSave)})`);
    check(ctx, saveObs.secondSave.path === '/picked/chosen.do' && saveObs.secondSave.text === 'display 2', 'the next ⌘S writes to the same file directly');
    check(ctx, !('path' in saveObs.saveAs), '⌘⇧S always asks where');
  });
  suite('b-editor: a failed save says so and stays unsaved', (ctx) => {
    check(ctx, saveObs.failed[0] === 'Could not save Untitled: disk full' && saveObs.failed[1][0] === 'Untitled ● [active]',
      `a write error (${JSON.stringify(saveObs.failed)})`);
    check(ctx, saveObs.mock[0] === 'Could not save Untitled: file save requires the native shell' && saveObs.mock[1][0] === 'Untitled ● [active]',
      `the browser mock client (${JSON.stringify(saveObs.mock)})`);
    check(ctx, saveObs.noWindowTitle, 'no native window, no window title call');
  });
  suite('b-editor: closing or replacing unsaved text asks Save / Don\'t save / Cancel', (ctx) => {
    check(ctx, saveObs.asked, 'closing an unsaved tab asks, naming the file');
    check(ctx, saveObs.cancel[0] === false && saveObs.cancel[1][0] === 'q.do ● [active]', `Cancel keeps the tab (${JSON.stringify(saveObs.cancel)})`);
    check(ctx, saveObs.save[0] === true && saveObs.save[1] === '/d/q.do' && JSON.stringify(saveObs.save[2]) === '["Untitled [active]"]',
      `Save writes the file, then closes (${JSON.stringify(saveObs.save)})`);
    check(ctx, saveObs.discard[0] === true && JSON.stringify(saveObs.discard[2]) === '["Untitled [active]"]',
      `Don't save closes without writing (${JSON.stringify(saveObs.discard)})`);
    check(ctx, saveObs.cmdWAsks, '⌘W goes through the same question');
    check(ctx, saveObs.sampleDirty === 'Do-file Editor — sample ●', `an edited sample is unsaved (${saveObs.sampleDirty})`);
    check(ctx, saveObs.sampleAsked && saveObs.sampleReplaced[0] && JSON.stringify(saveObs.sampleReplaced[1]) === '["sample [active]"]',
      `Open sample over an edited sample asks; Don't save reloads it (${JSON.stringify(saveObs.sampleReplaced)})`);
  });

  // ── Reopen at launch ─────────────────────────────────────────────────────
  const restoreObs = await (async () => {
    const o = {};
    const before = makeEditor();
    before.ed.openDoSource('use kept', '/d/kept.do');
    before.ed.openDoSource('use edited', '/d/edited.do');
    before.type('use edited, clear');
    before.ed.openDoSource('use gone', '/d/gone.do');
    A.runAction('do-new');
    before.type('display "scratch"');
    doc.querySelectorAll('#doedit-tabs .doedit-tab')[1].click();   // edited.do active
    before.ed.persistNow();
    o.mirrored = JSON.parse(localStorage.getItem('piet-editor-tabs'));
    const disk = { '/d/kept.do': 'use kept (newer)', '/d/edited.do': 'use edited' };
    const after = makeEditor({ client: { readDoFile: async path => {
      if (!(path in disk)) throw new Error('file.read: [bad_request] no such file');
      return { source: disk[path], resolved_path: path };
    } } });
    await after.ed.restoreTabs();
    o.tabs = after.tabNames();
    o.text = after.ta.value;
    doc.querySelectorAll('#doedit-tabs .doedit-tab')[0].click();
    o.keptText = after.ta.value;
    doc.querySelectorAll('#doedit-tabs .doedit-tab')[2].click();
    o.goneText = after.ta.value;
    o.goneTip = doc.querySelector('#doedit-tabs .doedit-tab.active').title;
    doc.querySelectorAll('#doedit-tabs .doedit-tab')[3].click();
    o.scratchText = after.ta.value;
    o.note = after.rec.flashes.at(-1);
    await after.ed.restoreTabs();                     // launch only: a second call does nothing
    o.once = after.tabNames().length;
    localStorage.removeItem('piet-editor-tabs');
    localStorage.removeItem('piet-editor-texts');
    return o;
  })();
  suite('b-editor: the open tabs come back at launch; a vanished file comes back as unsaved text', (ctx) => {
    const m = restoreObs.mirrored;
    check(ctx, m && m.active === 1 && m.tabs.length === 4 && m.tabs[0].path === '/d/kept.do' && !('text' in m.tabs[0]) &&
      m.tabs[1].dirty === true && m.tabs[1].text === 'use edited, clear' && m.tabs[3].text === 'display "scratch"',
      `the mirrored entry holds paths, unsaved flags and only the unsaved texts (${JSON.stringify(m)})`);
    check(ctx, JSON.stringify(restoreObs.tabs) === JSON.stringify(['kept.do', 'edited.do ● [active]', 'gone.do ●', 'Untitled ●']),
      `the same tabs, the same active one (${JSON.stringify(restoreObs.tabs)})`);
    check(ctx, restoreObs.text === 'use edited, clear', 'unsaved text is restored over the file');
    check(ctx, restoreObs.keptText === 'use kept (newer)', 'a clean file is read again from disk');
    check(ctx, restoreObs.goneText === 'use gone' && restoreObs.goneTip === 'Not found on disk: /d/gone.do',
      `a file that is gone keeps its last text, unsaved (${JSON.stringify([restoreObs.goneText, restoreObs.goneTip])})`);
    check(ctx, restoreObs.scratchText === 'display "scratch"', 'an untitled tab keeps its text');
    check(ctx, /^gone\.do could not be found/.test(restoreObs.note || ''), `and the status bar says so (${restoreObs.note})`);
    check(ctx, restoreObs.once === 4, 'restoring happens once');
  });

  // ── Line numbers switch, History send, run shortcuts ──────────────────────
  const miscObs = await (async () => {
    const o = {};
    localStorage.removeItem('piet-editor-gutter');
    const { ta, type, rec } = makeEditor();
    const toggle = doc.getElementById('doedit-gutter-toggle');
    const gutter = () => doc.getElementById('doedit-gutter');
    o.startOn = toggle.checked && !!gutter() && !gutter().hidden;
    toggle.checked = false;
    toggle.dispatchEvent(new dom.window.Event('change', { bubbles: true }));
    o.off = [gutter().hidden, localStorage.getItem('piet-editor-gutter')];
    toggle.checked = true;
    toggle.dispatchEvent(new dom.window.Event('change', { bubbles: true }));
    o.on = [gutter().hidden, localStorage.getItem('piet-editor-gutter')];
    type('one');
    doc.dispatchEvent(new dom.window.CustomEvent('piet:hist-send-doedit', { detail: { cmd: 'summarize price' } }));
    o.sent = [ta.value.split('\n').length, gutter().querySelectorAll('.gutter-line').length];
    const fire = init => A.handleShortcutKeydown({ ...init, target: ta, defaultPrevented: false, preventDefault() {} });
    ta.value = 'display "A"\ndisplay "B"';
    ta.setSelectionRange(12, 23);
    fire({ key: 'D', shiftKey: true, ...mod });
    await settle();
    fire({ key: 'Enter', ...mod });
    await settle();
    o.runs = rec.runs;
    return o;
  })();
  suite('b-editor: Line numbers switch, History send and the run shortcuts', (ctx) => {
    check(ctx, miscObs.startOn, 'line numbers start on (no stored setting)');
    check(ctx, miscObs.off[0] === true && miscObs.off[1] === '0', `switching off hides them at once and stores '0' (${miscObs.off})`);
    check(ctx, miscObs.on[0] === false && miscObs.on[1] === null, `switching on shows them and clears the key (${miscObs.on})`);
    check(ctx, miscObs.sent[0] >= 2 && miscObs.sent[0] === miscObs.sent[1], `History send refreshes the line numbers (${miscObs.sent})`);
    check(ctx, JSON.stringify(miscObs.runs) === JSON.stringify([['display "B"', 'do (selection)'], ['display "A"\ndisplay "B"', 'do (editor)']]),
      `⇧⌘D runs the selection, ⌘↩ the whole file (${JSON.stringify(miscObs.runs)})`);
  });

  // The open tabs in the app's ui_state: its 64 KB cap is UTF-8 bytes of a
  // blob that holds the tabs' JSON as a JSON string.
  const uiStateObs = await (async () => {
    const o = {};
    const S = await import(JS('editor-session.js'));
    const { createSettingsController } = await import(JS('settings.js'));
    const KEYS = [S.TABS_KEY, 'piet-editor-texts', 'piet-recent-files', 'piet-theme', 'piet-theme-follow-system', 'piet-font-size'];
    const saved = KEYS.map(k => localStorage.getItem(k));
    const bytes = s => new TextEncoder().encode(s).length;
    const mirrored = () => JSON.parse(localStorage.getItem(S.TABS_KEY)).tabs[0].text;
    // Hangul is 3 bytes a character, and a quote costs 4 bytes (\\\") twice encoded.
    const korean = '* 데이터 정리: "주의"\n';
    S.writeSession([{ path: null, label: 'Untitled', dirty: true, text: korean.repeat(1500) }], 0);
    o.koreanBig = [korean.repeat(1500).length, mirrored() === undefined];
    S.writeSession([{ path: null, label: 'Untitled', dirty: true, text: korean.repeat(600) }], 0);
    o.koreanSmall = mirrored() === korean.repeat(600);
    o.koreanSmallBytes = bytes(JSON.stringify({ [S.TABS_KEY]: localStorage.getItem(S.TABS_KEY) }));
    S.writeSession([{ path: null, label: 'Untitled', dirty: true, text: 'x'.repeat(20000) }], 0);
    o.asciiMirrored = mirrored()?.length === 20000;

    const sets = [];
    let refuse = 0;   // how many settings.set calls to refuse
    const client = {
      native: {},
      getSettings: async () => ({ ui_state: JSON.stringify({ [S.TABS_KEY]: '{"active":0,"tabs":[{"label":"Old"}]}', 'piet-theme': 'dark' }) }),
      setSettings: async p => { sets.push(p.ui_state); if (refuse-- > 0) throw new Error('settings.set: ui_state exceeds the 64 KB cap'); return {}; },
    };
    const settings = createSettingsController({
      getClient: () => client,
      layout: { closeAllOverlays() {}, syncViewTabs() {}, _isOverlayOpen: () => false },
      flashStatus() {},
    });
    // A tabs value written before the byte budget, too large with the rest.
    localStorage.setItem(S.TABS_KEY, JSON.stringify({ active: 0, tabs: [{ label: 'Untitled', dirty: true, text: '한'.repeat(15000) }] }));
    localStorage.setItem('piet-recent-files', JSON.stringify([{ path: '/data/' + 'r'.repeat(30000) + '.dta', kind: 'data' }]));
    settings._flushUiState();
    await settle();
    const first = JSON.parse(sets[0]);
    o.overCap = [sets.length, bytes(sets[0]) <= 65536, first['piet-recent-files'] === localStorage.getItem('piet-recent-files'),
      first[S.TABS_KEY] === '{"active":0,"tabs":[{"label":"Untitled","dirty":true}]}'];
    // Under the cap but refused anyway: tried again without the texts.
    localStorage.setItem('piet-recent-files', '[]');
    localStorage.setItem(S.TABS_KEY, JSON.stringify({ active: 0, tabs: [{ label: 'Untitled', dirty: true, text: 'short' }] }));
    sets.length = 0;
    refuse = 1;
    settings._flushUiState();
    await settle();
    o.retried = [sets.length, JSON.parse(sets[0])[S.TABS_KEY].includes('short'), JSON.parse(sets[1] ?? '{}')[S.TABS_KEY]];

    // At launch the native copy does not replace the tabs kept here.
    localStorage.removeItem('piet-theme-follow-system');
    localStorage.removeItem('piet-font-size');
    localStorage.setItem('piet-theme', 'light');
    const local = localStorage.getItem(S.TABS_KEY);
    await settings.hydrateUiState();
    o.hydrateKept = [localStorage.getItem(S.TABS_KEY) === local, localStorage.getItem('piet-theme')];
    localStorage.removeItem(S.TABS_KEY);
    await settings.hydrateUiState();
    o.hydrateFilled = localStorage.getItem(S.TABS_KEY);

    KEYS.forEach((k, i) => (saved[i] === null ? localStorage.removeItem(k) : localStorage.setItem(k, saved[i])));
    delete doc.documentElement.dataset.theme;
    return o;
  })();
  suite('b-editor: the tabs kept in ui_state fit its 64 KB in bytes, and never hold back the other keys', (ctx) => {
    const u = uiStateObs;
    check(ctx, u.koreanBig[1], `${u.koreanBig[0]} characters of Korean (over the byte budget) are kept on this machine only`);
    check(ctx, u.koreanSmall && u.koreanSmallBytes <= 24 * 1024 + 64, `a smaller Korean text is mirrored, within the budget (${u.koreanSmallBytes} bytes)`);
    check(ctx, u.asciiMirrored, '20,000 plain characters are mirrored');
    check(ctx, u.overCap[0] === 1 && u.overCap[1] && u.overCap[2] && u.overCap[3],
      `over 64 KB: one settings.set, under the cap, the other keys whole and the tabs without texts (${JSON.stringify(u.overCap)})`);
    check(ctx, u.retried[0] === 2 && u.retried[1] && u.retried[2] === '{"active":0,"tabs":[{"label":"Untitled","dirty":true}]}',
      `a refused settings.set is sent again without the texts (${JSON.stringify(u.retried)})`);
    check(ctx, u.hydrateKept[0] && u.hydrateKept[1] === 'dark', `at launch the local tabs stay and other keys come from the app (${JSON.stringify(u.hydrateKept)})`);
    check(ctx, u.hydrateFilled === '{"active":0,"tabs":[{"label":"Old"}]}', 'with no local tabs, the app\'s copy is used');
  });

  doc.body.innerHTML = '';
  initWindowTitle(() => null);
}
