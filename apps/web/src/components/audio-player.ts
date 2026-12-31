// The audio space's mini player: a sidebar singleton that survives SPA re-renders
// and, once playing, routes themselves until closed. Synced vs detached per space.

import { api, ApiError, type AudioPlayerState, type AudioTrack } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit, on, state } from '../state';
import { watchedSpace } from '../ws';
import { toast } from './toast';

// What counts as a track — mirrors the server's list.
export const AUDIO_EXT = /\.(mp3|m4a|m4b|aac|ogg|oga|opus|wav|flac|webm|weba)$/i;

// Drift beyond this many milliseconds snaps to the shared clock instead of
// nudging playback rate — rate hacks are audible, snaps are not.
const DRIFT_MS = 400;

export const fmtTime = (ms: number): string => {
  const total = Math.max(0, Math.round(ms / 1000));
  const m = Math.floor(total / 60);
  const s = total % 60;
  return `${m}:${String(s).padStart(2, '0')}`;
};

interface QueueEntry {
  track: AudioTrack;
  position: number;
}

let mountedFor: string | null = null;
let canEditCurrent = false;
// Latched on the first real playback: the bar then rides along across
// routes (other spaces, non-audio views) until the close button removes it.
let keepOnExit = false;
// Set by the close button: no auto-mounting afterwards — a space only gets
// the player back when something actually plays there.
let dismissed = false;
let following = true;
let tracks: AudioTrack[] = [];
let state_: AudioPlayerState | null = null;
// The room's queue, fetched when the transport's playlist_id changes; items
// carry their stored positions (gaps survive hard-deleted tracks).
let queue: { id: string; items: QueueEntry[] } | null = null;
// Latched by an explicit shuffle start, walked by prev/next and the ended
// auto-advance while the transport is free (no playlist): the shared clock
// only follows track ids, so the room hears the same sequence without a
// server concept of shuffle. Any other play start clears it.
let shuffleOrder: string[] | null = null;
const freeOrder = (): string[] => shuffleOrder ?? tracks.map((t) => t.id);
let detachedRepeat: AudioPlayerState['repeat_mode'] = 'off';
let serverOffsetMs = 0; // server_now - local_now at the last application
let scrubbing = false;
let joined = true; // false while a blocked autoplay waits for a gesture
let awayTicks = 0; // poll scheduler while following a space the socket isn't on
let offPlayer: (() => void) | null = null;
let offShuffle: (() => void) | null = null;
let offRefresh: (() => void) | null = null;
let offAuth: (() => void) | null = null;
let ticker: ReturnType<typeof setInterval> | null = null;
let bar: HTMLElement | null = null;
let audio: HTMLAudioElement | null = null;
// Resolves when the freshly mounted space's tracks + transport state have
// landed; takeover plays wait on it before touching the transport.
let ready: Promise<void> = Promise.resolve();

// ---- ui handles -----------------------------------------------------------------

let cover: HTMLElement | null = null;
let nameLabel: HTMLElement | null = null;
let subLabel: HTMLElement | null = null;
let timeLabel: HTMLElement | null = null;
let seek: HTMLInputElement | null = null;
let playBtn: HTMLButtonElement | null = null;
let prevBtn: HTMLButtonElement | null = null;
let nextBtn: HTMLButtonElement | null = null;
let syncDot: HTMLElement | null = null;
let shuffleDot: HTMLElement | null = null;

const currentIndex = (): number =>
  state_?.node_id == null ? -1 : tracks.findIndex((t) => t.id === state_!.node_id);

const expectedPositionMs = (): number => {
  if (state_ == null || state_.node_id == null) return 0;
  if (!state_.playing) return state_.position_ms;
  return state_.position_ms + (Date.now() + serverOffsetMs - state_.updated_at_ms);
};

