// The audio space's player bar: one singleton that survives SPA re-renders
// while the user browses the space's folders (folder navigation rebuilds the
// view; playback must not restart). It plays in two modes — following the
// space's shared transport (editors drive it, listeners extrapolate position
// from the server timestamp) or detached/local, per the Sync toggle. The
// <audio> element lives here; everything else is state application.

import { api, ApiError, type AudioPlayerState, type AudioTrack } from '../api';
import { h } from '../dom';
import { icon } from '../icons';
import { on, state } from '../state';
import { toast } from './toast';

// What counts as a track — mirrors the server's list.
export const AUDIO_EXT = /\.(mp3|m4a|m4b|aac|ogg|oga|opus|wav|flac|webm|weba)$/i;

// Drift beyond this many milliseconds snaps to the shared clock instead of
// nudging playback rate — rate hacks are audible, snaps are not. New
// arrivals and play transitions pin their position to the shared clock the
// same way (on loadedmetadata), which lands everyone within the tolerance.
const DRIFT_MS = 400;

const fmtTime = (ms: number): string => {
  const total = Math.max(0, Math.round(ms / 1000));
  const m = Math.floor(total / 60);
  const s = total % 60;
  return `${m}:${String(s).padStart(2, '0')}`;
};

let mountedFor: string | null = null;
let canEditCurrent = false;
let following = true;
let tracks: AudioTrack[] = [];
let state_: AudioPlayerState | null = null;
let serverOffsetMs = 0; // server_now - local_now at the last application
let scrubbing = false;
let joined = true; // false while a blocked autoplay waits for a gesture
let offPlayer: (() => void) | null = null;
let offRefresh: (() => void) | null = null;
let offAuth: (() => void) | null = null;
let ticker: ReturnType<typeof setInterval> | null = null;
let bar: HTMLElement | null = null;
let audio: HTMLAudioElement | null = null;

// ---- ui handles -----------------------------------------------------------------

let nameLabel: HTMLElement | null = null;
let timeLabel: HTMLElement | null = null;
let seek: HTMLInputElement | null = null;
let playBtn: HTMLButtonElement | null = null;
let prevBtn: HTMLButtonElement | null = null;
let nextBtn: HTMLButtonElement | null = null;
let syncBtn: HTMLButtonElement | null = null;
let volSlider: HTMLInputElement | null = null;
let joinOverlay: HTMLElement | null = null;

const currentIndex = (): number =>
  state_?.node_id == null ? -1 : tracks.findIndex((t) => t.id === state_!.node_id);

const expectedPositionMs = (): number => {
  if (state_ == null || state_.node_id == null) return 0;
  if (!state_.playing) return state_.position_ms;
  return state_.position_ms + (Date.now() + serverOffsetMs - state_.updated_at_ms);
};

