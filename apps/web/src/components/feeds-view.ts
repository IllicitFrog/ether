// Feeds space view: the left rail lists the space's subscriptions (title,
// error badge, hover-revealed refresh/remove, click to narrow the stream),
// the right side is the merged news timeline — unread items carry a lit
// toggle and a bold title, summaries are sanitized like board bodies with
// aggregator comment noise stripped, and opening an item's link marks it
// read. "Load older" pages by published_at cursor.

import DOMPurify from 'dompurify';
import { api, type FeedInfo, type FeedItem } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog } from './dialog';
import { sharedTag } from './app-shell';
import { toast } from './toast';

function when(stamp: string): string {
  const ts = Date.parse(stamp);
  if (Number.isNaN(ts)) return stamp;
  const secs = Math.max(0, (Date.now() - ts) / 1000);
  if (secs < 60) return 'just now';
  if (secs < 3600) return `${Math.floor(secs / 60)} min ago`;
  if (secs < 86400) return `${Math.floor(secs / 3600)} h ago`;
  return new Date(ts).toLocaleDateString();
}

// Feed summaries are someone else's HTML: the same restrictive allowlist as
// board bodies (the DOMPurify default keeps class/id/style, which is enough
// to fake app chrome). Links open out in a new tab.
function renderSummary(html: string): HTMLElement {
  const box = h('div', { class: 'board-md feed-summary' });
  box.innerHTML = DOMPurify.sanitize(html, {
    ALLOWED_TAGS: ['p', 'br', 'div', 'strong', 'em', 'b', 'i', 'u', 's', 'strike', 'del',
                   'code', 'pre', 'blockquote', 'ul', 'ol', 'li', 'a', 'img', 'h1', 'h2',
                   'h3', 'table', 'thead', 'tbody', 'tr', 'th', 'td', 'hr'],
    ALLOWED_ATTR: ['href', 'src', 'alt', 'title', 'target', 'rel'],
    ADD_ATTR: ['target'],
  });
  // Aggregator feeds (hnrss & co) pad every item with comment-thread links
  // and score lines; drop comment anchors and the leaf paragraphs left
  // carrying only that boilerplate, so the page reads like news.
  const commentish = /comment/i;
  const noiseBlock = /^(\s*#\s*comments\b|\s*comments url\s*:)/i;
  box.querySelectorAll('a[href]').forEach((a) => {
    const anchor = a as HTMLAnchorElement;
    if (commentish.test(anchor.textContent || '') || commentish.test(anchor.href)) {
      anchor.remove();
      return;
    }
    anchor.target = '_blank';
    anchor.rel = 'noopener noreferrer';
  });
  box.querySelectorAll('p, li').forEach((block) => {
    // Leaf blocks only: never nuke a wrapper that carries the whole body,
    // and never drop a real paragraph that merely mentions comments.
    if (block.querySelector('p, div, li, blockquote')) return;
    const text = (block.textContent || '').trim();
    if (!text || noiseBlock.test(text)) block.remove();
  });
  return box;
}

export async function feedsView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'feeds' });
  const rail = h('div', { class: 'feeds-rail' });
  const stream = h('div', { class: 'feeds-stream' });

  let feeds: FeedInfo[] = [];
  let canEdit = false;
  let items: FeedItem[] = [];
  let unreadOnly = false;
  // Which feed the stream is narrowed to; null shows every feed merged.
  let selectedFeedId: string | null = null;

  const toggle = h('button', {
    class: 'btn ghost',
    type: 'button',
    title: 'Show only unread items',
    onClick: () => {
      unreadOnly = !unreadOnly;
      toggle.classList.toggle('picked', unreadOnly);
      renderStream();
    },
  }, icon('eye'), 'Unread');
  const markAll = h('button', {
    class: 'btn ghost',
    type: 'button',
    title: 'Mark every item in this space read',
    onClick: async () => {
      try {
        await api.markAllFeedItemsRead(spaceId);
        items = items.map((item) => ({ ...item, read: true }));
        renderRail();
        renderStream();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, icon('check'), 'Mark all read');

  body.append(
    h('div', { class: 'recipe-head' },
      h('h1', { class: 'page-title' }, 'Feeds'),
      sharedTag(spaceId),
      h('span', { class: 'spacer' }),
      toggle,
      markAll));

  // Editors subscribe the space to feeds; the server fetches on its own
  // schedule (and right now, on add).
  const urlInput = h('input', {
    type: 'url',
    placeholder: 'https://example.org/feed.xml',
  }) as HTMLInputElement;
  const addForm = h('form', {
    class: 'feeds-add',
    onSubmit: async (event: Event) => {
      event.preventDefault();
      const url = urlInput.value.trim();
      if (!url) return;
      try {
        const feed = await api.addFeed(spaceId, url);
        urlInput.value = '';
        toast(feed.last_error
          ? `Feed added — the first fetch failed: ${feed.last_error}`
          : `Feed “${feed.title || url}” added`, feed.last_error ? 'error' : 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, urlInput, h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Add feed'));
  body.append(addForm);

  body.append(h('div', { class: 'notes-split' }, rail, stream));

  const refresh = async (): Promise<void> => {
    const [listing, page] = await Promise.all([
      api.listFeeds(spaceId),
      api.listFeedItems(spaceId),
    ]);
    feeds = listing.feeds;
    canEdit = listing.can_edit;
    items = page;
    // The narrowed feed may have been unsubscribed elsewhere.
    if (selectedFeedId != null && !feeds.some((feed) => feed.id === selectedFeedId)) {
      selectedFeedId = null;
    }
    addForm.style.display = canEdit ? '' : 'none';
    renderRail();
    renderStream();
    clear(main);
    main.append(body);
  };

  const renderRail = (): void => {
    clear(rail);
    rail.append(h('div', { class: 'notes-list-label' }, 'Feeds'));
    if (feeds.length === 0) {
      rail.append(h('div', { class: 'side-note' },
        canEdit ? 'No feeds yet — add one above' : 'No feeds yet'));
      return;
    }
    // An "all feeds" row resets the narrowing when one is active.
    if (selectedFeedId != null) {
      const allRow = h('div', {
        class: 'feed-row picked-all',
        role: 'button',
        tabindex: '0',
        onClick: () => {
          selectedFeedId = null;
          renderRail();
          renderStream();
        },
      }, h('span', { class: 'feed-row-text' },
        h('span', { class: 'feed-row-title' }, 'All feeds')));
      rail.append(allRow);
    }
    for (const feed of feeds) {
      const name = feed.title || feed.url;
      const row = h('div', {
        class: `feed-row${feed.last_error ? ' broken' : ''}${feed.id === selectedFeedId ? ' picked' : ''}`,
        role: 'button',
        tabindex: '0',
        title: feed.last_error ? `${feed.url} — ${feed.last_error}` : feed.url,
        onClick: () => {
          selectedFeedId = selectedFeedId === feed.id ? null : feed.id;
          renderRail();
          renderStream();
        },
      },
        h('span', { class: 'feed-row-text' },
          h('span', { class: 'feed-row-title' }, name),
          h('span', { class: 'feed-row-meta' },
            feed.last_fetched_at ? `checked ${when(feed.last_fetched_at)}` : 'never fetched',
            feed.last_error ? h('span', { class: 'feed-row-error', title: feed.last_error },
              icon('bell'), 'broken') : null)),
        canEdit ? h('span', { class: 'note-row-actions' },
          h('button', {
            class: 'note-row-pinbtn',
            type: 'button',
            title: 'Fetch now',
            onClick: async (ev: Event) => {
              ev.stopPropagation();
              try {
                const fresh = await api.refreshFeed(spaceId, feed.id);
                toast(fresh.last_error
                  ? `Fetch failed: ${fresh.last_error}`
                  : `Fetched “${fresh.title || name}”`, fresh.last_error ? 'error' : 'success');
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('rotateCw')),
          h('button', {
            class: 'note-row-del',
            type: 'button',
            title: 'Unsubscribe',
            onClick: async (ev: Event) => {
              ev.stopPropagation(); // not the row's handlers
              const ok = await confirmDialog(
                'Unsubscribe', `“${name}” and its items are removed from this space.`, 'Remove');
              if (!ok) return;
              try {
                await api.removeFeed(spaceId, feed.id);
                toast('Feed removed', 'success');
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash'))) : null);
      rail.append(row);
    }
  };

  const setRead = async (item: FeedItem, read: boolean): Promise<void> => {
    try {
      await api.markFeedItemRead(spaceId, item.id, read);
      item.read = read;
      renderRail();
      renderStream();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  };

  const renderStream = (): void => {
    clear(stream);
    const shown = items.filter((item) =>
      (selectedFeedId == null || item.feed_id === selectedFeedId) && (!unreadOnly || !item.read));
    if (shown.length === 0) {
      stream.append(h('div', { class: 'empty-state' }, icon('rss'),
        h('span', null,
          feeds.length === 0
            ? 'No feeds yet — add one to start the news page'
            : unreadOnly ? 'Nothing unread here'
              : selectedFeedId != null ? 'No items from this feed yet'
                : 'No items yet — the next fetch fills the page')));
      return;
    }
    for (const item of shown) {
      const title = h('a', {
        class: `feed-card-title${item.read ? '' : ' unread'}`,
        href: item.link || '#',
        target: '_blank',
        rel: 'noopener noreferrer',
        onClick: () => {
          if (!item.read) void setRead(item, true);
        },
      }, item.title || item.link || 'untitled');
      const source = [item.feed_title, item.author].filter((part) => part);
      stream.append(h('article', { class: `feed-card${item.read ? '' : ' unread'}` },
        h('div', { class: 'feed-card-head' },
          h('button', {
            class: 'feed-read-toggle',
            type: 'button',
            title: item.read ? 'Mark unread' : 'Mark read',
            onClick: () => void setRead(item, !item.read),
          }, item.read ? icon('check') : icon('bell')),
          title,
          h('span', { class: 'feed-card-when' }, item.published_at ? when(item.published_at) : '')),
        source.length > 0
          ? h('div', { class: 'feed-card-meta' }, source.join(' · '))
          : null,
        item.summary
          ? renderSummary(item.summary)
          : null));
    }
    if (items.length >= 100) {
      stream.append(h('button', {
        class: 'btn soft',
        type: 'button',
        onClick: async (ev: Event) => {
          const btn = ev.target as HTMLButtonElement;
          btn.disabled = true;
          try {
            // Server pages span every feed; while narrowed, keep pulling
            // (bounded) until a page actually adds something this feed or
            // runs dry, so the button never looks like a no-op.
            let added = 0;
            let cursor = items[items.length - 1].published_at;
            for (let round = 0; round < 5 && added === 0; round++) {
              const older = await api.listFeedItems(spaceId, cursor);
              items = items.concat(older);
              added = older.filter((item) =>
                selectedFeedId == null || item.feed_id === selectedFeedId).length;
              if (older.length < 100) break;
              cursor = older[older.length - 1].published_at;
            }
            renderStream();
          } catch (err) {
            toast((err as Error).message, 'error');
            btn.disabled = false;
          }
        },
      }, 'Load older'));
    }
  };

  await refresh();
}
