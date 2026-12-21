// Typed client for the etherd REST API. Errors surface as ApiError with the
// RFC 9457 problem title/detail the server rendered.

import { emit } from './state';

const TOKEN_KEY = 'ether.token';
const USER_KEY = 'ether.user';
const CHUNK_SIZE = 4 * 1024 * 1024;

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

export interface UserAccount {
  id: string;
  username: string;
  email: string;
  role: string;
  must_change_password?: boolean;
}

export function clearAuth(): void {
  localStorage.removeItem(TOKEN_KEY);
  localStorage.removeItem(USER_KEY);
}

function asObj(value: unknown): Record<string, unknown> {
  return value && typeof value === 'object' ? (value as Record<string, unknown>) : {};
}
const asArr = (value: unknown): unknown[] => (Array.isArray(value) ? value : []);

async function req(
  method: string,
  path: string,
  body?: unknown,
  opts: { raw?: BodyInit; headers?: Record<string, string>; stream?: boolean } = {},
): Promise<unknown> {
  const headers: Record<string, string> = { ...opts.headers };
  const token = getToken();
  if (token) headers.Authorization = `Bearer ${token}`;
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

// ---- shapes -----------------------------------------------------------------

export interface NodeInfo {
  id: string;
  space_id: string;
  name: string;
  is_dir: boolean;
  size: number;
  trashed: boolean;
  parent_id: string | null;
  current_version_id: string | null;
  created_at: string | null;
  // EXIF joined onto listings requested with include=media (photos only).
  media?: NodeMedia | null;
  // Trash listings only: days until auto-purge (absent when retention is off).
  trash_days_left?: number | null;
  // Universal trash listing only: which space the item came from.
  space_name?: string | null;
}

export interface NodeMedia {
  taken_at: string;
  lat: number | null;
  lon: number | null;
  make: string;
  model: string;
  width: number;
  height: number;
}

export interface SpaceInfo {
  id: string;
  name: string;
  kind: string;
  retention_versions: number;
  seq: number;
  created_at: string;
  notify: boolean;
  // Groups the space is shared to: the sidebar files it under these instead
  // of the owner's own Spaces list.
  groups: string[];
}

export interface CalendarEvent {
  id: string;
  title: string;
  description: string;
  starts_at: string;
  ends_at: string | null;
  all_day: boolean;
  author: string;
  created_at: string;
  can_delete: boolean;
}

export interface CalendarPollOption {
  id: string;
  date: string;
  voters: string[];
}

export interface CalendarPoll {
  id: string;
  question: string;
  author: string;
  created_at: string;
  closed: boolean;
  can_delete: boolean;
  options: CalendarPollOption[];
}

export interface NutritionRow {
  label: string;
  value: string;
}

export interface Recipe {
  id: string;
  book_ids: string[];
  title: string;
  description: string;
  ingredients: string[];
  steps: string[];
  tags: string[];
  servings: string;
  prep_minutes: number | null;
  cook_minutes: number | null;
  source_url: string;
  // Slideshow pictures; the first one is the thumbnail everywhere.
  image_urls: string[];
  nutrition: NutritionRow[];
  author: string;
  created_at: string;
  can_delete: boolean;
  can_edit: boolean;
}

export interface LinkedAccount {
  id: string;
  username: string;
  domain: string;
  handle: string;
  presence: string;
}

export interface Contact {
  id: string;
  name: string;
  organization: string;
  emails: string[];
  phones: string[];
  address: string;
  birthday: string;
  notes: string;
  linked: LinkedAccount | null;
  author: string;
  created_at: string;
  can_edit: boolean;
  can_delete: boolean;
}

export interface ContactInput {
  name: string;
  organization: string;
  emails: string[];
  phones: string[];
  address: string;
  birthday: string;
  notes: string;
  linked_user_id?: string | null;
}

export interface RecipeBook {
  id: string;
  name: string;
  recipes: number;
}

export interface RecipeTag {
  tag: string;
  recipes: number;
}

// Internal /api/ image paths need the session token as a query parameter
// (<img> tags cannot send headers); external links pass through untouched.
export function mediaSrc(url: string): string {
  if (!url) return '';
  if (!url.startsWith('/api/')) return url;
  const sep = url.includes('?') ? '&' : '?';
  return `${url}${sep}token=${encodeURIComponent(getToken())}`;
}

// Thumbnail variant of an internal recipe image URL: the card grid and the
// picture manager must not pull multi-megabyte originals per tile. External
// links pass through (the browser fetches them directly).
export function recipeThumbSrc(url: string, size: 256 | 1024): string {
  if (!/^\/api\/v1\/spaces\/[^/]+\/recipe-images\/[0-9a-f-]{36}$/.test(url)) return mediaSrc(url);
  return mediaSrc(`${url}/thumb?size=${size}`);
}

// Only http(s) may become an href: javascript:/data: URLs are inert under
// the CSP, but never let untrusted strings near an anchor anyway.
export function safeUrl(url: string): string {
  return /^https?:\/\//i.test(url) ? url : '#';
}

export interface ConversationMember {
  id: string;
  username: string;
  read_at: string; // '' when the member never read
  presence: '' | 'online' | 'away';
}

export interface Conversation {
  id: string;
  kind: 'dm' | 'group';
  title: string;
  last_at: string;
  unread: number;
  /** Membership changed after the last era write; a key holder must rotate. */
  keys_stale: boolean;
  members: ConversationMember[];
}

export interface ChatMessage {
  id: string;
  sender_id: string;
  sender_username: string;
  body: string; // opaque ciphertext
  iv: string;
  created_at: string;
  key_generation: number; // key era the body is sealed under
}

export interface ChatIdentityRow {
  public_key: string;
  blob: string;
  iv: string;
}

export interface MemberKeyRow {
  user_id: string;
  username: string;
  public_key: string;
}

export interface RecipeImportReport {
  format: string;
  imported: number;
  images: number;
  skipped: string[];
  failed: Array<{ title: string; error: string }>;
}

export interface KeyBagRow {
  user_id: string;
  wrapped_by: string;
  wrapped_by_key: string; // wrapper's public key — unwrap needs it even after they leave
  blob: string;
  iv: string;
  generation: number; // key era the wrap belongs to
}

export interface BlockEntry {
  user_id: string;
  username: string;
  created_at: string;
}

export interface VaultMeta {
  id: string;
  name: string;
  kdf: string;
  salt: string;
  iterations: number;
  check_blob: string;
  recovery_salt: string;
  recovery_blob: string;
  created_at: string;
  updated_at: string;
}

export interface VaultItemRow {
  id: string;
  blob: string;
  iv: string;
  updated_at: string;
  /** Sealed folder name columns live on vault folders; '' when unfiled. */
  folder_id: string;
}

export interface VaultFolderRow {
  id: string;
  name_blob: string;
  name_iv: string;
  position: number;
}

export interface NotificationRow {
  id: string;
  kind: string;
  title: string;
  body: string;
  link: string;
  unread: boolean;
  created_at: string;
}

export interface BoardPost {
  id: string;
  parent_id: string | null;
  author: string;
  title: string;
  body: string;
  cover_node_id: string | null;
  created_at: string;
  edited_at: string | null;
  pinned_at: string | null;
  category_id: string | null;
  locked_at: string | null;
  can_delete: boolean;
  can_edit: boolean;
  can_pin: boolean;
  can_lock: boolean;
  can_move: boolean;
}

// Two-level board category: parent_id null = top level. thread_count covers
// threads filed directly into it.
export interface BoardCategory {
  id: string;
  parent_id: string | null;
  name: string;
  position: number;
  thread_count: number;
}

export interface DeletedSpaceRow {
  id: string;
  name: string;
  kind: string;
  deleted_at: string;
  days_left: number;
}

// Server-built DocsAPI config for the office editor. token is the HS256
// browser JWT over config (payload claim embeds it) when the server has an
// [office].jwt_secret; absent when the editor runs with JWT checks disabled.
export interface OfficeEditorConfig {
  urlsrc: string;
  wopi_url: string;
  config: Record<string, unknown>;
  token?: string;
}

export interface ShareInfo {
  id: string;
  node_id: string;
  perms: string;
  has_password: boolean;
  expires_at: string | null;
  created_at?: string;
  link_token?: string;
}

function nodeMedia(value: unknown): NodeMedia | null {
  if (value == null) return null;
  const o = asObj(value);
  return {
    taken_at: String(o.taken_at ?? ''),
    lat: typeof o.lat === 'number' ? o.lat : null,
    lon: typeof o.lon === 'number' ? o.lon : null,
    make: String(o.make ?? ''),
    model: String(o.model ?? ''),
    width: Number(o.width ?? 0),
    height: Number(o.height ?? 0),
  };
}

function node(value: unknown): NodeInfo {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    space_id: String(o.space_id ?? ''),
    name: String(o.name ?? ''),
    is_dir: o.is_dir === true,
    size: Number(o.size ?? 0),
    trashed: o.trashed === true,
    parent_id: o.parent_id == null ? null : String(o.parent_id),
    current_version_id:
      o.current_version_id == null ? null : String(o.current_version_id),
    created_at: o.created_at == null ? null : String(o.created_at),
    media: nodeMedia(o.media),
    trash_days_left: typeof o.trash_days_left === 'number' ? o.trash_days_left : null,
    space_name: o.space_name == null ? null : String(o.space_name),
  };
}

