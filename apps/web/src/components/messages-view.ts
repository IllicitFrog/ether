// Private messages: text-app-style DMs and group chats, end-to-end encrypted
// (see chat-crypto.ts — the server stores only opaque ciphertext and wrapped
// conversation keys). Conversation keys live in eras: every bag write mints
// the next era; membership additions extend (old eras stay), a member's new
// chat key replaces (the hard cut — messages sealed under earlier eras lock
// for everyone). A reader decrypts exactly the eras it holds wraps for;
// anything else renders as a sealed placeholder with a divider above. The
// composer never locks: a session that cannot unwrap the newest era mints the
// replacement itself.

import { api, ApiError, type ChatMessage, type Conversation, type KeyBagRow } from '../api';
import {
  makeConversationKey, openMessage, sealMessage, unwrapConversationKey,
  wrapConversationKey,
} from '../chat-crypto';
import type { ChatIdentity } from '../chat-crypto';
import { createChatIdentity, getChatSession } from '../chat-session';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { on, state } from '../state';
import { watchUser } from '../ws';
import { presenceDot } from './presence';
import { toast } from './toast';

const EMOJIS = [
  '😀', '😂', '😊', '😍', '🤔', '😎', '😢', '😡',
  '👍', '👎', '❤️', '🎉', '🙏', '🔥', '✨', '💯',
  '😅', '🤝', '😴', '🤤', '👀', '🤗', '😇', '🥳',
];

const SNIPPETS_KEY = 'ether-chat-snippets';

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

