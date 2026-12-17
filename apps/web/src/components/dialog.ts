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

// In-app replacement for window.confirm: palette-styled modal with a danger
// action. Resolves true when confirmed.
export function confirmDialog(title: string, message: string, action = 'Delete'): Promise<boolean> {
  return new Promise((resolve) => {
    const done = (value: boolean) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const box = h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, title)),
      h('p', { class: 'p-muted' }, message),
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(false) }, 'Cancel'),
        h('button', { class: 'btn danger', type: 'button', onClick: () => done(true) }, action)));
    backdrop.append(box);
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(false);
    });
    document.body.append(backdrop);
    (box.querySelector('button.danger') as HTMLButtonElement | null)?.focus();
  });
}

// Single modal for creating a space: name input + space kind dropdown.
export type SpaceKind =
  | 'files'
  | 'gallery'
  | 'board'
  | 'calendar'
  | 'recipe'
  | 'office'
  | 'contacts';

export function newSpaceDialog(): Promise<{ name: string; kind: SpaceKind } | null> {
  return new Promise((resolve) => {
    const input = h('input', { type: 'text', placeholder: 'Space name' }) as HTMLInputElement;
    const kind = h('select', null,
      h('option', { value: 'files' }, 'Files — folders & documents'),
      h('option', { value: 'gallery' }, 'Gallery — photos & videos'),
      h('option', { value: 'board' }, 'Message board — threads & replies'),
      h('option', { value: 'calendar' }, 'Calendar — events & date polls'),
      h('option', { value: 'recipe' }, 'Recipe book — recipes, tags & scraping'),
      h('option', { value: 'office' }, 'Office — documents & spreadsheets'),
      h('option', { value: 'contacts' }, 'Contacts — people & linked accounts'),
    ) as HTMLSelectElement;
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: { name: string; kind: SpaceKind } | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        const name = input.value.trim();
        if (!name) {
          errorBox.textContent = 'Please enter a space name.';
          return;
        }
        done({ name, kind: kind.value as SpaceKind });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Name'), input),
      h('div', { class: 'field' }, h('label', null, 'Space type'), kind),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Create space')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'New space')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    input.focus();
  });
}
