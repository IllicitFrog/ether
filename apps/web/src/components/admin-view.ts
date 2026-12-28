// Admin console: users & quotas, instance settings, stats and the audit log.
// Rendered for users with role === 'admin'.

import { api } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit } from '../state';
import { confirmDialog, promptDialog } from './dialog';
import { presenceDot } from './presence';
import { dropdown } from './dropdown';
import { toast } from './toast';

interface AdminUser {
  id: string;
  username: string;
  email: string;
  role: string;
  disabled: boolean;
  approved: boolean;
  must_change_password: boolean;
  deleted_at: string | null;
  days_left: number | null;
  quota_bytes: number;
  used_bytes: number;
  created_at: string;
  has_vault: boolean;
  presence: '' | 'online' | 'away';
}

interface AdminSettings {
  space_grace_days: number;
  user_grace_days: number;
  trash_grace_days: number;
  registration_mode: 'public' | 'approval';
  feed_poll_minutes: number;
  mb_contact: string;
}

interface AuditRow {
  id: number;
  actor: string;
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

// Red force-delete: only shown for users already inside the grace window.
function forceDeleteBtn(u: { id: string; username: string }, rerender: () => void): HTMLElement {
  const btn = h('button', {
    class: 'btn danger',
    title: 'Force delete — skip the grace period',
    'aria-label': `Force delete ${u.username}`,
  }, icon('trash'), 'Force delete');
  btn.addEventListener('click', async () => {
    const ok = await confirmDialog('Force delete',
      `Delete “${u.username}” and wipe all their spaces and content right now? ` +
      'The grace period is skipped and this cannot be undone.',
      'Force delete');
    if (!ok) return;
    try {
      await api.adminDelete(`/api/v1/admin/users/${u.id}?purge=1`);
      toast(`Permanently deleted ${u.username}`, 'success');
      rerender();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  });
  return btn;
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
    const stats = await api.adminGet<AdminStats>('/api/v1/admin/stats');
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
    trash_grace_days: 30,
    registration_mode: 'public',
    feed_poll_minutes: 30,
    mb_contact: '',
  };

  // List paging state, kept at view scope so re-renders (any save/toggle
  // repaints the page) keep the page and filter the admin is looking at.
  // The audit log pages server-side; users filter and page client-side.
  let auditPage = 1;
  let auditPerPage = 25;
  let userSearch = '';
  let userPage = 1;
  let userPerPage = 10;

  const renderInstance = async () => {
    currentSettings = await api.adminGet<AdminSettings>('/api/v1/admin/settings');
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Instance settings')));

    let regModeValue = currentSettings.registration_mode;
    const regMode = dropdown({
      value: regModeValue,
      items: [
        { value: 'public', label: 'Public — accounts activate immediately' },
        { value: 'approval', label: 'Approval required — admin must approve new accounts' },
      ],
      onChange: (value) => {
        regModeValue = value as AdminSettings['registration_mode'];
      },
      title: 'Account registration mode',
    });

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

    const trashDays = h('input', {
      class: 'input admin-quota',
      type: 'number',
      min: '0',
      max: '3650',
      value: String(currentSettings.trash_grace_days),
    }) as HTMLInputElement;

    const mbContact = h('input', {
      class: 'input admin-contact',
      type: 'text',
      placeholder: 'https://you.example.org or mailto:you@example.org',
      value: currentSettings.mb_contact,
    }) as HTMLInputElement;

    const save = h('button', { class: 'btn primary' }, 'Save settings');
    save.addEventListener('click', async () => {
      try {
        currentSettings = await api.adminPatch<AdminSettings>('/api/v1/admin/settings', {
          registration_mode: regModeValue,
          space_grace_days: Number(spaceDays.value),
          user_grace_days: Number(userDays.value),
          trash_grace_days: Number(trashDays.value),
          mb_contact: mbContact.value.trim(),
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

    const trashRow = h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Auto-empty the trash after'),
        h('span', { class: 'p-muted' },
          '0 keeps items until deleted manually; otherwise purged hourly and on GC')),
      h('span', { class: 'admin-actions' }, trashDays, ' day(s)'));

    const mbRow = h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'MusicBrainz contact'),
        h('span', { class: 'p-muted' },
          'Rides the User-Agent of MusicBrainz lookups, per their API policy — a URL or email')),
      h('span', { class: 'admin-actions' }, mbContact));

    const footRow = h('div', { class: 'settings-row settings-foot' }, save);

    wrap.append(h('div', { class: 'settings-card-body' }, regRow, spaceRow, userRow, trashRow,
      mbRow, footRow));
    return wrap;
  };

  const renderUsers = async () => {
    const users = await api.adminGet<AdminUser[]>('/api/v1/admin/users');
    const wrap = h('div', { class: 'admin-users' });
    const pending = users.filter((u) => !u.approved && !u.deleted_at);
    const deleted = users.filter((u) => u.deleted_at);
    const active = users.filter((u) => u.approved && !u.deleted_at);

    // Pending registrations only ever get approve/decline — nothing else.
    const pendingCard = h('div', { class: 'card' });
    pendingCard.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Pending users'),
      h('span', { class: 'drop-hint' }, 'Registrations waiting for approval')));
    const pendingBody = h('div', { class: 'settings-card-body' });
    if (pending.length === 0) {
      pendingBody.append(h('p', { class: 'p-muted' }, 'No pending registrations.'));
    }
    for (const u of pending) {
      const approve = h('button', { class: 'btn primary' }, icon('check'), 'Approve');
      approve.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`, { approved: true });
          toast(`Approved ${u.username}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const decline = h('button', { class: 'btn danger' }, icon('close'), 'Decline');
      decline.addEventListener('click', async () => {
        const ok = await confirmDialog('Decline registration',
          `Decline “${u.username}”? The account is removed immediately; they can register again later.`,
          'Decline');
        if (!ok) return;
        try {
          await api.adminDelete(`/api/v1/admin/users/${u.id}?purge=1`);
          toast(`Declined ${u.username}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      pendingBody.append(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('key'), h('span', null, u.username)),
        h('div', { class: 'settings-row-actions' }, approve, decline)));
    }
    pendingCard.append(pendingBody);

    // Deleted users inside the grace window: restore or force delete.
    const deletedCard = h('div', { class: 'card' });
    deletedCard.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Deleted users'),
      h('span', { class: 'drop-hint' }, 'Restore or force delete during the grace window')));
    const deletedBody = h('div', { class: 'settings-card-body' });
    if (deleted.length === 0) {
      deletedBody.append(h('p', { class: 'p-muted' }, 'No deleted users in the grace window.'));
    }
    for (const u of deleted) {
      const restore = h('button', { class: 'btn soft' }, icon('restore'), 'Restore');
      restore.addEventListener('click', async () => {
        try {
          await api.adminPost(`/api/v1/admin/users/${u.id}/restore`, {});
          toast(`Restored ${u.username}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      deletedBody.append(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('logout'), h('span', null, u.username),
          h('span', { class: 'p-badge' }, `${u.days_left ?? 0} day${(u.days_left ?? 0) === 1 ? '' : 's'} left`)),
        h('div', { class: 'settings-row-actions' }, restore, forceDeleteBtn(u, render))));
    }
    deletedCard.append(deletedBody);

    const activeCard = h('div', { class: 'card' });
    const search = h('input', {
      class: 'input', type: 'search', placeholder: 'Search users…',
      value: userSearch, title: 'Filter by name or email',
    }) as HTMLInputElement;
    const userPerPageInput = h('input', {
      class: 'input admin-quota', type: 'number', min: '5', max: '500',
      value: String(userPerPage), title: 'Users per page',
    }) as HTMLInputElement;
    activeCard.append(h('div', { class: 'admin-table-head' },
      h('h2', null, 'Users'),
      h('span', { class: 'spacer' }),
      h('span', { class: 'drop-hint' }, 'Accounts are created by registering'),
      search, userPerPageInput));

    const table = h('table', { class: 'admin-table' });
    const pager = h('div', { class: 'settings-row' });
    activeCard.append(table,
      h('div', { class: 'settings-card-body users-pager' }, pager));

    // Rebuilds rows + pager in place: typing in the search box must not
    // lose focus to a full page re-render.
    const refreshRows = (): void => {
      const q = userSearch.trim().toLowerCase();
      const shown = active.filter((u) =>
        q === '' || u.username.toLowerCase().includes(q) ||
        (u.email ?? '').toLowerCase().includes(q));
      const pages = Math.max(1, Math.ceil(shown.length / userPerPage));
      if (userPage > pages) userPage = pages;
      const slice = shown.slice((userPage - 1) * userPerPage, userPage * userPerPage);

      clear(table);
      table.append(
        h('tr', null, h('th', null, 'User'), h('th', null, 'Role'), h('th', null, 'Quota'),
          h('th', null, 'Used'), h('th', null, 'Vault'), h('th', null, '')),
      );
      if (slice.length === 0) {
        table.append(h('tr', null, h('td', { colspan: '6' },
          h('span', { class: 'p-muted' }, 'No users match the search'))));
      }
      for (const u of slice) {
        table.append(userRow(u));
      }
      clear(pager);
      const prev = h('button', { class: 'btn ghost' }, icon('chevronLeft'), 'Prev');
      const next = h('button', { class: 'btn ghost' }, 'Next', icon('chevron'));
      prev.toggleAttribute('disabled', userPage <= 1);
      next.toggleAttribute('disabled', userPage >= pages);
      prev.addEventListener('click', () => {
        if (userPage > 1) {
          userPage -= 1;
          refreshRows();
        }
      });
      next.addEventListener('click', () => {
        if (userPage < pages) {
          userPage += 1;
          refreshRows();
        }
      });
      pager.append(h('span', { class: 'spacer' }),
        h('span', { class: 'p-muted' },
          `page ${userPage} of ${pages} · ${shown.length} user${shown.length === 1 ? '' : 's'}`),
        prev, next);
    };

    search.addEventListener('input', () => {
      userSearch = search.value;
      userPage = 1;
      refreshRows();
    });
    userPerPageInput.addEventListener('keydown', (event) => {
      if ((event as KeyboardEvent).key === 'Enter') {
        event.preventDefault();
        userPerPageInput.blur();
      }
    });
    userPerPageInput.addEventListener('change', () => {
      const n = Number(userPerPageInput.value);
      if (!Number.isFinite(n)) return;
      userPerPage = Math.min(500, Math.max(5, Math.round(n)));
      userPerPageInput.value = String(userPerPage);
      userPage = 1;
      refreshRows();
    });

    const userRow = (u: AdminUser): HTMLTableRowElement => {
      const quotaInput = h('input', {
        class: 'input admin-quota',
        value: String(Math.round(u.quota_bytes / (1024 * 1024 * 1024))),
      }) as HTMLInputElement;
      // Quota saves on entry: Enter commits (via blur+change), so does
      // leaving the field after an edit.
      quotaInput.addEventListener('keydown', (event) => {
        if ((event as KeyboardEvent).key === 'Enter') {
          event.preventDefault();
          quotaInput.blur();
        }
      });
      quotaInput.addEventListener('change', async () => {
        const gib = Number(quotaInput.value);
        if (!Number.isFinite(gib) || gib < 0 ||
            Math.round(gib * 1024 * 1024 * 1024) === u.quota_bytes) return;
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`, {
            quota_bytes: Math.round(gib * 1024 * 1024 * 1024),
          });
          toast(`Quota saved for ${u.username}`, 'success');
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const isSelf = u.id === me.id;
      // Self-actions are withheld server-side too: the acting admin can
      // never demote, disable or delete themselves, so one admin always
      // remains.
      const toggle: HTMLElement | null = isSelf
        ? null
        : h('button', { class: 'btn soft' }, u.disabled ? 'Enable' : 'Disable');
      toggle?.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`, { disabled: !u.disabled });
          toast(u.disabled ? `Enabled ${u.username}` : `Disabled ${u.username}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const promote: HTMLElement | null = isSelf
        ? null
        : h('button', { class: 'btn soft' }, u.role === 'admin' ? 'Demote' : 'Promote');
      promote?.addEventListener('click', async () => {
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`,
            { role: u.role === 'admin' ? 'user' : 'admin' });
          toast(`Role updated for ${u.username}`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      // Vault column: an indicator for vault owners, with a reset for the
      // lost-password-AND-code case — entries are unrecoverable by design.
      const vaultCell = h('td', null);
      if (u.has_vault) {
        const resetVault = h('button', {
          class: 'btn soft danger-hover',
          title: 'Reset vault — delete all vault entries',
          'aria-label': `Reset vault for ${u.username}`,
        }, icon('key'), ' Reset');
        resetVault.addEventListener('click', async () => {
          const ok = await confirmDialog('Reset vault',
            `Delete “${u.username}”'s password vault and all its entries? ` +
            'This is the last resort when they lost both the vault password and the recovery ' +
            'code — the entries cannot be decrypted by anyone. They can set up a new vault ' +
            'afterwards.',
            'Delete vault');
          if (!ok) return;
          try {
            await api.adminDelete(`/api/v1/admin/users/${u.id}/vault`);
            toast(`Vault deleted for ${u.username}`, 'success');
            render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        vaultCell.append(h('span', { class: 'p-badge' }, 'Vault'), ' ', resetVault);
      } else {
        vaultCell.append(h('span', { class: 'p-muted' }, '—'));
      }
      const resetPw = h('button', {
        class: 'btn soft',
        title: 'Set a temporary password',
        'aria-label': `Reset password for ${u.username}`,
      }, icon('key'), ' Reset pw');
      resetPw.addEventListener('click', async () => {
        const temp = await promptDialog('Reset password',
          `Temporary password for ${u.username} (8+ characters)`);
        if (temp == null || temp === '') return;
        try {
          await api.adminPatch(`/api/v1/admin/users/${u.id}`, { password: temp });
          toast(`Password reset for ${u.username}; they must change it at next login`, 'success');
          render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const actions: Array<HTMLElement | null> = [promote, toggle, resetPw];
      if (u.id !== me.id) {
        const del = h('button', {
          class: 'btn soft danger-hover',
          title: 'Delete user',
          'aria-label': `Delete ${u.username}`,
        }, icon('trash'));
        del.addEventListener('click', async () => {
          const detail = currentSettings.user_grace_days === 0
            ? `Permanently delete “${u.username}” and wipe all their spaces and content immediately?`
            : `Delete “${u.username}”? Their sessions will be revoked and all spaces and content will be permanently wiped after ${currentSettings.user_grace_days} day(s).`;
          const ok = await confirmDialog('Delete user', detail, 'Delete user');
          if (!ok) return;
          try {
            await api.adminDelete(`/api/v1/admin/users/${u.id}`);
            toast(`Deleted ${u.username}`, 'success');
            render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        actions.push(del);
      }
      const row = h('tr', { class: u.disabled ? 'admin-row-disabled' : '' },
        h('td', null,
          h('span', null, presenceDot(u.presence), ' ',
            u.username + (u.id === me.id ? ' (you)' : ''),
            u.must_change_password ? ' ' : null,
            u.must_change_password ? h('span', { class: 'p-badge warn' }, 'must change') : null),
          u.email ? h('div', { class: 'p-muted' }, u.email) : null),
        h('td', null, h('span', { class: 'p-badge' }, u.role)),
        h('td', null, quotaInput, ' GiB'),
        h('td', null, bytes(u.used_bytes)),
        vaultCell,
        h('td', { class: 'admin-actions' }, ...actions));
      return row;
    };

    refreshRows();
    wrap.append(pendingCard, activeCard, deletedCard);
    return wrap;
  };

  const renderAudit = async () => {
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Audit log')));
    const perPage = h('input', {
      class: 'input admin-quota', type: 'number', min: '5', max: '500',
      value: String(auditPerPage), title: 'Entries per page',
    }) as HTMLInputElement;
    const label = h('span', { class: 'p-muted' }, '');
    const prev = h('button', { class: 'btn ghost' }, icon('chevronLeft'), 'Prev');
    const next = h('button', { class: 'btn ghost' }, 'Next', icon('chevron'));
    wrap.append(h('div', { class: 'settings-card-body audit-pager' },
      h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, h('span', null, 'Entries per page'),
          h('span', { class: 'p-muted' }, 'Newest first')),
        h('span', { class: 'admin-actions' }, perPage, prev, label, next))));
    const table = h('table', { class: 'admin-table' });
    wrap.append(table);

    // Reload the table in place: paging controls keep their state and the
    // per-page input keeps focus.
    const load = async (): Promise<void> => {
      // Servers before the paged audit route return a bare array: accept
      // both, paging degrades to one page of whatever the old server sends.
      const data = await api.adminGet<{ entries: AuditRow[]; total: number } | AuditRow[]>(
        `/api/v1/admin/audit?page=${auditPage}&per_page=${auditPerPage}`);
      const entries = Array.isArray(data) ? data : data.entries;
      const total = Array.isArray(data) ? entries.length : data.total;
      const pages = Math.max(1, Math.ceil(total / auditPerPage));
      if (auditPage > pages) {
        auditPage = pages;
        await load();
        return;
      }
      label.textContent = `page ${auditPage} of ${pages} · ${total} entries`;
      prev.toggleAttribute('disabled', auditPage <= 1);
      next.toggleAttribute('disabled', auditPage >= pages);
      clear(table);
      table.append(h('tr', null, h('th', null, 'When'), h('th', null, 'Actor'),
        h('th', null, 'Action'), h('th', null, 'Target')));
      if (entries.length === 0) {
        table.append(h('tr', null, h('td', { colspan: '4' },
          h('span', { class: 'p-muted' }, 'No audit entries'))));
      }
      for (const r of entries) {
        table.append(
          h('tr', null,
            h('td', { class: 'admin-mono' }, r.created_at.replace('T', ' ').slice(0, 19)),
            h('td', null, r.actor),
            h('td', null, h('code', null, r.action)),
            h('td', null, r.target)),
        );
      }
    };
    const applyPerPage = (): void => {
      const n = Number(perPage.value);
      if (!Number.isFinite(n)) return;
      const clamped = Math.min(500, Math.max(5, Math.round(n)));
      if (clamped === auditPerPage) return;
      auditPerPage = clamped;
      perPage.value = String(clamped);
      auditPage = 1;
      void load();
    };
    // Enter commits like the quota inputs: blur forces the change event.
    perPage.addEventListener('keydown', (event) => {
      if ((event as KeyboardEvent).key === 'Enter') {
        event.preventDefault();
        perPage.blur();
      }
    });
    perPage.addEventListener('change', applyPerPage);
    prev.addEventListener('click', () => {
      if (auditPage > 1) {
        auditPage -= 1;
        void load();
      }
    });
    next.addEventListener('click', () => {
      // load() clamps past-the-end pages back onto the last real one.
      auditPage += 1;
      void load();
    });
    await load();
    return wrap;
  };

  // Restore mode is the fresh server itself (one admin, no spaces): the
  // panel exists to arm the final step of `etherctl backup restore` — an
  // apply swaps the database and store and restarts the server, so it stays
  // behind an explicit button.
  interface DrStatus {
    restore_mode: boolean;
    staged: { objects: number; dump_pieces: number; dump_piece_bytes: number; key_staged: boolean };
    finalized: { dump_size: number; dump_blake3: string; objects: number } | null;
  }

  async function renderRestore(): Promise<HTMLElement | null> {
    let st: DrStatus;
    try {
      st = await api.adminGet<DrStatus>('/api/v1/admin/restore/status');
    } catch {
      return null; // older server without the DR routes
    }
    if (!st.restore_mode) {
      return null; // a live server: nothing to restore into
    }
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Restore mode')));
    if (!st.finalized) {
      wrap.append(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' },
          'A client has staged ' + String(st.staged.objects) + ' objects and ' +
          String(st.staged.dump_pieces) + ' dump pieces' +
          (st.staged.key_staged ? ' and a master key' : '') + '.'),
        h('span', { class: 'settings-row-hint' },
          'Waiting for `etherctl backup restore` to finalize.')));
      return wrap;
    }
    const apply = h('button', { class: 'btn primary' }, 'Apply restore');
    apply.addEventListener('click', async () => {
      const ok = await confirmDialog(
        'Apply restore?',
        'This replaces the empty database and store with the staged mirror (' +
          String(st.finalized?.objects ?? 0) + ' objects, dump ' +
          String(st.finalized?.dump_size ?? 0) + ' bytes) and restarts the server.',
        'Apply');
      if (!ok) return;
      apply.disabled = true;
      try {
        await api.adminPost('/api/v1/admin/restore/apply', {});
        toast('Restore applied — the server is restarting', 'success');
      } catch (err) {
        toast(String(err), 'error');
        apply.disabled = false;
      }
    });
    wrap.append(h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        'Staged mirror: ' + String(st.finalized.objects) + ' objects, dump ' +
        bytes(st.finalized.dump_size) + ' (blake3 ' + st.finalized.dump_blake3.slice(0, 12) +
        '…)' + (st.staged.key_staged ? ', master key' : '')),
      apply));
    return wrap;
  }

  // Federation: server-to-server pairing. An admin asks another server to
  // pair; theirs approves and both instances pin each other's key. A user
  // befriending across an unpaired server TOFU-pins it as 'social' here —
  // promote it (their admin too) to enable cross-server space sharing.
  interface FedPeer {
    domain: string;
    pair: string;
    mode: 'social' | 'paired';
    fingerprint: string;
    created_at: string;
  }
  interface FedRequest {
    id: string;
    domain: string;
    fingerprint: string;
    state: string;
    requested_at: string;
    outbound: boolean;
    has_key: boolean;
  }

  const renderFederation = async (): Promise<HTMLElement> => {
    const wrap = h('div', { class: 'card' });
    wrap.append(h('div', { class: 'admin-table-head' }, h('h2', null, 'Federation')));

    let info: { domain: string; fingerprint: string; peers: FedPeer[] };
    let requests: FedRequest[] = [];
    try {
      info = await api.adminGet<{ domain: string; fingerprint: string; peers: FedPeer[] }>(
        '/api/v1/admin/federation/peers');
      const req = await api.adminGet<{ requests: FedRequest[] }>(
        '/api/v1/admin/federation/requests');
      requests = req.requests ?? [];
    } catch {
      // No server.domain configured: the federation routes are not wired.
      wrap.append(h('div', { class: 'settings-row' },
        h('span', { class: 'p-muted' },
          'Federation is off — set server.domain in ether.toml and restart to ',
          'pair with other servers and let users friend across.')));
      return wrap;
    }

    wrap.append(h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, `This server answers as ${info.domain}`),
        h('span', { class: 'p-muted' }, `instance key ${info.fingerprint}`)),
      h('span', { class: 'settings-row-hint' },
        'Pairing pins the peer\u2019s key on approve; users may befriend across ',
        'unpaired servers (those pins arrive as social contacts below)')));

    // Ask another server to pair.
    const domainInput = h('input', {
      class: 'input admin-contact', type: 'text', placeholder: 'theirdomain.example',
    }) as HTMLInputElement;
    const requestBtn = h('button', { class: 'btn primary' }, 'Request pairing');
    requestBtn.addEventListener('click', async () => {
      const domain = domainInput.value.trim();
      if (!domain) return;
      try {
        await api.adminPost('/api/v1/admin/federation/request', { domain });
        toast(`Pairing requested from ${domain}`, 'success');
        await render();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    wrap.append(h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Pair with a server'),
        h('span', { class: 'p-muted' }, 'their admin sees the request and approves')),
      h('span', { class: 'admin-actions' }, domainInput, requestBtn)));

    const pending = requests.filter((r) => r.state === 'pending');
    if (pending.length > 0) {
      for (const request of pending) {
        const mutual = request.outbound && request.has_key;
        const row = h('div', { class: 'settings-row' },
          h('span', { class: 'settings-row-name' },
            h('span', null, mutual
              ? `Mutual pairing with ${request.domain}`
              : request.outbound
                ? `Waiting for ${request.domain} to approve`
                : `${request.domain} asks to pair`),
            h('span', { class: 'p-muted' }, request.has_key
              ? (mutual
                ? `both servers requested — approve to confirm their key ${request.fingerprint} and pair`
                : `key ${request.fingerprint}`)
              : 'their key has not arrived yet')));
        // The key in hand is the gate: an inbound request shows it, and our
        // own outbound row shows it too once the peer asks back (mutual).
        // Either way a human must click Approve — nothing auto-pairs.
        if (request.has_key) {
          row.append(h('span', { class: 'admin-actions' },
            h('button', {
              class: 'btn primary',
              onClick: async () => {
                try {
                  await api.adminPost(
                    `/api/v1/admin/federation/requests/${request.id}/approve`, {});
                  toast(`Paired with ${request.domain}`, 'success');
                  await render();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Approve'),
            h('button', {
              class: 'btn ghost',
              onClick: async () => {
                try {
                  await api.adminPost(
                    `/api/v1/admin/federation/requests/${request.id}/deny`, {});
                  await render();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, request.outbound ? 'Cancel' : 'Deny')));
        } else if (request.outbound) {
          row.append(h('span', { class: 'admin-actions' },
            h('button', {
              class: 'btn ghost',
              onClick: async () => {
                try {
                  await api.adminPost(
                    `/api/v1/admin/federation/requests/${request.id}/deny`, {});
                  await render();
                } catch (err) {
                  toast((err as Error).message, 'error');
                }
              },
            }, 'Cancel')));
        }
        wrap.append(row);
      }
    }

    if (info.peers.length === 0) {
      wrap.append(h('div', { class: 'settings-row' },
        h('span', { class: 'p-muted' }, 'No servers paired yet.')));
    }
    for (const peer of info.peers) {
      const actions: HTMLElement[] = [];
      if (peer.mode === 'social') {
        actions.push(h('button', {
          class: 'btn primary',
          title: 'Promote this pin to a full pairing (their admin should pair too)',
          onClick: async () => {
            try {
              await api.adminPost(`/api/v1/admin/federation/peers/${peer.domain}/pair`, {});
              toast(`Promoted ${peer.domain} to a full pairing`, 'success');
              await render();
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, 'Pair'));
      }
      actions.push(h('button', {
        class: 'btn ghost',
        onClick: async () => {
          const ok = await confirmDialog(`Revoke federation with ${peer.domain}?`,
            'Their users\u2019 accounts and chats here are pruned unless the social graph ' +
            'still references them; their admin should revoke on their side too.');
          if (!ok) return;
          try {
            await api.adminDelete(`/api/v1/admin/federation/peers/${peer.domain}`);
            toast(`Revoked ${peer.domain}`);
            emit('spaces-changed');
            await render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      }, 'Revoke'));
      wrap.append(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' },
          h('span', null, peer.domain, ' ',
            h('span', { class: peer.mode === 'paired' ? 'badge' : 'badge soft' },
              peer.mode === 'paired' ? 'paired' : 'social contact')),
          h('span', { class: 'p-muted' },
            `key ${peer.fingerprint} · ${peer.pair === 'client' ? 'we dial' : 'they dial'}`)),
        h('span', { class: 'admin-actions' }, ...actions)));
    }
    return wrap;
  };

  async function render(): Promise<void> {
    // Atomic swap: the old page stays visible and scroll-stable while the
    // sections refetch; blanking first collapsed the page and threw the
    // scroll to the top on every button click.
    const fresh = h('div');
    fresh.append(h('h1', { class: 'page-title' }, 'Admin'));
    fresh.append(await refreshStats());
    const restorePanel = await renderRestore();
    if (restorePanel !== null) {
      fresh.append(restorePanel);
    }
    fresh.append(await renderInstance());
    fresh.append(await renderFederation());
    fresh.append(await renderUsers());
    fresh.append(await renderAudit());
    body.replaceChildren(fresh);
  }

  await render();
  clear(main);
  main.append(body);
}
