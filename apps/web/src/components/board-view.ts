// Native message board for board spaces: threads and replies with rich text
// bodies (HTML authored by the WYSIWYG editor, sanitized with DOMPurify).
// Threads carry read/new-activity indicators (tracked per device in
// localStorage), optional two-level categories rendered as page tabs — a new
// thread files into the tab being browsed, the owner manages the tabs — and
// locks: a locked thread takes no new replies from anyone while authors keep
// editing their own posts; the thread's author or the board's owner holds
// the lock.

import DOMPurify from 'dompurify';
import { api, getToken, type BoardCategory, type BoardPost } from '../api';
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
    // Must stay in sync with rich-editor's RICH_SANITIZE: b/i/strike/del are
    // legacy aliases tiptap still parses, div carries pasted paragraphs.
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
  // Which tab filters the list: null = no categories exist (everything shows),
  // 'general' = the uncategorized tab, otherwise a category id.
  let categoryFilter: string | null = null;
  let categories: BoardCategory[] = [];
  let canManageCategories = false;
  let generalLabel = 'General';

  // The category's display label: subs read "parent · sub" so they are
  // recognizable anywhere they appear.
  const categoryLabel = (id: string): string => {
    const cat = categories.find((c) => c.id === id);
    if (cat == null) return '';
    if (cat.parent_id == null) return cat.name;
    return `${categoryLabel(cat.parent_id)} · ${cat.name}`;
  };

  const editDialog = (post: BoardPost): void => {
    const editor = createRichEditor(spaceId, 'Edit the message… (rich text, images)');
    editor.setBody(post.body);
    const backdrop = h('div', { class: 'modal-backdrop' });
    const done = () => {
      editor.destroy();
      backdrop.remove();
    };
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
      done();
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

  // The lock: the thread's author or the board's owner freezes discussion.
  // Threads only, like pins. Its own corner slot — sharing the pin's class
  // put the lock on top of the pin, and every pin click hit the lock.
  const lockButton = (thread: BoardPost): HTMLElement | null => {
    if (!thread.can_lock) return null;
    const locked = thread.locked_at != null;
    const label = locked ? 'Unlock thread' : 'Lock thread (no new replies)';
    const btn = h('button', {
      type: 'button',
      class: 'board-del board-lock',
      title: label,
      'aria-label': label,
    }, locked ? icon('close') : icon('lock'));
    btn.addEventListener('click', async (ev) => {
      ev.stopPropagation();
      try {
        await api.lockPost(spaceId, thread.id, !locked);
        toast(locked ? 'Thread unlocked' : 'Thread locked — no new replies', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return btn;
  };

  // Owner/admin category management: create (with optional parent) and rename
  // from the tab row; delete takes a category's threads back to General.
  const nameDialog = (title: string, initial: string,
                      submit: (name: string) => Promise<void>): void => {
    const name = h('input', { class: 'input', placeholder: 'Category name',
                              maxlength: '80', value: initial }) as HTMLInputElement;
    const backdrop = h('div', { class: 'modal-backdrop' });
    const done = () => backdrop.remove();
    const form = h('form', {},
      h('div', { class: 'field' }, h('label', null, 'Name'), name),
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Save')));
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (!name.value.trim()) return;
      try {
        await submit(name.value.trim());
        backdrop.remove();
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, icon('board'), h('h2', null, title)), form));
    backdrop.addEventListener('click', (ev) => {
      if (ev.target === backdrop) done();
    });
    document.body.append(backdrop);
    name.focus();
  };

  const categoryDialog = (presetParent?: string): void => {
    const tops = categories.filter((c) => c.parent_id == null);
    const parent = h('select', {},
      h('option', { value: '' }, 'Top level'),
      ...tops.map((c) => h('option', { value: c.id }, c.name))) as HTMLSelectElement;
    if (presetParent != null) parent.value = presetParent;
    const backdrop = h('div', { class: 'modal-backdrop' });
    const done = () => backdrop.remove();
    const name = h('input', { class: 'input', placeholder: 'Category name',
                              maxlength: '80' }) as HTMLInputElement;
    const form = h('form', {},
      h('div', { class: 'field' }, h('label', null, 'Name'), name),
      presetParent == null
        ? h('div', { class: 'field' }, h('label', null, 'Sub-category of'), parent)
        : null,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Create category')));
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (!name.value.trim()) return;
      try {
        await api.createCategory(spaceId, name.value.trim(),
          presetParent ?? (parent.value === '' ? undefined : parent.value));
        toast('Category created', 'success');
        backdrop.remove();
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, icon('board'), h('h2', null, 'New category')), form));
    backdrop.addEventListener('click', (ev) => {
      if (ev.target === backdrop) done();
    });
    document.body.append(backdrop);
    name.focus();
  };

  const deleteCategoryTab = (cat: BoardCategory): void => {
    const child = categories.some((c) => c.parent_id === cat.id);
    void (async () => {
      const ok = await confirmDialog(
        `Delete category “${cat.name}”?`,
        child
          ? 'Its sub-categories are deleted with it. Threads filed here go back to General.'
          : 'Threads filed here go back to General.',
        'Delete');
      if (!ok) return;
      try {
        await api.deleteCategory(spaceId, cat.id);
        toast('Category deleted', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    })();
  };

  const composeCard = (isReply: boolean) => {
    const title = h('input', {
      class: 'input', placeholder: isReply ? '' : 'Thread title',
      type: 'text',
    }) as HTMLInputElement;
    // A new thread files into the tab being browsed; replies never carry a
    // category.
    const categoryId = !isReply && categoryFilter != null && categoryFilter !== 'general'
      ? categoryFilter
      : undefined;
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
      const text = editor.getBody();
      if (!text || (!isReply && !title.value.trim())) {
        toast('Title and message are required', 'error');
        return;
      }
      try {
        const created = await api.createPost(spaceId, text, {
          parentId: isReply && open ? open : undefined,
          title: isReply ? '' : title.value,
          coverNodeId: isReply ? undefined : coverNodeId,
          categoryId,
        });
        // Own activity is read activity — stamp immediately, with the
        // server's timestamp so a skewed clock cannot reopen the thread.
        const marks = readMarks();
        const stamp = Date.parse(created.created_at);
        if (!Number.isNaN(stamp)) {
          marks[`${spaceId}:${created.parent_id ?? created.id}`] = stamp;
          writeMarks(marks);
        }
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

  const renderThreadCard = (thread: BoardPost, replies: BoardPost[], unread: boolean): HTMLElement => {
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
        thread.locked_at != null
          ? h('span', { class: 'board-lock-badge', title: 'Locked — no new replies' },
              icon('lock'))
          : null,
        thread.category_id != null
          ? h('span', { class: 'board-cat-badge' }, categoryLabel(thread.category_id))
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
      lockButton(thread),
      deleteButton(thread, true),
      h('div', { class: 'board-thread-row' }, thumb, content));
    card.addEventListener('click', () => {
      open = thread.id;
      markRead(spaceId, [[thread, replies]]);
      void refresh();
    });
    return card;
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
    const visible = pairs.filter(([thread]) => {
      if (categoryFilter === null) return true;
      if (categoryFilter === 'general') return thread.category_id == null;
      return thread.category_id === categoryFilter;
    });
    const unreadCount = visible.filter(([t, r]) => isUnread(spaceId, t, r)).length;

    const markAll = h('button', { class: 'btn ghost' }, icon('check'), 'Mark all read');
    markAll.addEventListener('click', () => {
      markRead(spaceId, visible);
      void refresh();
    });

    // Tabs: one per top-level category, General last. A tab with children
    // reveals a second row of sub-tabs; every tab shows exactly its own
    // threads. Manager affordances (rename, delete) sit on the active tab.
    const tops = categories.filter((c) => c.parent_id == null);
    const countOf = (id: string | null): number =>
      pairs.filter(([t]) => (id === null ? t.category_id == null : t.category_id === id)).length;
    const activeCat = categories.find((c) => c.id === categoryFilter) ?? null;
    const activeTop = activeCat == null
      ? null
      : activeCat.parent_id == null
        ? activeCat
        : categories.find((c) => c.id === activeCat.parent_id) ?? null;
    const tab = (cat: BoardCategory, sub: boolean): HTMLElement => {
      const on = activeCat === cat || (!sub && activeTop === cat);
      const el = h('button', {
        class: `board-tab${on ? ' on' : ''}${sub ? ' sub' : ''}`,
        type: 'button',
      }, h('span', null, cat.name),
        countOf(cat.id) > 0 ? h('span', { class: 'board-tab-count' }, String(countOf(cat.id)))
          : null);
      el.addEventListener('click', () => {
        categoryFilter = cat.id;
        void refresh();
      });
      if (on && canManageCategories) {
        const rename = h('span', {
          class: 'board-tab-action',
          title: 'Rename category',
          role: 'button',
        }, icon('pencil'));
        rename.addEventListener('click', (ev) => {
          ev.stopPropagation();
          nameDialog(`Rename “${cat.name}”`, cat.name, async (next) => {
            await api.renameCategory(spaceId, cat.id, next);
            toast('Category renamed', 'success');
          });
        });
        const del = h('span', {
          class: 'board-tab-action',
          title: 'Delete category',
          role: 'button',
        }, icon('close'));
        del.addEventListener('click', (ev) => {
          ev.stopPropagation();
          deleteCategoryTab(cat);
        });
        el.append(rename, del);
      }
      return el;
    };
    const rows: HTMLElement[] = [];
    const addTabButton = (presetParent?: string, title?: string): HTMLElement => {
      const add = h('button', {
        class: 'board-tab board-tab-add',
        type: 'button',
        title: title ?? 'New category',
        'aria-label': title ?? 'New category',
      }, icon('plus'));
      add.addEventListener('click', () => categoryDialog(presetParent));
      return add;
    };
    if (categories.length > 0) {
      const generalTab = h('button', {
        class: `board-tab${categoryFilter === 'general' ? ' on' : ''}`,
        type: 'button',
      }, h('span', null, generalLabel),
        countOf(null) > 0 ? h('span', { class: 'board-tab-count' }, String(countOf(null)))
          : null);
      generalTab.addEventListener('click', () => {
        categoryFilter = 'general';
        void refresh();
      });
      if (canManageCategories) {
        // The uncategorized tab is a label, not a row: renaming is always
        // within reach, not just while the tab is active.
        const rename = h('span', {
          class: 'board-tab-action',
          title: `Rename “${generalLabel}”`,
          role: 'button',
        }, icon('pencil'));
        rename.addEventListener('click', (ev) => {
          ev.stopPropagation();
          nameDialog(`Rename “${generalLabel}”`, generalLabel, async (next) => {
            generalLabel = await api.renameGeneral(spaceId, next);
            toast('Renamed', 'success');
          });
        });
        generalTab.append(rename);
      }
      const tabsRow = h('div', { class: 'board-tabs' },
        ...tops.map((c) => tab(c, false)), generalTab,
        canManageCategories ? addTabButton() : null);
      rows.push(tabsRow);
      if (activeTop != null) {
        const subs = categories.filter((c) => c.parent_id === activeTop.id);
        // The sub row stays visible under the active category even before it
        // has children — the manager's plus needs a home, and members see
        // where subs will appear.
        if (subs.length > 0 || canManageCategories) {
          const subRow = h('div', { class: 'board-tabs board-tabs-sub' },
            ...subs.map((s) => tab(s, true)));
          if (canManageCategories) {
            subRow.append(addTabButton(activeTop.id,
              `New sub-category of ${activeTop.name}`));
          }
          rows.push(subRow);
        }
      }
    } else if (canManageCategories) {
      // A board with no categories yet still needs the door in: just the
      // plus, nothing to tab between.
      rows.push(h('div', { class: 'board-tabs' }, addTabButton()));
    }

    body.replaceChildren(
      h('div', { class: 'board-head' },
        h('h1', { class: 'page-title' }, 'Message board',
          sharedTag(spaceId),
          unreadCount > 0 ? h('span', { class: 'board-unread-count' }, `${unreadCount} new`) : null),
        unreadCount > 0 ? markAll : null),
      ...rows,
      composeCard(false));

    if (visible.length === 0) {
      body.append(h('div', { class: 'empty-state' }, icon('board'),
        h('strong', null, pairs.length === 0 ? 'No threads yet' : 'Nothing in this category'),
        h('span', { class: 'drop-hint' },
          pairs.length === 0 ? 'Start the first conversation above.'
            : 'File a thread here from the composer, or pick another tab.')));
      return;
    }

    const list = h('div', { class: 'board-threads' });
    for (const [thread, replies] of visible) {
      list.append(renderThreadCard(thread, replies, isUnread(spaceId, thread, replies)));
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
    // Owner/admin move the thread between categories right from its header.
    const tops = categories.filter((c) => c.parent_id == null);
    const moveSelect = h('select', { class: 'input board-cat-move' },
      h('option', { value: '' }, generalLabel),
      ...tops.flatMap((c) => [
        h('option', { value: c.id }, c.name),
        ...categories.filter((s) => s.parent_id === c.id)
          .map((s) => h('option', { value: s.id }, `${c.name} · ${s.name}`)),
      ])) as HTMLSelectElement;
    moveSelect.value = thread.category_id ?? '';
    moveSelect.addEventListener('click', (ev) => ev.stopPropagation());
    moveSelect.addEventListener('change', async () => {
      try {
        await api.setPostCategory(spaceId, thread.id, moveSelect.value === '' ? null : moveSelect.value);
        toast('Thread moved', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    body.replaceChildren(
      h('div', { class: 'browser-head' },
        h('div', { class: 'crumbs' }, back,
          thread.can_move && categories.length > 0
            ? h('label', { class: 'board-cat-row' },
                h('span', { class: 'p-muted' }, 'Category'), moveSelect)
            : null)),
      h('article', { class: 'card board-op' },
        editButton(thread),
        lockButton(thread),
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
          editedStamp(thread),
          thread.locked_at != null
            ? h('span', { class: 'board-lock-badge', title: 'Locked — no new replies' },
                icon('lock'), 'locked')
            : null),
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
    // A lock freezes discussion for everyone, the locker included — authors
    // keep editing their own posts via the edit buttons above.
    body.append(thread.locked_at != null
      ? h('div', { class: 'board-locked-note' }, icon('lock'),
          h('span', null, 'This thread is locked — no new replies.'))
      : composeCard(true));
  };

  async function refresh(): Promise<void> {
    const [posts, cats] = await Promise.all([api.listPosts(spaceId), api.listCategories(spaceId)]);
    categories = cats.categories;
    canManageCategories = cats.canManage;
    generalLabel = cats.generalLabel;
    // Snap the filter onto a real tab: with categories, the first tab is home
    // (a deleted or unknown selection lands there); without any, the list is
    // unfiltered because there is nothing to tab.
    if (categories.length > 0) {
      const valid = categoryFilter === 'general' ||
        categories.some((c) => c.id === categoryFilter);
      if (!valid) categoryFilter = categories[0].id;
    } else {
      categoryFilter = null;
    }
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
