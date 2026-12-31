// Diagrams space editor: a .drawio node opened in the self-hosted draw.io
// editor (iframe, JSON postMessage protocol) served from the server's
// web.drawio_dir. Saves land as ordinary file versions; the space
// itself browses through office-view in its diagrams flavor.

import { api } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { DIAG_EXT, officeView } from './office-view';
import { confirmDialog } from './dialog';
import { go } from './app-shell';
import { toast } from './toast';

// Diagram editing needs web.drawio_dir on the server; without it the
// file still browses and downloads.
async function editorEnabled(): Promise<boolean> {
  try {
    return (await fetch('/diagrams/index.html', { method: 'HEAD' })).ok;
  } catch {
    return false;
  }
}

export async function diagramsDocView(main: HTMLElement, spaceId: string,
                                      nodeId: string,
                                      startInView = false): Promise<void> {
  const node = await api.getNode(nodeId);
  // Folder deep links are browses; non-diagram files browse their folder.
  if (node.is_dir) {
    await officeView(main, spaceId, node.id, 'diagrams');
    return;
  }
  if (!DIAG_EXT.test(node.name)) {
    await officeView(main, spaceId, node.parent_id, 'diagrams');
    return;
  }

  const body = h('div', { class: 'office' });
  const status = h('span', { class: 'notes-save-status' }, '');
  // View re-opens the embed as draw.io's lightbox viewer (chrome=0 — with
  // ui=min the grayed read-only shell looks exactly like edit). Edit keeps
  // the working editor with Save; the src swap re-boots with its own flag.
  let viewing = startInView;
  const frameSrc = (viewing: boolean): string =>
    '/diagrams/index.html?embed=1&proto=json&xml=1&spin=1' +
    (viewing ? '&lightbox=1&chrome=0&nav=1' : '&ui=min&noExitBtn=1&saveAndExit=0');

  if (!(await editorEnabled())) {
    const download = h('button', { class: 'btn primary' }, icon('download'), 'Download');
    download.addEventListener('click', () => {
      void api.download(node.id).then((blob) => {
        const url = URL.createObjectURL(blob);
        const anchor = h('a', { href: url, download: node.name }) as HTMLAnchorElement;
        anchor.click();
        URL.revokeObjectURL(url);
      }).catch((err: Error) => toast(err.message, 'error'));
    });
    body.append(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon('diagrams'), ` ${node.name}`),
        h('span', { class: 'spacer' }),
        download),
      h('div', { class: 'card office-note' },
        'Diagram editing is not configured on this server. ',
        h('span', { class: 'p-muted' },
          'Set web.drawio_dir in ether.toml to a draw.io webapp to enable it.')));
    clear(main);
    main.append(body);
    return;
  }

  let saving = false;
  const saveXml = async (xml: string): Promise<void> => {
    if (saving) return; // an autosave landing during a save is the same content
    saving = true;
    status.textContent = 'saving…';
    try {
      const file = new File([xml], node.name, { type: 'application/xml' });
      const updated = await api.newVersion(nodeId, file, node.current_version_id);
      node.current_version_id = updated.current_version_id;
      node.size = updated.size;
      if (updated.conflictCopied) {
        // Another editor saved first: this drawing is preserved as its own
        // file rather than clobbering theirs — say so, and offer the reload.
        status.textContent = 'saved as conflict copy';
        toast('Someone saved first — your drawing was kept as a conflict copy', 'error');
        void (async () => {
          const reload = await confirmDialog(
            'Conflict — your drawing was kept as a copy',
            'Another editor saved first, so your version was preserved as a separate ' +
              'file. Reloading picks up their changes; yours stays in the space.',
            'Reload');
          if (reload) window.location.reload();
        })();
        return;
      }
      status.textContent = 'saved';
      window.setTimeout(() => {
        if (status.textContent === 'saved') status.textContent = '';
      }, 1500);
    } catch (err) {
      status.textContent = '';
      toast((err as Error).message, 'error');
    } finally {
      saving = false;
    }
  };

  // xml=1 is what makes draw.io's save deliver real XML instead of its
  // compressed urlFormat — without it nothing useful reaches the server.
  const frame = h('iframe', {
    class: 'diagrams-frame',
    title: node.name,
    src: frameSrc(viewing),
    allowfullscreen: 'true',
  }) as HTMLIFrameElement;
  const fullscreen = h('button', {
    class: 'btn soft',
    title: 'Toggle fullscreen editor',
    onClick: () => {
      if (document.fullscreenElement) void document.exitFullscreen();
      else void frame.requestFullscreen();
    },
  }, icon('maximize'), 'Fullscreen');
  const viewToggle = h('button', {
    class: `btn soft${viewing ? ' picked' : ''}`,
  }, icon(viewing ? 'pencil' : 'eye'), viewing ? 'Edit' : 'View');
  viewToggle.addEventListener('click', () => {
    viewing = !viewing;
    viewToggle.classList.toggle('picked', viewing);
    viewToggle.textContent = '';
    viewToggle.append(icon(viewing ? 'pencil' : 'eye'), viewing ? 'Edit' : 'View');
    status.textContent = '';
    frame.src = frameSrc(viewing);
  });
  const back = h('button', { class: 'btn ghost' }, icon('chevronLeft'), ' Back');
  back.addEventListener('click', () => {
    go(node.parent_id ? `#/s/${spaceId}/n/${node.parent_id}` : `#/s/${spaceId}`);
  });

  const onMessage = (event: MessageEvent): void => {
    if (event.origin !== location.origin || event.source !== frame.contentWindow) return;
    if (!document.contains(frame)) {
      window.removeEventListener('message', onMessage);
      return;
    }
    let msg: { event?: string; xml?: unknown; data?: unknown };
    try {
      msg = typeof event.data === 'string' ? JSON.parse(event.data) : event.data;
    } catch {
      return;
    }
    if (msg?.event === 'init') {
      void (async () => {
        // No sanitizing: the frame is same-origin, unsandboxed — isolation is
        // draw.io being bundled code we ship, not a browser guarantee.
        const xml = await (await api.download(nodeId)).text();
        const load: Record<string, unknown> = { action: 'load', xml, autosave: 1 };
        if (viewing) load.readOnly = true;
        frame.contentWindow?.postMessage(JSON.stringify(load), location.origin);
      })();
    } else if (msg?.event === 'save' || msg?.event === 'autosave') {
      // With xml=1 in the embed URL the payload rides msg.xml (msg.data is
      // only used by the compressed default format we don't request).
      const xml = typeof msg.xml === 'string' ? msg.xml
        : typeof msg.data === 'string' ? msg.data : '';
      if (xml && !viewing) void saveXml(xml);
    }
  };
  window.addEventListener('message', onMessage);

  body.append(
    h('div', { class: 'vault-head' },
      h('h1', { class: 'page-title' }, icon('diagrams'), ` ${node.name}`),
      h('span', { class: 'spacer' }),
      status,
      viewToggle,
      fullscreen,
      back),
    frame);
  clear(main);
  main.append(body);
}