// Fetches the queue the transport just joined; a stale reply (the room moved
// to another playlist meanwhile) is dropped.
async function fetchQueue(): Promise<void> {
  if (queue == null || mountedFor == null) return;
  const wanted = queue.id;
  try {
    const full = await api.audioPlaylist(mountedFor, wanted);
    if (queue?.id !== wanted) return;
    queue.items = full.tracks.map((entry) => ({ track: entry, position: entry.position }));
    renderBar();
  } catch {
    /* a failed fetch only costs prev/next their queue order */
  }
}

function applyState(next: AudioPlayerState, autoPlay: boolean): void {
  state_ = next;
  serverOffsetMs = next.server_now_ms - Date.now();
  if (next.playlist_id !== (queue?.id ?? null)) {
    queue = next.playlist_id == null ? null : { id: next.playlist_id, items: [] };
    void fetchQueue();
  }
  if (!audio) return;
  const index = currentIndex();
  const trackChanged = index >= 0 && audio.dataset.nodeId !== next.node_id;
  if (next.node_id == null) {
    audio.pause();
    audio.removeAttribute('src');
    audio.dataset.nodeId = '';
  } else if (trackChanged) {
    audio.src = api.audioSrc(next.node_id);
    audio.dataset.nodeId = next.node_id;
    // Seeking before the metadata loads is ignored: pin the position once
    // the element knows the track's length.
    const target = expectedPositionMs();
    audio.addEventListener(
      'loadedmetadata',
      () => {
        if (audio && audio.dataset.nodeId === next.node_id) {
          try {
            audio.currentTime = Math.min(target / 1000, audio.duration || Infinity);
          } catch {
            /* unseekable stream — play from the top */
          }
        }
      },
      { once: true },
    );
  }
  // Record durations the server is missing: the browser can measure them
  // cheaply now that content answers Range requests.
  void measureMissingDurations();
  if (next.playing) {
    if (trackChanged || !joined) {
      // (re)start aligned with the shared clock
      const at = expectedPositionMs();
      if (!trackChanged) {
        try {
          audio.currentTime = Math.min(at / 1000, audio.duration || Infinity);
        } catch {
          /* ignore */
        }
      }
    }
    if (autoPlay) {
      void audio.play().catch(() => {
        // Browsers refuse sound without a gesture: the shared state stays,
        // the next click anywhere joins (a gesture unlocks audio).
        joined = false;
        armAutoJoin();
        renderBar();
      });
    }
  } else {
    audio.pause();
    joined = true;
  }
  renderBar();
}

// Applies the shared state with playback: what a listener (or detached
// editor resnapping) does on every incoming frame.
function followState(next: AudioPlayerState): void {
  if (!following) return;
  applyState(next, true);
}

async function refetchAndFollow(): Promise<void> {
  try {
    followState(await api.getAudioPlayer(mountedFor ?? ''));
  } catch {
    /* space vanished mid-flight */
  }
}

// ---- editor controls (sync mode) --------------------------------------------------

interface QueueFields {
  playlist_id?: string | null;
  playlist_pos?: number;
  repeat_mode?: AudioPlayerState['repeat_mode'];
}

async function pushControl(
  nodeId: string | null,
  positionMs: number,
  playing: boolean,
  fields: QueueFields = {},
  retried = false,
): Promise<void> {
  if (!mountedFor || state_ == null) return;
  try {
    const written = await api.setAudioPlayer(mountedFor, {
      node_id: nodeId,
      position_ms: Math.max(0, Math.round(positionMs)),
      playing,
      expected_version: state_.version,
      ...fields,
    });
    applyState(written, true);
  } catch (err) {
    if (err instanceof ApiError && err.status === 409) {
      // Another control landed first (often the advance loop): snap to the
      // fresh state, then replay the editor's intent once.
      if (retried) {
        await refetchAndFollow();
        return;
      }
      const fresh = await api.getAudioPlayer(mountedFor).catch(() => null);
      if (fresh != null) applyState(fresh, false);
      await pushControl(nodeId, positionMs, playing, fields, true);
      return;
    }
    toast((err as Error).message, 'error');
  }
}

