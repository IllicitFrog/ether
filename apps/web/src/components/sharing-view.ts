// Sharing page: whole-space grants per owned space. Spaces shared with
// you live in the sidebar and Settings; group management lives in Social.

import { api, type GrantInfo, type GroupInfo } from '../api';
import { clear, h } from '../dom';
import { fmtWhen } from '../format';
import { icon } from '../icons';
import { personPicker } from './person-picker';
import { toast } from './toast';

export async function sharingView(root: HTMLElement): Promise<void> {
  const spacesBox = h('div', { class: 'sharing-section' });

  async function renderSpaces(): Promise<void> {
    const [spaces, groups, transfers] = await Promise.all([
      api.listSpaces(), api.listGroups(), api.listSpaceTransfers(),
    ]);
    // The owner shares with friends or with any group they have a place in.
    const shareableGroups = groups;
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
      const card = h('div', { class: 'card sharing-card' },
        h('div', { class: 'modal-head' },
          icon('ether'), h('h2', null, space.name),
          h('span', { class: 'spacer' })));
      spacesBox.append(card);

      const renderGrants = async (): Promise<void> => {
        const grants: GrantInfo[] = await api.listSpaceGrants(space.id);
        clear(rows);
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
      await renderGrants();

      // The owner shares with friends (person) or with a group they have a
      // place in — owned or joined.
      const person = personPicker({ friendsOnly: true });
      const role = h('select', null,
        h('option', { value: 'viewer' }, 'Viewer — read only'),
        h('option', { value: 'editor' }, 'Editor — can upload')) as HTMLSelectElement;
      const groupSelect = h('select', null,
        h('option', { value: '' },
          shareableGroups.length > 0 ? '— one of your groups —' : '— no groups —'),
        ...shareableGroups.map((group: GroupInfo) => h('option', { value: group.id }, group.name)),
      ) as HTMLSelectElement;
      card.append(h('form', {
        onSubmit: async (event: Event) => {
          event.preventDefault();
          try {
            const pick = await person.picked();
            if (pick != null) {
              await api.createGrant(space.id, null, 'user', '',
                role.value as 'viewer' | 'editor', pick.id);
              person.clear();
              toast(`“${space.name}” shared with ${pick.name}`, 'success');
              await renderGrants();
              return;
            }
          } catch (err) {
            toast((err as Error).message, 'error');
            return;
          }
          if (!groupSelect.value) return;
          try {
            await api.createGrant(space.id, null, 'group', groupSelect.value,
              role.value as 'viewer' | 'editor');
            groupSelect.value = '';
            toast(`“${space.name}” shared with your group`, 'success');
            await renderGrants();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      },
        h('div', { class: 'grid-2' },
          person.element,
          h('div', { class: 'field' }, h('label', null, 'Group'), groupSelect),
          h('div', { class: 'field' }, h('label', null, 'Role'), role)),
        h('button', { class: 'btn soft', type: 'submit' }, icon('plus'),
          'Share')));
    }
  }

  clear(root);
  root.append(
    h('div', { class: 'sharing-page' },
      h('div', { class: 'page-head' },
        h('h1', { class: 'page-title' }, 'Sharing'),
        h('span', { class: 'spacer' }),
        h('span', { class: 'drop-hint' },
          'Public links are read-only; share with people or groups for edit access')),
      spacesBox),
  );
  await renderSpaces();
}
