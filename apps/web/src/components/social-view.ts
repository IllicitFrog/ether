// Social page: friend requests (local and federated), the friends list, the
// sharing groups (moved here from Sharing), and the block list (moved here
// from Settings). Groups stay open to anyone on a domain — friendship gates
// chats and direct space shares, not group membership.

import { api, type FriendRequestRow } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit, state } from '../state';
import { confirmDialog, promptDialog } from './dialog';
import { presenceDot } from './presence';
import { personPicker } from './person-picker';
import { toast } from './toast';

export async function socialView(root: HTMLElement): Promise<void> {
  const requestsBox = h('div', { class: 'sharing-section' });
  const invitesBox = h('div', { class: 'sharing-section' });
  const friendsBox = h('div', { class: 'sharing-section' });
  const groupBox = h('div', { class: 'sharing-section' });
  const blockedBox = h('div', { class: 'sharing-section' });

  const requestRow = (
    r: FriendRequestRow,
    actions: HTMLElement[],
    muted: string,
  ): HTMLElement =>
    h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' }, icon('link'),
        h('span', null, r.handle),
        h('span', { class: 'p-muted' }, muted)),
      h('span', { class: 'settings-row-actions' }, ...actions));

  // Every social section sits in a settings card with its heading in the
  // card head — the same anatomy as the admin and settings cards.
  const socialCard = (title: string, hint: string, action?: HTMLElement):
    { card: HTMLElement; body: HTMLElement } => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, title),
        hint ? h('span', { class: 'drop-hint' }, hint) : null,
        action != null ? h('span', { class: 'spacer' }) : null,
        action));
    const body = h('div', { class: 'settings-card-body' });
    card.append(body);
    return { card, body };
  };


  async function renderRequests(): Promise<void> {
    const requests = await api.friendRequests();
    clear(requestsBox);
    const { card, body } = socialCard('Requests', 'People who want to connect with you');
    requestsBox.append(card);
    const incoming = requests.filter((r) => r.direction === 'incoming');
    const outgoing = requests.filter((r) => r.direction === 'outgoing');
    if (incoming.length === 0 && outgoing.length === 0) {
      body.append(h('p', { class: 'p-muted' }, 'No pending friend requests.'));
      return;
    }
    for (const r of incoming) {
      const accept = h('button', { class: 'btn primary' }, icon('check'), 'Accept');
      accept.addEventListener('click', async () => {
        try {
          await api.acceptFriendRequest(r.id);
          toast(`${r.handle} is now a friend`, 'success');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const deny = h('button', { class: 'btn danger' }, icon('close'), 'Deny');
      deny.addEventListener('click', async () => {
        try {
          await api.denyFriendRequest(r.id);
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      body.append(requestRow(r, [accept, deny], 'wants to be your friend'));
    }
    for (const r of outgoing) {
      const cancel = h('button', { class: 'btn soft' }, 'Cancel');
      cancel.addEventListener('click', async () => {
        try {
          await api.denyFriendRequest(r.id);
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      body.append(requestRow(
        r, [cancel],
        r.state === 'denied' ? 'declined' : 'awaiting their answer'));
    }
  }

  async function renderGroupInvites(): Promise<void> {
    const invites = await api.myGroupInvites();
    clear(invitesBox);
    const { card, body } = socialCard('Group invites', 'Join groups you were invited to');
    invitesBox.append(card);
    const incoming = invites.filter((i) => i.direction === 'incoming');
    const outgoing = invites.filter((i) => i.direction === 'outgoing');
    if (incoming.length === 0 && outgoing.length === 0) {
      body.append(h('p', { class: 'p-muted' }, 'No group invites.'));
      return;
    }
    for (const invite of incoming) {
      const accept = h('button', { class: 'btn primary' }, icon('check'), 'Join');
      accept.addEventListener('click', async () => {
        try {
          await api.acceptGroupInvite(invite.id);
          toast(`Joined “${invite.group_name}”`, 'success');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const deny = h('button', { class: 'btn danger' }, icon('close'), 'Decline');
      deny.addEventListener('click', async () => {
        try {
          await api.denyGroupInvite(invite.id);
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      body.append(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('share'),
          h('span', null, invite.inviter),
          h('span', { class: 'p-muted' }, `invited you to join “${invite.group_name}”`)),
        h('span', { class: 'settings-row-actions' }, accept, deny)));
    }
    for (const invite of outgoing) {
      const cancel = h('button', { class: 'btn soft' }, 'Cancel');
      cancel.addEventListener('click', async () => {
        try {
          await api.cancelGroupInvite(invite.id);
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      body.append(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('link'),
          h('span', null, invite.group_name),
          h('span', { class: 'p-muted' },
            invite.state === 'denied' ? '— declined' : `— invited ${invite.invitee}, awaiting approval`)),
        h('span', { class: 'settings-row-actions' }, cancel)));
    }
  }

  async function renderFriends(): Promise<void> {
    const friends = await api.friendList();
    clear(friendsBox);
    const addBtn = h('button', {
      class: 'btn soft',
      onClick: () => void addFriendDialog(),
    }, icon('plus'), 'Add friend');
    const { card, body } = socialCard('Friends', '', addBtn);
    friendsBox.append(card);

    if (friends.length === 0) {
      body.append(h('p', { class: 'p-muted' },
        'No friends yet — add someone on this domain or a federated one.'));
      return;
    }
    for (const f of friends) {
      const row = h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, presenceDot(f.presence),
          h('span', null, f.handle),
          f.domain === '' ? h('span', { class: 'p-muted' }, 'this domain') : null),
        h('span', { class: 'settings-row-actions' }));
      const unfriendBtn = h('button', { class: 'btn soft danger-hover' }, 'Unfriend');
      unfriendBtn.addEventListener('click', async () => {
        const ok = await confirmDialog('Unfriend',
          `Remove ${f.handle} from your friends? Chats and shares you already ` +
          'set up are untouched.', 'Unfriend');
        if (!ok) return;
        try {
          await api.unfriend(f.id);
          toast(`Unfriended ${f.handle}`);
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      row.querySelector('.settings-row-actions')!.append(unfriendBtn);
      body.append(row);
    }
  }

  // Pick a person on this domain or a federated one and send a request.
  // Suggests everyone addressable minus the people already in the graph.
  async function addFriendDialog(): Promise<void> {
    const [friends, requests, blocked] = await Promise.all([
      api.friendList(), api.friendRequests(), api.listBlocks(),
    ]);
    const taken = new Set([
      ...friends.map((f) => f.id),
      ...requests.filter((r) => r.state === 'pending').map((r) => r.user_id),
      ...blocked.map((b) => b.user_id),
    ]);
    const domains = await api.chatDomains();
    const domainSelect = h('select') as HTMLSelectElement;
    const peopleSelect = h('select') as HTMLSelectElement;
    const handleInput = h('input', {
      type: 'text', class: 'input hidden', placeholder: 'name@friend-domain',
    }) as HTMLInputElement;

    const loadPeople = async (): Promise<void> => {
      const domain = domainSelect.value;
      peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
      try {
        const options = [h('option', { value: '' }, '— pick a person —')];
        if (domain === '') {
          const users = await api.listUsers('');
          for (const u of users.filter((u) => !taken.has(u.id))) {
            options.push(h('option', { value: u.username }, u.username));
          }
        } else {
          for (const handle of await api.chatPeople(domain)) {
            const name = handle.slice(0, handle.indexOf('@'));
            const known = [...friends, ...requests, ...blocked]
              .find((p) => p.username === name && p.domain === domain);
            if (known !== undefined) continue;
            options.push(h('option', { value: handle }, handle));
          }
        }
        if (options.length === 1) {
          options.push(h('option', { value: '' }, '— everyone here is already in your graph —'));
        }
        peopleSelect.replaceChildren(...options);
      } catch {
        peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
      }
    };

    const errorBox = h('div', { class: 'form-error' });
    const submit = async (): Promise<void> => {
      errorBox.textContent = '';
      const manual = handleInput.classList.contains('hidden') ? '' : handleInput.value.trim();
      const handle = manual || peopleSelect.value;
      if (!handle) return;
      try {
        const r = await api.sendFriendRequest(handle);
        toast(`Friend request sent to ${r.handle}`, 'success');
        done();
        await render();
      } catch (err) {
        errorBox.textContent = (err as Error).message;
      }
    };

    domainSelect.replaceChildren(...domains.map((d) => h('option', { value: d.domain }, d.label)));
    domainSelect.addEventListener('change', () => void loadPeople());
    peopleSelect.addEventListener('change', () => {
      handleInput.classList.add('hidden');
    });
    void loadPeople();

    const done = (): void => backdrop.remove();
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        void submit();
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Domain'), domainSelect),
      h('div', { class: 'field' }, h('label', null, 'Person'), peopleSelect),
      handleInput,
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done() }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, icon('link'), 'Send request')));
    const backdrop = h('div', { class: 'modal-backdrop' });
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, icon('link'), h('h2', null, 'Add a friend')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done();
    });
    document.body.append(backdrop);
  }

  async function renderBlocked(): Promise<void> {
    const blocks = await api.listBlocks();
    clear(blockedBox);
    const { card, body } = socialCard('Blocked',
      'Blocking removes you from their spaces and stops new shares');
    blockedBox.append(card);

    // The same domain + person dropdowns the friend dialog uses — no free
    // text: local accounts pick by name, federated ones by their directory
    // handle (resolved server-side when the block lands).
    const blockedIds = new Set<string>(blocks.map((b) => b.user_id));
    const domains = await api.chatDomains();
    const domainSelect = h('select', { class: 'select-regmode' }) as HTMLSelectElement;
    const peopleSelect = h('select', { class: 'select-regmode' }) as HTMLSelectElement;

    const loadPeople = async (): Promise<void> => {
      const domain = domainSelect.value;
      peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
      try {
        const options = [h('option', { value: '' }, '— pick a person —')];
        if (domain === '') {
          const users = await api.listUsers('');
          for (const u of users.filter((u) => !blockedIds.has(u.id))) {
            options.push(h('option', { value: u.username }, u.username));
          }
        } else {
          for (const handle of await api.chatPeople(domain)) {
            const name = handle.slice(0, handle.indexOf('@'));
            const known = blocks.find((b) => b.username === name && b.domain === domain);
            if (known !== undefined) continue;
            options.push(h('option', { value: handle }, handle));
          }
        }
        if (options.length === 1) {
          options.push(h('option', { value: '' }, '— no one to block here —'));
        }
        peopleSelect.replaceChildren(...options);
      } catch {
        peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
      }
    };

    domainSelect.replaceChildren(...domains.map((d) => h('option', { value: d.domain }, d.label)));
    domainSelect.addEventListener('change', () => void loadPeople());
    void loadPeople();

    const blockBtn = h('button', { class: 'btn primary', type: 'submit' }, 'Block');
    // The heading and the picker live on separate rows: one flex row would
    // squeeze the hint between the label and two dropdowns.
    body.append(h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Block someone'),
        h('span', { class: 'p-muted' }, 'No shares, no messages, no new friend requests'))));
    body.append(h('form', {
      class: 'settings-row',
      onSubmit: async (event: Event) => {
        event.preventDefault();
        const handle = peopleSelect.value;
        if (!handle) return;
        try {
          const entry = await api.blockUser(handle);
          toast(`Blocked ${entry.handle}`, 'success');
          emit('spaces-changed');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      },
    },
      h('div', { class: 'grid-2' }, domainSelect, peopleSelect),
      h('span', { class: 'admin-actions' }, blockBtn)));
    if (blocks.length === 0) {
      body.append(h('p', { class: 'p-muted' }, 'You have not blocked anyone.'));
    }
    for (const block of blocks) {
      const row = h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('close'),
          h('span', null, block.handle)),
        h('button', { class: 'btn soft' }, 'Unblock'));
      row.querySelector('button')!.addEventListener('click', async () => {
        try {
          await api.unblockUser(block.user_id);
          toast(`Unblocked ${block.handle}`, 'success');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      body.append(row);
    }
  }

  // ---- groups (moved from the Sharing page; unchanged API) ----------------

  async function renderGroups(): Promise<void> {
    const groups = await api.listGroups();
    clear(groupBox);
    groupBox.append(h('div', { class: 'sharing-section-head' },
      h('h2', { class: 'page-title' }, 'Groups'),
      h('span', { class: 'p-muted' }, 'sharing lists — members need not be friends'),
      h('button', {
        class: 'btn soft',
        onClick: async () => {
          const name = await promptDialog('New group', 'Group name');
          if (!name) return;
          try {
            await api.createGroup(name);
            toast(`Group “${name}” created`, 'success');
            await renderGroups();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      }, icon('plus'), 'New group')));

    if (groups.length === 0) {
      groupBox.append(h('div', { class: 'empty-state' }, icon('share'),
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
                    emit('spaces-changed');
                  } catch (err) {
                    toast((err as Error).message, 'error');
                  }
                },
              }, icon('close'))
            : null),
        membersBox);
      groupBox.append(card);

      const loadMembers = async () => {
        const members = await api.listGroupMembers(group.id);
        clear(membersBox);
        if (group.owned) {
          // Local people only: membership now needs the invitee's approval,
          // and federated users cannot use space grants across domains.
          const person = personPicker({ localOnly: true });
          membersBox.append(h('form', {
            onSubmit: async (event: Event) => {
              event.preventDefault();
              try {
                const pick = await person.picked();
                if (pick == null) return;
                await api.inviteGroupMember(group.id, pick.id);
                person.clear();
                await loadMembers();
                toast(`Invite sent to ${pick.name}`, 'success');
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            },
          },
            h('div', { class: 'grid-2' },
              person.element,
              h('div', { class: 'field' }, h('label', null, '\u00a0'),
                h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Invite')))));
          const invites = await api.groupInvitesForGroup(group.id);
          for (const invite of invites) {
            const cancelBtn = h('button', { class: 'icon-btn danger', title: 'Cancel invite' },
              icon('close'));
            cancelBtn.addEventListener('click', async () => {
              try {
                await api.cancelGroupInvite(invite.id);
                await loadMembers();
                toast('Invite cancelled');
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            });
            membersBox.append(h('div', { class: 'share-row invited' },
              icon('link'),
              h('span', { class: 'share-meta' }, invite.invitee,
                h('span', { class: 'p-muted' },
                  invite.state === 'denied' ? ' — declined' : ' — invited, awaiting approval')),
              invite.state === 'pending' ? cancelBtn : null));
          }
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

  async function render(): Promise<void> {
    await Promise.all([
      renderRequests(), renderGroupInvites(), renderFriends(), renderGroups(), renderBlocked(),
    ]);
  }

  clear(root);
  root.append(
    h('div', { class: 'sharing-page' },
      h('div', { class: 'page-head' },
        h('h1', { class: 'page-title' }, 'Social'),
        h('span', { class: 'spacer' }),
        h('span', { class: 'drop-hint' },
          'Friends gate chats and direct shares; groups stay open')),
      requestsBox,
      invitesBox,
      friendsBox,
      groupBox,
      blockedBox),
  );
  await render();
}
