// Messages spaces: E2EE conversations, identity registration and the
// per-conversation key bags (eras).

import { ApiError, asArr, asObj, req } from './core';

export interface ConversationMember {
  id: string;
  username: string;
  read_at: string; // '' when the member never read
  presence: '' | 'online' | 'away';
}

export interface Conversation {
  id: string;
  kind: 'dm' | 'group';
  title: string;
  last_at: string;
  unread: number;
  /** Membership changed after the last era write; a key holder must rotate. */
  keys_stale: boolean;
  members: ConversationMember[];
}

export interface ChatAttachmentMeta {
  id: string;
  name: string;
  mime: string;
  size: number;
  iv: string; // the attachment's own AES-GCM iv (data is opaque ciphertext)
}

export interface ChatMessage {
  id: string;
  sender_id: string;
  sender_username: string;
  body: string; // opaque ciphertext
  iv: string;
  created_at: string;
  key_generation: number; // key era the body is sealed under
  /** Era the attachment is sealed under; null = legacy, use key_generation. */
  attachment_key_generation: number | null;
  attachment?: ChatAttachmentMeta | null;
}

export interface ChatIdentityRow {
  public_key: string;
  blob: string;
  iv: string;
}

export interface MemberKeyRow {
  user_id: string;
  username: string;
  public_key: string;
}

export interface KeyBagRow {
  user_id: string;
  wrapped_by: string;
  wrapped_by_key: string; // wrapper's public key — unwrap needs it even after they leave
  blob: string;
  iv: string;
  generation: number; // key era the wrap belongs to
}

