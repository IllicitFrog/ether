// App chrome: logo, space list, search entry, trash, user chip. Renders the
// sidebar and returns the <main> element views mount into.

import { api, clearAuth, getToken, saveBlob, type SharedEntry } from '../api';
import { clear, h } from '../dom';
import { icon, spaceKindIcon } from '../icons';
import { emit, state, type UserInfo } from '../state';
import { confirmDialog, newSpaceDialog } from './dialog';
import { toast } from './toast';

export interface Nav {
  spaceId: string;
  view: 'files' | 'trash' | 'search' | 'sharing' | 'page';
}

export function go(hash: string): void {
  location.hash = hash;
}

export async function downloadNode(nodeId: string, name: string): Promise<void> {
  try {
    toast(`Downloading ${name}…`);
    saveBlob(name, await api.download(nodeId));
  } catch (err) {
    toast(`Download failed: ${(err as Error).message}`, 'error');
  }
}

// Inline tag beside a shared space's title or crumbs: who it came from — the
// granting user, or the group it arrived through. Null for owned spaces.
export function sharedTag(spaceId: string): HTMLElement | null {
  const entry = state.shared.find((e) => e.space_id === spaceId && !e.group_name)
    ?? state.shared.find((e) => e.space_id === spaceId);
  if (!entry) return null;
  const text = entry.group_name
    ? `Shared via group ${entry.group_name}`
    : `Shared by ${entry.owner_username}`;
  return h('span', { class: 'shared-inline' }, icon('share'), text);
}

