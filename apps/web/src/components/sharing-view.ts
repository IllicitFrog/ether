// Sharing & groups page: whole-space grants per owned space, group management.

import { api, type GrantInfo, type GroupInfo } from '../api';
import { clear, h } from '../dom';
import { fmtWhen } from '../format';
import { icon } from '../icons';
import { emit, state } from '../state';
import { promptDialog } from './dialog';
import { toast } from './toast';

export async function sharingView(root: HTMLElement): Promise<void> {
  const spacesBox = h('div');
  const groupsBox = h('div');

  async function renderSpaces(): Promise<void> {
    const [spaces, groups] = await Promise.all([api.listSpaces(), api.listGroups()]);
    const myGroups = groups.filter((group: GroupInfo) => group.owned);
    clear(spacesBox);
    spacesBox.append(h('h2', { class: 'page-title' }, 'Shared spaces'));
    if (spaces.length === 0) {
      spacesBox.append(h('div', { class: 'empty-state' }, icon('ether'),
        h('span', null, 'You have no spaces yet')));
      return;
    }
    for (const space of spaces) {
      const rows = h('div');
      const principal = h('input', {
        type: 'text',
        placeholder: 'user email, or group id',
      }) as HTMLInputElement;
      const role = h('select', null,
        h('option', { value: 'viewer' }, 'Viewer — read only'),
        h('option', { value: 'editor' }, 'Editor — can upload')) as HTMLSelectElement;
      const groupSelect = h('select', null,
        h('option', { value: '' }, '— one of your groups —'),
        ...myGroups.map((group: GroupInfo) => h('option', { value: group.id }, group.name)),
      ) as HTMLSelectElement;
      groupSelect.addEventListener('change', () => {
        if (groupSelect.value) principal.value = groupSelect.value;
      });

      const renderGrants = async () => {
        const grants: GrantInfo[] = await api.listSpaceGrants(space.id);
        clear(rows);
        if (grants.length === 0) {
          rows.append(h('div', { class: 'share-row' },
            'Not shared — only you can see this space'));
          return;
        }
        for (const grant of grants) {
          rows.append(h('div', { class: 'share-row' },
            icon(grant.principal_type === 'group' ? 'share' : 'ether'),
            h('span', { class: 'share-meta' },
              `${grant.principal_name} · ${grant.role === 'editor' ? 'editor' : 'viewer'} · ` +
              `since ${fmtWhen(grant.created_at)}`),
            h('button', {
              class: 'icon-btn danger',
              title: 'Revoke access',
              onClick: async () => {
                try {
                  await api.revokeGrant(grant.id);
                  toast('Access revoked');
                  await renderGrants();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, icon('trash'))));
        }
      };

      spacesBox.append(h('div', { class: 'card' },
        h('div', { class: 'modal-head' },
          icon('ether'), h('h2', null, space.name)),
        h('form', {
          onSubmit: async (event: Event) => {
            event.preventDefault();
            const value = principal.value.trim();
            if (!value) return;
            const asGroup = myGroups.some((group: GroupInfo) => group.id === value);
            try {
              await api.createGrant(space.id, null, asGroup ? 'group' : 'user', value,
                role.value as 'viewer' | 'editor');
              principal.value = '';
              toast(`“${space.name}” shared`, 'success');
              await renderGrants();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        },
          h('div', { class: 'grid-2' },
            h('div', { class: 'field' }, h('label', null, 'User email'), principal),
            h('div', { class: 'field' }, h('label', null, 'Role'), role)),
          myGroups.length > 0
            ? h('div', { class: 'field' }, h('label', null, 'Or pick one of your groups'), groupSelect)
            : null,
          h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Share space')),
        rows));
      await renderGrants();
    }
  }

  async function renderGroups(): Promise<void> {
    const groups = await api.listGroups();
    clear(groupsBox);
    groupsBox.append(h('h2', { class: 'page-title' }, 'Groups'));
    groupsBox.append(h('button', {
      class: 'btn ghost',
      onClick: async () => {
        const name = await promptDialog('New group', 'Group name');
        if (!name) return;
        try {
          await api.createGroup(name);
          toast(`Group “${name}” created`, 'success');
          await renderGroups();
          await renderSpaces();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      },
    }, icon('plus'), 'New group'));

    if (groups.length === 0) {
      groupsBox.append(h('div', { class: 'empty-state' }, icon('share'),
        h('span', null, 'No groups yet — create one to share with several people at once')));
      return;
    }

    for (const group of groups) {
      const membersBox = h('div');
      const card = h('div', { class: 'card' },
        h('div', { class: 'modal-head' },
          icon('share'), h('h2', null, group.name),
          h('span', { class: 'badge soft' }, group.owned ? 'owner' : 'member'),
          group.owned ? h('button', {
            class: 'icon-btn danger',
            title: 'Delete group',
            onClick: async () => {
              try {
                await api.deleteGroup(group.id);
                toast(`Group “${group.name}” deleted`);
                await renderGroups();
                await renderSpaces();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, icon('trash')) : null),
        membersBox);
      groupsBox.append(card);

      const loadMembers = async () => {
        const members = await api.listGroupMembers(group.id);
        clear(membersBox);
        if (group.owned) {
          const email = h('input', { type: 'text', placeholder: 'user email' }) as HTMLInputElement;
          membersBox.append(h('form', {
            onSubmit: async (event: Event) => {
              event.preventDefault();
              try {
                await api.addGroupMember(group.id, email.value.trim());
                email.value = '';
                await loadMembers();
                toast('Member added', 'success');
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          },
            h('div', { class: 'grid-2' },
              h('div', { class: 'field' }, h('label', null, 'Add member'), email),
              h('div', { class: 'field' }, h('label', null, '\u00a0'),
                h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Add')))));
        }
        for (const member of members) {
          const isSelf = member.user_id === state.user?.id;
          const canRemove = group.owned || isSelf;
          membersBox.append(h('div', { class: 'share-row' },
            icon('ether'),
            h('span', { class: 'share-meta' }, member.email),
            canRemove ? h('button', {
              class: 'icon-btn danger',
              title: isSelf && !group.owned ? 'Leave group' : 'Remove',
              onClick: async () => {
                try {
                  await api.removeGroupMember(group.id, member.user_id);
                  if (isSelf && !group.owned) {
                    toast(`Left “${group.name}”`);
                    await renderGroups();
                    emit('spaces-changed');
                  } else {
                    await loadMembers();
                    toast('Member removed');
                  }
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, icon('close')) : null));
        }
        if (members.length === 0 && !group.owned) {
          membersBox.append(h('div', { class: 'share-row' }, 'No members'));
        }
      };
      await loadMembers();
    }
  }

  clear(root);
  root.append(
    h('div', { class: 'page-head' },
      h('h1', { class: 'page-title' }, 'Sharing & groups'),
      h('span', { class: 'spacer' }),
      h('span', { class: 'drop-hint' },
        'Public links are read-only; share with people or groups for edit access')),
    spacesBox,
    groupsBox,
  );
  await renderSpaces();
  await renderGroups();
}
