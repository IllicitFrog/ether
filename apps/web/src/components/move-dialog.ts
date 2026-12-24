// Move dialog: pick a destination folder from the shared lazy folder tree
// (reused as a picker), then PATCH each node's parent. "Root" means the
// space root. The server rejects cycles too; the pre-check just avoids the
// round trip for the obvious case.

import { api, type NodeInfo } from '../api';
import { h } from '../dom';
import { makeFolderTree } from './folder-tree';
import { toast } from './toast';

export function moveDialog(spaceId: string, nodes: NodeInfo | NodeInfo[]): Promise<boolean> {
  return new Promise((resolve) => {
    const items = Array.isArray(nodes) ? nodes : [nodes];
    const title = items.length === 1 ? `Move “${items[0].name}”` : `Move ${items.length} items`;
    let picked: string | null = null;
    const done = (ok: boolean): void => {
      backdrop.remove();
      resolve(ok);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    backdrop.addEventListener('click', (event: Event) => {
      if (event.target === backdrop) done(false);
    });
    const move = h('button', { class: 'btn primary' }, 'Move here');
    move.addEventListener('click', async () => {
      // A folder can't move into its own subtree.
      for (const node of items) {
        if (!node.is_dir || picked == null) continue;
        try {
          const ancestors = await api.pathTo(picked);
          if (ancestors.some((a) => a.id === node.id)) {
            toast("A folder can't move into itself", 'error');
            return;
          }
        } catch {
          /* let the server judge */
        }
      }
      let moved = 0;
      let failed = 0;
      for (const node of items) {
        try {
          await api.moveNode(node.id, picked);
          moved += 1;
        } catch (err) {
          failed += 1;
          toast(`“${node.name}”: ${(err as Error).message}`, 'error');
        }
      }
      if (moved > 0) {
        toast(failed > 0 ? `Moved ${moved}, ${failed} failed` : `Moved ${moved}`, 'success');
        done(true);
      }
    });
    const tree = makeFolderTree(spaceId, 'Root', 'folder', null, (id) => {
      picked = id;
    });
    backdrop.append(h('div', { class: 'modal move-modal' },
      h('div', { class: 'modal-head' }, h('h2', null, title)),
      h('div', { class: 'move-tree' }, tree.el),
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(false) }, 'Cancel'),
        move)));
    document.body.append(backdrop);
    void tree.reveal(null);
  });
}
