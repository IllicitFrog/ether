// Native media view for gallery spaces: folder navigation over the node tree,
// a responsive thumbnail grid (photos + videos), and a click-to-enlarge
// lightbox — <img> for photos, <video> for videos — with EXIF details.

import { api, getToken, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { on, state } from '../state';
import { makeFolderTree } from './folder-tree';
import { downloadNode, sharedTag } from './app-shell';
import { canWriteIn } from './browser-view';
import { moveDialog } from './move-dialog';
import { confirmDialog, promptDialog } from './dialog';
import { dropdown } from './dropdown';
import { shareDialog } from './share-dialog';
import { toast } from './toast';

const IMAGE_EXT = /\.(jpe?g|png|gif|bmp|webp)$/i;
const VIDEO_EXT = /\.(mp4|webm|mov|m4v|mkv)$/i;
const isPhoto = (n: NodeInfo) => !n.is_dir && IMAGE_EXT.test(n.name);
const isVideo = (n:NodeInfo) => !n.is_dir && VIDEO_EXT.test(n.name);
const isMedia = (n: NodeInfo) => isPhoto(n) || isVideo(n);

type SortMode = 'name' | 'date-desc' | 'date-asc' | 'device' | 'location';

const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July',
  'August', 'September', 'October', 'November', 'December'];

// EXIF DateTimeOriginal reads "YYYY:MM:DD HH:MM:SS" — make it sortable.
const sortableTaken = (node: NodeInfo): string | null => {
  const m = (node.media?.taken_at ?? '').match(/^(\d{4}):(\d{2}):(\d{2})(.*)$/);
  return m ? `${m[1]}-${m[2]}-${m[3]}${m[4]}` : null;
};

const monthLabel = (taken: string): string =>
  `${MONTHS[Number(taken.slice(5, 7)) - 1] ?? ''} ${taken.slice(0, 4)}`;

const coordLabel = (lat: number, lon: number): string =>
  `${Math.abs(lat).toFixed(2)}° ${lat >= 0 ? 'N' : 'S'}, ` +
  `${Math.abs(lon).toFixed(2)}° ${lon >= 0 ? 'E' : 'W'}`;

interface MediaGroup {
  label: string;
  rank: string; // '~' sorts unknown groups below every real one
  items: NodeInfo[];
}

// Groups photos by the selected sort mode; each group renders a section header.
function groupMedia(media: NodeInfo[], mode: SortMode): MediaGroup[] {
  const byName = (a: NodeInfo, b: NodeInfo) => a.name.localeCompare(b.name);
  if (mode === 'name') {
    return [{ label: '', rank: '', items: [...media].sort(byName) }];
  }
  const groups = new Map<string, MediaGroup>();
  const bucket = (key: string, label: string, rank: string): MediaGroup => {
    const found = groups.get(key);
    if (found) return found;
    const fresh: MediaGroup = { label, rank, items: [] };
    groups.set(key, fresh);
    return fresh;
  };
  for (const node of media) {
    if (mode === 'device') {
      const label = [node.media?.make, node.media?.model]
        .filter((part) => part != null && part.trim().length > 0).join(' ');
      bucket(label || '?', label || 'Unknown device', label ? label.toLowerCase() : '~')
        .items.push(node);
    } else if (mode === 'location') {
      const meta = node.media;
      if (meta?.lat != null && meta?.lon != null) {
        const key = `${meta.lat.toFixed(2)},${meta.lon.toFixed(2)}`;
        bucket(key, coordLabel(meta.lat, meta.lon), key).items.push(node);
      } else {
        bucket('?', 'No location', '~').items.push(node);
      }
    } else {
      const taken = sortableTaken(node);
      if (taken) {
        const key = taken.slice(0, 7); // YYYY-MM
        bucket(key, monthLabel(taken), key).items.push(node);
      } else {
        bucket('?', 'Unknown date', '~').items.push(node);
      }
    }
  }
  const known = [...groups.values()].filter((g) => g.rank !== '~')
    .sort((a, b) => a.rank.localeCompare(b.rank));
  const unknown = [...groups.values()].filter((g) => g.rank === '~');
  if (mode === 'date-desc') known.reverse();
  for (const group of [...known, ...unknown]) {
    if (mode === 'date-desc' || mode === 'date-asc') {
      const byTaken = (a: NodeInfo, b: NodeInfo) =>
        (sortableTaken(a) ?? '').localeCompare(sortableTaken(b) ?? '');
      group.items.sort(mode === 'date-desc' ? (a, b) => byTaken(b, a) : byTaken);
    } else {
      group.items.sort(byName);
    }
  }
  return [...known, ...unknown];
}

interface Crumb {
  id: string | null; // null = space root
  name: string;
}

