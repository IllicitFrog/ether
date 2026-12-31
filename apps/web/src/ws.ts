// /api/v1/events websocket: auto-reconnect, fans journal pings into
// 'refresh' and personal-channel pings into 'chat' / 'notif'.

import { getToken } from './api';
import { emit } from './state';

let socket: WebSocket | null = null;
let spaceId = '';
let userOnly = false;
let retryTimer: ReturnType<typeof setTimeout> | null = null;
let attempts = 0;

// One retry cadence for every failure: the backoff the socket's onclose
// uses, so a closed ticket endpoint reconnects on the same schedule.
function retryLater(): void {
  if (retryTimer) return;
  const delay = Math.min(15_000, 500 * 2 ** attempts);
  attempts += 1;
  retryTimer = setTimeout(() => {
    retryTimer = null;
    if (socket != null) return; // a newer connect already succeeded
    connect();
  }, delay);
}

// Personal channel only (chat and notification pings) — for routes with no
// space context, like messages. Every socket carries the personal channel
// server-side; this just opens one without a space subscription.
export function watchUser(): void {
  // A space socket already rides the personal channel server-side, so only
  // connect a dedicated one when no socket exists (space-less views like
  // settings or messages). Tearing down the space socket here used to leave
  // the first view of a page load deaf to journal pings and player frames.
  if (socket?.readyState === WebSocket.OPEN || retryTimer) return;
  userOnly = true;
  connect();
}

export function watchSpace(id: string): void {
  userOnly = false;
  if (spaceId === id && (socket?.readyState === WebSocket.OPEN || retryTimer)) return;
  disconnect();
  spaceId = id;
  connect();
}

export function disconnect(): void {
  spaceId = '';
  userOnly = false;
  if (retryTimer) {
    clearTimeout(retryTimer);
    retryTimer = null;
  }
  if (socket) {
    socket.onclose = null;
    socket.close();
    socket = null;
  }
}

// The space the current socket is subscribed to ('' when none). Data-carrying
// frames (player updates) are scoped to it, so consumers filter by this.
export function watchedSpace(): string {
  return spaceId;
}

// One-time ticket so the session token never rides in the URL (logs, history);
// the token param is the 404-only fallback — other failures stay closed, retry.
async function connect(): Promise<void> {
  if ((!spaceId && !userOnly) || !getToken()) return;
  const proto = location.protocol === 'https:' ? 'wss' : 'ws';
  let query = '';
  try {
    const res = await fetch('/api/v1/ws-ticket', {
      method: 'POST',
      headers: { Authorization: `Bearer ${getToken()}`, 'Content-Type': 'application/json' },
      body: JSON.stringify({ calls: false }), // voice and video are tray-only
    });
    if (res.ok) {
      const body = (await res.json()) as { ticket?: string };
      if (body.ticket) query = `ticket=${encodeURIComponent(body.ticket)}`;
    } else if (res.status === 404) {
      query = `token=${encodeURIComponent(getToken())}`;
    }
  } catch {
    // ticketing unreachable — stay closed; the retry below reconnects
  }
  if (query === '') {
    retryLater();
    return;
  }
  const space = spaceId ? `&space=${encodeURIComponent(spaceId)}` : '';
  const url = `${proto}://${location.host}/api/v1/events?${query}${space}`;
  socket = new WebSocket(url);
  socket.onmessage = (event) => {
    try {
      const message = JSON.parse(event.data as string) as {
        space?: string;
        chat?: boolean;
        notif?: boolean;
        player?: unknown;
        playlists?: unknown;
        call?: unknown;
      };
      if (message.chat) emit('chat');
      if (message.notif) emit('notif');
      if (message.space === spaceId && spaceId) emit('refresh');
      // Data-carrying audio transport update: the frame only exists on a
      // space-scoped socket, so it is always for the viewed space. The bar
      // applies it verbatim.
      if (message.player != null) {
        emit('player', message.player);
      }
      // Playlist edits ping the space: open library tabs refetch their lists.
      if (message.playlists != null) {
        emit('playlists');
      }
      // Call signaling envelopes are ignored here: voice/video is a
      // tray-only feature, and replying at all would ring-side effects.
    } catch {
      /* ignore malformed frames */
    }
  };
  socket.onopen = () => {
    attempts = 0;
  };
  socket.onclose = () => {
    socket = null;
    if ((!spaceId && !userOnly) || !getToken()) return;
    retryLater();
  };
}
