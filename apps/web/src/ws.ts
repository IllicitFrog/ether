// /api/v1/events websocket: auto-reconnect, fans journal pings into
// 'refresh' and personal-channel pings into 'chat' / 'notif'.

import { getToken } from './api';
import { emit } from './state';

let socket: WebSocket | null = null;
let spaceId = '';
let userOnly = false;
let retryTimer: ReturnType<typeof setTimeout> | null = null;
let attempts = 0;

// Personal channel only (chat and notification pings) — for routes with no
// space context, like messages. Every socket carries the personal channel
// server-side; this just opens one without a space subscription.
export function watchUser(): void {
  userOnly = true;
  if (spaceId) {
    spaceId = '';
    disconnect();
  }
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

// Connect via a one-time ticket so the session token never rides in the
// URL (access logs, browser history). Falls back to the token param only
// if the ticket endpoint is unavailable (older server).
async function connect(): Promise<void> {
  if ((!spaceId && !userOnly) || !getToken()) return;
  const proto = location.protocol === 'https:' ? 'wss' : 'ws';
  let query = `token=${encodeURIComponent(getToken())}`;
  try {
    const res = await fetch('/api/v1/ws-ticket', {
      method: 'POST',
      headers: { Authorization: `Bearer ${getToken()}` },
    });
    if (res.ok) {
      const body = (await res.json()) as { ticket?: string };
      if (body.ticket) query = `ticket=${encodeURIComponent(body.ticket)}`;
    }
  } catch {
    // ticketing unavailable — the token fallback still connects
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
      };
      if (message.chat) emit('chat');
      if (message.notif) emit('notif');
      if (message.space === spaceId && spaceId) emit('refresh');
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
    const delay = Math.min(15_000, 500 * 2 ** attempts);
    attempts += 1;
    retryTimer = setTimeout(() => {
      retryTimer = null;
      connect();
    }, delay);
  };
}