// New-message picker. Build a fresh conversation: a domain dropdown (local
// by default, then direct friends) with a people list per domain, a group
// dropdown (sharing groups) that pre-fills its members, and name@host for
// someone not added yet. Returns the member ids.
function newConversationDialog(
  resolveHandle: (handle: string) => Promise<{ id: string; username: string }>,
): Promise<{ memberIds: string[] } | null> {
  return new Promise((resolve) => {
    void (async () => {
      let domains: Array<{ domain: string; label: string }> = [{ domain: '', label: 'Local' }];
      try {
        domains = await api.chatDomains();
      } catch {
        // federation off: local-only is still fully usable
      }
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

      // --- user door: domain dropdown, then the people of that domain -----
      // Local domain: this server's users. A friend domain: that server's
      // own user list, fetched live through the federation directory —
      // picking one resolves them into a shadow and starts the chat.
      const domainSelect = h('select', {},
        ...domains.map((d) => h('option', { value: d.domain }, d.label))) as HTMLSelectElement;
      const peopleSelect = h('select', {},
        h('option', { value: '' }, 'Loading…')) as HTMLSelectElement;
      const peopleNote = h('div', { class: 'form-error' });

      const loadPeople = async () => {
        const domain = domainSelect.value;
        peopleNote.textContent = '';
        peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
        try {
          if (domain === '') {
            const users = await api.listUsers('');
            const options = [h('option', { value: '' }, 'Select a person…')];
            for (const user of users) {
              options.push(h('option', { value: user.id }, user.username));
            }
            peopleSelect.replaceChildren(...options);
            return;
          }
          const people = await api.chatPeople(domain);
          const options = [h('option', { value: '' }, 'Select a person…')];
          for (const handle of people) {
            options.push(h('option', { value: `__handle__:${handle}` }, handle));
          }
          options.push(h('option', { value: '__handle__' }, 'Add someone new by name@domain…'));
          peopleSelect.replaceChildren(...options);
        } catch (err) {
          peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
          peopleNote.textContent = (err as Error).message;
        }
      };
      domainSelect.addEventListener('change', () => void loadPeople());

      const pickUser = async (userId: string, username: string) => {
        picks.add(userId);
        pickedNames.set(userId, username);
        renderPicks();
      };

      peopleSelect.addEventListener('change', () => {
        const value = peopleSelect.value;
        if (!value) return;
        if (value === '__handle__') {
          handleInput.classList.remove('hidden');
          handleInput.focus();
          return;
        }
        if (value.startsWith('__handle__:')) {
          // A person from a friend server: resolving creates the shadow and
          // returns a normal member id.
          const handle = value.slice('__handle__:'.length);
          void (async () => {
            peopleSelect.setAttribute('disabled', 'true');
            try {
              const user = await resolveHandle(handle);
              await pickUser(user.id, handle);
              toast(`Added ${handle}`, 'success');
            } catch (err) {
              toast((err as Error).message, 'error');
            } finally {
              peopleSelect.removeAttribute('disabled');
              peopleSelect.value = '';
            }
          })();
          return;
        }
        const label =
          peopleSelect.selectedOptions[0]?.textContent ?? value;
        void pickUser(value, label);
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

      // --- handle entry for someone new on a friend domain ---------------
      const handleInput = h('input', {
        type: 'text',
        class: 'hidden',
        placeholder: domains.length > 1 ? `name@${domains[1].domain}` : 'name@friend-domain',
      }) as HTMLInputElement;
      const remoteNote = h('div', { class: 'form-error' });
      const pickHandle = async () => {
        const handle = handleInput.value.trim();
        if (!handle) return;
        remoteNote.textContent = '';
        handleInput.setAttribute('disabled', 'true');
        try {
          const user = await resolveHandle(handle);
          await pickUser(user.id, handle);
          handleInput.value = '';
          handleInput.classList.add('hidden');
        } catch (err) {
          remoteNote.textContent = (err as Error).message;
        } finally {
          handleInput.removeAttribute('disabled');
        }
      };
      handleInput.addEventListener('keydown', (event) => {
        if ((event as KeyboardEvent).key === 'Enter') {
          event.preventDefault();
          void pickHandle();
        }
      });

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
        // No friends in config: no domain box, just the local user list.
        h('div', { class: 'grid-2' },
          ...(domains.length > 1
            ? [h('div', { class: 'field' }, h('label', null, 'Domain'), domainSelect)]
            : []),
          h('div', { class: 'field' }, h('label', null, 'User'), peopleSelect, handleInput,
            remoteNote)),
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

// Single-person picker for adding a member to an existing group: same data
// sources as the new-message dialog, one pick, no picks list.
function pickPersonDialog(
  resolveHandle: (handle: string) => Promise<{ id: string; username: string }>,
): Promise<{ id: string; label: string } | null> {
  return new Promise((resolve) => {
    void (async () => {
      let domains: Array<{ domain: string; label: string }> = [{ domain: '', label: 'Local' }];
      try {
        domains = await api.chatDomains();
      } catch {
        // federation off: local-only is still fully usable
      }
      const errorBox = h('div', { class: 'form-error' });
      const done = (value: { id: string; label: string } | null): void => {
        backdrop.remove();
        resolve(value);
      };
      const backdrop = h('div', { class: 'modal-backdrop' });

      const domainSelect = h('select', {},
        ...domains.map((d) => h('option', { value: d.domain }, d.label))) as HTMLSelectElement;
      const peopleSelect = h('select', {},
        h('option', { value: '' }, 'Loading…')) as HTMLSelectElement;
      const handleInput = h('input', {
        type: 'text', class: 'hidden',
        placeholder: domains.length > 1 ? `name@${domains[1].domain}` : 'name@friend-domain',
      }) as HTMLInputElement;
      const note = h('div', { class: 'form-error' });

      const pick = async (id: string, label: string): Promise<void> => {
        done({ id, label });
      };

      const loadPeople = async (): Promise<void> => {
        const domain = domainSelect.value;
        note.textContent = '';
        peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
        try {
          const options = [h('option', { value: '' }, 'Select a person…')];
          if (domain === '') {
            for (const user of await api.listUsers('')) {
              options.push(h('option', { value: user.id }, user.username));
            }
          } else {
            for (const handle of await api.chatPeople(domain)) {
              options.push(h('option', { value: `__handle__:${handle}` }, handle));
            }
            options.push(h('option', { value: '__handle__' }, 'Add someone new by name@domain…'));
          }
          peopleSelect.replaceChildren(...options);
        } catch (err) {
          peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
          note.textContent = (err as Error).message;
        }
      };
      domainSelect.addEventListener('change', () => void loadPeople());
      peopleSelect.addEventListener('change', async () => {
        const value = peopleSelect.value;
        if (!value) return;
        if (value === '__handle__') {
          handleInput.classList.remove('hidden');
          handleInput.focus();
          peopleSelect.value = '';
          return;
        }
        if (value.startsWith('__handle__:')) {
          const handle = value.slice('__handle__:'.length);
          peopleSelect.setAttribute('disabled', 'true');
          try {
            const user = await resolveHandle(handle);
            await pick(user.id, handle);
          } catch (err) {
            note.textContent = (err as Error).message;
          } finally {
            peopleSelect.removeAttribute('disabled');
            peopleSelect.value = '';
          }
          return;
        }
        void pick(value, peopleSelect.selectedOptions[0]?.textContent ?? value);
      });
      const pickHandle = async (): Promise<void> => {
        const handle = handleInput.value.trim();
        if (!handle) return;
        note.textContent = '';
        handleInput.setAttribute('disabled', 'true');
        try {
          const user = await resolveHandle(handle);
          await pick(user.id, handle);
        } catch (err) {
          note.textContent = (err as Error).message;
        } finally {
          handleInput.removeAttribute('disabled');
        }
      };
      handleInput.addEventListener('keydown', (event) => {
        if ((event as KeyboardEvent).key === 'Enter') {
          event.preventDefault();
          void pickHandle();
        }
      });

      const form = h('form', {
        onSubmit: (event: Event) => {
          event.preventDefault();
          errorBox.textContent = 'Pick a person.';
        },
      },
        h('div', { class: 'grid-2' },
          ...(domains.length > 1
            ? [h('div', { class: 'field' }, h('label', null, 'Domain'), domainSelect)]
            : []),
          h('div', { class: 'field' }, h('label', null, 'User'), peopleSelect, handleInput,
            note)),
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

  // Appends the held conversation key as a new era for every current member:
  // a joined member reads forward from here, everyone else keeps their
  // history (old eras stay). Re-adopts the era map afterwards — the new
  // generation number is the server's to assign.
  async function extendEraToCurrentMembers(cid: string): Promise<void> {
    const held = eraKeys.get(cid);
    const ck = held != null && held.size > 0 ? held.get(Math.max(...held.keys())) : null;
    if (ck == null) return;
    await writeEra(cid, ck, 'extend');
    eraKeys.delete(cid);
    await unwrapMyEras(cid, await api.listConversationKeys(cid));
  }

  // Adds a member to a group and extends the era so they can read forward.
  // The add and the extend are two calls on purpose: the server only ever
  // holds opaque blobs, so the wrap for the newcomer must come from a
  // session that holds the key.
  async function addMember(cid: string, userId: string): Promise<void> {
    await api.addConversationMember(cid, userId);
    await extendEraToCurrentMembers(cid);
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
  const send = (): void => {
    const text = input.value.trim();
    const cid = active;
    if (!cid || text === '' || text.length > 8192) return;
    const eras = eraKeys.get(cid);
    if (eras == null || eras.size === 0) return;
    const era = Math.max(...eras.keys());
    const ck = eras.get(era);
    if (ck == null) return;
    // Clear the input only once the send landed: a failed request must not
    // eat the user's text.
    void (async () => {
      const land = async (key: CryptoKey, gen: number): Promise<boolean> => {
        try {
          const sealed = await sealMessage(key, cid, text);
          await api.sendMessage(cid, sealed.blob, sealed.iv, gen);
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
      }
    })();
  };
  input.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter') {
      ev.preventDefault();
      send();
    }
  });
  const sendBtn = h('button', { class: 'btn primary dm-send', title: 'Send' }, icon('send'));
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

  const paintMessages = () => {
    if (scrollEl == null) return;
    const convo = conversations.find((c) => c.id === active);
    if (convo == null) return;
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
      const bubble = h('div', { class: 'dm-bubble' },
        isGroup && message.sender_id !== me
          ? h('span', { class: 'dm-sender' }, message.sender_username ?? '')
          : null,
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
    scrollEl.replaceChildren(...rows);
    if (nearBottom) scrollEl.scrollTop = scrollEl.scrollHeight;
  };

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
        toast('Left the conversation', 'success');
        active = null;
        refreshEpoch += 1;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const composer = h('div', { class: 'dm-input-row' }, emojiPicker, emojiBtn, input, sendBtn);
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
        const picked = await pickPersonDialog(async (handle) => api.chatResolve(handle));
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
    const pane = h('div', { class: 'dm-pane' },
      h('div', { class: 'dm-head' },
        h('span', { class: 'avatar' }, convoInitials(convoName(convo, me))),
        h('div', { class: 'dm-head-info' },
          h('strong', null, convoName(convo, me),
            // A DM's dot belongs to the other person; a group speaks as a whole.
            presenceDot(otherMember(convo, me)?.presence ?? '')),
          isGroup ? membersLabel(convo, me) : ''),
        ...(addBtn != null ? [addBtn] : []),
        leave),
      scrollEl,
      composer);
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
      const picked = await newConversationDialog(
        async (handle) => api.chatResolve(handle),
      );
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
      if (texts.has(message.id)) continue;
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