function share(value: unknown): ShareInfo {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    node_id: String(o.node_id ?? ''),
    perms: String(o.perms ?? 'read'),
    has_password: o.has_password === true,
    expires_at: o.expires_at == null ? null : String(o.expires_at),
    created_at: o.created_at == null ? undefined : String(o.created_at),
    link_token: o.link_token == null ? undefined : String(o.link_token),
  };
}

export interface SharedEntry {
  grant_id: string;
  group_name: string | null;
  space_id: string;
  space_name: string;
  space_kind: string;
  node_id: string | null;
  node_name: string;
  is_dir: boolean;
  size: number;
  role: 'viewer' | 'editor';
  owner_username: string;
  notify: boolean;
}

export interface GrantInfo {
  id: string;
  space_id: string;
  node_id: string | null;
  principal_type: 'user' | 'group';
  principal_id: string;
  principal_name: string;
  role: 'viewer' | 'editor';
  granted_by: string; // sharer — a member re-sharing can revoke their own
  created_at: string;
}

export interface GroupInfo {
  id: string;
  name: string;
  owned: boolean;
  members: number;
  owner: string;
  created_at: string;
}

function sharedEntry(value: unknown): SharedEntry {
  const o = asObj(value);
  return {
    grant_id: String(o.grant_id ?? ''),
    group_name: o.group_name == null || o.group_name === '' ? null : String(o.group_name),
    space_id: String(o.space_id ?? ''),
    space_name: String(o.space_name ?? ''),
    space_kind: String(o.space_kind ?? 'files'),
    node_id: o.node_id == null || o.node_id === '' ? null : String(o.node_id),
    node_name: String(o.node_name ?? ''),
    is_dir: o.is_dir === true,
    size: Number(o.size ?? 0),
    role: o.role === 'editor' ? 'editor' : 'viewer',
    owner_username: String(o.owner_username ?? o.owner_email ?? ''),
    notify: o.notify === true,
  };
}

function grant(value: unknown): GrantInfo {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    space_id: String(o.space_id ?? ''),
    node_id: o.node_id == null || o.node_id === '' ? null : String(o.node_id),
    principal_type: o.principal_type === 'group' ? 'group' : 'user',
    principal_id: String(o.principal_id ?? ''),
    principal_name: String(o.principal_name ?? ''),
    role: o.role === 'editor' ? 'editor' : 'viewer',
    granted_by: String(o.granted_by ?? ''),
    created_at: String(o.created_at ?? ''),
  };
}

function group(value: unknown): GroupInfo {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    name: String(o.name ?? ''),
    owned: o.owned === true,
    members: Number(o.members ?? 0),
    owner: String(o.owner ?? ''),
    created_at: String(o.created_at ?? ''),
  };
}

const nodeList = (value: unknown): NodeInfo[] => asArr(value).map(node);
const space = (value: unknown): SpaceInfo => {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    name: String(o.name ?? ''),
    kind: String(o.kind ?? 'files'),
    retention_versions: Number(o.retention_versions ?? 0),
    seq: Number(o.seq ?? 0),
    created_at: String(o.created_at ?? ''),
    notify: o.notify === true,
    groups: asArr(o.groups ?? []).map((g) => String(g)),
  };
};

function calendarEvent(value: unknown): CalendarEvent {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    title: String(o.title ?? ''),
    description: String(o.description ?? ''),
    starts_at: String(o.starts_at ?? ''),
    ends_at: o.ends_at == null || o.ends_at === '' ? null : String(o.ends_at),
    all_day: o.all_day === true,
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    can_delete: Boolean(o.can_delete),
  };
}

function linkedAccount(o: Record<string, unknown>): LinkedAccount {
  return {
    id: String(o.id ?? ''),
    username: String(o.username ?? ''),
    domain: String(o.domain ?? ''),
    handle: String(o.handle ?? ''),
    presence: o.presence === 'online' || o.presence === 'away' ? o.presence : '',
  };
}

function contact(value: unknown): Contact {
  const o = asObj(value);
  const linked = o.linked == null || typeof o.linked !== 'object'
    ? null
    : linkedAccount(asObj(o.linked));
  return linked && linked.id !== ''
    ? { ...contactFields(o), linked }
    : { ...contactFields(o), linked: null };
}

function contactFields(o: Record<string, unknown>): Omit<Contact, 'linked'> {
  return {
    id: String(o.id ?? ''),
    name: String(o.name ?? ''),
    organization: String(o.organization ?? ''),
    emails: asArr(o.emails).map((e) => String(e ?? '')),
    phones: asArr(o.phones).map((p) => String(p ?? '')),
    address: String(o.address ?? ''),
    birthday: String(o.birthday ?? ''),
    notes: String(o.notes ?? ''),
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    can_edit: o.can_edit === true,
    can_delete: o.can_delete === true,
  };
}

function contactPayload(input: ContactInput): Record<string, unknown> {
  return {
    name: input.name,
    organization: input.organization,
    emails: input.emails,
    phones: input.phones,
    address: input.address,
    birthday: input.birthday,
    notes: input.notes,
    linked_user_id: input.linked_user_id ?? null,
  };
}

function recipe(value: unknown): Recipe {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    book_ids: asArr(o.book_ids).map((v) => String(v ?? '')),
    title: String(o.title ?? ''),
    description: String(o.description ?? ''),
    ingredients: asArr(o.ingredients).map((v) => String(v ?? '')),
    steps: asArr(o.steps).map((v) => String(v ?? '')),
    tags: asArr(o.tags).map((v) => String(v ?? '')),
    servings: String(o.servings ?? ''),
    prep_minutes: typeof o.prep_minutes === 'number' ? o.prep_minutes : null,
    cook_minutes: typeof o.cook_minutes === 'number' ? o.cook_minutes : null,
    source_url: String(o.source_url ?? ''),
    image_urls: asArr(o.image_urls).map((v) => String(v ?? '')),
    nutrition: asArr(o.nutrition).map((v) => {
      const row = asObj(v);
      return { label: String(row.label ?? ''), value: String(row.value ?? '') };
    }),
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    can_delete: Boolean(o.can_delete),
    can_edit: Boolean(o.can_edit),
  };
}

function recipePayload(input: Partial<Recipe> & { title: string }): Record<string, unknown> {
  return {
    title: input.title,
    ...(input.book_ids ? { book_ids: input.book_ids } : {}),
    ...(input.description ? { description: input.description } : {}),
    ...(input.ingredients && input.ingredients.length > 0 ? { ingredients: input.ingredients } : {}),
    ...(input.steps && input.steps.length > 0 ? { steps: input.steps } : {}),
    ...(input.tags && input.tags.length > 0
      ? { tags: input.tags.map((t) => t.toLowerCase().trim()).filter(Boolean) } : {}),
    ...(input.servings ? { servings: input.servings } : {}),
    ...(input.prep_minutes != null ? { prep_minutes: input.prep_minutes } : {}),
    ...(input.cook_minutes != null ? { cook_minutes: input.cook_minutes } : {}),
    ...(input.source_url !== undefined ? { source_url: input.source_url } : {}),
    ...(input.image_urls !== undefined ? { image_urls: input.image_urls } : {}),
    ...(input.nutrition !== undefined ? { nutrition: input.nutrition } : {}),
  };
}

