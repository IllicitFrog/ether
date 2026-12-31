// Private messages: text-app-style DMs and group chats, end-to-end encrypted
// (see chat-crypto.ts — the server stores only opaque ciphertext and wrapped
// conversation keys). Conversation keys live in eras: every bag write mints
// the next era; a member's new chat key replaces (the hard cut). A reader
// decrypts exactly the eras it holds wraps for; anything else renders sealed.
// The composer never locks: a session that cannot unwrap the newest era mints
// the replacement itself. Membership changes rotate the key: an added member
// is wrapped only for the fresh era (no history), a departed member's key
// dies at the next holder's rotation.

import { api, ApiError, saveAs, type ChatMessage, type Conversation, type KeyBagRow } from '../api';
import {
  fingerprint, makeConversationKey, openAttachment, openMessage, sealAttachment,
  sealMessage, unwrapConversationKey, wrapConversationKey,
} from '../chat-crypto';
import type { ChatIdentity } from '../chat-crypto';
import { createChatIdentity, getChatSession } from '../chat-session';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { on, state } from '../state';
import { watchUser } from '../ws';
import { presenceDot } from './presence';
import { toast } from './toast';

// Same set the tray's picker shows (kEmoji in apps/ether-tray/chat_dialog.cpp)
// — keep the two in sync.
const EMOJIS = [
  '😀', '😃', '😄', '😁', '😆', '😅', '🤣', '😂',
  '🙂', '😉', '😊', '😍', '🥰', '😘', '🤔', '🤨',
  '😐', '😴', '🤤', '😪', '🤯', '🥳', '😎', '🤓',
  '😭', '😢', '😤', '😡', '👀', '👋', '🤙', '👌',
  '✌️', '🤞', '🤟', '🤘', '👍', '👎', '👏', '🙌',
  '🙏', '💪', '❤️', '🧡', '💛', '💚', '💙', '💜',
  '🔥', '✨', '🎉', '🎊', '💯', '✅', '❌', '⚡',
  '🍕', '🍺', '☕', '🎂', '🎁', '🐱', '🐶', '🚀',
];

const SNIPPETS_KEY = 'ether-chat-snippets';

// TOFU pins for member chat keys, per conversation: the first SPKI seen is
// remembered; a different one is flagged until the user accepts the new key.
const KEY_PIN_PREFIX = 'ether.chatkeypin.';

