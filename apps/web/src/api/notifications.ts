// Notifications, presence and blocks.

import { asArr, asObj, req } from './core';

export interface NotificationRow {
  id: string;
  kind: string;
  title: string;
  body: string;
  link: string;
  unread: boolean;
  created_at: string;
}

export interface BlockEntry {
  user_id: string;
  username: string;
  created_at: string;
}

export const notificationsApi = {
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
};
