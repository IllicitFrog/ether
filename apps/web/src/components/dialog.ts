// In-app replacement for window.prompt: palette-styled modal with one input.

import { h } from '../dom';
import { icon, type IconName } from '../icons';

// Eye button inside a password box: reveal until clicked back. Shared by the
// login form, the vault gates and the chat key prompt.
export function eyeToggle(input: HTMLInputElement): HTMLElement {
  const toggle = h('button', {
    type: 'button',
    class: 'input-eye',
    title: 'Show password',
    'aria-label': 'Show password',
  }, icon('eye'));
  toggle.addEventListener('click', () => {
    const show = input.type === 'password';
    input.type = show ? 'text' : 'password';
    toggle.replaceChildren(icon(show ? 'eyeOff' : 'eye'));
    const label = show ? 'Hide password' : 'Show password';
    toggle.title = label;
    toggle.setAttribute('aria-label', label);
  });
  return h('div', { class: 'input-eye-wrap' }, input, toggle);
}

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

// Single modal for creating a space: name input + a tile grid for the kind,
// the same tile language as the office New-document picker.
export type SpaceKind =
  | 'files'
  | 'gallery'
  | 'board'
  | 'calendar'
  | 'recipe'
  | 'office'
  | 'contacts'
  | 'notes'
  | 'rss'
  | 'diagrams'
  | 'audio';

const SPACE_KINDS: Array<{ kind: SpaceKind; label: string; meta: string; glyph: IconName }> = [
  { kind: 'files', label: 'Files', meta: 'folders & documents', glyph: 'folder' },
  { kind: 'gallery', label: 'Gallery', meta: 'photos & videos', glyph: 'photo' },
  { kind: 'board', label: 'Board', meta: 'threads & replies', glyph: 'board' },
  { kind: 'calendar', label: 'Calendar', meta: 'events & date polls', glyph: 'calendar' },
  { kind: 'recipe', label: 'Recipes', meta: 'books, tags & scraping', glyph: 'recipe' },
  { kind: 'office', label: 'Office', meta: 'documents & spreadsheets', glyph: 'office' },
  { kind: 'contacts', label: 'Contacts', meta: 'people & linked accounts', glyph: 'contacts' },
  { kind: 'notes', label: 'Notes', meta: 'note cards & discussion', glyph: 'notes' },
  { kind: 'rss', label: 'Feeds', meta: 'rss news page', glyph: 'rss' },
  { kind: 'diagrams', label: 'Diagrams', meta: 'draw.io diagram editing', glyph: 'diagrams' },
  { kind: 'audio', label: 'Audio', meta: 'music with a shared player', glyph: 'audio' },
];

export function newSpaceDialog(): Promise<{ name: string; kind: SpaceKind } | null> {
  return new Promise((resolve) => {
    const input = h('input', { type: 'text', placeholder: 'Space name' }) as HTMLInputElement;
    let picked: SpaceKind = 'files';
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: { name: string; kind: SpaceKind } | null) => {
      backdrop.remove();
      resolve(value);
    };
    const tiles = SPACE_KINDS.map((kind) => {
      const tile = h('button', {
        type: 'button',
        class: `office-tile office-new-tile${kind.kind === picked ? ' picked' : ''}`,
        title: kind.meta,
      },
        h('span', { class: 'office-tile-icon' }, icon(kind.glyph)),
        h('span', { class: 'office-tile-name' }, kind.label),
        h('span', { class: 'office-tile-meta' }, kind.meta));
      tile.addEventListener('click', () => {
        picked = kind.kind;
        for (const other of tiles) other.classList.toggle('picked', other === tile);
      });
      return tile;
    });
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        const name = input.value.trim();
        if (!name) {
          errorBox.textContent = 'Please enter a space name.';
          return;
        }
        done({ name, kind: picked });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Name'), input),
      h('div', { class: 'field' }, h('label', null, 'Space type'),
        h('div', { class: 'office-new-grid kind-grid' }, ...tiles)),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Create space')));
    backdrop.append(h('div', { class: 'modal kind-modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'New space')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    input.focus();
  });
}