function calendarPoll(value: unknown): CalendarPoll {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    question: String(o.question ?? ''),
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    closed: o.closed === true,
    can_delete: Boolean(o.can_delete),
    options: asArr(o.options).map((v) => {
      const opt = asObj(v);
      return {
        id: String(opt.id ?? ''),
        date: String(opt.date ?? ''),
        voters: asArr(opt.voters).map((x) => String(x ?? '')),
      };
    }),
  };
}

export interface NoteLine {
  t: string;
  a: string; // the line's author — lines keep whoever wrote them
}

export interface Note {
  id: string;
  author: string; // who created the card — never changes
  title: string;
  lines: NoteLine[];
  created_at: string;
  updated_at: string;
  edited_by: string | null; // last hand on the card, when any
  pinned: boolean;
  can_delete: boolean;
  can_edit: boolean;
  can_pin: boolean;
}

function note(value: unknown): Note {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    author: String(o.author ?? ''),
    title: String(o.title ?? ''),
    lines: asArr(o.lines ?? []).map((v) => {
      const line = asObj(v);
      return { t: String(line.t ?? ''), a: String(line.a ?? '') };
    }),
    created_at: String(o.created_at ?? ''),
    updated_at: String(o.updated_at ?? ''),
    edited_by: o.edited_by == null || o.edited_by === '' ? null : String(o.edited_by),
    pinned: Boolean(o.pinned),
    can_delete: Boolean(o.can_delete),
    can_edit: Boolean(o.can_edit),
    can_pin: Boolean(o.can_pin),
  };
}

export interface FeedInfo {
  id: string;
  url: string;
  title: string;
  last_error: string;
  last_fetched_at: string; // '' until the first fetch attempt
  can_edit: boolean;
}

export interface FeedItem {
  id: string;
  feed_id: string;
  feed_title: string;
  title: string;
  link: string;
  author: string;
  summary: string; // raw feed HTML — sanitize at render
  published_at: string;
  read: boolean;
}

function feedInfo(value: unknown): FeedInfo {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    url: String(o.url ?? ''),
    title: String(o.title ?? ''),
    last_error: String(o.last_error ?? ''),
    last_fetched_at: String(o.last_fetched_at ?? ''),
    can_edit: o.can_edit === true,
  };
}

function feedItem(value: unknown): FeedItem {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    feed_id: String(o.feed_id ?? ''),
    feed_title: String(o.feed_title ?? ''),
    title: String(o.title ?? ''),
    link: String(o.link ?? ''),
    author: String(o.author ?? ''),
    summary: String(o.summary ?? ''),
    published_at: String(o.published_at ?? ''),
    read: o.read === true,
  };
}

// ---- audio -------------------------------------------------------------------------------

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
}

export interface MbRelease {
  id: string;
  title: string;
  artist: string;
  date: string;
  has_cover: boolean;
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

function boardPost(value: unknown): BoardPost {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    parent_id: o.parent_id == null ? null : String(o.parent_id),
    author: String(o.author ?? ''),
    title: String(o.title ?? ''),
    body: String(o.body ?? ''),
    cover_node_id: o.cover_node_id == null || o.cover_node_id === '' ? null : String(o.cover_node_id),
    created_at: String(o.created_at ?? ''),
    edited_at: o.edited_at == null || o.edited_at === '' ? null : String(o.edited_at),
    pinned_at: o.pinned_at == null || o.pinned_at === '' ? null : String(o.pinned_at),
    category_id: o.category_id == null || o.category_id === '' ? null : String(o.category_id),
    locked_at: o.locked_at == null || o.locked_at === '' ? null : String(o.locked_at),
    can_delete: Boolean(o.can_delete),
    can_edit: Boolean(o.can_edit),
    can_pin: Boolean(o.can_pin),
    can_lock: Boolean(o.can_lock),
    can_move: Boolean(o.can_move),
  };
}

function boardCategory(value: unknown): BoardCategory {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    parent_id: o.parent_id == null ? null : String(o.parent_id),
    name: String(o.name ?? ''),
    position: Number(o.position ?? 0),
    thread_count: Number(o.thread_count ?? 0),
  };
}

// ---- auth -------------------------------------------------------------------