const canControl = (): boolean => following && canEditCurrent;

// The queue's neighbor of `nodeId` under the given repeat mode; null when
// there is none (or the node left the queue). Both transport modes share it.
function queueStep(nodeId: string, delta: number, repeat: string): QueueEntry | null {
  if (queue == null || queue.items.length === 0) return null;
  const index = queue.items.findIndex((entry) => entry.track.id === nodeId);
  if (index < 0) return null;
  let next = index + delta;
  if (repeat === 'one') {
    next = index;
  } else if (next >= queue.items.length) {
    next = repeat === 'all' ? 0 : -1;
  } else if (next < 0) {
    next = repeat === 'all' ? queue.items.length - 1 : -1;
  }
  return next < 0 ? null : queue.items[next];
}

function step(delta: number): void {
  if (canControl()) {
    const queued = state_?.playlist_id != null
      ? queueStep(state_?.node_id ?? '', delta, state_?.repeat_mode ?? 'off')
      : null;
    if (queued != null) {
      void pushControl(queued.track.id, 0, state_?.playing ?? false, {
        playlist_id: state_?.playlist_id ?? null,
        playlist_pos: queued.position,
      });
      return;
    }
    if (state_?.playlist_id != null) {
      return; // queue in flight — a name-order step would clear the context
    }
    const order = freeOrder();
    if (order.length === 0) return;
    const index = state_?.node_id == null ? -1 : order.indexOf(state_.node_id);
    const nextIndex = index < 0 ? (delta > 0 ? 0 : order.length - 1)
      : Math.min(order.length - 1, Math.max(0, index + delta));
    const next = tracks.find((t) => t.id === order[nextIndex]);
    if (next == null) return;
    void pushControl(next.id, 0, state_?.playing ?? false);
  } else if (!following && audio) {
    const nowId = audio.dataset.nodeId ?? '';
    const queued = queueStep(nowId, delta, detachedRepeat);
    if (queued != null) {
      playLocal(queued.track);
      return;
    }
    const order = freeOrder();
    const index = order.indexOf(nowId);
    const nextId = index < 0 ? (delta > 0 ? order[0] : order[order.length - 1])
      : order[index + delta];
    const next = nextId != null ? tracks.find((t) => t.id === nextId) : null;
    if (next != null) playLocal(next);
  }
}

function playLocal(track: AudioTrack, positionMs = 0): void {
  if (!audio) return;
  state_ = {
    node_id: track.id,
    position_ms: positionMs,
    playing: false,
    version: state_?.version ?? 0,
    updated_at_ms: 0,
    server_now_ms: Date.now(),
    duration_ms: track.duration_ms,
    playlist_id: null,
    playlist_pos: 0,
    repeat_mode: detachedRepeat,
    can_edit: canEditCurrent,
  };
  audio.src = api.audioSrc(track.id);
  audio.dataset.nodeId = track.id;
  audio.currentTime = positionMs / 1000;
  void audio.play().catch(() => {
    joined = false;
    armAutoJoin();
    renderBar();
  });
  renderBar();
}

// ---- lazy durations ----------------------------------------------------------------

let measuring = 0;
// Unattached probe elements are collectible — a sweep kills the load — so
// every in-flight probe is pinned here until its handler runs.
const liveProbes = new Set<HTMLAudioElement>();

