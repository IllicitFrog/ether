// Library view for audio spaces: albums, tracks, playlists, folders as tabs; the
// metadata views read commit-time tags — tracks stay ordinary nodes underneath.

import {
  api,
  type AudioPlaylist,
  type AudioTrack,
  type MbReleaseDetail,
  type MbReleaseRef,
  type MbReleaseTrack,
} from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { on, state } from '../state';
import { audioBarCurrent, audioBarPlay, audioBarPlayQueue, audioBarPlayShuffled,
  audioFollowingIn, audioSyncTo, fmtTime, toggleSync } from './audio-player';
import { browserView, canWriteIn } from './browser-view';
import { confirmDialog, promptDialog } from './dialog';
import { dropdown } from './dropdown';
import { toast } from './toast';

type Tab = 'albums' | 'tracks' | 'genres' | 'playlists' | 'folders';
type SortKey = 'album' | 'title' | 'artist' | 'duration';

interface AlbumGroup {
  artist: string;
  album: string;
  year: number;
  tracks: AudioTrack[];
}

interface GenreGroup {
  genre: string;
  tracks: AudioTrack[];
}

const UNKNOWN_ALBUM = 'Unknown album';
const UNKNOWN_ARTIST = 'Unknown artist';
const UNKNOWN_GENRE = 'Unknown genre';

const albumKey = (g: AlbumGroup): string => `${g.artist}\n${g.album}`;
const genreKey = (g: GenreGroup): string => g.genre.toLowerCase();
const displayTitle = (t: AudioTrack): string => t.title || t.name;
const displayArtist = (t: AudioTrack): string => t.artist || t.album_artist;
const discPos = (t: AudioTrack): number => (t.disc_no > 0 ? t.disc_no : 9999);
const trackPos = (t: AudioTrack): number => (t.track_no > 0 ? t.track_no : 9999);

// Album running order: disc, then track number; untagged files fall back to
// their names so the order stays deterministic.
const byAlbumOrder = (a: AudioTrack, b: AudioTrack): number =>
  (a.album || '~').localeCompare(b.album || '~') ||
  discPos(a) - discPos(b) ||
  trackPos(a) - trackPos(b) ||
  a.name.localeCompare(b.name);

function groupAlbums(tracks: AudioTrack[]): AlbumGroup[] {
  const groups = new Map<string, AlbumGroup>();
  for (const t of tracks) {
    const artist = displayArtist(t) || UNKNOWN_ARTIST;
    const album = t.album || UNKNOWN_ALBUM;
    const key = `${artist.toLowerCase()}\n${album.toLowerCase()}`;
    let group = groups.get(key);
    if (group == null) {
      group = { artist, album, year: t.year, tracks: [] };
      groups.set(key, group);
    }
    group.tracks.push(t);
    if (group.year === 0 && t.year > 0) group.year = t.year;
  }
  const out = [...groups.values()];
  for (const group of out) group.tracks.sort(byAlbumOrder);
  out.sort((a, b) => a.artist.localeCompare(b.artist) || a.album.localeCompare(b.album));
  return out;
}

function groupGenres(tracks: AudioTrack[]): GenreGroup[] {
  const groups = new Map<string, GenreGroup>();
  for (const t of tracks) {
    const genre = t.genre || UNKNOWN_GENRE;
    const key = genre.toLowerCase();
    let group = groups.get(key);
    if (group == null) {
      group = { genre, tracks: [] };
      groups.set(key, group);
    }
    group.tracks.push(t);
  }
  const out = [...groups.values()];
  for (const group of out) group.tracks.sort(byAlbumOrder);
  out.sort((a, b) => a.genre.localeCompare(b.genre));
  return out;
}

