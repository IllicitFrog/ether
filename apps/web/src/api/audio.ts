// Audio spaces: the shared queue transport, tag side-table, playlists and the
// proxied MusicBrainz lookup.

import { asArr, asObj, req } from './core';

export interface AudioTrack {
  id: string;
  name: string;
  size: number;
  // 0 until measured (server-side extraction measures at commit; the
  // browser probe stays a fallback — see setAudioDuration).
  duration_ms: number;
  // Commit-time tag extraction: blank when the file carries no tags.
  title: string;
  artist: string;
  album: string;
  album_artist: string;
  genre: string;
  codec: string;
  track_no: number;
  disc_no: number;
  year: number;
  bitrate_kbps: number;
  sample_rate_hz: number;
  channels: number;
  has_cover: boolean;
}

export interface AudioPlayerState {
  node_id: string | null;
  position_ms: number;
  playing: boolean;
  version: number;
  // Server-clock anchor: expected position = position_ms + (now - updated_at_ms)
  // using the caller's estimated offset against server_now_ms.
  updated_at_ms: number;
  server_now_ms: number;
  duration_ms: number;
  // Queue context: a playing playlist the server's advance loop walks.
  playlist_id: string | null;
  playlist_pos: number;
  repeat_mode: 'off' | 'all' | 'one';
  can_edit: boolean;
}

export interface AudioPlaylist {
  id: string;
  name: string;
  track_count: number;
  updated_at: string;
}

export interface MbReleaseRef {
  id: string;
  title: string;
  date: string;
}

export interface MbRecording {
  id: string;
  title: string;
  artist: string;
  date: string;
  duration_ms: number;
  releases: MbReleaseRef[];
  genre: string;
}

export interface MbRelease {
  id: string;
  title: string;
  artist: string;
  date: string;
  has_cover: boolean;
  genre: string;
}

export interface MbReleaseTrack {
  position: number;
  title: string;
  artist: string;
  length_ms: number;
  genre: string;
}

export interface MbReleaseDetail {
  title: string;
  artist: string;
  date: string;
  year: number;
  tracks: MbReleaseTrack[];
  genre: string;
  error?: string;
}

export interface MusicBrainzResults {
  recordings?: MbRecording[];
  releases?: MbRelease[];
  error?: string;
}

export interface AudioPlaylistFull {
  id: string;
  name: string;
  // Position rides each item: the queue steps by it, and hard-deleted tracks
  // leave gaps rather than renumbering what the server stored.
  tracks: Array<AudioTrack & { position: number }>;
}

function audioTrack(value: unknown): AudioTrack {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    name: String(o.name ?? ''),
    size: Number(o.size ?? 0),
    duration_ms: Number(o.duration_ms ?? 0),
    title: String(o.title ?? ''),
    artist: String(o.artist ?? ''),
    album: String(o.album ?? ''),
    album_artist: String(o.album_artist ?? ''),
    genre: String(o.genre ?? ''),
    codec: String(o.codec ?? ''),
    track_no: Number(o.track_no ?? 0),
    disc_no: Number(o.disc_no ?? 0),
    year: Number(o.year ?? 0),
    bitrate_kbps: Number(o.bitrate_kbps ?? 0),
    sample_rate_hz: Number(o.sample_rate_hz ?? 0),
    channels: Number(o.channels ?? 0),
    has_cover: o.has_cover === true,
  };
}

function audioPlayer(value: unknown): AudioPlayerState {
  const o = asObj(value);
  return {
    node_id: o.node_id == null || o.node_id === '' ? null : String(o.node_id),
    position_ms: Number(o.position_ms ?? 0),
    playing: o.playing === true,
    version: Number(o.version ?? 0),
    updated_at_ms: Number(o.updated_at_ms ?? 0),
    server_now_ms: Number(o.server_now_ms ?? 0),
    duration_ms: Number(o.duration_ms ?? 0),
    playlist_id: o.playlist_id == null || o.playlist_id === '' ? null : String(o.playlist_id),
    playlist_pos: Number(o.playlist_pos ?? 0),
    repeat_mode: o.repeat_mode === 'all' || o.repeat_mode === 'one' ? o.repeat_mode : 'off',
    can_edit: o.can_edit === true,
  };
}

function audioPlaylist(value: unknown): AudioPlaylist {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    name: String(o.name ?? ''),
    track_count: Number(o.track_count ?? 0),
    updated_at: String(o.updated_at ?? ''),
  };
}