async function measureMissingDurations(): Promise<void> {
  if (!mountedFor) return;
  const missing = tracks.filter((t) => t.duration_ms === 0);
  for (const track of missing) {
    if (measuring >= 4) return;
    measuring += 1;
    const probe = new Audio();
    liveProbes.add(probe);
    probe.preload = 'metadata';
    probe.src = api.audioSrc(track.id);
    const done = (): void => {
      probe.src = '';
      liveProbes.delete(probe);
      measuring -= 1;
    };
    probe.addEventListener(
      'loadedmetadata',
      () => {
        // Read before cleanup: clearing src resets the element's duration.
        const ms = Math.round(probe.duration * 1000);
        done();
        if (!Number.isFinite(ms) || ms <= 0) return;
        track.duration_ms = ms;
        void api.setAudioDuration(track.id, ms).catch(() => {
          /* a failed fill only costs the player its auto-advance */
        });
        if (state_?.node_id === track.id) state_.duration_ms = ms;
        renderBar();
      },
      { once: true },
    );
    probe.addEventListener('error', () => done(), { once: true });
    probe.load();
  }
}

// ---- the bar ------------------------------------------------------------------------

function renderBar(): void {
  if (!bar || !audio) return;
  const index = currentIndex();
  const track = index >= 0 ? tracks[index] : null;
  const controlled = following && !canEditCurrent;
  if (cover != null) {
    // The bar outlives view re-renders; rebuild the cover slot in place.
    clear(cover);
    if (track?.has_cover) {
      cover.append(h('img', { src: api.audioCoverSrc(track.id), alt: '' }));
    } else {
      cover.append(icon('audio'));
    }
  }
  if (nameLabel) {
    const heading = track == null
      ? (following ? 'Nothing queued' : 'Pick a track from the files')
      : (track.title || track.name);
    nameLabel.textContent = heading;
    nameLabel.title = heading;
  }
  if (subLabel) {
    subLabel.textContent =
      [track?.artist, track?.album].filter((part) => part != null && part.length > 0)
        .join(' — ');
    subLabel.hidden = (subLabel.textContent ?? '').length === 0;
  }
  if (playBtn) {
    const playingNow = following ? (state_?.playing ?? false) : !audio.paused;
    playBtn.innerHTML = '';
    playBtn.append(icon(playingNow ? 'pause' : 'play'));
    // Blocked autoplay turns the button into the join action; a viewer
    // following a stopped room they cannot start keeps it disabled.
    playBtn.classList.toggle('join', !joined && following);
    playBtn.title = !joined && following ? 'Join playback' : 'Play / pause';
    playBtn.disabled = tracks.length === 0 && joined;
  }
  if (prevBtn) prevBtn.disabled = controlled;
  if (nextBtn) nextBtn.disabled = controlled;
  if (syncDot) syncDot.classList.toggle('on', following);
  if (shuffleDot) shuffleDot.classList.toggle('on', shuffleOrder != null);
  if (seek) {
    seek.disabled = controlled || track == null;
    const duration = following
      ? (state_?.duration_ms ?? track?.duration_ms ?? 0)
      : Math.round((audio.duration || 0) * 1000);
    const pos = following ? expectedPositionMs() : Math.round(audio.currentTime * 1000);
    seek.max = String(Math.max(1, duration));
    if (!scrubbing) {
      seek.value = String(Math.min(Math.max(0, pos), Math.max(1, duration)));
    }
    if (timeLabel) {
      timeLabel.textContent = `${fmtTime(pos)} / ${fmtTime(duration)}`;
    }
  }
}

function tick(): void {
  // Away from the bar's space the socket carries no player frames; a light
  // poll keeps a followed transport honest until the view comes back.
  if (following && mountedFor != null && state.spaceId !== mountedFor) {
    awayTicks += 1;
    if (awayTicks >= 4) {
      awayTicks = 0;
      void refetchAndFollow();
    }
  } else {
    awayTicks = 0;
  }
  if (!following || !audio) {
    if (!following && audio && !scrubbing) renderBar();
    return;
  }
  // Snap to the shared clock when a throttled tab (or a hiccup) drifted us
  // past the tolerance; the seek is the correction, not a rate change.
  if (state_?.playing && joined && !scrubbing && audio.dataset.nodeId === state_.node_id) {
    const expected = expectedPositionMs() / 1000;
    if (Math.abs(audio.currentTime - expected) > DRIFT_MS / 1000) {
      try {
        audio.currentTime = expected;
      } catch {
        /* metadata not ready yet */
      }
    }
  }
  renderBar();
}

