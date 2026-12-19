// Notes space view: a two-pane workspace — stacked note titles on the left
// (hue-striped by author, flipped to the last editor's hue on a foreign
// edit), the open note's editor on the right. Editors collaborate: anyone
// with edit rights may write any card, and the last hand is recorded so a
// foreign edit shows in that editor's hue.

import { api, type Note } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog } from './dialog';
import { sharedTag } from './app-shell';
import { toast } from './toast';

// Deterministic per-name hue: the same person is the same color everywhere.
function hue(name: string): number {
  let acc = 0;
  for (let i = 0; i < name.length; i += 1) {
    acc = (acc * 31 + name.charCodeAt(i)) % 360;
  }
  return acc;
}

function when(created: string): string {
  const ts = Date.parse(created);
  if (Number.isNaN(ts)) return created;
  const secs = Math.max(0, (Date.now() - ts) / 1000);
  if (secs < 60) return 'just now';
  if (secs < 3600) return `${Math.floor(secs / 60)} min ago`;
  if (secs < 86400) return `${Math.floor(secs / 3600)} h ago`;
  return new Date(ts).toLocaleDateString();
}

export async function notesView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'notes' });
  const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New note');
  body.append(
    h('div', { class: 'recipe-head' },
      h('h1', { class: 'page-title' }, 'Notes'),
      sharedTag(spaceId),
      h('span', { class: 'spacer' }),
      newBtn));

  const listEl = h('div', { class: 'notes-list' });
  const pane = h('div', { class: 'notes-pane' });
  body.append(h('div', { class: 'notes-split' }, listEl, pane));

  let notes: Note[] = [];
  let selected: string | null = null; // survives refreshes; null = first note

  const refresh = async (): Promise<void> => {
    notes = (await api.listNotes(spaceId)).notes;
    await render();
  };

  // The card's hue follows its latest hand: the editor who last wrote it, or
  // its author when untouched.
  const handOf = (n: Note): string => n.edited_by ?? n.author;
  const cssHue = (name: string): string => `hsl(${hue(name)}, 52%, 52%)`;

  const render = async (): Promise<void> => {
    const byPin = (a: Note, b: Note): number =>
      Number(b.pinned) - Number(a.pinned) ||
      Date.parse(b.updated_at) - Date.parse(a.updated_at);
    const ordered = [...notes].sort(byPin);
    if (selected == null || !ordered.some((n) => n.id === selected)) {
      selected = ordered[0]?.id ?? null;
    }
    renderList(ordered);
    await renderPane();
    clear(main);
    main.append(body);
  };

  const renderList = (ordered: Note[]): void => {
    clear(listEl);
    const pinned = ordered.filter((n) => n.pinned);
    const rest = ordered.filter((n) => !n.pinned);
    const addRow = (n: Note): void => {
      const hand = handOf(n);
      const row = h('button', {
        class: `note-row${n.id === selected ? ' picked' : ''}`,
        type: 'button',
        title: n.title,
      },
        h('span', { class: 'note-row-strip', style: { background: cssHue(hand) } }),
        h('span', { class: 'note-row-text' },
          h('span', { class: 'note-row-title' }, n.title),
          h('span', { class: 'note-row-meta' },
            n.edited_by != null && n.edited_by !== n.author
              ? h('span', { style: { color: cssHue(n.edited_by) } }, `edited by ${n.edited_by}`)
              : h('span', { style: { color: cssHue(n.author) } }, n.author),
            n.pinned ? h('span', { class: 'note-row-pin' }, icon('pin')) : null)));
      row.addEventListener('click', () => {
        selected = n.id;
        for (const other of listEl.querySelectorAll('.note-row')) {
          other.classList.remove('picked');
        }
        row.classList.add('picked');
        void renderPane();
      });
      listEl.append(row);
    };
    if (ordered.length === 0) {
      listEl.append(h('div', { class: 'side-note' }, 'No notes yet'));
      return;
    }
    if (pinned.length > 0) {
      listEl.append(h('div', { class: 'notes-list-label' }, 'Pinned'));
      for (const n of pinned) addRow(n);
      if (rest.length > 0) listEl.append(h('div', { class: 'notes-list-label' }, 'Notes'));
    }
    for (const n of rest) addRow(n);
  };

  const renderPane = async (): Promise<void> => {
    clear(pane);
    const n = notes.find((x) => x.id === selected);
    if (n == null) {
      pane.append(h('div', { class: 'empty-state notes-pane-empty' }, icon('notes'),
        h('strong', null, 'No notes yet'),
        h('span', { class: 'drop-hint' }, 'Create the first card to get started.')));
      return;
    }

    const title = h('input', { type: 'text', value: n.title,
      class: 'notes-pane-title' }) as HTMLInputElement;
    const text = h('textarea', { rows: '14', class: 'notes-editor-body',
      placeholder: 'Write your note… (plain text)' }) as HTMLTextAreaElement;
    text.value = n.body;
    const saveBtn = h('button', { class: 'btn primary notes-save' }, 'Save');
    const dirty = (): void => saveBtn.classList.add('show');
    title.addEventListener('input', dirty);
    text.addEventListener('input', dirty);
    saveBtn.addEventListener('click', async () => {
      try {
        const updated = await api.updateNote(spaceId, n.id, title.value.trim(), text.value);
        Object.assign(n, updated);
        saveBtn.classList.remove('show');
        toast('Note saved', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    const actions = h('div', { class: 'notes-pane-actions' });
    if (n.can_pin) {
      const pin = h('button', {
        class: 'btn soft', type: 'button',
        title: n.pinned ? 'Unpin' : 'Pin to top',
      }, icon(n.pinned ? 'check' : 'pin'), n.pinned ? 'Unpin' : 'Pin');
      pin.addEventListener('click', async () => {
        try {
          await api.pinNote(spaceId, n.id, !n.pinned);
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      actions.append(pin);
    }
    if (n.can_delete) {
      const del = h('button', { class: 'btn soft danger-hover', type: 'button' }, icon('trash'),
        'Delete');
      del.addEventListener('click', async () => {
        const ok = await confirmDialog(
          'Delete note', `“${n.title}” is removed from this space.`, 'Delete');
        if (!ok) return;
        try {
          await api.deleteNote(spaceId, n.id);
          selected = null;
          toast('Note deleted', 'success');
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      actions.append(del);
    }

    // Meta: who created the card, and whose hand last touched it — a foreign
    // editor's name rides their hue.
    const meta = h('div', { class: 'notes-pane-meta' },
      h('span', { style: { color: cssHue(n.author) } }, `by ${n.author}`),
      n.edited_by != null && n.edited_by !== n.author
        ? h('span', null,
            h('span', { class: 'crumb-sep' }, '·'),
            h('span', { style: { color: cssHue(n.edited_by) } }, `edited by ${n.edited_by}`))
        : null,
      h('span', null, h('span', { class: 'crumb-sep' }, '·'), `updated ${when(n.updated_at)}`));

    pane.append(h('div', { class: 'card notes-pane-card' },
      h('div', { class: 'notes-pane-head' }, title, actions),
      meta,
      text,
      saveBtn));
  };

  newBtn.addEventListener('click', () => {
    void (async () => {
      try {
        const created = await api.createNote(spaceId, 'New note', '');
        selected = created.id;
        toast('Note created', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    })();
  });

  await refresh();
}