export const chatApi = {
  async listConversations(): Promise<Conversation[]> {
    return asArr(await req('GET', '/api/v1/messages')).map((v) => {
      const o = asObj(v);
      return {
        id: String(o.id ?? ''),
        kind: o.kind === 'group' ? 'group' : 'dm',
        title: String(o.title ?? ''),
        last_at: String(o.last_at ?? ''),
        unread: Number(o.unread ?? 0),
        keys_stale: o.keys_stale === true,
        members: asArr(o.members).map((m) => {
          const mo = asObj(m);
          return {
            id: String(mo.id ?? ''),
            username: String(mo.username ?? ''),
            read_at: String(mo.read_at ?? ''),
            presence: mo.presence === 'online' || mo.presence === 'away' ? mo.presence : '',
          };
        }),
      };
    });
  },
  async createConversation(memberIds: string[], title = ''): Promise<Conversation> {
    const o = asObj(await req('POST', '/api/v1/messages', { member_ids: memberIds, title }));
    return {
      id: String(o.id ?? ''),
      kind: o.kind === 'group' ? 'group' : 'dm',
      title: String(o.title ?? ''),
      last_at: '',
      unread: 0,
      keys_stale: false,
      members: asArr(o.members).map((m) => {
        const mo = asObj(m);
        return {
          id: String(mo.id ?? ''),
          username: String(mo.username ?? ''),
          read_at: String(mo.read_at ?? ''),
          presence: mo.presence === 'online' || mo.presence === 'away' ? mo.presence : '',
        };
      }),
    };
  },
  async listMessages(convoId: string): Promise<ChatMessage[]> {
    return asArr(await req('GET', `/api/v1/messages/${convoId}`)).map((v) => {
      const o = asObj(v);
      const attachment = asObj(o.attachment ?? {});
      return {
        id: String(o.id ?? ''),
        sender_id: String(o.sender_id ?? ''),
        sender_username: String(o.sender_username ?? ''),
        body: String(o.body ?? ''),
        iv: String(o.iv ?? ''),
        created_at: String(o.created_at ?? ''),
        key_generation: Number(o.key_generation ?? 0),
        attachment_key_generation: attachment.attachment_key_generation == null
          ? null
          : Number(attachment.attachment_key_generation),
        attachment: o.attachment != null
          ? { id: String(attachment.id ?? ''), name: String(attachment.name ?? ''),
              mime: String(attachment.mime ?? ''), size: Number(attachment.size ?? 0),
              iv: String(attachment.iv ?? '') }
          : null,
      };
    });
  },
  async sendMessage(convoId: string, blob: string, iv: string, keyGeneration: number,
    attachmentId?: string): Promise<ChatMessage> {
    const o = asObj(await req('POST', `/api/v1/messages/${convoId}`,
      { body: blob, iv, key_generation: keyGeneration,
        ...(attachmentId != null ? { attachment_id: attachmentId } : {}) }));
    const attachment = asObj(o.attachment ?? {});
    return {
      id: String(o.id ?? ''),
      sender_id: String(o.sender_id ?? ''),
      sender_username: String(o.sender_username ?? ''),
      body: String(o.body ?? ''),
      iv: String(o.iv ?? ''),
      created_at: String(o.created_at ?? ''),
      key_generation: Number(o.key_generation ?? keyGeneration),
      attachment_key_generation: attachment.attachment_key_generation == null
        ? null
        : Number(attachment.attachment_key_generation),
      attachment: o.attachment != null
        ? { id: String(attachment.id ?? ''), name: String(attachment.name ?? ''),
            mime: String(attachment.mime ?? ''), size: Number(attachment.size ?? 0),
            iv: String(attachment.iv ?? '') }
        : null,
    };
  },
  // Uploads client-encrypted attachment bytes; the returned id rides the message
  // that claims it. key_generation is the sealing era, so rotations stay readable.
  async uploadChatAttachment(convoId: string, body: {
    name: string; mime: string; iv: string; data: string; key_generation?: number;
  }): Promise<string> {
    const o = asObj(await req('POST', `/api/v1/chat/${convoId}/attachments`, body));
    return String(o.id ?? '');
  },
  // Fetches the opaque ciphertext; the caller decrypts with the message's
  // era key.
  async getChatAttachment(aid: string): Promise<{
    conversation_id: string; name: string; mime: string; iv: string; data: string;
  }> {
    const o = asObj(await req('GET', `/api/v1/chat/attachments/${aid}`));
    return {
      conversation_id: String(o.conversation_id ?? ''),
      name: String(o.name ?? ''),
      mime: String(o.mime ?? ''),
      iv: String(o.iv ?? ''),
      data: String(o.data ?? ''),
    };
  },
  async markConvoRead(convoId: string): Promise<void> {
    await req('POST', `/api/v1/messages/${convoId}/read`, {});
  },
  async addConversationMember(convoId: string, userId: string): Promise<void> {
    await req('POST', `/api/v1/messages/${convoId}/members`, { user_id: userId });
  },
  async leaveConversation(convoId: string): Promise<void> {
    await req('DELETE', `/api/v1/messages/${convoId}`);
  },

  // ---- chat end-to-end encryption ----------------------------------------------

  async getChatIdentity(): Promise<ChatIdentityRow | null> {
    try {
      const o = asObj(await req('GET', '/api/v1/chat/identity'));
      return {
        public_key: String(o.public_key ?? ''),
        blob: String(o.blob ?? ''),
        iv: String(o.iv ?? ''),
      };
    } catch (err) {
      if (err instanceof ApiError && err.status === 404) return null;
      throw err;
    }
  },
  async putChatIdentity(publicKey: string, blob: string, iv: string): Promise<void> {
    await req('PUT', '/api/v1/chat/identity', { public_key: publicKey, blob, iv });
  },
  async listMemberKeys(convoId: string): Promise<MemberKeyRow[]> {
    return asArr(await req('GET', `/api/v1/conversations/${convoId}/member-keys`)).map((v) => {
      const o = asObj(v);
      return {
        user_id: String(o.user_id ?? ''),
        username: String(o.username ?? ''),
        public_key: String(o.public_key ?? ''),
      };
    });
  },
  async listConversationKeys(convoId: string): Promise<KeyBagRow[]> {
    return asArr(await req('GET', `/api/v1/conversations/${convoId}/keys`)).map((v) => {
      const o = asObj(v);
      return {
        user_id: String(o.user_id ?? ''),
        wrapped_by: String(o.wrapped_by ?? ''),
        wrapped_by_key: String(o.wrapped_by_key ?? ''),
        blob: String(o.blob ?? ''),
        iv: String(o.iv ?? ''),
        generation: Number(o.generation ?? 0),
      };
    });
  },
  // Writes the bags as a new era; the server numbers it and returns it.
  // 'replace' is the hard cut on a chat-key change, 'extend' appends
  // (membership additions).
  async putConversationKeys(convoId: string,
    bags: Array<{ user_id: string; blob: string; iv: string }>,
    mode: 'replace' | 'extend' = 'replace'): Promise<number> {
    const o = asObj(await req('PUT', `/api/v1/conversations/${convoId}/keys`, { bags, mode }));
    return Number(o.generation ?? 0);
  },
};