// Driven by the header's Sync switch: detaching inherits the room's repeat
// mode, re-joining adopts its state.
export function toggleSync(): void {
  if (!mountedFor || !audio) return;
  following = !following;
  joined = true;
  awayTicks = 0;
  writeSyncPref(mountedFor, following);
  emit('sync');
  if (following) {
    // Re-join the room: adopt its current state as-is.
    void refetchAndFollow();
  } else {
    // Detach keeps whatever is playing, now under local control.
    detachedRepeat = state_?.repeat_mode ?? 'off';
    state_ = null;
  }
  renderBar();
}

// The per-space Sync selection survives reloads and remounts.
const syncPrefKey = (spaceId: string): string => `ether.audio.sync.${spaceId}`;

function readSyncPref(spaceId: string): boolean {
  try {
    return localStorage.getItem(syncPrefKey(spaceId)) !== 'off'; // default: on
  } catch {
    return true;
  }
}

function writeSyncPref(spaceId: string, following: boolean): void {
  try {
    localStorage.setItem(syncPrefKey(spaceId), following ? 'on' : 'off');
  } catch {
    /* private mode — the selection just lives for this session */
  }
}

// Blocked autoplay: the room keeps playing without us until the next click
// anywhere — that click is the gesture the browser wants.
let autoJoinArmed = false;
function armAutoJoin(): void {
  if (autoJoinArmed) return;
  autoJoinArmed = true;
  document.addEventListener('pointerdown', () => {
    autoJoinArmed = false;
    if (!joined && following && audio) joinPlayback();
  }, { once: true, capture: true });
}

// Snap to the shared clock and start; the gesture came from a click.
function joinPlayback(): void {
  if (!audio) return;
  joined = true;
  const at = state_ ? expectedPositionMs() / 1000 : 0;
  try {
    audio.currentTime = Math.min(at, audio.duration || Infinity);
  } catch {
    /* metadata not ready — play from the top */
  }
  void audio.play().catch(() => {
    joined = false;
    armAutoJoin();
    renderBar();
  });
  renderBar();
}

