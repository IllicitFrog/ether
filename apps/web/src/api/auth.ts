// Auth, admin plumbing and account backup/restore.

import { asObj, req } from './core';
import { CHUNK_SIZE, transferApi } from './transfer';

export interface UserAccount {
  id: string;
  username: string;
  email: string;
  role: string;
  must_change_password?: boolean;
}

export const authApi = {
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
      const hash = await transferApi.uploadChunk(new Uint8Array(await slice.arrayBuffer()));
      chunks.push({ hash, size: slice.size, offset });
      offset += slice.size;
      onProgress?.(Math.min(offset, file.size), file.size);
      if (file.size === 0) break;
    }
    return (await req('POST', '/api/v1/me/backup/restore', { size: file.size, chunks })) as {
      created: Array<{ name: string; kind: string; files: number }>; notes: string[];
    };
  },
};
