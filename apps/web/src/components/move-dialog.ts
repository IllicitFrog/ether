// Move dialog: pick a destination folder from the shared lazy folder tree
// (reused as a picker), then PATCH the node's parent. "Home" means the
// space root. The server rejects cycles too; the pre-check just avoids the
// round trip for the obvious case.

import { api, type NodeInfo } from '../api';
import { h } from '../dom';
import { makeFolderTree } from './folder-tree';
import { toast } from './toast';

export function moveDialog(spaceId: string, node: NodeInfo): Promise<boolean> {
  return new Promise((resolve) => {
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
      if (node.is_dir && picked) {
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
      try {
        await api.moveNode(node.id, picked);
        toast(`Moved “${node.name}”`, 'success');
        done(true);
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const tree = makeFolderTree(spaceId, 'Home', 'folder', null, (id) => {
      picked = id;
    });
    backdrop.append(h('div', { class: 'modal move-modal' },
      h('div', { class: 'modal-head' }, h('h2', null, `Move “${node.name}”`)),
      h('div', { class: 'move-tree' }, tree.el),
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(false) }, 'Cancel'),
        move)));
    document.body.append(backdrop);
    void tree.reveal(null);
  });
}
