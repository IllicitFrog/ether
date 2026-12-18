// Bulk rename: find & replace across the checked file names, with a live
// preview. An empty find means the replacement prefixes every name; the
// obvious no-ops (nothing changes, empty result) are refused up front.

import { clear, h } from '../dom';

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
    const preview = h('div', { class: 'bulk-rename-preview' });
    const renamed = (): string[] => names.map((name) => name.replaceAll(find.value, replace.value));

    const renderPreview = (): void => {
      const next = renamed();
      const changes: Array<[string, string]> = [];
      for (let i = 0; i < names.length; i += 1) {
        if (next[i] !== names[i]) changes.push([names[i], next[i]]);
      }
      clear(preview);
      if (changes.length === 0) {
        preview.append(h('div', { class: 'p-muted' }, 'No names change yet'));
        return;
      }
      const shown = changes.slice(0, 6);
      for (const [from, to] of shown) {
        preview.append(h('div', { class: 'bulk-rename-row' },
          h('span', { class: 'bulk-rename-from' }, from),
          h('span', { class: 'bulk-rename-arrow' }, '→'),
          h('span', { class: 'bulk-rename-to' }, to)));
      }
      if (changes.length > shown.length) {
        preview.append(h('div', { class: 'p-muted' },
          `and ${changes.length - shown.length} more`));
      }
    };
    find.addEventListener('input', renderPreview);
    replace.addEventListener('input', renderPreview);

    const backdrop = h('div', { class: 'modal-backdrop' });
    backdrop.addEventListener('click', (event: Event) => {
      if (event.target === backdrop) done(null);
    });
    const apply = h('button', { class: 'btn primary', type: 'submit' }, 'Rename');
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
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
      h('div', { class: 'field' }, h('label', null, 'Find'), find),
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
