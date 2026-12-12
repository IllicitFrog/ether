// Sharing & groups page: whole-space grants per owned space, group management.

import { api, type GrantInfo, type GroupInfo } from '../api';
import { clear, h } from '../dom';
import { fmtWhen } from '../format';
import { icon } from '../icons';
import { emit, state } from '../state';
import { confirmDialog, promptDialog } from './dialog';
import { personPicker } from './person-picker';
import { toast } from './toast';

export async function sharingView(root: HTMLElement): Promise<void> {
  const spacesBox = h('div', { class: 'sharing-section' });
  const groupsBox = h('div', { class: 'sharing-section' });

  async function renderSpaces(): Promise<void> {
    const [spaces, groups, users, transfers] = await Promise.all([
      api.listSpaces(), api.listGroups(), api.listUsers(), api.listSpaceTransfers(),
    ]);
    const myGroups = groups.filter((group: GroupInfo) => group.owned);
    clear(spacesBox);

    // Offers I received: accept moves the space (and its byte accounting)
    // onto my quota; decline hands nothing.
    if (transfers.incoming.length > 0) {
      const offerCard = h('div', { class: 'card sharing-card transfer-offer' },
        h('h2', null, 'Ownership offers'));
      for (const offer of transfers.incoming) {
        offerCard.append(h('div', { class: 'sharing-list' },
          h('span', null,
            `${offer.from} offers you ownership of “${offer.space_name}” — its storage `,
            'will count against your quota.'),
          h('div', { class: 'row-between' },
            h('button', {
              class: 'btn primary',
              onClick: async () => {
                try {
                  await api.acceptSpaceTransfer(offer.space_id);
                  toast(`You now own “${offer.space_name}”`, 'success');
                  await renderSpaces();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Accept'),
            h('button', {
              class: 'btn ghost',
              onClick: async () => {
                try {
                  await api.declineSpaceTransfer(offer.space_id);
                  await renderSpaces();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Decline'))));
      }
      spacesBox.append(offerCard);
    }

    spacesBox.append(h('h2', { class: 'page-title' }, 'Shared spaces'));
    if (spaces.length === 0) {
      spacesBox.append(h('div', { class: 'empty-state' }, icon('ether'),
        h('span', null, 'You have no spaces yet')));
      return;
    }
    for (const space of spaces) {
      const rows = h('div', { class: 'sharing-list' });
      const person = personPicker();
      const role = h('select', null,
        h('option', { value: 'viewer' }, 'Viewer — read only'),
        h('option', { value: 'editor' }, 'Editor — can upload')) as HTMLSelectElement;
      const groupSelect = h('select', null,
        h('option', { value: '' }, '— one of your groups —'),
        ...myGroups.map((group: GroupInfo) => h('option', { value: group.id }, group.name)),
      ) as HTMLSelectElement;
      person.onChange(() => {
        groupSelect.value = '';
      });
      groupSelect.addEventListener('change', () => {
        if (groupSelect.value) person.clear();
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

      const pending = transfers.outgoing.find((offer) => offer.space_id === space.id);
      const pendingChip = pending
        ? h('span', { class: 'badge soft' }, `ownership offered to ${pending.to}`)
        : null;
      const transferSelect = h('select', null,
        h('option', { value: '' }, users.length > 0 ? '— pick a user —' : '— no other users —'),
        ...users.filter((u) => u.username !== state.user?.username)
          .map((u) => h('option', { value: u.id }, u.username)),
      ) as HTMLSelectElement;
      const transferBtn = h('button', {
        class: 'btn soft', type: 'button',
        title: 'Offer ownership: storage will count against their quota once accepted',
        onClick: async () => {
          if (!transferSelect.value) return;
          const ok = await confirmDialog(
            'Transfer ownership',
            `“${space.name}” and its storage billing move to the chosen user once they ` +
              'accept. You keep editor access.',
            'Offer ownership');
          if (!ok) return;
          try {
            await api.offerSpace(space.id, transferSelect.value);
            toast(`Ownership of “${space.name}” offered`, 'success');
            await renderSpaces();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      }, 'Transfer ownership');
      const cancelPending = pending
        ? h('button', {
            class: 'btn ghost', type: 'button',
            onClick: async () => {
              try {
                await api.cancelSpaceTransfer(space.id);
                await renderSpaces();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          }, 'Cancel offer')
        : null;
      spacesBox.append(h('div', { class: 'card sharing-card' },
        h('div', { class: 'modal-head' },
          icon('ether'), h('h2', null, space.name),
          pendingChip),
        h('form', {
          onSubmit: async (event: Event) => {
            event.preventDefault();
            try {
              if (groupSelect.value) {
                await api.createGrant(space.id, null, 'group', groupSelect.value,
                  role.value as 'viewer' | 'editor');
                groupSelect.value = '';
              } else {
                const pick = await person.picked();
                if (pick == null) return;
                await api.createGrant(space.id, null, 'user', '', role.value as 'viewer' | 'editor',
                  pick.id);
                person.clear();
              }
              toast(`“${space.name}” shared`, 'success');
              await renderGrants();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        },
          h('div', { class: 'grid-2' },
            person.element,
            h('div', { class: 'field' }, h('label', null, 'Role'), role)),
          myGroups.length > 0
            ? h('div', { class: 'field' }, h('label', null, 'Or pick one of your groups'), groupSelect)
            : null,
          h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Share space')),
        h('div', { class: 'grid-2' },
          h('div', { class: 'field' }, h('label', null, 'Transfer ownership'),
            transferSelect),
          h('div', { class: 'field' },
            h('label', null, pending ? 'Offer pending' : '\u00a0'),
            transferBtn, cancelPending)),
        rows));
      await renderGrants();
    }
  }

  async function renderGroups(): Promise<void> {
    const groups = await api.listGroups();
    clear(groupsBox);
    groupsBox.append(h('div', { class: 'sharing-section-head' },
      h('h2', { class: 'page-title' }, 'Groups'),
      h('button', {
        class: 'btn soft',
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
      }, icon('plus'), 'New group')));

    if (groups.length === 0) {
      groupsBox.append(h('div', { class: 'empty-state' }, icon('share'),
        h('span', null, 'No groups yet — create one to share with several people at once')));
      return;
    }

    for (const group of groups) {
      const membersBox = h('div', { class: 'sharing-list' });
      const card = h('div', { class: 'card sharing-card' },
        h('div', { class: 'modal-head' },
          icon('share'), h('h2', null, group.name),
          h('span', { class: 'badge soft' },
          group.owned ? 'owner: you' : `owner: ${group.owner}`),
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
          }, icon('trash')) : null,
          !group.owned
            ? h('button', {
                class: 'icon-btn danger',
                title: 'Leave group',
                onClick: async () => {
                  try {
                    await api.removeGroupMember(group.id, state.user?.id ?? '');
                    toast(`Left “${group.name}”`);
                    await renderGroups();
                    await renderSpaces();
                    emit('spaces-changed');
                  } catch (err) {
                    toast((err as Error).message, 'error');
                  }
                },
              }, icon('close'))
            : null),
        membersBox);
      groupsBox.append(card);

      const loadMembers = async () => {
        const members = await api.listGroupMembers(group.id);
        clear(membersBox);
        if (group.owned) {
          // Domain + person dropdowns, same treatment as the share form:
          // locals for Local, the friend's live directory for friend domains.
          const person = personPicker();
          membersBox.append(h('form', {
            onSubmit: async (event: Event) => {
              event.preventDefault();
              try {
                const pick = await person.picked();
                if (pick == null) return;
                await api.addGroupMember(group.id, pick.id);
                person.clear();
                await loadMembers();
                toast('Member added', 'success');
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          },
            h('div', { class: 'grid-2' },
              person.element,
              h('div', { class: 'field' }, h('label', null, '\u00a0'),
                h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Add')))));
        }
        for (const member of members) {
          const isSelf = member.user_id === state.user?.id;
          const canRemove = group.owned || isSelf;
          membersBox.append(h('div', { class: 'share-row' },
            icon('ether'),
            h('span', { class: 'share-meta' }, member.username),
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
            }, icon('close')) : null,
            group.owned && !isSelf ? h('button', {
              class: 'icon-btn',
              title: 'Transfer ownership to ' + member.username,
              onClick: async () => {
                const ok = await confirmDialog(
                  'Transfer group',
                  `“${group.name}” becomes owned by ${member.username}. You stay a member.`,
                  'Transfer');
                if (!ok) return;
                try {
                  await api.transferGroup(group.id, member.user_id);
                  toast(`“${group.name}” transferred to ${member.username}`, 'success');
                  await renderGroups();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, icon('share')) : null));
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
    h('div', { class: 'sharing-page' },
      h('div', { class: 'page-head' },
        h('h1', { class: 'page-title' }, 'Sharing & groups'),
        h('span', { class: 'spacer' }),
        h('span', { class: 'drop-hint' },
          'Public links are read-only; share with people or groups for edit access')),
      spacesBox,
      groupsBox),
  );
  await renderSpaces();
  await renderGroups();
}