function buildBar(): void {
  bar = h('div', { class: 'side-player' });
  playBtn = h('button', {
    class: 'icon-btn side-player-play',
    title: 'Play / pause',
    'aria-label': 'Play or pause',
    onClick: () => {
      if (!audio) return;
      if (following && !joined) {
        joinPlayback();
        return;
      }
      if (following) {
        if (state_?.node_id == null && tracks.length > 0) {
          void pushControl(tracks[0].id, 0, true);
          return;
        }
        void pushControl(state_?.node_id ?? null, expectedPositionMs(), !(state_?.playing ?? false));
      } else if (audio.paused && state_?.node_id == null && tracks.length > 0) {
        playLocal(tracks[0]);
      } else if (audio.paused) {
        void audio.play().catch(() => {
          joined = false;
          armAutoJoin();
          renderBar();
        });
      } else {
        audio.pause();
        renderBar();
      }
    },
  }, icon('play'));
  prevBtn = h('button', { class: 'icon-btn', title: 'Previous track', 'aria-label': 'Previous track',
    onClick: () => step(-1) }, icon('prev'));
  nextBtn = h('button', { class: 'icon-btn', title: 'Next track', 'aria-label': 'Next track',
    onClick: () => step(1) }, icon('next'));
  cover = h('div', { class: 'side-player-cover' }, icon('audio'));
  nameLabel = h('span', { class: 'side-player-title' }, 'Nothing queued');
  subLabel = h('span', { class: 'side-player-sub' }, '');
  subLabel.hidden = true;
  timeLabel = h('span', { class: 'side-player-time' }, '0:00 / 0:00');
  seek = h('input', { type: 'range', class: 'side-player-seek', min: '0', max: '1', value: '0',
    title: 'Seek' }) as HTMLInputElement;
  seek.addEventListener('input', () => {
    scrubbing = true;
    if (timeLabel && seek) {
      timeLabel.textContent = `${fmtTime(Number(seek.value))} / ${fmtTime(Number(seek.max))}`;
    }
  });
  seek.addEventListener('change', () => {
    scrubbing = false;
    const at = Number(seek?.value ?? 0);
    if (canControl()) {
      void pushControl(state_?.node_id ?? null, at, state_?.playing ?? false);
    } else if (!following && audio) {
      audio.currentTime = at / 1000;
    }
  });
  // The switches live in the space header; the bar mirrors their state with
  // lit indicators so the transport stays readable from the sidebar.
  syncDot = h('span', { class: 'side-player-sync',
    title: 'Following the space’s shared player' }, icon('sync'));
  shuffleDot = h('span', { class: 'side-player-shuffle',
    title: 'Shuffling the space’s tracks' }, icon('shuffle'));
  const closeBtn = h('button', {
    class: 'icon-btn side-player-close',
    title: 'Close player',
    'aria-label': 'Close player',
    onClick: () => {
      dismissed = true; // no auto-reopen until something plays again
      unmountAudioBar();
    },
  }, icon('close'));
  bar.append(
    h('div', { class: 'side-player-top' },
      h('div', { class: 'side-player-meta' }, cover,
        h('div', { class: 'side-player-names' }, nameLabel, subLabel)),
      syncDot, shuffleDot, closeBtn),
    h('div', { class: 'side-player-controls' },
      prevBtn, playBtn, nextBtn, seek, timeLabel),
  );
  // Parked under the shell's sidebar slot; the shell re-adopts the element
  // after every route re-render (see takeSidePlayerEl).
  document.querySelector('.side-player-slot')?.append(bar);
  audio = new Audio();
  audio.volume = 1;
  // Playback started — from here the player persists across routes until
  // the close button removes it.
  audio.addEventListener('play', () => {
    keepOnExit = true;
    renderBar();
  });
  audio.addEventListener('pause', () => renderBar());
  audio.addEventListener('ended', () => {
    // Synced rooms advance server-side — in name order, which would undo a
    // latched shuffle. The controlling editor therefore races that advance
    // with the next shuffled id (typically 1.5s ahead of the server's grace
    // tick; the version guard absorbs the loser). Detached players walk
    // their list locally: queue first, then the free order.
    if (!following && audio) {
      const nowId = audio.dataset.nodeId ?? '';
      const queued = queueStep(nowId, 1, detachedRepeat);
      if (queued != null) {
        playLocal(queued.track);
      } else if (queue == null) {
        const order = freeOrder();
        const index = order.indexOf(nowId);
        const nextId = index >= 0 ? order[index + 1] : order[0];
        const next = nextId != null ? tracks.find((t) => t.id === nextId) : null;
        if (next != null) playLocal(next);
      }
    } else if (following && canControl() && shuffleOrder != null && audio) {
      if (state_?.repeat_mode === 'one') {
        renderBar(); // the server restarts the track in place
        return;
      }
      const order = shuffleOrder;
      const index = order.indexOf(audio.dataset.nodeId ?? '');
      let nextId: string | undefined;
      if (index < 0) {
        nextId = order[0];
      } else if (index + 1 < order.length) {
        nextId = order[index + 1];
      } else if (state_?.repeat_mode === 'all') {
        nextId = order[0];
      }
      if (nextId != null) {
        const next = tracks.find((t) => t.id === nextId);
        if (next != null) {
          void pushControl(next.id, 0, true);
          renderBar();
          return;
        }
      }
      // Exhausted without repeat: stop the room here — the server's own
      // advance would roll into name order and resurrect the shuffle.
      void pushControl(null, 0, false);
    }
    renderBar();
  });
}