function readSnippets(): Record<string, string> {
  try {
    return JSON.parse(sessionStorage.getItem(SNIPPETS_KEY) ?? '{}') as Record<string, string>;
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
  // sessionStorage, not localStorage: conversation previews are plaintext
  // (decrypted list previews) and must not outlive the tab on shared machines.
  sessionStorage.setItem(SNIPPETS_KEY, JSON.stringify(all));
}

function convoName(convo: Conversation, me: string): string {
  if (convo.kind === 'group') {
    return convo.title || 'Group chat';
  }
  const other = convo.members.find((m) => m.id !== me);
  return other?.username ?? 'Direct message';
}

function otherMember(convo: Conversation, me: string) {
  return convo.kind === 'dm' ? convo.members.find((m) => m.id !== me) : undefined;
}

// Group rosters live in the pane head: names joined, self marked, and past
// five members truncated into the tooltip rather than stretching the header.
function membersLabel(convo: Conversation, me: string): HTMLElement {
  const names = convo.members.map((m) => (m.id === me ? 'you' : m.username));
  const full = names.join(', ');
  const shown =
    names.length > 5 ? `${names.slice(0, 4).join(', ')} and ${names.length - 4} more` : full;
  return h('span', { class: 'p-muted', title: `Members: ${full}` }, shown);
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
// New-message picker. Build a fresh conversation: pick one or more of this
// server's users. Returns the member ids.
function newConversationDialog(): Promise<{ memberIds: string[] } | null> {
  return new Promise((resolve) => {
    void (async () => {
      const errorBox = h('div', { class: 'form-error' });
      const done = (
        value: { memberIds: string[] } | null,
      ) => {
        backdrop.remove();
        resolve(value);
      };
      const backdrop = h('div', { class: 'modal-backdrop' });
      const picks = new Set<string>();
      const pickedNames = new Map<string, string>();

      const peopleSelect = h('select', {},
        h('option', { value: '' }, 'Loading…')) as HTMLSelectElement;
      const peopleNote = h('div', { class: 'form-error' });

      const loadPeople = async () => {
        peopleNote.textContent = '';
        peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
        try {
          // Locals plus the caller's own remote friends — a remote server's directory is
          // never listed. Keyless users stay VISIBLE but disabled; E2EE needs a chat key.
          const options = [h('option', { value: '' }, 'Select a person…')];
          const people = await api.chatPeople();
          for (const person of people) {
            const chatReady = person.has_chat_key;
            options.push(h('option', { value: person.id, disabled: !chatReady },
              chatReady ? person.handle : `${person.handle} — no chat key yet`));
          }
          if (people.length === 0) {
            options.push(h('option', { value: '', disabled: true }, 'No one to chat with yet'));
          }
          peopleSelect.replaceChildren(...options);
        } catch (err) {
          peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
          peopleNote.textContent = (err as Error).message;
        }
      };

      const pickUser = (userId: string, username: string) => {
        picks.add(userId);
        pickedNames.set(userId, username);
        renderPicks();
      };

      peopleSelect.addEventListener('change', () => {
        const value = peopleSelect.value;
        if (!value) return;
        const label = peopleSelect.selectedOptions[0]?.textContent ?? value;
        pickUser(value, label);
        peopleSelect.value = '';
      });

      // --- the picks -----------------------------------------------------
      const list = h('div', { class: 'dm-user-list' });
      const renderPicks = () => {
        clear(list);
        for (const [id, name] of pickedNames) {
          const row = h('button', {
            type: 'button',
            class: 'dm-user-pick picked',
            title: 'Click to remove',
            onClick: () => {
              picks.delete(id);
              pickedNames.delete(id);
              renderPicks();
            },
          }, h('span', { class: 'avatar' }, convoInitials(name)),
            h('span', null, name), icon('check'));
          list.append(row);
        }
      };

      const form = h('form', {
        onSubmit: (event: Event) => {
          event.preventDefault();
          if (picks.size === 0) {
            errorBox.textContent = 'Pick at least one person.';
            return;
          }
          done({ memberIds: [...picks] });
        },
      },
        h('div', { class: 'field' }, h('label', null, 'User'), peopleSelect, peopleNote),
        h('div', { class: 'field' }, h('label', null, 'Added'), list),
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
      void loadPeople();
    })();
  });
}

// Single-person picker for adding a member to an existing group: one pick,
// no picks list.
function pickPersonDialog(): Promise<{ id: string; label: string } | null> {
  return new Promise((resolve) => {
    void (async () => {
      const errorBox = h('div', { class: 'form-error' });
      const done = (value: { id: string; label: string } | null): void => {
        backdrop.remove();
        resolve(value);
      };
      const backdrop = h('div', { class: 'modal-backdrop' });

      const peopleSelect = h('select', {},
        h('option', { value: '' }, 'Loading…')) as HTMLSelectElement;
      const note = h('div', { class: 'form-error' });

      const loadPeople = async (): Promise<void> => {
        note.textContent = '';
        peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
        try {
          const options = [h('option', { value: '' }, 'Select a person…')];
          const people = await api.chatPeople();
          for (const person of people) {
            const chatReady = person.has_chat_key;
            options.push(h('option', { value: person.id, disabled: !chatReady },
              chatReady ? person.handle : `${person.handle} — no chat key yet`));
          }
          if (people.length === 0) {
            options.push(h('option', { value: '', disabled: true }, 'No one to chat with yet'));
          }
          peopleSelect.replaceChildren(...options);
        } catch (err) {
          peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
          note.textContent = (err as Error).message;
        }
      };
      peopleSelect.addEventListener('change', () => {
        const value = peopleSelect.value;
        if (!value) return;
        pick(value, peopleSelect.selectedOptions[0]?.textContent ?? value);
      });
      const pick = (id: string, label: string): void => {
        done({ id, label });
      };

      const form = h('form', {
        onSubmit: (event: Event) => {
          event.preventDefault();
          errorBox.textContent = 'Pick a person.';
        },
      },
        h('div', { class: 'field' }, h('label', null, 'User'), peopleSelect, note),
        errorBox,
        h('div', { class: 'row-between' },
          h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel')));
      backdrop.append(h('div', { class: 'modal' },
        h('div', { class: 'modal-head' }, h('h2', null, 'Add member')), form));
      backdrop.addEventListener('click', (event) => {
        if (event.target === backdrop) done(null);
      });
      document.body.append(backdrop);
      void loadPeople();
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
  // Decrypted attachments: object URLs for <img>, plus blobs for downloads.
  // Sealed eras leave their attachment as a locked chip, like bodies do.
  const attUrls = new Map<string, string>();
  const attBlobs = new Map<string, { blob: Blob; name: string; mime: string }>();
  // Object URLs live only as long as the conversation they belong to:
  // revoked on switch and on unmount, or they accumulate for the tab's life.
  const revokeAttachments = (): void => {
    for (const url of attUrls.values()) URL.revokeObjectURL(url);
    attUrls.clear();
    attBlobs.clear();
  };
  // Jump-to-latest: the arrow shows when the reader scrolled up, and lights
  // when a message lands while they are away. Following the bottom only
  // happens when they are already there.
  let jumpLit = false;
  let paintedCount = 0;
  const atBottomNow = (): boolean =>
    scrollEl == null || scrollEl.scrollHeight - scrollEl.scrollTop - scrollEl.clientHeight < 80;
  const updateJump = (): void => {
    if (scrollEl == null) return;
    const bottom = atBottomNow();
    if (bottom) jumpLit = false;
    jumpBtn.classList.toggle('show', !bottom);
    jumpBtn.classList.toggle('lit', jumpLit);
  };
  // The composer's pending attachment; sealed and uploaded at send time.
  let pendingAtt: File | null = null;
  const pendingChip = h('div', { class: 'dm-att-pending' });

  const renderPending = (): void => {
    clear(pendingChip);
    if (pendingAtt == null) return;
    const remove = h('button', {
      class: 'icon-btn', type: 'button', title: 'Remove attachment',
      'aria-label': 'Remove attachment',
    }, icon('close'));
    remove.addEventListener('click', () => {
      pendingAtt = null;
      renderPending();
    });
    pendingChip.append(h('span', { class: 'dm-att-file' }, icon('file'),
      h('span', { class: 'dm-att-name' }, pendingAtt.name),
      h('span', { class: 'p-muted' }, fmtBytes(pendingAtt.size)), remove));
  };
  let focusedFor: string | null = null; // conversation the input last focused on
  let identity: ChatIdentity | null = null;
  let needsKey = false; // the account has no chat key yet
  let pollTimer = 0;
  // Unwrapped conversation keys, per conversation id and key era. Sends go
  // out under the newest era held; readers decrypt per message era.
  const eraKeys = new Map<string, Map<number, CryptoKey>>();

  // ---- key management ------------------------------------------------------------

  const myBagsOf = (bags: KeyBagRow[]): KeyBagRow[] =>
    bags.filter((bag) => bag.user_id === me);

  // Unwraps every bag addressed to me into the era map. False when none of
  // them opens with this session's identity.
  async function unwrapMyEras(cid: string, bags: KeyBagRow[]): Promise<boolean> {
    if (identity == null) return false;
    const mine = myBagsOf(bags);
    const eras = eraKeys.get(cid) ?? new Map<number, CryptoKey>();
    // The member map only backfills older payloads without wrapped_by_key.
    const byUser = mine.some((bag) => bag.wrapped_by_key === '' && !eras.has(bag.generation))
      ? new Map((await api.listMemberKeys(cid)).map((key) => [key.user_id, key] as const))
      : new Map<string, { user_id: string; username: string; public_key: string }>();
    let any = eras.size > 0;
    for (const bag of mine) {
      if (eras.has(bag.generation)) {
        continue;
      }
      // The bag carries its wrapper's key: eras wrapped by someone who has
      // since left (their wraps outlive their membership) still open.
      const wrapperKey = bag.wrapped_by_key !== ''
        ? bag.wrapped_by_key
        : byUser.get(bag.wrapped_by)?.public_key;
      if (wrapperKey == null) continue;
      try {
        eras.set(bag.generation, await unwrapConversationKey(
          { blob: bag.blob, iv: bag.iv }, wrapperKey, identity.privateKey, cid));
        any = true;
      } catch {
        // A wrap sealed by a since-rotated identity is gone for good.
      }
    }
    eraKeys.set(cid, eras);
    return any;
  }

  // Wraps `ck` for every member identity and writes it as a new era,
  // replacing whatever is there. Returns the era the server assigned (null
  // when another writer landed first).
  async function writeEra(cid: string, ck: CryptoKey, mode: 'replace' | 'extend' = 'replace'):
    Promise<number | null> {
    if (identity == null) return null;
    try {
      const memberKeys = await api.listMemberKeys(cid);
      if (memberKeys.length === 0) return null;
      const bags = [];
      for (const member of memberKeys) {
        const sealed = await wrapConversationKey(ck, member.public_key, identity.privateKey, cid);
        bags.push({ user_id: member.user_id, blob: sealed.blob, iv: sealed.iv });
      }
      return await api.putConversationKeys(cid, bags, mode);
    } catch (err) {
      if ((err as { status?: number }).status === 409) return null; // another era landed first
      throw err;
    }
  }

  // Fresh key, new era, every current member: an added member reads only
  // forward, a departed member's held key dies here. Raced writes are
  // adopted via the unwrap below.
  async function rotateEra(cid: string): Promise<void> {
    if (identity == null) return;
    const held = eraKeys.get(cid);
    if (held == null || held.size === 0) return;
    const ck = await makeConversationKey();
    await writeEra(cid, ck, 'extend');
    eraKeys.delete(cid);
    await unwrapMyEras(cid, await api.listConversationKeys(cid));
  }

  // Adds a member, then immediately rotates: the newcomer is wrapped only
  // for the fresh era, so joining never grants history.
  async function addMember(cid: string, userId: string): Promise<void> {
    await api.addConversationMember(cid, userId);
    await rotateEra(cid);
  }

  // The conversation key for the newest era this session holds, recovering
  // the wraps once per activation. When nothing opens, this session mints
  // the replacement era itself: someone changed their chat key, or the
  // conversation gained a member no holder wrapped yet. One rule, no
  // lockout: the composer is always live.
  async function ensureConversationKey(cid: string): Promise<CryptoKey | null> {
    if (identity == null) return null;
    const held = eraKeys.get(cid);
    if (held != null && held.size > 0) return held.get(Math.max(...held.keys())) ?? null;
    const bags = await api.listConversationKeys(cid);
    await unwrapMyEras(cid, bags);
    const eras = eraKeys.get(cid) ?? new Map<number, CryptoKey>();
    if (eras.size > 0) return eras.get(Math.max(...eras.keys())) ?? null;
    // Nobody's wraps speak to this session: replace with a fresh era.
    for (let attempt = 0; attempt < 2; attempt += 1) {
      const ck = await makeConversationKey();
      const era = await writeEra(cid, ck);
      if (era != null) {
        eraKeys.set(cid, new Map([[era, ck]]));
        return ck;
      }
      // Another member wrote the era first: fetch and adopt it.
      const fresh = await api.listConversationKeys(cid);
      await unwrapMyEras(cid, fresh);
      const adopted = eraKeys.get(cid) ?? new Map<number, CryptoKey>();
      if (adopted.size > 0) return adopted.get(Math.max(...adopted.keys())) ?? null;
    }
    return null;
  }

  // ---- view ----------------------------------------------------------------------

  const input = h('input', {
    type: 'text', placeholder: 'Type a message…',
  }) as HTMLInputElement;
  const jumpBtn = h('button', {
    class: 'dm-jump', type: 'button', title: 'Go to the latest message',
    'aria-label': 'Go to the latest message',
  }, icon('chevronDown'));
  jumpBtn.addEventListener('click', () => {
    if (scrollEl != null) scrollEl.scrollTo({ top: scrollEl.scrollHeight, behavior: 'smooth' });
  });
  const send = (): void => {
    const text = input.value.trim();
    const cid = active;
    if (!cid || text.length > 8192) return;
    if (text === '' && pendingAtt == null) return;
    const eras = eraKeys.get(cid);
    if (eras == null || eras.size === 0) return;
    const era = Math.max(...eras.keys());
    const ck = eras.get(era);
    if (ck == null) return;
    // One owner per attachment: pendingAtt is captured and released
    // synchronously, or a second Enter mid-upload would upload the file twice.
    const att = pendingAtt;
    pendingAtt = null;
    // Clear the input only once the send landed: a failed request must not
    // eat the user's text.
    void (async () => {
      let landed = false;
      const land = async (key: CryptoKey, gen: number): Promise<boolean> => {
        try {
          let attachmentId: string | undefined;
          if (att != null) {
            const bytes = new Uint8Array(await att.arrayBuffer());
            const sealedAtt = await sealAttachment(key, cid, bytes);
            attachmentId = await api.uploadChatAttachment(cid, {
              name: att.name,
              mime: att.type || 'application/octet-stream',
              iv: sealedAtt.iv,
              data: sealedAtt.blob,
              key_generation: gen,
            });
          }
          const sealed = await sealMessage(key, cid, text);
          await api.sendMessage(cid, sealed.blob, sealed.iv, gen, attachmentId);
          if (att != null) renderPending(); // the chip now shows any newer pick
          landed = true;
          return true;
        } catch (err) {
          if (!(err instanceof ApiError && err.status === 400)) throw err;
          return false; // the era moved under us: caller retries on the new one
        }
      };
      try {
        if (await land(ck, era)) {
          input.value = '';
          await refresh(true);
          return;
        }
        // Someone cut or extended while we typed: the server refuses the
        // stale era. Adopt the current one and send once more.
        eraKeys.delete(cid);
        const fresh = await ensureConversationKey(cid);
        const eras2 = eraKeys.get(cid);
        const era2 = eras2 != null && eras2.size > 0 ? Math.max(...eras2.keys()) : null;
        if (fresh == null || era2 == null) throw new Error('chat key unavailable');
        if (await land(fresh, era2)) {
          input.value = '';
          await refresh(true);
          return;
        }
        toast('The chat key changed — try again', 'error');
      } catch (err) {
        toast((err as Error).message, 'error');
      } finally {
        // Nothing landed: hand the file back so the user can retry.
        if (!landed && att != null && pendingAtt == null) {
          pendingAtt = att;
          renderPending();
        }
      }
    })();
  };
  input.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter') {
      ev.preventDefault();
      send();
    }
  });
  // Pasted images (screenshots) become the pending attachment directly.
  input.addEventListener('paste', (ev) => {
    for (const item of ev.clipboardData?.items ?? []) {
      if (item.kind !== 'file') continue;
      const file = item.getAsFile();
      if (file == null) continue;
      ev.preventDefault();
      if (file.size > 8 * 1024 * 1024) {
        toast('Attachments hold up to 8 MiB', 'error');
        return;
      }
      pendingAtt = file;
      renderPending();
      input.focus();
      return;
    }
  });
  const sendBtn = h('button', { class: 'btn primary dm-send', title: 'Send' }, icon('send'));
  sendBtn.addEventListener('click', send);

  const emojiBtn = h('button', { class: 'btn ghost dm-emoji-btn', type: 'button', title: 'Emoji' }, '😀');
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
  // A click anywhere outside the picker (or its button) closes it.
  const awayClick = (ev: MouseEvent): void => {
    if (!emojiOpen) return;
    const target = ev.target as Node;
    if (emojiPicker.contains(target) || emojiBtn.contains(target)) return;
    emojiOpen = false;
    emojiPicker.classList.remove('open');
  };
  document.addEventListener('click', awayClick);

  // The pane skeleton (head + composer) persists across poll refreshes;
  // only the .dm-scroll region is repainted, so the composer never detaches
  // and focus cannot be stolen by a rebuild.
  // Initial content: a fresh account has no conversation to auto-select, so
  // the pane must carry its placeholder from the start.
  let paneEl: HTMLElement = h('div', { class: 'dm-pane empty' },
    h('div', { class: 'dm-empty' }, icon('ether'),
      h('p', null, 'Pick a conversation',
        h('span', { class: 'p-muted' }, ' or start a new one.'))));
  let paneFor: string | null = null;
  let paneEras = -1;
  let scrollEl: HTMLElement | null = null;

  let paintedSig = '';
  let paintedActive: string | null = null;

  const paintMessages = () => {
    if (scrollEl == null) return;
    const convo = conversations.find((c) => c.id === active);
    if (convo == null) return;
    const isGroup = convo.kind === 'group';
    // A quiet poll repaints nothing: tearing down the rows would kill text
    // selection and yank the scroll while the reader is mid-click.
    const lastMsg = messages[messages.length - 1];
    const sig = `${active}:${messages.length}:${lastMsg?.id ?? ''}:${texts.size}:${attUrls.size}:${convo.members.map((m) => m.read_at).join()}`;
    if (sig === paintedSig) return;
    // Opening a conversation always lands on the latest message; arrivals
    // only pin the bottom when the reader is already there.
    const switched = paintedActive !== active;
    paintedActive = active;
    paintedSig = sig;
    const grew = messages.length > paintedCount;
    paintedCount = messages.length;
    const away = !atBottomNow();
    if (grew && away) jumpLit = true;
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
    // Sealed: eras this session holds no wrap for. They always form the top
    // prefix (eras only move forward), so one divider above the locked run
    // tells the whole story.
    let firstSealed = -1;
    for (let i = 0; i < messages.length; i += 1) {
      if (texts.get(messages[i].id) == null) {
        firstSealed = i;
        break;
      }
    }
    const messageRow = (message: ChatMessage) => {
      const text = texts.get(message.id);
      const att = message.attachment;
      let attEl: HTMLElement | null = null;
      if (att != null) {
        const url = attUrls.get(att.id);
        if (url != null && att.mime.startsWith('image/')) {
          attEl = h('img', { class: 'dm-att-img', src: url, alt: att.name });
        } else if (url != null) {
          const dl = h('button', {
            class: 'icon-btn dm-att-dl', type: 'button', title: 'Download',
            'aria-label': `Download ${att.name}`,
          }, icon('download'));
          dl.addEventListener('click', () => {
            const entry = attBlobs.get(att.id);
            if (entry != null) {
              void saveAs(entry.name || att.name,
                async () => new Response(entry.blob, {
                  headers: { 'Content-Type': entry.mime },
                }));
            }
          });
          attEl = h('span', { class: 'dm-att-file' }, icon('file'),
            h('span', { class: 'dm-att-name' }, att.name),
            h('span', { class: 'p-muted' }, fmtBytes(att.size)), dl);
        } else {
          attEl = h('span', { class: 'dm-att-file dm-sealed' }, icon('lock'),
            h('span', { class: 'dm-att-name' }, att.name));
        }
      }
      const bubble = h('div', { class: 'dm-bubble' },
        isGroup && message.sender_id !== me
          ? h('span', { class: 'dm-sender' }, message.sender_username ?? '')
          : null,
        attEl,
        text != null
          ? h('span', { class: 'dm-text' }, text)
          : h('span', { class: 'dm-text dm-sealed' }, icon('lock'), ' Sealed'),
        h('span', { class: 'dm-time' }, timeShort(message.created_at)),
        message.sender_id === me && text != null && seen(message.created_at)
          ? h('span', { class: 'dm-seen', title: 'Seen' }, icon('check'))
          : null);
      return h('div', { class: `dm-row${message.sender_id === me ? ' mine' : ''}` }, bubble);
    };
    // Autoscroll only pins the view when the reader is already at (or near)
    // the bottom — yanking to the end on every tick fought anyone reading
    // history. Typing always counts as being at the bottom.
    const typing = document.activeElement === input;
    const nearBottom =
      typing || scrollEl.scrollHeight - scrollEl.scrollTop - scrollEl.clientHeight < 80;
    const rows: HTMLElement[] = [];
    if (messages.length === 0) {
      rows.push(h('div', { class: 'dm-empty p-muted' }, 'No messages yet — say hi 👋'));
    } else {
      if (firstSealed >= 0) {
        rows.push(h('div', { class: 'dm-era-divider' },
          icon('lock'),
          h('span', null,
            'Earlier messages are sealed — the chat key changed')));
      }
      for (let i = firstSealed < 0 ? 0 : firstSealed; i < messages.length; i += 1) {
        rows.push(messageRow(messages[i]));
      }
    }
    const el = scrollEl;
    el.replaceChildren(...rows);
    if (switched || nearBottom) {
      el.scrollTop = el.scrollHeight;
    }
    if (switched) {
      // Font/emoji swaps and image decodes reflow a long transcript after
      // the first paint, drifting the view off the end; keep pinning briefly
      // so an opened chat ends at its latest, then manual scrolling wins.
      const until = performance.now() + 400;
      const pin = (): void => {
        el.scrollTop = el.scrollHeight;
        if (performance.now() < until) {
          requestAnimationFrame(pin);
        }
      };
      requestAnimationFrame(pin);
    }
    updateJump();
  };

  // Per-member key fingerprints for out-of-band comparison — the one check
  // that keeps the server-trusted key distribution honest.
  async function verifyKeysDialog(cid: string, title: string): Promise<void> {
    const rows: HTMLElement[] = [];
    for (const member of await api.listMemberKeys(cid)) {
      let code = 'unreadable';
      try {
        code = await fingerprint(member.public_key);
      } catch {
        /* the server stored junk: show it as unreadable */
      }
      const row = h('div', { class: 'field' },
        h('strong', null, member.user_id === me ? `${member.username} (you)` : member.username),
        h('code', { class: 'p-muted' }, code));
      // TOFU pin: remember the first key seen per member. A different one is
      // shown loud; only an explicit click re-pins it.
      const pinKey = `${KEY_PIN_PREFIX}${cid}.${member.user_id}`;
      const pinned = localStorage.getItem(pinKey);
      if (pinned == null) {
        if (member.public_key) localStorage.setItem(pinKey, member.public_key);
      } else if (pinned !== member.public_key) {
        const accept = h('button', { class: 'btn danger', type: 'button' },
          'I verified this key in person');
        const warning = h('div', { class: 'form-error' },
          '⚠ Key changed since first seen — verify out-of-band before trusting it. ', accept);
        accept.addEventListener('click', () => {
          localStorage.setItem(pinKey, member.public_key);
          accept.disabled = true;
          warning.textContent = 'New key pinned.';
        });
        row.append(warning);
      }
      rows.push(row);
    }
    const backdrop = h('div', { class: 'modal-backdrop' });
    const done = (): void => {
      backdrop.remove();
    };
    const close = h('button', { class: 'btn primary', type: 'button' }, 'Done');
    close.addEventListener('click', done);
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, `Verify keys — ${title}`)),
      h('p', { class: 'p-muted' },
        'Compare these codes with each member over a channel other than this chat ',
        '(in person, a call). Matching codes mean nobody has swapped a key in between.'),
      ...rows,
      h('div', { class: 'row-between' }, h('span', null), close)));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done();
    });
    document.body.append(backdrop);
  }

  const buildPane = (convo: Conversation) => {
    const isGroup = convo.kind === 'group';
    const leave = h('button', {
      class: 'icon-btn danger',
      title: convo.kind === 'group' ? 'Leave group' : 'Delete conversation',
    }, icon('trash'));
    leave.addEventListener('click', async () => {
      try {
        await api.leaveConversation(convo.id);
        eraKeys.delete(convo.id);
        revokeAttachments();
        toast('Left the conversation', 'success');
        active = null;
        refreshEpoch += 1;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    // The attach button rides the composer; pendingChip + renderPending are
    // view-scope so the send path can clear the chip.
    const fileInput = h('input', { type: 'file', class: 'hidden' }) as HTMLInputElement;
    const attachBtn = h('button', {
      class: 'btn ghost dm-attach-btn', type: 'button', title: 'Attach a file',
      'aria-label': 'Attach a file',
    }, icon('paperclip'));
    attachBtn.addEventListener('click', () => fileInput.click());
    fileInput.addEventListener('change', () => {
      const file = fileInput.files?.[0];
      fileInput.value = '';
      if (file == null) return;
      if (file.size > 8 * 1024 * 1024) {
        toast('Attachments hold up to 8 MiB', 'error');
        return;
      }
      pendingAtt = file;
      renderPending();
      input.focus();
    });
    const composer = h('div', { class: 'dm-input-row' },
      emojiPicker, emojiBtn, attachBtn, input, sendBtn);
    scrollEl = h('div', { class: 'dm-scroll' });
    paneFor = convo.id;
    const eras = eraKeys.get(convo.id);
    paneEras = eras?.size ?? 0;
    // Group growth: pick a person, then extend the current era to them (the
    // server only holds blobs, so a session holding the key does the wrap).
    const addBtn = isGroup ? h('button', {
      class: 'icon-btn', title: 'Add member',
    }, icon('plus')) : null;
    if (addBtn != null) {
      addBtn.addEventListener('click', async () => {
        const picked = await pickPersonDialog();
        if (picked == null || picked.id === me) return;
        try {
          await addMember(convo.id, picked.id);
          toast(`Added ${picked.label}`, 'success');
          refreshEpoch += 1;
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
    }
    // Key verification rides every conversation: fingerprints for out-of-band
    // comparison are how the E2EE stays honest against a swapping server.
    const verifyBtn = h('button', {
      class: 'icon-btn', title: 'Verify member keys',
      'aria-label': 'Verify member keys',
    }, icon('shield'));
    verifyBtn.addEventListener('click', () => {
      void verifyKeysDialog(convo.id, convoName(convo, me)).catch(
        (err) => toast((err as Error).message, 'error'));
    });
    const pane = h('div', { class: 'dm-pane' },
      h('div', { class: 'dm-head' },
        h('span', { class: 'avatar' }, convoInitials(convoName(convo, me))),
        h('div', { class: 'dm-head-info' },
          h('strong', null, convoName(convo, me),
            // A DM's dot belongs to the other person; a group speaks as a whole.
            presenceDot(otherMember(convo, me)?.presence ?? '')),
          isGroup ? membersLabel(convo, me) : ''),
        verifyBtn,
        ...(addBtn != null ? [addBtn] : []),
        leave),
      scrollEl,
      pendingChip,
      composer,
      jumpBtn);
    renderPending();
    paintMessages();
    return pane;
  };

  const emptyPane = () => {
    paneFor = null;
    paneEras = -1;
    scrollEl = null;
    return h('div', { class: 'dm-pane empty' },
      h('div', { class: 'dm-empty' }, icon('ether'),
        h('p', null, 'Pick a conversation',
          h('span', { class: 'p-muted' }, ' or start a new one.'))));
  };

  const listEl = h('div', { class: 'dm-list' });
  // The split wrapper persists for the view's lifetime: a full-page refresh
  // re-runs render() before mount, and rebuilding it bare here would strip
  // the wrapper the layout CSS is keyed on.
  const splitEl = h('div', { class: 'msgs-split' });

  const render = () => {
    const list = listEl;
    list.replaceChildren();
    const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New message');
    newBtn.addEventListener('click', async () => {
      const picked = await newConversationDialog();
      if (!picked || identity == null) return;
      try {
        const convo = await api.createConversation(picked.memberIds, '');
        // Seed an era only for a brand-new conversation: the create dedupes
        // to an existing DM whose eras stand, and a replace here would cut
        // its whole history.
        if ((await api.listConversationKeys(convo.id)).length === 0) {
          const ck = await makeConversationKey();
          const era = await writeEra(convo.id, ck);
          if (era != null) {
            eraKeys.set(convo.id, new Map([[era, ck]]));
          }
        }
        active = convo.id;
        revokeAttachments();
        refreshEpoch += 1;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    list.append(h('div', { class: 'dm-list-head' },
      h('h1', { class: 'page-title' }, 'Messages'), identity != null ? newBtn : null));
    if (needsKey) {
      const createBtn = h('button', { class: 'btn primary' }, 'Create your chat key');
      createBtn.addEventListener('click', async () => {
        identity = await createChatIdentity(me).catch(() => null);
        needsKey = identity == null;
        await refresh();
      });
      list.append(h('div', { class: 'empty-state' }, icon('lock'),
        h('strong', null, 'Create your chat key'),
        h('span', { class: 'drop-hint' },
          'One ECDH key seals your chats end-to-end. Generate it from your vault once — ',
          'nobody can message this account until it exists.'),
        createBtn));
    } else if (identity == null) {
      // The session prompt was dismissed; chat stays gated on the vault.
      const unlockBtn = h('button', { class: 'btn primary' }, 'Unlock chat');
      unlockBtn.addEventListener('click', async () => {
        await loadIdentity();
        await refresh();
      });
      list.append(h('div', { class: 'empty-state' }, icon('lock'),
        h('strong', null, 'Chat is locked'),
        h('span', { class: 'drop-hint' },
          'Unlock your vault to load your chat key for this session.'),
        unlockBtn));
    }
    if (identity != null && conversations.length === 0) {
      list.append(h('div', { class: 'empty-state' }, icon('ether'),
        h('strong', null, 'No conversations yet'),
        h('span', { class: 'drop-hint' }, 'Start a direct message or a group chat.')));
    }
    const snippets = identity != null ? readSnippets() : {};
    // Without a session the list stops here: the guidance above replaces it.
    if (identity == null) {
      splitEl.replaceChildren(list, emptyPane());
      return;
    }
    for (const convo of conversations) {
      const row = h('div', {
        class: `dm-item${convo.id === active ? ' active' : ''}`,
        role: 'button',
        tabindex: '0',
        title: convo.kind === 'group'
          ? `Members: ${convo.members.map((m) => (m.id === me ? 'you' : m.username)).join(', ')}`
          : undefined,
        onClick: () => {
          if (convo.id !== active) revokeAttachments();
          active = convo.id;
          refreshEpoch += 1;
          void refresh();
        },
      },
        h('span', { class: `avatar${convo.unread > 0 ? ' unread' : ''}` },
          convoInitials(convoName(convo, me))),
        h('div', { class: 'dm-item-info' },
          h('span', { class: `dm-item-name${convo.unread > 0 ? ' bold' : ''}` },
            convoName(convo, me),
            presenceDot(otherMember(convo, me)?.presence ?? '')),
          h('span', { class: 'p-muted dm-item-snippet' },
            snippets[convo.id]?.slice(0, 40)
            ?? (convo.last_at ? '🔒 Encrypted message' : 'No messages yet'))),
        convo.unread > 0
          ? h('span', { class: 'dm-unread-badge' }, String(convo.unread))
          : h('span', { class: 'p-muted dm-item-time' }, timeShort(convo.last_at)));
      list.append(row);
    }
    // The pane is rebuilt only when the conversation (or its held eras)
    // changes; a poll repaints the messages region in place, so the composer
    // never detaches and typing focus survives every tick.
    const wantPaneFor = active != null ? active : null;
    const eras = wantPaneFor != null ? eraKeys.get(wantPaneFor)?.size ?? 0 : -1;
    if (paneFor !== wantPaneFor || paneEras !== eras || paneEl == null) {
      const convo = wantPaneFor != null
        ? conversations.find((c) => c.id === wantPaneFor)
        : null;
      paneEl = convo != null ? buildPane(convo) : emptyPane();
      splitEl.replaceChildren(list, paneEl);
      // Grab focus only on a real conversation switch — unconditional focus
      // yanked the caret out of open dialogs every poll tick.
      if (convo != null && active !== focusedFor) {
        focusedFor = active;
        input.focus();
      }
    } else {
      paintMessages();
    }
  };

  // Bumped whenever the active conversation changes: an in-flight refresh
  // for a previous conversation must not paint under the new one.
  let refreshEpoch = 0;
  let refreshInFlight = false;

  // Decrypts the fetched messages under their eras. A body that stays
  // unreadable simply has no entry in `texts` — paintMessages renders it
  // sealed. Returns true when some message is tagged an era this session
  // holds no wrap for — the sign of a mid-session cut worth adopting.
  // A decrypt FAILURE under a held era (corrupt body) is not: refetching
  // cannot help, so it must not trigger anything.
  async function decryptMessages(cid: string): Promise<boolean> {
    const eras = eraKeys.get(cid) ?? new Map<number, CryptoKey>();
    let missingEra = false;
    for (const message of messages) {
      if (!texts.has(message.id)) {
        const ck = eras.get(message.key_generation);
        if (ck == null) {
          missingEra = true;
          continue;
        }
        try {
          texts.set(message.id,
            await openMessage(ck, cid, { blob: message.body, iv: message.iv }));
        } catch {
          texts.delete(message.id);
        }
      }
      // Independent of `texts`: revokeAttachments() drops every URL on a
      // conversation switch while the decrypted bodies stay cached, and the
      // images must come back on the next refresh regardless.
      const att = message.attachment;
      if (att == null || attUrls.has(att.id)) continue;
      // Attachments record the era they were sealed under (null is legacy —
      // the body's era); unwrap with that key, not the body's.
      const attKey = eras.get(message.attachment_key_generation ?? message.key_generation);
      if (attKey == null) continue; // no wrap for it: stays a locked chip
      try {
        const raw = await api.getChatAttachment(att.id);
        const bytes = await openAttachment(attKey, cid, { blob: raw.data, iv: raw.iv });
        const blob = new Blob([bytes], { type: att.mime || raw.mime || 'application/octet-stream' });
        attUrls.set(att.id, URL.createObjectURL(blob));
        attBlobs.set(att.id, { blob, name: att.name || raw.name, mime: blob.type });
      } catch {
        // Sealed or corrupt: the row stays a locked chip like the body does.
      }
    }
    return missingEra;
  }

  async function refresh(markRead = false): Promise<void> {
    const epoch = refreshEpoch;
    conversations = await api.listConversations();
    if (active == null && conversations.length > 0) {
      active = conversations[0].id;
    }
    if (epoch !== refreshEpoch) return;
    if (active != null && identity != null) {
      await ensureConversationKey(active);
      if (epoch !== refreshEpoch) return;
      // Membership changed without a rotation: re-key so the departed
      // member's held key stops decrypting the future.
      const activeConvo = conversations.find((c) => c.id === active);
      if (activeConvo != null && activeConvo.keys_stale) {
        await rotateEra(active);
        if (epoch !== refreshEpoch) return;
      }
      messages = await api.listMessages(active);
      if (epoch !== refreshEpoch) return;
      const prevIds = new Set(texts.keys());
      const missingEra = await decryptMessages(active);
      if (epoch !== refreshEpoch) return;
      if (missingEra) {
        // Someone rewrote the eras mid-session: adopt the new wraps — but
        // only re-decrypt when the refetch actually yields a new era, or a
        // message we simply cannot open would churn this path every tick.
        const bags = await api.listConversationKeys(active);
        const before = eraKeys.get(active)?.size ?? 0;
        await unwrapMyEras(active, bags);
        if ((eraKeys.get(active)?.size ?? 0) > before) {
          texts = new Map();
          if (epoch !== refreshEpoch) return;
          await decryptMessages(active);
          if (epoch !== refreshEpoch) return;
        }
      }
      const last = messages[messages.length - 1];
      if (last != null) rememberSnippet(active, texts.get(last.id) ?? '');
      // Mark read only when this pass actually saw something new — a quiet
      // poll tick with no fresh arrivals must not reset the unread badge.
      const freshCount =
        messages.filter((m) => !prevIds.has(m.id) && texts.has(m.id)).length;
      if (markRead && (freshCount > 0 || (prevIds.size === 0 && messages.length > 0))) {
        await api.markConvoRead(active);
      }
    }
    render();
  }

  async function loadIdentity(): Promise<void> {
    const result = await getChatSession(me).catch(() => null);
    identity = result?.kind === 'ready' ? result.identity : null;
    needsKey = result?.kind === 'none';
  }

  await loadIdentity();
  await refresh(true);
  // Seed the wrapper once: later renders mutate listEl/paneEl in place, so
  // a fresh account whose pane never "rebuilds" still shows the skeleton.
  splitEl.replaceChildren(listEl, paneEl);
  body.replaceChildren(splitEl);
  clear(main);
  main.append(body);
  // Server push over the events socket: a chat ping refreshes immediately.
  // The poll stays as the fallback path (socket down, missed frame).
  watchUser();
  const offChat = on('chat', () => {
    // Same swallow-as-the-poll semantics: a push-triggered refresh that
    // fails (network blip) must not surface as an unhandled rejection; the
    // next poll or push retries.
    if (document.body.contains(body)) void refresh(true).catch(() => {});
  });
  const offNav = on('nav-away', () => {
    offChat();
    offNav();
    document.removeEventListener('click', awayClick);
    revokeAttachments();
  });
  // Poll for new messages only AFTER the view is attached: starting the
  // interval before the long identity setup let its first tick (2s, slow
  // link) find body detached and silence the view until the next mount.
  // The poll carries messages only — key eras are fetched on activation and
  // on decrypt failure, not every tick.
  window.clearInterval(pollTimer);
  pollTimer = window.setInterval(() => {
    if (!document.body.contains(body)) {
      window.clearInterval(pollTimer);
      return;
    }
    // A slow tick must not stack overlapping fetches.
    if (refreshInFlight) {
      return;
    }
    refreshInFlight = true;
    void refresh(true)
      .catch((err: unknown) => {
        if (err instanceof ApiError && err.status === 401) {
          window.clearInterval(pollTimer);
        }
      })
      .finally(() => {
        refreshInFlight = false;
      });
  }, 2000);
}
