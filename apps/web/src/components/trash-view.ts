// Universal trash: trashed nodes from every space, with the owning space
// labeled. Restore back into place, or delete for good — one row at a time
// or a checked selection at once.

import { api } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { state } from '../state';
import { go } from './app-shell';
import { confirmDialog } from './dialog';
import { toast } from './toast';

export async function trashView(root: HTMLElement): Promise<void> {
  state.spaceId = '';

  const selected = new Set<string>();
  let listed: Array<{ id: string; name: string }> = [];

  const selectAll = h('input', { type: 'checkbox', title: 'Select all' }) as HTMLInputElement;
  const toolbar = h('div', { class: 'share-row' });

  const renderToolbar = (): void => {
    clear(toolbar);
    if (selected.size === 0) return;
    const restoreBtn = h('button', {
      class: 'btn soft',
      onClick: async () => {
        try {
          const result = await api.restoreTrashedBulk([...selected]);
          toast(
            `Restored ${result.restored}` +
              (result.failed.length > 0 ? `, ${result.failed.length} failed` : ''),
            result.failed.length > 0 ? 'error' : 'success',
          );
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      },
    }, icon('restore'), 'Restore selected');
    const deleteBtn = h('button', {
      class: 'btn danger',
      onClick: async () => {
        const ok = await confirmDialog('Delete permanently',
          `Delete ${selected.size} item${selected.size === 1 ? '' : 's'} right now? ` +
            'Trash retention is skipped and this cannot be undone.',
          'Delete selected');
        if (!ok) return;
        try {
          const result = await api.purgeTrashedBulk([...selected]);
          toast(
            `Deleted ${result.purged} permanently` +
              (result.failed.length > 0 ? `, ${result.failed.length} failed` : ''),
            result.failed.length > 0 ? 'error' : 'success',
          );
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      },
    }, icon('trash'), 'Delete selected');
    const clearBtn = h('button', {
      class: 'btn ghost',
      onClick: () => {
        selected.clear();
        syncSelection();
      },
    }, 'Clear');
    toolbar.append(
      h('strong', null, `${selected.size} selected`),
      clearBtn, restoreBtn, deleteBtn);
  };

  // Re-applies the selection to the freshly painted rows: prunes stale ids,
  // aligns checkboxes, and drives the select-all + toolbar states.
  const syncSelection = (): void => {
    const live = new Set(listed.map((node) => node.id));
    for (const id of selected) {
      if (!live.has(id)) selected.delete(id);
    }
    for (const row of body.querySelectorAll<HTMLInputElement>('td input[type=checkbox]')) {
      row.checked = selected.has(row.dataset.nodeId ?? '');
    }
    selectAll.checked = listed.length > 0 && selected.size === listed.length;
    selectAll.indeterminate = selected.size > 0 && selected.size < listed.length;
    renderToolbar();
  };

  const body = h('tbody');
  const card = h('div', { class: 'card' }, toolbar, h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      h('th', { class: 'cell-check' }, selectAll),
      h('th', null, 'Name'), h('th', null, 'Space'), h('th', null, 'Size'),
      h('th', null, 'Actions'))),
    body));
  selectAll.addEventListener('change', () => {
    selected.clear();
    if (selectAll.checked) {
      for (const node of listed) selected.add(node.id);
    }
    syncSelection();
  });

  async function refresh(): Promise<void> {
    const nodes = await api.listTrash();
    listed = nodes.map((node) => ({ id: node.id, name: node.name }));
    clear(body);
    if (nodes.length === 0) {
      body.append(h('tr', null, h('td', { colspan: '5' },
        h('div', { class: 'empty-state' }, icon('trash'),
          h('strong', null, 'Trash is empty')))));
    }
    for (const node of nodes) {
      const check = h('input', { type: 'checkbox', 'data-node-id': node.id }) as HTMLInputElement;
      check.addEventListener('change', () => {
        if (check.checked) {
          selected.add(node.id);
        } else {
          selected.delete(node.id);
        }
        syncSelection();
      });
      body.append(h('tr', null,
        h('td', { class: 'cell-check' }, check),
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
    syncSelection();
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
}
