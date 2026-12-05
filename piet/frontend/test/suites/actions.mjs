// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// DOM suites for js/actions.js: the action table, the shortcut matcher and the
// unsaved-work checks.

export default async function register({ suite, check, JS, dom }) {
  const A = await import(JS('actions.js'));
  const doc = dom.window.document;
  const key = (init) => new dom.window.KeyboardEvent('keydown', { bubbles: true, cancelable: true, ...init });

  suite('actions: registry runs registered actions and ignores unknown names', (ctx) => {
    let ran = 0;
    A.registerAction('test-action', () => { ran++; });
    check(ctx, A.hasAction('test-action') && A.runAction('test-action') === true && ran === 1, 'a registered action runs');
    check(ctx, A.runAction('no-such-action') === false, 'an unknown action reports false');
  });

  suite('actions: shortcut table has unique chords per scope and known groups', (ctx) => {
    const seen = new Set();
    let dup = null;
    for (const s of A.SHORTCUTS) {
      const id = (s.scope || 'global') + '|' + s.keys;
      if (seen.has(id)) dup = id;
      seen.add(id);
    }
    check(ctx, dup === null, `no chord is listed twice in one scope (${dup})`);
    check(ctx, A.SHORTCUTS.every(s => s.action && s.keys && s.label && s.group), 'every row has action, keys, label, group');
  });

  suite('actions: matchesKeys and formatKeys for macOS and other platforms', (ctx) => {
    check(ctx, A.matchesKeys(key({ key: 's', metaKey: true }), 'Mod+S', true), '⌘S on macOS');
    check(ctx, !A.matchesKeys(key({ key: 's', ctrlKey: true }), 'Mod+S', true), 'Ctrl+S is not ⌘S on macOS');
    check(ctx, A.matchesKeys(key({ key: 's', ctrlKey: true }), 'Mod+S', false), 'Ctrl+S elsewhere');
    check(ctx, !A.matchesKeys(key({ key: 'S', metaKey: true, shiftKey: true }), 'Mod+S', true), '⇧ makes it a different chord');
    check(ctx, A.matchesKeys(key({ key: '?', code: 'Slash', metaKey: true, shiftKey: true }), 'Mod+Shift+/', true), '⌘? matched by code');
    check(ctx, A.matchesKeys(key({ key: '}', code: 'BracketRight', metaKey: true, shiftKey: true }), 'Mod+Shift+]', true), '⌘⇧] matched by code');
    check(ctx, A.matchesKeys(key({ key: '/', code: 'Slash', metaKey: true }), 'Mod+/', true), 'US ⌘/');
    check(ctx, !A.matchesKeys(key({ key: '/', code: 'Slash', metaKey: true, shiftKey: true }), 'Mod+/', true),
      'US ⇧ on the / key is ⌘⇧/, not ⌘/, even if the event still says "/"');
    check(ctx, A.matchesKeys(key({ key: '+', code: 'Equal', metaKey: true, shiftKey: true }), 'Mod+Shift+=', true), 'US ⌘+ (⇧=)');
    check(ctx, A.matchesKeys(key({ key: '-', code: 'Minus', metaKey: true }), 'Mod+-', true), 'US ⌘-');
    check(ctx, A.formatKeys('Mod+Shift+S', true) === '⌘⇧S', 'macOS label');
    check(ctx, A.formatKeys('Mod+Shift+S', false) === 'Ctrl+Shift+S', 'other-platform label');
  });

  suite('actions: punctuation chords follow the character typed on other keyboard layouts', (ctx) => {
    // Which row a keydown runs, in the editor, as the dispatcher picks it.
    const first = (init) => A.SHORTCUTS.find(s => ['global', 'editor'].includes(s.scope || 'global') &&
      A.matchesKeys(key({ metaKey: true, ...init }), s.keys, true))?.action ?? null;
    // German: - sits where US has /, and / is ⇧7; = is ⇧0; + is its own key where US has ].
    check(ctx, first({ key: '-', code: 'Slash' }) === 'zoom-out', `German ⌘- is Smaller text (${first({ key: '-', code: 'Slash' })})`);
    check(ctx, first({ key: '/', code: 'Digit7', shiftKey: true }) === 'do-toggle-comment',
      `German ⌘/ (⇧7) comments lines (${first({ key: '/', code: 'Digit7', shiftKey: true })})`);
    check(ctx, first({ key: '=', code: 'Digit0', shiftKey: true }) === 'zoom-in', `German ⌘= (⇧0) is Larger text (${first({ key: '=', code: 'Digit0', shiftKey: true })})`);
    check(ctx, first({ key: '+', code: 'BracketRight' }) === null, `German ⌘+ does not indent (${first({ key: '+', code: 'BracketRight' })})`);
    // US keys keep their rows.
    check(ctx, first({ key: '/', code: 'Slash' }) === 'do-toggle-comment', 'US ⌘/ comments lines');
    check(ctx, first({ key: '?', code: 'Slash', shiftKey: true }) === 'shortcuts-help', 'US ⌘? is the shortcuts list');
    check(ctx, first({ key: '}', code: 'BracketRight', shiftKey: true }) === 'do-next-tab', 'US ⌘} is the next tab');
    check(ctx, first({ key: ']', code: 'BracketRight' }) === 'do-indent', 'US ⌘] indents');
  });

  // An open dialog (the "Save changes?" question, say) holds the app's actions.
  const dialogObs = await (async () => {
    const o = {};
    const { showDialog, isDialogOpen } = await import(JS('dialog.js'));
    const { createMenuActions } = await import(JS('menu-actions.js'));
    const mod = A.IS_MAC ? { metaKey: true } : { ctrlKey: true };
    let ran = 0;
    A.registerAction('test-behind-dialog', () => { ran++; });
    const answer = showDialog({ title: 'Save changes?', body: 'x', buttons: [{ id: 'cancel', label: 'Cancel' }], focus: 'cancel' });
    o.open = isDialogOpen();
    o.refused = A.runAction('test-behind-dialog') === false && ran === 0;
    let reachedDoc = false;
    const onDoc = () => { reachedDoc = true; };
    doc.addEventListener('keydown', onDoc);
    const w = key({ key: 'w', ...mod });
    doc.activeElement.dispatchEvent(w);
    const c = key({ key: 'c', ...mod });
    doc.activeElement.dispatchEvent(c);
    doc.removeEventListener('keydown', onDoc);
    o.wKept = w.defaultPrevented && !reachedDoc;
    o.cFree = !c.defaultPrevented;
    // The quit question is not stacked on it; the app hears the page is asking.
    const quits = [];
    const menus = createMenuActions({ getClient: () => ({ quitApp: q => quits.push(q) }) });
    let unsaved = true;
    A.registerUnsavedCheck(() => (unsaved ? 'behind-dialog.do (unsaved)' : null));
    menus.quitRequested();   // not awaited: a stacked question would wait for an answer
    await new Promise(r => setTimeout(r, 0));
    unsaved = false;
    o.dialogs = doc.querySelectorAll('.piet-dialog-backdrop').length;
    o.quits = quits.join(',');
    for (const b of doc.querySelectorAll('.piet-dialog [data-answer="cancel"]')) b.click();
    await answer;
    o.after = !isDialogOpen() && A.runAction('test-behind-dialog') === true && ran === 1;
    return o;
  })();

  suite('actions: nothing runs behind an open dialog, and it keeps its chords', (ctx) => {
    const d = dialogObs;
    check(ctx, d.open && d.refused, 'an action (the native menu path) does not run while the dialog is open');
    check(ctx, d.wKept, '⌘W stays in the dialog (no shortcut, no menu key equivalent)');
    check(ctx, d.cFree, '⌘C still copies');
    check(ctx, d.dialogs === 1 && d.quits === 'false', `quitting asks no second question (${d.dialogs} dialog; app.quit ${d.quits})`);
    check(ctx, d.after, 'once answered, actions run again');
  });

  suite('actions: keydown dispatch honours scope and leaves unregistered chords alone', (ctx) => {
    const box = doc.createElement('div');
    box.innerHTML = '<div data-shortcut-scope="editor"><textarea id="t-ed"></textarea></div>' +
      '<div data-shortcut-scope="grid" id="t-grid" tabindex="0"></div>';
    doc.body.appendChild(box);
    const calls = [];
    A.registerAction('do-toggle-comment', () => calls.push('comment'));
    A.registerAction('data-undo-edit', () => calls.push('undo'));
    const isMac = A.IS_MAC;
    const mod = isMac ? { metaKey: true } : { ctrlKey: true };
    const fire = (el, init) => A.handleShortcutKeydown({ ...init, target: el, defaultPrevented: false, preventDefault() {} });
    fire(doc.getElementById('t-ed'), { key: '/', code: 'Slash', ...mod });
    fire(doc.body, { key: '/', code: 'Slash', ...mod });
    check(ctx, calls.join(',') === 'comment', 'editor-scoped chord fires only inside the editor');
    const grid = doc.getElementById('t-grid');
    fire(grid, { key: 'z', ...mod });
    grid.dataset.cellEditing = '1';
    fire(grid, { key: 'z', ...mod });
    check(ctx, calls.join(',') === 'comment,undo', 'grid chord stands down while a cell is being edited');
    let prevented = false;
    A.handleShortcutKeydown({ key: 'p', ...mod, target: doc.body, defaultPrevented: false, preventDefault() { prevented = true; } });
    check(ctx, !prevented, 'a chord with no row is not swallowed');
    box.remove();
  });

  suite('actions: unsaved-work checks collect descriptions and survive a throwing check', (ctx) => {
    A.registerUnsavedCheck(() => null);
    A.registerUnsavedCheck(() => { throw new Error('broken'); });
    A.registerUnsavedCheck(() => 'analysis.do (unsaved)');
    const w = A.unsavedWork();
    check(ctx, w.length === 1 && w[0] === 'analysis.do (unsaved)', 'only real unsaved work is listed');
  });
}
