// Per-user settings: account (password change) and space lifecycle
// (soft delete with a recoverable grace window, restore).

import { api, type SpaceInfo } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit } from '../state';
import { toast } from './toast';

export async function settingsView(main: HTMLElement, me: { id: string; email: string; role: string }): Promise<void> {
  const body = h('div', { class: 'settings' });

  const renderPassword = () => {
    const current = h('input', {
      class: 'input', type: 'password', placeholder: 'Current password',
    }) as HTMLInputElement;
    const next = h('input', {
      class: 'input', type: 'password', placeholder: 'New password (8+ characters)',
    }) as HTMLInputElement;
    const confirm = h('input', {
      class: 'input', type: 'password', placeholder: 'Repeat new password',
    }) as HTMLInputElement;
    const form = h('form', { class: 'p-form settings-form' },
      h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'Current password'), current),
      h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'New password'), next),
      h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'Repeat new password'), confirm),
      h('div', { class: 'p-form-actions' },
        h('button', { class: 'btn primary', type: 'submit' }, 'Change password'),
      ),
    ) as HTMLFormElement;
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (next.value !== confirm.value) {
        toast('New passwords do not match', 'error');
        return;
      }
      try {
        await api.changePassword(current.value, next.value);
        toast('Password changed; other sessions were signed out', 'success');
        form.reset();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Account'),
        h('span', { class: 'drop-hint' }, `${me.email} · ${me.role}`)),
      h('div', { class: 'settings-card-body' },
        h('p', { class: 'p-muted' },
          'Changing your password signs out every other session.'),
        form));
  };

  const renderSpaces = (spaces: SpaceInfo[]) => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Your spaces'),
        h('span', { class: 'drop-hint' }, 'Deleting keeps a space recoverable for the grace period')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    if (spaces.length === 0) {
      bodyBox.append(h('p', { class: 'p-muted' }, 'No spaces yet.'));
    }
    for (const s of spaces) {
      const row = h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('ether'), h('span', null, s.name),
          h('code', { class: 'p-muted' }, s.kind)),
        h('button', { class: 'btn soft danger-hover' }, icon('trash'), 'Delete'));
      const btn = row.querySelector('button')!;
      btn.addEventListener('click', async () => {
        if (!confirm(`Delete space “${s.name}”? You can restore it during the grace period.`)) return;
        try {
          await api.deleteSpace(s.id);
          toast(`Space “${s.name}” deleted (recoverable)`, 'success');
          emit('spaces-changed');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      bodyBox.append(row);
    }
    card.append(bodyBox);
    return card;
  };

  const renderDeleted = (rows: { id: string; name: string; kind: string; days_left: number }[]) => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Recently deleted')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    if (rows.length === 0) {
      bodyBox.append(h('p', { class: 'p-muted' }, 'Nothing deleted within the grace period.'));
    }
    for (const r of rows) {
      const row = h('div', { class: 'settings-row settings-row-deleted' },
        h('span', { class: 'settings-row-name' }, icon('restore'), h('span', null, r.name),
          h('span', { class: 'p-badge' }, `${r.days_left} day${r.days_left === 1 ? '' : 's'} left`)),
        h('button', { class: 'btn soft' }, icon('restore'), 'Restore'));
      row.querySelector('button')!.addEventListener('click', async () => {
        try {
          await api.restoreSpace(r.id);
          toast(`Space “${r.name}” restored`, 'success');
          emit('spaces-changed');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      bodyBox.append(row);
    }
    card.append(bodyBox);
    return card;
  };

  async function render(): Promise<void> {
    const [spaces, deleted] = await Promise.all([api.listSpaces(), api.deletedSpaces()]);
    body.replaceChildren(
      h('h1', { class: 'page-title' }, 'Settings'),
      renderPassword(),
      renderSpaces(spaces),
      renderDeleted(deleted),
    );
  }

  await render();
  clear(main);
  main.append(body);
}
