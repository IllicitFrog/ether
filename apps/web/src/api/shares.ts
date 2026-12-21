// Public link shares: owner-side management and the token-authenticated
// public side (resolve, unlock, browse, download).

import { asArr, asObj, req } from './core';
import { nodeList, node, type NodeInfo } from './nodes';

export interface ShareInfo {
  id: string;
  node_id: string;
  perms: string;
  has_password: boolean;
  expires_at: string | null;
  created_at?: string;
  link_token?: string;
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

export const sharesApi = {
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
  async shareDownload(token: string, nodeId: string, password?: string): Promise<Blob> {
    const headers: Record<string, string> = {};
    if (password) headers['X-Share-Password'] = password;
    return (await req('GET', `/api/v1/share/${token}/nodes/${nodeId}/content`, undefined, {
      headers,
    })) as Blob;
  },
};
