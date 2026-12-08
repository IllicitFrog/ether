// Admin console: users & quotas, plugin enable/disable + hot reload, stats
// and the audit log. Rendered for users with role === 'admin'.

import { api } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

interface AdminUser {
  id: string;
  email: string;
  role: string;
  disabled: boolean;
  quota_bytes: number;
  used_bytes: number;
  created_at: string;
}

interface AdminPlugin {
  kind: string;
  name: string;
  icon: string;
  version: number;
  enabled: boolean;
  path: string;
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
  plugins_loaded: number;
  plugins_enabled: number;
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
      ['Plugins', `${stats.plugins_enabled}/${stats.plugins_loaded} on`],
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

  const renderInstance = async () => {
    const settings = await getJson<{ space_grace_days: number }>('/api/v1/admin/settings');
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Instance settings')));

    const days = h('input', {
      class: 'input admin-quota',
      type: 'number',
      min: '0',
      max: '3650',
      value: String(settings.space_grace_days),
    }) as HTMLInputElement;
    const save = h('button', { class: 'btn primary' }, 'Save');
    save.addEventListener('click', async () => {
      try {
        const res = await api.adminPatch<{ space_grace_days: number }>('/api/v1/admin/settings', {
          space_grace_days: Number(days.value),
        });
        toast(`Deleted spaces are kept for ${res.space_grace_days} day(s)`, 'success');
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const row = h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Keep deleted spaces recoverable for'),
        h('span', { class: 'p-muted' }, '0 disables recovery; purged hourly and on GC')),
      h('span', { class: 'admin-actions' }, days, ' day(s) ', save));
    wrap.append(h('div', { class: 'settings-card-body' }, row));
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
      const row = h('tr', { class: u.disabled ? 'admin-row-disabled' : '' },
        h('td', null, u.email + (u.id === me.id ? ' (you)' : '')),
        h('td', null, h('span', { class: 'p-badge' }, u.role)),
        h('td', null, quotaInput, ' GiB'),
        h('td', null, bytes(u.used_bytes)),
        h('td', { class: 'admin-actions' }, promote, toggle, save));
      table.append(row);
    }
    wrap.append(table);
    return wrap;
  };

  const renderPlugins = async () => {
    const plugins = await getJson<AdminPlugin[]>('/api/v1/admin/plugins');
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' },
      h('h2', null, 'Plugins'),
      h('button', {
        class: 'btn primary',
        onClick: async () => {
          try {
            const res = await api.adminPost<{ loaded: number; failures: string[] }>(
              '/api/v1/admin/plugins/reload', {});
            toast(`Reloaded ${res.loaded} plugin(s)`, 'success');
            for (const f of res.failures ?? []) toast(f, 'error');
            render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      }, icon('refresh'), 'Reload all')));

    const table = h('table', { class: 'admin-table' });
    table.append(
      h('tr', null, h('th', null, 'Kind'), h('th', null, 'Name'), h('th', null, 'Version'),
        h('th', null, 'Status'), h('th', null, '')),
    );
    for (const p of plugins) {
      const toggle = h('button', { class: 'btn soft' }, p.enabled ? 'Disable' : 'Enable');
      toggle.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/plugins/${p.kind}`, { enabled: !p.enabled });
          toast(`${p.name} ${p.enabled ? 'disabled' : 'enabled'}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      table.append(
        h('tr', null,
          h('td', null, h('code', null, p.kind)),
          h('td', null, p.name),
          h('td', null, `v${p.version}`),
          h('td', null, h('span', { class: p.enabled ? 'p-badge' : 'p-badge p-badge-danger' },
            p.enabled ? 'enabled' : 'disabled')),
          h('td', { class: 'admin-actions' }, toggle)),
      );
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
    body.append(await renderPlugins());
    body.append(await renderAudit());
  }

  await render();
  clear(main);
  main.append(body);
}
