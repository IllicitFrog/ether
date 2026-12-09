// Private messages: text-app-style DMs and group chats. Two panes — the
// conversation list and the active chat — with bubbles, emoji picker, and
// light polling so new messages arrive without a websocket client.

import { api, type ChatMessage, type Conversation } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { state } from '../state';
import { toast } from './toast';

const EMOJIS = [
  '😀', '😂', '😊', '😍', '🤔', '😎', '😢', '😡',
  '👍', '👎', '❤️', '🎉', '🙏', '🔥', '✨', '💯',
  '😅', '🤝', '😴', '🤤', '👀', '🤗', '😇', '🥳',
];

function convoName(convo: Conversation, me: string): string {
  if (convo.kind === 'group') {
    return convo.title || 'Group chat';
  }
  const other = convo.members.find((m) => m.id !== me);
  return other?.email ?? 'Direct message';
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

function newConversationDialog(): Promise<{ memberIds: string[]; title: string } | null> {
  return new Promise((resolve) => {
    void (async () => {
      const users = await api.listUsers();
      const errorBox = h('div', { class: 'form-error' });
      const done = (value: { memberIds: string[]; title: string } | null) => {
        backdrop.remove();
        resolve(value);
      };
      const backdrop = h('div', { class: 'modal-backdrop' });
      const picks = new Set<string>();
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
          }, h('span', { class: 'avatar' }, convoInitials(user.email)),
            h('span', null, user.email),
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
  let pollTimer = 0;

  const input = h('input', {
    type: 'text', placeholder: 'Type a message…',
  }) as HTMLInputElement;
  const send = (): void => {
    const text = input.value.trim();
    if (!text || !active) return;
    input.value = '';
    void (async () => {
      try {
        await api.sendMessage(active, text);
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
    const messageRow = (message: ChatMessage) => h('div', {
      class: `dm-row${message.sender_id === me ? ' mine' : ''}`,
    },
      h('div', { class: 'dm-bubble' },
        isGroup && message.sender_id !== me
          ? h('span', { class: 'dm-sender' }, message.sender_email.split('@')[0])
          : null,
        h('span', { class: 'dm-text' }, message.body),
        h('span', { class: 'dm-time' }, timeShort(message.created_at))));
    const leave = h('button', {
      class: 'icon-btn danger',
      title: convo.kind === 'group' ? 'Leave group' : 'Delete conversation',
    }, icon('trash'));
    leave.addEventListener('click', async () => {
      try {
        await api.leaveConversation(convo.id);
        toast('Left the conversation', 'success');
        active = null;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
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
      h('div', { class: 'dm-input-row' },
        emojiPicker, emojiBtn, input, sendBtn));
  };

  const render = () => {
    const list = h('div', { class: 'dm-list' });
    const newBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New message');
    newBtn.addEventListener('click', async () => {
      const picked = await newConversationDialog();
      if (!picked) return;
      try {
        const convo = await api.createConversation(picked.memberIds, picked.title);
        active = convo.id;
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    list.append(h('div', { class: 'dm-list-head' },
      h('h1', { class: 'page-title' }, 'Messages'), newBtn));
    if (conversations.length === 0) {
      list.append(h('div', { class: 'empty-state' }, icon('ether'),
        h('strong', null, 'No conversations yet'),
        h('span', { class: 'drop-hint' }, 'Start a direct message or a group chat.')));
    }
    for (const convo of conversations) {
      const row = h('div', {
        class: `dm-item${convo.id === active ? ' active' : ''}`,
        role: 'button',
        tabindex: '0',
        onClick: () => {
          active = convo.id;
          void refresh();
        },
      },
        h('span', { class: `avatar${convo.unread > 0 ? ' unread' : ''}` },
          convoInitials(convoName(convo, me))),
        h('div', { class: 'dm-item-info' },
          h('span', { class: `dm-item-name${convo.unread > 0 ? ' bold' : ''}` },
            convoName(convo, me)),
          h('span', { class: 'p-muted dm-item-snippet' },
            convo.last_body.slice(0, 40) || 'No messages yet')),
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
    if (active != null) input.focus();
  };

  async function refresh(markRead = false): Promise<void> {
    conversations = await api.listConversations();
    if (active == null && conversations.length > 0) {
      active = conversations[0].id;
    }
    if (active != null) {
      messages = await api.listMessages(active);
      if (markRead) {
        await api.markConvoRead(active);
      }
    }
    render();
  }

  // Poll for new messages while the view is attached; stop when it is not.
  window.clearInterval(pollTimer);
  pollTimer = window.setInterval(() => {
    if (!document.body.contains(body)) {
      window.clearInterval(pollTimer);
      return;
    }
    void refresh(true).catch(() => window.clearInterval(pollTimer));
  }, 5000);

  await refresh(true);
  clear(main);
  main.append(body);
}
