// App chrome: logo, space list, search entry, trash, user chip. Renders the
// sidebar and returns the <main> element views mount into.

import { api, getToken, saveBlob, type SharedEntry } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit, state, type UserInfo } from '../state';
import { confirmDialog, newSpaceDialog } from './dialog';
import { toast } from './toast';

export interface Nav {
  spaceId: string;
  view: 'files' | 'trash' | 'search' | 'sharing';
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

export function appShell(
  root: HTMLElement,
  nav: Nav,
  spaces: Array<{ id: string; name: string }>,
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
        icon('ether'),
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
          `You will lose access to “${label}” unless ${entry.owner_email} shares it again.`,
          'Remove',
        );
        if (!ok) return;
        try {
          await api.revokeGrant(entry.grant_id);
          toast(`Removed “${label}”`, 'success');
          if (nav.spaceId === entry.space_id) go('#/');
          emit('spaces-changed');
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
        title: `shared by ${entry.owner_email}`,
        onClick: () =>
          go(entry.node_id ? `#/s/${entry.space_id}/n/${entry.node_id}` : `#/s/${entry.space_id}`),
      },
      icon(entry.node_id ? 'folder' : 'ether'),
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
        go(`#/s/${space.id}`);
        emit('spaces-changed');
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    },
  }, icon('plus'), 'New space');

  const searchInput = h('input', {
    type: 'search',
    placeholder: 'Search this space…',
    value: '',
    onInput: () => {
      const query = (searchInput as HTMLInputElement).value.trim();
      if (query && nav.spaceId) go(`#/s/${nav.spaceId}/search?q=${encodeURIComponent(query)}`);
      else if (!query && nav.view === 'search') go(`#/s/${nav.spaceId}`);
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
        h(
          'div',
          { class: 'side-links' },
          h('button', {
            class: `side-link${nav.view === 'trash' ? ' active' : ''}`,
            onClick: () => go(`#/s/${nav.spaceId}/trash`),
          }, icon('trash'), 'Trash'),
          h('button', {
            class: 'side-link',
            onClick: () => go('#/sharing'),
          }, icon('share'), 'Sharing & groups'),
        ),
        ...sharedSections,
        h(
          'div',
          { class: 'side-foot' },
          h(
            'div',
            { class: 'user-chip' },
            h('span', { class: 'avatar' }, user ? user.email.slice(0, 2) : '?'),
            h('span', null, user?.email ?? ''),
          ),
          h('div', { class: 'user-actions' },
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
