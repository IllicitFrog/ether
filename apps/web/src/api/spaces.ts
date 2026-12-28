// Space lifecycle: create/reorder/rename/delete, the trash graveyard and the
// thumbnail URL builder.

import { asArr, asObj, mediaSrc, req } from './core';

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

export interface DeletedSpaceRow {
  id: string;
  name: string;
  kind: string;
  deleted_at: string;
  days_left: number;
}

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

export const spacesApi = {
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
  // mediaSrc adds the token AND the open space's id, so thumbs on a federated
  // space route through the proxy like every other media request.
  thumbUrl(nodeId: string, size: 256 | 1024 = 256, version?: string | null): string {
    const base = mediaSrc(`/api/v1/nodes/${nodeId}/thumb?size=${size}`);
    return version ? `${base}&v=${encodeURIComponent(version)}` : base;
  },
  async listSpaces(): Promise<SpaceInfo[]> {
    return asArr(await req('GET', '/api/v1/spaces')).map(space);
  },
};
