// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Line edits for the do-file editor (comment toggle, indent, outdent) and the
// one helper that writes into the textarea so ⌘Z can undo it.

const INDENT = '    ';

/** Replace [start, end) of the textarea with `text` as one undoable edit.
 *  execCommand('insertText') goes through the browser's own editing, so it
 *  joins the native undo stack and fires 'input'; where it is missing (the
 *  DOM test harness) setRangeText does the same change without undo. */
export function replaceRange(ta, start, end, text) {
  if (start === end && text === '') return;
  ta.focus();
  ta.setSelectionRange(start, end);
  if (typeof document.execCommand === 'function'
      && document.execCommand(text === '' ? 'delete' : 'insertText', false, text)) return;
  ta.setRangeText(text, start, end, 'end');
}

/** The [start, end) of the whole lines the selection touches. A selection
 *  that ends at the very start of a line does not take that line. */
export function lineSpan(text, selStart, selEnd) {
  const start = text.lastIndexOf('\n', selStart - 1) + 1;
  const endAt = selEnd > selStart && text[selEnd - 1] === '\n' ? selEnd - 1 : selEnd;
  const nl = text.indexOf('\n', endAt);
  return { start, end: nl === -1 ? text.length : nl };
}

const isBlankLine = l => l.trim() === '';

/** "// " at the start of every non-blank line, or remove it when every
 *  non-blank line already starts with //. */
export function toggleComment(block) {
  const lines = block.split('\n');
  const filled = lines.filter(l => !isBlankLine(l));
  const allCommented = filled.length > 0 && filled.every(l => /^\s*\/\//.test(l));
  return lines.map(l => {
    if (isBlankLine(l)) return l;
    return allCommented ? l.replace(/^(\s*)\/\/ ?/, '$1') : '// ' + l;
  }).join('\n');
}

export function indentLines(block) {
  return block.split('\n').map(l => (isBlankLine(l) ? l : INDENT + l)).join('\n');
}

/** Remove up to four leading spaces, or one tab, from every line. */
export function outdentLines(block) {
  return block.split('\n').map(l => l.replace(/^( {1,4}|\t)/, '')).join('\n');
}

/** Apply a whole-line transform to the lines under the selection (or the
 *  caret line). A selection is widened to cover the changed lines; a bare
 *  caret keeps its place on the line. */
export function transformSelectedLines(ta, transform) {
  const text = ta.value;
  const selStart = ta.selectionStart ?? 0;
  const selEnd = ta.selectionEnd ?? selStart;
  const { start, end } = lineSpan(text, selStart, selEnd);
  const before = text.slice(start, end);
  const after = transform(before);
  if (after === before) return;
  replaceRange(ta, start, end, after);
  if (selEnd > selStart) {
    ta.setSelectionRange(start, start + after.length);
  } else {
    const firstLineDelta = after.split('\n')[0].length - before.split('\n')[0].length;
    const caret = Math.max(start, selStart + firstLineDelta);
    ta.setSelectionRange(caret, caret);
  }
}
