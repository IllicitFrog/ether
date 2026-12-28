// Node tree: listings, trash, search and the media URL builders.

import { asArr, asObj, mediaSrc, req } from './core';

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
  // Gallery tags; absent on servers predating them.
  tags?: string[];
}

// Shared normalizers: uploads (transfer) and public shares read server nodes
// through the same shape coercion.
export function nodeMedia(value: unknown): NodeMedia | null {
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
    tags: Array.isArray(o.tags) ? o.tags.map((t) => String(t)) : undefined,
  };
}

export function node(value: unknown): NodeInfo {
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

export const nodeList = (value: unknown): NodeInfo[] => asArr(value).map(node);

export const nodesApi = {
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
    let current: NodeInfo | null = await nodesApi.getNode(nodeId);
    while (current) {
      chain.unshift({ id: current.id, name: current.name, is_dir: current.is_dir });
      if (!current.parent_id) break;
      // Folder grantees cannot read above their grant; stop quietly there.
      try {
        current = await nodesApi.getNode(current.parent_id);
      } catch {
        break;
      }
    }
    return chain;
  },

  // ---- gallery tags -----------------------------------------------------------
  // Replaces a photo's whole tag list (editors); returns the canonical list.
  async setPhotoTags(nodeId: string, tags: string[]): Promise<string[]> {
    const o = asObj(await req('PUT', `/api/v1/nodes/${nodeId}/photo-tags`, { tags }));
    return Array.isArray(o.tags) ? o.tags.map((t) => String(t)) : [];
  },
  // Distinct tags with per-tag counts, for the grid's filter chips.
  async listPhotoTags(spaceId: string): Promise<Array<{ tag: string; count: number }>> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/photo-tags`));
    return Array.isArray(o.tags)
      ? asArr(o.tags).map((raw) => {
          const row = asObj(raw);
          return { tag: String(row.tag ?? ''), count: Number(row.count ?? 0) };
        })
      : [];
  },
  // Tag manager: renaming onto an existing tag merges them; delete strips
  // the tag from every photo. Both return the affected photo count.
  async renamePhotoTag(spaceId: string, from: string, to: string): Promise<number> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/photo-tags/rename`,
      { from, to }));
    return Number(o.renamed ?? 0);
  },
  async deletePhotoTag(spaceId: string, tag: string): Promise<number> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/photo-tags/delete`, { tag }));
    return Number(o.deleted ?? 0);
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

  // The download button's URL: ?download=1 makes the server send
  // Content-Disposition: attachment, so the browser saves the stream
  // natively — no blob round-trip, and no engine turns it into a preview.
  nodeDownloadUrl(nodeId: string): string {
    return mediaSrc(`/api/v1/nodes/${nodeId}/content?download=1`);
  },
};
