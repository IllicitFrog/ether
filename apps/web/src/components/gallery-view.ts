// Photo gallery for pictures spaces: thumbnails grouped by capture date,
// click for metadata; token-authenticated <img> sources.

import { api, getToken, type PhotoRow, type SpaceInfo } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';

function day_label(iso: string): string {
  const date = new Date(iso);
  if (Number.isNaN(date.getTime())) return '';
  return date.toLocaleDateString(undefined, {
    weekday: 'long',
    year: 'numeric',
    month: 'long',
    day: 'numeric',
  });
}

export async function galleryView(main: HTMLElement, space: SpaceInfo): Promise<void> {
  const body = h('div', { class: 'gallery' });

  const meta_panel = h('div', { class: 'modal-backdrop hidden' });
  function show_meta(photo: PhotoRow): void {
    const rows: Array<[string, string]> = [
      ['File', photo.name],
      ['Dimensions', photo.width && photo.height ? `${photo.width} × ${photo.height}` : '—'],
      ['Camera', photo.make || photo.model ? `${photo.make} ${photo.model}`.trim() : '—'],
      ['Taken', photo.taken_at ? new Date(photo.taken_at).toLocaleString() : '—'],
      [
        'Location',
        photo.lat != null && photo.lon != null
          ? `${photo.lat.toFixed(5)}, ${photo.lon.toFixed(5)}`
          : '—',
      ],
    ];
    meta_panel.classList.remove('hidden');
    meta_panel.replaceChildren(
      h(
        'div',
        { class: 'modal' },
        h(
          'div',
          { class: 'modal-head' },
          icon('file'),
          h('h2', null, photo.name),
          h('button', {
            class: 'icon-btn',
            title: 'Close',
            onClick: () => meta_panel.classList.add('hidden'),
          }, icon('close')),
        ),
        h(
          'div',
          { class: 'meta-grid' },
          ...rows.flatMap(([key, value]) => [
            h('div', { class: 'meta-key' }, key),
            h('div', { class: 'meta-value' }, value),
          ]),
        ),
      ),
    );
  }
  meta_panel.addEventListener('click', (event) => {
    if (event.target === meta_panel) meta_panel.classList.add('hidden');
  });

  try {
    const photos = await api.listPhotos(space.id);
    if (photos.length === 0) {
      body.append(
        h('div', { class: 'empty-state' }, icon('file'),
          h('strong', null, 'No photos yet'),
          h('span', { class: 'drop-hint' },
            'Drop JPEGs here — the Pictures plugin extracts dates, places and camera info')),
      );
    } else {
      const token = getToken();
      const by_day = new Map<string, PhotoRow[]>();
      for (const photo of photos) {
        const key = photo.taken_at ? photo.taken_at.slice(0, 10) : 'undated';
        if (!by_day.has(key)) by_day.set(key, []);
        by_day.get(key)!.push(photo);
      }
      for (const [day, items] of by_day) {
        body.append(h('div', { class: 'gallery-day' }, day === 'undated' ? 'Undated' : day_label(day)));
        const grid = h('div', { class: 'gallery-grid' });
        for (const photo of items) {
          const img = h('img', {
            src: api.thumbUrl(photo.node_id, token, 256),
            alt: photo.name,
            loading: 'lazy',
          });
          const cell = h(
            'button',
            { class: 'gallery-cell', title: photo.name },
            img,
          );
          cell.addEventListener('click', () => show_meta(photo));
          grid.append(cell);
        }
        body.append(grid);
      }
    }
  } catch (err) {
    body.append(h('div', { class: 'empty-state' }, icon('close'),
      h('span', null, (err as Error).message)));
  }

  clear(main);
  main.append(h('div', { class: 'page-head' }, h('h1', { class: 'page-title' }, space.name)), body,
    meta_panel);
}
