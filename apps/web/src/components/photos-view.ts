// Native media view for gallery spaces: folder navigation over the node tree,
// a responsive thumbnail grid (photos + videos), and a click-to-enlarge
// lightbox — <img> for photos, <video> for videos — with a rotate/crop editor
// and per-photo tags (chip filter, tag manager).

import { api, mediaSrc, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { on, state } from '../state';
import { makeFolderTree } from './folder-tree';
import { downloadNode, sharedTag } from './app-shell';
import { canWriteIn } from './browser-view';
import { moveDialog } from './move-dialog';
import { bulkRenameDialog } from './bulk-rename-dialog';
import { confirmDialog, promptDialog } from './dialog';
import { openImageEditor } from './image-editor';
import { dropdown } from './dropdown';
import { shareDialog } from './share-dialog';
import { toast } from './toast';

const IMAGE_EXT = /\.(jpe?g|png|gif|bmp|webp)$/i;
const VIDEO_EXT = /\.(mp4|webm|mov|m4v|mkv)$/i;
const isPhoto = (n: NodeInfo) => !n.is_dir && IMAGE_EXT.test(n.name);
const isVideo = (n: NodeInfo) => !n.is_dir && VIDEO_EXT.test(n.name);
const isMedia = (n: NodeInfo) => isPhoto(n) || isVideo(n);
// Tree sentinel for the virtual "All media" entry — never a real node id.
const ALL_MEDIA = 'view:all-media';
// The server-side edit path decodes JPEG, PNG and WebP (libwebp); GIF is
// refused, a re-encode would destroy its animation.
const isEditablePhoto = (n: NodeInfo) => isPhoto(n) && /\.(jpe?g|png|webp)$/i.test(n.name);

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
  let allMode = false; // viewing the "All media" aggregate instead of one folder
  let sortMode: SortMode = 'name';
  // Same rule the file browser grooms its UI by; the server enforces anyway.
  let writable = false;
  // Gallery tags: the chips row filters the current view; the lightbox edits.
  let activeTag: string | null = null;
  let tagCounts: Array<{ tag: string; count: number }> = [];

  const contentUrl = (nodeId: string): string => mediaSrc(`/api/v1/nodes/${nodeId}/content`);

  // Mass selection over the checked media tiles: bulk move, rename and
  // trash ride the same per-node endpoints as the lightbox buttons.
  const selected = new Set<string>();
  let listed: NodeInfo[] = [];
  // What the grid currently shows — the tag chip may hide a subset, and
  // select-all and the bulk buttons must never touch hidden photos.
  const visibleMedia = (): NodeInfo[] => {
    const tag = activeTag;
    return tag == null
      ? listed
      : listed.filter((n) => n.media?.tags?.includes(tag) === true);
  };
  const selAll = h('input', { type: 'checkbox', title: 'Select all' }) as HTMLInputElement;
  const selCount = h('strong', null, '');
  const selBtns: HTMLElement[] = [];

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
      const picked = visibleMedia().filter((n) => selected.has(n.id));
      if (await moveDialog(spaceId, picked)) await refresh();
    },
  }, icon('folder'), 'Move');
  const renameSelBtn = h('button', {
    class: 'btn soft',
    onClick: async () => {
      const picked = visibleMedia().filter((n) => selected.has(n.id));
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
  const deleteSelBtn = h('button', {
    class: 'btn danger',
    onClick: async () => {
      const count = selected.size;
      const ok = await confirmDialog('Move to trash',
        `Move ${count} item${count === 1 ? '' : 's'} to the trash? ` +
          'They can be restored from there.',
        'Move to trash');
      if (!ok) return;
      const picked = visibleMedia().filter((n) => selected.has(n.id));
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
  selBtns.push(clearSelBtn, moveSelBtn, renameSelBtn, deleteSelBtn);
  const selbar = h('div', { class: 'sel-bar' }, selAll, h('span', null, 'Select all'),
    selCount, clearSelBtn, moveSelBtn, renameSelBtn, deleteSelBtn);

  // Re-applies the selection to the freshly painted tiles: prunes stale ids,
  // aligns checkboxes, and drives the select-all + strip states.
  const syncSelection = (): void => {
    const live = new Set(visibleMedia().map((node) => node.id));
    for (const id of selected) {
      if (!live.has(id)) selected.delete(id);
    }
    for (const box of document.querySelectorAll<HTMLInputElement>(
      '.photo-grid .photo-sel')) {
      box.checked = selected.has(box.dataset.nodeId ?? '');
    }
    const visible = visibleMedia();
    selAll.checked = visible.length > 0 && selected.size === visible.length;
    selAll.indeterminate = selected.size > 0 && selected.size < visible.length;
    selCount.textContent = selected.size > 0 ? `${selected.size} selected` : '';
    for (const btn of selBtns) btn.style.display = selected.size > 0 ? '' : 'none';
  };
  selAll.addEventListener('change', () => {
    selected.clear();
    if (selAll.checked) {
      for (const node of visibleMedia()) selected.add(node.id);
    }
    syncSelection();
  });

  // Folder sidebar: folders live in their own tree area; the grid shows
  // media. Create sits beside the FOLDERS heading (writable folders only).
  const createBtn = h('button', {
    class: 'btn soft tree-create',
    title: 'New folder',
    onClick: async () => {
      const name = await promptDialog('New folder', 'Folder name');
      if (!name) return;
      try {
        await api.mkdir(spaceId, path.length > 0 ? path[path.length - 1].id : null, name);
        await tree.refresh();
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, 'Create');
  const tree = makeFolderTree(spaceId, 'Root', 'folder', null, (id) => {
    void (async () => {
      if (id === ALL_MEDIA) {
        allMode = true;
      } else {
        allMode = false;
        if (!id) {
          path = [];
        } else {
          try {
            path = (await api.pathTo(id)).map((n) => ({ id: n.id, name: n.name }));
          } catch {
            return;
          }
        }
      }
      await refresh();
    })();
  }, createBtn, {
    canDelete: () => writable,
    // Browsing a deleted folder leaves the grid orphaned: fall back to its
    // nearest surviving ancestor (Root above it).
    onDeleted: async (folder) => {
      const index = path.findIndex((p) => p.id === folder.id);
      if (index < 0) return;
      path = path.slice(0, index);
      tree.setSelected(path.length > 0 ? path[path.length - 1].id : null);
      allMode = false;
      await refresh();
    },
  }, { id: ALL_MEDIA, label: 'All media', icon: 'photo' });

  // The tile grid shared by folder browsing and the All media aggregate:
  // groups by the active sort mode, overlays bulk-selection checkboxes.
  // Renders the listed media as the tag filter shapes it.
  const mediaGrid = (): HTMLElement => {
    // The tag chip filters what is already listed — no refetch, the listing
    // carries every photo's tags.
    const shown = visibleMedia();
    const grid = h('div', { class: 'photo-grid' });
    for (const group of groupMedia(shown, sortMode)) {
      if (group.label) grid.append(h('div', { class: 'grid-group-head' }, group.label));
      for (const node of group.items) {
        const tile = isVideo(node) ? videoTile(node, group.items) : thumbTile(node, group.items);
        if (!writable) {
          grid.append(tile);
          continue;
        }
        // The checkbox overlays the tile; picking one must not open the
        // lightbox underneath it.
        const check = h('input', {
          type: 'checkbox', class: 'photo-sel', 'data-node-id': node.id,
        }) as HTMLInputElement;
        check.addEventListener('click', (event) => event.stopPropagation());
        check.addEventListener('change', () => {
          if (check.checked) selected.add(node.id);
          else selected.delete(node.id);
          syncSelection();
        });
        grid.append(h('div', { class: 'photo-wrap' }, tile, check));
      }
    }
    if (shown.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('photo'),
        activeTag != null
          ? h('div', null,
              h('strong', null, `No photos tagged “${activeTag}”`),
              h('span', { class: 'drop-hint' }, 'Pick another tag or clear the filter.'))
          : h('div', null,
              h('strong', null, 'Nothing here yet'),
              h('span', { class: 'drop-hint' }, 'Add photos or videos with the button above.'))));
    }
    return grid;
  };

  // Tag chips live above the grid; the grid itself re-renders from the
  // already-listed media, so toggling a chip never refetches.
  const tagRow = h('div', { class: 'tag-filter-row' });
  const gridHost = h('div');

  const renderTagChips = (): void => {
    clear(tagRow);
    if (tagCounts.length === 0) return;
    for (const { tag, count } of tagCounts) {
      const chip = h('button', {
        class: `tag-chip${activeTag === tag ? ' on' : ''}`,
        title: `Filter by “${tag}”`,
      }, tag, h('span', { class: 'tag-count' }, String(count)));
      chip.addEventListener('click', () => {
        activeTag = activeTag === tag ? null : tag;
        applyTagFilter();
      });
      tagRow.append(chip);
    }
    if (activeTag != null) {
      const clearChip = h('button', {
        class: 'tag-chip tag-clear', title: 'Clear the tag filter',
      }, icon('close'));
      clearChip.addEventListener('click', () => {
        activeTag = null;
        applyTagFilter();
      });
      tagRow.append(clearChip);
    }
    if (writable) {
      const manage = h('button', {
        class: 'icon-btn', title: 'Manage tags', 'aria-label': 'Manage tags',
      }, icon('gear'));
      manage.addEventListener('click', () => manageTagsDialog());
      tagRow.append(manage);
    }
  };

  const applyTagFilter = (): void => {
    gridHost.replaceChildren(mediaGrid());
    renderTagChips();
  };

  // Per-space tag manager: renaming onto an existing tag merges them;
  // delete strips the tag from every photo. onChanged re-syncs the chips,
  // the active filter and the grid behind it.
  const manageTagsDialog = (): void => {
    void (async () => {
      const backdrop = h('div', { class: 'modal-backdrop' });
      const list = h('div', { class: 'tag-manager-list' });

      const row = (entry: { tag: string; count: number }, reload: () => Promise<void>) => {
        const input = h('input', {
          class: 'input', type: 'text', value: entry.tag,
          placeholder: 'new name (Enter to merge)',
        }) as HTMLInputElement;
        const commit = async () => {
          const to = input.value.trim();
          if (!to || to === entry.tag) return;
          try {
            const affected = await api.renamePhotoTag(spaceId, entry.tag, to);
            toast(`Tag renamed on ${affected} photo${affected === 1 ? '' : 's'}`, 'success');
            if (activeTag === entry.tag) activeTag = to;
            void refreshTagCounts();
            applyTagFilter();
            await reload();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        };
        input.addEventListener('keydown', (ev) => {
          if (ev.key === 'Enter') {
            ev.preventDefault();
            void commit();
          }
        });
        const del = h('button', {
          class: 'btn soft danger-hover', title: 'Delete tag',
          'aria-label': `Delete tag ${entry.tag}`,
        }, icon('trash'));
        del.addEventListener('click', async () => {
          const ok = await confirmDialog('Delete tag',
            `“${entry.tag}” is removed from ${entry.count} photo${entry.count === 1 ? '' : 's'}.`);
          if (!ok) return;
          try {
            const affected = await api.deletePhotoTag(spaceId, entry.tag);
            toast(`Tag deleted from ${affected} photo${affected === 1 ? '' : 's'}`, 'success');
            if (activeTag === entry.tag) activeTag = null;
            void refreshTagCounts();
            applyTagFilter();
            await reload();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        return h('div', { class: 'tag-manager-row' },
          h('span', { class: 'tag-manager-name' }, entry.tag,
            h('span', { class: 'p-muted' }, ` · ${entry.count}`)),
          input, del);
      };

      const reload = async () => {
        const tags = await api.listPhotoTags(spaceId);
        tagCounts = tags;
        list.replaceChildren(...(tags.length > 0
          ? tags.map((entry) => row(entry, reload))
          : [h('p', { class: 'p-muted' }, 'No tags in this space yet.')]));
      };

      const close = h('button', { class: 'btn', type: 'button' }, 'Done');
      close.addEventListener('click', () => backdrop.remove());
      backdrop.append(h('div', { class: 'modal tag-manager' },
        h('div', { class: 'modal-head' }, h('h2', null, 'Manage tags')),
        list,
        h('div', { class: 'row-between' }, close)));
      backdrop.addEventListener('click', (event) => {
        if (event.target === backdrop) backdrop.remove();
      });
      document.body.append(backdrop);
      await reload();
    })();
  };

  const refreshTagCounts = async (): Promise<void> => {
    try {
      tagCounts = await api.listPhotoTags(spaceId);
    } catch {
      /* a failed count fetch only leaves the chips stale */
    }
    renderTagChips();
  };

  const renderFolder = async (parent: string | null) => {
    const nodes = await api.listChildren(spaceId, parent, false, true);
    const media = nodes.filter(isMedia);
    listed = media;
    return mediaGrid();
  };

  // All media: every photo and video in the space, all folders included.
  // The nodes API lists one level at a time, so this walks the tree — the
  // level fan-out runs in parallel, fine at personal-scale folder counts.
  const renderAllMedia = async () => {
    const media: NodeInfo[] = [];
    const walk = async (parent: string | null): Promise<void> => {
      const nodes = await api.listChildren(spaceId, parent, false, true);
      media.push(...nodes.filter(isMedia));
      await Promise.all(nodes.filter((n) => n.is_dir).map((dir) => walk(dir.id)));
    };
    await walk(null);
    listed = media;
    return mediaGrid();
  };

  const thumbTile = (photo: NodeInfo, siblings: NodeInfo[]) => {
    const tile = h('button', {
      class: 'photo-tile',
      title: `${photo.name} — click to enlarge`,
    }, h('img', {
      src: api.thumbUrl(photo.id, 256, photo.current_version_id),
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
    const title = h('div', { class: 'lightbox-title' });
    const counter = h('span', { class: 'lightbox-counter' }, `${index + 1} / ${order.length}`);

    const show = () => {
      const current = order[index];
      stage.replaceChildren();
      counter.textContent = `${index + 1} / ${order.length}`;
      title.textContent = current.name;
      renderTags();
      if (isVideo(current)) {
        stage.append(h('video', {
          class: 'lightbox-video',
          controls: '',
          preload: 'metadata',
          src: contentUrl(current.id),
        }));
        return;
      }
      const img = h('img', { class: 'lightbox-img', alt: current.name }) as HTMLImageElement;
      img.src = api.thumbUrl(current.id, 1024, current.current_version_id);
      stage.append(img);
    };

    const close = () => {
      overlay.remove();
      document.removeEventListener('keydown', onKey);
    };
    const step = (delta: number) => {
      index = (index + delta + order.length) % order.length;
      show();
    };

    const prev = h('button', { class: 'lightbox-step', title: 'Previous' }, icon('chevronLeft'));
    const next = h('button', { class: 'lightbox-step', title: 'Next' }, icon('chevron'));
    const rename = writable ? h('button', { class: 'btn soft' }, icon('pencil'), 'Rename') : null;
    rename?.addEventListener('click', async () => {
      const current = order[index];
      const to = await promptDialog('Rename', 'New name', current.name);
      if (!to || to === current.name) return;
      try {
        order[index] = await api.renameNode(current.id, to);
        show();
        await refresh(); // the grid behind the lightbox still shows the old name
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
    const edit = writable ? h('button', { class: 'btn soft' }, icon('crop'), 'Edit') : null;
    edit?.addEventListener('click', () => {
      const current = order[index];
      if (!isEditablePhoto(current)) {
        toast('Only JPEG, PNG and WebP photos can be edited', 'error');
        return;
      }
      openImageEditor(current, async (updated) => {
        order[index] = updated;
        show();
        await refresh();
      });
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
      // The image editor sits above the lightbox and handles its own keys;
      // stepping or closing underneath it would corrupt the slot the editor
      // writes back into on save.
      if (document.querySelector('.image-editor')) return;
      if (ev.key === 'Escape') close();
      if (ev.key === 'ArrowLeft') step(-1);
      if (ev.key === 'ArrowRight') step(1);
    };
    const tagsRow = h('div', { class: 'lightbox-tags' });

    // Tags ride the node object shared with the grid behind the lightbox, so
    // one write updates both; chip counts refetch separately.
    const setTags = (current: NodeInfo, tags: string[]): void => {
      void (async () => {
        try {
          const canonical = await api.setPhotoTags(current.id, tags);
          if (current.media != null) current.media.tags = canonical;
          renderTags();
          void refreshTagCounts();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      })();
    };

    const renderTags = (): void => {
      const current = order[index];
      const tags = current.media?.tags ?? [];
      clear(tagsRow);
      for (const tag of tags) {
        const chip = h('span', { class: 'tag-chip on' }, tag);
        if (writable) {
          const remove = h('button', {
            class: 'tag-x', type: 'button', title: `Remove “${tag}”`,
          }, icon('close'));
          remove.addEventListener('click', () =>
            setTags(current, tags.filter((t) => t !== tag)));
          chip.append(remove);
        }
        tagsRow.append(chip);
      }
      if (writable) {
        const datalist = h('datalist', null,
          ...tagCounts.filter((t) => !tags.includes(t.tag)).map((t) => h('option', { value: t.tag })));
        const add = h('input', {
          type: 'search', placeholder: 'Add tag…', list: 'photo-tag-options',
        }) as HTMLInputElement;
        add.addEventListener('keydown', (ev) => {
          if (ev.key !== 'Enter') return;
          ev.preventDefault();
          const value = add.value.trim().toLowerCase();
          if (value === '') return;
          if (tags.includes(value)) {
            toast('That tag is already on this photo', 'error');
            return;
          }
          setTags(current, [...tags, value]);
        });
        tagsRow.append(h('div', { class: 'tag-add' }, datalist, add));
      }
      tagsRow.hidden = tagsRow.childElementCount === 0;
    };
    tagsRow.hidden = true;

    const closer = h('button', { class: 'lightbox-close', title: 'Close' }, icon('close'));
    closer.addEventListener('click', close);
    const overlay = h('div', { class: 'lightbox' },
      title,
      stage,
      tagsRow,
      h('div', { class: 'lightbox-bar' },
        download, share, edit, rename, move, del),
      h('div', { class: 'lightbox-nav' },
        prev, counter, next),
      closer);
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
          allMode = false;
          path = [];
          tree.setSelected(null);
          void refresh();
        },
      }, 'Root'));
    const sharedFrom = sharedTag(spaceId);
    if (sharedFrom != null) crumbs.append(sharedFrom);

    let grid: HTMLElement;
    if (allMode) {
      // No tree row may read active while the aggregate view is up, and the
      // crumb is bare "All media": it spans the whole space, Root included.
      tree.setSelected(ALL_MEDIA);
      crumbs.replaceChildren(
        h('button', { class: 'crumb', onClick: () => void refresh() }, 'All media'),
        sharedFrom ?? '');
      grid = await renderAllMedia();
    } else {
      tree.setSelected(parent);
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
      grid = await renderFolder(parent);
    }
    const upload = h('button', { class: 'btn primary' }, icon('upload'), 'Add photos or videos');
    upload.addEventListener('click', async () => {
      const input = h('input', {
        type: 'file', multiple: '', accept: 'image/*,video/*',
      }) as HTMLInputElement;
      input.click();
      input.addEventListener('change', async () => {
        // Best-effort like the bulk actions: one bad file must not hide the
        // ones that landed — always refresh at the end.
        let failed = 0;
        for (const file of input.files ?? []) {
          try {
            await api.uploadFile(spaceId, path.length > 0 ? path[path.length - 1].id : null, file);
          } catch (err) {
            failed += 1;
            toast(`“${file.name}”: ${(err as Error).message}`, 'error');
          }
        }
        if (failed === 0) {
          toast('Upload complete', 'success');
        }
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

    // The tree-head Create follows the current folder's writability.
    createBtn.hidden = !writable;
    syncSelection();
    gridHost.replaceChildren(grid);
    void refreshTagCounts();
    body.replaceChildren(
      h('div', { class: 'browser-head' },
        h('div', { class: 'crumbs' }, crumbs),
        h('div', { class: 'browser-actions' },
          writable ? upload : h('span', { class: 'badge soft' }, 'view-only'))),
      tagRow,
      h('div', { class: 'sort-row' }, sortSelect),
      h('div', { class: 'browser-split' },
        tree.el,
        h('div', { class: 'browser-main' },
          ...(writable ? [selbar] : []), gridHost)));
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
