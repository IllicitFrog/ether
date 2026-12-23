// Shared folder sidebar for the files, gallery and office views: folders
// live in their own area as an expanding tree next to the content grid.
// Children are lazy-loaded per folder; expansion state survives route
// re-renders (which rebuild the whole view) through a per-space module cache.

import { api, ApiError, type NodeInfo } from '../api';
import { h } from '../dom';
import { icon, type IconName } from '../icons';

import { confirmDialog } from './dialog';
import { toast } from './toast';

export interface FolderTree {
  el: HTMLElement;
  refresh(): Promise<void>;
  reveal(id: string | null): Promise<void>;
  setSelected(id: string | null): void;
}

// An extra virtual entry rendered above the root row (e.g. the gallery's
// "All media"): not a folder, so it carries its own sentinel id — callers
// must never pass a real node id there.
export interface FolderTreeVirtualRoot {
  id: string;
  label: string;
  icon: IconName;
}

// Per-row trash: when canDelete holds, every folder row carries the delete
// action; onDeleted runs after the trash round-trip so the view can navigate
// off a folder it is currently browsing.
export interface FolderTreeRowDelete {
  canDelete: () => boolean;
  onDeleted: (folder: NodeInfo) => Promise<void> | void;
}

const expandedBySpace = new Map<string, Set<string>>();

