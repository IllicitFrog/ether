// Native office view: a document suite over the node tree. Documents are
// ordinary files (so tray folder-sync just works); the browser view is a
// flat grid, and opening a document embeds the configured WOPI editor
// (OnlyOffice/Collabora) with a short-lived per-file token.

import { api, ApiError, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { fmtBytes, fmtWhen } from '../format';
import { icon } from '../icons';
import { state } from '../state';
import { confirmDialog } from './dialog';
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

// Documents live anywhere in the tree (synced folders included) — walk it.
async function collectDocuments(spaceId: string): Promise<NodeInfo[]> {
  const out: NodeInfo[] = [];
  const walk = async (parent: string | null): Promise<void> => {
    const children = await api.listChildren(spaceId, parent);
    for (const child of children) {
      if (child.is_dir) {
        await walk(child.id);
      } else if (isDocument(child)) {
        out.push(child);
      }
    }
  };
  await walk(null);
  out.sort((a, b) => (b.created_at ?? '').localeCompare(a.created_at ?? ''));
  return out;
}

function documentIcon(name: string): ReturnType<typeof icon> {
  const ext = extension(name);
  if (ext === 'xlsx' || ext === 'xls' || ext === 'ods' || ext === 'csv') return icon('listOl');
  if (ext === 'pptx' || ext === 'ppt' || ext === 'odp') return icon('photo');
  return icon('office');
}

const newFromTemplate = async (spaceId: string, base: string, ext: string): Promise<void> => {
  try {
    const template = await fetch(`/templates/blank.${ext}`);
    if (!template.ok) throw new Error('Template missing');
    const blob = await template.blob();
    for (let attempt = 0; attempt < 5; attempt++) {
      const name = attempt === 0 ? `${base}.${ext}` : `${base} ${attempt + 1}.${ext}`;
      try {
        const file = new File([blob], name, { type: blob.type });
        const node = await api.uploadFile(spaceId, null, file);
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

// Minimal picker over the template set; the blank files land in the space
// root and open straight into the editor.
function newDocumentDialog(spaceId: string): void {
  const kinds = [
    { label: 'Document', ext: 'docx', base: 'Untitled document', glyph: 'office' },
    { label: 'Spreadsheet', ext: 'xlsx', base: 'Untitled spreadsheet', glyph: 'listOl' },
    { label: 'Presentation', ext: 'pptx', base: 'Untitled presentation', glyph: 'photo' },
    { label: 'Text', ext: 'odt', base: 'Untitled text', glyph: 'file' },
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
          void newFromTemplate(spaceId, pickedName(kind.base), kind.ext);
        });
        return tile;
      })),
    h('div', { class: 'row-between' },
      h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'))));
  document.body.append(backdrop);
  nameInput.focus();
}

export async function officeView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'office' });
  let documents: NodeInfo[] = [];
  let editingEnabled = true;
  // Same rule the file browser grooms its UI by; the server enforces anyway.
  const writable = state.ownedSpaceIds.has(spaceId)
    || state.shared.some((e) => e.space_id === spaceId && e.node_id === null
      && e.role === 'editor');

  const refresh = async (): Promise<void> => {
    documents = await collectDocuments(spaceId);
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
        await api.uploadFile(spaceId, null, file);
      } catch (err) {
        toast(`${file.name}: ${(err as Error).message}`, 'error');
      }
    }
    await refresh();
  });
  const uploadBtn = h('button', { class: 'btn soft' }, icon('upload'), 'Upload');
  uploadBtn.addEventListener('click', () => uploadInput.click());
  const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New document');
  newBtn.addEventListener('click', () => newDocumentDialog(spaceId));

  const render = (): void => {
    const grid = h('div', { class: 'office-grid' });
    for (const doc of documents) {
      // div, not button: the tile carries a nested delete control.
      const tile = h('div', {
        class: 'office-tile',
        role: 'button',
        tabindex: '0',
        title: doc.name,
      },
        h('span', { class: 'office-tile-icon' }, documentIcon(doc.name)),
        h('span', { class: 'office-tile-name' }, doc.name),
        h('span', { class: 'office-tile-meta' }, `${extension(doc.name)} · ${fmtBytes(doc.size)}`),
        h('span', { class: 'office-tile-meta' }, fmtWhen(doc.created_at)),
        writable ? h('button', {
          class: 'icon-btn danger office-tile-del',
          title: 'Move to trash',
          onClick: async (event: Event) => {
            event.stopPropagation();
            const ok = await confirmDialog('Delete document',
              `“${doc.name}” moves to the trash and can be restored from there.`, 'Delete');
            if (!ok) return;
            try {
              await api.trash(doc.id);
              toast(`“${doc.name}” moved to trash`);
              await refresh();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, icon('trash')) : null);
      tile.addEventListener('click', () => {
        location.hash = `#/s/${spaceId}/n/${doc.id}`;
      });
      tile.addEventListener('keydown', (event: KeyboardEvent) => {
        if (event.key === 'Enter' || event.key === ' ') {
          event.preventDefault();
          location.hash = `#/s/${spaceId}/n/${doc.id}`;
        }
      });
      grid.append(tile);
    }
    if (documents.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('office'),
        h('strong', null, 'No documents yet'),
        h('span', { class: 'drop-hint' }, 'Create one above, upload, or drop files in a synced folder.')));
    }
    const note = editingEnabled
      ? []
      : [h('div', { class: 'card office-note' },
          'In-browser editing is not configured on this server — documents open as downloads. ',
          h('span', { class: 'p-muted' }, 'Set the [office] section in ether.toml to enable it.'))];
    body.replaceChildren(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon('office'), ' Documents'),
        h('span', { class: 'spacer' }),
        writable ? uploadBtn : null,
        writable ? newBtn : h('span', { class: 'badge soft' }, 'view-only'),
        uploadInput),
      ...note,
      grid);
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

  const back = h('button', { class: 'btn ghost' }, icon('chevronLeft'), ' All documents');
  back.addEventListener('click', () => {
    location.hash = `#/s/${spaceId}`;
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
    const ext = extension(node.name);
    const info = await api.officeEditorInfo(ext || 'docx');
    const token = await api.officeToken(node.id);
    const wopiSrc = `${info.wopi_url.replace(/\/$/, '')}/files/${node.id}`;
    // The editor page is a form POST target: wopisrc rides in the action
    // query, the access token in the body (how OnlyOffice's page reads
    // them; the spec's WOPI-host bootstrap).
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
    const form = h('form', {
      method: 'post',
      action: `${info.url}?wopisrc=${encodeURIComponent(wopiSrc)}`,
      target: 'office-editor-frame',
    },
      h('input', { type: 'hidden', name: 'access_token', value: token }),
      // OnlyOffice merges this into the editor config: forcesave makes the
      // Save button / Ctrl+S PutFile immediately instead of on session exit.
      h('input', {
        type: 'hidden',
        name: 'docs_api_config',
        value: JSON.stringify({ editorConfig: { customization: { forcesave: true } } }),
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
