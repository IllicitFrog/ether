// Notes space view: flat note cards (title + plain-text body), Keep-style —
// pinned cards float to the top — plus a discussion tab that rides the board's
// per-space /posts routes with a lean composer (no categories, covers or
// board chrome; the board API is per-space, not per-kind).

import DOMPurify from 'dompurify';
import { api, type BoardPost, type Note } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog } from './dialog';
import { sharedTag } from './app-shell';
import { authorizeBoardImages, createRichEditor } from './rich-editor';
import { toast } from './toast';

function renderBody(html: string): HTMLElement {
  // Discussion bodies are user input: sanitize the HTML before it touches the
  // DOM (same allowlist as the board — see board-view's renderBody).
  const box = h('div', { class: 'board-md' });
  box.innerHTML = DOMPurify.sanitize(html, {
    ALLOWED_TAGS: ['p', 'br', 'div', 'strong', 'em', 'b', 'i', 'u', 's', 'strike', 'del',
                   'code', 'pre', 'blockquote', 'ul', 'ol', 'li', 'a', 'img', 'h1', 'h2',
                   'h3', 'table', 'thead', 'tbody', 'tr', 'th', 'td', 'hr'],
    ALLOWED_ATTR: ['href', 'src', 'alt', 'title', 'target', 'rel'],
    ADD_ATTR: ['target'],
  });
  box.querySelectorAll('a[href]').forEach(a => {
    (a as HTMLAnchorElement).target = '_blank';
    (a as HTMLAnchorElement).rel = 'noopener noreferrer';
  });
  authorizeBoardImages(box);
  return box;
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
  let tab: 'notes' | 'discussion' = 'notes';

  const notesTabBtn = h('button', { class: 'notes-tab picked' }, 'Notes');
  const discTabBtn = h('button', { class: 'notes-tab' }, 'Discussion');
  const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New note');
  const content = h('div');

  body.append(h('div', { class: 'recipe-head' },
    h('h1', { class: 'page-title' }, 'Notes'),
    sharedTag(spaceId),
    h('span', { class: 'spacer' }),
    h('div', { class: 'notes-tabs' }, notesTabBtn, discTabBtn),
    newBtn),
    content);

  const pickTab = (which: 'notes' | 'discussion'): void => {
    tab = which;
    notesTabBtn.classList.toggle('picked', which === 'notes');
    discTabBtn.classList.toggle('picked', which === 'discussion');
    newBtn.classList.toggle('hidden', which === 'discussion');
    if (which === 'notes') void renderNotes();
    else void renderDiscussion();
  };
  notesTabBtn.addEventListener('click', () => pickTab('notes'));
  discTabBtn.addEventListener('click', () => pickTab('discussion'));

  // ---- cards -----------------------------------------------------------------

  const noteEditor = (existing: Note | null, onDone: () => Promise<void>): void => {
    const title = h('input', { type: 'text', placeholder: 'Note title',
      value: existing?.title ?? '' }) as HTMLInputElement;
    const text = h('textarea', { rows: '8', placeholder: 'Write your note… (plain text)',
      class: 'notes-editor-body' }) as HTMLTextAreaElement;
    text.value = existing?.body ?? '';
    const errorBox = h('div', { class: 'form-error' });
    const done = (): void => backdrop.remove();
    const form = h('form', {
      onSubmit: async (event: Event) => {
        event.preventDefault();
        const t = title.value.trim();
        if (!t) {
          errorBox.textContent = 'Please enter a title.';
          return;
        }
        try {
          if (existing == null) {
            await api.createNote(spaceId, t, text.value);
            toast('Note added', 'success');
          } else {
            await api.updateNote(spaceId, existing.id, t, text.value);
            toast('Note updated', 'success');
          }
          done();
          await onDone();
        } catch (err) {
          errorBox.textContent = (err as Error).message;
        }
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Title'), title),
      h('div', { class: 'field' }, h('label', null, 'Note'), text),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' },
          existing != null ? 'Save' : 'Add note')));
    const backdrop = h('div', { class: 'modal-backdrop' },
      h('div', { class: 'modal' },
        h('div', { class: 'modal-head' },
          h('h2', null, existing != null ? 'Edit note' : 'New note')),
        form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done();
    });
    document.body.append(backdrop);
    title.focus();
  };

  const renderNotes = async (): Promise<void> => {
    const notes = await api.listNotes(spaceId);
    clear(content);
    if (notes.length === 0) {
      content.append(h('div', { class: 'empty-state' }, icon('notes'),
        h('strong', null, 'No notes yet'),
        h('span', { class: 'drop-hint' },
          'Pin what matters and let everything else sort by its latest touch.')));
      return;
    }
    const grid = h('div', { class: 'notes-grid' });
    for (const n of notes) {
      const actions: HTMLElement[] = [];
      if (n.can_pin) {
        const pin = h('button', {
          class: 'icon-btn', title: n.pinned ? 'Unpin' : 'Pin to top',
        }, icon(n.pinned ? 'check' : 'pin'));
        pin.addEventListener('click', async () => {
          try {
            await api.pinNote(spaceId, n.id, !n.pinned);
            await renderNotes();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        actions.push(pin);
      }
      if (n.can_edit) {
        const edit = h('button', { class: 'icon-btn', title: 'Edit' }, icon('pencil'));
        edit.addEventListener('click', () => {
          noteEditor(n, renderNotes);
        });
        actions.push(edit);
      }
      if (n.can_delete) {
        const del = h('button', { class: 'icon-btn danger-hover', title: 'Delete' }, icon('trash'));
        del.addEventListener('click', async () => {
          const ok = await confirmDialog(
            'Delete note', `“${n.title}” is removed from this space.`, 'Delete');
          if (!ok) return;
          try {
            await api.deleteNote(spaceId, n.id);
            toast('Note deleted', 'success');
            await renderNotes();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        actions.push(del);
      }
      const card = h('div', { class: `card note-card${n.pinned ? ' pinned' : ''}` },
        h('div', { class: 'note-card-head' },
          h('h3', null, n.title),
          n.pinned ? h('span', { class: 'note-pin-badge', title: 'Pinned' }, icon('pin')) : null,
          h('span', { class: 'note-card-actions' }, ...actions)),
        n.body !== '' ? h('div', { class: 'note-card-body' }, n.body) : null,
        h('div', { class: 'note-card-meta p-muted' },
          `${n.author} · updated ${when(n.updated_at)}`));
      grid.append(card);
    }
    content.append(grid);
  };

  newBtn.addEventListener('click', () => {
    noteEditor(null, renderNotes);
  });

  // ---- discussion ------------------------------------------------------------

  const threadCount = (posts: BoardPost[], id: string): number =>
    posts.filter((p) => p.parent_id === id).length;

  const replyBox = (thread: BoardPost, onDone: () => Promise<void>): HTMLElement => {
    const editor = createRichEditor(spaceId, `Reply to “${thread.title}”…`);
    const reply = h('button', { class: 'btn primary', type: 'button' }, 'Reply');
    const row = h('div', { class: 'board-compose' }, editor.el,
      h('div', { class: 'row-between' }, h('span'), reply));
    reply.addEventListener('click', async () => {
      const html = editor.getBody();
      if (!html) {
        toast('Write a reply first.', 'error');
        return;
      }
      try {
        await api.createPost(spaceId, html, { parentId: thread.id });
        toast('Reply posted', 'success');
        await onDone();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return row;
  };

  const renderDiscussion = async (): Promise<void> => {
    const posts = await api.listPosts(spaceId);
    clear(content);
    const threads = posts.filter((p) => p.parent_id == null);
    const repliesOf = (id: string): BoardPost[] =>
      posts.filter((p) => p.parent_id === id);

    // New-thread composer: a title plus the same rich editor the board uses.
    const title = h('input', { type: 'text',
      placeholder: 'Thread title' }) as HTMLInputElement;
    const editor = createRichEditor(spaceId, 'Start a discussion…');
    const post = h('button', { class: 'btn primary', type: 'button' }, 'Post thread');
    const composer = h('div', { class: 'card board-compose' },
      h('div', { class: 'board-title-row' }, title),
      editor.el,
      h('div', { class: 'row-between' }, h('span'), post));
    post.addEventListener('click', async () => {
      const t = title.value.trim();
      const html = editor.getBody();
      if (!t || !html) {
        toast('A thread needs a title and a body.', 'error');
        return;
      }
      try {
        await api.createPost(spaceId, html, { title: t });
        toast('Thread posted', 'success');
        await renderDiscussion();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    const list = h('div');
    for (const thread of threads) {
      const replies = repliesOf(thread.id);
      const head = h('div', { class: 'board-thread-head' },
        h('h3', { class: 'board-thread-title' }, thread.title),
        thread.locked_at != null ? h('span', { class: 'board-lock-badge' }, 'locked') : null,
        h('span', { class: 'board-thread-meta' },
          `${thread.author} · ${when(thread.created_at)} · ${threadCount(posts, thread.id)} replies`));
      const rows = h('div', { class: 'board-thread-body' }, head, renderBody(thread.body));

      // Author keeps editing their own words; author/owner deletes; a lock
      // (displayed, managed in the web board) freezes replies for everyone.
      const canDelete = thread.can_delete;
      let replyRow: HTMLElement | null = null;
      const actions = h('div', { class: 'note-card-actions' });
      const replyBtn = thread.locked_at == null
        ? h('button', { class: 'btn soft', type: 'button' }, 'Reply')
        : null;
      if (replyBtn != null) {
        replyBtn.addEventListener('click', () => {
          if (replyRow != null) {
            replyRow.remove();
            replyRow = null;
            return;
          }
          replyRow = replyBox(thread, renderDiscussion);
          rows.append(replyRow);
        });
        actions.append(replyBtn);
      }
      if (thread.can_edit) {
        const edit = h('button', { class: 'icon-btn', title: 'Edit thread body' }, icon('pencil'));
        edit.addEventListener('click', () => {
          const editor = createRichEditor(spaceId, 'Edit…');
          editor.setBody(thread.body);
          const save = h('button', { class: 'btn primary', type: 'button' }, 'Save');
          const cancel = h('button', { class: 'btn ghost', type: 'button' }, 'Cancel');
          const editorRow = h('div', { class: 'board-compose' }, editor.el,
            h('div', { class: 'row-between' }, cancel, save));
          save.addEventListener('click', async () => {
            const html = editor.getBody();
            if (!html) {
              toast('The body cannot be empty.', 'error');
              return;
            }
            try {
              await api.editPost(spaceId, thread.id, html);
              toast('Thread updated', 'success');
              await renderDiscussion();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          });
          cancel.addEventListener('click', () => editorRow.remove());
          rows.append(editorRow);
        });
        actions.append(edit);
      }
      if (canDelete) {
        const del = h('button', { class: 'icon-btn danger-hover', title: 'Delete thread' },
          icon('trash'));
        del.addEventListener('click', async () => {
          const ok = await confirmDialog(
            'Delete thread', `“${thread.title}” and its replies are removed.`, 'Delete');
          if (!ok) return;
          try {
            await api.deletePost(spaceId, thread.id);
            toast('Thread deleted', 'success');
            await renderDiscussion();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        actions.append(del);
      }
      head.append(actions);

      for (const r of replies) {
        const meta = h('div', { class: 'board-thread-meta' },
          `${r.author} · ${when(r.created_at)}`);
        const replyRowEl = h('div', { class: 'note-reply' },
          h('div', { class: 'note-reply-head' }, meta,
            r.can_edit ? (() => {
              const edit = h('button', { class: 'icon-btn', title: 'Edit reply' }, icon('pencil'));
              edit.addEventListener('click', () => {
                const editor = createRichEditor(spaceId, 'Edit…');
                editor.setBody(r.body);
                const save = h('button', { class: 'btn primary', type: 'button' }, 'Save');
                const cancel = h('button', { class: 'btn ghost', type: 'button' }, 'Cancel');
                const editorRow = h('div', { class: 'board-compose' }, editor.el,
                  h('div', { class: 'row-between' }, cancel, save));
                save.addEventListener('click', async () => {
                  const html = editor.getBody();
                  if (!html) {
                    toast('The reply cannot be empty.', 'error');
                    return;
                  }
                  try {
                    await api.editPost(spaceId, r.id, html);
                    toast('Reply updated', 'success');
                    await renderDiscussion();
                  } catch (err) {
                    toast((err as Error).message, 'error');
                  }
                });
                cancel.addEventListener('click', () => editorRow.remove());
                replyRowEl.append(editorRow);
              });
              return edit;
            })() : null,
            r.can_delete ? (() => {
              const del = h('button', { class: 'icon-btn danger-hover', title: 'Delete reply' },
                icon('trash'));
              del.addEventListener('click', async () => {
                const ok = await confirmDialog('Delete reply', 'This reply is removed.', 'Delete');
                if (!ok) return;
                try {
                  await api.deletePost(spaceId, r.id);
                  toast('Reply deleted', 'success');
                  await renderDiscussion();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              });
              return del;
            })() : null),
          renderBody(r.body));
        rows.append(replyRowEl);
      }
      list.append(h('div', { class: 'card sharing-card' }, rows));
    }

    content.append(composer, list);
  };

  const render = async (): Promise<void> => {
    if (tab === 'notes') await renderNotes();
    else await renderDiscussion();
    clear(main);
    main.append(body);
  };
  await render();
}
