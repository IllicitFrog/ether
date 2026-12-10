// Owner-side share modal: public read-only links with optional password and
// expiry. Per-person access is granted at the space level in Sharing & groups.

import { api, type NodeInfo, type ShareInfo } from '../api';
import { h } from '../dom';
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


  await listExisting().catch(() => undefined); // section stays hidden on failure
}