function applyState(next: AudioPlayerState, autoPlay: boolean): void {
  state_ = next;
  serverOffsetMs = next.server_now_ms - Date.now();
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
        // Browsers refuse sound without a gesture: keep the shared state,
        // show the one-click way in.
        joined = false;
        joinOverlay?.classList.add('show');
      });
    }
  } else {
    audio.pause();
    joined = true;
    joinOverlay?.classList.remove('show');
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

async function pushControl(
  nodeId: string | null,
  positionMs: number,
  playing: boolean,
  retried = false,
): Promise<void> {
  if (!mountedFor || state_ == null) return;
  try {
    const written = await api.setAudioPlayer(mountedFor, {
      node_id: nodeId,
      position_ms: Math.max(0, Math.round(positionMs)),
      playing,
      expected_version: state_.version,
    });
    applyState(written, true);
  } catch (err) {
    if (err instanceof ApiError && err.status === 409) {
      // Another control (often the advance loop's track change) landed
      // first: snap once, then replay the editor's intent on the fresh
      // state — a click must not die for having been typed on stale data.
      if (retried) {
        await refetchAndFollow();
        return;
      }
      const fresh = await api.getAudioPlayer(mountedFor).catch(() => null);
      if (fresh != null) applyState(fresh, false);
      await pushControl(nodeId, positionMs, playing, true);
      return;
    }
    toast((err as Error).message, 'error');
  }
}

const canControl = (): boolean => following && canEditCurrent;

function step(delta: number): void {
  const index = currentIndex();
  const nextIndex = index < 0 ? (delta > 0 ? 0 : tracks.length - 1)
    : Math.min(tracks.length - 1, Math.max(0, index + delta));
  const next = tracks[nextIndex];
  if (next == null) return;
  if (canControl()) {
    void pushControl(next.id, 0, state_?.playing ?? false);
  } else if (!following) {
    playLocal(next);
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
    can_edit: canEditCurrent,
  };
  audio.src = api.audioSrc(track.id);
  audio.dataset.nodeId = track.id;
  audio.currentTime = positionMs / 1000;
  void audio.play().catch(() => {
    joined = false;
    joinOverlay?.classList.add('show');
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
  if (nameLabel) {
    nameLabel.textContent =
      track?.name ?? (following ? 'Nothing queued' : 'Pick a track from the files');
  }
  if (playBtn) {
    const playingNow = following ? (state_?.playing ?? false) : !audio.paused;
    playBtn.innerHTML = '';
    playBtn.append(icon(playingNow ? 'pause' : 'play'));
    // Editors may start the room from the first track; a viewer following a
    // stopped transport genuinely has nothing to press.
    playBtn.disabled = controlled || tracks.length === 0;
  }
  if (prevBtn) prevBtn.disabled = controlled;
  if (nextBtn) nextBtn.disabled = controlled;
  if (syncBtn) syncBtn.classList.toggle('on', following);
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

function toggleSync(): void {
  if (!mountedFor || !audio) return;
  following = !following;
  joinOverlay?.classList.remove('show');
  joined = true;
  if (following) {
    // Re-join the room: adopt its current state as-is.
    void refetchAndFollow();
    toast('Following the space’s player', 'success');
  } else {
    // Detach keeps whatever is playing, now under local control.
    state_ = null;
    renderBar();
    toast('Player detached — local control', 'success');
  }
  renderBar();
}

function buildBar(): void {
  bar = h('div', { class: 'audio-bar' });
  playBtn = h('button', {
    class: 'icon-btn audio-play',
    title: 'Play / pause',
    'aria-label': 'Play or pause',
    onClick: () => {
      if (!audio) return;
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
          joinOverlay?.classList.add('show');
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
  nameLabel = h('span', { class: 'audio-name' }, 'Nothing queued');
  timeLabel = h('span', { class: 'audio-time' }, '0:00 / 0:00');
  seek = h('input', { type: 'range', class: 'audio-seek', min: '0', max: '1', value: '0',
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
  syncBtn = h('button', { class: 'btn soft audio-sync', title: 'Follow the space’s player',
    onClick: toggleSync }, icon('sync'), 'Sync');
  volSlider = h('input', { type: 'range', class: 'audio-vol', min: '0', max: '1', step: '0.01',
    value: '1', title: 'Volume' }) as HTMLInputElement;
  volSlider.addEventListener('input', () => {
    if (audio) audio.volume = Number(volSlider?.value ?? 1);
  });
  joinOverlay = h('button', { class: 'audio-join' }, '▶ Join playback');
  joinOverlay.addEventListener('click', () => {
    joined = true;
    joinOverlay?.classList.remove('show');
    if (following) void refetchAndFollow();
    else void audio?.play().catch(() => { /* still blocked */ });
  });
  bar.append(
    prevBtn, playBtn, nextBtn, nameLabel, timeLabel, seek, syncBtn,
    icon('volume'), volSlider, joinOverlay,
  );
  document.body.append(bar);
  audio = new Audio();
  audio.volume = 1;
  audio.addEventListener('ended', () => {
    // Synced rooms advance server-side; a local player walks its list.
    if (!following) {
      const index = currentIndex();
      const next = tracks[index + 1];
      if (next) playLocal(next);
    }
    renderBar();
  });
  audio.addEventListener('play', () => renderBar());
  audio.addEventListener('pause', () => renderBar());
}

// ---- lifecycle ------------------------------------------------------------------------

export function syncAudioBar(spaceId: string | null, canEdit: boolean): void {
  if (spaceId == null) {
    unmountAudioBar();
    return;
  }
  if (mountedFor === spaceId) {
    canEditCurrent = canEdit;
    renderBar();
    return;
  }
  unmountAudioBar();
  mountedFor = spaceId;
  canEditCurrent = canEdit;
  following = true;
  joined = true;
  tracks = [];
  state_ = null;
  buildBar();
  document.body.classList.add('has-audio-bar');
  void (async () => {
    try {
      tracks = await api.audioTracks(spaceId);
    } catch {
      tracks = [];
    }
    // First paint adopts the room as-is (a play() attempt may bounce into
    // the Join overlay — that is the expected first-visit flow).
    await refetchAndFollow();
    renderBar();
  })();
  offPlayer = on('player', (data) => {
    followState((data ?? {}) as AudioPlayerState);
  });
  // Uploads and trashes journal-bump the space: keep the playlist current.
  offRefresh = on('refresh', () => {
    if (state.spaceId === mountedFor) refreshAudioTracks();
  });
  offAuth = on('auth-expired', () => unmountAudioBar());
  ticker = setInterval(tick, 500);
}

export function unmountAudioBar(): void {
  if (mountedFor == null) return;
  offPlayer?.();
  offRefresh?.();
  offAuth?.();
  offPlayer = null;
  offRefresh = null;
  offAuth = null;
  if (ticker != null) clearInterval(ticker);
  ticker = null;
  audio?.pause();
  audio = null;
  bar?.remove();
  bar = null;
  joinOverlay = null;
  document.body.classList.remove('has-audio-bar');
  mountedFor = null;
  state_ = null;
}

// Grid row click: editors move the shared clock, detached players load
// locally, followers without edit rights get told why nothing happens.
export function audioBarPlay(nodeId: string): void {
  if (mountedFor == null) return;
  if (canControl()) {
    void pushControl(nodeId, 0, true);
  } else if (!following) {
    const track = tracks.find((t) => t.id === nodeId);
    if (track) playLocal(track);
  } else {
    toast('Only editors control the synced player');
  }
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
  probe.load();
}

// Re-apply the track list after uploads/trashes: the grid's journal-driven
// refresh bumps this so the bar's next/prev stay current.
export function refreshAudioTracks(): void {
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
