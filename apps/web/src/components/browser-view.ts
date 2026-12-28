// File browser: breadcrumbs, listing, drag-drop upload, mkdir, node actions.

import { api, ApiError, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { on, state } from '../state';

import { audioBarPlay, AUDIO_EXT, measureUploadedAudio } from './audio-player';
import { downloadNode, go, sharedTag } from './app-shell';
import { bulkRenameDialog } from './bulk-rename-dialog';
import { confirmDialog, promptDialog } from './dialog';
import { makeFolderTree } from './folder-tree';
import { moveDialog } from './move-dialog';
import { DIAG_EXT, DIAGRAM_SEED } from './office-view';
import { dropdown } from './dropdown';
import { shareDialog } from './share-dialog';

// Write access: owned space, a space-level grant, or a grant on the dir or an
// ancestor. The server enforces the same rule; this only grooms the UI.
export function canWriteIn(spaceId: string, chainIds: string[]): boolean {
  if (state.ownedSpaceIds.has(spaceId)) return true;
  for (const entry of state.shared) {
    if (entry.space_id !== spaceId) continue;
    if (entry.node_id === null || chainIds.includes(entry.node_id)) {
      if (entry.role === 'editor') return true;
    }
  }
  return false;
}
import { toast } from './toast';

interface UploadJob {
  el: HTMLElement;
  fill: HTMLElement;
  label: HTMLElement;
}

type FileSort = 'name' | 'date-desc' | 'date-asc' | 'size-desc' | 'size-asc';

const fileDateKey = (n: NodeInfo): number => Date.parse(n.created_at ?? '') || 0;

const uploadHost = (() => {
  let host: HTMLElement | null = null;
  return () => {
    if (!host) {
      host = h('div', { class: 'toasts uploads' });
      document.body.append(host);
    }
    return host;
  };
})();

function trackUpload(name: string): UploadJob {
  const fill = h('div', { class: 'progress-fill' });
  const label = h('span', null, name);
  const el = h(
    'div',
    { class: 'toast' },
    icon('upload'),
    h('div', null, label, h('div', { class: 'progress' }, fill)),
  );
  uploadHost().append(el);
  return { el, fill, label };
}

function withProgress(job: UploadJob, name: string) {
  return (sent: number, total: number) => {
    job.fill.style.width = `${total ? Math.round((sent / total) * 100) : 100}%`;
    job.label.textContent = `${name} · ${fmtBytes(sent)} / ${fmtBytes(total)}`;
  };
}

export async function browserView(
  root: HTMLElement,
  spaceId: string,
  dirId: string | null,
  spaceKind = 'files',
): Promise<void> {
  state.spaceId = spaceId;
  let sortMode: FileSort = 'name';
  const sortFiles = (a: NodeInfo, b: NodeInfo): number => {
    switch (sortMode) {
      case 'date-desc':
        return fileDateKey(b) - fileDateKey(a) || a.name.localeCompare(b.name);
      case 'date-asc':
        return fileDateKey(a) - fileDateKey(b) || a.name.localeCompare(b.name);
      case 'size-desc':
        return b.size - a.size || a.name.localeCompare(b.name);
      case 'size-asc':
        return a.size - b.size || a.name.localeCompare(b.name);
      default:
        return a.name.localeCompare(b.name);
    }
  };

  // Breadcrumb chain: walk parents so deep links and search jumps work.
  let chain: Array<{ id: string; name: string }> = [];
  if (dirId) {
    try {
      chain = (await api.pathTo(dirId)).map((n) => ({ id: n.id, name: n.name }));
    } catch {
      chain = [{ id: dirId, name: '…' }];
    }
  }
  const writable = canWriteIn(spaceId, dirId ? chain.map((c) => c.id) : []);

  const crumbs = h('div', { class: 'breadcrumbs' }, h(
    'button',
    {
      class: `crumb${dirId ? '' : ' here'}`,
      onClick: () => go(`#/s/${spaceId}`),
    },
    'Root',
  ));
  chain.forEach((entry, index) => {
    const last = index === chain.length - 1;
    crumbs.append(
      h('span', { class: 'crumb-sep' }, icon('chevron')),
      h('button', {
        class: `crumb${last ? ' here' : ''}`,
        onClick: () => go(`#/s/${spaceId}/n/${entry.id}`),
      }, entry.name),
    );
  });
  const sharedFrom = sharedTag(spaceId);
  if (sharedFrom != null) crumbs.append(sharedFrom);
  const toolbar = h('div', { class: 'row-between' }, crumbs);

  const fileInput = h('input', {
    type: 'file',
    multiple: 'multiple',
    class: 'hidden',
    ...(spaceKind === 'audio' ? { accept: '.mp3,.m4a,.m4b,.aac,.ogg,.oga,.opus,.wav,.flac,.webm,.weba' } : {}),
    onChange: () => {
      void handleFiles(Array.from((fileInput as HTMLInputElement).files ?? []));
      (fileInput as HTMLInputElement).value = '';
    },
  });

  const dropOverlay = h('div', { class: 'drop-overlay' }, 'Drop files to upload');

  // Selection over the checked rows: bulk move, rename and trash ride the
  // same per-node endpoints as the row buttons.
  const selected = new Set<string>();
  let listed: NodeInfo[] = [];
  const selectAll = h('input', { type: 'checkbox', title: 'Select all' }) as HTMLInputElement;
  const selToolbar = h('div', { class: 'share-row' });

  const renderSelToolbar = (): void => {
    clear(selToolbar);
    if (!writable || selected.size === 0) return;
    const picked = listed.filter((n) => selected.has(n.id));
    const clearBtn = h('button', {
      class: 'btn ghost',
      onClick: () => {
        selected.clear();
        syncSelection();
      },
    }, 'Clear');
    const moveBtn = h('button', {
      class: 'btn soft',
      onClick: async () => {
        if (await moveDialog(spaceId, picked)) await refresh();
      },
    }, icon('folder'), 'Move');
    const renameBtn = h('button', {
      class: 'btn soft',
      onClick: async () => {
        const next = await bulkRenameDialog(picked.map((n) => n.name));
        if (next == null) return;
        let done = 0;
        let failed = 0;
        for (let i = 0; i < picked.length; i += 1) {
          if (next[i] === picked[i].name) continue;
          try {
            await api.renameNode(picked[i].id, next[i]);
            done += 1;
          } catch (err) {
            failed += 1;
            toast(`“${picked[i].name}”: ${(err as Error).message}`, 'error');
          }
        }
        if (done > 0) {
          toast(failed > 0 ? `Renamed ${done}, ${failed} failed` : `Renamed ${done}`, 'success');
          await refresh();
        }
      },
    }, icon('pencil'), 'Rename');
    const deleteBtn = h('button', {
      class: 'btn danger',
      onClick: async () => {
        const ok = await confirmDialog('Move to trash',
          `Move ${selected.size} item${selected.size === 1 ? '' : 's'} to the trash? ` +
            'They can be restored from there.',
          'Move to trash');
        if (!ok) return;
        let trashed = 0;
        let failed = 0;
        for (const node of picked) {
          try {
            await api.trash(node.id);
            trashed += 1;
          } catch (err) {
            failed += 1;
            toast(`“${node.name}”: ${(err as Error).message}`, 'error');
          }
        }
        toast(
          failed > 0 ? `Trashed ${trashed}, ${failed} failed` : `Trashed ${trashed}`,
          failed > 0 ? 'error' : 'success');
        await refresh();
      },
    }, icon('trash'), 'Delete');
    selToolbar.append(
      h('strong', null, `${selected.size} selected`),
      clearBtn, moveBtn, renameBtn, deleteBtn);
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
    renderSelToolbar();
  };

  const body = h('tbody');
  const table = h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      ...(writable ? [h('th', { class: 'cell-check' }, selectAll)] : []),
      h('th', null, 'Name'),
      h('th', null, 'Size'),
      h('th', null, 'Actions'),
    )),
    body,
  );
  selectAll.addEventListener('change', () => {
    selected.clear();
    if (selectAll.checked) {
      for (const node of listed) selected.add(node.id);
    }
    syncSelection();
  });
  const card = h('div', { class: 'card' }, selToolbar, table);

  // Space-wide search box: while a query is active it replaces the folder
  // table with recursive hits.
  const searchInput = h('input', {
    type: 'search',
    placeholder: 'Search in space…',
    title: 'Search the whole space',
  }) as HTMLInputElement;
  const searchPill = h('div', { class: 'browser-search' }, icon('search'), searchInput);

  // Folder sidebar: folders live in their own tree area; the table lists
  // files. Create sits beside the FOLDERS heading.
  const newFolderBtn = writable ? h('button', {
    class: 'btn soft tree-create',
    title: 'New folder',
    onClick: async () => {
      const name = await promptDialog('New folder', 'Folder name');
      if (!name) return;
      try {
        await api.mkdir(spaceId, dirId, name);
        await tree.refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, 'Create') : null;
  const tree = makeFolderTree(spaceId, 'Root', 'folder', dirId, (id) =>
    go(id ? `#/s/${spaceId}/n/${id}` : `#/s/${spaceId}`), newFolderBtn ?? undefined, {
    canDelete: () => writable,
    // Browsing a deleted folder leaves the view orphaned: fall back to its
    // nearest surviving ancestor (the space root above it).
    onDeleted: (folder) => {
      const index = chain.findIndex((c) => c.id === folder.id);
      if (index < 0) return;
      go(index > 0 ? `#/s/${spaceId}/n/${chain[index - 1].id}` : `#/s/${spaceId}`);
    },
  });

  const newDiagramBtn =
    writable && spaceKind === 'diagrams'
      ? h('button', {
          class: 'btn primary',
          onClick: () => {
            void (async () => {
              const name = await promptDialog('New diagram', 'Diagram name');
              if (!name) return;
              const finalName = DIAG_EXT.test(name) ? name : name + '.drawio';
              const file = new File([DIAGRAM_SEED], finalName, { type: 'application/xml' });
              try {
                await api.uploadFile(spaceId, dirId, file);
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            })();
          },
        }, icon('diagrams'), 'New diagram')
      : null;
  const toolbarButtons = h('div', { class: 'row-between' },
    writable ? h('button', {
      class: 'btn',
      onClick: () => (fileInput as HTMLInputElement).click(),
    }, icon('upload'), 'Upload') : h('span', { class: 'badge soft' }, 'view-only'),
    newDiagramBtn,
  );
  // The toolbar spans the header width (page-head is itself a flex row and
  // would otherwise shrink this row to its content), so the spacer can push
  // the buttons to the right edge.
  toolbar.style.flex = '1';
  toolbar.append(h('span', { class: 'spacer' }), searchPill, toolbarButtons);
  const pageHead = h('div', { class: 'page-head' }, toolbar);

  function rowFor(node: NodeInfo): HTMLTableRowElement {
    const check = writable
      ? h('input', { type: 'checkbox', 'data-node-id': node.id }) as HTMLInputElement
      : null;
    if (check != null) {
      check.addEventListener('change', () => {
        if (check.checked) selected.add(node.id);
        else selected.delete(node.id);
        syncSelection();
      });
    }
    const isTrack = spaceKind === 'audio' && !node.is_dir && AUDIO_EXT.test(node.name);
    const nameCell = h(
      'td',
      null,
      h('span', { class: 'node-name' }, icon(isTrack ? 'audio' : 'file'),
        h('span', null, node.name)),
    );
    const actions = h(
      'td',
      { class: 'cell-actions' },
      // Diagrams open the draw.io editor instead of the download pane.
      spaceKind === 'diagrams' && !node.is_dir && DIAG_EXT.test(node.name)
        ? h('button', {
            class: 'icon-btn',
            title: 'Edit diagram',
            onClick: (event: Event) => {
              event.stopPropagation();
              go(`#/s/${spaceId}/n/${node.id}`);
            },
          }, icon('diagrams'))
        : null,
      // Audio rows play in the space's player bar.
      isTrack
        ? h('button', {
            class: 'icon-btn',
            title: 'Play',
            onClick: (event: Event) => {
              event.stopPropagation();
              audioBarPlay(node.id, spaceId, canWriteIn(spaceId, []));
            },
          }, icon('play'))
        : null,
      h('button', {
        class: 'icon-btn',
        title: 'Download',
        onClick: (event: Event) => {
          event.stopPropagation();
          void downloadNode(node.id, node.name);
        },
      }, icon('download')),
      // Anyone who can open the file may publish a read-only link to it.
      h('button', {
        class: 'icon-btn',
        title: 'Share',
        onClick: (event: Event) => {
          event.stopPropagation();
          void shareDialog(node);
        },
      }, icon('share')),
      writable
        ? h('button', {
            class: 'icon-btn',
            title: 'Rename',
            onClick: async (event: Event) => {
              event.stopPropagation();
              const to = await promptDialog('Rename', 'New name', node.name);
              if (!to || to === node.name) return;
              try {
                await api.renameNode(node.id, to);
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('pencil'))
        : null,
      writable
        ? h('button', {
            class: 'icon-btn',
            title: 'Move to folder',
            onClick: async (event: Event) => {
              event.stopPropagation();
              if (await moveDialog(spaceId, node)) await refresh();
            },
          }, icon('folder'))
        : null,
      writable
        ? h('button', {
            class: 'icon-btn danger',
            title: 'Move to trash',
            onClick: async (event: Event) => {
              event.stopPropagation();
              try {
                await api.trash(node.id);
                toast(`“${node.name}” moved to trash`);
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash'))
        : null,
    );
    const row = h('tr', {
      class: 'row',
      // A track row plays itself; other rows keep the actions-only flow.
      ...(isTrack ? { onClick: () => audioBarPlay(node.id, spaceId, canWriteIn(spaceId, [])) } : {}),
    },
      ...(check != null ? [h('td', { class: 'cell-check' }, check)] : []),
      nameCell,
      h('td', { class: 'cell-size' }, fmtBytes(node.size)), actions);
    return row;
  }

  async function refresh(): Promise<void> {
    try {
      const children = await api.listChildren(spaceId, dirId, false);
      const files = children.filter((n) => !n.is_dir).sort(sortFiles);
      listed = files;
      clear(body);
      if (files.length === 0) {
        body.append(h('tr', null, h('td', { colspan: writable ? '4' : '3' },
          h('div', { class: 'empty-state' }, icon('file'),
            h('strong', null, 'No files here yet'),
            h('span', { class: 'drop-hint' },
              writable ? 'Drop files anywhere or use Upload' : 'This folder has no files')))));
      } else {
        for (const node of files) body.append(rowFor(node));
      }
      syncSelection();
    } catch (err) {
      if (err instanceof ApiError && err.status === 404) {
        go(`#/s/${spaceId}`);
        return;
      }
      toast((err as Error).message, 'error');
    }
  }

  // Space-wide search: while it lasts the folder table shows recursive
  // hits; a hit navigates (dirs open, files land in their folder). The
  // debounce + generation pair mirrors the global search page.
  let searching = false;
  let searchTimer: ReturnType<typeof setTimeout> | null = null;
  let searchGeneration = 0;

  async function runSearch(): Promise<void> {
    const query = searchInput.value.trim();
    const mine = ++searchGeneration;
    let hits: NodeInfo[] = [];
    if (query.length >= 2) {
      try {
        hits = await api.search(spaceId, query);
      } catch (err) {
        if (mine !== searchGeneration) return;
        toast((err as Error).message, 'error');
      }
    }
    if (mine !== searchGeneration) return;
    searching = query.length >= 2;
    sortRow.hidden = searching;
    if (!searching) {
      await refresh();
      return;
    }
    selected.clear();
    selectAll.checked = false;
    selectAll.indeterminate = false;
    renderSelToolbar();
    clear(body);
    if (hits.length === 0) {
      body.append(h('tr', null, h('td', { colspan: writable ? '4' : '3' },
        h('div', { class: 'empty-state' }, icon('search'),
          h('strong', null, `No matches for “${query}”`),
          h('span', { class: 'drop-hint' },
            'Search matches file and folder names across the space')))));
      return;
    }
    for (const node of hits) {
      const row = h('tr', { class: 'row' },
        ...(writable ? [h('td', { class: 'cell-check' })] : []),
        h('td', null,
          h('span', { class: 'node-name' }, icon(node.is_dir ? 'folder' : 'file'),
            h('span', null, node.name))),
        h('td', { class: 'cell-size' }, node.is_dir ? '—' : fmtBytes(node.size)),
        h('td', null));
      row.addEventListener('click', () => {
        go(node.is_dir || node.parent_id == null
          ? `#/s/${spaceId}/n/${node.id}`
          : `#/s/${spaceId}/n/${node.parent_id}`);
      });
      body.append(row);
    }
  }

  searchInput.addEventListener('input', () => {
    if (searchTimer) clearTimeout(searchTimer);
    searchTimer = setTimeout(() => void runSearch(), 250);
  });

  async function handleFiles(files: File[]): Promise<void> {
    // One listing for the whole batch: same name in this folder? -> new
    // version of the existing file (re-listing per file was N round trips).
    let existingNames: Map<string, string> | null = null;
    for (const file of files) {
      const job = trackUpload(file.name);
      try {
        if (existingNames == null) {
          existingNames = new Map((await api.listChildren(spaceId, dirId, false))
            .filter((n) => !n.is_dir && n.current_version_id)
            .map((n) => [n.name, n.id] as const));
        }
        const existingId = existingNames.get(file.name);
        if (existingId != null) {
          const existing = await api.getNode(existingId);
          await api.newVersion(existingId, file, existing.current_version_id,
            withProgress(job, file.name));
        } else {
          const created = await api.uploadFile(spaceId, dirId, file,
            withProgress(job, file.name));
          existingNames.set(created.name, created.id);
          // The uploader holds the bytes: measure the duration now.
          measureUploadedAudio(created.id, file);
        }
        job.label.textContent = `${file.name} · done`;
        setTimeout(() => job.el.remove(), 1800);
      } catch (err) {
        job.el.remove();
        toast(`Upload failed: ${(err as Error).message}`, 'error');
      }
    }
  }

  // Sort dropdown on its own right-aligned row, mirroring the gallery.
  const sortSelect = dropdown({
    value: sortMode,
    title: 'Sort files',
    items: [
      { value: 'name', label: 'Name' },
      { value: 'date-desc', label: 'Newest first' },
      { value: 'date-asc', label: 'Oldest first' },
      { value: 'size-desc', label: 'Largest first' },
      { value: 'size-asc', label: 'Smallest first' },
    ],
    onChange: (value) => {
      sortMode = value as FileSort;
      void refresh();
    },
  });

  let dragDepth = 0;
  const sortRow = h('div', { class: 'sort-row' }, sortSelect);
  const shell = h('div', null,
    pageHead,
    sortRow,
    fileInput,
    h('div', { class: 'browser-split' }, tree.el, h('div', { class: 'browser-main' }, card)),
    dropOverlay,
  );
  shell.addEventListener('dragenter', (event) => {
    if (event.dataTransfer?.types.includes('Files')) {
      dragDepth += 1;
      dropOverlay.classList.add('on');
    }
  });
  shell.addEventListener('dragover', (event) => event.preventDefault());
  shell.addEventListener('dragleave', () => {
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0) dropOverlay.classList.remove('on');
  });
  shell.addEventListener('drop', (event) => {
    event.preventDefault();
    dragDepth = 0;
    dropOverlay.classList.remove('on');
    if (!writable) {
      toast('You have view-only access to this folder', 'error');
      return;
    }
    void handleFiles(Array.from(event.dataTransfer?.files ?? []));
  });
  clear(root);
  root.append(shell);
  void tree.reveal(dirId);
  await refresh();
  const off = on('refresh', () => {
    if (state.spaceId === spaceId) {
      if (searching) void runSearch();
      else {
        void refresh();
        void tree.refresh();
      }
    }
  });
  const offNav = on('nav-away', () => {
    off();
    offNav();
  });
}
