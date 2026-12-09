// Universal trash: trashed nodes from every space, with the owning space
// labeled. Restore back into place, or delete for good.

import { api } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { state, on } from '../state';
import { go } from './app-shell';
import { confirmDialog } from './dialog';
import { toast } from './toast';

export async function trashView(root: HTMLElement): Promise<void> {
  state.spaceId = '';

  const body = h('tbody');
  const card = h('div', { class: 'card' }, h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      h('th', null, 'Name'), h('th', null, 'Space'), h('th', null, 'Size'),
      h('th', null, 'Actions'))),
    body));

  async function refresh(): Promise<void> {
    const nodes = await api.listTrash();
    clear(body);
    if (nodes.length === 0) {
      body.append(h('tr', null, h('td', { colspan: '4' },
        h('div', { class: 'empty-state' }, icon('trash'),
          h('strong', null, 'Trash is empty')))));
      return;
    }
    for (const node of nodes) {
      body.append(h('tr', null,
        h('td', null, h('span', { class: 'node-name' },
          icon(node.is_dir ? 'folder' : 'file'), h('span', null, node.name),
          node.trash_days_left != null
            ? h('span', { class: 'p-badge' },
                `${node.trash_days_left} day${node.trash_days_left === 1 ? '' : 's'} left`)
            : null)),
        h('td', null, h('span', { class: 'p-muted' }, node.space_name ?? '')),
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
          }, icon('restore')),
          h('button', {
            class: 'icon-btn danger',
            title: 'Delete now',
            onClick: async () => {
              const ok = await confirmDialog('Delete permanently',
                `Delete “${node.name}” right now? Trash retention is skipped and this cannot be undone.`,
                'Delete now');
              if (!ok) return;
              try {
                await api.purgeTrashed(node.id);
                toast(`“${node.name}” deleted permanently`, 'success');
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash')))));
    }
  }

  clear(root);
  root.append(
    h('div', { class: 'page-head' },
      h('h1', { class: 'page-title' }, 'Trash'),
      h('span', { class: 'spacer' }),
      h('button', { class: 'btn ghost', onClick: () => go('#/') }, 'Back to files')),
    card,
  );
  try {
    await refresh();
  } catch (err) {
    toast((err as Error).message, 'error');
  }
  const off = on('refresh', () => void refresh());
  const offNav = on('nav-away', () => {
    off();
    offNav();
  });
}
