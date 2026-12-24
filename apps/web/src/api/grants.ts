// Collaboration: shared-with-me, space grants, groups and two-phase
// space-ownership transfers.

import { asArr, asObj, req } from './core';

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

export const grantsApi = {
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
};
