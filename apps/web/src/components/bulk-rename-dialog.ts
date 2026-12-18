// Bulk rename: find & replace across the checked file names, with a live
// preview. A pattern containing * or ? switches to whole-name glob matching
// (* any run, ? one character) with $1..$9 capture tokens in the replace —
// names the pattern does not fully match pass through untouched. Plain text
// stays substring find & replace; an empty find prefixes every name. The
// obvious no-ops (nothing changes, empty result) are refused up front.

import { clear, h } from '../dom';

// Anchored glob -> RegExp with one capture group per wildcard, so $1..$9 in
// the replace string keep the matched runs (native replacement semantics;
// $$ already means a literal dollar).
const globRegex = (pattern: string): RegExp => {
  const source = pattern
    .replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
    .replace(/\\\*/g, '([\\s\\S]*?)')
    .replace(/\\\?/g, '([\\s\\S])');
  return new RegExp(`^${source}$`);
};

export function bulkRenameDialog(names: string[]): Promise<string[] | null> {
  return new Promise((resolve) => {
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: string[] | null): void => {
      backdrop.remove();
      resolve(value);
    };
    const find = h('input', { type: 'text', placeholder: 'Text to find' }) as HTMLInputElement;
    const replace =
      h('input', { type: 'text', placeholder: 'Replace with (empty removes it)' }) as HTMLInputElement;
    const wildcardHint = h('div', { class: 'p-muted bulk-rename-hint' },
      'wildcards: * any run of characters, ? one character — reuse what they matched with $1, $2…');
    const preview = h('div', { class: 'bulk-rename-preview' });

    let wildcardError = '';
    const renamed = (): string[] => {
      wildcardError = '';
      const pattern = find.value;
      if (!/[*?]/.test(pattern)) {
        return names.map((name) => name.replaceAll(pattern, replace.value));
      }
      const re = globRegex(pattern);
      const wildcards = (pattern.match(/[*?]/g) ?? []).length;
      const topRef = Math.max(0,
        ...[...replace.value.matchAll(/\$(\d)/g)].map((m) => Number(m[1])));
      if (topRef > wildcards) {
        wildcardError =
          `Replace uses $${topRef}, but the pattern only has ${wildcards} wildcard` +
          `${wildcards === 1 ? '' : 's'} — there is nothing for $${topRef} to keep.`;
        return names;
      }
      return names.map((name) => {
        const m = re.exec(name);
        return m === null ? name : name.replace(re, replace.value);
      });
    };

    // One row per selected file, always: unchanged names show as themselves
    // (muted), matched names show old → struck-through → new. The box
    // scrolls, so the full selection is visible from the first open.
    const renderPreview = (): void => {
      const next = renamed();
      clear(preview);
      for (let i = 0; i < names.length; i += 1) {
        if (next[i] !== names[i]) {
          preview.append(h('div', { class: 'bulk-rename-row' },
            h('span', { class: 'bulk-rename-from' }, names[i]),
            h('span', { class: 'bulk-rename-arrow' }, '→'),
            h('span', { class: 'bulk-rename-to' }, next[i])));
        } else {
          preview.append(h('div', { class: 'bulk-rename-row' },
            h('span', { class: 'bulk-rename-keep' }, names[i])));
        }
      }
      errorBox.textContent = wildcardError;
    };
    find.addEventListener('input', renderPreview);
    replace.addEventListener('input', renderPreview);
    renderPreview();

    const backdrop = h('div', { class: 'modal-backdrop' });
    backdrop.addEventListener('click', (event: Event) => {
      if (event.target === backdrop) done(null);
    });
    const apply = h('button', { class: 'btn primary', type: 'submit' }, 'Rename');
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (wildcardError) {
          errorBox.textContent = wildcardError;
          return;
        }
        const next = renamed();
        if (next.every((name, i) => name === names[i])) {
          errorBox.textContent = 'Nothing would change.';
          return;
        }
        if (next.some((name) => name === '' || name.includes('/'))) {
          errorBox.textContent = 'Names cannot be empty or contain “/”.';
          return;
        }
        done(next);
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Find'), find, wildcardHint),
      h('div', { class: 'field' }, h('label', null, 'Replace with'), replace),
      preview,
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        apply));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, `Rename ${names.length} items`)),
      form));
    document.body.append(backdrop);
    find.focus();
  });
}