// Hand the live player element to the shell's sidebar slot after a route
// re-render; null when no player is mounted.
export function takeSidePlayerEl(): HTMLElement | null {
  return bar;
}

// Whether the player is synced with THIS space's shared transport — the
// header's Sync switch reads this.
export function audioFollowingIn(spaceId: string): boolean {
  return mountedFor === spaceId && following;
}

// The header switch's check: follow this space's transport (taking the
// player over from another space), or detach when already synced here.
export function audioSyncTo(spaceId: string, canEdit: boolean): void {
  if (mountedFor === spaceId) {
    if (!following) toggleSync(); // re-follow the room
    return;
  }
  dismissed = false;
  mountAudioBar(spaceId, canEdit); // adopts that space's room as-is
}

// ---- lifecycle ------------------------------------------------------------------------

// Bind the player to a space; the per-space Sync selection (localStorage)
// decides whether a fresh mount follows the room or stays detached.
function mountAudioBar(spaceId: string, canEdit: boolean): void {
  unmountAudioBar();
  mountedFor = spaceId;
  canEditCurrent = canEdit;
  following = readSyncPref(spaceId);
  emit('sync');
  joined = true;
  tracks = [];
  state_ = null;
  buildBar();
  ready = (async () => {
    try {
      tracks = await api.audioTracks(spaceId);
    } catch {
      tracks = [];
    }
    // First paint adopts the room as-is when following (play() may land in
    // the join state); a detached remount stays hands-off.
    if (following) await refetchAndFollow();
    renderBar();
  })();
  offPlayer = on('player', (data) => {
    // Frames only exist for the socket's own space: while the player owns
    // another space, the away-poll keeps its transport current instead.
    if (watchedSpace() !== mountedFor) return;
    followState((data ?? {}) as AudioPlayerState);
  });
  // Uploads and trashes journal-bump the space: keep the playlist current.
  offRefresh = on('refresh', () => {
    if (state.spaceId === mountedFor) refreshAudioTracks();
  });
  offAuth = on('auth-expired', () => unmountAudioBar());
  // The bar owns the shuffle switch: any latch/clear (also row clicks) must
  // land on it without a view re-render.
  offShuffle = on('shuffle', () => renderBar());
  ticker = setInterval(tick, 500);
}

export function syncAudioBar(spaceId: string | null, canEdit: boolean): void {
  if (spaceId == null) {
    // A session that has played stays mounted across routes until closed.
    if (!keepOnExit) unmountAudioBar();
    return;
  }
  if (mountedFor === spaceId) {
    canEditCurrent = canEdit;
    renderBar();
    return;
  }
  // After a close the player stays closed until a play (or a Sync check)
  // asks for it; a live session from another space is left alone.
  if (keepOnExit || dismissed) return;
  mountAudioBar(spaceId, canEdit);
}

function unmountAudioBar(): void {
  if (mountedFor == null) return;
  offPlayer?.();
  offShuffle?.();
  offRefresh?.();
  offAuth?.();
  offPlayer = null;
  offShuffle = null;
  offRefresh = null;
  offAuth = null;
  if (ticker != null) clearInterval(ticker);
  ticker = null;
  audio?.pause();
  audio = null;
  bar?.remove();
  bar = null;
  mountedFor = null;
  state_ = null;
  queue = null;
  shuffleOrder = null;
  detachedRepeat = 'off';
  keepOnExit = false;
  awayTicks = 0;
  emit('sync');
}

// Grid row click: editors move the shared clock, detached players load
// locally, and a play in another space takes the player over first. A plain
// pick resumes name order — any latched shuffle gives way.
export function audioBarPlay(nodeId: string, spaceId?: string, canEdit = false): void {
  const begin = (): void => {
    if (shuffleOrder != null) {
      shuffleOrder = null; // a plain pick resumes name order
      emit('shuffle');
    }
    startManual(nodeId);
  };
  if (spaceId != null && (mountedFor == null || mountedFor !== spaceId)) {
    dismissed = false; // an explicit play re-opens the player
    mountAudioBar(spaceId, canEdit);
    void ready.then(begin);
    return;
  }
  begin();
}