export const api = {
  async register(username: string, email: string, password: string) {
    const body: Record<string, unknown> = { username, password };
    if (email !== '') body.email = email;
    return asObj(await req('POST', '/api/v1/auth/register', body));
  },
  async login(username: string, password: string): Promise<{ token: string; user: unknown }> {
    const out = asObj(await req('POST', '/api/v1/auth/login', { username, password }));
    return { token: String(out.token ?? ''), user: out.user };
  },
  async me(): Promise<UserAccount> {
    const o = asObj(await req('GET', '/api/v1/me'));
    return {
      id: String(o.id),
      username: String(o.username),
      email: String(o.email ?? ''),
      role: String(o.role),
      must_change_password: Boolean(o.must_change_password),
    };
  },
  async adminGet<T>(path: string): Promise<T> {
    return (await req('GET', path)) as T;
  },
  async adminPost<T>(path: string, body: Record<string, unknown>): Promise<T> {
    return (await req('POST', path, body)) as T;
  },
  async adminPatch<T>(path: string, body: Record<string, unknown>): Promise<T> {
    return (await req('PATCH', path, body)) as T;
  },
  async adminDelete(path: string): Promise<void> {
    await req('DELETE', path);
  },
  // Active accounts on this server (sharing, group and chat pickers): id,
  // name and the admin-only email.
  async listUsers(): Promise<Array<{ id: string; username: string; email?: string }>> {
    return (await req('GET', '/api/v1/users')) as Array<{
      id: string;
      username: string;
      email?: string;
    }>;
  },

  async logout(): Promise<void> {
    await req('POST', '/api/v1/auth/logout');
  },
  async changePassword(current: string, next: string): Promise<void> {
    await req('POST', '/api/v1/auth/password', { current, next });
  },

  // ---- spaces ------------------------------------------------------------------
  async createSpace(name: string, kind = 'files'): Promise<SpaceInfo> {
    return space(await req('POST', '/api/v1/spaces', { name, kind }));
  },
  async reorderSpaces(ids: string[]): Promise<SpaceInfo[]> {
    return asArr(await req('PUT', '/api/v1/spaces/order', { ids })).map(space);
  },
  async renameSpace(id: string, name: string): Promise<SpaceInfo> {
    return space(await req('PATCH', `/api/v1/spaces/${id}`, { name }));
  },
  async deleteSpace(id: string, purge = false): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${id}${purge ? '?purge=1' : ''}`);
  },
  async restoreSpace(id: string): Promise<void> {
    await req('POST', `/api/v1/spaces/${id}/restore`);
  },
  async deletedSpaces(): Promise<DeletedSpaceRow[]> {
    return asArr(await req('GET', '/api/v1/deleted-spaces')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        name: String(o.name ?? ''),
        kind: String(o.kind ?? ''),
        deleted_at: String(o.deleted_at ?? ''),
        days_left: Number(o.days_left ?? 0),
      };
    });
  },
  // `version` rides along as a cache-buster: thumbs serve with a 24h
  // Cache-Control, so a new version must change the URL to be seen at once.
  thumbUrl(nodeId: string, token: string, size: 256 | 1024 = 256, version?: string | null): string {
    const base = `/api/v1/nodes/${nodeId}/thumb?size=${size}&token=${encodeURIComponent(token)}`;
    return version ? `${base}&v=${encodeURIComponent(version)}` : base;
  },
  async listPosts(spaceId: string): Promise<BoardPost[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/posts`)).map(boardPost);
  },
  async createPost(
    spaceId: string,
    body: string,
    opts: { parentId?: string; title?: string; coverNodeId?: string; categoryId?: string } = {},
  ): Promise<BoardPost> {
    return boardPost(
      await req('POST', `/api/v1/spaces/${spaceId}/posts`, {
        body,
        title: opts.title ?? '',
        ...(opts.parentId ? { parent_id: opts.parentId } : {}),
        ...(opts.coverNodeId ? { cover_node_id: opts.coverNodeId } : {}),
        ...(opts.categoryId ? { category_id: opts.categoryId } : {}),
      }),
    );
  },
  async editPost(spaceId: string, postId: string, body: string): Promise<BoardPost> {
    return boardPost(await req('PATCH', `/api/v1/spaces/${spaceId}/posts/${postId}`, { body }));
  },
  async deletePost(spaceId: string, postId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/posts/${postId}`);
  },
  // The board owner pins threads; pinned threads float to the top.
  async pinPost(spaceId: string, postId: string, pinned: boolean): Promise<BoardPost> {
    return boardPost(await req('POST', `/api/v1/spaces/${spaceId}/posts/${postId}/pin`, { pinned }));
  },
  // ---- notes spaces ------------------------------------------------------------
  async listNotes(spaceId: string): Promise<Note[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/notes`)).map(note);
  },
  async createNote(spaceId: string, title: string, body: string): Promise<Note> {
    return note(await req('POST', `/api/v1/spaces/${spaceId}/notes`, { title, body }));
  },
  async updateNote(spaceId: string, noteId: string, title: string, body: string): Promise<Note> {
    return note(await req('PATCH', `/api/v1/spaces/${spaceId}/notes/${noteId}`, { title, body }));
  },
  async deleteNote(spaceId: string, noteId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/notes/${noteId}`);
  },
  // The space's owner pins note cards; pinned cards float to the top.
  async pinNote(spaceId: string, noteId: string, pinned: boolean): Promise<Note> {
    return note(await req('POST', `/api/v1/spaces/${spaceId}/notes/${noteId}/pin`, { pinned }));
  },

  // ---- audio spaces ------------------------------------------------------------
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
        };
      });
    }
    return results;
  },
  async musicbrainzApply(
    spaceId: string,
    nodeId: string,
    body: {
      fields: { title?: string; artist?: string; album?: string; album_artist?: string;
        track_no?: number; year?: number };
      release_id?: string;
      cover?: boolean;
      duration_ms?: number;
    },
  ): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/audio/${nodeId}/musicbrainz-apply`, body);
  },

  // ---- rss spaces ------------------------------------------------------------
  // The listing carries the space-level can_edit so the add form can show
  // with zero feeds.
  async listFeeds(spaceId: string): Promise<{ feeds: FeedInfo[]; can_edit: boolean }> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/feeds`));
    return {
      feeds: asArr(o.feeds ?? []).map(feedInfo),
      can_edit: o.can_edit === true,
    };
  },
  async addFeed(spaceId: string, url: string): Promise<FeedInfo> {
    return feedInfo(await req('POST', `/api/v1/spaces/${spaceId}/feeds`, { url }));
  },
  async removeFeed(spaceId: string, feedId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/feeds/${feedId}`);
  },
  // Fetch one feed right now; failures come back as the feed's last_error.
  async refreshFeed(spaceId: string, feedId: string): Promise<FeedInfo> {
    return feedInfo(await req('POST', `/api/v1/spaces/${spaceId}/feeds/${feedId}/refresh`));
  },
  async listFeedItems(spaceId: string, before = ''): Promise<FeedItem[]> {
    const query = before ? `?before=${encodeURIComponent(before)}` : '';
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/feed-items${query}`)).map(feedItem);
  },
  async markFeedItemRead(spaceId: string, itemId: string, read: boolean): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/feed-items/${itemId}/read`, { read });
  },
  async markAllFeedItemsRead(spaceId: string): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/feeds/read-all`);
  },

  // Locking a thread freezes replies; the thread's author or the board's
  // owner may lock and unlock.
  async lockPost(spaceId: string, postId: string, locked: boolean): Promise<BoardPost> {
    return boardPost(await req('POST', `/api/v1/spaces/${spaceId}/posts/${postId}/lock`, { locked }));
  },
  // Move a thread between categories (owner or admin); null = General.
  async setPostCategory(spaceId: string, postId: string, categoryId: string | null):
    Promise<BoardPost> {
    return boardPost(await req('POST', `/api/v1/spaces/${spaceId}/posts/${postId}/category`,
      { category_id: categoryId }));
  },
  async listCategories(spaceId: string):
    Promise<{ categories: BoardCategory[]; canManage: boolean; generalLabel: string }> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/board-categories`));
    return {
      categories: asArr(o.categories).map(boardCategory),
      canManage: Boolean(o.can_manage),
      generalLabel: String(o.general_label ?? 'General'),
    };
  },
  async createCategory(spaceId: string, name: string, parentId?: string): Promise<BoardCategory> {
    return boardCategory(await req('POST', `/api/v1/spaces/${spaceId}/board-categories`,
      parentId ? { name, parent_id: parentId } : { name }));
  },
  async renameCategory(spaceId: string, categoryId: string, name: string): Promise<BoardCategory> {
    return boardCategory(await req('PATCH', `/api/v1/spaces/${spaceId}/board-categories/${categoryId}`,
      { name }));
  },
  // The uncategorized tab is a label, not a category row: renaming it leaves
  // the threads unfiled.
  async renameGeneral(spaceId: string, name: string): Promise<string> {
    const o = asObj(await req('PATCH', `/api/v1/spaces/${spaceId}/board-general`, { name }));
    return String(o.general_label ?? name);
  },
  async deleteCategory(spaceId: string, categoryId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/board-categories/${categoryId}`);
  },
  async listEvents(spaceId: string): Promise<CalendarEvent[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/calendar/events`)).map(calendarEvent);
  },
  async createEvent(
    spaceId: string,
    ev: { title: string; starts_at: string; ends_at?: string; all_day?: boolean; description?: string },
  ): Promise<CalendarEvent> {
    return calendarEvent(await req('POST', `/api/v1/spaces/${spaceId}/calendar/events`, {
      title: ev.title,
      starts_at: ev.starts_at,
      ...(ev.ends_at ? { ends_at: ev.ends_at } : {}),
      ...(ev.all_day ? { all_day: true } : {}),
      ...(ev.description ? { description: ev.description } : {}),
    }));
  },
  async deleteEvent(spaceId: string, eventId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/calendar/events/${eventId}`);
  },
  async listPolls(spaceId: string): Promise<CalendarPoll[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/calendar/polls`)).map(calendarPoll);
  },
  async createPoll(spaceId: string, question: string, dates: string[]): Promise<CalendarPoll> {
    return calendarPoll(await req('POST', `/api/v1/spaces/${spaceId}/calendar/polls`, {
      question,
      dates,
    }));
  },
  async deletePoll(spaceId: string, pollId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/calendar/polls/${pollId}`);
  },
  async savePollVotes(spaceId: string, pollId: string, optionIds: string[]): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/calendar/polls/${pollId}/votes`, { option_ids: optionIds });
  },
  async setPollClosed(spaceId: string, pollId: string, closed: boolean): Promise<void> {
    await req('PATCH', `/api/v1/spaces/${spaceId}/calendar/polls/${pollId}`, { closed });
  },
  async listRecipes(
    spaceId: string,
    opts: { q?: string; tag?: string; book?: string } = {},
  ): Promise<Recipe[]> {
    const params = new URLSearchParams();
    if (opts.q) params.set('q', opts.q);
    if (opts.tag) params.set('tag', opts.tag);
    if (opts.book) params.set('book', opts.book);
    const suffix = params.size > 0 ? `?${params.toString()}` : '';
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/recipes${suffix}`)).map(recipe);
  },
  async createRecipe(
    spaceId: string,
    input: Partial<Recipe> & { title: string },
  ): Promise<Recipe> {
    return recipe(await req('POST', `/api/v1/spaces/${spaceId}/recipes`, recipePayload(input)));
  },
  async getRecipe(spaceId: string, recipeId: string): Promise<Recipe> {
    return recipe(await req('GET', `/api/v1/spaces/${spaceId}/recipes/${recipeId}`));
  },
  async updateRecipe(
    spaceId: string,
    recipeId: string,
    input: Partial<Recipe> & { title: string },
  ): Promise<Recipe> {
    return recipe(await req('PUT', `/api/v1/spaces/${spaceId}/recipes/${recipeId}`,
      recipePayload(input)));
  },
  async deleteRecipe(spaceId: string, recipeId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/recipes/${recipeId}`);
  },
  // Uploads picture bytes and returns the internal URL to store on the recipe.
  async uploadRecipeImage(spaceId: string, file: File): Promise<string> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-images`, undefined,
      { raw: file, headers: { 'Content-Type': file.type || 'application/octet-stream' } }));
    return String(o.url ?? '');
  },
  // Whole-space recipe bundles: export streams an ether-recipes zip;
  // import accepts ether, Recipya, Mealie and Tandoor exports.
  async exportRecipes(spaceId: string): Promise<Response> {
    return (await req('GET', `/api/v1/spaces/${spaceId}/recipes/export`, undefined,
      { stream: true })) as Response;
  },
  async importRecipes(spaceId: string, file: File): Promise<RecipeImportReport> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipes/import`, undefined,
      { raw: file, headers: { 'Content-Type': 'application/zip' } }));
    return {
      format: String(o.format ?? ''),
      imported: Number(o.imported ?? 0),
      images: Number(o.images ?? 0),
      skipped: asArr(o.skipped).map((t) => String(t)),
      failed: asArr(o.failed).map((f) => {
        const fo = asObj(f);
        return { title: String(fo.title ?? ''), error: String(fo.error ?? '') };
      }),
    };
  },
  async scrapeRecipe(
    spaceId: string,
    url: string,
    opts: { book_ids?: string[] } = {},
  ): Promise<Recipe> {
    return recipe(await req('POST', `/api/v1/spaces/${spaceId}/recipes/scrape`, {
      url,
      ...(opts.book_ids && opts.book_ids.length > 0 ? { book_ids: opts.book_ids } : {}),
    }));
  },
  async listRecipeBooks(spaceId: string): Promise<RecipeBook[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/recipe-books`)).map((v) => {
      const o = asObj(v);
      return { id: String(o.id ?? ''), name: String(o.name ?? ''), recipes: Number(o.recipes ?? 0) };
    });
  },
  async createRecipeBook(spaceId: string, name: string): Promise<RecipeBook> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-books`, { name }));
    return { id: String(o.id ?? ''), name: String(o.name ?? ''), recipes: Number(o.recipes ?? 0) };
  },
  async listRecipeTags(spaceId: string): Promise<RecipeTag[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/recipe-tags`)).map((v) => {
      const o = asObj(v);
      return { tag: String(o.tag ?? ''), recipes: Number(o.recipes ?? 0) };
    });
  },
  // Renaming onto an existing tag merges them; returns affected recipe count.
  async renameRecipeTag(spaceId: string, from: string, to: string): Promise<number> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-tags/rename`,
      { from, to }));
    return Number(o.renamed ?? 0);
  },
  async deleteRecipeTag(spaceId: string, tag: string): Promise<number> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-tags/delete`, { tag }));
    return Number(o.deleted ?? 0);
  },
  async deleteRecipeBook(spaceId: string, bookId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/recipe-books/${bookId}`);
  },
  // ---- contacts spaces --------------------------------------------------------

  async listContacts(spaceId: string, q = ''): Promise<Contact[]> {
    const params = new URLSearchParams();
    if (q) params.set('q', q);
    const suffix = params.toString() ? `?${params.toString()}` : '';
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/contacts${suffix}`)).map((v) =>
      contact(v));
  },
  async createContact(spaceId: string, input: ContactInput): Promise<Contact> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/contacts`, contactPayload(input)));
    return contact(asObj(o));
  },
  async updateContact(spaceId: string, contactId: string, input: ContactInput): Promise<Contact> {
    const o = asObj(
      await req('PUT', `/api/v1/spaces/${spaceId}/contacts/${contactId}`, contactPayload(input)),
    );
    return contact(asObj(o));
  },
  async deleteContact(spaceId: string, contactId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/contacts/${contactId}`);
  },
  async listConversations(): Promise<Conversation[]> {
    return asArr(await req('GET', '/api/v1/messages')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        kind: o.kind === 'group' ? 'group' : 'dm',
        title: String(o.title ?? ''),
        last_at: String(o.last_at ?? ''),
        unread: Number(o.unread ?? 0),
        keys_stale: o.keys_stale === true,
        members: asArr(o.members).map((m) => {
          const mo = asObj(m);
          return {
            id: String(mo.id ?? ''),
            username: String(mo.username ?? ''),
            read_at: String(mo.read_at ?? ''),
            presence: mo.presence === 'online' || mo.presence === 'away' ? mo.presence : '',
          };
        }),
      };
    });
  },
  async createConversation(memberIds: string[], title = ''): Promise<Conversation> {
    const o = asObj(await req('POST', '/api/v1/messages', { member_ids: memberIds, title }));
    return {
      id: String(o.id ?? ''),
      kind: o.kind === 'group' ? 'group' : 'dm',
      title: String(o.title ?? ''),
      last_at: '',
      unread: 0,
      keys_stale: false,
      members: asArr(o.members).map((m) => {
        const mo = asObj(m);
        return {
          id: String(mo.id ?? ''),
          username: String(mo.username ?? ''),
          read_at: String(mo.read_at ?? ''),
          presence: mo.presence === 'online' || mo.presence === 'away' ? mo.presence : '',
        };
      }),
    };
  },
  async listMessages(convoId: string): Promise<ChatMessage[]> {
    return asArr(await req('GET', `/api/v1/messages/${convoId}`)).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        sender_id: String(o.sender_id ?? ''),
        sender_username: String(o.sender_username ?? ''),
        body: String(o.body ?? ''),
        iv: String(o.iv ?? ''),
        created_at: String(o.created_at ?? ''),
        key_generation: Number(o.key_generation ?? 0),
      };
    });
  },
  async sendMessage(convoId: string, blob: string, iv: string, keyGeneration: number):
    Promise<ChatMessage> {
    const o = asObj(await req('POST', `/api/v1/messages/${convoId}`,
      { body: blob, iv, key_generation: keyGeneration }));
    return {
      id: String(o.id ?? ''),
      sender_id: String(o.sender_id ?? ''),
      sender_username: String(o.sender_username ?? ''),
      body: String(o.body ?? ''),
      iv: String(o.iv ?? ''),
      created_at: String(o.created_at ?? ''),
      key_generation: Number(o.key_generation ?? keyGeneration),
    };
  },
  async markConvoRead(convoId: string): Promise<void> {
    await req('POST', `/api/v1/messages/${convoId}/read`, {});
  },
  async addConversationMember(convoId: string, userId: string): Promise<void> {
    await req('POST', `/api/v1/messages/${convoId}/members`, { user_id: userId });
  },
  async leaveConversation(convoId: string): Promise<void> {
    await req('DELETE', `/api/v1/messages/${convoId}`);
  },

  // ---- chat end-to-end encryption ----------------------------------------------

  async getChatIdentity(): Promise<ChatIdentityRow | null> {
    try {
      const o = asObj(await req('GET', '/api/v1/chat/identity'));
      return {
        public_key: String(o.public_key ?? ''),
        blob: String(o.blob ?? ''),
        iv: String(o.iv ?? ''),
      };
    } catch (err) {
      if (err instanceof ApiError && err.status === 404) return null;
      throw err;
    }
  },
  async putChatIdentity(publicKey: string, blob: string, iv: string): Promise<void> {
    await req('PUT', '/api/v1/chat/identity', { public_key: publicKey, blob, iv });
  },
  async listMemberKeys(convoId: string): Promise<MemberKeyRow[]> {
    return asArr(await req('GET', `/api/v1/conversations/${convoId}/member-keys`)).map((v) => {
      const o = asObj(v);
      return {
        user_id: String(o.user_id ?? ''),
        username: String(o.username ?? ''),
        public_key: String(o.public_key ?? ''),
      };
    });
  },
  async listConversationKeys(convoId: string): Promise<KeyBagRow[]> {
    return asArr(await req('GET', `/api/v1/conversations/${convoId}/keys`)).map((v) => {
      const o = asObj(v);
      return {
        user_id: String(o.user_id ?? ''),
        wrapped_by: String(o.wrapped_by ?? ''),
        wrapped_by_key: String(o.wrapped_by_key ?? ''),
        blob: String(o.blob ?? ''),
        iv: String(o.iv ?? ''),
        generation: Number(o.generation ?? 0),
      };
    });
  },
  // Writes the bags as a new era; the server numbers it and returns it.
  // 'replace' is the hard cut on a chat-key change, 'extend' appends
  // (membership additions).
  async putConversationKeys(convoId: string,
    bags: Array<{ user_id: string; blob: string; iv: string }>,
    mode: 'replace' | 'extend' = 'replace'): Promise<number> {
    const o = asObj(await req('PUT', `/api/v1/conversations/${convoId}/keys`, { bags, mode }));
    return Number(o.generation ?? 0);
  },
  async listNotifications(): Promise<NotificationRow[]> {
    return asArr(await req('GET', '/api/v1/notifications')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        kind: String(o.kind ?? ''),
        title: String(o.title ?? ''),
        body: String(o.body ?? ''),
        link: String(o.link ?? ''),
        unread: o.unread === true,
        created_at: String(o.created_at ?? ''),
      };
    });
  },
  async unreadNotificationCount(): Promise<number> {
    const o = asObj(await req('GET', '/api/v1/notifications/unread-count'));
    return Number(o.count ?? 0);
  },
  async markNotificationsRead(): Promise<void> {
    await req('POST', '/api/v1/notifications/read', {});
  },
  async deleteNotification(id: string): Promise<void> {
    await req('DELETE', `/api/v1/notifications/${id}`);
  },
  async clearNotifications(): Promise<void> {
    await req('DELETE', '/api/v1/notifications');
  },
  async notifPrefs(): Promise<{ chat: boolean; spaces: string[] }> {
    const o = asObj(await req('GET', '/api/v1/notifications/prefs'));
    return { chat: o.chat === true, spaces: asArr(o.spaces).map((s) => String(s)) };
  },
  async setNotifPrefs(body: { chat?: boolean; spaceId?: string; enabled?: boolean }): Promise<void> {
    const payload: Record<string, unknown> = {};
    if (body.chat != null) payload.chat = body.chat;
    if (body.spaceId) {
      payload.space_id = body.spaceId;
      payload.enabled = body.enabled === true;
    }
    await req('PUT', '/api/v1/notifications/prefs', payload);
  },
  async setPresence(status: 'online' | 'away'): Promise<void> {
    await req('POST', '/api/v1/presence', { status });
  },
  async listBlocks(): Promise<BlockEntry[]> {
    return asArr(await req('GET', '/api/v1/blocks')).map((v) => {
      const o = asObj(v);
      return {
        user_id: String(o.user_id ?? ''),
        username: String(o.username ?? ''),
        created_at: String(o.created_at ?? ''),
      };
    });
  },
  async blockUser(username: string): Promise<BlockEntry> {
    const o = asObj(await req('POST', '/api/v1/blocks', { username }));
    return {
      user_id: String(o.user_id ?? ''),
      username: String(o.username ?? ''),
      created_at: String(o.created_at ?? ''),
    };
  },
  async unblockUser(userId: string): Promise<void> {
    await req('DELETE', `/api/v1/blocks/${userId}`);
  },
  async getVault(): Promise<VaultMeta | null> {
    try {
      const o = asObj(await req('GET', '/api/v1/vault'));
      return {
        id: String(o.id ?? ''),
        name: String(o.name ?? ''),
        kdf: String(o.kdf ?? 'pbkdf2-sha256'),
        salt: String(o.salt ?? ''),
        iterations: Number(o.iterations ?? 600000),
        check_blob: String(o.check_blob ?? ''),
        recovery_salt: String(o.recovery_salt ?? ''),
        recovery_blob: String(o.recovery_blob ?? ''),
        created_at: String(o.created_at ?? ''),
        updated_at: String(o.updated_at ?? ''),
      };
    } catch (err) {
      if (err instanceof ApiError && err.status === 404) return null;
      throw err;
    }
  },
  async createVault(input: {
    salt: string; iterations: number; check_blob: string;
    recovery_salt: string; recovery_blob: string;
  }): Promise<void> {
    await req('POST', '/api/v1/vault', {
      salt: input.salt, iterations: input.iterations,
      check_blob: input.check_blob,
      recovery_salt: input.recovery_salt, recovery_blob: input.recovery_blob,
    });
  },
  async listVaultItems(): Promise<VaultItemRow[]> {
    return asArr(await req('GET', '/api/v1/vault/items')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        blob: String(o.blob ?? ''),
        iv: String(o.iv ?? ''),
        updated_at: String(o.updated_at ?? ''),
        folder_id: o.folder_id == null ? '' : String(o.folder_id),
      };
    });
  },
  async addVaultItem(blob: string, iv: string, folderId = ''): Promise<VaultItemRow> {
    const body: Record<string, string> = { blob, iv };
    if (folderId !== '') body.folder_id = folderId;
    const o = asObj(await req('POST', '/api/v1/vault/items', body));
    return {
      id: String(o.id ?? ''), blob, iv, updated_at: String(o.updated_at ?? ''),
      folder_id: folderId,
    };
  },
  // folderId === '' unfiles the entry; undefined leaves its folder untouched.
  async updateVaultItem(
    itemId: string, blob: string, iv: string, folderId?: string,
  ): Promise<void> {
    const body: Record<string, string> = { blob, iv };
    if (folderId !== undefined) body.folder_id = folderId;
    await req('PUT', `/api/v1/vault/items/${itemId}`, body);
  },
  async deleteVaultItem(itemId: string): Promise<void> {
    await req('DELETE', `/api/v1/vault/items/${itemId}`);
  },
  async listVaultFolders(): Promise<VaultFolderRow[]> {
    return asArr(await req('GET', '/api/v1/vault/folders')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        name_blob: String(o.name_blob ?? ''),
        name_iv: String(o.name_iv ?? ''),
        position: Number(o.position ?? 0),
      };
    });
  },
  async createVaultFolder(nameBlob: string, nameIv: string): Promise<string> {
    const o = asObj(await req('POST', '/api/v1/vault/folders', {
      name_blob: nameBlob, name_iv: nameIv,
    }));
    return String(o.id ?? '');
  },
  async renameVaultFolder(folderId: string, nameBlob: string, nameIv: string): Promise<void> {
    await req('PUT', `/api/v1/vault/folders/${folderId}`, {
      name_blob: nameBlob, name_iv: nameIv,
    });
  },
  async deleteVaultFolder(folderId: string): Promise<void> {
    await req('DELETE', `/api/v1/vault/folders/${folderId}`);
  },
  async rekeyVault(input: {
    salt: string; iterations: number; check_blob: string;
    recovery_salt: string; recovery_blob: string;
    items: Array<{ id: string; blob: string; iv: string }>;
    folders?: Array<{ id: string; name_blob: string; name_iv: string }>;
  }): Promise<void> {
    await req('POST', '/api/v1/vault/rekey', {
      salt: input.salt, iterations: input.iterations, check_blob: input.check_blob,
      items: input.items,
      recovery_salt: input.recovery_salt, recovery_blob: input.recovery_blob,
      // Folder names are sealed under the vault key too: without re-sealing
      // them in the same shot they would be unreadable after the rotation.
      folders: input.folders ?? [],
    });
  },
  async deleteVault(): Promise<void> {
    await req('DELETE', '/api/v1/vault');
  },
  async listSpaces(): Promise<SpaceInfo[]> {
    return asArr(await req('GET', '/api/v1/spaces')).map(space);
  },

  // ---- nodes ----------------------------------------------------------------
  async listChildren(
    spaceId: string,
    parentId: string | null,
    trashed = false,
    includeMedia = false,
  ): Promise<NodeInfo[]> {
    const params = new URLSearchParams();
    params.set('parent_id', parentId ?? 'root');
    if (trashed) params.set('trashed', '1');
    if (includeMedia) params.set('include', 'media');
    return nodeList(
      await req('GET', `/api/v1/spaces/${spaceId}/nodes?${params.toString()}`),
    );
  },
  async getNode(nodeId: string): Promise<NodeInfo> {
    return node(await req('GET', `/api/v1/nodes/${nodeId}`));
  },
  async renameNode(nodeId: string, name: string): Promise<NodeInfo> {
    return node(await req('PATCH', `/api/v1/nodes/${nodeId}`, { name }));
  },
  async moveNode(nodeId: string, parentId: string | null): Promise<NodeInfo> {
    return node(await req('PATCH', `/api/v1/nodes/${nodeId}`, { parent_id: parentId }));
  },
  async mkdir(spaceId: string, parentId: string | null, name: string): Promise<NodeInfo> {
    const body: Record<string, unknown> = { name, kind: 'dir' };
    if (parentId) body.parent_id = parentId;
    return node(await req('POST', `/api/v1/spaces/${spaceId}/nodes`, body));
  },
  async trash(nodeId: string): Promise<void> {
    await req('DELETE', `/api/v1/nodes/${nodeId}`);
  },
  // Audio: the content URL <audio> plays (media elements cannot send
  // headers, so the token rides the query — same arrangement as thumbs).
  audioSrc(nodeId: string): string {
    return mediaSrc(`/api/v1/nodes/${nodeId}/content`);
  },
  // Commit-time extracted cover art (deduped server-side per space).
  audioCoverSrc(nodeId: string): string {
    return mediaSrc(`/api/v1/nodes/${nodeId}/audio-cover`);
  },
  async purgeTrashed(nodeId: string): Promise<void> {
    await req('DELETE', `/api/v1/nodes/${nodeId}?purge=1`);
  },
  // Bulk trash ops: per-item failures ride the reply instead of aborting.
  async purgeTrashedBulk(ids: string[]):
    Promise<{ purged: number; failed: Array<{ id: string; reason: string }> }> {
    const o = asObj(await req('POST', '/api/v1/trash/purge', { ids }));
    return {
      purged: Number(o.purged ?? 0),
      failed: asArr(o.failed).map((f) => {
        const fo = asObj(f);
        return { id: String(fo.id ?? ''), reason: String(fo.reason ?? '') };
      }),
    };
  },
  async restoreTrashedBulk(ids: string[]):
    Promise<{ restored: number; failed: Array<{ id: string; reason: string }> }> {
    const o = asObj(await req('POST', '/api/v1/trash/restore', { ids }));
    return {
      restored: Number(o.restored ?? 0),
      failed: asArr(o.failed).map((f) => {
        const fo = asObj(f);
        return { id: String(fo.id ?? ''), reason: String(fo.reason ?? '') };
      }),
    };
  },
  async listTrash(): Promise<NodeInfo[]> {
    return asArr(await req('GET', '/api/v1/trash')).map(node);
  },
  async restore(nodeId: string): Promise<NodeInfo> {
    return node(await req('POST', `/api/v1/nodes/${nodeId}/restore`));
  },
  async pathTo(nodeId: string): Promise<Array<{ id: string; name: string; is_dir: boolean }>> {
    const chain: Array<{ id: string; name: string; is_dir: boolean }> = [];
    let current: NodeInfo | null = await api.getNode(nodeId);
    while (current) {
      chain.unshift({ id: current.id, name: current.name, is_dir: current.is_dir });
      if (!current.parent_id) break;
      // Folder grantees cannot read above their grant; stop quietly there.
      try {
        current = await api.getNode(current.parent_id);
      } catch {
        break;
      }
    }
    return chain;
  },

  // ---- upload / download ------------------------------------------------------
  async uploadChunk(bytes: Uint8Array<ArrayBuffer>): Promise<string> {
    const out = asObj(await req('POST', '/api/v1/chunks', undefined, { raw: bytes }));
    return String(out.hash ?? '');
  },
  async uploadFile(
    spaceId: string,
    parentId: string | null,
    file: File,
    onProgress?: (sent: number, total: number) => void,
  ): Promise<NodeInfo> {
    const chunks: Array<{ hash: string; size: number; offset: number }> = [];
    let offset = 0;
    while (offset < file.size || (offset === 0 && file.size === 0)) {
      const slice = file.slice(offset, offset + CHUNK_SIZE);
      const hash = await api.uploadChunk(new Uint8Array(await slice.arrayBuffer()));
      chunks.push({ hash, size: slice.size, offset });
      offset += slice.size;
      onProgress?.(Math.min(offset, file.size), file.size);
      if (file.size === 0) break;
    }
    const body: Record<string, unknown> = {
      name: file.name,
      kind: 'file',
      size: file.size,
      chunks,
    };
    if (parentId) body.parent_id = parentId;
    const out = asObj(await req('POST', `/api/v1/spaces/${spaceId}/nodes`, body));
    return node(out.node);
  },
  async newVersion(
    nodeId: string,
    file: File,
    baseVersion: string | null,
    onProgress?: (sent: number, total: number) => void,
  ): Promise<NodeInfo> {
    const chunks: Array<{ hash: string; size: number; offset: number }> = [];
    let offset = 0;
    while (offset < file.size || (offset === 0 && file.size === 0)) {
      const slice = file.slice(offset, offset + CHUNK_SIZE);
      const hash = await api.uploadChunk(new Uint8Array(await slice.arrayBuffer()));
      chunks.push({ hash, size: slice.size, offset });
      offset += slice.size;
      onProgress?.(Math.min(offset, file.size), file.size);
      if (file.size === 0) break;
    }
    const body: Record<string, unknown> = { size: file.size, chunks };
    if (baseVersion) body.base_version = baseVersion;
    const out = asObj(await req('POST', `/api/v1/nodes/${nodeId}/versions`, body));
    return node(out.node);
  },
  // Server-side photo edit: rotate in quarter-turns and/or crop, committed as
  // a new version. Only JPEG/PNG nodes are accepted by the route.
  async transformImage(
    nodeId: string,
    body: { rotate: number; crop?: { x: number; y: number; w: number; h: number } | null },
  ): Promise<NodeInfo> {
    const payload: Record<string, unknown> = { rotate: body.rotate };
    if (body.crop) payload.crop = body.crop;
    const out = asObj(await req('POST', `/api/v1/nodes/${nodeId}/transform`, payload));
    return node(out.node);
  },
  async download(nodeId: string): Promise<Blob> {
    return (await req('GET', `/api/v1/nodes/${nodeId}/content`)) as Blob;
  },
  // The download button's URL: ?download=1 makes the server send
  // Content-Disposition: attachment, so the browser saves the stream
  // natively — no blob round-trip, and no engine turns it into a preview.
  nodeDownloadUrl(nodeId: string): string {
    return mediaSrc(`/api/v1/nodes/${nodeId}/content?download=1`);
  },

  // ---- account backup ---------------------------------------------------------
  async downloadBackup(): Promise<Blob> {
    return (await req('GET', '/api/v1/me/backup')) as Blob;
  },
  async restoreBackup(
    file: File,
    onProgress?: (sent: number, total: number) => void,
  ): Promise<{ created: Array<{ name: string; kind: string; files: number }>; notes: string[] }> {
    const chunks: Array<{ hash: string; size: number; offset: number }> = [];
    let offset = 0;
    while (offset < file.size || (offset === 0 && file.size === 0)) {
      const slice = file.slice(offset, offset + CHUNK_SIZE);
      const hash = await api.uploadChunk(new Uint8Array(await slice.arrayBuffer()));
      chunks.push({ hash, size: slice.size, offset });
      offset += slice.size;
      onProgress?.(Math.min(offset, file.size), file.size);
      if (file.size === 0) break;
    }
    return (await req('POST', '/api/v1/me/backup/restore', { size: file.size, chunks })) as {
      created: Array<{ name: string; kind: string; files: number }>; notes: string[];
    };
  },

  // ---- office (WOPI editor) ------------------------------------------------------
  // Short-lived token the editor service presents back to /wopi/files/...
  async officeToken(nodeId: string): Promise<string> {
    const out = asObj(await req('POST', '/api/v1/office/tokens', { node_id: nodeId }));
    return String(out.token ?? '');
  },
  // Editor page template (discovery urlsrc) plus the base URL the editor
  // uses to reach etherd's WOPI endpoints. 503 when [office] is unset.
  async officeEditorInfo(ext: string): Promise<{ url: string; wopi_url: string }> {
    const out = asObj(
      await req('GET', `/api/v1/office/editor-info?ext=${encodeURIComponent(ext)}`),
    );
    return { url: String(out.url ?? ''), wopi_url: String(out.wopi_url ?? '') };
  },
  // The full DocsAPI config for one document, built (and signed, when
  // [office].jwt_secret is set) by the server. 503 when [office] is unset,
  // 404 for formats the editor cannot open.
  async officeEditorConfig(nodeId: string): Promise<OfficeEditorConfig> {
    const out = asObj(
      await req('GET', `/api/v1/office/editor-config?node=${encodeURIComponent(nodeId)}`),
    );
    return {
      urlsrc: String(out.urlsrc ?? ''),
      wopi_url: String(out.wopi_url ?? ''),
      config: asObj(out.config),
      ...(out.token == null ? {} : { token: String(out.token) }),
    };
  },

  // ---- search -----------------------------------------------------------------
  async search(spaceId: string, query: string): Promise<NodeInfo[]> {
    const params = new URLSearchParams({ q: query });
    return nodeList(
      await req('GET', `/api/v1/spaces/${spaceId}/search?${params.toString()}`),
    );
  },

  // Global fuzzy search across every visible space (owned + shared); hits
  // carry space_name so the results can label where they came from.
  async searchAll(query: string): Promise<Array<NodeInfo & { space_name?: string }>> {
    const params = new URLSearchParams({ q: query });
    return (await req('GET', `/api/v1/search?${params.toString()}`)) as Array<
      NodeInfo & { space_name?: string }
    >;
  },

  // ---- shares (owner side) ------------------------------------------------------
  async createShare(
    nodeId: string,
    perms: string,
    ttlSeconds: number | null,
    password: string | null,
  ): Promise<ShareInfo> {
    const body: Record<string, unknown> = { perms };
    if (ttlSeconds) body.ttl_seconds = ttlSeconds;
    if (password) body.password = password;
    return share(await req('POST', `/api/v1/nodes/${nodeId}/shares`, body));
  },
  async listShares(nodeId: string): Promise<ShareInfo[]> {
    return asArr(await req('GET', `/api/v1/nodes/${nodeId}/shares`)).map(share);
  },
  async revokeShare(shareId: string): Promise<void> {
    await req('DELETE', `/api/v1/shares/${shareId}`);
  },

  // ---- shares (public side) ------------------------------------------------------
  async resolveShare(
    token: string,
    password?: string,
  ): Promise<{ node: NodeInfo; perms: string; locked: boolean; expires_at: string | null }> {
    const headers: Record<string, string> = {};
    if (password) headers['X-Share-Password'] = password;
    const o = asObj(await req('GET', `/api/v1/share/${token}`, undefined, { headers }));
    return {
      node: node(o.node),
      perms: String(o.perms ?? 'read'),
      locked: o.locked === true,
      expires_at: o.expires_at == null ? null : String(o.expires_at),
    };
  },
  async unlockShare(token: string, password: string): Promise<NodeInfo> {
    const o = asObj(
      await req('POST', `/api/v1/share/${token}/unlock`, { password }),
    );
    return node(o.node);
  },
  async shareChildren(
    token: string,
    parentId: string | null,
    password?: string,
  ): Promise<NodeInfo[]> {
    const params = new URLSearchParams({ parent_id: parentId ?? 'root' });
    const headers: Record<string, string> = {};
    if (password) headers['X-Share-Password'] = password;
    return nodeList(
      await req('GET', `/api/v1/share/${token}/nodes?${params.toString()}`, undefined, {
        headers,
      }),
    );
  },
  // ---- collaboration -----------------------------------------------------------
  async sharedWithMe(): Promise<SharedEntry[]> {
    return asArr(await req('GET', '/api/v1/shared-with-me')).map(sharedEntry);
  },
  async listSpaceGrants(spaceId: string): Promise<GrantInfo[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/grants`)).map(grant);
  },
  // principal is a username for legacy local shares; pass userId instead to
  // address a local user by id.
  async createGrant(
    spaceId: string,
    nodeId: string | null,
    principalType: 'user' | 'group',
    principal: string,
    role: 'viewer' | 'editor',
    userId?: string,
  ): Promise<GrantInfo> {
    return grant(
      await req('POST', '/api/v1/grants', {
        space_id: spaceId,
        ...(nodeId ? { node_id: nodeId } : {}),
        principal_type: principalType,
        role,
        ...(userId ? { user_id: userId } : { principal }),
      }),
    );
  },
  async revokeGrant(grantId: string): Promise<void> {
    await req('DELETE', `/api/v1/grants/${grantId}`);
  },
  async listGroups(): Promise<GroupInfo[]> {
    return asArr(await req('GET', '/api/v1/groups')).map(group);
  },
  async createGroup(name: string): Promise<GroupInfo> {
    return group(await req('POST', '/api/v1/groups', { name }));
  },
  async deleteGroup(groupId: string): Promise<void> {
    await req('DELETE', `/api/v1/groups/${groupId}`);
  },
  async listGroupMembers(groupId: string): Promise<{ user_id: string; username: string }[]> {
    return asArr(await req('GET', `/api/v1/groups/${groupId}/members`)).map((value) => {
      const o = asObj(value);
      return { user_id: String(o.user_id ?? ''), username: String(o.username ?? '') };
    });
  },
  async transferGroup(groupId: string, userId: string): Promise<void> {
    await req('POST', `/api/v1/groups/${groupId}/transfer`, { user_id: userId });
  },

  // Space ownership offers: two-phase — the owner offers, the recipient
  // accepts (storage billing follows ownership, so consent is required).
  async offerSpace(spaceId: string, userId: string): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/transfer`, { user_id: userId });
  },
  async acceptSpaceTransfer(spaceId: string): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/transfer/accept`, {});
  },
  async declineSpaceTransfer(spaceId: string): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/transfer/decline`, {});
  },
  async cancelSpaceTransfer(spaceId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/transfer`);
  },
  async listSpaceTransfers(): Promise<{
    incoming: Array<{ space_id: string; space_name: string; from: string; created_at: string }>;
    outgoing: Array<{ space_id: string; space_name: string; to: string; created_at: string }>;
  }> {
    return req('GET', '/api/v1/ownership/transfers') as Promise<{
      incoming: Array<{ space_id: string; space_name: string; from: string; created_at: string }>;
      outgoing: Array<{ space_id: string; space_name: string; to: string; created_at: string }>;
    }>;
  },

  async addGroupMember(groupId: string, userId: string): Promise<void> {
    await req('POST', `/api/v1/groups/${groupId}/members`, { user_id: userId });
  },
  async removeGroupMember(groupId: string, userId: string): Promise<void> {
    await req('DELETE', `/api/v1/groups/${groupId}/members/${userId}`);
  },
  async shareDownload(token: string, nodeId: string, password?: string): Promise<Blob> {
    const headers: Record<string, string> = {};
    if (password) headers['X-Share-Password'] = password;
    return (await req('GET', `/api/v1/share/${token}/nodes/${nodeId}/content`, undefined, {
      headers,
    })) as Blob;
  },
};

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
