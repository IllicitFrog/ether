// Notes space view: note rows on the left, the open card on the right as a
// line editor. Lines save live (debounced); the composer commits on Enter.

import { api, type Note, type NoteLine } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { on, state } from '../state';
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

// Pinned cards first, then most recently edited.
const byPin = (a: Note, b: Note): number =>
  Number(b.pinned) - Number(a.pinned) ||
  Date.parse(b.updated_at) - Date.parse(a.updated_at);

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
  // Concurrent-edit guard: a save posts the whole line array, so a stale card
  // would silently delete lines other editors added. Folds server lines in first.
  let lastTypingAt = 0; // last input on the open card
  let openStamp = ''; // server updated_at the open card's inputs were built from
  let openBusy = false; // a save for the open card is in flight
  let pendingFresh: Note | null = null; // server copy newer than the open card
  let adoptTimer = 0;

  const refresh = async (): Promise<void> => {
    notes = await api.listNotes(spaceId);
    await render();
  };

  // The card's latest hand — the editor who last wrote it, or its author.
  const handOf = (n: Note): string => n.edited_by ?? n.author;

  const render = async (): Promise<void> => {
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

  const renderPane = (preserveDraft = false): void => {
    // A refresh-driven rebuild must not eat what the user had in flight:
    // carry the composer draft and the focused line across the rebuild.
    const priorFocus = document.activeElement;
    const priorDraft = preserveDraft
      ? (pane.querySelector('.note-composer') as HTMLInputElement | null)?.value ?? ''
      : '';
    const priorLine = preserveDraft && priorFocus instanceof HTMLInputElement
      ? [...pane.querySelectorAll('.note-line-row input')].indexOf(priorFocus)
      : -1;
    clear(pane);
    const n = notes.find((x) => x.id === selected);
    if (n == null) {
      pane.append(h('div', { class: 'empty-state notes-pane-empty' }, icon('notes'),
        h('strong', null, 'No notes yet'),
        h('span', { class: 'drop-hint' }, 'Create the first card to get started.')));
      return;
    }
    openStamp = n.updated_at;

    // The note name is not editable — cards are named at creation.
    const title = h('h2', { class: 'notes-pane-title' }, n.title);

    const status = h('span', { class: 'notes-save-status' }, '');
    const saveTimer: { id: number } = { id: 0 };
    const refreshListOnly = async (): Promise<void> => {
      notes = await api.listNotes(spaceId);
      renderList([...notes].sort(byPin));
    };
    // Single-flight: overlapping saves fold into one rerun, so a line edited
    // mid-flight is never resurrected and a commit is never duplicated.
    let saveSeq = 0;
    let saving = false;
    let resave = false;
    let resaveCommit = false;
    const save = async (commitComposer: boolean): Promise<void> => {
      if (saving) {
        resave = true;
        resaveCommit = resaveCommit || commitComposer;
        return;
      }
      saving = true;
      openBusy = true;
      const seq = ++saveSeq;
      // The save posts the whole line array: fold the server's newer lines in
      // first, or additions made since render are silently deleted on save.
      try {
        const fresh = (await api.listNotes(spaceId)).find((x) => x.id === n.id);
        if (fresh != null && Date.parse(fresh.updated_at) > Date.parse(openStamp)) {
          const known = new Set<string>();
          for (const lineInput of lineInputs) {
            known.add(lineInput.value);
            const original = originalOf.get(lineInput);
            if (original != null) known.add(original);
          }
          for (const line of fresh.lines) {
            if (known.has(line.t) || dropped.has(line.t)) continue;
            addLineInput(line);
            known.add(line.t);
          }
          openStamp = fresh.updated_at;
        }
      } catch {
        // Best-effort: the save proceeds on the local lines.
      }
      const composerText = composer.value;
      const text = [...lineInputs.map((l) => l.value),
                    ...(commitComposer && composerText ? [composerText] : [])].join('\n');
      try {
        const updated = await api.updateNote(spaceId, n.id, n.title, text);
        if (seq !== saveSeq) return; // superseded: the newer save owns the view
        Object.assign(n, updated);
        openStamp = updated.updated_at;
        // Inputs keep their values; only foreign classes and "- name" tags
        // refresh from the response.
        lineInputs.forEach((input, i) => {
          const line = updated.lines[i];
          if (line == null) return;
          input.classList.toggle('foreign', line.a !== n.author);
          const tag = rowTags[i];
          if (tag != null) {
            tag.textContent = line.a !== n.author ? `- ${line.a}` : '';
          }
        });
        for (let i = lineInputs.length; i < updated.lines.length; ++i) {
          addLineInput(updated.lines[i]);
        }
        while (lineInputs.length > updated.lines.length) {
          const lastInput = lineInputs.pop()!;
          rowTags.pop();
          lastInput.closest('.note-line-row')?.remove();
        }
        if (commitComposer && composer.value === composerText) {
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
      } finally {
        saving = false;
        openBusy = false;
        if (resave) {
          const again = resaveCommit;
          resave = false;
          resaveCommit = false;
          void save(again);
        }
      }
    };
    const scheduleSave = (): void => {
      lastTypingAt = Date.now();
      window.clearTimeout(saveTimer.id);
      status.textContent = 'saving…';
      saveTimer.id = window.setTimeout(() => void save(false), 600);
    };

    const lineInputs: HTMLInputElement[] = [];
    const rowTags: HTMLSpanElement[] = [];
    // Original text and locally removed texts: save()'s merge needs both to
    // tell another editor's new line from a locally edited or deleted one.
    const originalOf = new WeakMap<HTMLInputElement, string>();
    const dropped = new Set<string>();
    const linesBox = h('div', { class: 'notes-lines' });

    const addLineInput = (line: NoteLine): void => {
      const foreign = line.a !== n.author;
      const input = h('input', {
        type: 'text',
        value: line.t,
        placeholder: 'a line…',
        class: `note-line${foreign ? ' foreign' : ''}`,
      }) as HTMLInputElement;
      originalOf.set(input, line.t);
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
          dropped.add(originalOf.get(input) ?? input.value);
          dropped.add(input.value);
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

    // Enter is the only way the composer becomes a line.
    const composer = h('input', {
      type: 'text',
      placeholder: n.can_edit ? 'Add a line… (Enter)' : '',
      class: 'note-line note-composer',
    }) as HTMLInputElement;
    composer.disabled = !n.can_edit;
    composer.addEventListener('keydown', (ev) => {
      if ((ev as KeyboardEvent).key === 'Enter') {
        ev.preventDefault();
        window.clearTimeout(saveTimer.id);
        void save(true);
      }
    });

    pane.append(h('div', { class: 'card notes-pane-card' },
      h('div', { class: 'notes-pane-head' }, title,
        h('span', { class: 'note-pane-author', title: 'created by' }, n.author), status),
      linesBox,
      composer));
    composer.value = priorDraft;
    if (priorLine >= 0 && lineInputs[priorLine] != null) {
      lineInputs[priorLine].focus();
    }
  };

  newBtn.addEventListener('click', () => {
    void (async () => {
      // Cards are named at creation and never renamed.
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

  // Journal pings: rebuild the open card from the server copy only once the
  // user has been idle and no save is in flight; typing keeps deferring it.
  const adoptWhenIdle = (): void => {
    window.clearTimeout(adoptTimer);
    if (pendingFresh == null) return;
    if (openBusy || Date.now() - lastTypingAt < 2000) {
      adoptTimer = window.setTimeout(adoptWhenIdle, 500);
      return;
    }
    const fresh = pendingFresh;
    pendingFresh = null;
    openStamp = fresh.updated_at;
    if (fresh.id === selected) renderPane(true);
    renderList([...notes].sort(byPin));
  };
  const offRefresh = on('refresh', () => {
    if (state.spaceId !== spaceId) return;
    void (async () => {
      try {
        notes = await api.listNotes(spaceId);
        const open = notes.find((x) => x.id === selected);
        if (open == null || Date.parse(open.updated_at) <= Date.parse(openStamp)) {
          renderList([...notes].sort(byPin));
          return;
        }
        pendingFresh = open;
        adoptWhenIdle();
      } catch {
        /* transient — the next ping retries */
      }
    })();
  });
  const offNav = on('nav-away', () => {
    offRefresh();
    offNav();
    window.clearTimeout(adoptTimer);
  });

  await refresh();
}
