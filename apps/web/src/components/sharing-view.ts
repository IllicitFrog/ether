// Sharing & groups page: whole-space grants per owned space, group management, and
// friends. Spaces and groups are master-detail: the list selects, the pane edits.

import { api, type GrantInfo, type GroupInfo } from '../api';
import { clear, h } from '../dom';
import { fmtWhen } from '../format';
import { icon } from '../icons';
import { emit, state } from '../state';
import { confirmDialog, promptDialog } from './dialog';
import { personPicker } from './person-picker';
import { presenceDot } from './presence';
import { toast } from './toast';

export async function sharingView(root: HTMLElement): Promise<void> {
  const spacesBox = h('div', { class: 'sharing-section' });
  const friendsBox = h('div', { class: 'sharing-section' });
  const groupsBox = h('div', { class: 'sharing-section' });
  let openSpaceId: string | null = null;
  let openGroupId: string | null = null;
  let openFriendId: string | null = null;

  // Friends: remote people only. Local users are available directly; a
  // request is how someone on ANOTHER server enters your chats and shares.
  async function renderFriends(): Promise<void> {
    const [friends, requests] = await Promise.all([
      api.listFriends(), api.listFriendRequests(),
    ]);
    clear(friendsBox);
    const incoming = requests.filter((r) => r.direction === 'incoming');
    const outgoing = requests.filter((r) => r.direction === 'outgoing');

    const addFriend = (): void => {
      void (async () => {
        // The dialog offers known server domains as a hint — never a
        // directory of anyone's users.
        let domainHint = 'Who on another server are you asking for?';
        try {
          const domains = (await api.chatDomains()).filter((d) => d.domain !== '');
          if (domains.length > 0) {
            domainHint += ` Known servers: ${domains.map((d) => d.domain).join(', ')}`;
          }
        } catch {
          /* the hint is optional */
        }
        const handle = await new Promise<string | null>((resolve) => {
          const errorBox = h('div', { class: 'form-error' });
          const input = h('input', {
            class: 'text-input', type: 'text', placeholder: 'myfriend@theirdomain.example',
          }) as HTMLInputElement;
          const backdrop = h('div', { class: 'modal-backdrop' });
          const done = (value: string | null): void => {
            backdrop.remove();
            resolve(value);
          };
          backdrop.addEventListener('click', (event: Event) => {
            if (event.target === backdrop) done(null);
          });
          const form = h('form', {
            onSubmit: (event: Event) => {
              event.preventDefault();
              const target = input.value.trim();
              if (!target) {
                errorBox.textContent = 'Type a handle like myfriend@theirdomain.example';
                return;
              }
              done(target);
            },
          },
            h('div', { class: 'modal-card' },
              h('div', { class: 'modal-head' }, icon('chat'), h('h2', null, 'Add a friend'),
                h('button', {
                  class: 'icon-btn', type: 'button', 'aria-label': 'Close',
                  onClick: () => done(null),
                }, icon('close'))),
              h('p', { class: 'p-muted' }, domainHint),
              h('div', { class: 'field' }, h('label', null, 'Handle'), input),
              errorBox,
              h('button', { class: 'btn primary', type: 'submit' }, 'Send friend request')));
          backdrop.append(form);
          document.body.append(backdrop);
          input.focus();
        });
        if (!handle) return;
        try {
          await api.sendFriendRequest(handle);
          toast(`Friend request sent to ${handle}`, 'success');
          await renderFriends();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      })();
    };

    friendsBox.append(h('div', { class: 'sharing-section-head' },
      h('h2', { class: 'page-title' }, 'Friends'),
      h('button', { class: 'btn soft', onClick: addFriend }, icon('plus'), 'Add friend')));

    if (incoming.length > 0) {
      const card = h('div', { class: 'card sharing-card' },
        h('h2', null, 'Requests for you'));
      for (const request of incoming) {
        card.append(h('div', { class: 'sharing-list' },
          h('span', null, request.handle),
          h('div', { class: 'row-between' },
            h('button', {
              class: 'btn primary',
              onClick: async () => {
                try {
                  await api.acceptFriendRequest(request.id);
                  toast(`${request.handle} is now a friend`, 'success');
                  await renderFriends();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Accept'),
            h('button', {
              class: 'btn ghost',
              onClick: async () => {
                try {
                  await api.denyFriendRequest(request.id);
                  await renderFriends();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Decline'))));
      }
      friendsBox.append(card);
    }

    if (outgoing.length > 0) {
      const card = h('div', { class: 'card sharing-card' },
        h('h2', null, 'Your requests'));
      for (const request of outgoing) {
        const waiting = request.state === 'pending';
        card.append(h('div', { class: 'sharing-list' },
          h('span', null, request.handle,
            h('span', { class: 'badge soft' },
              waiting ? 'awaiting their answer' : 'declined')),
          h('div', { class: 'row-between' },
            h('button', {
              class: 'btn ghost',
              onClick: async () => {
                try {
                  // A pending row withdraws through the deny endpoint (deny doubles as cancel);
                  // a declined row is plain deletion, which unfriend handles.
                  if (waiting) {
                    await api.denyFriendRequest(request.id);
                    toast(`Cancelled the request to ${request.handle}`);
                  } else {
                    await api.unfriend(request.user_id);
                  }
                  await renderFriends();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, waiting ? 'Cancel' : 'Remove'))));
      }
      friendsBox.append(card);
    }

    if (friends.length > 0) {
      // Same master-detail as spaces and groups: the left pane groups friends
      // by home server (bare names — the domain letterbox says the rest), the
      // right pane shows the selected friend with the unfriend action.
      const byDomain = new Map<string, typeof friends>();
      for (const friend of friends) {
        const group = byDomain.get(friend.domain) ?? [];
        group.push(friend);
        byDomain.set(friend.domain, group);
      }
      const domains = [...byDomain.keys()].sort((a, b) => a.localeCompare(b));
      if (!openFriendId || !friends.some((f) => f.id === openFriendId)) {
        openFriendId = friends[0].id;
      }

      const list = h('div', { class: 'sharing-list' });
      const detail = h('div', { class: 'space-detail' });
      const split = h('div', { class: 'sharing-split' },
        h('div', { class: 'card sharing-card' }, list),
        h('div', { class: 'card sharing-card' }, detail));
      friendsBox.append(split);

      const showFriend = (friendId: string): void => {
        const friend = friends.find((f) => f.id === friendId);
        if (friend == null) return;
        clear(detail);
        detail.append(
          h('div', { class: 'share-head' },
            presenceDot(friend.presence),
            h('h3', null, friend.username),
            h('span', { class: 'badge soft' }, friend.domain),
            h('span', { class: 'spacer' }),
            h('button', {
              class: 'btn danger',
              onClick: async () => {
                const sure = await confirmDialog(`Unfriend ${friend.handle}?`,
                  'They disappear from your chats and pickers on this server.');
                if (!sure) return;
                try {
                  await api.unfriend(friend.id);
                  toast(`Unfriended ${friend.handle}`);
                  await renderFriends();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Unfriend')));
      };

      for (const domain of domains) {
        list.append(h('div', { class: 'p-muted friends-domain' }, domain));
        const group = byDomain.get(domain)!
          .sort((a, b) => a.username.localeCompare(b.username));
        for (const friend of group) {
          const row = h('div', {
            class: `share-row clickable${friend.id === openFriendId ? ' selected' : ''}`,
            role: 'button', tabindex: '0',
          },
            presenceDot(friend.presence),
            h('span', { class: 'share-meta' }, friend.username));
          const select = (): void => {
            openFriendId = friend.id;
            for (const other of list.querySelectorAll('.share-row')) {
              other.classList.toggle('selected', other === row);
            }
            showFriend(friend.id);
          };
          row.addEventListener('click', select);
          row.addEventListener('keydown', (event: Event) => {
            if ((event as KeyboardEvent).key === 'Enter' ||
                (event as KeyboardEvent).key === ' ') {
              event.preventDefault();
              select();
            }
          });
          list.append(row);
        }
      }
      showFriend(openFriendId);
    }

    if (incoming.length === 0 && outgoing.length === 0 && friends.length === 0) {
      friendsBox.append(h('div', { class: 'empty-state' }, icon('chat'),
        h('span', null,
          'Everyone on this server is already available — friend requests are ',
          'for people on other servers (user@domain)')));
    }
  }

  async function renderSpaces(): Promise<void> {
    const [spaces, groups, users, transfers] = await Promise.all([
      api.listSpaces(), api.listGroups(), api.listUsers(), api.listSpaceTransfers(),
    ]);
    // The owner of a space may share it with any group they have a place in —
    // owned or joined.
    const shareableGroups = groups;
    clear(spacesBox);

    // Offers I received: accept moves the space (and its byte accounting)
    // onto my quota; decline hands nothing.
    if (transfers.incoming.length > 0) {
      const offerCard = h('div', { class: 'card sharing-card' },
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

    spacesBox.append(h('h2', { class: 'page-title' }, 'Your spaces'));
    if (spaces.length === 0) {
      spacesBox.append(h('div', { class: 'empty-state' }, icon('ether'),
        h('span', null, 'You have no spaces yet')));
      return;
    }
    if (!openSpaceId || !spaces.some((s) => s.id === openSpaceId)) {
      openSpaceId = spaces[0].id;
    }

    const list = h('div', { class: 'sharing-list' });
    const detail = h('div', { class: 'space-detail' });
    const split = h('div', { class: 'sharing-split' },
      h('div', { class: 'card sharing-card' }, list),
      h('div', { class: 'card sharing-card' }, detail));
    spacesBox.append(split);

    // Rebuilds the edit pane for the selected space: the share and transfer
    // forms plus the live grant list.
    const showSpace = (spaceId: string): void => {
      const space = spaces.find((s) => s.id === spaceId);
      if (space == null) return;
      const pending = transfers.outgoing.find((offer) => offer.space_id === space.id);
      const rows = h('div', { class: 'sharing-list' });
      clear(detail);
      detail.append(
        h('div', { class: 'share-head' },
          h('h3', null, space.name),
          pending ? h('span', { class: 'badge soft' }, 'ownership offered') : null));

      // Cross-server space grants ride admin-paired servers: friends on
      // TOFU-pinned domains are offered but locked until the pairing.
      const person = personPicker({ forSharing: true });
      const role = h('select', null,
        h('option', { value: 'viewer' }, 'Viewer — read only'),
        h('option', { value: 'editor' }, 'Editor — can upload')) as HTMLSelectElement;
      const groupSelect = h('select', null,
        h('option', { value: '' }, '— one of your groups —'),
        ...shareableGroups.map((group: GroupInfo) => h('option', { value: group.id }, group.name)),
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
                  // Revoking a whole-space group grant files the space back
                  // into the sidebar's own Spaces list.
                  if (grant.node_id == null && grant.principal_type === 'group') {
                    emit('spaces-changed');
                  }
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, icon('trash'))));
        }
      };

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

      detail.append(
        h('form', {
          onSubmit: async (event: Event) => {
            event.preventDefault();
            try {
              if (groupSelect.value) {
                await api.createGrant(space.id, null, 'group', groupSelect.value,
                  role.value as 'viewer' | 'editor');
                groupSelect.value = '';
                // The space files under the group in the sidebar.
                emit('spaces-changed');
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
          shareableGroups.length > 0
            ? h('div', { class: 'field' },
                h('label', null, 'Or pick one of your groups'), groupSelect)
            : null,
          h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Share space')),
        h('div', { class: 'grid-2' },
          h('div', { class: 'field' }, h('label', null, 'Transfer ownership'),
            transferSelect),
          h('div', { class: 'field' },
            h('label', null, pending ? 'Offer pending' : '\u00a0'),
            transferBtn, cancelPending)),
        rows);
      void renderGrants();
    };

    for (const space of spaces) {
      const row = h('div', {
        class: `share-row clickable${space.id === openSpaceId ? ' selected' : ''}`,
        role: 'button', tabindex: '0',
      },
        h('span', { class: 'share-meta' }, space.name),
        transfers.outgoing.some((offer) => offer.space_id === space.id)
          ? h('span', { class: 'badge soft' }, 'offered') : null);
      const select = (): void => {
        openSpaceId = space.id;
        for (const other of list.querySelectorAll('.share-row')) {
          other.classList.toggle('selected', other === row);
        }
        showSpace(space.id);
      };
      row.addEventListener('click', select);
      row.addEventListener('keydown', (event: Event) => {
        if ((event as KeyboardEvent).key === 'Enter' || (event as KeyboardEvent).key === ' ') {
          event.preventDefault();
          select();
        }
      });
      list.append(row);
    }
    showSpace(openSpaceId);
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
    if (!openGroupId || !groups.some((g) => g.id === openGroupId)) {
      openGroupId = groups[0].id;
    }

    const list = h('div', { class: 'sharing-list' });
    const detail = h('div', { class: 'space-detail' });
    const split = h('div', { class: 'sharing-split' },
      h('div', { class: 'card sharing-card' }, list),
      h('div', { class: 'card sharing-card' }, detail));
    groupsBox.append(split);

    // Rebuilds the edit pane for the selected group: the member list with its
    // add form (owner), remove and transfer actions.
    const showGroup = (groupId: string): void => {
      const group = groups.find((g) => g.id === groupId);
      if (group == null) return;
      const membersBox = h('div', { class: 'sharing-list' });
      clear(detail);
      detail.append(
        h('div', { class: 'share-head' },
          h('h3', null, group.name),
          h('span', { class: 'badge soft' },
            group.owned ? 'owner: you' : `owner: ${group.owner}`)),
        membersBox);

      const loadMembers = async () => {
        const members = await api.listGroupMembers(group.id);
        clear(membersBox);
        if (group.owned) {
          // Groups stay local: only direct person shares cross servers.
          const person = personPicker({ localOnly: true });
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
      void loadMembers();
    };

    for (const group of groups) {
      const row = h('div', {
        class: `share-row clickable${group.id === openGroupId ? ' selected' : ''}`,
        role: 'button', tabindex: '0',
      },
        h('span', { class: 'share-meta' }, group.name),
        h('span', { class: 'badge soft' },
          group.owned ? 'owner: you' : `owner: ${group.owner}`),
        group.owned ? h('button', {
          class: 'icon-btn danger',
          title: 'Delete group',
          onClick: async (event: Event) => {
            event.stopPropagation();
            try {
              await api.deleteGroup(group.id);
              toast(`Group “${group.name}” deleted`);
              // The group's grants cascade: spaces it held file back into
              // the owner's own Spaces list.
              emit('spaces-changed');
              await renderGroups();
              await renderSpaces();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, icon('trash')) : null,
        !group.owned ? h('button', {
          class: 'icon-btn danger',
          title: 'Leave group',
          onClick: async (event: Event) => {
            event.stopPropagation();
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
        }, icon('close')) : null);
      const select = (): void => {
        openGroupId = group.id;
        for (const other of list.querySelectorAll('.share-row')) {
          other.classList.toggle('selected', other === row);
        }
        showGroup(group.id);
      };
      row.addEventListener('click', select);
      row.addEventListener('keydown', (event: Event) => {
        if ((event as KeyboardEvent).key === 'Enter' || (event as KeyboardEvent).key === ' ') {
          event.preventDefault();
          select();
        }
      });
      list.append(row);
    }
    showGroup(openGroupId);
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
      groupsBox,
      friendsBox),
  );
  await renderSpaces();
  await renderFriends();
  await renderGroups();
}
