// App chrome: logo, space list, search entry, trash, user chip. Renders the
// sidebar and returns the <main> element views mount into.

import { api, getToken, saveBlob, type SharedEntry } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit, state, type UserInfo } from '../state';
import { promptDialog } from './dialog';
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

  const sharedList = h('div', { class: 'spaces' });
  if (shared.length > 0) {
    for (const entry of shared.slice(0, 8)) {
      sharedList.append(
        h(
          'button',
          {
            class: 'space-item',
            title: `shared by ${entry.owner_email}`,
            onClick: () =>
              go(entry.node_id ? `#/s/${entry.space_id}/n/${entry.node_id}` : `#/s/${entry.space_id}`),
          },
          icon(entry.node_id ? 'folder' : 'ether'),
          h('span', null, entry.node_id ? entry.node_name : entry.space_name),
        ),
      );
    }
  } else {
    sharedList.append(h('div', { class: 'side-note' }, 'Nothing shared with you yet'));
  }

  const newSpace = h('button', {
    class: 'btn soft',
    onClick: async () => {
      const name = await promptDialog('New space', 'Space name');
      if (!name) return;
      const plugins = await api.listPlugins().catch(() => [{ kind: 'files', name: 'Files', icon: 'folder', version: 1 }]);
      const choices = plugins.map((p) => p.kind).join(', ');
      const kind = (await promptDialog('Space kind', choices, 'files')) ?? 'files';
      if (!plugins.some((p) => p.kind === kind)) {
        toast(`Kind must be one of: ${choices}`, 'error');
        return;
      }
      try {
        const space = await api.createSpace(name, kind);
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
          h('button', {
            class: 'side-link',
            onClick: () => go('#/settings'),
          }, icon('lock'), 'Settings'),
          ...(user && user.role === 'admin'
            ? [h('button', {
                class: 'side-link',
                onClick: () => go('#/admin'),
              }, icon('lock'), 'Admin')]
            : []),
        ),
        h('div', { class: 'side-label' }, 'Shared with me'),
        sharedList,
        h(
          'div',
          { class: 'side-foot' },
          h(
            'div',
            { class: 'user-chip' },
            h('span', { class: 'avatar' }, user ? user.email.slice(0, 2) : '?'),
            h('span', null, user?.email ?? ''),
          ),
          h('button', {
            class: 'side-link',
            onClick: async () => {
              try {
                if (getToken()) await api.logout();
              } catch {
                /* session may already be gone */
              }
              emit('auth-expired');
            },
          }, icon('logout'), 'Sign out'),
        ),
      ),
      main,
    ),
  );
  return main;
}
