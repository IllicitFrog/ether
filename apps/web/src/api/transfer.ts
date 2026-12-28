// Chunked upload and byte transfer: chunk dedup, new file/version creation,
// server-side image transforms and raw downloads.

import { asObj, req } from './core';
import { node, type NodeInfo } from './nodes';

export const CHUNK_SIZE = 4 * 1024 * 1024;

export const transferApi = {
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
      const hash = await transferApi.uploadChunk(new Uint8Array(await slice.arrayBuffer()));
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
  // conflictCopied: the server detected a concurrent save (base_version mismatch)
  // and preserved THIS upload as a separate copy instead of overwriting.
  async newVersion(
    nodeId: string,
    file: File,
    baseVersion: string | null,
    onProgress?: (sent: number, total: number) => void,
  ): Promise<NodeInfo & { conflictCopied?: boolean }> {
    const chunks: Array<{ hash: string; size: number; offset: number }> = [];
    let offset = 0;
    while (offset < file.size || (offset === 0 && file.size === 0)) {
      const slice = file.slice(offset, offset + CHUNK_SIZE);
      const hash = await transferApi.uploadChunk(new Uint8Array(await slice.arrayBuffer()));
      chunks.push({ hash, size: slice.size, offset });
      offset += slice.size;
      onProgress?.(Math.min(offset, file.size), file.size);
      if (file.size === 0) break;
    }
    const body: Record<string, unknown> = { size: file.size, chunks };
    if (baseVersion) body.base_version = baseVersion;
    const out = asObj(await req('POST', `/api/v1/nodes/${nodeId}/versions`, body));
    return { ...node(out.node), conflictCopied: out.conflict_copied === true };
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
};
