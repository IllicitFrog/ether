// In-app replacement for window.prompt: palette-styled modal with one input.

import { h } from '../dom';

export function promptDialog(title: string, placeholder: string, initial = ''): Promise<string | null> {
  return new Promise((resolve) => {
    const input = h('input', { type: 'text', placeholder, value: initial }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: string | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        const value = input.value.trim();
        if (!value) {
          errorBox.textContent = 'Please enter a name.';
          return;
        }
        done(value);
      },
    },
      h('div', { class: 'field' }, h('label', null, title), input),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn', type: 'submit' }, 'OK')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, title)), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    input.focus();
  });
}
