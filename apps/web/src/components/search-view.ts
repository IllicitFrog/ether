// Debounced fuzzy search across the whole space (pg_trgm on the server).

import { api } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { go } from './app-shell';
import { toast } from './toast';

export async function searchView(root: HTMLElement, spaceId: string, initial: string): Promise<void> {
  const body = h('tbody');
  const card = h('div', { class: 'card' }, h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      h('th', null, 'Name'), h('th', null, 'Size'), h('th', null, ''))),
    body));

  const input = h('input', {
    type: 'search',
    placeholder: 'Search files by name…',
    value: initial,
  }) as HTMLInputElement;

  let timer: ReturnType<typeof setTimeout> | null = null;
  let generation = 0;
  input.addEventListener('input', () => {
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => {
      const query = input.value.trim();
      const mine = ++generation;
      history.replaceState(
        null,
        '',
        `#/s/${spaceId}/search?q=${encodeURIComponent(query)}`,
      );
      if (query.length < 2) {
        clear(body);
        return;
      }
      api.search(spaceId, query)
        .then((results) => {
          if (mine !== generation) return;
          clear(body);
          if (results.length === 0) {
            body.append(h('tr', null, h('td', { colspan: '3' },
              h('div', { class: 'empty-state' }, icon('search'),
                h('strong', null, `No matches for “${query}”`)))));
            return;
          }
          for (const node of results) {
            const row = h('tr', { class: 'row' },
              h('td', null, h('span', { class: 'node-name' },
                icon(node.is_dir ? 'folder' : 'file'), h('span', null, node.name))),
              h('td', { class: 'cell-size' }, node.is_dir ? '—' : fmtBytes(node.size)),
              h('td', null));
            row.addEventListener('click', () => {
              if (node.is_dir) go(`#/s/${spaceId}/n/${node.id}`);
            });
            body.append(row);
          }
        })
        .catch((err: Error) => toast(err.message, 'error'));
    }, 250);
  });

  clear(root);
  root.append(
    h('div', { class: 'page-head' },
      h('div', { class: 'field', style: 'flex:1; margin:0' }, input)),
    card,
  );
  if (initial.trim().length >= 2) {
    input.dispatchEvent(new Event('input'));
  }
  input.focus();
}
