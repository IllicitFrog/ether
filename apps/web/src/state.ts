// Minimal pub/sub plus cross-view session state.

type Handler = (data?: unknown) => void;
const listeners = new Map<string, Set<Handler>>();

export function on(event: string, handler: Handler): () => void {
  if (!listeners.has(event)) listeners.set(event, new Set());
  listeners.get(event)!.add(handler);
  return () => listeners.get(event)?.delete(handler);
}

export function emit(event: string, data?: unknown): void {
  for (const handler of listeners.get(event) ?? []) handler(data);
}

export interface UserInfo {
  id: string;
  username: string;
  email: string;
  role: string;
  must_change_password?: boolean;
}

interface SharedEntryLite {
  space_id: string;
  node_id: string | null;
  role: 'viewer' | 'editor';
  owner_username: string;
  group_name: string | null;
}

export const state = {
  user: null as UserInfo | null,
  spaceId: '',
  ownedSpaceIds: new Set<string>(),
  shared: [] as SharedEntryLite[],
};
