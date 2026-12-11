// Private messages: text-app-style DMs and group chats, end-to-end encrypted
// (see chat-crypto.ts — the server stores only opaque ciphertext and wrapped
// conversation keys). Two panes with bubbles, emoji picker, and light polling
// so new messages arrive without a websocket client.

import { api, ApiError, type ChatMessage, type Conversation, type KeyBagRow } from '../api';
import {
  makeConversationKey, openMessage, sealMessage, unwrapConversationKey,
  wrapConversationKey,
} from '../chat-crypto';
import type { ChatIdentity } from '../chat-crypto';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { state } from '../state';
import { ensureChatIdentity } from './chat-identity';
import { toast } from './toast';

const EMOJIS = [
  '😀', '😂', '😊', '😍', '🤔', '😎', '😢', '😡',
  '👍', '👎', '❤️', '🎉', '🙏', '🔥', '✨', '💯',
  '😅', '🤝', '😴', '🤤', '👀', '🤗', '😇', '🥳',
];

const SNIPPETS_KEY = 'ether-chat-snippets';

function readSnippets(): Record<string, string> {
  try {
    return JSON.parse(localStorage.getItem(SNIPPETS_KEY) ?? '{}') as Record<string, string>;
  } catch {
    return {};
  }
}

function rememberSnippet(convoId: string, text: string): void {
  if (!text) return;
  const all = readSnippets();
  if (all[convoId] === text) return;
  all[convoId] = text;
  // Keep the cache bounded: recent conversations only.
  const keys = Object.keys(all);
  if (keys.length > 200) {
    for (const key of keys.slice(0, keys.length - 200)) delete all[key];
  }
  localStorage.setItem(SNIPPETS_KEY, JSON.stringify(all));
}

function convoName(convo: Conversation, me: string): string {
  if (convo.kind === 'group') {
    return convo.title || 'Group chat';
  }
  const other = convo.members.find((m) => m.id !== me);
  return other?.username ?? 'Direct message';
}

function convoInitials(name: string): string {
  return name.replace(/[^a-zA-Z0-9]/g, '').slice(0, 2).toUpperCase() || '?';
}

function timeShort(iso: string): string {
  if (!iso) return '';
  const d = new Date(iso);
  const now = new Date();
  if (d.toDateString() === now.toDateString()) {
    return d.toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' });
  }
  return d.toLocaleDateString([], { month: 'short', day: 'numeric' });
}

// New-message picker. The search field doubles as a federation entry: typing
// user@friend resolves the handle through this server, which creates the
// shadow principal and returns a normal member id to pick.
function newConversationDialog(
  resolveHandle: (handle: string) => Promise<{ id: string; username: string }>,
): Promise<{ memberIds: string[]; title: string } | null> {
  return new Promise((resolve) => {
    void (async () => {
      let users: Array<{ id: string; username: string }> = [];
      try {
        users = await api.listUsers();
      } catch (err) {
        toast(`Could not load users: ${(err as Error).message}`, 'error');
        resolve(null);
        return;
      }
      const errorBox = h('div', { class: 'form-error' });
      const done = (value: { memberIds: string[]; title: string } | null) => {
        backdrop.remove();
        resolve(value);
      };
      const backdrop = h('div', { class: 'modal-backdrop' });
      const picks = new Set<string>();
      const remoteInput = h('input', {
        type: 'text',
        placeholder: 'Add someone on a friend server: name@host',
      }) as HTMLInputElement;
      const remoteNote = h('div', { class: 'form-error' });
      const pickRemote = async () => {
        const handle = remoteInput.value.trim();
        if (!handle) return;
        remoteNote.textContent = '';
        remoteInput.setAttribute('disabled', 'true');
        try {
          const user = await resolveHandle(handle);
          picks.add(user.id);
          if (!users.some((existing) => existing.id === user.id)) {
            users = [...users, user];
          }
          remoteInput.value = '';
          renderList();
        } catch (err) {
          remoteNote.textContent = (err as Error).message;
        } finally {
          remoteInput.removeAttribute('disabled');
        }
      };
      remoteInput.addEventListener('keydown', (event) => {
        if ((event as KeyboardEvent).key === 'Enter') {
          event.preventDefault();
          void pickRemote();
        }
      });
      const list = h('div', { class: 'dm-user-list' });
      const renderList = () => {
        clear(list);
        for (const user of users) {
          const picked = picks.has(user.id);
          const row = h('button', {
            type: 'button',
            class: `dm-user-pick${picked ? ' picked' : ''}`,
            onClick: () => {
              if (picked) picks.delete(user.id);
              else picks.add(user.id);
              renderList();
            },
          }, h('span', { class: 'avatar' }, convoInitials(user.username)),
            h('span', null, user.username),
            picked ? icon('check') : null);
          list.append(row);
        }
      };
      renderList();
      const title = h('input', {
        type: 'text', placeholder: 'Group name (leave empty for a direct message)',
      }) as HTMLInputElement;
      const form = h('form', {
        onSubmit: (event: Event) => {
          event.preventDefault();
          if (picks.size === 0) {
            errorBox.textContent = 'Pick at least one person.';
            return;
          }
          if (title.value.trim() && picks.size < 2) {
            errorBox.textContent = 'A group name needs at least two people.';
            return;
          }
          done({ memberIds: [...picks], title: title.value.trim() });
        },
      },
        h('div', { class: 'field' }, h('label', null, 'Or add a friend-server user'),
          remoteInput, remoteNote),
        h('div', { class: 'field' }, h('label', null, 'To'), list),
        h('div', { class: 'field' }, h('label', null, 'Group name'), title),
        errorBox,
        h('div', { class: 'row-between' },
          h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
          h('button', { class: 'btn primary', type: 'submit' }, 'Start chat')));
      backdrop.append(h('div', { class: 'modal' },
        h('div', { class: 'modal-head' }, h('h2', null, 'New message')), form));
      backdrop.addEventListener('click', (event) => {
        if (event.target === backdrop) done(null);
      });
      document.body.append(backdrop);
    })();
  });
}

