// Presence reporter: the app tells the server whether the user is online
// (interacting with a visible view) or away (idle or the view hidden). The
// tray's webview runs this same module, so the tray reports presence too —
// hidden and idle after five minutes, visible and active back to online.
// Reports POST /api/v1/presence; the server's override wins over the derived
// session-activity ladder while fresh (online heartbeats: ~60 s; away
// heartbeats: ~10 min).

import { api, getToken } from './api';
import { on } from './state';

const IDLE_MS = 5 * 60 * 1000; // no input for this long → away
const ONLINE_REFRESH_MS = 60 * 1000;
const AWAY_REFRESH_MS = 10 * 60 * 1000;
const POLL_MS = 30 * 1000;

let lastActivity = Date.now();
let reported: '' | 'online' | 'away' = '';
let lastReport = 0;
let timer: number | undefined;
let offActivity: (() => void) | undefined;
let offAuthOk: (() => void) | undefined;
let offAuthExpired: (() => void) | undefined;

function desired(): '' | 'online' | 'away' {
  if (getToken() === '') return '';
  return document.visibilityState === 'visible' && Date.now() - lastActivity < IDLE_MS
    ? 'online'
    : 'away';
}

async function tick(): Promise<void> {
  const want = desired();
  const now = Date.now();
  const refreshAfter = want === 'online' ? ONLINE_REFRESH_MS : AWAY_REFRESH_MS;
  if (want === '' || (want === reported && now - lastReport < refreshAfter)) return;
  try {
    await api.setPresence(want);
    reported = want;
    lastReport = now;
  } catch {
    /* offline or server restart: the next tick retries */
  }
}

function start(): void {
  if (timer != null) return;
  lastActivity = Date.now();
  reported = '';
  const touch = (): void => {
    lastActivity = Date.now();
  };
  document.addEventListener('pointermove', touch, { capture: true, passive: true });
  document.addEventListener('pointerdown', touch, { capture: true, passive: true });
  document.addEventListener('keydown', touch, { capture: true, passive: true });
  document.addEventListener('visibilitychange', touch, { capture: true });
  offActivity = (): void => {
    document.removeEventListener('pointermove', touch, { capture: true });
    document.removeEventListener('pointerdown', touch, { capture: true });
    document.removeEventListener('keydown', touch, { capture: true });
    document.removeEventListener('visibilitychange', touch, { capture: true });
  };
  timer = window.setInterval(() => void tick(), POLL_MS);
  void tick();
}

function stop(): void {
  if (timer != null) window.clearInterval(timer);
  timer = undefined;
  offActivity?.();
  offActivity = undefined;
  reported = '';
}

export function initPresence(): void {
  offAuthOk?.();
  offAuthExpired?.();
  offAuthOk = on('auth-ok', start);
  offAuthExpired = on('auth-expired', stop);
  if (getToken() !== '') start();
}
