// Password vault: zero-knowledge storage, folders and master-key rotation.

import { ApiError, asArr, asObj, req } from './core';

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

export const vaultApi = {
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
};
