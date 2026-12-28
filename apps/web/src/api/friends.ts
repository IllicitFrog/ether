// Friends: remote-server friendships plus the merged people list — every local user and the
// caller's own remote friends; a remote server's directory is never listed.

import { asArr, asObj, req } from './core';

export interface FriendEntry {
  id: string;
  username: string;
  domain: string;
  handle: string;
  presence: '' | 'online' | 'away';
}

export interface FriendRequestEntry {
  id: string;
  user_id: string;
  username: string;
  domain: string;
  handle: string;
  state: string;
  direction: 'incoming' | 'outgoing';
}

export interface ChatPerson {
  id: string;
  username: string;
  domain: string;
  handle: string;
  // False until the user created their chat key (vault-sealed identity); chat surfaces need
  // it to wrap conversation keys — sharing, groups and contact links never do.
  has_chat_key: boolean;
}

export interface ChatDomain {
  domain: string;
  mode: '' | 'social' | 'paired';
}

export const friendsApi = {
  async listFriends(): Promise<FriendEntry[]> {
    return asArr(await req('GET', '/api/v1/friends')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        username: String(o.username ?? ''),
        domain: String(o.domain ?? ''),
        handle: String(o.handle ?? ''),
        presence: o.presence === 'online' || o.presence === 'away' ? o.presence : '',
      };
    });
  },
  async listFriendRequests(): Promise<FriendRequestEntry[]> {
    return asArr(await req('GET', '/api/v1/friends/requests')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        user_id: String(o.user_id ?? ''),
        username: String(o.username ?? ''),
        domain: String(o.domain ?? ''),
        handle: String(o.handle ?? ''),
        state: String(o.state ?? 'pending'),
        direction: o.direction === 'outgoing' ? 'outgoing' : 'incoming',
      };
    });
  },
  // `handle` is user@domain on another server. Local users are available
  // directly — the server refuses them with a friendly error.
  async sendFriendRequest(handle: string): Promise<FriendRequestEntry> {
    const o = asObj(await req('POST', '/api/v1/friends/requests', { handle }));
    return {
      id: String(o.id ?? ''),
      user_id: String(o.user_id ?? ''),
      username: String(o.username ?? ''),
      domain: String(o.domain ?? ''),
      handle: String(o.handle ?? ''),
      state: String(o.state ?? 'pending'),
      direction: 'outgoing',
    };
  },
  async acceptFriendRequest(id: string): Promise<void> {
    await req('POST', `/api/v1/friends/requests/${id}/accept`, {});
  },
  async denyFriendRequest(id: string): Promise<void> {
    await req('POST', `/api/v1/friends/requests/${id}/deny`, {});
  },
  async unfriend(userId: string): Promise<void> {
    await req('DELETE', `/api/v1/friends/${userId}`);
  },
  async chatPeople(): Promise<ChatPerson[]> {
    return asArr(await req('GET', '/api/v1/chat/people')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        username: String(o.username ?? ''),
        domain: String(o.domain ?? ''),
        handle: String(o.handle ?? ''),
        has_chat_key: o.has_chat_key === true,
      };
    });
  },
  // Known server domains, names only — no user of any domain is listed.
  async chatDomains(): Promise<ChatDomain[]> {
    return asArr(await req('GET', '/api/v1/chat/domains')).map((v) => {
      const o = asObj(v);
      const mode = o.mode === 'paired' ? 'paired' : o.mode === 'social' ? 'social' : '';
      return {
        domain: String(o.domain ?? ''),
        mode,
      };
    });
  },
};