export function appShell(
  root: HTMLElement,
  nav: Nav,
  spaces: Array<{ id: string; name: string; kind: string }>,
  user: UserInfo | null,
  shared: SharedEntry[],
): HTMLElement {
  const spaceList = h('div', { class: 'spaces' });
  for (const space of spaces) {
    spaceList.append(
      h(
        'button',
        {
          class: `space-item${space.id === nav.spaceId && nav.view === 'files' ? ' active' : ''}`,
          onClick: () => go(`#/s/${space.id}`),
        },
        icon(spaceKindIcon(space.kind)),
        h('span', null, space.name),
      ),
    );
  }

  const directShares = shared.filter((e) => !e.group_name);
  const groupShares = new Map<string, SharedEntry[]>();
  for (const entry of shared) {
    if (!entry.group_name) continue;
    const list = groupShares.get(entry.group_name) ?? [];
    list.push(entry);
    groupShares.set(entry.group_name, list);
  }

  const sharedRow = (entry: SharedEntry, removable: boolean) => {
    const label = entry.node_id ? entry.node_name : entry.space_name;
    let leave: HTMLElement | null = null;
    if (removable) {
      leave = h('button', {
        type: 'button',
        class: 'shared-leave',
        title: 'Remove from Shared with me',
        'aria-label': `Remove ${label} from Shared with me`,
      }, icon('close'));
      leave.addEventListener('click', async (ev) => {
        ev.stopPropagation();
        const ok = await confirmDialog(
          'Remove shared item',
          `You will lose access to “${label}” unless ${entry.owner_username} shares it again.`,
          'Remove',
        );
        if (!ok) return;
        try {
          await api.revokeGrant(entry.grant_id);
          toast(`Removed “${label}”`, 'success');
          if (nav.spaceId === entry.space_id) {
            go('#/'); // the ensuing render refetches spaces and shares
          } else {
            emit('spaces-changed');
          }
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
    }
    return h(
      'div',
      {
        class: `space-item shared-item${entry.space_id === nav.spaceId && nav.view === 'files' ? ' active' : ''}`,
        role: 'button',
        tabindex: '0',
        title: `shared by ${entry.owner_username}`,
        onClick: () =>
          go(entry.node_id ? `#/s/${entry.space_id}/n/${entry.node_id}` : `#/s/${entry.space_id}`),
      },
      icon(entry.node_id ? 'folder' : spaceKindIcon(entry.space_kind)),
      h('span', { class: 'shared-name' }, label),
      leave,
    );
  };

  const sharedSections: HTMLElement[] = [];
  if (directShares.length > 0 || groupShares.size === 0) {
    const directList = h('div', { class: 'spaces' });
    if (directShares.length > 0) {
      for (const entry of directShares.slice(0, 8)) {
        directList.append(sharedRow(entry, true));
      }
    } else {
      directList.append(h('div', { class: 'side-note' }, 'Nothing shared with you yet'));
    }
    sharedSections.push(h('div', { class: 'side-label' }, 'Shared with me'), directList);
  }
  for (const [groupName, entries] of groupShares) {
    const list = h('div', { class: 'spaces' });
    for (const entry of entries.slice(0, 8)) {
      list.append(sharedRow(entry, false));
    }
    sharedSections.push(h('div', { class: 'side-label' }, groupName), list);
  }

  const newSpace = h('button', {
    class: 'btn soft',
    onClick: async () => {
      const picked = await newSpaceDialog();
      if (!picked) return;
      try {
        const space = await api.createSpace(picked.name, picked.kind);
        toast(`Space “${space.name}” created`, 'success');
        // The navigation re-renders and refetches spaces on its own.
        go(`#/s/${space.id}`);
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, icon('plus'), 'New space');

  const searchInput = h('input', {
    type: 'search',
    placeholder: 'Search all spaces…',
    value: '',
    onInput: () => {
      const query = (searchInput as HTMLInputElement).value.trim();
      if (query) go(`#/search?q=${encodeURIComponent(query)}`);
      else if (nav.view === 'search') go('#/search');
    },
  });

  state.ownedSpaceIds = new Set(spaces.map((space) => space.id));
  const main = h('main', { class: 'main' });

  clear(root);
  root.append(
    h(
      'div',
      { class: 'shell' },
      h(
        'aside',
        { class: 'sidebar' },
        h('div', { class: 'logo' }, icon('ether'), h('span', null, 'eth', h('em', null, 'er'))),
        h('div', { class: 'side-search' }, icon('search'), searchInput),
        h('div', { class: 'side-label' }, 'Spaces'),
        spaceList,
        newSpace,
        ...sharedSections,
        h(
          'div',
          { class: 'side-links' },
          h('button', {
            class: `side-link${nav.view === 'trash' ? ' active' : ''}`,
            onClick: () => go('#/trash'),
          }, icon('trash'), 'Trash'),
          h('button', {
            class: `side-link${nav.view === 'sharing' ? ' active' : ''}`,
            onClick: () => go('#/sharing'),
          }, icon('share'), 'Sharing'),
        ),
        h(
          'div',
          { class: 'side-foot' },
          h(
            'div',
            { class: 'user-chip' },
            h('span', { class: 'avatar' }, user ? (user.username || user.email).slice(0, 2) : '?'),
            h('span', null, user?.username || user?.email || ''),
          ),
          h('div', { class: 'user-actions' },
            notificationBell(),
            h('button', {
              class: 'icon-btn',
              title: 'Messages',
              'aria-label': 'Messages',
              onClick: () => go('#/messages'),
            }, icon('chat')),
            h('button', {
              class: 'icon-btn',
              title: 'Password vault',
              'aria-label': 'Password vault',
              onClick: () => go('#/vault'),
            }, icon('key')),
            h('button', {
              class: 'icon-btn',
              title: 'Settings',
              'aria-label': 'Settings',
              onClick: () => go('#/settings'),
            }, icon('gear')),
            ...(user && user.role === 'admin'
              ? [h('button', {
                  class: 'icon-btn',
                  title: 'Admin',
                  'aria-label': 'Admin',
                  onClick: () => go('#/admin'),
                }, icon('shield'))]
              : []),
            h('button', {
              class: 'icon-btn',
              title: 'Sign out',
              'aria-label': 'Sign out',
              onClick: async () => {
                try {
                  if (getToken()) await api.logout();
                } catch {
                  /* session may already be gone */
                }
                // Clear local state unconditionally: a failed request must
                // not leave the token (and chat snippets, read marks) alive.
                clearAuth();
                emit('auth-expired');
              },
            }, icon('logout'))),
        ),
      ),
      main,
    ),
  );
  return main;
}


// ---- notifications -----------------------------------------------------------

let bellBadge: HTMLElement | null = null;
let bellPanel: HTMLElement | null = null;

function refreshBellBadge(): void {
  void (async () => {
    try {
      const count = await api.unreadNotificationCount();
      if (bellBadge != null) {
        bellBadge.textContent = count > 0 ? (count > 99 ? '99+' : String(count)) : '';
        bellBadge.classList.toggle('show', count > 0);
      }
      // Shares change server-side (a space deleted or a grant revoked) while
      // the shared list is only fetched at render — reconcile it here so the
      // sidebar drops gone spaces without a reload.
      const shared = await api.sharedWithMe();
      const lite = shared.map((entry) => ({
        space_id: entry.space_id, node_id: entry.node_id, role: entry.role,
        owner_username: entry.owner_username, group_name: entry.group_name,
      }));
      if (JSON.stringify(lite) !== JSON.stringify(state.shared)) {
        state.shared = lite;
        emit('spaces-changed');
      }
    } catch {
      /* signed out mid-poll */
    }
  })();
}

function toggleBellPanel(): void {
  if (bellPanel != null && document.body.contains(bellPanel)) {
    bellPanel.remove();
    return;
  }
  const close = () => {
    bellPanel?.remove();
    document.removeEventListener('click', onDocClick, true);
  };
  const onDocClick = (ev: Event) => {
    if (bellClosing) return; // our own toggle click: let the handler below run
    if (bellPanel != null && !bellPanel.contains(ev.target as Node)) close();
  };
  bellPanel = h('div', { class: 'notif-panel' }, h('span', { class: 'p-muted' }, 'Loading…'));
  document.body.append(bellPanel);
  const renderList = async (): Promise<void> => {
    const notes = await api.listNotifications();
    if (!document.body.contains(bellPanel)) return;
    const list = h('div', { class: 'notif-list' });
    if (notes.length === 0) {
      list.append(h('div', { class: 'notif-empty p-muted' }, 'No notifications'));
    }
    for (const note of notes) {
      list.append(h('div', { class: 'notif-row' },
        h('button', {
          class: `notif-item${note.unread ? ' unread' : ''}`,
          onClick: async () => {
            // Viewing the subject consumes the notification.
            await api.deleteNotification(note.id).catch(() => undefined);
            close();
            refreshBellBadge();
            if (note.link) go(note.link);
          },
        },
          h('span', { class: 'notif-icon' },
            icon(note.kind === 'message' ? 'chat' : note.kind === 'board' ? 'board' : 'share')),
          h('span', { class: 'notif-text' },
            h('span', { class: 'notif-title' }, note.title),
            note.body ? h('span', { class: 'p-muted' }, note.body) : null)),
        h('button', {
          class: 'icon-btn danger notif-del',
          title: 'Delete notification',
          onClick: async (event: Event) => {
            event.stopPropagation();
            await api.deleteNotification(note.id).catch(() => undefined);
            refreshBellBadge();
            await renderList();
          },
        }, icon('trash'))));
    }
    const markAll = h('button', { class: 'btn ghost' }, 'Mark all read');
    markAll.addEventListener('click', async () => {
      await api.markNotificationsRead();
      refreshBellBadge();
      close();
    });
    const deleteAll = h('button', { class: 'btn ghost danger-hover' }, 'Delete all');
    deleteAll.addEventListener('click', async () => {
      await api.clearNotifications().catch(() => undefined);
      refreshBellBadge();
      close();
    });
    if (bellPanel == null) return;
    clear(bellPanel);
    bellPanel.append(
      h('div', { class: 'notif-head' }, h('strong', null, 'Notifications'), markAll, deleteAll),
      list);
  };
  void renderList().catch(() => bellPanel?.remove());
  document.addEventListener('click', onDocClick, true);
}

// Module scope: the bell button (another function) sets it around its own
// toggle click so the capture-phase document listener ignores exactly that
// click instead of tearing the panel down and reopening it.
let bellClosing = false;
function notificationBell(): HTMLElement {
  const badge = h('span', { class: 'notif-badge' });
  bellBadge = badge;
  refreshBellBadge();
  window.clearInterval((notificationBell as unknown as { _t?: number })._t);
  (notificationBell as unknown as { _t?: number })._t = window.setInterval(() => {
    if (bellBadge == null || !document.body.contains(bellBadge)) {
      window.clearInterval((notificationBell as unknown as { _t?: number })._t);
      return;
    }
    refreshBellBadge();
  }, 30000);
  const btn = h('button', {
    class: 'icon-btn',
    title: 'Notifications',
    'aria-label': 'Notifications',
    onClick: (ev: Event) => {
      ev.stopPropagation();
      // Stop the capture-phase document listener from treating this click
      // as "outside" and immediately reopening: one click, one toggle.
      bellClosing = true;
      toggleBellPanel();
      requestAnimationFrame(() => { bellClosing = false; });
    },
  }, icon('bell'), badge);
  return btn;
}
