// /api/v1/events websocket: auto-reconnect, fans journal pings into 'refresh'.

import { getToken } from './api';
import { emit } from './state';

let socket: WebSocket | null = null;
let spaceId = '';
let retryTimer: ReturnType<typeof setTimeout> | null = null;
let attempts = 0;

export function watchSpace(id: string): void {
  if (spaceId === id && (socket?.readyState === WebSocket.OPEN || retryTimer)) return;
  disconnect();
  spaceId = id;
  connect();
}

export function disconnect(): void {
  spaceId = '';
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
  if (!spaceId || !getToken()) return;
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
  const url = `${proto}://${location.host}/api/v1/events?${query}&space=${encodeURIComponent(spaceId)}`;
  socket = new WebSocket(url);
  socket.onmessage = (event) => {
    try {
      const message = JSON.parse(event.data as string) as { space?: string };
      if (message.space === spaceId) emit('refresh');
    } catch {
      /* ignore malformed frames */
    }
  };
  socket.onopen = () => {
    attempts = 0;
  };
  socket.onclose = () => {
    socket = null;
    if (!spaceId || !getToken()) return;
    const delay = Math.min(15_000, 500 * 2 ** attempts);
    attempts += 1;
    retryTimer = setTimeout(() => {
      retryTimer = null;
      connect();
    }, delay);
  };
}
