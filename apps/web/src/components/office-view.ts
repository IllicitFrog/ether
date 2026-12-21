// Native office view: a document suite over the node tree. Documents are
// ordinary files (so tray folder-sync just works); the browser view is a
// folder-browsing grid, and opening a document embeds the configured WOPI
// editor (OnlyOffice/Collabora) with a short-lived per-file token.

import { api, ApiError, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { fmtBytes, fmtWhen } from '../format';
import { icon } from '../icons';
import { on, state } from '../state';
import { bulkRenameDialog } from './bulk-rename-dialog';
import { confirmDialog, promptDialog } from './dialog';
import { canWriteIn } from './browser-view';
import { makeFolderTree } from './folder-tree';
import { moveDialog } from './move-dialog';
import { go, sharedTag } from './app-shell';
import { toast } from './toast';

// One list drives the grid filter, the picker's accept filter and the
// upload-side check (accept alone is only advisory).
const OFFICE_EXTS = [
  'odt', 'ods', 'odp', 'doc', 'docx', 'xls', 'xlsx', 'ppt', 'pptx',
  'csv', 'rtf', 'txt', 'pdf', 'djvu', 'oxps', 'xps',
] as const;
const OFFICE_EXT = new RegExp(`\\.(${OFFICE_EXTS.join('|')})$`, 'i');
const OFFICE_ACCEPT = OFFICE_EXTS.map((ext) => `.${ext}`).join(',');
const isDocument = (n: NodeInfo) => !n.is_dir && OFFICE_EXT.test(n.name);

// Diagrams spaces (draw.io flavor of this grid): .drawio files, a seeded
// mxfile for New, editor served from the server's web.drawio_dir.
export const DIAG_EXT = /\.drawio$/i;
export const DIAGRAM_SEED =
  '<mxfile host="ether"><diagram id="d1" name="Page-1">' +
  '<mxGraphModel dx="800" dy="600" grid="1" gridSize="10" guides="1" tooltips="1" ' +
  'connect="1" arrows="1" fold="1" page="1" pageScale="1" pageWidth="850" ' +
  'pageHeight="1100" math="0" shadow="0"><root><mxCell id="0" />' +
  '<mxCell id="1" parent="0" /></root></mxGraphModel></diagram></mxfile>';

const extension = (name: string): string => {
  const dot = name.lastIndexOf('.');
  return dot > 0 ? name.slice(dot + 1).toLowerCase() : '';
};

const stem = (name: string): string => {
  const dot = name.lastIndexOf('.');
  return dot > 0 ? name.slice(0, dot) : name;
};

function documentIcon(name: string): ReturnType<typeof icon> {
  const ext = extension(name);
  if (ext === 'xlsx' || ext === 'xls' || ext === 'ods' || ext === 'csv') return icon('listOl');
  if (ext === 'pptx' || ext === 'ppt' || ext === 'odp') return icon('photo');
  return icon('office');
}

const newFromTemplate = async (
  spaceId: string,
  dirId: string | null,
  base: string,
  ext: string,
): Promise<void> => {
  try {
    const template = await fetch(`/templates/blank.${ext}`);
    if (!template.ok) throw new Error('Template missing');
    const blob = await template.blob();
    for (let attempt = 0; attempt < 5; attempt++) {
      const name = attempt === 0 ? `${base}.${ext}` : `${base} ${attempt + 1}.${ext}`;
      try {
        const file = new File([blob], name, { type: blob.type });
        const node = await api.uploadFile(spaceId, dirId, file);
        location.hash = `#/s/${spaceId}/n/${node.id}`;
        return;
      } catch (err) {
        const status = (err as ApiError).status;
        if (status !== 409 && status !== 400) throw err; // 409: name taken, retry
      }
    }
    toast('Could not name the new document', 'error');
  } catch (err) {
    toast((err as Error).message || 'Could not create the document', 'error');
  }
};

// Minimal picker over the template set; the blank files land in the current
// folder and open straight into the editor.
function newDocumentDialog(spaceId: string, dirId: string | null): void {
  const kinds = [
    { label: 'Document', ext: 'docx', base: 'Untitled document', glyph: 'office' },
    { label: 'Spreadsheet', ext: 'xlsx', base: 'Untitled spreadsheet', glyph: 'listOl' },
    { label: 'Presentation', ext: 'pptx', base: 'Untitled presentation', glyph: 'photo' },
    { label: 'Text', ext: 'odt', base: 'Untitled text', glyph: 'file' },
    // Forms live here too: the PDF editor's Forms tab builds fillable PDFs
    // (DS 10 dropped the separate docxf/oform formats).
    { label: 'PDF', ext: 'pdf', base: 'Untitled pdf', glyph: 'file' },
  ] as const;
  const done = (): void => backdrop.remove();
  const backdrop = h('div', { class: 'modal-backdrop' });
  backdrop.addEventListener('click', (event) => {
    if (event.target === backdrop) done();
  });
  const nameInput = h('input', {
    type: 'text',
    placeholder: 'Untitled document',
    maxlength: '80',
  }) as HTMLInputElement;
  const pickedName = (base: string): string => {
    const typed = nameInput.value.trim().replace(/[\\/]/g, '');
    return typed || base;
  };
  backdrop.append(h('div', { class: 'modal' },
    h('div', { class: 'modal-head' }, h('h2', null, 'New document')),
    h('div', { class: 'field' }, h('label', null, 'Name'), nameInput),
    h('div', { class: 'office-new-grid' },
      ...kinds.map((kind) => {
        const tile = h('button', { class: 'office-tile office-new-tile', type: 'button' },
          h('span', { class: 'office-tile-icon' }, icon(kind.glyph)),
          h('span', { class: 'office-tile-name' }, kind.label),
          h('span', { class: 'office-tile-meta' }, `.${kind.ext}`));
        tile.addEventListener('click', () => {
          done();
          void newFromTemplate(spaceId, dirId, pickedName(kind.base), kind.ext);
        });
        return tile;
      })),
    h('div', { class: 'row-between' },
      h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'))));
  document.body.append(backdrop);
  nameInput.focus();
}

export async function officeView(
  main: HTMLElement,
  spaceId: string,
  dirId: string | null,
  kind: 'office' | 'diagrams' = 'office',
): Promise<void> {
  state.spaceId = spaceId;
  // diagrams: same grid, draw.io documents — .drawio files, seeded mxfile
  // for New, editor enabled by web.drawio_dir instead of [office].
  const diagrams = kind === 'diagrams';
  const entryFilter = diagrams
    ? (n: NodeInfo) => !n.is_dir && DIAG_EXT.test(n.name)
    : isDocument;
  const accept = diagrams ? '.drawio' : OFFICE_ACCEPT;
  const entryIcon = (name: string): ReturnType<typeof icon> =>
    diagrams ? icon('diagrams') : documentIcon(name);
  const entryExt = (name: string): string => (diagrams ? 'drawio' : extension(name));
  const sectionLabel = diagrams ? 'Diagrams' : 'Documents';
  const emptyIcon = diagrams ? 'diagrams' : 'office';
  const body = h('div', { class: 'office' });
  let documents: NodeInfo[] = [];
  let editingEnabled = true;

  // Breadcrumb chain: walk parents so deep links into folders work.
  let chain: Array<{ id: string; name: string }> = [];
  if (dirId) {
    try {
      chain = (await api.pathTo(dirId)).map((n) => ({ id: n.id, name: n.name }));
    } catch {
      chain = [{ id: dirId, name: '…' }];
    }
  }
  // Same rule the file browser grooms its UI by; the server enforces anyway.
  const writable = canWriteIn(spaceId, chain.map((c) => c.id));

  const crumbs = h('div', { class: 'breadcrumbs' }, h(
    'button',
    {
      class: `crumb${dirId ? '' : ' here'}`,
      onClick: () => go(`#/s/${spaceId}`),
    },
    sectionLabel,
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

  // Folder sidebar, same arrangement as the file browser and gallery — with
  // the folder Create beside the FOLDERS heading.
  const createBtn = writable ? h('button', {
    class: 'btn soft tree-create',
    title: 'New folder',
    onClick: async () => {
      const name = await promptDialog('New folder', 'Folder name');
      if (!name) return;
      try {
        await api.mkdir(spaceId, dirId, name);
        await refresh();
        void tree.refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, 'Create') : null;
  const tree = makeFolderTree(spaceId, sectionLabel, diagrams ? 'diagrams' : 'office', dirId,
    (id) => go(id ? `#/s/${spaceId}/n/${id}` : `#/s/${spaceId}`), createBtn ?? undefined);

  // Mass selection over the checked document tiles: bulk move, rename and
  // trash ride the same per-node endpoints as the tile hover buttons.
  const selected = new Set<string>();
  const selAll = h('input', { type: 'checkbox', title: 'Select all' }) as HTMLInputElement;
  const selCount = h('strong', null, '');
  const selbar = h('div', { class: 'sel-bar' });
  const clearSelBtn = h('button', {
    class: 'btn ghost',
    onClick: () => {
      selected.clear();
      syncSelection();
    },
  }, 'Clear');
  const moveSelBtn = h('button', {
    class: 'btn soft',
    onClick: async () => {
      const picked = documents.filter((n) => selected.has(n.id));
      if (await moveDialog(spaceId, picked)) await refresh();
    },
  }, icon('folder'), 'Move');
  const renameSelBtn = h('button', {
    class: 'btn soft',
    onClick: async () => {
      const picked = documents.filter((n) => selected.has(n.id));
      // Find/replace runs on the stem only: extensions stay put, or a hit
      // like ".txt" → ".md" would rename documents out of Documents.
      const next = await bulkRenameDialog(picked.map((n) => stem(n.name)));
      if (next == null) return;
      let done = 0;
      let failed = 0;
      for (let i = 0; i < picked.length; i += 1) {
        const to = `${next[i]}.${extension(picked[i].name)}`;
        if (to === picked[i].name) continue;
        try {
          await api.renameNode(picked[i].id, to);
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
  const deleteSelBtn = h('button', {
    class: 'btn danger',
    onClick: async () => {
      const count = selected.size;
      const ok = await confirmDialog('Move to trash',
        `Move ${count} item${count === 1 ? '' : 's'} to the trash? ` +
          'They can be restored from there.',
        'Move to trash');
      if (!ok) return;
      const picked = documents.filter((n) => selected.has(n.id));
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
  selbar.append(
    selAll, h('span', null, 'Select all'), selCount,
    clearSelBtn, moveSelBtn, renameSelBtn, deleteSelBtn);

  // Re-applies the selection to the freshly painted tiles: prunes stale ids,
  // aligns checkboxes, and drives the select-all + strip states.
  const syncSelection = (): void => {
    const live = new Set(documents.map((node) => node.id));
    for (const id of selected) {
      if (!live.has(id)) selected.delete(id);
    }
    for (const box of document.querySelectorAll<HTMLInputElement>(
      '.office-grid .photo-sel')) {
      box.checked = selected.has(box.dataset.nodeId ?? '');
    }
    selAll.checked = documents.length > 0 && selected.size === documents.length;
    selAll.indeterminate = selected.size > 0 && selected.size < documents.length;
    selCount.textContent = selected.size > 0 ? `${selected.size} selected` : '';
    for (const btn of [clearSelBtn, moveSelBtn, renameSelBtn, deleteSelBtn]) {
      btn.style.display = selected.size > 0 ? '' : 'none';
    }
  };
  selAll.addEventListener('change', () => {
    selected.clear();
    if (selAll.checked) {
      for (const node of documents) selected.add(node.id);
    }
    syncSelection();
  });

  const rename = async (node: NodeInfo): Promise<void> => {
    const to = await promptDialog('Rename', 'New name', node.name);
    if (!to || to === node.name) return;
    // The grid lists documents by extension, so a rename keeps the original's
    // extension no matter what was typed — otherwise the document silently
    // vanishes from Documents.
    const kept = `${stem(to)}.${entryExt(node.name)}`;
    if (kept === node.name) return;
    try {
      await api.renameNode(node.id, kept);
      toast(`Renamed to “${kept}”`, 'success');
      await refresh();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  };

  // Hover controls tucked into a tile's top-right corner.
  const tileActions = (node: NodeInfo): HTMLElement | null =>
    writable
      ? h('span', { class: 'office-tile-actions' },
          diagrams ? h('button', {
            class: 'icon-btn',
            title: 'View diagram',
            onClick: (event: Event) => {
              event.stopPropagation();
              location.hash = `#/s/${spaceId}/n/${node.id}?view=1`;
            },
          }, icon('eye')) : null,
          h('button', {
            class: 'icon-btn',
            title: 'Rename',
            onClick: async (event: Event) => {
              event.stopPropagation();
              await rename(node);
            },
          }, icon('pencil')),
          h('button', {
            class: 'icon-btn',
            title: 'Move to folder',
            onClick: async (event: Event) => {
              event.stopPropagation();
              if (await moveDialog(spaceId, node)) await refresh();
            },
          }, icon('folder')),
          h('button', {
            class: 'icon-btn danger',
            title: 'Move to trash',
            onClick: async (event: Event) => {
              event.stopPropagation();
              const ok = await confirmDialog('Delete document',
                `“${node.name}” moves to the trash and can be restored from there.`, 'Delete');
              if (!ok) return;
              try {
                await api.trash(node.id);
                toast(`“${node.name}” moved to trash`);
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash')))
      : null;

  const tileFor = (node: NodeInfo): HTMLElement => {
    // Top strip: selection left, hover actions right. The icon, name and
    // metas live below the strip so nothing overlays anything.
    const check = writable ? h('input', {
      type: 'checkbox', class: 'photo-sel', 'data-node-id': node.id,
    }) as HTMLInputElement : null;
    if (check != null) {
      // Picking a tile must not open the document underneath the box.
      check.addEventListener('click', (event) => event.stopPropagation());
      check.addEventListener('keydown', (event) => event.stopPropagation());
      check.addEventListener('change', () => {
        if (check.checked) selected.add(node.id);
        else selected.delete(node.id);
        syncSelection();
      });
    }
    const actions = tileActions(node);
    const tile = h('div', {
      class: 'office-tile',
      role: 'button',
      tabindex: '0',
      title: node.name,
    },
      ...(check != null || actions != null
        ? [h('span', { class: 'office-tile-top' }, check, actions)]
        : []),
      h('span', { class: 'office-tile-head' },
        h('span', { class: 'office-tile-icon' }, entryIcon(node.name)),
        h('span', { class: 'office-tile-name' }, node.name)),
      h('span', { class: 'office-tile-meta' }, `${entryExt(node.name)} · ${fmtBytes(node.size)}`),
      h('span', { class: 'office-tile-meta' }, fmtWhen(node.created_at)));
    tile.addEventListener('click', () => {
      location.hash = `#/s/${spaceId}/n/${node.id}`;
    });
    tile.addEventListener('keydown', (event: KeyboardEvent) => {
      if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault();
        location.hash = `#/s/${spaceId}/n/${node.id}`;
      }
    });
    return tile;
  };

  const refresh = async (): Promise<void> => {
    try {
      const children = await api.listChildren(spaceId, dirId);
      documents = children.filter(entryFilter)
        .sort((a, b) => (b.created_at ?? '').localeCompare(a.created_at ?? ''));
    } catch (err) {
      if (err instanceof ApiError && err.status === 404) {
        go(`#/s/${spaceId}`);
        return;
      }
      toast((err as Error).message, 'error');
      return;
    }
    render();
  };

  const uploadInput = h('input', {
    type: 'file',
    multiple: 'true',
    accept,
    class: 'hidden',
  }) as HTMLInputElement;
  uploadInput.addEventListener('change', async () => {
    const files = [...uploadInput.files ?? []];
    uploadInput.value = '';
    for (const file of files) {
      if (diagrams ? !DIAG_EXT.test(file.name) : !OFFICE_EXT.test(file.name)) {
        toast(`${file.name}: not a document type`, 'error');
        continue;
      }
      try {
        await api.uploadFile(spaceId, dirId, file);
      } catch (err) {
        toast(`${file.name}: ${(err as Error).message}`, 'error');
      }
    }
    await refresh();
  });
  const uploadBtn = h('button', { class: 'btn soft' }, icon('upload'), 'Upload');
  uploadBtn.addEventListener('click', () => uploadInput.click());
  const newBtn = h('button', { class: 'btn primary' }, icon('plus'),
    diagrams ? 'New diagram' : 'New document');
  newBtn.addEventListener('click', () => {
    if (diagrams) {
      void (async () => {
        // Draw.io documents seed from a minimal mxfile and open straight
        // into the editor, like the office templates do.
        const name = await promptDialog('New diagram', 'Diagram name');
        if (!name) return;
        const finalName = DIAG_EXT.test(name) ? name : name + '.drawio';
        const file = new File([DIAGRAM_SEED], finalName, { type: 'application/xml' });
        try {
          const node = await api.uploadFile(spaceId, dirId, file);
          location.hash = `#/s/${spaceId}/n/${node.id}`;
        } catch (err) {
          toast(`${name}: ${(err as Error).message}`, 'error');
        }
      })();
      return;
    }
    newDocumentDialog(spaceId, dirId);
  });

  const render = (): void => {
    const grid = h('div', { class: 'office-grid' });
    for (const doc of documents) grid.append(tileFor(doc));
    if (documents.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon(emptyIcon),
        h('strong', null, 'No documents here yet'),
        h('span', { class: 'drop-hint' },
          writable ? 'Create one above, upload, or drop files in a synced folder.'
            : 'This folder has no documents')));
    }
    syncSelection();
    const note = editingEnabled
      ? []
      : [h('div', { class: 'card office-note' },
          diagrams
            ? 'Diagram editing is not configured on this server — diagrams open as downloads. '
            : 'In-browser editing is not configured on this server — documents open as downloads. ',
          h('span', { class: 'p-muted' }, diagrams
            ? 'Set web.drawio_dir in ether.toml to a draw.io webapp to enable it.'
            : 'Set the [office] section in ether.toml to enable it.'))];
    // Folder delete lives in the header, only inside a folder (same as the
    // file browser and gallery — the tree itself carries no actions).
    const deleteFolder = writable && dirId && chain.length > 0
      ? h('button', {
          class: 'btn soft danger-hover browser-delete',
          title: 'Delete folder',
          onClick: async () => {
            const current = chain[chain.length - 1];
            const ok = await confirmDialog('Delete folder',
              `“${current.name}” and everything inside move to the trash and can be restored from there.`,
              'Delete folder');
            if (!ok) return;
            try {
              await api.trash(dirId);
              toast(`Folder “${current.name}” deleted`, 'success');
              go(chain.length > 1 ? `#/s/${spaceId}/n/${chain[chain.length - 2].id}` : `#/s/${spaceId}`);
              void tree.refresh();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, icon('trash'), 'Delete')
      : null;
    body.replaceChildren(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon(emptyIcon), ` ${sectionLabel}`),
        h('span', { class: 'spacer' }),
        writable ? uploadBtn : null,
        writable ? newBtn : h('span', { class: 'badge soft' }, 'view-only'),
        deleteFolder,
        uploadInput),
      h('div', { class: 'office-crumbs' }, crumbs),
      ...note,
      h('div', { class: 'browser-split' },
        tree.el,
        h('div', { class: 'browser-main' },
          ...(writable ? [selbar] : []), grid)));
  };

  if (diagrams) {
    try {
      editingEnabled =
        (await fetch('/diagrams/index.html', { method: 'HEAD' })).ok;
    } catch {
      editingEnabled = false;
    }
  } else {
    try {
      await api.officeEditorInfo('docx');
    } catch (err) {
      if ((err as ApiError).status === 503) {
        editingEnabled = false;
      }
    }
  }
  await refresh();
  clear(main);
  main.append(body);
  void tree.reveal(dirId);
  const off = on('refresh', () => {
    if (state.spaceId === spaceId) void refresh();
  });
  const offNav = on('nav-away', () => {
    off();
    offNav();
  });
}

// One document in the embedded WOPI editor; downloads stand in when the
// editor is unconfigured or cannot open the format.
export async function officeDocView(main: HTMLElement, spaceId: string, nodeId: string): Promise<void> {
  const body = h('div', { class: 'office' });
  let node: NodeInfo;
  try {
    node = await api.getNode(nodeId);
  } catch (err) {
    toast((err as Error).message, 'error');
    location.hash = `#/s/${spaceId}`;
    return;
  }
  // A folder deep link is a browse, not an editor session.
  if (node.is_dir) {
    await officeView(main, spaceId, node.id);
    return;
  }

  const back = h('button', { class: 'btn ghost' }, icon('chevronLeft'), ' Back');
  back.addEventListener('click', () => {
    location.hash = node.parent_id ? `#/s/${spaceId}/n/${node.parent_id}` : `#/s/${spaceId}`;
  });

  const downloadCard = (message: string) => {
    const download = h('button', { class: 'btn primary' }, icon('download'), 'Download');
    download.addEventListener('click', () => {
      void api.download(node.id).then((blob) => {
        const url = URL.createObjectURL(blob);
        const anchor = h('a', { href: url, download: node.name }) as HTMLAnchorElement;
        anchor.click();
        URL.revokeObjectURL(url);
      }).catch((err: Error) => toast(err.message, 'error'));
    });
    body.replaceChildren(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon('office'), ` ${node.name}`),
        h('span', { class: 'spacer' }), back),
      h('div', { class: 'card office-note' }, message, download));
    clear(main);
    main.append(body);
  };

  try {
    const info = await api.officeEditorConfig(node.id);
    const token = await api.officeToken(node.id);
    const wopiSrc = `${info.wopi_url.replace(/\/$/, '')}/files/${node.id}`;
    // The editor page is a form POST target: wopisrc rides in the action
    // query, the access token in the body (how OnlyOffice's page reads
    // them; the spec's WOPI-host bootstrap). The DocsAPI config is built
    // and signed server-side — when the server has a jwt_secret the browser
    // JWT rides inside the config as token.
    const frame = h('iframe', {
      class: 'office-editor',
      name: 'office-editor-frame',
      allowfullscreen: 'true',
      title: node.name,
    }) as HTMLIFrameElement;
    const expand = h('button', {
      class: 'btn soft',
      title: 'Toggle fullscreen editor',
      onClick: () => {
        if (document.fullscreenElement) {
          void document.exitFullscreen();
        } else {
          void frame.requestFullscreen();
        }
      },
    }, icon('maximize'), 'Fullscreen');
    const docsConfig = { ...info.config };
    if (info.token) docsConfig.token = info.token;
    const form = h('form', {
      method: 'post',
      action: `${info.urlsrc}?wopisrc=${encodeURIComponent(wopiSrc)}`,
      target: 'office-editor-frame',
    },
      h('input', { type: 'hidden', name: 'access_token', value: token }),
      // forcesave comes from the server config: Ctrl+S / Save PUTs now
      // instead of on session exit.
      h('input', {
        type: 'hidden',
        name: 'docs_api_config',
        value: JSON.stringify(docsConfig),
      })) as HTMLFormElement;
    form.style.display = 'none';
    body.replaceChildren(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon('office'), ` ${node.name}`),
        h('span', { class: 'spacer' }), expand, back),
      form, frame);
    // The form and its target iframe must be in the document before submit —
    // a detached form.submit() is a silent no-op and the editor never loads.
    clear(main);
    main.append(body);
    form.submit();
  } catch (err) {
    if ((err as ApiError).status === 503) {
      downloadCard('In-browser editing is not configured on this server.');
      return;
    }
    if ((err as ApiError).status === 404) {
      downloadCard('The editor cannot open this format.');
      return;
    }
    // Editor unreachable or misconfigured: still show the document.
    downloadCard((err as Error).message || 'The editor service is not reachable.');
    return;
  }
}