function startManual(nodeId: string): void {
  if (mountedFor == null) return;
  if (canControl()) {
    void pushControl(nodeId, 0, true, { playlist_id: null });
  } else if (!following) {
    queue = null; // a manual pick leaves the queue locally, too
    const track = tracks.find((t) => t.id === nodeId);
    if (track) playLocal(track);
  } else {
    toast('Only editors control the synced player');
  }
}

// Fisher-Yates over the ids; playback order only, so Math.random is plenty.
function shuffledIds(list: AudioTrack[]): string[] {
  const ids = list.map((t) => t.id);
  for (let i = ids.length - 1; i > 0; i -= 1) {
    const j = Math.floor(Math.random() * (i + 1));
    const tmp = ids[i]!;
    ids[i] = ids[j]!;
    ids[j] = tmp;
  }
  return ids;
}

// Shuffle-start from the space header's switch: plays the space's tracks in
// a random order through the free transport — editors drive the room
// (everyone hears the same sequence), detached players walk it locally, and
// a following viewer just gets told. Emits 'shuffle' on every path so the
// switch always lands on the transport's actual state.
export function audioBarPlayShuffled(spaceId?: string, canEdit = false): void {
  const begin = (): void => {
    if (following && !canControl()) {
      toast('Only editors control the synced player');
    } else if (tracks.length > 0) {
      const ids = shuffledIds(tracks);
      startManual(ids[0]);
      shuffleOrder = ids; // startManual only moved the clock; the order stands
    }
    emit('shuffle');
  };
  if (spaceId != null && (mountedFor == null || mountedFor !== spaceId)) {
    dismissed = false;
    mountAudioBar(spaceId, canEdit);
    void ready.then(begin);
    return;
  }
  begin();
}

// Whether the transport is walking a latched shuffle — the header switch
// reads this on every render.
export function audioBarShuffleActive(): boolean {
  return shuffleOrder != null;
}

// Toggle off: the playing track continues, but prev/next and auto-advance
// return to name order from wherever the transport sits.
export function audioBarShuffleOff(): void {
  if (shuffleOrder == null) return;
  shuffleOrder = null;
  emit('shuffle');
}

// What the shared transport is on right now ('' when nothing is queued) —
// views use it to mark the playing row.
export function audioBarCurrent(): string {
  return state_?.node_id ?? '';
}

// Fire-and-forget duration measurement right after a browser upload: the
// uploader already holds the file, so no extra fetch is needed.
export function measureUploadedAudio(nodeId: string, file: File): void {
  if (!AUDIO_EXT.test(file.name)) return;
  const probe = new Audio();
  liveProbes.add(probe);
  probe.preload = 'metadata';
  probe.src = URL.createObjectURL(file);
  probe.addEventListener(
    'loadedmetadata',
    () => {
      const ms = Math.round(probe.duration * 1000);
      URL.revokeObjectURL(probe.src);
      liveProbes.delete(probe);
      if (Number.isFinite(ms) && ms > 0) void api.setAudioDuration(nodeId, ms).catch(() => {});
    },
    { once: true },
  );
  // A file the browser cannot play never fires loadedmetadata: clean up on
  // the error path too, or the probe and its object URL leak.
  probe.addEventListener('error', () => {
    URL.revokeObjectURL(probe.src);
    liveProbes.delete(probe);
  }, { once: true });
  probe.load();
}

// Re-apply the track list after uploads/trashes in the owning space: the
// grid's journal-driven refresh bumps this so next/prev stay current.
function refreshAudioTracks(): void {
  if (mountedFor == null) return;
  void (async () => {
    try {
      tracks = await api.audioTracks(mountedFor ?? '');
      renderBar();
    } catch {
      /* transient */
    }
  })();
}
