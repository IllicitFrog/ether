// Typed client core for the etherd REST API: the fetch wrapper, auth token
// storage, error type and download plumbing. Domain modules (./auth, ./nodes,
// …) build on req(); the barrel index.ts merges them back into `api`.

import { emit } from '../state';

const TOKEN_KEY = 'ether.token';
const USER_KEY = 'ether.user';

export class ApiError extends Error {
  constructor(
    readonly status: number,
    readonly title: string,
    readonly detail: string,
  ) {
    super(detail || title);
  }
}

export function getToken(): string {
  return localStorage.getItem(TOKEN_KEY) ?? '';
}

export function setAuth(token: string, user: unknown): void {
  localStorage.setItem(TOKEN_KEY, token);
  localStorage.setItem(USER_KEY, JSON.stringify(user));
}

export function clearAuth(): void {
  localStorage.removeItem(TOKEN_KEY);
  localStorage.removeItem(USER_KEY);
}

export function asObj(value: unknown): Record<string, unknown> {
  return value && typeof value === 'object' ? (value as Record<string, unknown>) : {};
}
export const asArr = (value: unknown): unknown[] => (Array.isArray(value) ? value : []);

// Active-space context for the federation space proxy: requests while a
// space is open carry its id, so node/chunk routes can be routed to a
// federated origin (the gate ignores the header for local spaces).
let spaceContext = '';
export function setSpaceContext(spaceId: string): void {
  spaceContext = spaceId;
}

export async function req(
  method: string,
  path: string,
  body?: unknown,
  opts: { raw?: BodyInit; headers?: Record<string, string>; stream?: boolean } = {},
): Promise<unknown> {
  const headers: Record<string, string> = { ...opts.headers };
  const token = getToken();
  if (token) headers.Authorization = `Bearer ${token}`;
  if (spaceContext && path.startsWith('/api/v1/')) headers['X-Ether-Space'] = spaceContext;
  let payload: BodyInit | undefined;
  if (opts.raw) {
    headers['Content-Type'] ??= 'application/octet-stream';
    payload = opts.raw;
  } else if (body !== undefined) {
    headers['Content-Type'] = 'application/json';
    payload = JSON.stringify(body);
  }
  const res = await fetch(path, { method, headers, body: payload });
  if (res.status === 401 && token) {
    clearAuth();
    emit('auth-expired');
  }
  if (!res.ok) {
    let title = res.statusText;
    let detail = '';
    try {
      const problem = asObj(await res.json());
      title = typeof problem.title === 'string' ? problem.title : title;
      detail = typeof problem.detail === 'string' ? problem.detail : '';
    } catch {
      /* non-JSON error body */
    }
    throw new ApiError(res.status, title, detail);
  }
  // Streaming callers pipe the body themselves (e.g. into a save-file
  // writable) — the Response must come back unread.
  if (opts.stream) return res;
  if (res.status === 204) return null;
  const type = res.headers.get('Content-Type') ?? '';
  return type.includes('json') ? res.json() : res.blob();
}

// Internal /api/ media paths carry the token in the query (<img> tags
// cannot send headers), and the open space's id so the federation proxy can
// route them; external links pass through untouched.
export function mediaSrc(url: string): string {
  if (!url) return '';
  if (!url.startsWith('/api/')) return url;
  const sep = url.includes('?') ? '&' : '?';
  let out = `${url}${sep}token=${encodeURIComponent(getToken())}`;
  if (spaceContext) out += `&space=${encodeURIComponent(spaceContext)}`;
  return out;
}

// Only http(s) may become an href: javascript:/data: URLs are inert under
// the CSP, but never let untrusted strings near an anchor anyway.
export function safeUrl(url: string): string {
  return /^https?:\/\//i.test(url) ? url : '#';
}

// Minimal File System Access API surface: showSaveFilePicker is the Save-As
// dialog (xdg-desktop-portal on Linux desktops) and is not in lib.dom yet.
interface save_file_handle {
  createWritable: () => Promise<WritableStream<Uint8Array>>;
}
type save_file_picker = (options?: { suggestedName?: string }) => Promise<save_file_handle>;

function anchor_download(name: string, blob: Blob): void {
  const url = URL.createObjectURL(blob);
  const anchor = document.createElement('a');
  anchor.href = url;
  anchor.download = name;
  anchor.click();
  setTimeout(() => URL.revokeObjectURL(url), 30_000);
}

// Save the bytes `start` produces where the user chooses; resolve true when
// saved, false on cancel. The dialog opens BEFORE `start` — Chromium only
// allows a picker within the click's ~5 s gesture window, and picking first
// also means a cancel fetches nothing. Anchor download is the fallback for
// engines without the API.
export async function saveAs(name: string, start: () => Promise<Response>): Promise<boolean> {
  const picker = (window as Window & { showSaveFilePicker?: save_file_picker })
    .showSaveFilePicker;
  if (picker) {
    let handle: save_file_handle | null = null;
    try {
      handle = await picker({ suggestedName: name });
    } catch (err) {
      if (err instanceof DOMException && err.name === 'AbortError') {
        return false; // dialog dismissed — nothing fetched, nothing saved
      }
      // Picker refused (e.g. activation already gone): anchor fallback below.
    }
    if (handle) {
      const out = await handle.createWritable();
      try {
        const res = await start();
        if (!res.body) throw new Error('Empty download');
        await res.body.pipeTo(out); // closes the file when the stream ends
      } catch (err) {
        // pipeTo aborts the file on a mid-stream failure itself; the abort
        // here covers failures before any byte moved (e.g. fetch errors).
        void out.abort(err).catch(() => {});
        throw err;
      }
      return true;
    }
  }
  anchor_download(name, await (await start()).blob());
  return true;
}

// Convenience over saveAs for bytes already in memory.
export async function saveBlob(name: string, blob: Blob): Promise<boolean> {
  return saveAs(name, () => Promise.resolve(new Response(blob)));
}