export function makeFolderTree(
  spaceId: string,
  rootLabel: string,
  rootIcon: IconName,
  selectedId: string | null,
  onSelect: (id: string | null) => void,
  headAction?: HTMLElement,
  rowDelete?: FolderTreeRowDelete,
  virtualRoot?: FolderTreeVirtualRoot,
): FolderTree {
  const expanded = expandedBySpace.get(spaceId) ?? new Set<string>();
  expandedBySpace.set(spaceId, expanded);
  // Parent id ('' = space root) -> child folders, loaded on demand.
  const dirs = new Map<string, NodeInfo[]>();
  let selected = selectedId;

  const el = h('aside', { class: 'folder-tree' });

  // Fetch one level's folders into the cache and paint. A trashed folder
  // 404s: forget the level so it disappears from the tree; other failures
  // keep today's silent swallow (the caret just stays expandable).
  const inflight = new Map<string, Promise<void>>();
  const fetchLevel = (parent: string): Promise<void> => {
    const running = inflight.get(parent);
    if (running) return running;
    const job = (async () => {
      try {
        const children = await api.listChildren(spaceId, parent === '' ? null : parent);
        dirs.set(parent, children.filter((n) => n.is_dir)
          .sort((a, b) => a.name.localeCompare(b.name)));
        render(); // late arrivals from row-click lazy loads must replace the "…"
      } catch (err) {
        if (err instanceof ApiError && err.status === 404) {
          dirs.delete(parent);
          expanded.delete(parent);
          render();
        }
      }
    })();
    inflight.set(parent, job);
    return job.finally(() => inflight.delete(parent));
  };

  // Preload the level below freshly loaded rows so carets tell the truth
  // from the first paint — otherwise every folder wears the expand arrow
  // until clicked, and empty ones retract it after the fact. One level
  // only: the walk must never run ahead of what the user can see.
  const preload = (folders: NodeInfo[]): void => {
    for (const dir of folders) {
      if (!dirs.has(dir.id)) void fetchLevel(dir.id).catch(() => undefined);
    }
  };

  const loadChildren = async (parent: string): Promise<void> => {
    // Always refetch: callers are expansion (fresh data) and refresh (which
    // must see creates/deletes); inflight dedupes overlapping calls.
    await fetchLevel(parent);
    preload(dirs.get(parent) ?? []);
  };

  // A folder counts as childless only once its level has actually loaded;
  // an unloaded cache miss must still offer the expand toggle.
  const isLeaf = (id: string): boolean =>
    dirs.has(id) && (dirs.get(id)?.length ?? 1) === 0;

  const caret = (id: string) =>
    h('button', {
      class: `tree-caret${expanded.has(id) ? ' open' : ''}${isLeaf(id) ? ' leaf' : ''}`,
      title: expanded.has(id) ? 'Collapse' : 'Expand',
      onClick: async (event: Event) => {
        event.stopPropagation();
        if (expanded.has(id)) expanded.delete(id);
        else {
          expanded.add(id);
          // Cached or not: expanding keeps the walk one level ahead so the
          // rows appearing below wear honest carets immediately.
          await loadChildren(id);
        }
        render();
      },
    }, icon('chevron'));

  const rowTrash = (folder: NodeInfo) =>
    h('button', {
      class: 'tree-row-delete',
      title: 'Delete folder',
      onClick: async (event: Event) => {
        event.stopPropagation();
        const ok = await confirmDialog('Delete folder',
          `“${folder.name}” and everything inside move to the trash and can be restored from there.`,
          'Delete folder');
        if (!ok) return;
        try {
          await api.trash(folder.id);
          toast(`Folder “${folder.name}” deleted`, 'success');
          await refresh();
          await rowDelete?.onDeleted(folder);
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      },
    }, icon('close'));

  const folderRow = (folder: NodeInfo, depth: number) => {
    const row = h('button', {
      class: `tree-row${selected === folder.id ? ' active' : ''}`,
      style: { '--depth': String(depth) },
      title: folder.name,
      onClick: () => {
        selected = folder.id;
        if (!expanded.has(folder.id)) {
          expanded.add(folder.id);
          void loadChildren(folder.id);
        }
        onSelect(folder.id);
        render();
      },
    }, caret(folder.id), icon('folder'), h('span', { class: 'tree-name' }, folder.name));
    if (rowDelete?.canDelete()) row.append(rowTrash(folder));
    return row;
  };

  const rowsFor = (parent: string, depth: number): HTMLElement[] => {
    const out: HTMLElement[] = [];
    for (const folder of dirs.get(parent) ?? []) {
      out.push(folderRow(folder, depth));
      if (!expanded.has(folder.id)) continue;
      // Not yet loaded: placeholder keeps the tree from jumping on arrival.
      out.push(...(dirs.has(folder.id) ? rowsFor(folder.id, depth + 1)
        : [h('div', { class: 'tree-loading', style: { '--depth': String(depth + 1) } }, '…')]));
    }
    return out;
  };

  const render = () => {
    el.replaceChildren(
      h('div', { class: 'tree-head' }, h('span', null, 'Folders'),
        ...(headAction != null ? [headAction] : [])),
      ...(virtualRoot != null ? [h('button', {
        class: `tree-row${selected === virtualRoot.id ? ' active' : ''}`,
        style: { '--depth': '0' },
        onClick: () => {
          selected = virtualRoot.id;
          onSelect(virtualRoot.id);
          render();
        },
      }, h('span', { class: 'tree-caret leaf' }), icon(virtualRoot.icon),
        h('span', { class: 'tree-name' }, virtualRoot.label))] : []),
      h('button', {
        class: `tree-row${selected === null ? ' active' : ''}`,
        style: { '--depth': '0' },
        onClick: () => {
          selected = null;
          onSelect(null);
          render();
        },
      }, h('span', { class: 'tree-caret leaf' }), icon(rootIcon),
        h('span', { class: 'tree-name' }, rootLabel)),
      ...rowsFor('', 1),
    );
  };

  const refresh = async (): Promise<void> => {
    await Promise.all([
      loadChildren(''),
      ...[...expanded].map((id) => loadChildren(id)),
    ]);
    render();
  };

  // Select a folder (or the root) and expand its ancestors so it is visible.
  const reveal = async (id: string | null): Promise<void> => {
    selected = id;
    if (id) {
      try {
        for (const node of await api.pathTo(id)) expanded.add(node.id);
      } catch { /* deleted mid-navigation; still select what we can */ }
    }
    await refresh();
  };

  // Move the highlight without touching expansion (crumb navigation).
  const setSelected = (id: string | null): void => {
    selected = id;
    render();
  };

  render();
  return { el, refresh, reveal, setSelected };
}
