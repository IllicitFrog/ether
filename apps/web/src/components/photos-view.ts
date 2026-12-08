// Native media view for gallery spaces: folder navigation over the node tree,
// a responsive thumbnail grid (photos + videos), and a click-to-enlarge
// lightbox — <img> for photos, <video> for videos — with EXIF details.
// Mirrors the Qt photos page.

import { api, getToken, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog, promptDialog } from './dialog';
import { toast } from './toast';

const IMAGE_EXT = /\.(jpe?g|png|gif|bmp|webp)$/i;
const VIDEO_EXT = /\.(mp4|webm|mov|m4v|mkv)$/i;
const isPhoto = (n: NodeInfo) => !n.is_dir && IMAGE_EXT.test(n.name);
const isVideo = (n:NodeInfo) => !n.is_dir && VIDEO_EXT.test(n.name);
const isMedia = (n: NodeInfo) => isPhoto(n) || isVideo(n);

interface Crumb {
  id: string | null; // null = space root
  name: string;
}

export async function photosView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'photos' });
  let path: Crumb[] = [];

  const contentUrl = (nodeId: string): string =>
    `/api/v1/nodes/${nodeId}/content?token=${encodeURIComponent(getToken())}`;

  const renderFolder = async (parent: string | null) => {
    const nodes = await api.listChildren(spaceId, parent);
    const folders = nodes.filter((n) => n.is_dir);
    const media = nodes.filter(isMedia);

    const grid = h('div', { class: 'photo-grid' });
    for (const folder of folders) {
      grid.append(folderTile(folder));
    }
    for (const node of media) {
      grid.append(isVideo(node) ? videoTile(node, media) : thumbTile(node, media));
    }
    if (folders.length === 0 && media.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('photo'),
        h('strong', null, 'Nothing here yet'),
        h('span', { class: 'drop-hint' }, 'Add photos or videos with the button above.')));
    }
    return grid;
  };

  const folderTile = (folder: NodeInfo) => {
    const tile = h('button', { class: 'photo-folder', title: folder.name },
      icon('folder'),
      h('span', null, folder.name));
    tile.addEventListener('click', () => {
      path.push({ id: folder.id, name: folder.name });
      void refresh();
    });
    return tile;
  };

  const thumbTile = (photo: NodeInfo, siblings: NodeInfo[]) => {
    const tile = h('button', {
      class: 'photo-tile',
      title: `${photo.name} — click to enlarge`,
    }, h('img', {
      src: api.thumbUrl(photo.id, getToken()),
      alt: photo.name,
      loading: 'lazy',
    }));
    tile.addEventListener('click', () => openLightbox(photo, siblings));
    return tile;
  };

  // No server-side poster generation for videos: a film-icon tile.
  const videoTile = (video: NodeInfo, siblings: NodeInfo[]) => {
    const tile = h('button', {
      class: 'photo-tile photo-tile-video',
      title: `${video.name} — click to play`,
    },
      icon('video'),
      h('span', { class: 'photo-tile-name' }, video.name));
    tile.addEventListener('click', () => openLightbox(video, siblings));
    return tile;
  };

  const openLightbox = (start: NodeInfo, siblings: NodeInfo[]) => {
    const order = siblings.filter(isMedia);
    let index = order.findIndex((n) => n.id === start.id);

    const stage = h('div', { class: 'lightbox-stage' });
    const meta = h('div', { class: 'lightbox-meta p-muted' });
    const counter = h('span', { class: 'lightbox-counter' }, `${index + 1} / ${order.length}`);

    const show = () => {
      const current = order[index];
      stage.replaceChildren();
      counter.textContent = `${index + 1} / ${order.length}`;
      if (isVideo(current)) {
        stage.append(h('video', {
          class: 'lightbox-video',
          controls: '',
          preload: 'metadata',
          src: contentUrl(current.id),
        }));
        meta.replaceChildren(h('span', null, current.name));
        return;
      }
      const img = h('img', { class: 'lightbox-img', alt: current.name }) as HTMLImageElement;
      img.src = api.thumbUrl(current.id, getToken(), 1024);
      stage.append(img);
      meta.replaceChildren(h('span', null, '…'));
      api.photoMeta(current.id)
        .then((info) => {
          if (order[index].id !== current.id) return;
          // EXIF strings can be empty or carry control characters (synthetic
          // or damaged files): only show printable, plausible values.
          const printable = (v: string) =>
            v.trim().length > 0 && /^[ -~]+$/.test(v.trim()) ? v.trim() : null;
          const bits = [
            printable(info.taken_at) && `Taken ${printable(info.taken_at)}`,
            (printable(info.make) || printable(info.model)) &&
              `Camera ${[printable(info.make), printable(info.model)].filter(Boolean).join(' ')}`,
            (info.width > 0 || info.height > 0) && `${info.width} × ${info.height}`,
            info.lat != null && info.lon != null &&
              `Location ${info.lat.toFixed(4)}, ${info.lon.toFixed(4)}`,
          ].filter(Boolean);
          meta.replaceChildren(bits.length > 0 ? bits.join(' · ') : 'No metadata for this photo.');
        })
        .catch(() => meta.replaceChildren(h('span', null, 'No metadata for this photo.')));
    };

    const close = () => {
      overlay.remove();
      document.removeEventListener('keydown', onKey);
    };
    const step = (delta: number) => {
      index = (index + delta + order.length) % order.length;
      show();
    };

    const prev = h('button', { class: 'btn soft', title: 'Previous' }, '‹');
    const next = h('button', { class: 'btn soft', title: 'Next' }, '›');
    const del = h('button', { class: 'btn soft danger-hover' }, icon('trash'), 'Delete');
    prev.addEventListener('click', () => step(-1));
    next.addEventListener('click', () => step(1));
    del.addEventListener('click', async () => {
      const current = order[index];
      const ok = await confirmDialog('Delete',
        `“${current.name}” moves to the trash and can be restored from there.`);
      if (!ok) return;
      try {
        await api.trash(current.id);
        toast('Deleted', 'success');
        close();
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    const onKey = (ev: KeyboardEvent) => {
      if (ev.key === 'Escape') close();
      if (ev.key === 'ArrowLeft') step(-1);
      if (ev.key === 'ArrowRight') step(1);
    };
    const closer = h('button', { class: 'lightbox-close', title: 'Close' }, icon('close'));
    closer.addEventListener('click', close);
    const overlay = h('div', { class: 'lightbox' },
      stage,
      h('div', { class: 'lightbox-bar' }, prev, counter, next, del),
      closer,
      meta);
    overlay.addEventListener('click', (ev) => {
      if (ev.target === overlay) close();
    });
    document.addEventListener('keydown', onKey);
    document.body.append(overlay);
    show();
  };

  async function refresh(): Promise<void> {
    const parent = path.length > 0 ? path[path.length - 1].id : null;
    const crumbs = h('nav', { class: 'photo-crumbs' },
      h('button', {
        class: 'crumb',
        onClick: () => {
          path = [];
          void refresh();
        },
      }, 'All media'));
    path.forEach((step, i) => {
      crumbs.append(h('span', { class: 'crumb-sep' }, '›'));
      crumbs.append(h('button', {
        class: 'crumb',
        onClick: () => {
          path = path.slice(0, i + 1);
          void refresh();
        },
      }, step.name));
    });

    const grid = await renderFolder(parent);
    const upload = h('button', { class: 'btn primary' }, icon('upload'), 'Add photos or videos');
    upload.addEventListener('click', async () => {
      const input = h('input', {
        type: 'file', multiple: '', accept: 'image/*,video/*',
      }) as HTMLInputElement;
      input.click();
      input.addEventListener('change', async () => {
        for (const file of input.files ?? []) {
          try {
            await api.uploadFile(spaceId, path.length > 0 ? path[path.length - 1].id : null, file);
          } catch (err) {
            toast((err as Error).message, 'error');
            return;
          }
        }
        toast('Upload complete', 'success');
        await refresh();
      });
    });

    const newFolder = h('button', { class: 'btn soft' }, icon('folder'), 'New folder');
    newFolder.addEventListener('click', async () => {
      const name = await promptDialog('New folder', 'Folder name');
      if (!name) return;
      try {
        await api.mkdir(spaceId, path.length > 0 ? path[path.length - 1].id : null, name);
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    // The delete action lives in the header bar, only inside a folder.
    let deleteFolderBtn: HTMLElement | null = null;
    if (path.length > 0) {
      const current = path[path.length - 1];
      deleteFolderBtn = h('button', {
        class: 'btn soft danger-hover browser-delete',
        title: 'Delete folder',
      }, icon('trash'), 'Delete');
      deleteFolderBtn.addEventListener('click', async () => {
        const ok = await confirmDialog(
          'Delete folder',
          `“${current.name}” and everything inside move to the trash and can be restored from there.`,
          'Delete folder',
        );
        if (!ok || !current.id) return;
        try {
          await api.trash(current.id);
          toast(`Folder “${current.name}” deleted`, 'success');
          path.pop();
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
    }

    body.replaceChildren(
      h('div', { class: 'browser-head' },
        h('div', { class: 'crumbs' }, crumbs),
        h('div', { class: 'browser-actions' }, newFolder, upload),
        deleteFolderBtn),
      grid);
  }

  await refresh();
  clear(main);
  main.append(body);
}
