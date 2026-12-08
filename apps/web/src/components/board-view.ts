// Native message board for board spaces: threads and replies with markdown
// bodies (rendered with marked, sanitized with DOMPurify). Mirrors the Qt
// board page.

import { marked } from 'marked';
import DOMPurify from 'dompurify';
import { api, type BoardPost } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

marked.setOptions({ gfm: true, breaks: true });

function renderMarkdown(text: string): HTMLElement {
  // Board bodies are user input: sanitize the rendered HTML before it touches
  // the DOM.
  const dirty = marked.parse(text, { async: false });
  const box = h('div', { class: 'board-md' });
  box.innerHTML = DOMPurify.sanitize(dirty);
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

export async function boardView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'board' });
  let open: string | null = null; // open thread id, null = thread list

  const composeCard = (isReply: boolean) => {
    const title = h('input', {
      class: 'input', placeholder: isReply ? '' : 'Thread title',
      type: 'text',
    }) as HTMLInputElement;
    const input = h('textarea', {
      class: 'input', rows: isReply ? '3' : '4',
      placeholder: 'Write in **markdown**…',
    }) as HTMLTextAreaElement;
    const form = h('form', { class: 'board-compose' },
      isReply ? null : title,
      input,
      h('button', { class: 'btn primary', type: 'submit' },
        icon('board'), isReply ? 'Post reply' : 'New thread'));
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (!input.value.trim() || (!isReply && !title.value.trim())) {
        toast('Title and message are required', 'error');
        return;
      }
      try {
        await api.createPost(spaceId, input.value, {
          parentId: isReply && open ? open : undefined,
          title: isReply ? '' : title.value,
        });
        toast(isReply ? 'Reply posted' : 'Thread posted', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return form;
  };

  const renderThreads = (posts: BoardPost[]) => {
    const threads = posts.filter((p) => p.parent_id === null);
    body.replaceChildren(h('h1', { class: 'page-title' }, 'Message board'), composeCard(false));
    if (threads.length === 0) {
      body.append(h('div', { class: 'empty-state' }, icon('board'),
        h('strong', null, 'No threads yet'),
        h('span', { class: 'drop-hint' }, 'Start the first conversation above.')));
      return;
    }
    const list = h('div', { class: 'board-threads' });
    for (const thread of threads) {
      const replies = posts.filter((p) => p.parent_id === thread.id);
      const card = h('article', { class: 'card board-thread' },
        h('div', { class: 'board-thread-head' },
          h('h2', { class: 'board-thread-title' }, thread.title),
          h('span', { class: 'p-muted' },
            `by ${thread.author_email} · ${when(thread.created_at)} · `),
          h('span', { class: 'p-badge' }, `${replies.length}`)),
        renderMarkdown(thread.body_md));
      card.addEventListener('click', () => {
        open = thread.id;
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
      h('article', { class: 'card board-thread' },
        h('div', { class: 'board-thread-head' },
          h('h1', { class: 'board-thread-title' }, thread.title),
          h('span', { class: 'p-muted' }, `by ${thread.author_email} · ${when(thread.created_at)}`)),
        renderMarkdown(thread.body_md)));
    for (const reply of posts.filter((p) => p.parent_id === thread.id)) {
      body.append(h('article', { class: 'card board-reply' },
        h('div', { class: 'p-muted' }, `by ${reply.author_email} · ${when(reply.created_at)}`),
        renderMarkdown(reply.body_md)));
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
