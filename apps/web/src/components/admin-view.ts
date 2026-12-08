// Admin console: users & quotas, instance settings, stats and the audit log.
// Rendered for users with role === 'admin'.

import { api } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog } from './dialog';
import { toast } from './toast';

interface AdminUser {
  id: string;
  email: string;
  role: string;
  disabled: boolean;
  approved: boolean;
  deleted_at: string | null;
  days_left: number | null;
  quota_bytes: number;
  used_bytes: number;
  created_at: string;
}

interface AdminSettings {
  space_grace_days: number;
  user_grace_days: number;
  registration_mode: 'public' | 'approval';
}

interface AuditRow {
  id: number;
  actor_email: string;
  action: string;
  target: string;
  detail: Record<string, unknown>;
  created_at: string;
}

interface AdminStats {
  users: number;
  spaces: number;
  nodes: number;
  chunks: number;
  storage_bytes: number;
}

function bytes(n: number): string {
  const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB'];
  let v = n;
  let u = 0;
  while (v >= 1024 && u < units.length - 1) {
    v /= 1024;
    u += 1;
  }
  return `${v.toFixed(1)} ${units[u]}`;
}

async function getJson<T>(path: string): Promise<T> {
  const o = await api.adminGet<T>(path);
  return o;
}

export async function adminView(main: HTMLElement, me: { id: string; role: string }): Promise<void> {
  if (me.role !== 'admin') {
    clear(main);
    main.append(
      h('div', { class: 'empty-state' }, icon('close'),
        h('strong', null, 'Admins only'),
        h('span', { class: 'drop-hint' }, 'This page requires the admin role.')),
    );
    return;
  }

  const body = h('div', { class: 'admin' });

  const refreshStats = async () => {
    const stats = await getJson<AdminStats>('/api/v1/admin/stats');
    const box = h('div', { class: 'admin-stats' });
    const cards: Array<[string, string]> = [
      ['Users', String(stats.users)],
      ['Spaces', String(stats.spaces)],
      ['Live nodes', String(stats.nodes)],
      ['Chunks', String(stats.chunks)],
      ['Storage', bytes(stats.storage_bytes)],
    ];
    for (const [label, value] of cards) {
      box.append(
        h('div', { class: 'admin-stat' },
          h('div', { class: 'admin-stat-value' }, value),
          h('div', { class: 'admin-stat-label' }, label)),
      );
    }
    return box;
  };

  let currentSettings: AdminSettings = {
    space_grace_days: 30,
    user_grace_days: 30,
    registration_mode: 'public',
  };

  const renderInstance = async () => {
    currentSettings = await getJson<AdminSettings>('/api/v1/admin/settings');
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Instance settings')));

    const regMode = h('select', { class: 'select-regmode' },
      h('option', { value: 'public', selected: currentSettings.registration_mode === 'public' },
        'Public — accounts activate immediately'),
      h('option', { value: 'approval', selected: currentSettings.registration_mode === 'approval' },
        'Approval required — admin must approve new accounts'),
    ) as HTMLSelectElement;

    const spaceDays = h('input', {
      class: 'input admin-quota',
      type: 'number',
      min: '0',
      max: '3650',
      value: String(currentSettings.space_grace_days),
    }) as HTMLInputElement;

    const userDays = h('input', {
      class: 'input admin-quota',
      type: 'number',
      min: '0',
      max: '3650',
      value: String(currentSettings.user_grace_days),
    }) as HTMLInputElement;

    const save = h('button', { class: 'btn primary' }, 'Save settings');
    save.addEventListener('click', async () => {
      try {
        currentSettings = await api.adminPatch<AdminSettings>('/api/v1/admin/settings', {
          registration_mode: regMode.value,
          space_grace_days: Number(spaceDays.value),
          user_grace_days: Number(userDays.value),
        });
        toast('Instance settings saved', 'success');
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    const regRow = h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Account registration'),
        h('span', { class: 'p-muted' }, 'In approval mode, new users wait in the Users table until approved')),
      h('span', { class: 'admin-actions' }, regMode));

    const spaceRow = h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Keep deleted spaces recoverable for'),
        h('span', { class: 'p-muted' }, '0 disables recovery; purged hourly and on GC')),
      h('span', { class: 'admin-actions' }, spaceDays, ' day(s)'));

    const userRow = h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Keep deleted users and their content for'),
        h('span', { class: 'p-muted' }, '0 wipes immediately; otherwise purged after the grace period')),
      h('span', { class: 'admin-actions' }, userDays, ' day(s)'));

    const footRow = h('div', { class: 'settings-row settings-foot' }, save);

    wrap.append(h('div', { class: 'settings-card-body' }, regRow, spaceRow, userRow, footRow));
    return wrap;
  };

  const renderUsers = async () => {
    const users = await getJson<AdminUser[]>('/api/v1/admin/users');
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' },
      h('h2', null, 'Users'),
      h('button', {
        class: 'btn soft',
        onClick: async () => {
          const email = prompt('Email for the new user');
          if (!email) return;
          const password = prompt('Initial password');
          if (!password) return;
          try {
            await api.adminPost('/api/v1/admin/users', { email, password });
            toast(`User ${email} created`, 'success');
            render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      }, icon('plus'), 'Add user')));

    const table = h('table', { class: 'admin-table' });
    table.append(
      h('tr', null, h('th', null, 'Email'), h('th', null, 'Role'), h('th', null, 'Quota'),
        h('th', null, 'Used'), h('th', null, '')),
    );
    for (const u of users) {
      const quotaInput = h('input', {
        class: 'input admin-quota',
        value: String(Math.round(u.quota_bytes / (1024 * 1024 * 1024))),
      }) as HTMLInputElement;
      const save = h('button', { class: 'btn soft', title: 'Save role/quota' }, icon('check'));
      save.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`, {
            quota_bytes: Number(quotaInput.value) * 1024 * 1024 * 1024,
          });
          toast(`Saved ${u.email}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const toggle = h('button', { class: 'btn soft' },
        u.disabled ? 'Enable' : 'Disable');
      toggle.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`, { disabled: !u.disabled });
          toast(u.disabled ? `Enabled ${u.email}` : `Disabled ${u.email}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const promote = h('button', { class: 'btn soft' },
        u.role === 'admin' ? 'Demote' : 'Promote');
      promote.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`,
            { role: u.role === 'admin' ? 'user' : 'admin' });
          toast(`Role updated for ${u.email}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const actions: Array<HTMLElement | null> = [];
      if (!u.approved && !u.deleted_at) {
        const approve = h('button', { class: 'btn primary' }, 'Approve');
        approve.addEventListener('click', async () => {
          try {
            await api.adminPatch(`/api/v1/admin/users/${u.id}`, { approved: true });
            toast(`Approved ${u.email}`, 'success');
            render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        actions.push(approve);
      }
      if (u.deleted_at) {
        const restore = h('button', { class: 'btn soft' }, icon('restore'), 'Restore');
        restore.addEventListener('click', async () => {
          try {
            await api.adminPost(`/api/v1/admin/users/${u.id}/restore`, {});
            toast(`Restored ${u.email}`, 'success');
            render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        actions.push(restore);
      } else {
        actions.push(promote, toggle, save);
        if (u.id !== me.id) {
          const del = h('button', {
            class: 'icon-btn danger',
            title: 'Delete user',
            'aria-label': `Delete ${u.email}`,
          }, icon('trash'));
          del.addEventListener('click', async () => {
            const detail = currentSettings.user_grace_days === 0
              ? `Permanently delete “${u.email}” and wipe all their spaces and content immediately?`
              : `Delete “${u.email}”? Their sessions will be revoked and all spaces and content will be permanently wiped after ${currentSettings.user_grace_days} day(s).`;
            const ok = await confirmDialog('Delete user', detail, 'Delete user');
            if (!ok) return;
            try {
              await api.adminDelete(`/api/v1/admin/users/${u.id}`);
              toast(`Deleted ${u.email}`, 'success');
              render();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          });
          actions.push(del);
        }
      }

      const badges: Array<HTMLElement | null> = [h('span', { class: 'p-badge' }, u.role)];
      if (!u.approved) badges.push(h('span', { class: 'p-badge' }, 'pending'));
      if (u.deleted_at) {
        badges.push(h('span', { class: 'p-badge' }, `deleted (${u.days_left ?? 0}d left)`));
      }
      const row = h('tr', { class: u.disabled || u.deleted_at ? 'admin-row-disabled' : '' },
        h('td', null, u.email + (u.id === me.id ? ' (you)' : '')),
        h('td', null, ...badges),
        h('td', null, quotaInput, ' GiB'),
        h('td', null, bytes(u.used_bytes)),
        h('td', { class: 'admin-actions' }, ...actions));
      table.append(row);
    }
    wrap.append(table);
    return wrap;
  };

  const renderAudit = async () => {
    const rows = await getJson<AuditRow[]>('/api/v1/admin/audit?limit=100');
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Audit log')));
    const table = h('table', { class: 'admin-table' });
    table.append(h('tr', null, h('th', null, 'When'), h('th', null, 'Actor'),
      h('th', null, 'Action'), h('th', null, 'Target')));
    for (const r of rows.slice(0, 100)) {
      table.append(
        h('tr', null,
          h('td', { class: 'admin-mono' }, r.created_at.replace('T', ' ').slice(0, 19)),
          h('td', null, r.actor_email),
          h('td', null, h('code', null, r.action)),
          h('td', null, r.target)),
      );
    }
    wrap.append(table);
    return wrap;
  };

  async function render(): Promise<void> {
    body.replaceChildren();
    body.append(h('h1', { class: 'page-title' }, 'Admin'));
    body.append(await refreshStats());
    body.append(await renderInstance());
    body.append(await renderUsers());
    body.append(await renderAudit());
  }

  await render();
  clear(main);
  main.append(body);
}
