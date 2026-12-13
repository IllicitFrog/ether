// Native office view: a document suite over the node tree. Documents are
// ordinary files (so tray folder-sync just works); the browser view is a
// folder-browsing grid, and opening a document embeds the configured WOPI
// editor (OnlyOffice/Collabora) with a short-lived per-file token.

import { api, ApiError, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { fmtBytes, fmtWhen } from '../format';
import { icon } from '../icons';
import { on, state } from '../state';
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

const extension = (name: string): string => {
  const dot = name.lastIndexOf('.');
  return dot > 0 ? name.slice(dot + 1).toLowerCase() : '';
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
): Promise<void> {
  state.spaceId = spaceId;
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
    'Documents',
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

  // Folder sidebar, same arrangement as the file browser and gallery.
  const tree = makeFolderTree(spaceId, 'Documents', 'office', dirId, (id) =>
    go(id ? `#/s/${spaceId}/n/${id}` : `#/s/${spaceId}`));

  const rename = async (node: NodeInfo): Promise<void> => {
    const to = await promptDialog('Rename', 'New name', node.name);
    if (!to || to === node.name) return;
    try {
      await api.renameNode(node.id, to);
      toast(`Renamed to “${to}”`, 'success');
      await refresh();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  };

  // Hover controls tucked into a tile's top-right corner.
  const tileActions = (node: NodeInfo): HTMLElement | null =>
    writable
      ? h('span', { class: 'office-tile-actions' },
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
    const tile = h('div', {
      class: 'office-tile',
      role: 'button',
      tabindex: '0',
      title: node.name,
    },
      h('span', { class: 'office-tile-icon' }, documentIcon(node.name)),
      h('span', { class: 'office-tile-name' }, node.name),
      h('span', { class: 'office-tile-meta' }, `${extension(node.name)} · ${fmtBytes(node.size)}`),
      h('span', { class: 'office-tile-meta' }, fmtWhen(node.created_at)),
      tileActions(node));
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
      documents = children.filter(isDocument)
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
    accept: OFFICE_ACCEPT,
    class: 'hidden',
  }) as HTMLInputElement;
  uploadInput.addEventListener('change', async () => {
    const files = [...uploadInput.files ?? []];
    uploadInput.value = '';
    for (const file of files) {
      if (!OFFICE_EXT.test(file.name)) {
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
  const folderBtn = h('button', { class: 'btn soft' }, icon('plus'), 'New folder');
  folderBtn.addEventListener('click', async () => {
    const name = await promptDialog('New folder', 'Folder name');
    if (!name) return;
    try {
      await api.mkdir(spaceId, dirId, name);
      await refresh();
      void tree.refresh();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  });
  const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New document');
  newBtn.addEventListener('click', () => newDocumentDialog(spaceId, dirId));

  const render = (): void => {
    const grid = h('div', { class: 'office-grid' });
    for (const doc of documents) grid.append(tileFor(doc));
    if (documents.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('office'),
        h('strong', null, 'No documents here yet'),
        h('span', { class: 'drop-hint' },
          writable ? 'Create one above, upload, or drop files in a synced folder.'
            : 'This folder has no documents')));
    }
    const note = editingEnabled
      ? []
      : [h('div', { class: 'card office-note' },
          'In-browser editing is not configured on this server — documents open as downloads. ',
          h('span', { class: 'p-muted' }, 'Set the [office] section in ether.toml to enable it.'))];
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
        h('h1', { class: 'page-title' }, icon('office'), ' Documents'),
        h('span', { class: 'spacer' }),
        writable ? folderBtn : null,
        writable ? uploadBtn : null,
        writable ? newBtn : h('span', { class: 'badge soft' }, 'view-only'),
        deleteFolder,
        uploadInput),
      h('div', { class: 'office-crumbs' }, crumbs),
      ...note,
      h('div', { class: 'browser-split' },
        tree.el,
        h('div', { class: 'browser-main' }, grid)));
  };

  try {
    await api.officeEditorInfo('docx');
  } catch (err) {
    if ((err as ApiError).status === 503) {
      editingEnabled = false;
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