export async function photosView(
  main: HTMLElement,
  spaceId: string,
  openNodeId?: string | null,
): Promise<void> {
  state.spaceId = spaceId;
  const body = h('div', { class: 'photos' });
  let path: Crumb[] = [];
  let sortMode: SortMode = 'name';
  // Same rule the file browser grooms its UI by; the server enforces anyway.
  let writable = false;

  const contentUrl = (nodeId: string): string =>
    `/api/v1/nodes/${nodeId}/content?token=${encodeURIComponent(getToken())}`;

  // Folder sidebar: folders live in their own tree area; the grid shows media.
  const tree = makeFolderTree(spaceId, 'All media', 'photo', null, (id) => {
    void (async () => {
      if (!id) {
        path = [];
      } else {
        try {
          path = (await api.pathTo(id)).map((n) => ({ id: n.id, name: n.name }));
        } catch {
          return;
        }
      }
      await refresh();
    })();
  });

  const renderFolder = async (parent: string | null) => {
    const nodes = await api.listChildren(spaceId, parent, false, true);
    const media = nodes.filter(isMedia);

    const grid = h('div', { class: 'photo-grid' });
    for (const group of groupMedia(media, sortMode)) {
      if (group.label) grid.append(h('div', { class: 'grid-group-head' }, group.label));
      for (const node of group.items) {
        grid.append(isVideo(node) ? videoTile(node, group.items) : thumbTile(node, group.items));
      }
    }
    if (media.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('photo'),
        h('strong', null, 'Nothing here yet'),
        h('span', { class: 'drop-hint' }, 'Add photos or videos with the button above.')));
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
    const rename = writable ? h('button', { class: 'btn soft' }, icon('pencil'), 'Rename') : null;
    rename?.addEventListener('click', async () => {
      const current = order[index];
      const to = await promptDialog('Rename', 'New name', current.name);
      if (!to || to === current.name) return;
      try {
        order[index] = await api.renameNode(current.id, to);
        show();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const download = h('button', { class: 'btn soft' }, icon('download'), 'Download');
    download.addEventListener('click', () => {
      void downloadNode(order[index].id, order[index].name);
    });
    // Anyone who can open the picture may publish a read-only link to it.
    const share = h('button', { class: 'btn soft' }, icon('share'), 'Share');
    share.addEventListener('click', () => {
      void shareDialog(order[index]);
    });
    const move = writable ? h('button', { class: 'btn soft' }, icon('folder'), 'Move') : null;
    move?.addEventListener('click', async () => {
      if (await moveDialog(spaceId, order[index])) {
        close();
        await refresh();
        void tree.refresh();
      }
    });
    const del = writable
      ? h('button', { class: 'btn soft danger-hover' }, icon('trash'), 'Delete')
      : null;
    prev.addEventListener('click', () => step(-1));
    next.addEventListener('click', () => step(1));
    del?.addEventListener('click', async () => {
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
      h('div', { class: 'lightbox-bar' },
        prev, counter, next, download, share, rename, move, del),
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
    writable = canWriteIn(spaceId,
      path.map((c) => c.id).filter((id): id is string => id != null));
    const crumbs = h('nav', { class: 'photo-crumbs' },
      h('button', {
        class: 'crumb',
        onClick: () => {
          path = [];
          tree.setSelected(null);
          void refresh();
        },
      }, 'All media'));
    path.forEach((step, i) => {
      crumbs.append(h('span', { class: 'crumb-sep' }, '›'));
      crumbs.append(h('button', {
        class: 'crumb',
        onClick: () => {
          path = path.slice(0, i + 1);
          tree.setSelected(step.id);
          void refresh();
        },
      }, step.name));
    });
    const sharedFrom = sharedTag(spaceId);
    if (sharedFrom != null) crumbs.append(sharedFrom);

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

    const sortSelect = dropdown({
      value: sortMode,
      title: 'Sort photos',
      items: [
        { value: 'name', label: 'Name' },
        { value: 'date-desc', label: 'Newest first' },
        { value: 'date-asc', label: 'Oldest first' },
        { value: 'device', label: 'Device' },
        { value: 'location', label: 'Location' },
      ],
      onChange: (value) => {
        sortMode = value as SortMode;
        void refresh();
      },
    });

    const newFolder = h('button', { class: 'btn soft' }, icon('folder'), 'New folder');
    newFolder.addEventListener('click', async () => {
      const name = await promptDialog('New folder', 'Folder name');
      if (!name) return;
      try {
        await api.mkdir(spaceId, path.length > 0 ? path[path.length - 1].id : null, name);
        await tree.refresh();
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    // The delete action lives in the header bar, only inside a folder.
    let deleteFolderBtn: HTMLElement | null = null;
    if (path.length > 0 && writable) {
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
          void tree.reveal(path.length > 0 ? path[path.length - 1].id : null);
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
    }

    body.replaceChildren(
      h('div', { class: 'browser-head' },
        h('div', { class: 'crumbs' }, crumbs),
        h('div', { class: 'browser-actions' },
          writable ? newFolder : null,
          writable ? upload : h('span', { class: 'badge soft' }, 'view-only')),
        deleteFolderBtn),
      h('div', { class: 'sort-row' }, sortSelect),
      h('div', { class: 'browser-split' },
        tree.el,
        h('div', { class: 'browser-main' }, grid)));
  }

  await refresh();
  clear(main);
  main.append(body);
  void tree.reveal(null);
  // Deep link from global search: open the lightbox directly on the routed
  // photo when it sits at the root; a moved or trashed one just shows the grid.
  if (openNodeId) {
    try {
      const nodes = await api.listChildren(spaceId, null, false, true);
      const target = nodes.find((n) => n.id === openNodeId && isMedia(n));
      if (target) openLightbox(target, nodes);
    } catch {
      /* stale deep link — the grid is the right fallback */
    }
  }
  const off = on('refresh', () => {
    if (state.spaceId === spaceId) void refresh();
  });
  const offNav = on('nav-away', () => {
    off();
    offNav();
  });
}
