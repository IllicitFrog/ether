// Debounced fuzzy search: one space (per-space deep links) or every space
// the user can see, including shared ones (the sidebar box lands here).
// pg_trgm on the server.

import { api } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { go } from './app-shell';
import { toast } from './toast';

interface SearchRow {
  id: string;
  space_id: string;
  parent_id: string | null;
  name: string;
  is_dir: boolean;
  size: number;
  space_name?: string | null;
  space_kind?: string | null;
}

// Route a hit somewhere that can actually show it: folders and office
// documents have their own routes, gallery photos deep-link into the
// lightbox, plain files have no detail page — open their folder instead.
function resultRoute(node: SearchRow, spaceKind: string | null | undefined): string {
  if (node.is_dir || spaceKind === 'office' || spaceKind === 'gallery') {
    return `#/s/${node.space_id}/n/${node.id}`;
  }
  return node.parent_id ? `#/s/${node.space_id}/n/${node.parent_id}` : `#/s/${node.space_id}`;
}

export async function searchView(
  root: HTMLElement,
  spaceId: string | null,
  initial: string,
): Promise<void> {
  const body = h('tbody');
  const card = h('div', { class: 'card' }, h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      h('th', null, 'Name'), h('th', null, spaceId == null ? 'Space' : 'Size'), h('th', null, ''))),
    body));

  const input = h('input', {
    type: 'search',
    placeholder: spaceId == null ? 'Search all spaces…' : 'Search files by name…',
    value: initial,
  }) as HTMLInputElement;

  let timer: ReturnType<typeof setTimeout> | null = null;
  let generation = 0;
  input.addEventListener('input', () => {
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => {
      const query = input.value.trim();
      const mine = ++generation;
      // Keep the URL shareable without re-triggering the router: the hash
      // change must never re-mount this view under the typing caret.
      history.replaceState(null, '', spaceId == null
        ? `#/search?q=${encodeURIComponent(query)}`
        : `#/s/${spaceId}/search?q=${encodeURIComponent(query)}`);
      if (query.length < 2) {
        clear(body);
        return;
      }
      const request = spaceId == null ? api.searchAll(query) : api.search(spaceId, query);
      request
        .then((results: SearchRow[]) => {
          if (mine !== generation) return;
          clear(body);
          if (results.length === 0) {
            body.append(h('tr', null, h('td', { colspan: '3' },
              h('div', { class: 'empty-state' }, icon('search'),
                h('strong', null, `No matches for “${query}”`)))));
            return;
          }
          for (const node of results) {
            const first = h('td', null, h('span', { class: 'node-name' },
              icon(node.is_dir ? 'folder' : 'file'), h('span', null, node.name)));
            const second = spaceId == null
              ? h('td', { class: 'cell-size' }, node.space_name ?? '')
              : h('td', { class: 'cell-size' }, node.is_dir ? '—' : fmtBytes(node.size));
            const row = h('tr', { class: 'row' }, first, second, h('td', null));
            row.addEventListener('click', () => go(resultRoute(node, node.space_kind)));
            body.append(row);
          }
        })
        .catch((err: Error) => toast(err.message, 'error'));
    }, 250);
  });

  clear(root);
  root.append(
    h('div', { class: 'page-head' },
      h('div', { class: 'field', style: { flex: '1', margin: '0' } }, input)),
    card,
  );
  if (initial.trim().length >= 2) {
    input.dispatchEvent(new Event('input'));
  }
  // The sidebar box navigates here on the first keystroke, so restore both
  // focus AND the caret at the end — focus() alone drops it at the start.
  input.focus();
  const end = initial.length;
  input.setSelectionRange(end, end);
}
