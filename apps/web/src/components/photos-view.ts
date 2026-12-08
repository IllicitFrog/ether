// Native gallery for pictures spaces: folder navigation over the node tree,
// a responsive thumbnail grid, and a click-to-enlarge lightbox with EXIF
// details. Mirrors the Qt photos page.

import { api, getToken, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

const IMAGE_EXT = /\.(jpe?g|png|gif|bmp|webp)$/i;

interface Crumb {
  id: string | null; // null = space root
  name: string;
}

export async function photosView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'photos' });
  let path: Crumb[] = [];

  const renderFolder = async (parent: string | null) => {
    const nodes = await api.listChildren(spaceId, parent);
    const folders = nodes.filter((n) => n.is_dir);
    const photos = nodes.filter((n) => !n.is_dir && IMAGE_EXT.test(n.name));

    const grid = h('div', { class: 'photo-grid' });
    for (const folder of folders) {
      const tile = h('button', { class: 'photo-folder', title: folder.name },
        icon('folder'),
        h('span', null, folder.name));
      tile.addEventListener('click', () => {
        path.push({ id: folder.id, name: folder.name });
        void refresh();
      });
      grid.append(tile);
    }
    for (const photo of photos) {
      grid.append(thumbTile(photo, photos));
    }
    if (folders.length === 0 && photos.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('photo'),
        h('strong', null, 'No photos here yet'),
        h('span', { class: 'drop-hint' }, 'Add photos with the button above.')));
    }
    return grid;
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

  const openLightbox = (photo: NodeInfo, siblings: NodeInfo[]) => {
    const order = siblings.filter((n) => !n.is_dir && IMAGE_EXT.test(n.name));
    let index = order.findIndex((n) => n.id === photo.id);

    const img = h('img', { class: 'lightbox-img', alt: photo.name }) as HTMLImageElement;
    const meta = h('div', { class: 'lightbox-meta p-muted' });
    const counter = h('span', { class: 'lightbox-counter' }, `${index + 1} / ${order.length}`);

    const show = () => {
      const current = order[index];
      img.src = api.thumbUrl(current.id, getToken(), 1024);
      counter.textContent = `${index + 1} / ${order.length}`;
      meta.replaceChildren(h('span', null, '…'));
      api.photoMeta(current.id)
        .then((info) => {
          if (order[index].id !== current.id) return;
          const bits = [
            info.taken_at && `Taken ${info.taken_at}`,
            (info.make || info.model) && `Camera ${info.make} ${info.model}`.trim(),
            `${info.width} × ${info.height}`,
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
      if (!confirm(`Delete “${order[index].name}”?`)) return;
      try {
        await api.trash(order[index].id);
        toast('Photo deleted', 'success');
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
      h('div', { class: 'lightbox-stage' }, img),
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
      }, 'All photos'));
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
    const upload = h('button', { class: 'btn primary' }, icon('upload'), 'Add photos');
    upload.addEventListener('click', async () => {
      const input = h('input', { type: 'file', multiple: '', accept: 'image/*' }) as HTMLInputElement;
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
        toast('Photos uploaded', 'success');
        await refresh();
      });
    });

    const newFolder = h('button', { class: 'btn soft' }, icon('folder'), 'New folder');
    newFolder.addEventListener('click', async () => {
      const name = prompt('Folder name');
      if (!name) return;
      try {
        await api.mkdir(spaceId, path.length > 0 ? path[path.length - 1].id : null, name);
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    body.replaceChildren(
      h('div', { class: 'browser-head' },
        h('div', { class: 'crumbs' }, crumbs),
        h('div', { class: 'browser-actions' }, newFolder, upload)),
      grid);
  }

  await refresh();
  clear(main);
  main.append(body);
}
