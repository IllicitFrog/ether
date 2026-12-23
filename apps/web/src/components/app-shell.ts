// App chrome: logo, space list, search entry, trash, user chip. Renders the
// sidebar and returns the <main> element views mount into.

import { api, clearAuth, getToken, type SharedEntry } from '../api';
import { clear, h } from '../dom';
import { icon, spaceKindIcon } from '../icons';
import { emit, on, state, type UserInfo } from '../state';
import { watchUser } from '../ws';
import { takeSidePlayerEl } from './audio-player';
import { newSpaceDialog} from './dialog';
import { toast } from './toast';

export interface Nav {
  spaceId: string;
  view: 'files' | 'trash' | 'search' | 'sharing' | 'page';
}

export function go(hash: string): void {
  location.hash = hash;
}

export function downloadNode(nodeId: string, name: string): void {
  // The server's Content-Disposition does the forcing; the browser streams
  // the file natively instead of fetching it into a blob first.
  const anchor = document.createElement('a');
  anchor.href = api.nodeDownloadUrl(nodeId);
  anchor.download = name;
  anchor.click();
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

// Set by appShell so the module-scope reconcile poll can refresh just the
// sidebar's shared lists instead of rebuilding the whole page.
let sharedSectionsRefresher: ((entries: SharedEntry[]) => void) | null = null;

export function appShell(
  root: HTMLElement,
  nav: Nav,
  spaces: Array<{ id: string; name: string; kind: string; groups?: string[] }>,
  user: UserInfo | null,
  shared: SharedEntry[],
): HTMLElement {
  // A space shared to a group is filed under that group's sidebar section
  // and leaves the owner's own Spaces list; dropping the share files it back.
  const plainSpaces = spaces.filter((space) => (space.groups ?? []).length === 0);
  const filedSpaces = spaces.filter((space) => (space.groups ?? []).length > 0);

  const spaceRow = (space: { id: string; name: string; kind: string }): HTMLElement =>
    h(
      'button',
      {
        class: `space-item${space.id === nav.spaceId && nav.view === 'files' ? ' active' : ''}`,
        onClick: () => go(`#/s/${space.id}`),
      },
      icon(spaceKindIcon(space.kind)),
      h('span', null, space.name),
    );

  const spaceList = h('div', { class: 'spaces' });
  for (const space of plainSpaces) {
    spaceList.append(spaceRow(space));
  }

  // Sidebar sections collapse behind a −/+ toggle on the header; the
  // per-section selection persists in localStorage across reloads.
  const sideSection = (key: string, label: string, body: HTMLElement): HTMLElement => {
    const sidePrefKey = `ether.sidebar.collapsed.${key}`;
    const isCollapsed = (): boolean => {
      try {
        return localStorage.getItem(sidePrefKey) === '1';
      } catch {
        return false;
      }
    };
    const collapsed = isCollapsed();
    const caret = h('span', { class: 'side-caret' }, collapsed ? '+' : '−');
    const bodyEl = h('div', { class: 'side-section-body' }, body);
    const head = h('button', {
      class: 'side-label side-section-head',
      type: 'button',
      'aria-expanded': String(!collapsed),
      onClick: () => {
        const nowCollapsed = !isCollapsed();
        try {
          localStorage.setItem(sidePrefKey, nowCollapsed ? '1' : '0');
        } catch {
          /* private mode — the selection just lives for this session */
        }
        bodyEl.classList.toggle('side-collapsed', nowCollapsed);
        caret.textContent = nowCollapsed ? '+' : '−';
        head.setAttribute('aria-expanded', String(!nowCollapsed));
      },
    }, h('span', null, label), caret);
    if (collapsed) bodyEl.classList.add('side-collapsed');
    return h('div', { class: 'side-section' }, head, bodyEl);
  };

  // Sidebar rows are pure navigation — removal lives in Settings' Shared
  // spaces card.
  const sharedRow = (entry: SharedEntry) => {
    const label = entry.node_id ? entry.node_name : entry.space_name;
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
    );
  };

  // The shared lists live in their own box so the reconcile poll can refresh
  // them in place when shares change — a full page rebuild would reset
  // whatever the user is in the middle of on the current view.
  const sharedBox = h('div', { class: 'shared-box' });
  const renderSharedSections = (entries: SharedEntry[]): void => {
    const directShares = entries.filter((e) => !e.group_name);
    const groupShares = new Map<string, SharedEntry[]>();
    for (const entry of entries) {
      if (!entry.group_name) continue;
      const list = groupShares.get(entry.group_name) ?? [];
      list.push(entry);
      groupShares.set(entry.group_name, list);
    }
    // Own group-filed spaces ride the same group sections, after the entries
    // shared with you; unlike shared rows they are never capped away — a
    // sidebar that hides your own spaces is a lost space.
    const groupRows = new Map<string, HTMLElement[]>();
    for (const [groupName, list] of groupShares) {
      groupRows.set(groupName, list.slice(0, 8).map(sharedRow));
    }
    for (const space of filedSpaces) {
      for (const groupName of space.groups ?? []) {
        const rows = groupRows.get(groupName) ?? [];
        rows.push(spaceRow(space));
        groupRows.set(groupName, rows);
      }
    }
    const sections: HTMLElement[] = [];
    if (directShares.length > 0 || groupRows.size === 0) {
      const directList = h('div', { class: 'spaces' });
      if (directShares.length > 0) {
        for (const entry of directShares.slice(0, 8)) {
          directList.append(sharedRow(entry));
        }
      } else {
        directList.append(h('div', { class: 'side-note' }, 'Nothing shared with you yet'));
      }
      sections.push(sideSection('shared', 'Shared with me', directList));
    }
    const names = [...groupRows.keys()].sort((a, b) => a.localeCompare(b));
    for (const groupName of names) {
      const box = h('div', { class: 'spaces' });
      for (const row of groupRows.get(groupName) ?? []) {
        box.append(row);
      }
      sections.push(sideSection(`group:${groupName}`, groupName, box));
    }
    sharedBox.replaceChildren(...sections);
  };
  renderSharedSections(shared);
  sharedSectionsRefresher = renderSharedSections;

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
  // The persistent audio mini player parks here, right above the user chip;
  // the player element itself survives route re-renders and is re-adopted.
  const playerSlot = h('div', { class: 'side-player-slot' });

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
        // Everything between the search box and the Trash/Sharing links
        // scrolls as one region; logo, search and the user footer stay put.
        h(
          'div',
          { class: 'side-scroll' },
          sideSection('spaces', 'Spaces', spaceList),
          newSpace,
          sharedBox,
        ),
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
        playerSlot,
        h(
          'div',
          { class: 'side-foot' },
          h(
            'div',
            { class: 'user-chip' },
            h('span', { class: 'avatar' }, user ? (user.username || user.email).slice(0, 2) : '?'),
            h('span', null, user?.username || user?.email || ''),
            // The tray installer rides beside the name: Windows gets the exe,
            // macOS the dmg (Safari UAs hide the chip, so that link is arm64).
            ...(typeof navigator.userAgent === 'string' && navigator.userAgent.includes('Windows')
              ? [h('a', {
                  class: 'icon-btn',
                  href: 'ether-tray-setup-x64.exe',
                  download: 'ether-tray-setup-x64.exe',
                  title: 'Download the Windows tray app',
                  'aria-label': 'Download the Windows tray app',
                }, icon('etherBadge'))]
              : []),
            ...(typeof navigator.userAgent === 'string' && navigator.userAgent.includes('Mac OS X')
              ? [h('a', {
                  class: 'icon-btn',
                  href: 'ether-tray-mac.dmg',
                  download: 'ether-tray-mac.dmg',
                  title: 'Download the macOS tray app',
                  'aria-label': 'Download the macOS tray app',
                }, icon('etherBadge'))]
              : []),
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
              title: 'Fediverse',
              'aria-label': 'Fediverse',
              onClick: () => go('#/fediverse'),
            }, icon('rss')),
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
  // A mounted audio player re-homes into the fresh slot after the rebuild.
  const player = takeSidePlayerEl();
  if (player != null) playerSlot.append(player);
  return main;
}


// ---- notifications -----------------------------------------------------------

let bellBadge: HTMLElement | null = null;
let bellPanel: HTMLElement | null = null;

// Server push keeps the badge live; the 30s poll below stays as fallback.
let bellPushWired = false;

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
        // Sidebar-only refresh: rebuilding the whole page here would reset
        // whatever the user is in the middle of on the current view.
        sharedSectionsRefresher?.(shared);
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
    // Already on that page? Skip the rebuild — re-rendering yanks the scroll
    // position for no gain. A link into the space you are currently browsing
    // (its root while you are in a folder of it) counts as the same place.
    const spaceOf = (hash: string): string | null =>
      /^#\/s\/([0-9a-f-]{36})/.exec(hash)?.[1] ?? null;
    const samePlace = (link: string): boolean =>
      link === location.hash || (spaceOf(link) != null && spaceOf(link) === spaceOf(location.hash));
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
            if (note.link && !samePlace(note.link)) go(note.link);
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
  if (!bellPushWired) {
    bellPushWired = true;
    watchUser();
    on('notif', () => {
      if (bellBadge != null) refreshBellBadge();
    });
  }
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