export async function messagesView(main: HTMLElement): Promise<void> {
  const me = state.user?.id ?? '';
  const body = h('div', { class: 'msgs' });
  let conversations: Conversation[] = [];
  let active: string | null = null;
  let messages: ChatMessage[] = [];
  let texts = new Map<string, string>(); // message id -> decrypted plaintext
  let focusedFor: string | null = null; // conversation the input last focused on
  let identity: ChatIdentity | null = null;
  let lockedOut = false; // active conversation has no usable key here
  let vaultPresent = false;
  let pollTimer = 0;
  const ckCache = new Map<string, CryptoKey>();
  // Bag blob per user, as last seen — detects rotations by other members.
  let bagState = new Map<string, string>();

  // ---- key management ------------------------------------------------------------

  const myBagOf = (bags: KeyBagRow[]): KeyBagRow | undefined =>
    bags.find((bag) => bag.user_id === me);

  async function unwrapBag(cid: string, bag: KeyBagRow): Promise<CryptoKey | null> {
    if (identity == null) return null;
    const memberKeys = await api.listMemberKeys(cid);
    const wrapper = memberKeys.find((key) => key.user_id === bag.wrapped_by);
    if (wrapper == null) return null;
    try {
      return await unwrapConversationKey(
        { blob: bag.blob, iv: bag.iv }, wrapper.public_key, identity.privateKey, cid);
    } catch {
      return null;
    }
  }

  // Wraps `ck` for every member identity and swaps the bag set in. Pass the
  // member set the current bags cover so concurrent rotators get a 409
  // instead of silently replacing each other's differently keyed wraps.
  async function rotateBags(cid: string, ck: CryptoKey, expected: string[] | null): Promise<boolean> {
    if (identity == null) return false;
    try {
      const memberKeys = await api.listMemberKeys(cid);
      if (memberKeys.length === 0) return false;
      const bags = [];
      for (const member of memberKeys) {
        const sealed = await wrapConversationKey(ck, member.public_key, identity.privateKey, cid);
        bags.push({ user_id: member.user_id, blob: sealed.blob, iv: sealed.iv });
      }
      await api.putConversationKeys(cid, bags, expected ?? undefined);
      return true;
    } catch (err) {
      if ((err as { status?: number }).status === 409) return false; // someone else rotated
      throw err;
    }
  }

  // Acquires the conversation key: unwrap my bag, or bootstrap (seed a key
  // for a fresh conversation, import a legacy plaintext one).
  async function acquireKey(cid: string): Promise<CryptoKey | null> {
    const cached = ckCache.get(cid);
    if (cached != null) return cached;
    if (identity == null) return null;
    const bags = await api.listConversationKeys(cid);
    const seen = new Map(bags.map((bag) => [bag.user_id, bag.blob] as const));

    if (bags.length === 0) {
      // No bags yet: either a brand-new conversation (seed) or a legacy
      // plaintext one (import), depending on whether messages exist.
      const legacy = await api.listLegacyMessages(cid).catch(() => [] as ChatMessage[]);
      if (legacy.length > 0) {
        return importLegacy(cid, legacy);
      }
      const ck = await makeConversationKey();
      if (await rotateBags(cid, ck, [])) {
        ckCache.set(cid, ck);
        bagState = seen;
        return ck;
      }
      return recheckAfterConflict(cid);
    }

    const mine = myBagOf(bags);
    if (mine == null) {
      // Another member's identity was registered after the last rotation;
      // whoever holds the key will re-wrap on their next poll.
      bagState = seen;
      return null;
    }
    // A changed blob for my row means someone rotated: drop stale plaintext.
    if (bagState.get(me) != null && bagState.get(me) !== mine.blob) {
      texts = new Map();
    }
    const ck = await unwrapBag(cid, mine);
    if (ck == null) {
      bagState = seen;
      return null;
    }
    ckCache.set(cid, ck);
    bagState = seen;

    // Top up wraps for member identities that appeared since (mine included).
    const memberKeys = await api.listMemberKeys(cid);
    const missing = memberKeys.filter((key) => !seen.has(key.user_id));
    if (missing.length > 0) {
      await rotateBags(cid, ck, [...seen.keys()]);
    }
    return ck;
  }

  async function recheckAfterConflict(cid: string): Promise<CryptoKey | null> {
    ckCache.delete(cid);
    const bags = await api.listConversationKeys(cid);
    const mine = myBagOf(bags);
    if (mine == null) return null;
    return unwrapBag(cid, mine);
  }

  // Legacy import: seal every plaintext row under a fresh key, one-shot.
  // Crypto failures fall back to locked-out rather than killing the app.
  async function importLegacy(cid: string, legacy: ChatMessage[]): Promise<CryptoKey | null> {
    try {
      return await importLegacyInner(cid, legacy);
    } catch {
      return null;
    }
  }

  async function importLegacyInner(cid: string, legacy: ChatMessage[]): Promise<CryptoKey | null> {
    if (identity == null) return null;
    const ck = await makeConversationKey();
    const memberKeys = await api.listMemberKeys(cid);
    const bags = [];
    for (const member of memberKeys) {
      const sealed = await wrapConversationKey(ck, member.public_key, identity.privateKey, cid);
      bags.push({ user_id: member.user_id, blob: sealed.blob, iv: sealed.iv });
    }
    const sealedMessages = [];
    for (const message of legacy) {
      const sealed = await sealMessage(ck, cid, message.body);
      sealedMessages.push({ id: message.id, body: sealed.blob, iv: sealed.iv });
    }
    try {
      await api.reseedConversation(cid, sealedMessages, bags);
    } catch (err) {
      if ((err as { status?: number }).status === 409) {
        // Another member imported first: adopt their key.
        return recheckAfterConflict(cid);
      }
      throw err;
    }
    ckCache.set(cid, ck);
    toast('Conversation history encrypted', 'success');
    return ck;
  }

  // ---- view ----------------------------------------------------------------------

  const input = h('input', {
    type: 'text', placeholder: 'Type a message…',
  }) as HTMLInputElement;
  const send = (): void => {
    const text = input.value.trim();
    if (!text || !active || text.length > 8192) return;
    const ck = ckCache.get(active);
    if (ck == null) return;
    input.value = '';
    void (async () => {
      try {
        const sealed = await sealMessage(ck, active, text);
        await api.sendMessage(active, sealed.blob, sealed.iv);
        await refresh(true);
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    })();
  };
  input.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter') {
      ev.preventDefault();
      send();
    }
  });
  const sendBtn = h('button', { class: 'btn primary dm-send', title: 'Send' }, icon('upload'));
  sendBtn.addEventListener('click', send);

  const emojiBtn = h('button', { class: 'btn ghost dm-emoji-btn', type: 'button', title: 'Emoji' }, '☺');
  let emojiOpen = false;
  const emojiPicker = h('div', { class: 'dm-emoji-picker' },
    ...EMOJIS.map((emoji) => h('button', {
      type: 'button',
      class: 'dm-emoji',
      onClick: () => {
        input.value += emoji;
        input.focus();
      },
    }, emoji)));
  emojiBtn.addEventListener('click', () => {
    emojiOpen = !emojiOpen;
    emojiPicker.classList.toggle('open', emojiOpen);
  });

  const renderChat = () => {
    const convo = conversations.find((c) => c.id === active);
    if (!convo) return null;
    const isGroup = convo.kind === 'group';
    // Seen: every other member read at or after the message's creation.
    const seen = (createdAt: string): boolean => {
      const at = Date.parse(createdAt);
      if (Number.isNaN(at)) return false;
      const others = convo.members.filter((m) => m.id !== me);
      return others.length > 0 && others.every((m) => {
        const read = Date.parse(m.read_at);
        return !Number.isNaN(read) && read >= at;
      });
    };
    const messageRow = (message: ChatMessage) => h('div', {
      class: `dm-row${message.sender_id === me ? ' mine' : ''}`,
    },
      h('div', { class: 'dm-bubble' },
        isGroup && message.sender_id !== me
          ? h('span', { class: 'dm-sender' }, message.sender_username ?? '')
          : null,
        h('span', { class: 'dm-text' }, texts.get(message.id) ?? '••••••'),
        h('span', { class: 'dm-time' }, timeShort(message.created_at)),
        message.sender_id === me && seen(message.created_at)
          ? h('span', { class: 'dm-seen', title: 'Seen' }, icon('check'))
          : null));
    const leave = h('button', {
      class: 'icon-btn danger',
      title: convo.kind === 'group' ? 'Leave group' : 'Delete conversation',
    }, icon('trash'));
    leave.addEventListener('click', async () => {
      try {
        // Rotate the leaver out of the wraps first (a full replace by design)
        // — best-effort, leaving must not be hostage to a wrap failure.
        const ck = ckCache.get(convo.id);
        if (ck != null) {
          await rotateBags(convo.id, ck, null).catch(() => undefined);
        }
        await api.leaveConversation(convo.id);
        ckCache.delete(convo.id);
        toast('Left the conversation', 'success');
        active = null;
        refreshEpoch += 1;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const composer = lockedOut
      ? h('div', { class: 'dm-input-row dm-locked p-muted' },
          'This conversation is sealed under a key this device does not hold. ',
          'Create a vault and a chat key, or load an existing key — messages ',
          'become readable as soon as a member who holds them re-wraps for it.')
      : h('div', { class: 'dm-input-row' }, emojiPicker, emojiBtn, input, sendBtn);
    return h('div', { class: 'dm-pane' },
      h('div', { class: 'dm-head' },
        h('span', { class: 'avatar' }, convoInitials(convoName(convo, me))),
        h('div', { class: 'dm-head-info' },
          h('strong', null, convoName(convo, me)),
          h('span', { class: 'p-muted' },
            isGroup ? `${convo.members.length} members` : '')),
        leave),
      h('div', { class: 'dm-scroll' },
        ...messages.map(messageRow),
        messages.length === 0
          ? h('div', { class: 'dm-empty p-muted' }, 'No messages yet — say hi 👋')
          : null),
      composer);
  };

  const render = () => {
    const list = h('div', { class: 'dm-list' });
    const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New message');
    newBtn.addEventListener('click', async () => {
      const picked = await newConversationDialog(async (handle) => api.chatResolve(handle));
      if (!picked || identity == null) return;
      try {
        const convo = await api.createConversation(picked.memberIds, picked.title);
        const ck = await makeConversationKey();
        // A 409 means the server deduped to an existing conversation with
        // its own key: do NOT cache the fresh one — messages sealed with it
        // would be unreadable to everyone, sender included.
        if (await rotateBags(convo.id, ck, [])) {
          ckCache.set(convo.id, ck);
        }
        active = convo.id;
        refreshEpoch += 1;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    list.append(h('div', { class: 'dm-list-head' },
      h('h1', { class: 'page-title' }, 'Messages'), newBtn));
    if (identity == null) {
      const loadKey = h('button', { class: 'btn primary' }, 'Load chat key');
      loadKey.addEventListener('click', async () => {
        identity = await ensureChatIdentity(me).catch(() => null);
        if (identity != null) await refresh();
        else render();
      });
      // No vault — no chat key — no chat: point at the vault instead.
      const hint = vaultPresent
        ? 'Unlock your vault once to load your chat encryption key.'
        : 'Create a password vault first — the chat encryption key lives inside it.';
      list.append(h('div', { class: 'empty-state' }, icon('lock'),
        h('strong', null, 'Chat key needed'),
        h('span', { class: 'drop-hint' }, hint),
        vaultPresent ? loadKey : null));
    }
    if (identity != null && conversations.length === 0) {
      list.append(h('div', { class: 'empty-state' }, icon('ether'),
        h('strong', null, 'No conversations yet'),
        h('span', { class: 'drop-hint' }, 'Start a direct message or a group chat.')));
    }
    const snippets = readSnippets();
    for (const convo of conversations) {
      const row = h('div', {
        class: `dm-item${convo.id === active ? ' active' : ''}`,
        role: 'button',
        tabindex: '0',
        onClick: () => {
          active = convo.id;
          refreshEpoch += 1;
          void refresh();
        },
      },
        h('span', { class: `avatar${convo.unread > 0 ? ' unread' : ''}` },
          convoInitials(convoName(convo, me))),
        h('div', { class: 'dm-item-info' },
          h('span', { class: `dm-item-name${convo.unread > 0 ? ' bold' : ''}` },
            convoName(convo, me)),
          h('span', { class: 'p-muted dm-item-snippet' },
            snippets[convo.id]?.slice(0, 40)
            ?? (convo.last_at ? '🔒 Encrypted message' : 'No messages yet'))),
        convo.unread > 0
          ? h('span', { class: 'dm-unread-badge' }, String(convo.unread))
          : h('span', { class: 'p-muted dm-item-time' }, timeShort(convo.last_at)));
      list.append(row);
    }
    const chat = renderChat();
    body.replaceChildren(h('div', { class: 'msgs-split' }, list,
      chat ?? h('div', { class: 'dm-pane empty' },
        h('div', { class: 'dm-empty' }, icon('ether'),
          h('p', null, 'Pick a conversation',
            h('span', { class: 'p-muted' }, ' or start a new one.'))))));
    const scroll = body.querySelector('.dm-scroll');
    if (scroll != null) scroll.scrollTop = scroll.scrollHeight;
    // Only grab focus on a real conversation switch — the old unconditional
    // focus yanked the caret out of open dialogs every poll tick.
    if (active != null && active !== focusedFor && !lockedOut) {
      focusedFor = active;
      input.focus();
    }
  };

  // Bumped whenever the active conversation changes: an in-flight refresh
  // for a previous conversation must not paint under the new one.
  let refreshEpoch = 0;
  async function refresh(markRead = false): Promise<void> {
    const epoch = refreshEpoch;
    conversations = await api.listConversations();
    if (active == null && conversations.length > 0) {
      active = conversations[0].id;
    }
    if (epoch !== refreshEpoch) return;
    lockedOut = false;
    if (active != null && identity != null) {
      const ck = await acquireKey(active);
      if (epoch !== refreshEpoch) return;
      if (ck == null) {
        lockedOut = true;
        messages = [];
        texts = new Map();
      } else {
        messages = await api.listMessages(active);
        if (epoch !== refreshEpoch) return;
        const prevIds = new Set(texts.keys());
        let fresh = 0;
        for (const message of messages) {
          if (texts.has(message.id)) continue;
          fresh += 1;
          if (message.iv === '') {
            texts.set(message.id, message.body); // pre-encryption row
            continue;
          }
          try {
            texts.set(message.id,
              await openMessage(ck, active, { blob: message.body, iv: message.iv }));
          } catch {
            texts.set(message.id, '⚠ Cannot decrypt');
          }
        }
        // Re-keyed conversation? Drop plaintexts that no longer belong.
        if (prevIds.size > 0 && fresh === messages.length) texts = new Map(texts);
        const last = messages[messages.length - 1];
        if (last != null) rememberSnippet(active, texts.get(last.id) ?? '');
        if (markRead && (fresh > 0 || prevIds.size === 0)) {
          await api.markConvoRead(active);
        }
      }
    }
    render();
  }

  // Poll for new messages while the view is attached; stop when it is not.
  // A transient failure (laptop sleep, blip) keeps polling — only the loss
  // of the session permanently stops it.
  window.clearInterval(pollTimer);
  pollTimer = window.setInterval(() => {
    if (!document.body.contains(body)) {
      window.clearInterval(pollTimer);
      return;
    }
    void refresh(true).catch((err: unknown) => {
      if (err instanceof ApiError && err.status === 401) {
        window.clearInterval(pollTimer);
      }
    });
  }, 5000);

  identity = await ensureChatIdentity(me).catch(() => null);
  if (identity == null) {
    vaultPresent = await api.getVault().catch(() => null) != null;
  }
  await refresh(true);
  clear(main);
  main.append(body);
}
