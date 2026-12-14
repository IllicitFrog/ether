// Native message board for board spaces: threads and replies with rich text
// bodies (HTML authored by the WYSIWYG editor, sanitized with DOMPurify).
// Threads carry read/new-activity indicators (tracked per device in localStorage).

import DOMPurify from 'dompurify';
import { api, getToken, type BoardPost } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog } from './dialog';
import { sharedTag } from './app-shell';
import { authorizeBoardImages, createRichEditor } from './rich-editor';
import { toast } from './toast';

function renderBody(html: string): HTMLElement {
  // Board bodies are user input: sanitize the HTML before it touches the DOM,
  // then authorize embedded node images for the current viewer. A restrictive
  // allowlist, not the default profile — the default keeps class/id/style and
  // form controls, which is enough to draw an app-styled fake dialog over the
  // whole UI (position:fixed modal backdrop is one class away).
  const box = h('div', { class: 'board-md' });
  box.innerHTML = DOMPurify.sanitize(html, {
    ALLOWED_TAGS: ['p', 'br', 'strong', 'em', 'u', 's', 'code', 'pre', 'blockquote',
                   'ul', 'ol', 'li', 'a', 'img', 'h1', 'h2', 'h3', 'table', 'thead',
                   'tbody', 'tr', 'th', 'td', 'hr'],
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

// "· edited 5 min ago", shown to the right of the creation stamp when the
// message was revised; the tooltip carries the exact time.
function editedStamp(post: BoardPost): HTMLElement | null {
  if (!post.edited_at) return null;
  return h('span', {
    class: 'p-muted board-edited',
    title: new Date(post.edited_at).toLocaleString(),
  }, h('span', { class: 'crumb-sep' }, '·'), `edited ${when(post.edited_at)}`);
}

// ---- read tracking (per device) ------------------------------------------------

const READ_KEY = 'ether.board.read';

function readMarks(): Record<string, number> {
  try {
    return JSON.parse(localStorage.getItem(READ_KEY) ?? '{}') as Record<string, number>;
  } catch {
    return {};
  }
}

function writeMarks(marks: Record<string, number>): void {
  localStorage.setItem(READ_KEY, JSON.stringify(marks));
}

function threadActivity(thread: BoardPost, replies: BoardPost[]): number {
  let latest = Date.parse(thread.created_at);
  for (const reply of replies) {
    const at = Date.parse(reply.created_at);
    if (!Number.isNaN(at) && at > latest) latest = at;
  }
  return latest;
}

// A thread is unread when it (or any reply) is newer than the last time this
// device read it — classic forum "new activity" behavior.
function isUnread(spaceId: string, thread: BoardPost, replies: BoardPost[]): boolean {
  const readAt = readMarks()[`${spaceId}:${thread.id}`];
  return readAt == null || readAt < threadActivity(thread, replies);
}

function markRead(spaceId: string, threads: Array<[BoardPost, BoardPost[]]>): void {
  const marks = readMarks();
  const now = Date.now();
  for (const [thread] of threads) {
    marks[`${spaceId}:${thread.id}`] = now;
  }
  writeMarks(marks);
}

function initialOf(email: string): string {
  const first = email.trim().charAt(0).toUpperCase();
  return first || '?';
}

export async function boardView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'board' });
  let open: string | null = null; // open thread id, null = thread list

  const editDialog = (post: BoardPost): void => {
    const editor = createRichEditor(spaceId, 'Edit the message… (rich text, images)');
    editor.setBody(post.body);
    const backdrop = h('div', { class: 'modal-backdrop' });
    const done = () => backdrop.remove();
    const form = h('form', { class: 'board-compose' },
      editor.el,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, icon('check'), 'Save')));
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      const next = editor.getBody();
      if (!next) {
        toast('The message cannot be empty', 'error');
        return;
      }
      try {
        await api.editPost(spaceId, post.id, next);
        toast('Message updated', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
      backdrop.remove();
    });
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, icon('pencil'), h('h2', null, 'Edit message')), form));
    backdrop.addEventListener('click', (ev) => {
      if (ev.target === backdrop) done();
    });
    document.body.append(backdrop);
    editor.focus();
  };

  const editButton = (post: BoardPost): HTMLElement | null => {
    if (!post.can_edit) return null;
    const btn = h('button', {
      type: 'button',
      class: 'board-del board-edit',
      title: 'Edit message',
      'aria-label': 'Edit message',
    }, icon('pencil'));
    btn.addEventListener('click', (ev) => {
      ev.stopPropagation();
      editDialog(post);
    });
    return btn;
  };

  const deleteButton = (post: BoardPost, isThread: boolean): HTMLElement | null => {
    if (!post.can_delete) return null;
    const label = isThread ? 'Delete thread' : 'Delete message';
    const btn = h('button', {
      type: 'button',
      class: 'board-del',
      title: label,
      'aria-label': label,
    }, icon('trash'));
    btn.addEventListener('click', async (ev) => {
      ev.stopPropagation();
      const ok = await confirmDialog(
        label,
        isThread
          ? 'This thread and all its replies will be permanently deleted.'
          : 'This message will be permanently deleted.',
        'Delete');
      if (!ok) return;
      try {
        await api.deletePost(spaceId, post.id);
        if (isThread && open === post.id) open = null;
        toast(isThread ? 'Thread deleted' : 'Message deleted', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return btn;
  };

  // The board owner's pin: pinned threads float to the top of the list.
  // Threads only — a reply's place is inside its thread.
  const pinButton = (thread: BoardPost): HTMLElement | null => {
    if (!thread.can_pin) return null;
    const pinned = thread.pinned_at != null;
    const label = pinned ? 'Unpin thread' : 'Pin thread to top';
    const btn = h('button', {
      type: 'button',
      class: 'board-del board-pin',
      title: label,
      'aria-label': label,
    }, pinned ? icon('close') : icon('pin'));
    btn.addEventListener('click', async (ev) => {
      ev.stopPropagation();
      try {
        await api.pinPost(spaceId, thread.id, !pinned);
        toast(pinned ? 'Thread unpinned' : 'Thread pinned to the top', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return btn;
  };

  const composeCard = (isReply: boolean) => {
    const title = h('input', {
      class: 'input', placeholder: isReply ? '' : 'Thread title',
      type: 'text',
    }) as HTMLInputElement;
    let coverNodeId: string | undefined;
    const coverPreview = h('div', { class: 'board-cover-preview' });
    const renderCoverPreview = () => {
      clear(coverPreview);
      if (!coverNodeId) return;
      const clearBtn = h('button', {
        type: 'button',
        class: 'btn ghost',
        title: 'Remove title image',
      }, icon('close'), 'Remove');
      clearBtn.addEventListener('click', () => {
        coverNodeId = undefined;
        renderCoverPreview();
      });
      coverPreview.append(
        h('img', {
          class: 'board-cover-mini',
          src: api.thumbUrl(coverNodeId, getToken(), 256),
          alt: 'Title image',
        }),
        clearBtn,
      );
    };
    const coverBtn = h('button', { type: 'button', class: 'btn soft' },
      icon('photo'), 'Title image');
    coverBtn.addEventListener('click', () => {
      const input = h('input', { type: 'file', accept: 'image/*' }) as HTMLInputElement;
      input.click();
      input.addEventListener('change', async () => {
        const file = input.files?.[0];
        if (!file) return;
        try {
          const node = await api.uploadFile(spaceId, null, file);
          coverNodeId = node.id;
          renderCoverPreview();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
    });
    const editor = createRichEditor(
      spaceId,
      isReply ? 'Write a reply… (rich text, images)'
        : 'Start the conversation… (rich text, images)');
    const form = h('form', { class: 'board-compose' },
      isReply ? null : h('div', { class: 'board-title-row' }, title, coverBtn),
      isReply ? null : coverPreview,
      editor.el,
      h('button', { class: 'btn primary', type: 'submit' },
        icon('board'), isReply ? 'Post reply' : 'New thread'));
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      const body = editor.getBody();
      if (!body || (!isReply && !title.value.trim())) {
        toast('Title and message are required', 'error');
        return;
      }
      try {
        await api.createPost(spaceId, body, {
          parentId: isReply && open ? open : undefined,
          title: isReply ? '' : title.value,
          coverNodeId: isReply ? undefined : coverNodeId,
        });
        toast(isReply ? 'Reply posted' : 'Thread posted', 'success');
        title.value = '';
        coverNodeId = undefined;
        renderCoverPreview();
        editor.clear();
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return form;
  };

  const renderThreads = (posts: BoardPost[]) => {
    const pairs = posts
      .filter((p) => p.parent_id === null)
      .map(thread => [thread, posts.filter((p) => p.parent_id === thread.id)] as [BoardPost, BoardPost[]])
      .sort((a, b) => {
        const ap = a[0].pinned_at != null ? 1 : 0;
        const bp = b[0].pinned_at != null ? 1 : 0;
        if (ap !== bp) return bp - ap;
        return threadActivity(b[0], b[1]) - threadActivity(a[0], a[1]);
      });
    const unreadCount = pairs.filter(([t, r]) => isUnread(spaceId, t, r)).length;

    const markAll = h('button', { class: 'btn ghost' }, icon('check'), 'Mark all read');
    markAll.addEventListener('click', () => {
      markRead(spaceId, pairs);
      void refresh();
    });

    body.replaceChildren(
      h('div', { class: 'board-head' },
        h('h1', { class: 'page-title' }, 'Message board',
          sharedTag(spaceId),
          unreadCount > 0 ? h('span', { class: 'board-unread-count' }, `${unreadCount} new`) : null),
        unreadCount > 0 ? markAll : null),
      composeCard(false));

    if (pairs.length === 0) {
      body.append(h('div', { class: 'empty-state' }, icon('board'),
        h('strong', null, 'No threads yet'),
        h('span', { class: 'drop-hint' }, 'Start the first conversation above.')));
      return;
    }

    const list = h('div', { class: 'board-threads' });
    for (const [thread, replies] of pairs) {
      const unread = isUnread(spaceId, thread, replies);
      const latest = replies.length > 0
        ? replies.reduce((a, b) => (a.created_at > b.created_at ? a : b))
        : null;
      const thumb = thread.cover_node_id
        ? h('img', {
            class: 'board-thread-thumb',
            src: api.thumbUrl(thread.cover_node_id, getToken(), 256),
            alt: thread.title,
            loading: 'lazy',
          })
        : null;
      const content = h('div', { class: 'board-thread-body' },
        h('div', { class: 'board-thread-head' },
          thread.pinned_at != null
            ? h('span', { class: 'board-pin-badge', title: 'Pinned by the board owner' },
                icon('pin'))
            : null,
          h('h2', { class: 'board-thread-title' }, thread.title),
          h('span', { class: 'p-badge' },
            `${replies.length} ${replies.length === 1 ? 'reply' : 'replies'}`),
          unread ? h('span', { class: 'thread-new-label' }, 'new') : null),
        h('div', { class: 'board-thread-meta' },
          h('span', { class: 'thread-avatar' }, initialOf(thread.author)),
          h('span', { class: 'p-muted' }, thread.author),
          h('span', { class: 'crumb-sep' }, '·'),
          h('span', { class: 'p-muted' }, when(thread.created_at)),
          editedStamp(thread),
          latest != null
            ? h('span', { class: 'thread-last-reply' },
                `last reply ${when(latest.created_at)} by ${latest.author}`)
            : null),
        h('div', { class: 'board-thread-preview' }, renderBody(thread.body)));
      const card = h('article', { class: `card board-thread${unread ? ' board-thread-unread' : ''}` },
        h('span', { class: 'thread-unread-dot', title: unread ? 'New activity' : '' }),
        editButton(thread),
        pinButton(thread),
        deleteButton(thread, true),
        h('div', { class: 'board-thread-row' }, thumb, content));
      card.addEventListener('click', () => {
        open = thread.id;
        markRead(spaceId, [[thread, replies]]);
        void refresh();
      });
      list.append(card);
    }
    body.append(list);
  };

  const renderThread = (posts: BoardPost[]) => {
    const thread = posts.find((p) => p.id === open);
    if (!thread) {
      open = null;
      renderThreads(posts);
      return;
    }
    const back = h('button', { class: 'btn soft' }, '‹ All threads');
    back.addEventListener('click', () => {
      open = null;
      void refresh();
    });
    body.replaceChildren(
      h('div', { class: 'browser-head' }, h('div', { class: 'crumbs' }, back)),
      h('article', { class: 'card board-op' },
        editButton(thread),
        deleteButton(thread, true),
        thread.cover_node_id
          ? h('img', {
              class: 'board-op-cover',
              src: api.thumbUrl(thread.cover_node_id, getToken(), 1024),
              alt: thread.title,
            })
          : null,
        h('div', { class: 'board-thread-meta' },
          h('span', { class: 'thread-avatar' }, initialOf(thread.author)),
          h('strong', null, thread.author),
          h('span', { class: 'crumb-sep' }, '·'),
          h('span', { class: 'p-muted' }, when(thread.created_at)),
          editedStamp(thread)),
        h('h1', { class: 'board-thread-title' }, thread.title),
        renderBody(thread.body)));
    const replies = posts.filter((p) => p.parent_id === thread.id);
    if (replies.length > 0) {
      const list = h('div', { class: 'board-replies' });
      for (const reply of replies) {
        list.append(h('article', { class: 'card board-reply' },
          editButton(reply),
          deleteButton(reply, false),
          h('div', { class: 'board-thread-meta' },
            h('span', { class: 'thread-avatar' }, initialOf(reply.author)),
            h('strong', null, reply.author),
            h('span', { class: 'crumb-sep' }, '·'),
            h('span', { class: 'p-muted' }, when(reply.created_at)),
            editedStamp(reply)),
          renderBody(reply.body)));
      }
      body.append(list);
    }
    body.append(composeCard(true));
  };

  async function refresh(): Promise<void> {
    const posts = await api.listPosts(spaceId);
    if (open === null) {
      renderThreads(posts);
    } else {
      renderThread(posts);
    }
  }

  await refresh();
  clear(main);
  main.append(body);
}
