// Notes space view: a two-pane workspace — orange note rows on the left (a
// hover X to delete, "last edited by" plain), the open note on the right as a
// line editor: every line keeps whoever wrote it, a collaborator's lines read
// in the theme orange with a "- name" tag, and a single composer field below
// appends new lines. Edits save live (debounced) — no save button.

import { api, type Note, type NoteLine } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog, promptDialog } from './dialog';
import { sharedTag } from './app-shell';
import { toast } from './toast';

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
    notes = await api.listNotes(spaceId);
    await render();
  };

  // The card's latest hand — the editor who last wrote it, or its author.
  const handOf = (n: Note): string => n.edited_by ?? n.author;

  const render = async (): Promise<void> => {
    const byPin = (a: Note, b: Note): number =>
      Number(b.pinned) - Number(a.pinned) ||
      Date.parse(b.updated_at) - Date.parse(a.updated_at);
    const ordered = [...notes].sort(byPin);
    if (selected == null || !ordered.some((n) => n.id === selected)) {
      selected = ordered[0]?.id ?? null;
    }
    renderList(ordered);
    renderPane();
    clear(main);
    main.append(body);
  };

  const renderList = (ordered: Note[]): void => {
    clear(listEl);
    const pinned = ordered.filter((n) => n.pinned);
    const rest = ordered.filter((n) => !n.pinned);
    const addRow = (n: Note): void => {
      const row = h('button', {
        class: `note-row${n.id === selected ? ' picked' : ''}`,
        type: 'button',
        title: n.title,
      },
        h('span', { class: 'note-row-strip' }),
        h('span', { class: 'note-row-text' },
          h('span', { class: 'note-row-title' }, n.title),
          h('span', { class: 'note-row-meta' },
            `edited by ${handOf(n)} ${when(n.updated_at)}`,
            n.pinned ? h('span', { class: 'note-row-pin' }, icon('pin')) : null)),
        h('span', { class: 'note-row-actions' },
          n.can_pin ? h('button', {
            class: 'note-row-pinbtn',
            type: 'button',
            title: n.pinned ? 'Unpin' : 'Pin to top',
            onClick: async (ev: Event) => {
              ev.stopPropagation();
              try {
                await api.pinNote(spaceId, n.id, !n.pinned);
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon(n.pinned ? 'check' : 'pin')) : null,
          n.can_delete ? h('button', {
            class: 'note-row-del',
            type: 'button',
            title: 'Delete note',
            onClick: async (ev: Event) => {
              ev.stopPropagation(); // the row's select handler must not fire
              const ok = await confirmDialog(
                'Delete note', `“${n.title}” is removed from this space.`, 'Delete');
              if (!ok) return;
              try {
                await api.deleteNote(spaceId, n.id);
                if (selected === n.id) selected = null;
                toast('Note deleted', 'success');
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash')) : null));
      row.addEventListener('click', () => {
        selected = n.id;
        for (const other of listEl.querySelectorAll('.note-row')) {
          other.classList.remove('picked');
        }
        row.classList.add('picked');
        renderPane();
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

  const renderPane = (): void => {
    clear(pane);
    const n = notes.find((x) => x.id === selected);
    if (n == null) {
      pane.append(h('div', { class: 'empty-state notes-pane-empty' }, icon('notes'),
        h('strong', null, 'No notes yet'),
        h('span', { class: 'drop-hint' }, 'Create the first card to get started.')));
      return;
    }

    // The note name is not editable — cards are named at creation.
    const title = h('h2', { class: 'notes-pane-title' }, n.title);

    const status = h('span', { class: 'notes-save-status' }, '');
    const saveTimer: { id: number } = { id: 0 };
    const refreshListOnly = async (): Promise<void> => {
      notes = await api.listNotes(spaceId);
      const byPin = (a: Note, b: Note): number =>
        Number(b.pinned) - Number(a.pinned) ||
        Date.parse(b.updated_at) - Date.parse(a.updated_at);
      renderList([...notes].sort(byPin));
    };
    // Each save claims a generation; a superseded save's response is dropped
    // wholesale — otherwise a line deleted mid-flight would be resurrected by
    // the stale top-up below.
    let saveSeq = 0;
    const save = async (): Promise<void> => {
      const seq = ++saveSeq;
      // The composer's text becomes a line on this save; it clears only when
      // the user has not typed further during the request.
      const composerText = composer.value;
      const text = [...lineInputs.map((l) => l.value),
                    ...(composerText ? [composerText] : [])].join('\n');
      try {
        const updated = await api.updateNote(spaceId, n.id, n.title, text);
        if (seq !== saveSeq) return; // superseded: the newer save owns the view
        Object.assign(n, updated);
        // Sync authorship in place: the server returns lines in the order
        // they were sent, so input values stay untouched — only the foreign
        // classes and "- name" tags refresh.
        lineInputs.forEach((input, i) => {
          const line = updated.lines[i];
          if (line == null) return;
          input.classList.toggle('foreign', line.a !== n.author);
          const tag = rowTags[i];
          if (tag != null) {
            tag.textContent = line.a !== n.author ? `- ${line.a}` : '';
          }
        });
        // The composer's committed lines arrive as extra server lines: give
        // each a real input so it stays visible (the composer itself clears).
        for (let i = lineInputs.length; i < updated.lines.length; ++i) {
          addLineInput(updated.lines[i]);
        }
        while (lineInputs.length > updated.lines.length) {
          const lastInput = lineInputs.pop()!;
          rowTags.pop();
          lastInput.closest('.note-line-row')?.remove();
        }
        if (composer.value === composerText) {
          composer.value = '';
        }
        status.textContent = 'saved';
        window.setTimeout(() => {
          if (status.textContent === 'saved') status.textContent = '';
        }, 1500);
        await refreshListOnly();
      } catch (err) {
        status.textContent = '';
        toast((err as Error).message, 'error');
      }
    };
    const scheduleSave = (): void => {
      window.clearTimeout(saveTimer.id);
      status.textContent = 'saving…';
      saveTimer.id = window.setTimeout(() => void save(), 600);
    };

    const lineInputs: HTMLInputElement[] = [];
    const rowTags: HTMLSpanElement[] = [];
    const linesBox = h('div', { class: 'notes-lines' });

    const addLineInput = (line: NoteLine): void => {
      const foreign = line.a !== n.author;
      const input = h('input', {
        type: 'text',
        value: line.t,
        placeholder: 'a line…',
        class: `note-line${foreign ? ' foreign' : ''}`,
      }) as HTMLInputElement;
      input.disabled = !n.can_edit;
      input.addEventListener('input', scheduleSave);
      input.addEventListener('keydown', (ev) => {
        if ((ev as KeyboardEvent).key === 'Enter') {
          ev.preventDefault();
          composer.focus();
        }
      });
      const tag = h('span', { class: `note-line-tag${foreign ? ' foreign' : ''}` },
        foreign ? `- ${line.a}` : '');
      const del = h('button', {
        type: 'button', class: 'note-line-del', title: 'Remove line',
        onClick: () => {
          const at = lineInputs.indexOf(input);
          lineInputs.splice(at, 1);
          rowTags.splice(at, 1);
          input.closest('.note-line-row')?.remove();
          scheduleSave();
        },
      }, icon('trash'));
      lineInputs.push(input);
      rowTags.push(tag);
      linesBox.append(h('div', { class: 'note-line-row' }, input, tag, del));
    };

    for (const line of n.lines) {
      addLineInput(line);
    }

    // One edit field for new lines: Enter or the debounced live save commits
    // it, and it clears itself once the server has filed the line.
    const composer = h('input', {
      type: 'text',
      placeholder: n.can_edit ? 'Add a line…' : '',
      class: 'note-line note-composer',
    }) as HTMLInputElement;
    composer.disabled = !n.can_edit;
    composer.addEventListener('input', scheduleSave);
    composer.addEventListener('keydown', (ev) => {
      if ((ev as KeyboardEvent).key === 'Enter') {
        ev.preventDefault();
        window.clearTimeout(saveTimer.id);
        void save();
      }
    });

    pane.append(h('div', { class: 'card notes-pane-card' },
      h('div', { class: 'notes-pane-head' }, title,
        h('span', { class: 'note-pane-author', title: 'created by' }, n.author), status),
      linesBox,
      composer));
  };

  newBtn.addEventListener('click', () => {
    void (async () => {
      // Cards are named at creation and the heading never changes after, so
      // ask now — a pile of cards all called "New note" is unlivable.
      const name = await promptDialog('New note', 'Note name');
      if (!name) return;
      try {
        const created = await api.createNote(spaceId, name.trim(), '');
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