export const audioApi = {
  // The shared transport: editors write it, everyone reads it. version is
  // the optimistic-concurrency token — send back the one you saw, and a 409
  // means another control landed first (refetch and snap).
  async getAudioPlayer(
    spaceId: string,
  ): Promise<AudioPlayerState> {
    return audioPlayer(await req('GET', `/api/v1/spaces/${spaceId}/player`));
  },
  async setAudioPlayer(
    spaceId: string,
    body: {
      node_id: string | null;
      position_ms: number;
      playing: boolean;
      expected_version: number;
      // Queue context: a string sets it (with the item position), null leaves
      // it, an absent field keeps whatever the room had.
      playlist_id?: string | null;
      playlist_pos?: number;
      repeat_mode?: 'off' | 'all' | 'one';
    },
  ): Promise<AudioPlayerState> {
    return audioPlayer(await req('PUT', `/api/v1/spaces/${spaceId}/player`, body));
  },
  async audioTracks(spaceId: string): Promise<AudioTrack[]> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/audio/tracks`));
    return asArr(o.tracks ?? []).map(audioTrack);
  },
  // Durations are derived data any member may record (upload measurement,
  // lazy fill for tray-synced files).
  async setAudioDuration(nodeId: string, durationMs: number): Promise<void> {
    await req('PUT', `/api/v1/nodes/${nodeId}/audio-duration`, { duration_ms: durationMs });
  },
  // Playlists: items are a full replace — send the complete ordered list.
  async audioPlaylists(spaceId: string): Promise<AudioPlaylist[]> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/audio/playlists`));
    return asArr(o.playlists ?? []).map(audioPlaylist);
  },
  async audioPlaylist(spaceId: string, playlistId: string): Promise<AudioPlaylistFull> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/audio/playlists/${playlistId}`));
    return {
      id: String(o.id ?? ''),
      name: String(o.name ?? ''),
      tracks: asArr(o.tracks ?? []).map((entry) => ({
        ...audioTrack(entry),
        position: Number(asObj(entry).position ?? 0),
      })),
    };
  },
  async audioPlaylistCreate(spaceId: string, name: string): Promise<AudioPlaylist> {
    return audioPlaylist(await req('POST', `/api/v1/spaces/${spaceId}/audio/playlists`, { name }));
  },
  async audioPlaylistPut(
    spaceId: string,
    playlistId: string,
    body: { name?: string; node_ids?: string[] },
  ): Promise<AudioPlaylist> {
    return audioPlaylist(await req('PUT', `/api/v1/spaces/${spaceId}/audio/playlists/${playlistId}`, body));
  },
  async audioPlaylistDelete(spaceId: string, playlistId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/audio/playlists/${playlistId}`);
  },
  // MusicBrainz: the server proxies the API (verified TLS, 1 rps) and applies
  // only the reviewed fields to the side table — files stay untouched.
  async musicbrainzSearch(
    spaceId: string,
    query: string,
    entity: 'recording' | 'release',
  ): Promise<MusicBrainzResults> {
    const params = new URLSearchParams({ q: query, entity });
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/musicbrainz/search?${params.toString()}`));
    const results: MusicBrainzResults = {};
    if (typeof o.error === 'string') results.error = o.error;
    const recordings = o.recordings == null ? [] : asArr(o.recordings);
    const releases = o.releases == null ? [] : asArr(o.releases);
    if (recordings.length > 0 || (o.recordings != null && recordings.length === 0)) {
      results.recordings = recordings.map((raw) => {
        const r = asObj(raw);
        return {
          id: String(r.id ?? ''),
          title: String(r.title ?? ''),
          artist: String(r.artist ?? ''),
          date: String(r.date ?? ''),
          duration_ms: Number(r.duration_ms ?? 0),
          genre: String(r.genre ?? ''),
          releases: asArr(r.releases ?? []).map((rel) => {
            const ro = asObj(rel);
            return { id: String(ro.id ?? ''), title: String(ro.title ?? ''), date: String(ro.date ?? '') };
          }),
        };
      });
    }
    if (releases.length > 0 || (o.releases != null && releases.length === 0)) {
      results.releases = releases.map((raw) => {
        const r = asObj(raw);
        return {
          id: String(r.id ?? ''),
          title: String(r.title ?? ''),
          artist: String(r.artist ?? ''),
          date: String(r.date ?? ''),
          has_cover: r.has_cover === true,
          genre: String(r.genre ?? ''),
        };
      });
    }
    return results;
  },
  async musicbrainzRelease(spaceId: string, releaseId: string): Promise<MbReleaseDetail> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/musicbrainz/release/${releaseId}`));
    const tracks = asArr(o.tracks ?? []).map((raw) => {
      const t = asObj(raw);
      return {
        position: Number(t.position ?? 0),
        title: String(t.title ?? ''),
        artist: String(t.artist ?? ''),
        length_ms: Number(t.length_ms ?? 0),
        genre: String(t.genre ?? ''),
      };
    });
    return {
      title: String(o.title ?? ''),
      artist: String(o.artist ?? ''),
      date: String(o.date ?? ''),
      year: Number(o.year ?? 0),
      genre: String(o.genre ?? ''),
      tracks,
      error: typeof o.error === 'string' ? o.error : undefined,
    };
  },
  async musicbrainzApply(
    spaceId: string,
    nodeId: string,
    body: {
      fields: { title?: string; artist?: string; album?: string; album_artist?: string;
        track_no?: number; year?: number; genre?: string };
      release_id?: string;
      cover?: boolean;
      duration_ms?: number;
    },
  ): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/audio/${nodeId}/musicbrainz-apply`, body);
  },
};
