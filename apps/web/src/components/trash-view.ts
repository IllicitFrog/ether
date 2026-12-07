// Trashed nodes at the space root: restore back into place.

import { api } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { state, on } from '../state';
import { go } from './app-shell';
import { toast } from './toast';

export async function trashView(root: HTMLElement, spaceId: string): Promise<void> {
  state.spaceId = spaceId;
  state.dirId = null;

  const body = h('tbody');
  const card = h('div', { class: 'card' }, h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      h('th', null, 'Name'), h('th', null, 'Size'), h('th', null, 'Actions'))),
    body));

  async function refresh(): Promise<void> {
    const nodes = await api.listChildren(spaceId, null, true);
    clear(body);
    if (nodes.length === 0) {
      body.append(h('tr', null, h('td', { colspan: '3' },
        h('div', { class: 'empty-state' }, icon('trash'),
          h('strong', null, 'Trash is empty')))));
      return;
    }
    for (const node of nodes) {
      body.append(h('tr', null,
        h('td', null, h('span', { class: 'node-name' },
          icon(node.is_dir ? 'folder' : 'file'), h('span', null, node.name))),
        h('td', { class: 'cell-size' }, node.is_dir ? '—' : fmtBytes(node.size)),
        h('td', { class: 'cell-actions' },
          h('button', {
            class: 'icon-btn',
            title: 'Restore',
            onClick: async () => {
              try {
                await api.restore(node.id);
                toast(`“${node.name}” restored`, 'success');
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('restore')))));
    }
  }

  clear(root);
  root.append(
    h('div', { class: 'page-head' },
      h('h1', { class: 'page-title' }, 'Trash'),
      h('span', { class: 'spacer' }),
      h('button', { class: 'btn ghost', onClick: () => go(`#/s/${spaceId}`) }, 'Back to files')),
    card,
  );
  try {
    await refresh();
  } catch (err) {
    toast((err as Error).message, 'error');
  }
  const off = on('refresh', () => {
    if (state.spaceId === spaceId) void refresh();
  });
  const offNav = on('nav-away', () => {
    off();
    offNav();
  });
}