export async function audioLibraryView(
  root: HTMLElement,
  spaceId: string,
  dirId: string | null,
): Promise<void> {
  state.spaceId = spaceId;
  let tracks: AudioTrack[] = [];
  let playlists: AudioPlaylist[] = [];
  let tab: Tab = dirId ? 'folders' : 'albums';
  let query = '';
  let openAlbum: string | null = null;
  let openGenre: string | null = null;
  let openPlaylistId: string | null = null;
  let playlistEntries: Array<AudioTrack & { position: number }> = [];
  let sortKey: SortKey = 'album';
  let current = audioBarCurrent();
  // Same rule the file browser grooms its UI by; the server enforces anyway.
  const writable = canWriteIn(spaceId, []);

  const body = h('div', { class: 'audio-library' });

  async function reload(): Promise<void> {
    try {
      tracks = await api.audioTracks(spaceId);
    } catch {
      tracks = [];
    }
  }

  async function reloadPlaylists(): Promise<void> {
    try {
      playlists = await api.audioPlaylists(spaceId);
    } catch {
      playlists = [];
    }
  }

  async function reloadPlaylistEntries(): Promise<void> {
    if (openPlaylistId == null) {
      playlistEntries = [];
      return;
    }
    try {
      playlistEntries = (await api.audioPlaylist(spaceId, openPlaylistId)).tracks;
    } catch {
      playlistEntries = [];
    }
  }

  const matches = (t: AudioTrack, q: string): boolean =>
    [t.title, t.artist, t.album, t.album_artist, t.name, t.genre]
      .some((field) => field.toLowerCase().includes(q));

  function visibleTracks(): AudioTrack[] {
    const q = query.trim().toLowerCase();
    const sorted = [...tracks].sort((a, b) => {
      switch (sortKey) {
        case 'title':
          return displayTitle(a).localeCompare(displayTitle(b)) || a.name.localeCompare(b.name);
        case 'artist':
          return (displayArtist(a) || '~').localeCompare(displayArtist(b) || '~') ||
            byAlbumOrder(a, b);
        case 'duration':
          return b.duration_ms - a.duration_ms;
        default:
          return byAlbumOrder(a, b);
      }
    });
    return q === '' ? sorted : sorted.filter((t) => matches(t, q));
  }

  // The table serves the All-tracks tab and album details; rows play in the
  // space's player bar like the file browser's track rows do.
  function trackTable(list: Array<AudioTrack & { position?: number }>, withAlbum: boolean,
    drag = false, onReorder?: (from: number, to: number) => void,
    onRemove?: (index: number) => void): HTMLElement {
    const tbody = h('tbody');
    let dragFrom = -1;
    list.forEach((t, i) => {
      const tooltip =
        [t.codec, t.bitrate_kbps > 0 ? `${t.bitrate_kbps} kbps` : '',
          t.sample_rate_hz > 0 ? `${(t.sample_rate_hz / 1000).toFixed(1)} kHz` : '', t.name]
          .filter((part) => part.length > 0).join(' · ');
      const row = h('tr', {
        class: `row${current === t.id ? ' playing' : ''}`,
        title: tooltip,
        ...(drag ? { draggable: 'true' } : {}),
        onClick: () => audioBarPlay(t.id, spaceId, writable),
      },
        h('td', { class: 'track-no' },
          drag ? icon('listUl') : (t.track_no > 0 ? String(t.track_no) : '')),
        h('td', null,
          h('div', { class: 'track-title' }, displayTitle(t)),
          t.title !== '' && t.name !== t.title
            ? h('div', { class: 'track-filename' }, t.name)
            : null),
        h('td', null, displayArtist(t)),
        ...(withAlbum ? [h('td', null, t.album)] : []),
        h('td', { class: 'cell-size' }, t.duration_ms > 0 ? fmtTime(t.duration_ms) : ''));
      if (!drag && writable) {
        const add = h('button', {
          class: 'icon-btn',
          title: 'Add to playlist',
          onClick: (ev: Event) => {
            ev.stopPropagation();
            addToPlaylistModal(t);
          },
        }, icon('plus'));
        const lookup = h('button', {
          class: 'icon-btn',
          title: 'Find on MusicBrainz',
          onClick: (ev: Event) => {
            ev.stopPropagation();
            mbLookupModal(t);
          },
        }, icon('search'));
        row.append(h('td', { class: 'cell-actions' }, add, lookup));
      }
      if (drag) {
        row.addEventListener('dragstart', () => {
          dragFrom = i;
        });
        row.addEventListener('dragover', (ev) => ev.preventDefault());
        row.addEventListener('drop', (ev) => {
          ev.preventDefault();
          if (dragFrom >= 0 && dragFrom !== i && onReorder != null) onReorder(dragFrom, i);
          dragFrom = -1;
        });
        if (onRemove != null) {
          const remove = h('button', {
            class: 'icon-btn',
            title: 'Remove from playlist',
            onClick: (ev: Event) => {
              ev.stopPropagation();
              onRemove(i);
            },
          }, icon('close'));
          row.append(h('td', { class: 'cell-actions' }, remove));
        }
      }
      tbody.append(row);
    });
    if (list.length === 0) {
      tbody.append(h('tr', null, h('td', { colspan: drag ? '5' : (withAlbum ? '5' : '4') },
        h('div', { class: 'empty-state' }, icon('audio'),
          h('strong', null, drag ? 'Empty playlist' : 'Nothing here yet'),
          h('span', { class: 'drop-hint' }, drag
            ? (writable ? 'Use “Add tracks” below the header.' : 'No tracks yet.')
            : 'Add audio files in the Folders tab — or drop them anywhere there.')))));
    }
    if (!drag) {
      return h('table', { class: 'file-table track-table' },
        h('thead', null, h('tr', null,
          h('th', {
            class: 'track-no',
            title: 'Album order',
            onClick: () => {
              sortKey = 'album';
              render();
            },
          }, '#'),
          h('th', {
            onClick: () => {
              sortKey = 'title';
              render();
            },
          }, 'Title'),
          h('th', {
            onClick: () => {
              sortKey = 'artist';
              render();
            },
          }, 'Artist'),
          ...(withAlbum ? [h('th')] : []),
          h('th', {
            class: 'cell-size',
            onClick: () => {
              sortKey = 'duration';
              render();
            },
          }, 'Time'),
          ...(writable ? [h('th', null, '')] : []),
        )),
        tbody);
    }
    return h('table', { class: 'file-table track-table' }, tbody);
  }

  function albumsEl(): HTMLElement {
    if (openAlbum != null) {
      const group = groupAlbums(tracks).find((g) => albumKey(g) === openAlbum);
      if (group != null) {
        const seconds = group.tracks.reduce((sum, t) => sum + t.duration_ms, 0);
        return h('div', null,
          h('div', { class: 'album-detail-head' },
            h('button', {
              class: 'btn soft',
              onClick: () => {
                openAlbum = null;
                render();
              },
            }, icon('prev'), 'All albums'),
            shuffleBtn(group.tracks),
            writable
              ? h('button', {
                  class: 'btn soft',
                  onClick: () => mbAlbumModal(group),
                }, icon('search'), 'Match on MusicBrainz')
              : null,
            h('div', { class: 'album-detail-title' },
              h('strong', null, group.album),
              h('span', null,
                `${group.artist} · ${group.tracks.length} track${group.tracks.length === 1 ? '' : 's'}`
                + (seconds > 0 ? ` · ${fmtTime(seconds)}` : '')
                + (group.year > 0 ? ` · ${group.year}` : '')))),
          trackTable(group.tracks, false));
      }
      openAlbum = null; // stale key (files moved on): fall through to the grid
    }
    const q = query.trim().toLowerCase();
    const grid = h('div', { class: 'album-grid' });
    for (const group of groupAlbums(tracks)) {
      if (q !== '' && !`${group.artist} ${group.album}`.toLowerCase().includes(q)) continue;
      const coverTrack = group.tracks.find((t) => t.has_cover);
      const tile = h('button', { class: 'album-tile' },
        h('div', { class: 'album-art' },
          coverTrack != null
            ? h('img', { src: api.audioCoverSrc(coverTrack.id), alt: group.album, loading: 'lazy' })
            : icon('audio')),
        h('div', { class: 'album-name' }, group.album),
        h('div', { class: 'album-artist' },
          `${group.artist}${group.year > 0 ? ` · ${group.year}` : ''}`));
      tile.addEventListener('click', () => {
        openAlbum = albumKey(group);
        render();
      });
      grid.append(tile);
    }
    if (grid.children.length === 0) {
      grid.append(h('div', { class: 'empty-state' }, icon('audio'),
        h('strong', null, 'No albums yet'),
        h('span', { class: 'drop-hint' },
          'Tagged files group into albums here; untagged ones land in “Unknown album”.')));
    }
    return grid;
  }

  // ---- genres -----------------------------------------------------------------------

  // Genre tags mirror the album flow: a flat list, click through to the
  // tracks; a multi-genre tag stays one entry, exactly as it was committed.
  function genresEl(): HTMLElement {
    if (openGenre != null) {
      const group = groupGenres(tracks).find((g) => genreKey(g) === openGenre);
      if (group != null) {
        const seconds = group.tracks.reduce((sum, t) => sum + t.duration_ms, 0);
        return h('div', null,
          h('div', { class: 'album-detail-head' },
            h('button', {
              class: 'btn soft',
              onClick: () => {
                openGenre = null;
                render();
              },
            }, icon('prev'), 'All genres'),
            shuffleBtn(group.tracks),
            h('div', { class: 'album-detail-title' },
              h('strong', null, group.genre),
              h('span', null,
                `${group.tracks.length} track${group.tracks.length === 1 ? '' : 's'}`
                + (seconds > 0 ? ` · ${fmtTime(seconds)}` : '')))),
          trackTable(group.tracks, true));
      }
      openGenre = null; // stale key (retagged): fall through to the list
    }
    const q = query.trim().toLowerCase();
    const rows = h('div', { class: 'playlist-rows' });
    for (const group of groupGenres(tracks)) {
      // A genre matches on its name or on any track it holds, so an artist
      // or title query still leads to the genres containing it.
      if (q !== '' && !group.genre.toLowerCase().includes(q) &&
        !group.tracks.some((t) => matches(t, q))) continue;
      const row = h('button', { class: 'playlist-row' },
        h('strong', null, group.genre),
        h('span', { class: 'playlist-count' },
          `${group.tracks.length} track${group.tracks.length === 1 ? '' : 's'}`),
        h('span', { class: 'spacer' }),
        icon('chevron'));
      row.addEventListener('click', () => {
        openGenre = genreKey(group);
        render();
      });
      rows.append(row);
    }
    if (rows.children.length === 0) {
      rows.append(h('div', { class: 'empty-state' }, icon('audio'),
        h('strong', null, 'No genres yet'),
        h('span', { class: 'drop-hint' },
          'Genre tags group here; untagged files land in “Unknown genre”.')));
    }
    return rows;
  }

  // ---- playlists --------------------------------------------------------------------

  // Appending reuses the ordered-ids PUT (the list IS the playlist); a track
  // already present is reported, never duplicated.
  async function addTrackToPlaylist(pl: AudioPlaylist, track: AudioTrack): Promise<boolean> {
    const entries = (await api.audioPlaylist(spaceId, pl.id)).tracks;
    if (entries.some((entry) => entry.id === track.id)) return false;
    await api.audioPlaylistPut(spaceId, pl.id,
      { node_ids: [...entries.map((entry) => entry.id), track.id] });
    return true;
  }

  // The + button on every track listing: pick an existing playlist or name a
  // new one — the modal closes on commit, the library stays where it was.
  function addToPlaylistModal(track: AudioTrack): void {
    let busy = false;
    const applyAdd = async (pl: AudioPlaylist): Promise<void> => {
      try {
        const added = await addTrackToPlaylist(pl, track);
        overlay.remove();
        toast(added ? `Added to “${pl.name}”` : `Already in “${pl.name}”`,
          added ? 'success' : undefined);
        await Promise.all([reloadPlaylists(), reloadPlaylistEntries()]);
        render();
      } catch (err) {
        busy = false; // the modal stays open for a retry
        toast((err as Error).message, 'error');
      }
    };
    const commit = (pl: AudioPlaylist): void => {
      if (busy) return;
      busy = true;
      void applyAdd(pl);
    };
    const list = h('div', { class: 'playlist-pick-list' });
    for (const pl of playlists) {
      const row = h('button', { class: 'playlist-pick-row mb-row' },
        h('span', { class: 'track-title' }, pl.name),
        h('span', { class: 'playlist-pick-artist' },
          `${pl.track_count} track${pl.track_count === 1 ? '' : 's'}`));
      row.addEventListener('click', () => commit(pl));
      list.append(row);
    }
    const nameIn = h('input', {
      class: 'input', type: 'text', placeholder: 'New playlist name',
    }) as HTMLInputElement;
    const createBtn = h('button', { class: 'btn primary' }, icon('plus'), 'Create and add');
    const create = (): void => {
      const name = nameIn.value.trim();
      if (!name || busy) return;
      busy = true;
      createBtn.disabled = true;
      void (async () => {
        try {
          await applyAdd(await api.audioPlaylistCreate(spaceId, name));
        } catch (err) {
          busy = false;
          createBtn.disabled = false;
          toast((err as Error).message, 'error');
        }
      })();
    };
    createBtn.addEventListener('click', () => create());
    nameIn.addEventListener('keydown', (ev) => {
      if ((ev as KeyboardEvent).key === 'Enter') {
        ev.preventDefault();
        create();
      }
    });
    const overlay = h('div', { class: 'lightbox playlist-pick' },
      h('div', { class: 'playlist-pick-box' },
        h('strong', null, 'Add to playlist'),
        list.children.length > 0 ? list
          : h('div', { class: 'empty-state' }, 'No playlists yet — name one below.'),
        h('div', { class: 'row-between playlist-pick-create' }, nameIn, createBtn)));
    document.body.append(overlay);
    nameIn.focus();
  }

  // Items rewrite as a whole list: the ordered ids ARE the playlist.
  async function savePlaylistOrder(ids: string[]): Promise<void> {
    if (openPlaylistId == null) return;
    try {
      await api.audioPlaylistPut(spaceId, openPlaylistId, { node_ids: ids });
      await Promise.all([reloadPlaylists(), reloadPlaylistEntries()]);
      render();
    } catch (err) {
      toast((err as Error).message, 'error');
      await reloadPlaylistEntries();
      render();
    }
  }

  // The + button on every track listing covers filling a playlist one track
  // at a time; the bulk add-tracks modal went away with it.

  // Shuffle rides the free transport, so any listener can start one from any
  // listing — the tracks actually shown, search filter included.
  function shuffleBtn(list: AudioTrack[]): HTMLElement {
    return h('button', {
      class: 'btn soft',
      title: 'Play these tracks in random order',
      onClick: () => audioBarPlayShuffled(list, spaceId, writable),
    }, icon('shuffle'), 'Shuffle');
  }

  // Find on MusicBrainz: search seeded from tags, pick, apply — only the
  // side table changes; the file's bytes stay exactly as committed.
  function mbLookupModal(track: AudioTrack): void {
    const yearOf = (date: string): number => Number(date.slice(0, 4)) || 0;
    const queryInput = h('input', {
      class: 'input',
      type: 'search',
      value: [displayArtist(track), displayTitle(track)].filter((part) => part.length > 0)
        .join(' '),
    }) as HTMLInputElement;
    const status = h('span', { class: 'p-muted' }, '');
    const resultsBox = h('div', { class: 'mb-results' });

    const titleIn = h('input', { class: 'input' }) as HTMLInputElement;
    const artistIn = h('input', { class: 'input' }) as HTMLInputElement;
    const albumIn = h('input', { class: 'input' }) as HTMLInputElement;
    const albumArtistIn = h('input', { class: 'input' }) as HTMLInputElement;
    const trackNoIn = h('input', { class: 'input mb-narrow', type: 'number', min: '0' }) as HTMLInputElement;
    const yearIn = h('input', { class: 'input mb-narrow', type: 'number', min: '0', max: '2200' }) as HTMLInputElement;
    // Seeded with the committed tag; MB genre votes only overwrite when the
    // release/recording actually carries one.
    const genreIn = h('input', { class: 'input', value: track.genre }) as HTMLInputElement;
    const coverCheck = h('input', { type: 'checkbox' }) as HTMLInputElement;

    let chosenRelease: MbReleaseRef | null = null;

    const fillMapping = (sel: { title: string; artist: string; date: string; genre?: string },
      release: MbReleaseRef | null,
      albumTitle: string, coverable: boolean): void => {
      titleIn.value = sel.title;
      artistIn.value = sel.artist;
      chosenRelease = release;
      albumIn.value = albumTitle;
      albumArtistIn.value = sel.artist;
      trackNoIn.value = '';
      yearIn.value = String(yearOf(sel.date));
      coverCheck.disabled = !coverable || release == null;
      coverCheck.checked = coverable && release != null;
      if (sel.genre) genreIn.value = sel.genre;
    };

    let entityValue: 'recording' | 'release' = 'recording';
    const entity = dropdown({
      value: entityValue,
      items: [
        { value: 'recording', label: 'Recordings (tracks)' },
        { value: 'release', label: 'Releases (albums)' },
      ],
      onChange: (value) => {
        entityValue = value as 'recording' | 'release';
      },
      title: 'What to search',
    });

    const doSearch = (): void => {
      void (async () => {
        const q = queryInput.value.trim();
        if (q === '') return;
        status.textContent = 'Searching…';
        clear(resultsBox);
        try {
          const found = await api.musicbrainzSearch(spaceId, q, entityValue);
          status.textContent = '';
          if (found.error != null) {
            status.textContent = found.error;
            return;
          }
          if (entityValue === 'release') {
            for (const rel of found.releases ?? []) {
              const row = h('button', { class: 'playlist-pick-row mb-row' },
                h('span', { class: 'track-title' }, rel.title),
                h('span', { class: 'playlist-pick-artist' },
                  `${rel.artist}${rel.date ? ' · ' + rel.date : ''}`
                  + (rel.has_cover ? ' · cover art' : '')));
              row.addEventListener('click', () => {
                fillMapping(rel, { id: rel.id, title: rel.title, date: rel.date }, rel.title,
                  rel.has_cover);
                status.textContent = `Selected release: ${rel.title}`;
              });
              resultsBox.append(row);
            }
          } else {
            for (const rec of found.recordings ?? []) {
              const row = h('button', { class: 'playlist-pick-row mb-row' },
                h('span', { class: 'track-title' }, rec.title),
                h('span', { class: 'playlist-pick-artist' },
                  `${rec.artist}${rec.date ? ' · ' + rec.date : ''}`
                  + ` · ${rec.releases.length} release${rec.releases.length === 1 ? '' : 's'}`));
              row.addEventListener('click', () => {
                const release = rec.releases[0] ?? null;
                fillMapping(rec, release, release?.title ?? '', release != null);
                status.textContent = release != null
                  ? `Selected: ${rec.title} — from ${release.title}`
                  : `Selected: ${rec.title}`;
              });
              resultsBox.append(row);
            }
          }
          if (resultsBox.children.length === 0) {
            status.textContent = 'Nothing found — try another spelling.';
          }
        } catch (err) {
          status.textContent = (err as Error).message;
        }
      })();
    };

    const searchBtn = h('button', { class: 'btn soft' }, icon('search'), 'Search');
    searchBtn.addEventListener('click', doSearch);
    queryInput.addEventListener('keydown', (ev) => {
      if (ev.key === 'Enter') doSearch();
    });

    const apply = h('button', { class: 'btn primary' }, icon('check'), 'Apply');
    apply.addEventListener('click', () => {
      void (async () => {
        try {
          await api.musicbrainzApply(spaceId, track.id, {
            fields: {
              title: titleIn.value.trim(),
              artist: artistIn.value.trim(),
              album: albumIn.value.trim(),
              album_artist: albumArtistIn.value.trim(),
              track_no: Number(trackNoIn.value) || 0,
              year: Number(yearIn.value) || 0,
              genre: genreIn.value.trim(),
            },
            release_id: chosenRelease?.id ?? '',
            cover: coverCheck.checked && !coverCheck.disabled,
            duration_ms: track.duration_ms,
          });
          overlay.remove();
          toast('Applied — the file itself was not touched', 'success');
          await reload();
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      })();
    });

    const close = h('button', { class: 'btn ghost' }, 'Cancel');
    close.addEventListener('click', () => overlay.remove());

    const mapping = h('div', { class: 'mb-mapping' },
      h('label', null, 'Title', titleIn),
      h('label', null, 'Artist', artistIn),
      h('label', null, 'Album', albumIn),
      h('label', null, 'Album artist', albumArtistIn),
      h('label', null, 'Track #', trackNoIn),
      h('label', null, 'Year', yearIn),
      h('label', null, 'Genre', genreIn),
      h('label', { class: 'mb-cover' }, coverCheck, 'Fetch cover art from the release'));

    const overlay = h('div', { class: 'lightbox playlist-pick' },
      h('div', { class: 'playlist-pick-box mb-box' },
        h('strong', null, 'Find on MusicBrainz'),
        h('div', { class: 'row-between' }, queryInput, entity, searchBtn),
        status,
        resultsBox,
        h('div', { class: 'mb-mapping-head' }, 'Apply these fields'),
        mapping,
        h('div', { class: 'row-between' }, close, apply)));
    document.body.append(overlay);
  }

  // Album match: one release feeds the whole group; files are matched by
  // cleaned filename, duration and leading track number, ambiguous by hand.
  function mbAlbumModal(group: AlbumGroup): void {
    const cleanName = (name: string): string =>
      name.replace(/\.[^.]+$/, '').replace(/^\d{1,3}[\s.\-_]+/, '').replace(/_+/g, ' ').trim();
    const norm = (s: string): string =>
      s.toLowerCase().replace(/[^a-z0-9 ]+/g, ' ').replace(/\s+/g, ' ').trim();
    const tokensOf = (s: string): Set<string> =>
      new Set(norm(s).split(' ').filter((word) => word.length > 1));
    const score = (file: string, duration: number, rt: MbReleaseTrack): number => {
      const a = norm(cleanName(file));
      const b = norm(rt.title);
      let value = 0;
      if (a === b) {
        value += 200;
      } else if (a.length > 2 && (a.includes(b) || b.includes(a))) {
        value += 120;
      } else {
        const ta = tokensOf(file);
        const tb = tokensOf(rt.title);
        let hits = 0;
        ta.forEach((word) => {
          if (tb.has(word)) hits += 1;
        });
        value += Math.round((hits / Math.max(1, Math.max(ta.size, tb.size))) * 120);
      }
      if (rt.length_ms > 0 && duration > 0) {
        const delta = Math.abs(duration - rt.length_ms);
        if (delta <= 4000) value += 150;
        else if (delta <= 10000) value += 60;
      }
      const lead = file.match(/^(\d{1,3})[\s.\-_]/);
      if (lead != null && Number(lead[1]) === rt.position) value += 80;
      return value;
    };

    const status = h('span', { class: 'p-muted' }, '');
    const resultsBox = h('div', { class: 'mb-results' });
    const matchBox = h('div', { class: 'mb-results' });
    const albumIn = h('input', {
      class: 'input',
      placeholder: 'Album title',
      value: group.album === UNKNOWN_ALBUM ? cleanName(group.tracks[0]?.name ?? '') : group.album,
    }) as HTMLInputElement;
    const artistIn = h('input', {
      class: 'input',
      placeholder: 'Album artist',
      value: group.artist === UNKNOWN_ARTIST ? '' : group.artist,
    }) as HTMLInputElement;
    // Empty until a release with genre votes loads; blank applies leave the
    // committed tags alone.
    const genreIn = h('input', { class: 'input', placeholder: 'From the release' }) as HTMLInputElement;

    let detail: MbReleaseDetail | null = null;
    let rid = '';
    let picks: Array<{ track: AudioTrack; select: HTMLSelectElement }> = [];

    const loadRelease = (releaseId: string, fallbackTitle: string): void => {
      void (async () => {
        // Reset before the fetch: a failed load must not leave the previous
        // release's picks behind for Apply to reuse.
        detail = null;
        rid = '';
        picks = [];
        status.textContent = 'Loading the release’s track list…';
        clear(matchBox);
        try {
          const rel = await api.musicbrainzRelease(spaceId, releaseId);
          if (rel.error != null) {
            status.textContent = rel.error;
            return;
          }
          rid = releaseId;
          detail = { ...rel, title: rel.title || fallbackTitle };
          genreIn.value = detail.genre;
          status.textContent = `Matched against: ${detail.title} — ${detail.artist}`;
          clear(resultsBox);
          picks = [];
          for (const t of group.tracks) {
            const select = h('select', { class: 'input' }) as HTMLSelectElement;
            select.append(h('option', { value: '-1' }, '— skip —'));
            detail.tracks.forEach((rt, i) => {
              select.append(h('option', { value: String(i) },
                `${rt.position > 0 ? `${rt.position}. ` : ''}${rt.title}`
                + (rt.length_ms > 0 ? ` (${fmtTime(rt.length_ms)})` : '')));
            });
            let bestIndex = -1;
            let bestScore = 0;
            detail.tracks.forEach((rt, i) => {
              const value = score(t.name, t.duration_ms, rt);
              if (bestIndex < 0 || value > bestScore) {
                bestIndex = i;
                bestScore = value;
              }
            });
            if (bestIndex >= 0 && bestScore >= 120) select.value = String(bestIndex);
            picks.push({ track: t, select });
            matchBox.append(h('div', { class: 'row-between mb-row' },
              h('span', { class: 'track-title', title: t.name }, t.name),
              select));
          }
        } catch (err) {
          status.textContent = (err as Error).message;
        }
      })();
    };

    const doSearch = (): void => {
      void (async () => {
        const q = [albumIn.value.trim(), artistIn.value.trim()].filter((part) => part !== '')
          .join(' ');
        if (q === '') return;
        status.textContent = 'Searching releases…';
        clear(resultsBox);
        clear(matchBox);
        try {
          const found = await api.musicbrainzSearch(spaceId, q, 'release');
          status.textContent = '';
          if (found.error != null) {
            status.textContent = found.error;
            return;
          }
          for (const rel of found.releases ?? []) {
            const row = h('button', { class: 'playlist-pick-row mb-row' },
              h('span', { class: 'track-title' }, rel.title),
              h('span', { class: 'playlist-pick-artist' },
                `${rel.artist}${rel.date ? ' · ' + rel.date : ''}`
                + (rel.has_cover ? ' · cover art' : '')));
            row.addEventListener('click', () => loadRelease(rel.id, rel.title));
            resultsBox.append(row);
          }
          if (resultsBox.children.length === 0) {
            status.textContent = 'Nothing found — try another spelling.';
          }
        } catch (err) {
          status.textContent = (err as Error).message;
        }
      })();
    };

    const searchBtn = h('button', { class: 'btn soft' }, icon('search'), 'Search releases');
    searchBtn.addEventListener('click', doSearch);
    for (const input of [albumIn, artistIn]) {
      input.addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter') doSearch();
      });
    }

    const applyBtn = h('button', { class: 'btn primary' }, icon('check'), 'Apply matches');
    applyBtn.addEventListener('click', () => {
      void (async () => {
        if (detail == null) return;
        const chosen = picks.filter((pick) => pick.select.value !== '-1');
        if (chosen.length === 0) {
          toast('Nothing matched — pick release tracks first', 'error');
          return;
        }
        applyBtn.disabled = true;
        let done = 0;
        const failed: string[] = [];
        for (const pick of chosen) {
          const rt = detail.tracks[Number(pick.select.value)];
          status.textContent = `Applying ${done + 1}/${chosen.length}…`;
          try {
            await api.musicbrainzApply(spaceId, pick.track.id, {
              fields: {
                title: rt.title,
                artist: rt.artist || detail.artist,
                album: detail.title,
                album_artist: detail.artist,
                track_no: rt.position,
                year: detail.year,
                genre: rt.genre || genreIn.value.trim(),
              },
              release_id: rid,
              cover: true,
              duration_ms: pick.track.duration_ms,
            });
            done += 1;
          } catch (err) {
            failed.push(`${pick.track.name}: ${(err as Error).message}`);
          }
        }
        applyBtn.disabled = false;
        if (failed.length > 0) toast(failed[0], 'error');
        toast(`Applied ${done} track${done === 1 ? '' : 's'} — files untouched`, 'success');
        overlay.remove();
        await reload();
        render();
      })();
    });

    const close = h('button', { class: 'btn ghost' }, 'Cancel');
    close.addEventListener('click', () => overlay.remove());

    const overlay = h('div', { class: 'lightbox playlist-pick' },
      h('div', { class: 'playlist-pick-box mb-box' },
        h('strong', null, 'Match album on MusicBrainz'),
        h('div', { class: 'mb-mapping' },
          h('label', null, 'Album', albumIn),
          h('label', null, 'Album artist', artistIn),
          h('label', null, 'Genre', genreIn),
          h('label', { class: 'mb-cover' }, '\u00a0', searchBtn)),
        status,
        resultsBox,
        h('div', { class: 'mb-mapping-head' }, 'Your files \u2192 release tracks'),
        matchBox,
        h('div', { class: 'row-between' }, close, applyBtn)));
    document.body.append(overlay);
  }

  function playlistsEl(): HTMLElement {
    if (openPlaylistId != null) {
      const head = playlists.find((pl) => pl.id === openPlaylistId);
      const total = playlistEntries.reduce((sum, entry) => sum + entry.duration_ms, 0);
      const detailBtns = h('div', { class: 'row-between' });
      // Shuffle is a listener action (it drives the transport like a row
      // click does); the rest is editor territory.
      if (playlistEntries.length > 0 && head != null) {
        detailBtns.append(shuffleBtn(playlistEntries));
        if (writable) {
          detailBtns.append(h('button', {
            class: 'btn primary',
            title: 'Play the playlist',
            onClick: () => audioBarPlayQueue(head.id, {
              track: playlistEntries[0],
              position: playlistEntries[0].position,
            }, spaceId, writable),
          }, icon('play'), 'Play'));
        }
      }
      if (writable) {
        detailBtns.append(
          h('button', {
            class: 'btn soft',
            onClick: async () => {
              const name = await promptDialog('Rename playlist', 'Playlist name', head?.name ?? '');
              if (!name || name === head?.name) return;
              try {
                await api.audioPlaylistPut(spaceId, head!.id, { name });
                await reloadPlaylists();
                render();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('pencil'), 'Rename'),
          h('button', {
            class: 'btn soft',
            onClick: async () => {
              const ok = await confirmDialog('Delete playlist',
                `“${head?.name ?? ''}” and its track list go away. The tracks themselves stay.`,
                'Delete');
              if (!ok || head == null) return;
              try {
                await api.audioPlaylistDelete(spaceId, head.id);
                openPlaylistId = null;
                await reloadPlaylists();
                render();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash'), 'Delete'));
      }
      return h('div', null,
        h('div', { class: 'album-detail-head' },
          h('button', {
            class: 'btn soft',
            onClick: () => {
              openPlaylistId = null;
              render();
            },
          }, icon('prev'), 'All playlists'),
          h('div', { class: 'album-detail-title' },
            h('strong', null, head?.name ?? '…'),
            h('span', null,
              `${playlistEntries.length} track${playlistEntries.length === 1 ? '' : 's'}`
              + (total > 0 ? ` · ${fmtTime(total)}` : '')
              + (writable ? ' · drag rows to reorder' : ''))),
          h('span', { class: 'spacer' }),
          detailBtns),
        trackTable(playlistEntries, false, true,
          (from, to) => {
            const ids = playlistEntries.map((entry) => entry.id);
            const [moved] = ids.splice(from, 1);
            ids.splice(to, 0, moved);
            void savePlaylistOrder(ids);
          },
          (index) => {
            const ids = playlistEntries.map((entry) => entry.id);
            ids.splice(index, 1);
            void savePlaylistOrder(ids);
          }));
    }
    const wrap = h('div', { class: 'playlist-list' });
    if (writable) {
      wrap.append(h('div', { class: 'row-between' },
        h('button', {
          class: 'btn primary',
          onClick: async () => {
            const name = await promptDialog('New playlist', 'Playlist name');
            if (!name) return;
            try {
              await api.audioPlaylistCreate(spaceId, name);
              await reloadPlaylists();
              render();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, icon('plus'), 'New playlist')));
    }
    const rows = h('div', { class: 'playlist-rows' });
    for (const pl of playlists) {
      const row = h('button', { class: 'playlist-row' },
        h('strong', null, pl.name),
        h('span', { class: 'playlist-count' },
          `${pl.track_count} track${pl.track_count === 1 ? '' : 's'}`),
        h('span', { class: 'spacer' }),
        icon('chevron'));
      row.addEventListener('click', () => void openPlaylist(pl.id));
      rows.append(row);
    }
    if (playlists.length === 0) {
      rows.append(h('div', { class: 'empty-state' }, icon('audio'),
        h('strong', null, 'No playlists yet'),
        h('span', { class: 'drop-hint' },
          writable ? 'Create one, then add tracks from the library.'
            : 'Playlist editing is editor territory.')));
    }
    wrap.append(rows);
    return wrap;
  }

  async function openPlaylist(plid: string): Promise<void> {
    openPlaylistId = plid;
    await reloadPlaylistEntries();
    render();
  }

  function headerEl(): HTMLElement {
    // The Sync toggle lives in the space header (the mini player only shows
    // a synced dot); checking it takes the player over from another space.
    const syncCheck = h('input', { type: 'checkbox' }) as HTMLInputElement;
    syncCheck.checked = audioFollowingIn(spaceId);
    syncCheck.addEventListener('change', () => {
      if (syncCheck.checked) {
        audioSyncTo(spaceId, writable);
      } else if (audioFollowingIn(spaceId)) {
        toggleSync(); // detach to local control
      }
      syncCheck.checked = audioFollowingIn(spaceId);
    });
    const tabs = h('nav', { class: 'audio-tabs' });    for (const [value, label] of [['albums', 'Albums'], ['tracks', 'All tracks'],
      ['genres', 'Genres'], ['playlists', 'Playlists'], ['folders', 'Folders']] as const) {
      tabs.append(h('button', {
        class: `audio-tab${tab === value ? ' on' : ''}`,
        onClick: () => {
          tab = value;
          openAlbum = null;
          openGenre = null;
          openPlaylistId = null;
          render();
        },
      }, label));
    }
    const search = h('input', {
      class: 'audio-search',
      type: 'search',
      placeholder: 'Search title, artist, album…',
      value: query,
    }) as HTMLInputElement;
    search.addEventListener('input', () => {
      query = search.value;
      render();
    });
    const seconds = tracks.reduce((sum, t) => sum + t.duration_ms, 0);
    const stat = h('span', { class: 'audio-stat' },
      `${tracks.length} track${tracks.length === 1 ? '' : 's'}`
      + (seconds > 0 ? ` · ${fmtTime(seconds)}` : ''));
    return h('div', { class: 'audio-head' },
      h('label', { class: 'audio-sync-check', title: 'Follow the space’s shared player' },
        syncCheck,
        h('span', { class: 'audio-sync-chip' }, icon('sync'), h('span', null, 'Sync'))),
      tabs, h('span', { class: 'spacer' }), stat, search);
  }

  function render(): void {
    // The rebuild recreates the search box; carry focus and the caret across,
    // else typing lands at position 0 and characters enter right-to-left.
    const prev = body.querySelector<HTMLInputElement>('input.audio-search');
    const caret =
      prev !== null && document.activeElement === prev ? prev.selectionStart : null;
    clear(body);
    body.append(headerEl());
    if (tab === 'folders') {
      // The file browser owns this tab wholesale: crumbs, upload, drop, trash.
      // It clears its host and fills it in once the node walk resolves.
      const host = h('div', { class: 'audio-folders' });
      body.append(host);
      void browserView(host, spaceId, dirId, 'audio');
    } else if (tab === 'playlists') {
      body.append(playlistsEl());
    } else if (tab === 'genres') {
      body.append(genresEl());
    } else if (tab === 'tracks') {
      const list = visibleTracks();
      body.append(h('div', { class: 'album-detail-head' },
        h('div', { class: 'album-detail-title' },
          h('strong', null, 'All tracks'),
          h('span', null,
            `${list.length} track${list.length === 1 ? '' : 's'}`
            + (query.trim() !== '' ? ' · filtered' : ''))),
        h('span', { class: 'spacer' }),
        list.length > 0 ? shuffleBtn(list) : null));
      body.append(trackTable(list, true));
    } else {
      body.append(albumsEl());
    }
    if (caret !== null) {
      const search = body.querySelector<HTMLInputElement>('input.audio-search');
      search?.focus();
      search?.setSelectionRange(caret, caret);
    }
  }

  await Promise.all([reload(), reloadPlaylists()]);
  clear(root);
  root.append(body);
  render();
  const offRefresh = on('refresh', () => {
    if (state.spaceId === spaceId) {
      void (async () => {
        await Promise.all([reload(), reloadPlaylistEntries()]);
        render();
      })();
    }
  });
  // Playlist edits ping the space (ws): open tabs refetch their lists.
  const offPlaylists = on('playlists', () => {
    if (state.spaceId === spaceId) {
      void (async () => {
        await Promise.all([reloadPlaylists(), reloadPlaylistEntries()]);
        render();
      })();
    }
  });
  // The transport highlight follows the room: repaint only when the track
  // changes, not on every position frame.
  const offPlayer = on('player', (data) => {
    const next = ((data ?? {}) as { node_id?: string | null }).node_id ?? '';
    if (next !== current) {
      current = next;
      render();
    }
  });
  const offNav = on('nav-away', () => {
    offRefresh();
    offPlaylists();
    offPlayer();
    offNav();
  });
}
