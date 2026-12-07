// Owner-side share modal: public links (read-only, optional password/expiry)
// plus the People tab for user/group grants with viewer/editor roles.

import { api, type GroupInfo, type NodeInfo, type ShareInfo } from '../api';
import { clear, h } from '../dom';
import { fmtRelative } from '../format';
import { icon } from '../icons';
import { toast } from './toast';

const EXPIRY_CHOICES: Array<[string, number | null]> = [
  ['Never', null],
  ['1 hour', 3600],
  ['1 day', 86_400],
  ['7 days', 604_800],
  ['30 days', 2_592_000],
];

export async function shareDialog(node: NodeInfo): Promise<void> {
  const resultBox = h('div');
  const existingBox = h('div', { class: 'share-existing' });
  const peopleBox = h('div', { class: 'share-existing' });

  const expiry = h('select', null,
    ...EXPIRY_CHOICES.map(([label, seconds]) =>
      h('option', { value: String(seconds ?? '') }, label))) as HTMLSelectElement;
  const password = h('input', {
    type: 'text',
    placeholder: 'Optional password',
    autocomplete: 'off',
  }) as HTMLInputElement;

  const backdrop = h('div', { class: 'modal-backdrop' });
  const modal = h('div', { class: 'modal' },
    h('div', { class: 'modal-head' },
      icon('share'),
      h('h2', null, `Share “${node.name}”`),
      h('button', {
        class: 'icon-btn',
        title: 'Close',
        onClick: () => backdrop.remove(),
      }, icon('close'))),
    h('form', {
      onSubmit: async (event: Event) => {
        event.preventDefault();
        try {
          const ttl = expiry.value ? Number(expiry.value) : null;
          const share = await api.createShare(node.id, 'read', ttl, password.value || null);
          password.value = '';
          showLink(share);
          await listExisting();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Link expires'), expiry),
      h('div', { class: 'field' }, h('label', null, 'Password'), password),
      h('button', { class: 'btn', type: 'submit' }, icon('link'), 'Create read-only link'),
    ),
    resultBox,
    existingBox,
    peopleBox,
  );
  backdrop.append(modal);
  backdrop.addEventListener('click', (event) => {
    if (event.target === backdrop) backdrop.remove();
  });
  document.body.append(backdrop);

  function showLink(share: ShareInfo): void {
    const url = `${location.origin}${location.pathname}#/share/${share.link_token ?? ''}`;
    const code = h('code', null, url);
    resultBox.replaceChildren(
      h('div', { class: 'share-link-box' }, code,
        h('button', {
          class: 'icon-btn',
          title: 'Copy link',
          onClick: async () => {
            await navigator.clipboard.writeText(url);
            toast('Link copied', 'success');
          },
        }, icon('copy'))),
    );
  }

  async function listExisting(): Promise<void> {
    const shares = await api.listShares(node.id);
    existingBox.replaceChildren(
      h('div', { class: 'side-label' }, 'Existing links'),
      ...shares.map((share) => h('div', { class: 'share-row' },
        icon('link'),
        h('span', { class: 'share-meta' },
          (share.has_password ? 'password · ' : '') +
          (share.expires_at ? `expires ${fmtRelative(share.expires_at)}` : 'no expiry')),
        h('button', {
          class: 'icon-btn danger',
          title: 'Revoke',
          onClick: async () => {
            try {
              await api.revokeShare(share.id);
              toast('Link revoked');
              await listExisting();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, icon('trash')))),
    );
    if (shares.length === 0) {
      existingBox.replaceChildren(h('div', { class: 'share-row' }, 'No active links yet'));
    }
  }

  async function listPeople(): Promise<void> {
    const groups = await api.listGroups();
    const myGroups = groups.filter((group: GroupInfo) => group.owned);

    const principal = h('input', {
      type: 'text',
      placeholder: 'user email, or pick a group',
    }) as HTMLInputElement;
    const role = h('select', null,
      h('option', { value: 'viewer' }, 'Viewer — read only'),
      h('option', { value: 'editor' }, 'Editor — can upload')) as HTMLSelectElement;
    const groupSelect = h('select', null,
      h('option', { value: '' }, '— one of your groups —'),
      ...myGroups.map((group: GroupInfo) => h('option', { value: group.id }, group.name)),
    ) as HTMLSelectElement;
    const grantRows = h('div');
    groupSelect.addEventListener('change', () => {
      if (groupSelect.value) principal.value = groupSelect.value;
    });

    const renderGrants = async () => {
      const list = await api.listNodeGrants(node.id);
      clear(grantRows);
      if (list.length === 0) {
        grantRows.append(h('div', { class: 'share-row' }, 'Not shared with anyone yet'));
        return;
      }
      for (const grant of list) {
        grantRows.append(h('div', { class: 'share-row' },
          icon(grant.principal_type === 'group' ? 'share' : 'ether'),
          h('span', { class: 'share-meta' },
            `${grant.principal_name} · ${grant.role === 'editor' ? 'editor' : 'viewer'}`),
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

    peopleBox.replaceChildren(
      h('div', { class: 'side-label' }, 'Share with people'),
      h('form', {
        onSubmit: async (event: Event) => {
          event.preventDefault();
          const value = principal.value.trim();
          if (!value) return;
          const asGroup = myGroups.some((group: GroupInfo) => group.id === value);
          try {
            await api.createGrant(node.space_id, node.id, asGroup ? 'group' : 'user', value,
              role.value as 'viewer' | 'editor');
            principal.value = '';
            groupSelect.value = '';
            toast('Shared', 'success');
            await renderGrants();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      },
        h('div', { class: 'grid-2' },
          h('div', { class: 'field' }, h('label', null, 'User email / group id'), principal),
          h('div', { class: 'field' }, h('label', null, 'Role'), role)),
        myGroups.length > 0
          ? h('div', { class: 'field' }, h('label', null, 'Your groups'), groupSelect)
          : null,
        h('button', { class: 'btn soft', type: 'submit' }, icon('plus'), 'Share')),
      grantRows,
    );
    await renderGrants();
  }

  await listExisting();
  await listPeople();
}
